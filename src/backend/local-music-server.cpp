// SPDX-License-Identifier: GPL-3.0-or-later
#include "local-music-server.h"

#include "local-library.h"
#include "noson-types.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

#include <glib/gstdio.h>

#include <private/wsrequestbroker.h>
#include <private/wsrequestreply.h>
#include <private/wsstatic.h>

namespace gnomos
{

namespace
{

constexpr const char* kTrackPrefix = kThisComputerTrackPath;
constexpr const char* kArtPrefix = "/gnomos/art/";
// A queue that skips ahead quickly, several rooms in different groups and
// Sonos' own prefetch of the next track can overlap; more than this at once
// means something is wrong.
constexpr int kMaxStreams = 8;
constexpr size_t kChunk = 64 * 1024;

bool IsToken(const std::string& s)
{
  if (s.size() != 32)
    return false;
  for (char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  return true;
}

// "bytes=START-END", "bytes=START-" or "bytes=-SUFFIX". Several ranges in
// one request are answered with the whole file (a valid reply to a Range
// request, and no player asks for multipart audio).
bool ParseRange(const std::string& value, uint64_t size, uint64_t& start, uint64_t& end)
{
  if (size == 0 || value.compare(0, 6, "bytes=") != 0 || value.find(',') != std::string::npos)
    return false;
  std::string spec = value.substr(6);
  size_t dash = spec.find('-');
  if (dash == std::string::npos)
    return false;
  std::string a = spec.substr(0, dash);
  std::string b = spec.substr(dash + 1);
  if (a.empty())
  {
    if (b.empty())
      return false;
    uint64_t suffix = std::strtoull(b.c_str(), nullptr, 10);
    if (suffix == 0)
      return false;
    start = suffix >= size ? 0 : size - suffix;
    end = size - 1;
    return true;
  }
  start = std::strtoull(a.c_str(), nullptr, 10);
  end = b.empty() ? size - 1 : std::strtoull(b.c_str(), nullptr, 10);
  if (end >= size)
    end = size - 1;
  return start <= end;
}

}  // namespace

LocalMusicServer::LocalMusicServer(std::shared_ptr<LocalLibrary> library)
: library_(std::move(library))
{
}

NSROOT::RequestBroker::ResourcePtr LocalMusicServer::GetResource(const std::string&)
{
  return ResourcePtr();
}

NSROOT::RequestBroker::ResourceList LocalMusicServer::GetResourceList()
{
  return ResourceList();
}

NSROOT::RequestBroker::ResourcePtr LocalMusicServer::RegisterResource(const std::string&, const std::string&,
                                                                      const std::string&, NSROOT::StreamReader*)
{
  return ResourcePtr();
}

void LocalMusicServer::UnregisterResource(const std::string&)
{
}

std::string LocalMusicServer::TrackPath(const std::string& token, const std::string& file_path)
{
  std::string ext = std::filesystem::path(file_path).extension().string();
  for (char& c : ext)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return std::string(kTrackPrefix) + token + ext;
}

std::string LocalMusicServer::ArtPath(const std::string& token)
{
  return std::string(kArtPrefix) + token;
}

bool LocalMusicServer::IsLocalUrl(const std::string& url)
{
  return url.find(kTrackPrefix) != std::string::npos;
}

void LocalMusicServer::Reply(handle* handle, int status)
{
  NSROOT::WSRequestReply reply(*handle->broker);
  WS_STATUS ws = WS_STATUS_500_Internal_Server_Error;
  switch (status)
  {
  case 404: ws = WS_STATUS_404_Not_Found; break;
  case 405: ws = WS_STATUS_405_Method_Not_Allowed; break;
  case 416: ws = WS_STATUS_416_Range_Not_Satisfiable; break;
  case 429: ws = WS_STATUS_429_Too_Many_Requests; break;
  default: break;
  }
  TraceResponseStatus(status);
  reply.AddHeader(WS_HEADER_Content_Length, static_cast<uint32_t>(0));
  reply.PostReply(ws);
}

bool LocalMusicServer::HandleRequest(handle* handle)
{
  const std::string& path = handle->broker->GetRequestPath();
  bool is_track = path.compare(0, strlen(kTrackPrefix), kTrackPrefix) == 0;
  bool is_art = !is_track && path.compare(0, strlen(kArtPrefix), kArtPrefix) == 0;
  if (!is_track && !is_art)
    return false;  // someone else's (UPnP events, libnoson's own pages)

  WS_METHOD method = handle->broker->GetRequestMethod();
  if (method != WS_METHOD_Get && method != WS_METHOD_Head)
  {
    Reply(handle, 405);
    return true;
  }

  std::string rest = path.substr(strlen(is_track ? kTrackPrefix : kArtPrefix));
  std::string token = rest.substr(0, rest.find('.'));
  if (!IsToken(token))
  {
    Reply(handle, 404);
    return true;
  }

  if (is_track)
    ServeTrack(handle, token, method == WS_METHOD_Head);
  else
    ServeArt(handle, token, method == WS_METHOD_Head);
  return true;
}

void LocalMusicServer::ServeTrack(handle* handle, const std::string& token, bool head_only)
{
  LocalTrack track;
  if (!library_->FindTrack(token, track))
  {
    Reply(handle, 404);
    return;
  }

  FILE* file = g_fopen(track.path.c_str(), "rb");
  if (!file)
  {
    Reply(handle, 404);
    return;
  }
  GStatBuf st;
  if (g_stat(track.path.c_str(), &st) != 0)
  {
    fclose(file);
    Reply(handle, 404);
    return;
  }
  const uint64_t size = static_cast<uint64_t>(st.st_size);

  uint64_t start = 0;
  uint64_t end = size == 0 ? 0 : size - 1;
  bool partial = false;
  const std::string& range = handle->broker->GetRequestHeader("RANGE");
  if (!range.empty())
  {
    if (ParseRange(range, size, start, end))
    {
      partial = start != 0 || end != size - 1;
    }
    else if (range.find(',') == std::string::npos)
    {
      fclose(file);
      Reply(handle, 416);
      return;
    }
  }
  const uint64_t length = size == 0 ? 0 : end - start + 1;

  if (!head_only && streams_.fetch_add(1) >= kMaxStreams)
  {
    streams_.fetch_sub(1);
    fclose(file);
    Reply(handle, 429);
    return;
  }

  NSROOT::WSRequestReply reply(*handle->broker);
  reply.AddHeader(WS_HEADER_Content_Type, track.mime);
  reply.AddHeader(WS_HEADER_Accept_Ranges, "bytes");
  reply.AddHeader(WS_HEADER_Content_Length, std::to_string(length));
  if (partial)
  {
    char content_range[96];
    snprintf(content_range, sizeof(content_range), "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64, start, end, size);
    reply.AddHeader(WS_HEADER_Content_Range, content_range);
  }
  TraceResponseStatus(partial ? 206 : 200);
  bool ok = reply.PostReply(partial ? WS_STATUS_206_Partial_Content : WS_STATUS_200_OK);

  if (ok && !head_only && length > 0 && fseeko(file, static_cast<off_t>(start), SEEK_SET) == 0)
  {
    std::vector<char> buf(kChunk);
    uint64_t left = length;
    while (left > 0 && !IsAborted())
    {
      size_t want = left < kChunk ? static_cast<size_t>(left) : kChunk;
      size_t got = fread(buf.data(), 1, want, file);
      if (got == 0 || !handle->broker->ReplyData(buf.data(), got))
        break;  // speaker skipped ahead or closed the connection
      left -= got;
    }
  }
  fclose(file);
  if (!head_only)
    streams_.fetch_sub(1);
}

void LocalMusicServer::ServeArt(handle* handle, const std::string& token, bool head_only)
{
  std::string data, mime;
  if (!library_->ReadArt(token, data, mime))
  {
    Reply(handle, 404);
    return;
  }
  NSROOT::WSRequestReply reply(*handle->broker);
  reply.AddHeader(WS_HEADER_Content_Type, mime);
  reply.AddHeader(WS_HEADER_Content_Length, std::to_string(data.size()));
  // Art for a token never changes while the file stays the same.
  reply.AddHeader(WS_HEADER_Cache_Control, "max-age=86400");
  TraceResponseStatus(200);
  if (reply.PostReply(WS_STATUS_200_OK) && !head_only)
    handle->broker->ReplyData(data.data(), data.size());
}

}  // namespace gnomos
