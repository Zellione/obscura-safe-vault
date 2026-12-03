# Module: app/ + platform/ — lifecycle & OS integration

Referenced from `mem:core`. Covers `src/app/` (state machine + event loop) and
`src/platform/` (config dirs, dialogs, persistence, hardening).

## app/ — main.cpp, app.{h,cpp}
- State machine + SDL event loop. Event-driven: blocks on `SDL_WaitEventTimeout` when idle,
  renders only on input / async result / animation (`Screen::animating()` +
  `mark_dirty`/`consume_dirty`), so the GPU idles instead of free-running. VSync on
  (`Window::vsync()`); manual ~60fps cap fallback when VSync is unavailable.
- VaultManager is the home screen. App owns ONE unlocked vault (`active_`) at a time + a
  transient `pending_` during unlock + a second app-owned slot `second_` (Phase 66, warm vault).
  Single-active / lock-on-switch: opening another vault wipes the old key; shutdown wipes both
  active and second. `promote_pending()` runs only on unlock success (ToGallery while state==Locked).
  **Phase 66:** App intercepts ToUnlock and checks if the destination matches `second_`: if so,
  calls `second_.take()` to promote the warm handle to active, skipping the unlock password
  entirely (first unlock each session always requires the password, so at-rest security is
  unchanged). After transfer/combine success into the warm vault, the slot's sliding reset is
  called. Wipe paths (lock-now, switch, LockSecond, shutdown) all call `second_.wipe()` to
  zero the mlock'd key. Idle auto-lock deliberately does NOT wipe KeepSession mode (owner
  requirement — no key wipe except explicit user action).
- **Phase 114 cutover:** VaultManager `O` opens the directory picker for the default v3
  vault; `Shift+O` retains the legacy file picker. `N` creates v3 through
  `UnlockJob::start_create`. The existing pending/active unlock flow accepts either shape through
  `Vault::open`. Opened legacy files are visibly read-only, every mutation facade rejects them,
  and automatic migration is skipped.
- Legacy unlock clears source credentials and offers Open read-only (Enter) or Convert a
  copy (C). Browsing promotes the original pending handle/path and skips automatic migration.
  Optional conversion collects independent destination credentials; Escape from the idle form
  returns to the choice. `LegacyConversionJob` retains the read-only source until completion.
  Verified conversion promotes the destination path; no flow deletes the source.
- F2 Playback and Ctrl+Shift+H share one video decoding choice: Hardware (with fallback)
  or Software, applied on the next clip. `HwAccelPref::State::hardware_selected()` maps old
  disabled-hardware/forced-software configs to Software. New selections clear the internal
  force-software override. Ctrl+Shift+F is retired.
- **Phase 50:** App owns `ui::ImportQueue queue_` (declared after vaults for destruction order, so queue drains before vault wipes key).
  `App::update(dt)` drains queue each frame: `queue_.drain(dt)` attaches staged nodes + triggers `on_vault_changed()` broadcast
  on all active screens (GalleryGrid, ImageViewer, FavoritesScreen, AdvancedSearchScreen refetch cached IndexNode* refs).
  `should_auto_lock` gained `import_busy` parameter (suppresses idle lock while queue non-empty).
  `PendingLockConfirm` modal parks LockActive/ToUnlock/Quit behind a Y/N confirm ("N imports pending — finish current file, discard the rest, and lock?")
  when queue is non-empty; SDL_EVENT_QUIT also flows through this gate. `replay_nav_` mechanism re-enters `apply_nav` after SDL_EVENT_QUIT confirmation.
- **Phase 68:** the four collection-screen ctors (`to_favorite_images/galleries`,
  `to_tag_images/galleries`) take a `ui::FavoritesScreen::CollectionOps{dialog_,
  folder_dialog_, import_ui_.queue, &second_.session, vault_state_.active_path}` ctx, and
  `to_advanced_search` passes the analogous `ui::CollectionBatchOps::Deps` — both wire the
  batch B/X/M multiselect flows (export + grouped transfer) into those screens. The
  FolderDialog stays App-owned (its async callback must outlive any screen).

### Perf instrumentation (Phase 58)
- **`App::update(dt)` extracted from `run()`** — behavior identical, but extracted to host the
  `app.update` scope for `platform::PerfScope` tracing. Render loop is now `frame()` (rendering)
  + `update()` (game logic / UI refresh). See `platform/perf.*`.

### Idle auto-lock
- `app/idle_timer.h` `IdleTimer` (reset on user input in `dispatch_event`);
  `maybe_auto_lock(dt)` wipes `active_` + `to_manager()` after `IDLE_LOCK_SECS = 5 min`.
- `app/auto_lock.h` `should_auto_lock(has_active, blocks_idle_lock, keep_unlocked,
  import_busy, migration_active, timer, dt)` — pure, unit-tested extraction of the 5
  suppression guards (no active vault / a screen's `blocks_idle_lock` / the session-only
  `keep_unlocked_` toggle / a busy import queue / a running `MigrationJob` — Phase 79: the
  job is App-owned, so no screen or queue signal covers it; without this guard a >5-min-idle
  vault upgrade got its vault locked+destroyed under the running coordinator and the progress
  modal wedged forever), all of which reset the IdleTimer instead of ticking it.
- Phase 79 companions in App: `maybe_auto_lock` firing while the upgrade OFFER modal is up
  (job not started — lock is the right default there) also closes the offer + releases import
  exclusivity; the `take_outcome()` poll in `update()` is NOT gated on `vault_state_.active`
   (a gated poll is what wedged the modal); `shutdown()` calls
   `MigrationJob::abort_and_join()` before any vault teardown (window close mid-upgrade).
- **Phase 87 (post-migration refresh + exclusivity):** the coordinator mutates the
  index tree while owning the vault exclusively — `Vault::compact()` rebuilds into a
  copy and publishes with `root_ = std::move(new_root)`, so EVERY cached
  `const IndexNode*` (GalleryGrid `children_`) dangles the instant the outcome is
  collected. `App::update` therefore calls the pure `app::apply_migration_refresh(
  has_active, screen)` (new `app/migration_refresh.h` — `noexcept`,
  vault-dereference-free so it is unit-testable with a Screen double;
  `tests/app/test_migration_refresh.cpp`) right after `take_outcome()`:
  `screen_->on_vault_changed()` + `mark_dirty()` — the same refresh the import drain
  below performs. Without it the grid's next render reads a freed node's name (the
  Phase 87 core: SIGSEGV in `byte_at()` on a torn `std::string`, 2026-08-25
  2nd-vault dump). `App` now also honours the `migration_job.h` exclusivity contract
  it previously missed: while `job->active()` the owning screen's `update(dt)` is
  paused and its `render(r)` skipped (App draws the migration modal directly), so the
  screen never reads the tree mid-compact. No `.osv`/`INDEX_VERSION` change.
- `keep_unlocked_` is a plain App bool, flipped by GalleryGrid's `U` via
  `NavKind::ToggleKeepUnlocked` (`App::apply_nav` flips it in place — no screen swap); reset
  to false in `promote_pending()` + the LockActive nav case, so re-unlocking always starts
  with auto-lock ON. `App::render_frame` draws a corner badge ("Auto-lock off [U]",
  `draw_keep_unlocked_badge`) over whatever screen is active whenever `active_ &&
  keep_unlocked_` — an App-level overlay, not per-screen. **Phase 66:** adds a second corner
  badge stacking below keep_unlocked: `draw_second_vault_badge` reads a global `second_vault_status()`
  snapshot and renders "2nd vault unlocked" + live countdown/session label whenever the slot
  occupies a key. Badge does NOT fade (unlike keep_unlocked's 10 s timeout). A dirty flag
  `second_badge_secs_` marks status changes; update() ticks `second_` and invalidates on mode
  change or seconds-tick. The slot is owned by App; visibility is tied to `second_.occupied()`.

### Event handling (Phase 56)
- `back_click.{h,cpp}` — `is_back_click(SDL_Event&)` detects right button-down; `make_back_key_event()` constructs a synthetic Escape key-down. `App::dispatch_event` translates every right button-down into an Escape and swallows the release, so the button mirrors Esc exactly everywhere (grid multi-selection clears first, fullscreen exits on first click, modals all inherit Esc handling). Pure helpers are testable without a window.
- `App::pump_events` and `gfx::Window` — HiDPI mouse coordinate fixing. `pump_events` runs `SDL_ConvertEventToRenderCoordinates(renderer, &e)` on each SDL event before dispatching, converting button/motion/wheel positions from window points into render-pixel space. `Window::mouse_x()`/`mouse_y()` route `SDL_GetMouseState` through `SDL_RenderCoordinatesFromWindow`. Both conversions are identity at 1.0 density (Linux dev box) and scale at >1.0. Hit-testing (tile clicks, strip hover, video seek bar) and edge-click navigation now land where the cursor is on all displays.

### Session state
- App groups all session-scoped UI state into one `SessionUi sessions_` member (cpp:S1820
  field-cap grouping, same pattern as VaultState/Overlays/MigrationUi/ImportUi): `.adv`
  (`AdvancedSearchState`), `.dual` (`DualSessionState`, Phase 78 split view), and `.gallery`
  (`GallerySessionState`). All three reset at the same points: LockActive, idle auto-lock,
  and promote_pending (vault switch).
- `sessions_.gallery`: ImageViewer strip side + a single "last video watched" resume bookmark,
  carried across App's screen reconstruction on every nav transition. **Phase 93:** the view
  density is NOT here — it is the shared machine-wide `ui::gallery_view_setting` (gallery_view.conf),
  so `capture_session_state()` no longer reads it off the grid. `capture_session_state()`
  (dynamic_cast onto the active Screen) snapshots it right before `on_exit()`;
  `to_gallery`/`to_viewer`/`to_favorite_viewer`/`to_tag_viewer` feed
  `sessions_.gallery`'s strip_side/bookmark fields back in as the new screen's initial ctor arg;
  `GalleryGrid` reads `gallery_view_setting()` at construction.
  `enter_viewer()` is the shared tail of every ImageViewer construction: `on_enter()` then
  `ui::apply_video_resume()`.
- App also owns `HelpPopupState` (intercepts F1 globally, renders the overlay on top).
- **Overlay dispatch structure (Phase 65 cleanup).** `dispatch_event` delegates to the static
  `App::dispatch_overlay_event`, which is now only a fan-out: it calls, in priority order,
  `OverlayDispatch::help` → `::clipboard_confirm` (Phase 92) → `::settings` → `::migration` →
  `::lock_confirm`, returning on the
  first that reports the event handled. `App::OverlayDispatch` is a nested struct declared in
  `app.h` and defined in `app.cpp`; nested rather than more App members because a nested class
  reaches the enclosing class's privates exactly as a member does, without growing App's own
  interface (App sits just under Sonar's `cpp:S1448` 35-method cap — five more members trips it).
  The ordering described below is unchanged, only relocated.
  One non-obvious contract: on a non-empty scan the settings VaultOps migration trigger closes
  settings and deliberately reports the event as NOT handled, so the offer modal receives the
  same event and renders on this frame rather than the next. Do not "tidy" that into a `return
  true`.
- Phase 49: App owns `ui::SettingsState settings_` and intercepts **F2** globally, mirroring
  the F1 convention — the overlay draws over whichever screen is active, so `Esc` returns to a
  paused video / scroll position intact (it is deliberately NOT a `Screen`). Event order in
  `dispatch_event` matters: the F1 toggle first, then the `help_.open` guard, THEN F2 and the
  `settings_.open` guard — so F1 still opens help over an open settings panel, and while both
  are open the help popup (which draws on top) keeps its arrow/wheel events instead of losing
  them to the panel behind it. `App::open_settings_overlay()` is the SINGLE seeding point for
  `vault_unlocked`/`draft`/`theme`, called from both the F2 handler and the `ToSettings` nav
  case — two copies would drift and a stale `vault_unlocked` is exactly the bug that survives
  review. `active_` is a nullable `unique_ptr<Vault>`, so every settings path guards it.
  **Phase 84:** `open_settings_overlay` also seeds `settings_.gallery_view` from
  `ui::gallery_view_setting()` (Phase 93: the process-global, not a session field); the
  Appearance section has TWO rows (theme, Default Gallery View —
  `settings_change_value` routes by `state.row` through `change_appearance_value`). After the
  overlay handles an event, `OverlayDispatch::settings` syncs `settings_.gallery_view` back
  into the process-global via `ui::set_gallery_view_setting` AND calls the active Screen's
  virtual `on_gallery_view_changed`. GalleryGrid, FavoritesScreen, and AdvancedSearchScreen
  refresh their cached layout; DualGalleryScreen forwards to both live panes. This is placed
  inside the handled branch, so
  the VaultOps migration-trigger "deliberately not handled" contract is untouched. The
  overlay's LEFT/RIGHT value branches share ONE `apply_value_delta(state, delta, commit_out)`
  helper (Sonar S3776/S134; row 0 theme + ThemePref save, row 1 GalleryViewPref save, Security
  SecondVaultPref save — all commit_out=false; vault-backed sections commit_out=true).
  **Phase 85:** `SettingsSection::Playback` inserted after Appearance (count 5→6, later
  sections shift; no enum-indexed arrays exist — switches only, verified) with one row,
  "Auto-play videos" On/Off on `SettingsState::autoplay` (default true, machine-scoped like
  theme). `open_settings_overlay` seeds it from `media::saved_autoplay_enabled()`; the
  handled branch of `OverlayDispatch::settings` syncs it back via
  `media::set_saved_autoplay_enabled` + `platform::AutoplayPref::default_location().save`
  (saved live; same placement rule as gallery_view — migration-trigger contract untouched).
  Rendering-side, `settings_overlay.cpp` computes row text in `pane_row_text(state, row)` —
  a `switch` over SettingsSection with function-scoped `using enum` (split out of
  draw_pane_row for Sonar S3776; TagColours' swatch dot stays with the drawing).
- **Phase 92: clipboard gate.** App seeds `ui::set_clipboard_gate(
  platform::ClipboardPref::default_location().load())` at init and
  `overlays_.settings.clipboard` in `open_settings_overlay`; the handled branch of
  `OverlayDispatch::settings` re-syncs the runtime gate from the draft (the pref is already
  saved live in `apply_value_delta`'s Security branch — row-aware now: row 0 saves
  `second_vault.conf`, row 1 saves `clipboard.conf`). New `OverlayDispatch::clipboard_confirm`
  (priority between help and settings, so it can surface even from the settings prompt field):
  while `ui::clipboard_confirm_pending()` it swallows every event and maps
  `classify_lock_confirm_key` — Enter/Y → `ui::confirm_clipboard_copy()` (writes via the
  ClipboardBackend seam), Esc/N → `ui::cancel_clipboard_copy()`. Rendered in `render_frame`
  after lock_confirm (veil + WARN-bordered box, payload never drawn). `App::shutdown()` and the
  lock branch of `maybe_auto_lock` both cancel any pending confirm, so a Warn-gated password
  is never stranded without its unlock-screen auto-clear arming.
- `NavKind::ToSettings` (Phase 49, emitted by VaultManager's `C`) is one of the few kinds
  EXCLUDED from `apply_nav`'s screen teardown (alongside `ToggleKeepUnlocked`/`Quit`/`None`) —
  the overlay draws over the screen, so tearing it down would rebuild the vault manager
  underneath. The teardown lives in a guard clause ABOVE the switch, not in any case.
- Phase 113 adds the sibling `NavKind::ToVaultMaintenance`: directory-vault **Shift+C** opens F2
  directly on the Vault section instead of offering legacy single-file compaction. App's bundled
  `MaintenanceUi` also owns category renames: typed references are updated on a
  worker, progress counters render without screen/tree access, pending navigation
  and import attachment wait, and shutdown joins before vault teardown. It remembers
  the settings return section and avoids repeating object verification after a
  metadata-only rename. Worker exceptions become a visible operation failure.
  `MaintenanceUi` runs deep verify, rechecked GC/staging cleanup, SQLCipher maintenance, and
  encrypted backup on one `std::async` worker. While it runs, the import queue is exclusive, the
  screen does not update/render, input and quit are swallowed, and the maintenance flag feeds the
  existing auto-lock suppression. Completion reopens the Vault panel with a non-secret summary.
- `ui::draw_help_popup` synthesises a global "Global" group (F1/F2) so both appear on every
  screen: `Screen::help_groups()` is a per-screen virtual with eight overrides and had no
  shared entry point. `help_line_count` and the scroll clamp must be fed the SAME list that is
  drawn, or the popup's scroll bound silently breaks.

## platform/
- `path_utf8.h` — pure-std UTF-8/path vocabulary (`utf8_to_path`,
  `path_to_utf8`, `path_to_utf8_generic`, `fopen_path`), includable from any module.
- `paths.*`, `file_dialog.*` — config dirs, SDL file dialogs.
  `open_vault_parent()` / `Purpose::VaultParent` selects a parent directory for
  the manager's new-vault name prompt; `save_vault()` remains the conversion destination picker.
  `open_vault_directory()` / `Purpose::VaultDirectory` selects existing v3 roots. Each open is
  tagged with a `Purpose` + `take_result(Purpose)` so one shared dialog polled by two handlers
  (image pick vs zip import) can't steal each other's result. `Purpose::TagList` +
  `open_tag_list()` (.txt); `open_zip()`'s filter accepts `zip;cbz`. Externally-supplied paths
  (dialog results, `vaults.list` lines) go through `platform::normalize_user_path` before they
  reach `fopen`. **Phase 72:** the dialog callbacks store their picked paths via
  `platform::normalize_external_path_utf8` (paths.h: `normalize_user_path` → `path_to_utf8`)
  — the sanctioned dialog→string boundary. Consumers convert back with
  `utf8_to_path`, never the narrow `fs::path` ctor. `config_dir()` decodes SDL_GetPrefPath's
  UTF-8 with `utf8_to_path` too. Whole-file reads always take an explicit byte ceiling and
  handle allocation failure; metadata imports are capped at 16 MiB. Keyfiles use the separate
  `read_keyfile()` 16 MiB bound — **Phase 94 (OSV-AUD-006): it now returns a wiping
  `crypto::SecureBytes`** (mlock'd best-effort), so every failure path (partial read,
  too-large file, allocation failure) wipes the bytes already read instead of releasing a
  plain vector. New keyfiles are claimed with one atomic exclusive-create
  operation (never an exists-then-open check), are owner-only (0600), and
  flushed+synced before success. Failed partial creation leaves the owner-only
  short file rather than unlinking a concurrently replaced pathname.
- `folder_dialog.*` — export destination picker (same Phase-72 UTF-8 storage rule).
- `atomic_file.*` (Phase 98 / OSV-AUD-005) — the ONLY sanctioned export sink.
  `create_new_file_within(dir, safe_component)` returns an already-open, exclusively-created
  `NewOutputFile` (move-only, RAII-closed; `display_path` for logs only, never reopened).
  Linux: holds the directory open and creates relative to its fd with
  `openat2(RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS)` (openat `O_NOFOLLOW|O_EXCL` fallback;
  `ELOOP` from the no-symlink resolve = collision → suffix). Collision naming
  (`"name (n).ext"`) rides the exclusive create (10k bound) — there is no probe-then-open
  window; symlinks/reparse points at the candidate count as collisions and are suffixed past.
  Rejects separators/`.`/`..`/NUL/≥256-byte components up front. `inject_atomic_create_collision()`
  is the deterministic attacker-race seam. SDL-free, layering exception like path_utf8.h.
  `OutputDirectory` (Phase 120) is the move-only directory descriptor owner:
  `open` follows the user-picked root; `create_directory` claims a 0700 directory
  with mkdirat and opens it with O_DIRECTORY|O_NOFOLLOW; `create_file` uses the
  existing exclusive no-follow mechanism. Nested exports retain ancestor handles
  and never reopen display paths. Folder collisions append ` (n)` to the full name.
- `locale_init.h` (Phase 72) — header-only `platform::init_locale()`: switches **LC_CTYPE
  only** (never LC_NUMERIC — decimal-comma corruption) to a UTF-8 locale; env locale with
  `C.UTF-8` fallback. Called first
  in `app/main.cpp` and `tests/test_main.cpp`, before any threads. Exists because libarchive
  converts 7z/RAR entry names (UTF-16 in-header) through the current locale at parse time and
  returns NULL names under the default `"C"` locale (see ArchiveReader in `mem:module/ui`).
- `vault_registry.*` — recent-vaults list: config-dir file of known vault PATHS ONLY (no
  secrets); `list`/`add`(move-to-front,dedup)/`remove`/`seed_if_empty`; atomic temp+rename.
- `theme_pref.*` — chosen UI theme persistence: `config_dir()/theme.conf` holds the theme's
  stable slug ONLY (no secrets); `load()`->ThemeId (missing/unknown -> default), `save(id)`;
  atomic temp+rename (mirrors vault_registry). Loaded in `App::init()`, saved live by the
  `F2` settings overlay's Appearance section (Phase 49; ThemePicker, which used to do this,
  was deleted).
- `gallery_view_pref.*` (Phase 84) — persisted gallery view density: `config_dir()/
  gallery_view.conf` holds the `ui::gallery_view_slug` token ONLY (no secrets);
  `load()`->GalleryView (missing/unknown -> GridM), `save(view)`; atomic temp+rename (exact
  ThemePref mirror, incl. platform/ including a ui/ header the way theme_pref includes
  gfx/theme.h). Loaded in `App::init()` + re-seeded after promote_pending's session reset;
  saved live by the grid's `L` key and the F2 Appearance row.
- `second_vault_pref.*` (Phase 66) — per-machine default for cross-vault keep-open mode:
  `config_dir()/second_vault.conf` holds the mode (LockNow/KeepTimed/KeepSession) ONLY (no
  secrets); `load()`->SecondVaultMode (missing/unknown -> LockNow), `save(mode)`; atomic
  temp+rename. Loaded in `App::init()`, saved live by the `F2` settings overlay's Security
  section. Nothing persists per-vault or per-session state; only the per-machine default is
  stored.
- `clipboard_pref.*` (Phase 92) — per-machine clipboard gate (Allow/Warn/Disable):
  `config_dir()/clipboard.conf` holds the mode slug (`allow`/`warn`/`off`) ONLY (no
  secrets); `load()`->ClipboardMode (missing/unknown -> Allow), `save(mode)`; the
  atomic temp+rename save goes through the shared `platform::atomic_write_file`
  (`platform/atomic_write.h`) used by every pref + VaultRegistry (extracted when
  a seventh hand-rolled copy tipped the SonarCloud new-code duplication gate).
  Loaded in `App::init()`, saved live by the `F2` settings overlay's
  Security section (row 1 of 2) and consumed by `ui::clipboard_gate` — the single choke
  point for every clipboard write (see `mem:module/ui/text-input`).
- `VolumePref` — `config_dir()/volume.conf`, one float [0,1], atomic write, missing/invalid
  -> 1.0; App loads at init + saves on clean exit (the in-memory global lives in
  `media/volume_setting.*`, not AV-gated).
- `AutoplayPref` (Phase 85) — `config_dir()/autoplay.conf`, one "on"/"off" token, atomic
  write, missing/invalid -> true (auto-play ON is the shipped default); App loads at init
  into `media::autoplay_setting`, saved live by the F2 Playback section (settings is the only
  writer — no exit-save). Exact VolumePref/ThemePref mirror.
- `harden.{h,cpp}` — `disable_core_dumps()`: `setrlimit(RLIMIT_CORE,{0,0})` on Linux; called
  once at app init, Release (NDEBUG) builds only, before any vault unlock, to keep decrypted
  data/keys out of core files. It deliberately does **not** set `PR_SET_DUMPABLE=0`: the XDG
  desktop portal resolves native file-dialog paths through `/proc/<pid>/root`, and Linux's
  ptrace access check denies that same-user lookup for a non-dumpable process, breaking every
  Release dialog.
  `grow_secure_mem_budget(bytes)`: best-effort growth of the page-lockable budget, called
  once in `App::init()` (ALL configs, 256 MiB) before any SecureBuffer/SecureBytes exists —
  raises soft RLIMIT_MEMLOCK to the hard limit. Reports whether the budget
  reaches the request; hibernation remains outside mlock protection. The
  warn-once advice comes from `crypto::mlock_fail_hint()`. Diagnostics go to
  stderr; obsolete console redirect functions have been removed.
- `error_log.*` — persistent best-effort error log: `log_error(tag,msg)` appends `[tag] msg`
  to stderr + `config_dir()/error.log`. `install_terminate_logger()` installs
  `std::set_terminate` so an uncaught exception logs `what()` before the process dies; called
  first in `App::init()`. Never logs decrypted plaintext or key material (invariant #5).
- `safe_print.h` — `platform::safe_println<Args...>(stream,fmt,args...)` wraps `std::println`
  in try/catch, swallowing failures from broken/closed streams. Every diagnostic print call site must go through this wrapper
  instead of raw `std::println`.


Dataset metadata review: App owns `ImportTagDialog` and a detached
`DatasetTagReview` batch. After queue drain, completed dataset tag batches open
when no exclusive vault operation is active. The overlay owns input until
confirmed/cancelled; confirmation calls `ImportQueue::apply_tag_review`, reports
failures with a retryable modal, and refreshes the screen. Every import-session
teardown clears the modal and its pending batch before vault lock/switch.

Screen-owned blocking jobs receive input before global help/settings shortcuts;
those overlays may otherwise read a worker-owned vault tree. Split view owns
and locks its additional pane vault independently of the app's active/warm slots.

Import saves: App polls `ImportQueue::save_job().poll()` before screen updates and refreshes
on completion and immediately after attachments. Snapshot saves leave the live tree
on the UI thread, so rendering, input, and navigation continue; progress is in the
import footer. Busy/failed saves suppress idle lock and explicit lock/quit joins them. Busy imports
keep the event loop ticking. Shutdown joins both maintenance and import saves
before destroying screens or vaults.
