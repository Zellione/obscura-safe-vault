# UI / UX specification

Original screen design intent (Phase 5–6, 39). Feature-by-feature evolution
since (List view, video playback, slideshow, tags, advanced search, etc.) is
tracked in `mem:core`'s `ui/` section, not here — this memory stays the
foundational spec.

## Text fields — editing model (Phase 54)

**Every text field in the app is fully editable and behaves identically.** There
is one model (`ui/text_input_model.h`), one event handler
(`ui::handle_text_input_event`), and one pair of draw helpers
(`ui::draw_edit_field` for boxed fields, `ui::draw_inline_edit_text` for the
ones laid out inline). A screen adding a field wires those three; it does not
invent its own key handling.

- **Keys:** `Left`/`Right` by character, `Ctrl+Left`/`Ctrl+Right` by word,
  `Home`/`End`, any of those with `Shift` to extend the selection, `Ctrl+A`
  select all, `Ctrl+C`/`Ctrl+X` copy/cut, `Ctrl+V` and `Shift+Insert` paste,
  `Backspace`/`Delete` by character or selection. `ui::text_editing_help_group()`
  is the shared `F1` entry; screens hosting fields append it to `help_groups()`.
- **Backspace deletes a CHARACTER, not a byte.** Before Phase 54 every field
  used `std::string::pop_back()`, silently corrupting multi-byte UTF-8.
- **Key precedence: a focused field consumes `Ctrl+A`/`C`/`X`/`V` BEFORE its
  host screen.** Otherwise the gallery's Phase 53 `Ctrl+A` (select all tiles)
  fires while the user is selecting the name they just typed. Hosts call
  `handle_text_input_event()` first and return early when it consumes the event.
  Deliberately NOT consumed, so screen logic keeps working: `Enter`, `Esc`,
  `Tab`, `Up`/`Down`, and `Ctrl+Up`/`Ctrl+Down` (detail-panel scroll).
- **`field_owns_event()` is for hosts whose EMPTY buffer has its own keys** —
  the advanced-search builder (`Left`/`Right` switch tag group, `Del` removes a
  committed tag, `Backspace` drops the last chip), the tag editor, the
  tag-overview filter. With text present the field owns every editing key; with
  the buffer empty only typing and pasting are the field's and the rest falls
  through. Routing unconditionally would silently eat all of it.
- **Password fields accept paste but refuse copy and cut.** `Ctrl+C`/`Ctrl+X`
  are *consumed* (so they never reach a screen shortcut) but do nothing, and
  `SecureTextInput::selection_text()` always returns empty as a second line of
  defence. The Phase 45 copy-password action — which arms a visible auto-clear
  timer — stays the only way plaintext leaves a password field. Paste in adds no
  exposure the OS clipboard does not already have.
- **The clipboard gate (Phase 92).** Every clipboard write obeys the
  machine-scoped F2 Security → Clipboard setting (Allow / Warn / Disable).
  Allow writes immediately (pre-92 behaviour); **Disable** makes copy/cut and
  the password-copy button silent no-ops (nothing written, selection intact);
  **Warn** opens a default-cancel confirm modal before any write — `Y`/`Enter`
  copies, `Esc`/`N` cancels. The confirm never shows the payload (it may be a
  password). The password auto-clear timer arms only when a Warn confirm
  actually writes. Under Warn, cut parks the copy but does **not** delete the
  selection until the write lands.
- **Recorded limitation:** `gfx::FontAtlas` bakes printable ASCII 32–126 only.
  Non-ASCII is stored, pasted and round-tripped correctly but renders as
  nothing. Caret maths use the same `measure()` the renderer draws with, so
  there is no phantom caret over an invisible glyph. Extending the atlas is out
  of scope.

## Unlock screen (Phase 5)
- Password field (text is masked, one `*` per CHARACTER — Phase 54; per-byte
  masking would put the caret in the wrong place after a multi-byte character).
- Optional keyfile picker button (`SDL_ShowOpenFileDialog`).
- Create New Vault: passphrase-strength meter; offer to generate a random
  passphrase (password is the genuine security boundary).
- Vault manager New Vault (`N`): choose a parent folder, then enter a name.
  Enter continues to the password form; Escape cancels. `.osv` is appended
  automatically. Existing destinations and invalid names are rejected; the
  directory is created only when the user submits Create with credentials.

## Vault migration offer (Phase 65)
**Post-unlock, before the gallery renders:** if the vault's migration watermark is
stale and there is pending work (unknown videos, un-backfilled animated images, or —
Phase 75 — thumbnails/posters generated below the current `image::THUMB_MAX_SIDE`
budget; the modal enumerates the thumbnail count separately, "N thumbnail(s) … to
sharpen"),
`MigrationJob` is offered in a **default-cancel modal** stating the counts and
total bytes to be read — no time estimate (an honest byte count beats a fabricated
ETA). **Accept** runs the blocking upgrade pass with a progress modal (four-phase
bar: decrypt, probe/sniff, encode poster, commit+compact). **Decline** does nothing;
the vault does not mutate while browsing (lazy repair paths are removed), videos
simply render without a poster and un-backfilled images render as static. Migration
is re-offered at the next unlock and invocable manually from the settings overlay
(`F2`, "Re-check vault for upgrades" button).

Crash mid-pass leaves the vault as it was; orphaned poster chunks are dead
ciphertext reclaimed by compact. Cancel commits applied work but does not stamp the
watermark, so the pass re-runs at the next unlock.

## Gallery grid (Phase 5)
- Tile grid: sub-galleries (folder icon) and image thumbnails, rendered
  folders-first (Phase 46).
- Breadcrumb bar at top shows current path.
- Keyboard: `Enter`/`Space` open, `Backspace`/`Esc` up. **Phase 84+93:** `Home`/`End`
  jump to the first/last item (centered scroll); each `L` press cycles the full density
  sequence (`List → Grid S/M/L/XL/XXL` — **six** modes since Phase 93, live-saved) and shows
  the newly selected mode as a footer status ("View: Grid M"), and the
  view persists machine-wide across restarts (`gallery_view.conf`). **Phase 93:** the same
  `L` density cycle now drives the favorites/tag screens (S/M/L/XL/XXL only — no List) and the
  advanced-search results (List included), all sharing ONE machine-wide setting.
- **Phase 56:** `Right-click` is Esc — clears any active multi-selection first, then ascends
  to the parent gallery (exactly like Esc). At the root gallery, right-click exits to the vault
  manager.
- `Ctrl+A` (Phase 53) toggles select-all over the current gallery's **direct
  children only** — never recursive, so it matches what the user can see. It is
  handled BEFORE the plain-letter switch, otherwise `A` swallows it. Selectable
  means image, video **or** gallery (`ui::is_selectable`, the one rule shared
  with `Space`; galleries used to be silently unselectable here). Toggle rule:
  all-selected → clear, otherwise select all. On an EMPTY gallery it is inert —
  `select_all(0)` does not clear and `all_selected(0)` is false, so Ctrl+A in an
  empty gallery cannot wipe a selection made elsewhere.
- Import via SDL file dialog; thumbnails generated + stored on import.

## Image viewer (Phase 6)
- Top ~75%: big image, fit-to-window by default. Mouse wheel / `+`/`-` zoom;
  drag or arrow keys (when zoomed) pan.
- Bottom ~25%: horizontal thumbnail strip, scrolled to + highlighting the
  current image. `Left`/`Right` prev/next in the leaf gallery; `Up`/`Esc`
  back to gallery grid.
- **Phase 85:** videos **auto-play on open** (and on in-viewer navigation onto
  a video) while the F2 Playback toggle is On — its shipped default. With the
  toggle Off, videos open paused (the pre-85 behavior). Seeking keeps audio
  and video in sync (audio skips to the seek target instead of replaying from
  the previous keyframe).
- **Phase 56:** Viewer re-binds by path when the vault tree changes (background import commits),
  preserving zoom, pan, fill-scroll offset, video position and GIF frame. The current item's
  path is remembered and looked up in the refreshed list; if found, the index is updated and
  nothing else changes; if deleted or moved away, falls back to showing the same index (now a
  different item). **Right-click** is a universal "back / up one level" (via synthetic Esc): in
  borderless fullscreen the first right-click leaves fullscreen, the second returns to gallery.

## Help popup convention (Phase 39)
Single global `F1` popup, context-sensitive shortcuts grouped by task/area —
replaces the prior inline-footer-string approach (which ran off-window at
normal sizes). `Screen::help_groups()` virtual supplies per-screen content;
`App` owns the one `HelpPopupState` and renders the overlay on top of
whichever screen is active. Close with `Esc` or `Q`.

**Phase 51 redesign:** The popup now renders at full window height (clamped by content
or content_max), reflows into two columns above a width threshold, and scrolls by
**line index** (not pixels) so content always aligns to LINE_H boundaries. Clip band
sized to exactly the visible lines, computed via `help_visible_lines(popup_h, lines_per_column)`;
scroll clamped to `max(0, total_lines - visible_lines)`. A scroll affordance (theme TEXT_FAINT)
appears when content overflows. No partial lines clip at viewport edges at any window size.

Phase 49 base: `draw_help_popup` prepends a synthesised "Global" group listing `F1` Help
and `F2` Settings, since `help_groups()` is per-screen and had no shared entry point.
**Phase 56:** The Global group gains **`Right-click — Back / up one level`**.

## Tag chips (Phase 49)

Stored tags render as **chips** — a small filled dot in the category's colour
plus the bare name — on every surface that shows tags: the detail panel, the tag
editor (own tags, the read-only inherited section, and the autosuggest
dropdown), the tag-overview rows, grid tiles and List rows. A tag whose prefix
matches a **configured** category shows the suffix only; anything else renders
verbatim in `TEXT_DIM`, so `12:30` and `Re:Zero` are never mangled. Storage,
search, autosuggest and matching all still operate on the full
`"artist:Kaguya"` string — this is a display transform only.

Two consequences the design accepts: `female:glasses` and `male:glasses` both
read "glasses", separated only by dot colour; and the tag-galleries /
tag-images screen **headers stay plain text** (they are composed `title_`
strings rendered by the shared `FavoritesScreen` base, and a header is not a
scannable list).

On grid tiles the chip line is reserved **per gallery**, never per tile — if no
child in the listing carries a tag, no space is reserved at all, so an untagged
vault looks exactly as it did before and rows never go ragged. The cell does not
grow: the label moves up by `CHIP_ROW_H` and the thumbnail shrinks by the same
amount, leaving every grid metric (and therefore hit-testing) untouched.
`tiles_show_tags` turns the line off entirely.

## Tag overview screen (Phase 22, Phase 51 redesign)

Scrollable list of distinct tags across the vault. Each row is now **two lines**:

1. **Tag + counts** — chip (dot + name) on the left, gallery count / image count on the right,
   dimmed. E.g., `● artist` on the left, `3 galleries · 5 images` on the right.
2. **Description** — dim text, either the per-tag description or `(no description — [E] to add)`.

**[E] inline edit:** pressing `[E]` on any row opens a prompt, mirroring the settings-overlay
pattern — take the entered text, save to vault via `vault::set_tag_description`, refresh the
list. Empty input removes an existing description. Failed saves surface on the error line, never
as success. Description drawn via `ui::fit_text` (truncated to content width, elided).

**Deliberately unchanged:** `VaultSearch::tag_overview()` counts are direct-tag only (Phase 22
chose this so the cascade could not inflate counts). The two-line row layout reserves exactly
one row per listing, never per tag, mirroring the Phase 49 chip-row reservation scheme so no
grid metric changes.

Navigation: Up/Down move rows, Enter opens TagGalleries for that tag, Tab toggles sort (Name/Count),
`` ` `` quick-switch vault.

**Filtering (Phase 54 fix):** `/` enters an explicit filter mode; typing then
filters by name prefix, `Esc`/`Backspace` on an empty filter leaves the mode.
The mode flag is load-bearing — the bare letter keys cannot be repurposed for
type-ahead because `E` already opens the description prompt. Before Phase 54 the
filter was documented but **unreachable**: its gate read
`(!filter_.empty() || c == '/') && c != '/'`, which is false for every input.

**[Ctrl+I] tag dictionary import (Phase 55):** opens a `*.json` file dialog
(`FileDialog::Purpose::TagJson` — its own purpose so no other poller drains it).
A **modifier chord** is mandatory here: plain letters go to the filter field and
the `E` prompt. The picked file registers tag **categories** and stores per-tag
**descriptions** in the vault-global settings block; it tags no content. One
`set_vault_settings` commit for the whole file.

A **summary modal** then reports the outcome — categories added, descriptions
added, descriptions updated, always; plus entries skipped (malformed), entries
skipped (vault full), categories not registered (vault full), and fields
shortened, each only when non-zero. Any key dismisses it, and while it is up it
owns every key so the acknowledging keystroke cannot also act on the list behind
it. A failed commit shows the error line and **no** modal.

Note the overview lists tags something in the vault **carries**, so a description
imported for an unused tag is stored and safe but has no row until that tag is
applied — a direct consequence of this import deliberately tagging nothing.
User-facing JSON format reference:
`docs/superpowers/specs/2026-07-25-phase55-json-tag-dictionary-import-design.md`.

## Sub-gallery tile counts (Phase 51)

Gallery tiles now show a small **counts row** beneath the label (dim text, `CHIP_ROW_H`
reserve per listing, never per tile): "3 galleries · 12 items" / "1 gallery · 1 item" /
"12 items" / "empty". Items = images + videos. The count is **direct children only** and
deliberately disagrees with the `[D]` detail panel's recursive total tally — label wording
("directly inside", "children only") makes the scope unambiguous.

The cell does not grow: thumbnail shrinks by `CHIP_ROW_H`, label moves up, every grid metric
(cols, cell size, hit-testing) untouched. Same reservation scheme as Phase 49 tags: space
reserved per gallery listing only (no sub-galleries → nothing reserved).

## Settings overlay (Phase 49)

Global `F2`, mirroring the `F1` convention: `App` intercepts the key, owns one
`SettingsState`, and draws the overlay over whichever screen is active. It is
deliberately **not** a `Screen` — a screen would force `App` to reconstruct
what the user came from on `Esc`, which loses a paused video or a scroll
position.

Sidebar rail + content pane. `Tab` moves between rail and pane, `↑↓` row, `←→`
change value, `N` add category, `R` rename, `Del` remove, `Esc` close.
Sections:
- **Appearance — this machine.** Theme; changes apply live and persist to
  `theme.conf` immediately, exactly as the retired `C` theme picker did. The
  preview IS the choice. **Phase 84+93:** a second row, **Default Gallery View** —
  cycles the six modes (List/Grid S/M/L/XL/XXL), live-saves
  `gallery_view.conf`, and pushes straight into an open grid behind the
  overlay. The value is the shared machine-wide density — the gallery grid, the
  favorites/tag screens, and advanced-search results all read and write it.
- **Playback — this machine (Phase 85).** One row, **Auto-play videos**
  On/Off (default **On** — a newly opened video starts playing; the resume
  bookmark still applies first, so it starts at the remembered position).
  Live-saves `autoplay.conf`. Renders regardless of vault-unlocked state,
  like Appearance.
- **Browsing — this vault.** Vault-wide default sort order, and "show tags on
  tiles".
- **Tag colours — this vault.** The category→swatch rows.
- **Vault — this vault (Phase 113).** Upgrade check, deep verify, rebuild thumbnails/posters,
  collect garbage/stale staging, encrypted backup, and optimize database. Directory vaults show
  encrypted DB/live-object/garbage metrics in the footer. Long maintenance actions use an
  exclusive progress modal and return count/byte/status summaries without names or plaintext.
  **Shift+C** opens this section for directory vaults; legacy vaults retain compact behavior.
- **Security — this machine (Phase 92).** Two rows: the Phase 66 **Keep 2nd
  vault after transfer** default, and **Clipboard** Allow / Warn / Disable — a
  gate over every clipboard write (the OS clipboard is a persistent,
  readable-by-any-process plaintext sink outside the app's mlock/wipe control).
  Live-saves `clipboard.conf`; missing/unknown → Allow.

With no vault unlocked the two vault-scoped sections render a single dim
"Unlock a vault to configure" line, and value keys are not routed there. A
failed save surfaces in the overlay's own error line — it is never reported as
success. `C` on the vault manager opens this overlay focused on Appearance
(`NavKind::ToSettings`); the standalone theme picker is gone.

## Fixed chrome bands — reserve, never overlay

Screens with a fixed header and/or footer reserve that space as an **opaque**
band and lay content out strictly between the bands. Two rules, both learned
from the versions that broke them:

1. **No alpha-keyed chrome.** A translucent band over scrolling or zooming
   content leaves its own text washed out by whatever passes behind it. Bands
   are drawn at full alpha (`BG` on the gallery grid, `STRIP_BG` in the viewer)
   with a `BORDER` hairline on the content-facing edge.
2. **A band never covers content.** The scrollable/zoomable area stops at the
   band, rather than continuing underneath it. On the gallery grid that means
   culling, clipping, scroll-clamping and hit-testing all key off
   `content_bottom()`, not the window height. In the viewer it means the image
   or video is fit into the band-inset rect, so no part of the picture is hidden.

Geometry comes from the pure `ui::split_chrome` (`chrome_layout.*`); drawing
from `ui::draw_chrome_band` (`widgets.*`).

**Viewer specifics.** Windowed, header and footer are always reserved, so the
image never resizes when a status message comes or goes. Fullscreen is the
deliberate exception: it already hides the thumbnail strip, and it drops both
bands (HUD text included) for an edge-to-edge picture — a footer message still
forces its band back in so it stays legible.

## Detail panel (Phase 48)
Toggleable right-edge panel on the gallery grid, the favorites/tag screens, and
advanced search. `D` toggles it (`Ctrl+D` on advanced search, where bare letters
go to the query buffer); `Ctrl+Up`/`Ctrl+Down` scroll it, as does the mouse wheel
while the cursor is over the panel strip (`detail_panel_hit` derives that region
from `detail_panel_width`, so it can never disagree with the reserved width; the
host consumes the event so the grid does not also scroll). Opening
it reflows the grid into the reduced width rather than overlaying tiles; below a
640 px window it stays hidden. Shows the focused node's name, type/codec,
dimensions, size, date, own tags and the inherited cascade; a gallery shows a
recursive tally + total size; a multi-selection shows an aggregate summary.
Open/closed state is session-global via `GallerySessionState::detail_open`.

**Phase 51:** A gallery's detail panel now includes a read-only **"From contents"**
tag section (below "Inherited from gallery") showing the tags carried by its descendants.
Rendered as chips via the existing `DetailSection::is_tags` path; marked non-editable so
Del/selection never touch it.

## Import Status screen (Phase 50)
Global `Shift+I` opens `NavKind::ToImportStatus`, or click the footer import summary.
Shows:
- **Running item:** name, progress bar (done/total chunks), source kind (Files/Zip/Archive/Folder).
- **Queued items:** list, `Ctrl+Up`/`Ctrl+Down` reorder, `Del` cancel per-item.
- **Finished/failed items:** outcomes (imported/skipped counts, error text). `C` clears finished entries.
- **Lane-failure banner:** surfaces hard-stop commit errors (hard stop, queue halted).
- **Help group (F1):** standard. **Esc** returns to previous screen.

**Phase 56 redesign — two-line rows + id-based selection:**
- Every row, in every state (Queued, Running, Done, Failed, Cancelled), is **two lines**:
  1. **Route line** — `source_name → destination_gallery` (or `root` when destination is empty), always elided to fit.
  2. **Status line** — progress bar (for Running) with done/total text, or the outcome (✓ N imported M skipped / ✗ error / − Cancelled / Queued #id).
- The progress bar occupies only the status line, so bar and route text never overlap.
- **Selection is id-based, not positional.** `Ctrl+Up`/`Ctrl+Down` reorders the queued item
  and keeps focus on it, so the chord can be repeated on the same item. When a running import
  completes and reorders the list, focus stays on the selected task's new position.

### Footer bar (Phase 50)
Live summary while queue is non-empty: `"Importing <name> 128/450 · 2 queued"` (done/total, remainder queued).
**Priority:** error > import summary > status. Clickable to jump to ImportStatusScreen.

## Duplicate finder screen (Phase 61; waves + memory fix Phase 64)
`Ctrl+D` on the gallery grid (plain `D` toggles the detail panel) opens
`NavKind::ToDuplicates` — an exclusive op behind the same import-queue gate as
compact (`queue_.busy()` → "Imports running — press Shift+I" status). The grid's
`F1` popup gains a **"Vault tools"** group: `Shift+C — Compact vault`,
`Ctrl+D — Find duplicate files`.

Four screen states (the chooser is a state, not a modal dialog class):
1. **Choose:** "Exact duplicates" / "Exact + visually similar"; `Esc` leaves.
   **Phase 86 scope:** when opened from inside a non-root gallery, a scope
   line appears (`Left`/`Right` cycles): *Whole vault* (historical, the only
   scope at root) / *This gallery only* (recursive subtree scan — cheaper) /
   *This gallery vs whole vault* (full-vault scan, then only groups touching
   the browsed subtree are kept; the copies OUTSIDE the gallery stay in their
   groups so either side is removable). The review header names the scope;
   review/marking/apply are identical in every scope.
2. **Scanning:** progress (hashed/total candidates) + current name; `Esc`
   cancels gracefully between files. Files that fail to decrypt/decode are
   skipped and counted — the results show "couldn't examine N files".
   **Phase 62:** the "Exact + visually similar" mode also compares videos —
   duration gate (±2 %, 500 ms floor), poster dHash prefilter, then 5
   software-decoded frames at 10–90 % of the timeline (≥ 4 of 5 within
   Hamming ≤ 7). Matches group as **"Similar video"**; review/marking/apply
   are identical to other groups. Non-FFmpeg builds fall back to the
   duration+poster verdict.
3. **Review (Phase 64: wave-based):** groups sort largest-reclaimable-bytes
   first and present in **waves of ≤ 20 groups**; only the current wave is
   navigable and markable. Header: `Duplicates — wave 2/5 · 20 groups · 47
   files · 312 MB reclaimable · 61 groups in later waves`. Group header
   (`Identical · 3 files · 24.1 MB reclaimable` / `Similar (N bits)`), then a
   horizontal row of side-by-side member tiles (thumbnail or video poster;
   name, parent gallery path, size, resolution beneath) each carrying a
   KEEP/REMOVE badge — groups arrive pre-marked keep-first/remove-rest
   (Phase 63). Tiles share the full content width, centered, scaling down as
   the group grows; row heights are font-derived and the header/footer are
   opaque chrome bands (`ui/dup_layout.*`, pure/tested). Rendering is
   viewport-culled (Phase 64): off-screen rows neither draw nor fetch
   thumbnails, so review memory no longer scales with group count. Keys:
   `Left/Right` member focus, `Up/Down` group focus, `Space` toggle mark, `A`
   keep only the focused member, `Enter` full-screen inspect of the decoded
   original (any key returns), `N` skip the current wave (default-cancel
   confirm when user-touched marks exist; skipped files simply stay), `F1`
   help, `Esc` leave (confirm prompt only while USER-TOUCHED unapplied marks
   exist).
   **Group invariant:** a group with ALL members marked REMOVE renders in a
   warning state and blocks apply — that would be deletion, not de-duplication.
4. **Done:** reports totals accumulated across all applied waves ("Removed 37
   files (1.2 GB) in 3 waves · 1 wave skipped"; "No duplicates removed" when
   nothing was applied); grid refreshes via `on_vault_changed()`. `Enter`
   rescans and resets the totals + stale banner.

**Apply (per wave):** footer shows the current wave's running total ("12 files
marked · 96.3 MB") and the keybar `[Space] keep/remove  [A] keep only
[Ctrl+Enter] apply wave  [N] skip wave  [Esc] back`; `Ctrl+Enter` (deliberate
destructive chord) → default-cancel confirm with the wave's count + size → one
main-thread `vault::remove_media_batch` (N erases, ONE commit, one
auto-reclaim) → remaining groups' spans re-resolved from the index (Windows
auto-reclaim may compact and relocate chunks) → next wave. `blocks_idle_lock()`
is true while scanning or while the current wave has user-touched unapplied
marks; manual lock mid-scan cancels the worker before key wipe.

## Multi-volume archive confirm (Phase 53)
Picking any volume of a split set (`.7z.001`, `.z01`, `.partN.rar`, `.r00`, …)
auto-discovers its siblings from the containing directory and opens
`VolumeSetDialog` BEFORE anything is enqueued — importing a 40-part set is not
something to do silently off one click.
Bulk archive picks group selected parts into one set, including unselected siblings,
and show this same confirmation once per set, followed by its gallery-name prompt.
Cancelling a volume confirmation advances to the next deferred archive; cancelling
the naming/password prompt abandons the remaining deferred picks. Ordinary unencrypted
single archives still enqueue immediately during a bulk pick.
- **Body:** heading `"Import N volumes as one archive?"`, then the volume names
  in VOLUME order (not sorted — a spanned zip's `.zip` is last, old-style RAR's
  `.rar` is first). Long sets show the first 8 and elide the rest as
  `"... and N more"`; 7z happily emits 100+ parts and the panel must not grow
  past the window.
- **Keys:** `Enter`/`Y` confirm, `Esc`/`N` cancel.
- **A gap is a REFUSAL, not a warning to click past.** Unlike `ConsentDialog`,
  this dialog has a state where confirming is simply not offered: a missing
  volume yields a *corrupt* gallery, not a partial one. On an incomplete set the
  border turns `DANGER`, the warning names which ordinals are missing, `Enter`
  returns `Pending` (the dialog stays up so the user can read WHICH volume is
  gone), and the key hint drops to `"Esc - cancel"` — only the key that actually
  does something is offered.

### Lock confirm modal (Phase 50)
Manual lock, vault switch, or quit with pending queue: default-cancel modal reads **"N imports pending — finish current file, discard the rest, and lock?"**
7z/RAR encryption is probed over the complete ordered source set before import.
Encrypted contents or hidden filenames trigger the existing masked password
prompt after naming/volume confirmation. Correct passwords move into worker
ownership; the field clears after enqueue. Missing/wrong passwords fail the queue
task with a useful error. Some encrypted-data damage is indistinguishable from a
wrong password and the diagnostic says both. Decoder opaque scratch marks F1's
secure-memory status degraded; no extraction-to-disk fallback exists.

On confirm (Y): current file completes, queue discarded, final commit-lane flush, passwords/keys wiped.
SDL_EVENT_QUIT also flows through this gate.

## Cross-vault keep-open (Phase 66)
Three modes chosen at the destination-unlock stage of Transfer/Combine dialogs via Up/Down:
- **Lock immediately** — today's behavior (default, seeded from F2 Security default).
- **Keep open 5 minutes** — sliding 5-minute window, reset by every completed transfer
  into the warm vault, never expires while a job writing into it is active.
- **Keep open for the session** — never auto-locks; wiped only by explicit user action or app exit.

**Unlock stage (VaultUnlockPicker):** the mode selector row appears; choosing it changes the
row's label. Selecting the destination unlocks if needed; if the destination matches the
app-owned warm slot, the password stage is skipped entirely (slot's warm handle is promoted to
active). First unlock each session always requires the password, regardless of mode or slot
occupation (at-rest security is unchanged). Selecting a different destination than the current
slot replaces it (old slot is wiped first). Transfer/Combine on completion with a Keep\* mode
hands the destination handle to the slot via `release_to_slot()` instead of closing it; the
transfer's success flow calls the slot's sliding reset.

**Vault manager / quick-switch:** a warm vault row displays an `"unlocked · M:SS"` or
`"unlocked · session"` badge (no fade); selecting it promotes the warm handle to active
without a password prompt (slot empties). Pressing `L` on the warm row emits `NavKind::LockSecond`
to lock it immediately.

**Badges:** an app-level corner badge (like the Phase 33 auto-lock-off badge) shows
`"2nd vault unlocked"` + the live countdown / `"for session"` whenever the second slot
occupies a key. The badge does NOT fade.

**F2 Security section:** one machine-scoped row displays the saved default (LockNow/KeepTimed/KeepSession);
Up/Down cycles it; changes persist to `second_vault.conf` immediately. Only the per-machine
default is persisted; no per-vault or per-session state is stored. The mode chosen during
unlock is never persisted beyond that session.

**Wipe/expiry:** explicit lock (`L` in vault manager), manual LockActive (`M` via the button),
vault switch, `LockSecond` nav, or app exit all wipe the slot. Idle auto-lock deliberately
does NOT (owner requirement: no key wipe except explicit user action). Expiry of KeepTimed mode
is deferred while an import/transfer/combine job writes into the warm vault, and cancelling a
job mid-operation while KeepTimed is in an expiry window locks the slot when the worker exits.

**No `.osv` change:** INDEX_VERSION stays 10. The warm slot is session-only and in-memory;
nothing persists to the vault file.

## Pull transfers (Phase 75)

In an empty gallery (including an empty vault root), `M` opens **Pull from another
vault** directly at Mode, with **Copy** selected by default. No local selection
is required; the browsed gallery is the destination.

With a local item available, `M` opens the transfer dialog with a **Direction** stage when the host provided a
browse context (the gallery grid calls `set_current_gallery(nav path)` before every
open; collection screens do not, so they keep the push-only dialog): *To another
vault* (the unchanged push flow) / *From another vault* (pull). Pull stages:
**Mode (Move/Copy) → "Source vault:" picker** (same `VaultUnlockPicker`, `include_self
= false` so "This vault" is absent; the Phase 66 warm slot works symmetrically as a
password-free source and receives the handle on Keep\* completion) → **PickSrcGalleries**
(header "Pull from another vault"; `[ ]`/`[X]` checkbox rows, Space toggles, `/`
filter, Enter confirms; a checked descendant of a checked ancestor is silently
absorbed) → the Phase 71 **Conflict** stage against the browsed gallery (Combine /
Rename `_2` / Cancel) → Running. The destination is always the currently browsed
gallery; completion status reads "Copied/Moved N of M **from** <vault>" (push keeps
"to"). Media directly in the source vault's ROOT is not pullable (documented
limitation). F1's `M` line reads "Move/copy to — or pull from — another vault".

## Copy-capable combine (Phase 76)

`Shift+M` (combine the currently browsed gallery into another) opens with a **Mode**
stage — *Move* (merge, delete the source once it empties; historical behavior, default)
/ *Copy* (union into the destination; source, its media, sub-galleries, and shell stay
untouched) — before the destination-vault and target-gallery pickers. Same Up/Down/
Enter row convention as the transfer dialog's Mode stage (shared `ui::draw_option_rows`
renderer). Completion wording follows the verb ("N copied" vs "N moved"); post-combine
navigation treats the source as gone only in Move mode. Mixed galleries (media +
sub-galleries as siblings) combine in either mode; the F1 line reads
"Shift+M — Combine gallery (move or copy)".

## Multiselect batch ops & position counters (Phase 68)

- **One selection convention everywhere:** Space toggles a tile into the
  multi-selection (Enter opens), `Ctrl+A` selects all — or clears when
  everything is already selected — on the gallery grid, the favorites/tag
  screens, and the advanced-search result panel (Results focus). **Phase 86:**
  `Shift+Space` selects the RANGE from the anchor (last Space-selected item)
  to the focused item on the same three surfaces — and when the focus still
  sits on that anchor, it fills between the two most recently selected items
  instead ("select A, select B, Shift+Space"). The grid's fill skips
  non-selectable tiles; Ctrl+A never establishes an anchor. F1 help lists
  `Shift+Space — Select range` on all three surfaces. Selected
  tiles carry the 18×18 accent square top-left (10×10 gutter marker on the
  search LIST rows).
- **B / X / M act on the selection** (focused tile when empty): B batch
  favorite (any-unfavorited → favorite all, else unfavorite all — the
  "select-all checkbox" convention), X consent-gated export, M move/copy.
  A grid selection may mix images, videos, and galleries in one run; on
  collection screens items span parent galleries and are grouped per parent.
  While imports run, M refuses with "Imports running — press Shift+I".
- **Del acts on the selection too (Phase 74)** — same focused-tile-when-empty
  rule, on the grid, the favorites/tag screens, and advanced-search Results
  focus (builder focuses keep their chip-removal Del). A mixed selection
  (media + gallery subtrees) deletes in ONE index commit
  (`vault::remove_nodes_batch`) behind a default-cancel DANGER modal showing
  the aggregate ("Delete 3 selected items?" + "1 gallery · 4 images · 12 MB");
  the summary is snapshotted at Del time, the path list rebuilt at confirm
  time from the live selection. Same Phase 50 import-queue gate as M.
- **Wheel on side surfaces:** the viewer thumbnail strip scrolls under the
  cursor (both dock sides, also during video playback; navigation re-centers),
  and the saved-search sidebar scrolls with clamped offset. Detail-panel wheel
  routing unchanged (all hosts had it).
- **`n / N` position counters:** grid chrome line (right-aligned),
  favorites/tag title line, `Results (N) · n / N` on both search result views,
  and a viewer strip-edge badge that relocates to the window's bottom-right in
  fullscreen (strip + header hidden there). Formatting via `ui::position_label`
  ("" hides the counter when the listing is empty).

Directory unlock reports incomplete conversion with an instruction to reopen
the original legacy source and resume. Missing/inconsistent media references
produce an explicit damaged-vault message instead of entering the gallery.

Legacy unlock offers **Open read-only [Enter]** and **Convert a copy [C]** after
successful authentication. Conversion is optional; Escape from its idle form returns
to this choice. Destination folder selects a parent folder for
`<source-stem>-converted.osv`; the full path is shown before conversion, and the
original file stays unchanged. Cancelling the picker retains the prior selection.
Existing read-only badges and mutation guards remain in effect.
F2 Playback has Auto-play videos and one Video decoding row: Hardware (with fallback)
or Software. Ctrl+Shift+H toggles that choice for the next clip; Ctrl+Shift+F is retired.

Favorites and tagged-collection tiles share gallery-grid thumbnails: image
thumbnails, video posters with play badges, and representative gallery covers or
sub-gallery montages. Empty galleries retain the folder icon.


## Import tag review

Dataset metadata, text tag lists, and JSON dictionaries use a shared source /
imported-tag modal. C toggles annotation cleanup (default off); Space/click toggles
inclusion; A/N affects all/none of filtered rows; / filters; R renames; E searches
and picks an existing tag. Up/Down/PageUp/PageDown navigate. Enter confirms the
review; Esc skips tags. Editing Enter/Esc accepts/leaves that edit first.

Dataset review appears after background discovery, one task at a time, including
nested/multipart archive tags. Media is already imported and is retained when
skipping tags. Folder datasets read root meta.json. Unreviewed tags never reach
the vault and are discarded on session teardown. Mapping preserves destination
metadata; cleanup never changes explicit edits. Empty results are skipped.

## Tag rename (Phase 118)
F2 Tag Colours R queues a vault-wide category rename, including structured tag
references and saved-query conditions. Preparation/save runs under App maintenance
worker ownership with progress; navigation and import attachment wait. A failed
rename returns to the same settings section with unchanged metadata. Case-only
renames work; target namespaces and malformed queries are rejected.

Selection tag editing loads and applies tags asynchronously. While the worker
owns the vault tree, GalleryGrid/ImageViewer draw only the progress modal and
block global mutations/idle lock. Esc requests cancellation before final save;
closing joins before vault teardown. Imports must be idle before opening the
editor and remain held until it closes.

Gallery/list pointer motion focuses the item under the pointer using the
scroll-aware hit test. R renames that gallery/image/video; keyboard navigation
overrides focus until the next pointer motion. Enter saves and Esc cancels.
Modal input prevents pointer movement from retargeting an open rename.

In tag administration, R opens the selected tag name for editing; Enter saves globally and Esc cancels. Case-only changes work; existing target tags are rejected. Description, fields, and saved-search tag clauses follow the rename. A category change must preserve existing fields. On success, clear the prefix filter and focus the renamed row. Read-only legacy vaults cannot rename tags.

## Legacy conversion form

Conversion uses a dedicated form, separate from ordinary unlock/create. Explain
that the source is already unlocked and remains unchanged. Group the destination
folder picker with the resulting new-vault path; label credentials as new-vault
password/confirmation. Group optional keyfile actions (use existing, create,
use none) and show the selected path plus the requirement for future unlocks.
Explain that resume uses the original destination credentials. Use font-derived
rows, bounded field widths, clickable password focus and wheel scrolling. Show
specific conversion errors and required free MiB instead of a generic failure.

Legacy conversion errors show the failing operation and reason, source ordinal or
opaque encrypted-object ID when available, and recovery guidance. Error text wraps
and the form scroll range includes every diagnostic line. Final browsing-session
open failures are distinguished from content-verification failures.

Active legacy conversion hides the selection/credential form entirely and uses the
shared centered progress modal on a clean background, like legacy upgrades. It
shows copy item/byte progress, cold reopen, authenticated bytes, source comparison,
and finalization phases. Escape requests cancellation without leaving the worker.

F3 split view: Ctrl+O opens another vault in the right pane, with registered
choices plus O (browse vault folder) / L (legacy file), password, and optional
keyfile. Headers identify vault paths. Tab chooses source; Space/Ctrl+A select;
M copies to the other pane's current gallery, with combine/rename conflicts.
Distinct-vault transfers are copy-only; read-only destinations are refused.
The secondary pane is a copy browser; full viewer/editing uses the manager.
Ctrl+W or leaving split locks the additional vault. During transfers only
progress and Esc cancellation are available, with partial copies retained.

## Gallery export (Phase 120)

Space/Ctrl+A selects galleries and media; X opens the default-cancel plaintext
warning, Y confirms, then the destination picker opens. Selected galleries include
all nested originals and empty galleries. This applies to grid, favorites/tag
collections, and advanced search. Overlapping selections export once. Existing
names are suffixed, never merged/overwritten. Progress counts files and folders
as items; Esc keeps completed output and stops between entries.

## Save failure recovery
Imports shows the metadata failure reason, operation, DB/OS codes and attempt count.
Recoverable directory failures offer R (Retry save) and advise keeping the vault open;
the gallery import footer also reports unsaved changes, including failed tag edits.
Retries save the live snapshot and resume pending imports. Busy/locked transactions
retry automatically up to three times; other failures require intervention.

Import status rows expose discovery, extraction/reading, and processing phases.
V3 metadata saves show footer progress while the gallery remains browsable. The save
itself is non-cancellable; lock/exit joins it before vault/key teardown.

Bulk rename: select tiles then Shift+R. Tab switches regex/replacement; Enter
previews then applies. F3 preserves media extension (on), F4 recursion (off), F5
case sensitivity (on), F6 all matches (off), F7 full-name detail. PgUp/PgDn scroll
preview rows. Esc cancels preparation; durable commit cannot be cancelled.
Invalid/colliding rows block the whole batch; option/text edits invalidate preview.

Meta tags: G opens selection tags, F3 switches bundle view. Up/Down selects;
Enter applies; Delete removes the application. F8 creates, F4 edits, F6 previews
definition deletion. Tab switches name/members, semicolons separate members
(backslash escaping), F5 previews affected applications and effective changes,
Enter confirms, Esc backs out. Definition edits affect all applications. Existing
manual tags and other bundle/ancestor contributions survive bundle removal.

Import snapshot saves display progress in the footer, with no recurring blocking modal.
The gallery remains browsable; applied import records refresh it before durability
completes. Saving a later edit may wait for an older snapshot to finish.
