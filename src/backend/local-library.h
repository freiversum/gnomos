// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace gnomos
{

// Music files on this computer ("This Computer" in the sidebar).
//
// Sonos speakers can't read files from the computer Gnomos runs on, so
// Gnomos serves them itself over HTTP (LocalMusicServer) and hands the
// speaker an http:// URL, the way it would a radio stream. This class is
// the part without any network or GTK: it walks the configured folders,
// reads tags with TagLib and keeps an index on disk, so the next start
// only has to re-read files whose size or modification time changed.
//
// Every track carries a random token. The HTTP server only answers for
// tokens it finds here, never for a path in the URL — a speaker (or any
// other machine on the LAN) can fetch exactly the files in the configured
// folders, nothing else. Tokens are stored in the index and survive a
// restart, so a queue built yesterday still plays as long as the file is
// still there.
//
// Thread safety: every public method locks mutex_; Scan() builds the new
// track list without holding it and swaps it in at the end.
struct LocalTrack
{
  std::string path;
  std::string token;
  int64_t mtime = 0;
  int64_t size = 0;
  std::string title;
  std::string artist;
  std::string album_artist;
  std::string album;
  std::string genre;
  unsigned track_number = 0;
  unsigned disc_number = 0;
  unsigned year = 0;
  unsigned duration = 0;  // seconds
  std::string mime;       // what the HTTP server sends as Content-Type
  bool has_embedded_art = false;
  std::string folder_art;  // cover.jpg & co. next to the file, empty if none

  bool HasArt() const { return has_embedded_art || !folder_art.empty(); }
  // Title, falling back to the file name without extension.
  std::string DisplayTitle() const;
  // Album artist, then artist, then empty.
  std::string DisplayAlbumArtist() const;
};

struct LocalAlbum
{
  std::string id;  // stable within one index, used in object ids
  std::string title;
  std::string artist;
  unsigned year = 0;
  unsigned track_count = 0;
  std::string art_token;  // token of a track whose art stands for the album
};

struct LocalArtist
{
  std::string id;
  std::string name;
  unsigned album_count = 0;
  std::string art_token;
};

struct LocalFolderListing
{
  std::vector<std::string> subfolders;  // absolute paths, sorted
  std::vector<LocalTrack> tracks;        // sorted by file name
};

struct LocalScanStatus
{
  bool running = false;
  unsigned done = 0;
  unsigned total = 0;
  unsigned track_count = 0;  // tracks in the index once the scan finished
  int64_t finished_at = 0;   // unix time of the last finished scan, 0 = never
  // Goes up whenever a scan changed what browsing shows (tracks, tags,
  // covers). Scans that found nothing new leave it alone, so a view only
  // needs reloading when it moved.
  uint64_t generation = 0;
};

class LocalLibrary
{
public:
  // index_path: where the index lives between runs (a plain text file).
  explicit LocalLibrary(std::string index_path);

  void SetFolders(std::vector<std::string> folders);
  std::vector<std::string> GetFolders() const;

  // Reads the index written by an earlier Scan(). Cheap; call once at start.
  void Load();

  // Walks every configured folder, re-reads tags of new or changed files and
  // drops tracks whose file is gone. Blocking — run it on a worker thread.
  // progress (may be empty) is called from that same thread. Returns false
  // if cancelled before finishing; the old index stays in place then.
  bool Scan(const std::function<void(unsigned done, unsigned total)>& progress, const std::atomic<bool>& cancel);

  LocalScanStatus GetScanStatus() const;
  bool IsEmpty() const;

  std::vector<LocalArtist> Artists() const;
  std::vector<LocalAlbum> Albums() const;
  std::vector<LocalAlbum> AlbumsByArtist(const std::string& artist_id) const;
  std::vector<LocalTrack> AlbumTracks(const std::string& album_id) const;
  std::vector<LocalTrack> AllTracks() const;
  // Every track below a folder, recursively, in folder/file-name order —
  // what "play this folder" queues.
  std::vector<LocalTrack> TracksBelow(const std::string& folder) const;
  LocalFolderListing ListFolder(const std::string& folder) const;
  bool FindTrack(const std::string& token, LocalTrack& out) const;
  std::string ArtistName(const std::string& artist_id) const;
  std::string AlbumTitle(const std::string& album_id) const;

  // A file opened with "Play Local Files…" or dropped onto the window —
  // possibly outside every configured folder (a document-portal path inside
  // Flatpak). Reads its tags right away and makes it servable for the rest
  // of this session (not stored in the index). Reuses the index entry and
  // its token if the file is part of the library. Returns false for a file
  // that isn't a supported audio format.
  bool AddSingleFile(const std::string& path, LocalTrack& out);

  // Cover image for a track token: embedded picture first, then the image
  // file next to it. Returns false if there is none.
  bool ReadArt(const std::string& token, std::string& data, std::string& mime) const;

  // MIME type the HTTP server sends for a supported file, or empty for a
  // file that isn't one.
  static std::string MimeForPath(const std::string& path);

private:
  bool ReadTags(const std::string& path, LocalTrack& track) const;
  static std::string NewToken();
  static std::string FindFolderArt(const std::string& dir, std::map<std::string, std::string>& cache);
  void SaveLocked() const;
  void RebuildDerivedLocked();

  const std::string index_path_;
  mutable std::mutex mutex_;
  std::vector<std::string> folders_;
  std::vector<LocalTrack> tracks_;
  std::map<std::string, size_t> by_token_;  // token -> index into tracks_
  std::map<std::string, LocalTrack> single_files_;  // token -> track, session only
  LocalScanStatus status_;

  // Derived from tracks_ by RebuildDerivedLocked(), so browsing never
  // regroups thousands of tracks.
  std::vector<LocalAlbum> albums_;
  std::map<std::string, std::vector<size_t>> album_tracks_;  // album id -> track indices
  std::vector<LocalArtist> artists_;
  std::map<std::string, std::vector<size_t>> artist_albums_;  // artist id -> indices into albums_
};

}  // namespace gnomos
