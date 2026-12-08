// SPDX-License-Identifier: GPL-3.0-or-later
//
// GnomosWindow, continued: "This Computer" — music files on this machine,
// played on the speakers through Gnomos' own HTTP server (see
// NosonBackend::SetLocalMusicFolders()). Folders, the sidebar section's
// scan banner, opening and dropping files, its preferences page and the
// warning before closing cuts off a track this computer is serving.

#include "gnomos-window.h"
#include "i18n.h"

#include <algorithm>
#include <ctime>

#include <gdk/gdk.h>
#include <giomm/file.h>
#include <giomm/liststore.h>
#include <glib/gstdio.h>
#include <glibmm/error.h>
#include <glibmm/keyfile.h>
#include <glibmm/miscutils.h>
#include <gtkmm/button.h>
#include <gtkmm/droptarget.h>
#include <gtkmm/filedialog.h>
#include <gtkmm/filefilter.h>

#include "window-helpers.h"

namespace gnomos
{

namespace
{

constexpr const char* kLocalGroup = "local_music";
constexpr const char* kFoldersKey = "folders";

std::vector<std::string> DefaultLocalMusicFolders()
{
  std::string music = Glib::get_user_special_dir(Glib::UserDirectory::MUSIC);
  if (!music.empty() && g_file_test(music.c_str(), G_FILE_TEST_IS_DIR))
    return {music};
  return {};
}

std::string FolderDisplayName(const std::string& path)
{
  std::string name = Glib::path_get_basename(path);
  return name.empty() ? path : name;
}

// Inside Flatpak a folder picked in the file dialog arrives as a document
// portal path (/run/user/1000/doc/1a2b3c/Music). Its last component is
// still the real folder name; the rest means nothing to the user.
std::string FolderDisplayPath(const std::string& path)
{
  if (path.rfind("/run/user/", 0) == 0 && path.find("/doc/") != std::string::npos)
    return _("Shared with Gnomos through the file chooser");
  std::string home = Glib::get_home_dir();
  if (!home.empty() && path.compare(0, home.size(), home) == 0)
    return "~" + path.substr(home.size());
  return path;
}

}  // namespace

void GnomosWindow::LoadLocalMusicFolders()
{
  std::vector<std::string> folders;
  bool configured = false;
  auto keyfile = Glib::KeyFile::create();
  try
  {
    if (keyfile->load_from_file(StateFilePath()) && keyfile->has_key(kLocalGroup, kFoldersKey))
    {
      configured = true;
      for (const Glib::ustring& folder : keyfile->get_string_list(kLocalGroup, kFoldersKey))
        if (!folder.empty())
          folders.push_back(folder.raw());
    }
  }
  catch (const Glib::Error&)
  {
    // first launch or unreadable file — fall back to the default below
  }
  if (!configured)
    folders = DefaultLocalMusicFolders();

  local_music_folders_ = folders;
  backend_->SetLocalMusicFolders(folders);
  // With an index from the last run the library is usable right away; the
  // start-up rescan then only catches up on changes and needs no banner.
  local_music_generation_shown_ = backend_->GetLocalMusicStatus().generation;
  if (!folders.empty())
    backend_->RescanLocalMusicAsync(backend_->GetLocalMusicStatus().track_count > 0);
  RebuildLibraryNavEntries();

  // Picking up added and deleted albums while Gnomos runs. inotify would
  // only see changes made on this computer, not on a network share (the
  // usual home of a big collection), and a rescan of an unchanged
  // collection only stats files: a few seconds for 15,000 tracks over SMB.
  // So: every ten minutes, when the window comes back to the front, and
  // when a "This Computer" list is opened (NosonBackend::BrowseLibraryAsync()).
  local_rescan_timer_connection_ = Glib::signal_timeout().connect_seconds(
      [this] {
        backend_->MaybeRescanLocalMusic(9 * 60);
        return true;
      },
      10 * 60);
  property_is_active().signal_changed().connect([this] {
    if (is_active())
      backend_->MaybeRescanLocalMusic(60);
  });
}

void GnomosWindow::SetLocalMusicFolders(std::vector<std::string> folders)
{
  local_music_folders_ = folders;

  const std::string dir = Glib::build_filename(Glib::get_user_config_dir(), "gnomos");
  g_mkdir_with_parents(dir.c_str(), 0700);
  auto keyfile = Glib::KeyFile::create();
  try
  {
    keyfile->load_from_file(StateFilePath());
  }
  catch (const Glib::Error&)
  {
    // fine — first launch, nothing to preserve
  }
  std::vector<Glib::ustring> list(folders.begin(), folders.end());
  keyfile->set_string_list(kLocalGroup, kFoldersKey, list);
  try
  {
    keyfile->save_to_file(StateFilePath());
  }
  catch (const Glib::Error&)
  {
    // non-fatal — the folders just won't be remembered next launch
  }

  backend_->SetLocalMusicFolders(folders);
  // Also with an empty list: the scan then empties the index, so tracks
  // from a removed folder stop being served right away.
  backend_->RescanLocalMusicAsync();
  RebuildLibraryNavEntries();
  RefreshOpenSettingsDialog();
}

bool GnomosWindow::IsBrowsingLocalMusic() const
{
  return !library_stack_.empty() && IsLocalObjectId(library_stack_.back().first);
}

void GnomosWindow::UpdateLocalMusicBanner()
{
  LocalMusicStatus status = backend_->GetLocalMusicStatus();
  std::string text;
  if (status.scanning && !status.quiet && IsBrowsingLocalMusic())
  {
    text = status.total > 0
               ? Format(_("Reading your music folders… %u of %u files"), status.done, status.total)
               : std::string(_("Looking for music files…"));
  }
  library_view_.SetBanner(text);
}

void GnomosWindow::OnLocalMusicChanged()
{
  LocalMusicStatus status = backend_->GetLocalMusicStatus();
  UpdateLocalMusicBanner();

  // A finished scan that changed something changes what a "This Computer"
  // level shows; reload the one on screen (quietly, without the loading
  // placeholder — the old content is still right apart from the changes).
  // A background rescan that found nothing leaves the view alone, scroll
  // position included.
  if (local_scan_was_running_ && !status.scanning && status.generation != local_music_generation_shown_ &&
      IsBrowsingLocalMusic() &&
      adw_view_stack_get_visible_child_name(ADW_VIEW_STACK(view_stack_)) == std::string("library"))
  {
    local_music_generation_shown_ = status.generation;
    backend_->BrowseLibraryAsync(library_stack_.back().first);
  }
  local_scan_was_running_ = status.scanning;
}

void GnomosWindow::ShowOpenLocalFilesDialog()
{
  // Without a speaker there is nobody to play the files to, and picking
  // them first only to have nothing happen would look broken.
  if (!backend_->HasPlayer())
  {
    ShowToast(_("Choose a room first to play files from this computer"));
    return;
  }
  auto file_dialog = Gtk::FileDialog::create();
  file_dialog->set_title(_("Play Local Files"));
  file_dialog->set_accept_label(_("Play"));
  auto filters = Gio::ListStore<Gtk::FileFilter>::create();
  auto audio = Gtk::FileFilter::create();
  audio->set_name(_("Music Files"));
  for (const char* pattern : {"*.flac", "*.mp3", "*.ogg", "*.oga", "*.m4a", "*.m4b", "*.wav", "*.aif", "*.aiff"})
    audio->add_suffix(pattern + 2);
  filters->append(audio);
  file_dialog->set_filters(filters);
  file_dialog->set_default_filter(audio);
  std::string music = Glib::get_user_special_dir(Glib::UserDirectory::MUSIC);
  if (!music.empty())
    file_dialog->set_initial_folder(Gio::File::create_for_path(music));

  file_dialog->open_multiple(*this, [this, file_dialog](Glib::RefPtr<Gio::AsyncResult>& result) {
    std::vector<Glib::RefPtr<Gio::File>> files;
    try
    {
      files = file_dialog->open_multiple_finish(result);
    }
    catch (const Glib::Error&)
    {
      return;  // cancelled
    }
    std::vector<std::string> paths;
    for (const auto& file : files)
      if (file && !file->get_path().empty())
        paths.push_back(file->get_path());
    if (!paths.empty())
      // "Open" in a music player means: play this now. Dropping files is
      // the way to queue them instead (AskHowToPlayFiles()).
      backend_->PlayLocalFilesAsync(std::move(paths), LocalPlayMode::Now);
  });
}

void GnomosWindow::AskHowToPlayFiles(std::vector<std::string> paths)
{
  if (paths.empty())
    return;
  if (!backend_->HasPlayer())
  {
    ShowToast(_("Choose a room first to play files from this computer"));
    return;
  }
  std::sort(paths.begin(), paths.end());
  const unsigned count = static_cast<unsigned>(paths.size());
  std::string heading = count == 1 ? Format(_("Play “%s”?"), Glib::path_get_basename(paths.front()).c_str())
                                   : Format(ngettext("Play %u File?", "Play %u Files?", count), count);
  std::string zone = backend_->GetCurrentZoneName();
  std::string body = zone.empty() ? std::string() : Format(_("On “%s”"), zone.c_str());

  AdwDialog* dialog = adw_alert_dialog_new(heading.c_str(), body.empty() ? nullptr : body.c_str());
  AdwAlertDialog* alert = ADW_ALERT_DIALOG(dialog);
  adw_alert_dialog_add_responses(alert, "cancel", _("Cancel"), "queue", _("Add to Queue"), "next", _("Play Next"),
                                 "now", _("Play Now"), nullptr);
  adw_alert_dialog_set_response_appearance(alert, "now", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response(alert, "now");
  adw_alert_dialog_set_close_response(alert, "cancel");
  adw_alert_dialog_set_prefer_wide_layout(alert, true);

  auto* callback = new std::function<void(std::string)>([this, paths = std::move(paths)](std::string response) {
    if (response == "now")
      backend_->PlayLocalFilesAsync(paths, LocalPlayMode::Now);
    else if (response == "next")
      backend_->PlayLocalFilesAsync(paths, LocalPlayMode::Next);
    else if (response == "queue")
      backend_->PlayLocalFilesAsync(paths, LocalPlayMode::Queue);
  });
  g_signal_connect(dialog, "response", G_CALLBACK(OnConfirmDialogResponse), callback);
  adw_dialog_present(dialog, GTK_WIDGET(gobj()));
}

void GnomosWindow::SetupLocalFileDrop()
{
  // Files from Nautilus & co. arrive as a GdkFileList. The queue's own
  // row-reordering drops carry a plain int, so the two never compete.
  auto drop = Gtk::DropTarget::create(GDK_TYPE_FILE_LIST, Gdk::DragAction::COPY);
  drop->signal_drop().connect(
      [this](const Glib::ValueBase& value, double, double) -> bool {
        if (G_VALUE_TYPE(value.gobj()) != GDK_TYPE_FILE_LIST)
          return false;
        auto* list = static_cast<GdkFileList*>(g_value_get_boxed(value.gobj()));
        std::vector<std::string> paths;
        GSList* files = list ? gdk_file_list_get_files(list) : nullptr;
        for (GSList* l = files; l; l = l->next)
        {
          gchar* path = g_file_get_path(G_FILE(l->data));
          if (path)
          {
            if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
              paths.push_back(path);
            g_free(path);
          }
        }
        g_slist_free(files);
        if (paths.empty())
          return false;
        // Deferred: a modal dialog from inside the drop handler would
        // keep the drag source (the file manager) waiting.
        Glib::signal_idle().connect_once([this, paths] { AskHowToPlayFiles(paths); });
        return true;
      },
      false);
  add_controller(drop);
}

GtkWidget* GnomosWindow::BuildLocalMusicSettingsPage()
{
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_description(
      ADW_PREFERENCES_PAGE(page),
      _("Music in these folders appears under “This Computer” in the sidebar. Gnomos hands the files to your speakers itself, so they play only while Gnomos is running and this computer is awake."));

  // --- Folders ---
  GtkWidget* folders_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(folders_group), _("Music Folders"));
  for (const std::string& folder : local_music_folders_)
  {
    GtkWidget* row = adw_action_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), FolderDisplayName(folder).c_str());
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), FolderDisplayPath(folder).c_str());
    GtkWidget* icon = gtk_image_new_from_icon_name("folder-music-symbolic");
    adw_action_row_add_prefix(ADW_ACTION_ROW(row), icon);
    auto* remove = Gtk::make_managed<Gtk::Button>();
    remove->set_icon_name("user-trash-symbolic");
    remove->set_tooltip_text(_("Remove Folder"));
    remove->add_css_class("flat");
    remove->set_valign(Gtk::Align::CENTER);
    remove->signal_clicked().connect([this, folder] {
      std::vector<std::string> folders = local_music_folders_;
      folders.erase(std::remove(folders.begin(), folders.end(), folder), folders.end());
      SetLocalMusicFolders(std::move(folders));
    });
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), GTK_WIDGET(remove->gobj()));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(folders_group), row);
  }

  GtkWidget* add_row = adw_button_row_new();
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add_row), _("Add Folder…"));
  adw_button_row_set_start_icon_name(ADW_BUTTON_ROW(add_row), "list-add-symbolic");
  auto* add_callback = new std::function<void()>([this] {
    auto file_dialog = Gtk::FileDialog::create();
    file_dialog->set_title(_("Add Music Folder"));
    file_dialog->set_accept_label(_("Add"));
    Gtk::Window* parent = this;
    file_dialog->select_folder(*parent, [this, file_dialog](Glib::RefPtr<Gio::AsyncResult>& result) {
      Glib::RefPtr<Gio::File> folder;
      try
      {
        folder = file_dialog->select_folder_finish(result);
      }
      catch (const Glib::Error&)
      {
        return;  // cancelled
      }
      if (!folder || folder->get_path().empty())
        return;
      std::string path = folder->get_path();
      std::vector<std::string> folders = local_music_folders_;
      // A folder inside one already listed (or the other way round) would
      // list every track twice.
      for (const std::string& existing : folders)
      {
        if (path == existing || path.rfind(existing + "/", 0) == 0)
        {
          ShowToast(Format(_("“%s” is already part of your music folders"), FolderDisplayName(path).c_str()));
          return;
        }
      }
      folders.erase(std::remove_if(folders.begin(), folders.end(),
                                   [&path](const std::string& f) { return f.rfind(path + "/", 0) == 0; }),
                    folders.end());
      folders.push_back(path);
      SetLocalMusicFolders(std::move(folders));
    });
  });
  g_signal_connect_data(add_row, "activated", G_CALLBACK(OnButtonRowActivated), add_callback, DeleteVoidCallback,
                        static_cast<GConnectFlags>(0));
  adw_preferences_group_add(ADW_PREFERENCES_GROUP(folders_group), add_row);
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(folders_group));

  // --- Index ---
  GtkWidget* index_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(index_group), _("Index"));
  GtkWidget* rescan_row = adw_action_row_new();
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(rescan_row), _("Rescan Folders"));
  auto update_status = [this, rescan_row] {
    LocalMusicStatus status = backend_->GetLocalMusicStatus();
    std::string text;
    if (status.scanning)
      text = status.total > 0 ? Format(_("Reading… %u of %u files"), status.done, status.total)
                              : std::string(_("Looking for music files…"));
    else if (status.finished_at == 0)
      text = _("Not read yet");
    else
    {
      char when[64] = "";
      time_t t = static_cast<time_t>(status.finished_at);
      struct tm local_tm;
      localtime_r(&t, &local_tm);
      strftime(when, sizeof(when), "%x %H:%M", &local_tm);
      text = Format(ngettext("%u track · last read %s", "%u tracks · last read %s", status.track_count),
                    status.track_count, when);
    }
    adw_action_row_set_subtitle(ADW_ACTION_ROW(rescan_row), text.c_str());
  };
  update_status();
  local_settings_status_connection_.disconnect();
  local_settings_status_connection_ = backend_->signal_local_music_changed().connect(update_status);
  auto* rescan_button = Gtk::make_managed<Gtk::Button>();
  rescan_button->set_icon_name("view-refresh-symbolic");
  rescan_button->set_tooltip_text(_("Rescan Now"));
  rescan_button->add_css_class("flat");
  rescan_button->set_valign(Gtk::Align::CENTER);
  rescan_button->set_sensitive(!local_music_folders_.empty());
  rescan_button->signal_clicked().connect([this] { backend_->RescanLocalMusicAsync(); });
  adw_action_row_add_suffix(ADW_ACTION_ROW(rescan_row), GTK_WIDGET(rescan_button->gobj()));
  adw_preferences_group_add(ADW_PREFERENCES_GROUP(index_group), rescan_row);
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(index_group));
  return page;
}

bool GnomosWindow::ConfirmCloseWithLocalMusic()
{
  if (local_close_confirmed_)
    return true;
  NowPlaying np = backend_->GetNowPlaying();
  if (!np.valid || np.state != TransportState::Playing || !np.from_this_computer)
    return true;

  AdwDialog* dialog = adw_alert_dialog_new(
      _("Stop Music From This Computer?"),
      _("The track playing now comes from this computer. It stops when Gnomos quits. Keep Gnomos running in the background to keep it playing."));
  AdwAlertDialog* alert = ADW_ALERT_DIALOG(dialog);
  adw_alert_dialog_add_responses(alert, "cancel", _("Cancel"), "quit", _("Quit"), "background",
                                 _("Keep Running"), nullptr);
  adw_alert_dialog_set_response_appearance(alert, "quit", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_response_appearance(alert, "background", ADW_RESPONSE_SUGGESTED);
  adw_alert_dialog_set_default_response(alert, "background");
  adw_alert_dialog_set_close_response(alert, "cancel");
  auto* callback = new std::function<void(std::string)>([this](std::string response) {
    if (response == "quit")
    {
      local_close_confirmed_ = true;
      close();
    }
    else if (response == "background")
    {
      // Just this once — the setting itself stays as the user chose it.
      quitting_ = false;
      keep_running_once_ = true;
      close();
    }
  });
  g_signal_connect(dialog, "response", G_CALLBACK(OnConfirmDialogResponse), callback);
  adw_dialog_present(dialog, GTK_WIDGET(gobj()));
  return false;
}

}  // namespace gnomos
