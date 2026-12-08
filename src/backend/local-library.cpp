// SPDX-License-Identifier: GPL-3.0-or-later
#include "local-library.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <sstream>
#include <unordered_map>

#include <glib.h>
#include <glib/gstdio.h>

#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>
#include <taglib/vorbisfile.h>

namespace fs = std::filesystem;

namespace gnomos
{

namespace
{

constexpr const char* kIndexMagic = "GNOMOS-LOCAL-LIBRARY 1";
constexpr unsigned kTrackFieldCount = 16;

std::string Lower(const std::string& s)
{
  gchar* folded = g_utf8_casefold(s.c_str(), -1);
  std::string out = folded ? folded : s;
  g_free(folded);
  return out;
}

// Sort key that puts "älter" next to "alter" and ignores case, the way a
// file manager orders names (g_utf8_collate_key_for_filename also sorts
// "Track 2" before "Track 10").
std::string CollateKey(const std::string& s)
{
  gchar* folded = g_utf8_casefold(s.c_str(), -1);
  gchar* key = g_utf8_collate_key_for_filename(folded ? folded : s.c_str(), -1);
  std::string out = key ? key : s;
  g_free(key);
  g_free(folded);
  return out;
}

std::string HashId(const std::string& s)
{
  // FNV-1a, 64 bit — only needs to be stable and unlikely to collide
  // within one music collection, not cryptographic.
  uint64_t h = 1469598103934665603ULL;
  for (unsigned char c : s)
  {
    h ^= c;
    h *= 1099511628211ULL;
  }
  char buf[17];
  snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

std::string Escape(const std::string& s)
{
  std::string out;
  out.reserve(s.size());
  for (char c : s)
  {
    switch (c)
    {
    case '\\': out += "\\\\"; break;
    case '\t': out += "\\t"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    default: out += c;
    }
  }
  return out;
}

std::string Unescape(const std::string& s)
{
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i)
  {
    if (s[i] == '\\' && i + 1 < s.size())
    {
      char n = s[++i];
      out += n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n;
    }
    else
    {
      out += s[i];
    }
  }
  return out;
}

std::vector<std::string> SplitTabs(const std::string& line)
{
  std::vector<std::string> fields;
  size_t start = 0;
  while (true)
  {
    size_t tab = line.find('\t', start);
    fields.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
    if (tab == std::string::npos)
      break;
    start = tab + 1;
  }
  return fields;
}

unsigned ToUnsigned(const std::string& s)
{
  // "3/12" (track 3 of 12) is how DISCNUMBER/TRACKNUMBER often come.
  return static_cast<unsigned>(std::strtoul(s.c_str(), nullptr, 10));
}

std::string Extension(const std::string& path)
{
  std::string ext = fs::path(path).extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
  return ext;
}

std::string Trim(const std::string& s)
{
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos)
    return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

std::string ImageMimeForPath(const std::string& path)
{
  std::string ext = Extension(path);
  if (ext == ".png")
    return "image/png";
  return "image/jpeg";
}

std::string ParentDir(const std::string& path)
{
  return fs::path(path).parent_path().string();
}

}  // namespace

std::string LocalTrack::DisplayTitle() const
{
  if (!title.empty())
    return title;
  return fs::path(path).stem().string();
}

std::string LocalTrack::DisplayAlbumArtist() const
{
  return album_artist.empty() ? artist : album_artist;
}

LocalLibrary::LocalLibrary(std::string index_path)
: index_path_(std::move(index_path))
{
}

void LocalLibrary::SetFolders(std::vector<std::string> folders)
{
  std::lock_guard<std::mutex> lock(mutex_);
  folders_ = std::move(folders);
}

std::vector<std::string> LocalLibrary::GetFolders() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return folders_;
}

std::string LocalLibrary::MimeForPath(const std::string& path)
{
  // Formats every Sonos generation plays natively, so nothing ever needs
  // transcoding. Ogg Opus is left out on purpose: older speakers can't
  // play it (see ReadTags() for the matching Vorbis-only check).
  static const std::unordered_map<std::string, std::string> kMimes = {
      {".flac", "audio/flac"}, {".mp3", "audio/mpeg"},     {".ogg", "application/ogg"},
      {".oga", "application/ogg"}, {".m4a", "audio/mp4"}, {".m4b", "audio/mp4"},
      {".wav", "audio/wav"},   {".aif", "audio/aiff"},    {".aiff", "audio/aiff"},
  };
  auto it = kMimes.find(Extension(path));
  return it == kMimes.end() ? std::string() : it->second;
}

std::string LocalLibrary::NewToken()
{
  static std::mutex rng_mutex;
  static std::random_device device;
  std::lock_guard<std::mutex> lock(rng_mutex);
  char buf[33];
  for (int i = 0; i < 4; ++i)
    snprintf(buf + i * 8, 9, "%08x", static_cast<unsigned>(device()));
  return std::string(buf, 32);
}

bool LocalLibrary::ReadTags(const std::string& path, LocalTrack& track) const
{
  track.mime = MimeForPath(path);
  if (track.mime.empty())
    return false;

  TagLib::FileRef file(path.c_str(), true, TagLib::AudioProperties::Fast);
  if (file.isNull())
    return false;
  // ".ogg" can hold Opus or FLAC too; only Vorbis is safe on every speaker.
  if (track.mime == "application/ogg" && !dynamic_cast<TagLib::Ogg::Vorbis::File*>(file.file()))
    return false;

  if (TagLib::Tag* tag = file.tag())
  {
    track.title = Trim(tag->title().to8Bit(true));
    track.artist = Trim(tag->artist().to8Bit(true));
    track.album = Trim(tag->album().to8Bit(true));
    track.genre = Trim(tag->genre().to8Bit(true));
    track.year = tag->year();
    track.track_number = tag->track();
  }
  TagLib::PropertyMap props = file.properties();
  for (const char* key : {"ALBUMARTIST", "ALBUM ARTIST"})
  {
    auto it = props.find(key);
    if (it != props.end() && !it->second.isEmpty())
    {
      track.album_artist = Trim(it->second.front().to8Bit(true));
      break;
    }
  }
  auto disc = props.find("DISCNUMBER");
  if (disc != props.end() && !disc->second.isEmpty())
    track.disc_number = ToUnsigned(disc->second.front().to8Bit(true));
  if (TagLib::AudioProperties* audio = file.audioProperties())
    track.duration = static_cast<unsigned>(std::max(0, audio->lengthInSeconds()));
  track.has_embedded_art = file.complexPropertyKeys().contains("PICTURE");
  return true;
}

std::string LocalLibrary::FindFolderArt(const std::string& dir, std::map<std::string, std::string>& cache)
{
  auto cached = cache.find(dir);
  if (cached != cache.end())
    return cached->second;

  // Same names most players look for, in this order of preference.
  static const std::vector<std::string> kNames = {"cover", "folder", "front", "album", "albumart"};
  std::string best;
  size_t best_rank = kNames.size();
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec))
  {
    std::error_code type_ec;
    if (!entry.is_regular_file(type_ec))
      continue;
    std::string ext = Extension(entry.path().string());
    if (ext != ".jpg" && ext != ".jpeg" && ext != ".png")
      continue;
    std::string stem = Lower(entry.path().stem().string());
    for (size_t rank = 0; rank < best_rank; ++rank)
    {
      if (stem == kNames[rank])
      {
        best = entry.path().string();
        best_rank = rank;
        break;
      }
    }
  }
  cache[dir] = best;
  return best;
}

void LocalLibrary::Load()
{
  std::ifstream in(index_path_);
  if (!in)
    return;
  std::string line;
  if (!std::getline(in, line) || line != kIndexMagic)
    return;

  std::vector<LocalTrack> tracks;
  int64_t finished_at = 0;
  while (std::getline(in, line))
  {
    std::vector<std::string> f = SplitTabs(line);
    if (f.size() == 2 && f[0] == "finished_at")
    {
      finished_at = std::strtoll(f[1].c_str(), nullptr, 10);
      continue;
    }
    if (f.size() != kTrackFieldCount)
      continue;
    LocalTrack t;
    t.path = Unescape(f[0]);
    t.token = f[1];
    t.mtime = std::strtoll(f[2].c_str(), nullptr, 10);
    t.size = std::strtoll(f[3].c_str(), nullptr, 10);
    t.title = Unescape(f[4]);
    t.artist = Unescape(f[5]);
    t.album_artist = Unescape(f[6]);
    t.album = Unescape(f[7]);
    t.genre = Unescape(f[8]);
    t.track_number = ToUnsigned(f[9]);
    t.disc_number = ToUnsigned(f[10]);
    t.year = ToUnsigned(f[11]);
    t.duration = ToUnsigned(f[12]);
    t.mime = f[13];
    t.has_embedded_art = f[14] == "1";
    t.folder_art = Unescape(f[15]);
    if (t.path.empty() || t.token.size() != 32 || t.mime.empty())
      continue;
    tracks.push_back(std::move(t));
  }

  std::lock_guard<std::mutex> lock(mutex_);
  tracks_ = std::move(tracks);
  status_.finished_at = finished_at;
  status_.track_count = static_cast<unsigned>(tracks_.size());
  RebuildDerivedLocked();
}

void LocalLibrary::SaveLocked() const
{
  gchar* dir = g_path_get_dirname(index_path_.c_str());
  g_mkdir_with_parents(dir, 0700);
  g_free(dir);

  // Written next to the real file and renamed over it, so a crash halfway
  // through never leaves a truncated index (which would cost every token).
  const std::string tmp_path = index_path_ + ".tmp";
  {
    std::ofstream out(tmp_path, std::ios::trunc);
    if (!out)
      return;
    out << kIndexMagic << '\n';
    out << "finished_at\t" << status_.finished_at << '\n';
    for (const LocalTrack& t : tracks_)
    {
      out << Escape(t.path) << '\t' << t.token << '\t' << t.mtime << '\t' << t.size << '\t' << Escape(t.title)
          << '\t' << Escape(t.artist) << '\t' << Escape(t.album_artist) << '\t' << Escape(t.album) << '\t'
          << Escape(t.genre) << '\t' << t.track_number << '\t' << t.disc_number << '\t' << t.year << '\t'
          << t.duration << '\t' << t.mime << '\t' << (t.has_embedded_art ? "1" : "0") << '\t'
          << Escape(t.folder_art) << '\n';
    }
    if (!out)
      return;
  }
  g_rename(tmp_path.c_str(), index_path_.c_str());
}

bool LocalLibrary::Scan(const std::function<void(unsigned done, unsigned total)>& progress,
                        const std::atomic<bool>& cancel)
{
  std::vector<std::string> folders;
  std::unordered_map<std::string, LocalTrack> previous;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    folders = folders_;
    for (const LocalTrack& t : tracks_)
      previous.emplace(t.path, t);
    status_.running = true;
    status_.done = 0;
    status_.total = 0;
  }
  auto finish_status = [this](bool ok) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_.running = false;
    if (ok)
    {
      status_.finished_at = static_cast<int64_t>(time(nullptr));
      status_.track_count = static_cast<unsigned>(tracks_.size());
    }
  };

  // 1. Find candidate files. Symlinked folders aren't followed:
  // std::filesystem has no loop detection, and a link back up the tree
  // would never end.
  struct Candidate
  {
    std::string path;
    int64_t mtime;
    int64_t size;
  };
  std::vector<Candidate> candidates;
  std::set<std::string> seen;
  // Folders that couldn't be read to the end — a network share that is
  // offline or dropped out halfway. Their tracks stay as they were instead
  // of vanishing (with every token) until the share is back.
  std::vector<std::string> incomplete;
  for (const std::string& folder : folders)
  {
    std::error_code ec;
    fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec);
    if (ec)
    {
      incomplete.push_back(folder);
      continue;
    }
    for (; it != fs::recursive_directory_iterator(); it.increment(ec))
    {
      if (ec)
      {
        incomplete.push_back(folder);
        break;
      }
      if (cancel)
      {
        finish_status(false);
        return false;
      }
      // Hidden folders (.git, .Trash-1000, ...) never hold the collection.
      const std::string name = it->path().filename().string();
      if (!name.empty() && name[0] == '.')
      {
        std::error_code dir_ec;
        if (it->is_directory(dir_ec))
          it.disable_recursion_pending();
        continue;
      }
      std::error_code file_ec;
      if (!it->is_regular_file(file_ec))
        continue;
      std::string path = it->path().string();
      if (MimeForPath(path).empty() || !seen.insert(path).second)
        continue;
      GStatBuf st;
      if (g_stat(path.c_str(), &st) != 0)
        continue;
      candidates.push_back({path, static_cast<int64_t>(st.st_mtime), static_cast<int64_t>(st.st_size)});
    }
  }

  // 2. Reuse unchanged entries (and every token), read tags of the rest.
  const unsigned total = static_cast<unsigned>(candidates.size());
  {
    std::lock_guard<std::mutex> lock(mutex_);
    status_.total = total;
  }
  std::map<std::string, std::string> art_cache;
  std::vector<LocalTrack> tracks;
  tracks.reserve(candidates.size());
  unsigned done = 0;
  // Anything a browse would show differently: a file read anew, a cover
  // file that came or went, a track that disappeared (checked below).
  bool changed = false;
  for (const Candidate& c : candidates)
  {
    if (cancel)
    {
      finish_status(false);
      return false;
    }
    auto old = previous.find(c.path);
    if (old != previous.end() && old->second.mtime == c.mtime && old->second.size == c.size)
    {
      LocalTrack t = old->second;
      // Cover files come and go independently of the music file itself.
      if (!t.has_embedded_art)
      {
        t.folder_art = FindFolderArt(ParentDir(t.path), art_cache);
        if (t.folder_art != old->second.folder_art)
          changed = true;
      }
      tracks.push_back(std::move(t));
    }
    else
    {
      LocalTrack t;
      t.path = c.path;
      t.mtime = c.mtime;
      t.size = c.size;
      // A file that isn't playable (Opus in .ogg, broken) is tried again on
      // every scan but changes nothing; one that was in the index and no
      // longer reads shows up in the track count below.
      if (ReadTags(c.path, t))
      {
        changed = true;
        t.token = old != previous.end() ? old->second.token : NewToken();
        if (!t.has_embedded_art)
          t.folder_art = FindFolderArt(ParentDir(t.path), art_cache);
        tracks.push_back(std::move(t));
      }
    }
    ++done;
    if (done % 25 == 0 || done == total)
    {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.done = done;
      }
      if (progress)
        progress(done, total);
    }
  }

  for (const std::string& folder : incomplete)
  {
    const std::string prefix = folder.back() == '/' ? folder : folder + "/";
    for (const auto& [path, t] : previous)
      if (path.compare(0, prefix.size(), prefix) == 0 && seen.insert(path).second)
        tracks.push_back(t);
  }
  // Every kept track maps to a distinct old one, so with nothing read anew
  // the same count means the same set of tracks.
  if (tracks.size() != previous.size())
    changed = true;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    status_.running = false;
    status_.done = total;
    status_.finished_at = static_cast<int64_t>(time(nullptr));
    if (changed)
    {
      // Unchanged, the index on disk is still right — a background rescan
      // every few minutes shouldn't rewrite megabytes for nothing.
      tracks_ = std::move(tracks);
      status_.track_count = static_cast<unsigned>(tracks_.size());
      ++status_.generation;
      RebuildDerivedLocked();
      SaveLocked();
    }
  }
  if (progress)
    progress(total, total);
  return true;
}

void LocalLibrary::RebuildDerivedLocked()
{
  by_token_.clear();
  for (size_t i = 0; i < tracks_.size(); ++i)
    by_token_[tracks_[i].token] = i;

  // Albums. With an album-artist tag, album artist + album name is the
  // key, so one album spread over CD1/CD2 folders stays one album. Without
  // one, the folder is part of the key instead: grouping by track artist
  // would tear a compilation apart into one "album" per artist, and two
  // unrelated "Greatest Hits" folders must not merge into one.
  struct AlbumBuild
  {
    LocalAlbum album;
    std::vector<size_t> tracks;
    std::set<std::string> artists;
  };
  //
  // Rippers and taggers often set the album-artist tag on most tracks of an
  // album but not all (a bonus track, one re-tagged file). Such a track
  // takes the album artist of the other tracks in its folder with the same
  // album name, so the album isn't split into a big and a one-track part.
  auto title_of = [](const LocalTrack& t, const std::string& dir) {
    return t.album.empty() ? fs::path(dir).filename().string() : t.album;
  };
  std::map<std::string, std::string> folder_album_artist;  // dir + album -> album artist
  for (const LocalTrack& t : tracks_)
  {
    if (t.album_artist.empty())
      continue;
    std::string dir = ParentDir(t.path);
    folder_album_artist.emplace(dir + "\x1f" + Lower(title_of(t, dir)), t.album_artist);
  }

  std::map<std::string, AlbumBuild> builds;
  for (size_t i = 0; i < tracks_.size(); ++i)
  {
    const LocalTrack& t = tracks_[i];
    std::string dir = ParentDir(t.path);
    std::string album_title = title_of(t, dir);
    std::string album_artist = t.album_artist;
    if (album_artist.empty())
    {
      auto inherited = folder_album_artist.find(dir + "\x1f" + Lower(album_title));
      if (inherited != folder_album_artist.end())
        album_artist = inherited->second;
    }
    std::string key = !album_artist.empty() ? "aa\x1f" + Lower(album_artist) + "\x1f" + Lower(album_title)
                                             : "dir\x1f" + dir + "\x1f" + Lower(album_title);
    AlbumBuild& b = builds[key];
    if (b.tracks.empty())
    {
      b.album.id = HashId(key);
      b.album.title = album_title;
      b.album.artist = album_artist;
    }
    b.tracks.push_back(i);
    if (!t.artist.empty())
      b.artists.insert(t.artist);
    if (t.year && !b.album.year)
      b.album.year = t.year;
    if (b.album.art_token.empty() && t.HasArt())
      b.album.art_token = t.token;
  }

  albums_.clear();
  album_tracks_.clear();
  for (auto& [key, b] : builds)
  {
    if (b.album.artist.empty())
      // No album-artist tag: one shared track artist names the album;
      // several make it a compilation. "Various Artists" stays in English
      // here like a tag value would — it's data, not interface text.
      b.album.artist = b.artists.size() == 1 ? *b.artists.begin() : (b.artists.empty() ? "" : "Various Artists");
    std::sort(b.tracks.begin(), b.tracks.end(), [this](size_t x, size_t y) {
      const LocalTrack& a = tracks_[x];
      const LocalTrack& c = tracks_[y];
      if (a.disc_number != c.disc_number)
        return a.disc_number < c.disc_number;
      if (a.track_number != c.track_number)
        return a.track_number < c.track_number;
      return CollateKey(fs::path(a.path).filename().string()) < CollateKey(fs::path(c.path).filename().string());
    });
    b.album.track_count = static_cast<unsigned>(b.tracks.size());
    album_tracks_[b.album.id] = b.tracks;
    albums_.push_back(b.album);
  }
  std::sort(albums_.begin(), albums_.end(),
            [](const LocalAlbum& a, const LocalAlbum& b) { return CollateKey(a.title) < CollateKey(b.title); });

  // Artists: album artists, like the Sonos library's own Artists list.
  std::map<std::string, LocalArtist> artist_builds;
  artist_albums_.clear();
  for (size_t i = 0; i < albums_.size(); ++i)
  {
    const LocalAlbum& album = albums_[i];
    if (album.artist.empty())
      continue;
    std::string id = HashId(Lower(album.artist));
    LocalArtist& artist = artist_builds[id];
    if (artist.id.empty())
    {
      artist.id = id;
      artist.name = album.artist;
    }
    ++artist.album_count;
    if (artist.art_token.empty())
      artist.art_token = album.art_token;
    artist_albums_[id].push_back(i);
  }
  artists_.clear();
  for (auto& [id, artist] : artist_builds)
    artists_.push_back(artist);
  std::sort(artists_.begin(), artists_.end(),
            [](const LocalArtist& a, const LocalArtist& b) { return CollateKey(a.name) < CollateKey(b.name); });
  for (auto& [id, indices] : artist_albums_)
    std::sort(indices.begin(), indices.end(), [this](size_t a, size_t b) {
      if (albums_[a].year != albums_[b].year)
        return albums_[a].year < albums_[b].year;
      return CollateKey(albums_[a].title) < CollateKey(albums_[b].title);
    });
}

LocalScanStatus LocalLibrary::GetScanStatus() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return status_;
}

bool LocalLibrary::IsEmpty() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return tracks_.empty();
}

std::vector<LocalArtist> LocalLibrary::Artists() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return artists_;
}

std::vector<LocalAlbum> LocalLibrary::Albums() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return albums_;
}

std::vector<LocalAlbum> LocalLibrary::AlbumsByArtist(const std::string& artist_id) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<LocalAlbum> out;
  auto it = artist_albums_.find(artist_id);
  if (it != artist_albums_.end())
    for (size_t i : it->second)
      out.push_back(albums_[i]);
  return out;
}

std::vector<LocalTrack> LocalLibrary::AlbumTracks(const std::string& album_id) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<LocalTrack> out;
  auto it = album_tracks_.find(album_id);
  if (it != album_tracks_.end())
    for (size_t i : it->second)
      out.push_back(tracks_[i]);
  return out;
}

std::vector<LocalTrack> LocalLibrary::AllTracks() const
{
  std::vector<LocalTrack> out;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // Album by album, in album order — reads like the Sonos library's own
    // Tracks list and keeps an album's tracks together.
    for (const LocalAlbum& album : albums_)
    {
      auto it = album_tracks_.find(album.id);
      if (it != album_tracks_.end())
        for (size_t i : it->second)
          out.push_back(tracks_[i]);
    }
  }
  return out;
}

std::vector<LocalTrack> LocalLibrary::TracksBelow(const std::string& folder) const
{
  const std::string prefix = folder.empty() || folder.back() == '/' ? folder : folder + "/";
  std::vector<std::pair<std::string, LocalTrack>> keyed;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const LocalTrack& t : tracks_)
      if (t.path.compare(0, prefix.size(), prefix) == 0)
        keyed.emplace_back(CollateKey(t.path), t);
  }
  std::sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<LocalTrack> out;
  out.reserve(keyed.size());
  for (auto& [key, t] : keyed)
    out.push_back(std::move(t));
  return out;
}

LocalFolderListing LocalLibrary::ListFolder(const std::string& folder) const
{
  const std::string prefix = folder.empty() || folder.back() == '/' ? folder : folder + "/";
  std::set<std::string> subfolders;
  std::vector<LocalTrack> tracks;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const LocalTrack& t : tracks_)
    {
      if (t.path.compare(0, prefix.size(), prefix) != 0)
        continue;
      size_t slash = t.path.find('/', prefix.size());
      if (slash == std::string::npos)
        tracks.push_back(t);
      else
        subfolders.insert(t.path.substr(0, slash));
    }
  }
  LocalFolderListing listing;
  listing.subfolders.assign(subfolders.begin(), subfolders.end());
  std::sort(listing.subfolders.begin(), listing.subfolders.end(),
            [](const std::string& a, const std::string& b) { return CollateKey(a) < CollateKey(b); });
  std::sort(tracks.begin(), tracks.end(), [](const LocalTrack& a, const LocalTrack& b) {
    return CollateKey(fs::path(a.path).filename().string()) < CollateKey(fs::path(b.path).filename().string());
  });
  listing.tracks = std::move(tracks);
  return listing;
}

bool LocalLibrary::FindTrack(const std::string& token, LocalTrack& out) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = by_token_.find(token);
  if (it != by_token_.end())
  {
    out = tracks_[it->second];
    return true;
  }
  auto single = single_files_.find(token);
  if (single != single_files_.end())
  {
    out = single->second;
    return true;
  }
  return false;
}

std::string LocalLibrary::ArtistName(const std::string& artist_id) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (const LocalArtist& a : artists_)
    if (a.id == artist_id)
      return a.name;
  return "";
}

std::string LocalLibrary::AlbumTitle(const std::string& album_id) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (const LocalAlbum& a : albums_)
    if (a.id == album_id)
      return a.title;
  return "";
}

bool LocalLibrary::AddSingleFile(const std::string& path, LocalTrack& out)
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const LocalTrack& t : tracks_)
      if (t.path == path)
      {
        out = t;
        return true;
      }
    for (const auto& [token, t] : single_files_)
      if (t.path == path)
      {
        out = t;
        return true;
      }
  }

  LocalTrack t;
  t.path = path;
  GStatBuf st;
  if (g_stat(path.c_str(), &st) != 0)
    return false;
  t.mtime = static_cast<int64_t>(st.st_mtime);
  t.size = static_cast<int64_t>(st.st_size);
  if (!ReadTags(path, t))
    return false;
  if (!t.has_embedded_art)
  {
    std::map<std::string, std::string> art_cache;
    t.folder_art = FindFolderArt(ParentDir(path), art_cache);
  }
  t.token = NewToken();

  std::lock_guard<std::mutex> lock(mutex_);
  single_files_[t.token] = t;
  out = t;
  return true;
}

bool LocalLibrary::ReadArt(const std::string& token, std::string& data, std::string& mime) const
{
  LocalTrack t;
  if (!FindTrack(token, t))
    return false;

  if (t.has_embedded_art)
  {
    TagLib::FileRef file(t.path.c_str(), false);
    if (!file.isNull())
    {
      TagLib::List<TagLib::VariantMap> pictures = file.complexProperties("PICTURE");
      // Front cover if tagged as such, otherwise whatever comes first.
      const TagLib::VariantMap* chosen = nullptr;
      for (const TagLib::VariantMap& picture : pictures)
      {
        if (!chosen)
          chosen = &picture;
        auto type = picture.find("pictureType");
        if (type != picture.end() && type->second.toString() == "Front Cover")
        {
          chosen = &picture;
          break;
        }
      }
      if (chosen)
      {
        auto bytes = chosen->find("data");
        if (bytes != chosen->end())
        {
          TagLib::ByteVector v = bytes->second.toByteVector();
          if (!v.isEmpty())
          {
            data.assign(v.data(), v.size());
            auto m = chosen->find("mimeType");
            mime = m != chosen->end() ? m->second.toString().to8Bit() : std::string();
            if (mime.empty() || mime.find('/') == std::string::npos)
              mime = (v.size() > 4 && v.startsWith("\x89PNG")) ? "image/png" : "image/jpeg";
            return true;
          }
        }
      }
    }
  }

  if (!t.folder_art.empty())
  {
    gchar* contents = nullptr;
    gsize length = 0;
    if (g_file_get_contents(t.folder_art.c_str(), &contents, &length, nullptr))
    {
      data.assign(contents, length);
      g_free(contents);
      mime = ImageMimeForPath(t.folder_art);
      return true;
    }
  }
  return false;
}

}  // namespace gnomos
