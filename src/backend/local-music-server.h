// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <memory>
#include <string>

#include <requestbroker.h>

namespace gnomos
{

class LocalLibrary;

// Serves LocalLibrary's files to the speakers, on the HTTP listener libnoson
// already runs for Sonos' own event notifications (the same port, so if
// events reach Gnomos, a speaker can fetch a track too).
//
// libnoson ships a FileStreamer for this, but it takes a file path in the
// URL (?path=/home/...) and serves any audio file it can open to anyone on
// the network who asks. This broker takes a random per-track token instead
// and only answers for tokens LocalLibrary knows — the files in the folders
// the user picked, and files they opened explicitly.
//
//   GET/HEAD /gnomos/track/<token>.<ext>   the audio file, with Range support
//   GET/HEAD /gnomos/art/<token>           its cover (embedded or folder.jpg)
//
// The extension in the track URL isn't used for lookup; it only helps a
// speaker that guesses the format from the URL.
class LocalMusicServer : public NSROOT::RequestBroker
{
public:
  explicit LocalMusicServer(std::shared_ptr<LocalLibrary> library);
  ~LocalMusicServer() override = default;

  bool HandleRequest(handle* handle) override;
  const char* CommonName() override { return "gnomos-local"; }

  // RequestBroker's resource registry isn't used — every URL is derived
  // from a token, not registered up front.
  ResourcePtr GetResource(const std::string& title) override;
  ResourceList GetResourceList() override;
  ResourcePtr RegisterResource(const std::string& title, const std::string& description, const std::string& path,
                               NSROOT::StreamReader* delegate) override;
  void UnregisterResource(const std::string& uri) override;

  // Path part of the URLs above, to append to Player::GetControllerUri().
  static std::string TrackPath(const std::string& token, const std::string& file_path);
  static std::string ArtPath(const std::string& token);
  // True for a URL this server hands out (any host) — how a queue entry or
  // the current track is recognized as coming from this computer.
  static bool IsLocalUrl(const std::string& url);

private:
  void ServeTrack(handle* handle, const std::string& token, bool head_only);
  void ServeArt(handle* handle, const std::string& token, bool head_only);
  void Reply(handle* handle, int status);

  std::shared_ptr<LocalLibrary> library_;
  std::atomic<int> streams_{0};
};

}  // namespace gnomos
