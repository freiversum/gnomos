# Backlog

Open items. Shipped changes are in [CHANGELOG.md](CHANGELOG.md).

## Bugs

- [ ] **Album tile briefly shows the placeholder cover.** In a freshly logged-in
      English session (Flatpak 0.28.5, `LANGUAGE=en`), filtering the albums
      for "bread" showed the generated placeholder ("B" on purple) for about
      3 s before the real cover – in two takes in a row, even after the library
      had been loaded once. A German session shortly before showed the real
      cover immediately. Not investigated yet; suspects: cover cache or fetch
      after a new login, or a language-dependent cache key. Noticed
      2026-10-05 while recording the English demo video.
- [x] **Quit hangs after the window was backgrounded once.** With *Keep
      Running in the Background* on: close the window (Ctrl+W), start
      Gnomos again to bring it back, then Ctrl+Q does nothing and *Quit
      Gnomos* from the menu removes the window but the process stays,
      idle in `g_application_run()`. Reproduced 2026-11-30 with Flatpak
      0.28.5 in a headless GNOME session, so not caused by the local-music
      work. Suspects: the GApplication hold/window bookkeeping after
      `set_visible(false)` + `present()`, and the accelerator loss the
      `signal_map` menu-model workaround already hints at.
      Fixed 2026-11-30: gtkmm's `Gtk::Application` removes a window from
      the application when it is hidden, so after backgrounding the
      accelerators no longer reached it and `get_application()` was null,
      which skipped the `release()` on quit. The window now re-adds itself
      on `signal_show()`.

## GitHub presentation

- [ ] Social preview image with the next update: a screenshot or a designed card of the app, 1280×640 PNG (2:1), under 1 MB, keep text and key content in the centre with ~40 px margin. Keep the source in the repo (`docs/social-preview.png`). Upload by hand under *Settings* | *General* | *Social preview* (there is no API for it). GitHub shows it on topic pages (github.com/topics/…), in Explore, and as the link card on Mastodon, Bluesky and in chats.
