# Changelog

All notable changes to crossfade are documented here.

## 0.8.1 - 2026-12-22

### New

- **DirectML GPU lyric sync.** `crossfade-align` can run the CTC aligner on
  DirectML with fixed-shape GPU inference and per-stage timing, while
  `--require-gpu` fails loudly if the GPU path is unavailable.
- **GPU AutoMix analysis.** Beat This! ONNX beat/downbeat inference with
  adaptive profiles, structure sections, drum-suppressed key detection and
  vocal-clash cues; built-in DSP remains the offline fallback.
- **F3 AutoMix Inspector and F4 Auto-Sync Inspector.** Session-only developer
  overlays (default off, zero work while closed) with live planner,
  analysis, queue, governor and helper state; the native backend window moved
  to F5.

### Fixes

- **Smooth lyrics sweep.** Replaced the hard mid-word highlight clip with a
  feathered horizontal alpha wipe in the docked Lyrics panel and fullscreen
  lyrics, including `[bg:...]` backing-vocal spans. Sweep position follows
  exact word/syllable layout pixels with tight monotonic smoothing, active
  word lift and UTF-8-safe glyph rendering.
- **Responsive Auto-Sync.** Automatic background GPU sync now yields to CPU
  while the Crossfade window is open/visible, keeping UI frames smooth; GPU
  work resumes when the window is minimized or hidden. Fixed the synced-count
  indicator and propagated the selected execution provider to AutoMix
  analysis jobs.
- Hardened mix-analysis sidecar parsing, planner NaN/inf guards, cache
  invalidation, strict GPU rejection paths and dual-mpv transition soak
  coverage.
- Removed legacy mpv `audio-crossfade` property probing that logged harmless
  missing-property noise on current mpv builds.

## 0.8.0 - 2026-12-22

### New

- **Polish across library and playback views.** Refined the Artist page, album
  viewer and song About panel; added balanced circular Artist recommendations,
  cleaner metadata cards, clickable artist links and richer album details.
- **Enhanced timeline and chapter navigation.** Seek bars now show clean
  chapter markers, chapter hover highlights and consistent tooltip timestamps
  across the dock, inline bar and fullscreen lyrics dock.
- **Lyrics panel refinements.** Smoother text edge fades, cleaner spacing and
  adaptive immersive lyrics rendering.
- **Echo playback effect.** Added a configurable echo effect with quick access
  in the bottom-bar More menu and delay, decay and mix controls in Settings.
- **Context menu animation.** The track right-click menu now opens with a
  steady fade instead of a geometry scale.

### Fixes

- Downloaded audio metadata, artist links and chapter caches handle missing or
  stale fields more cleanly.
- Album and Artist history navigation restores scroll position consistently.

## 0.7.8 - 2026-12-21

### New

- **Top bar, sidebar and page-title redesign.** The toolbar is slimmer and
  borderless, with centered Search + compact circular Refresh controls,
  Back/Forward in a fixed left slot, and the Lyrics / Up Next / About tabs
  lifted into the top-right slot. Page headings now live in the scrolling
  content instead of the toolbar.
- **Smooth sidebar morph.** Collapsing and expanding the sidebar (S, Ctrl+B,
  or click the Crossfade logo) animates the width, centered icons and active
  pill, fading section labels, folding playlist sections and gliding the
  footer toggle/settings controls. Scrolled rails reset cleanly to the top.
- **Browser-style navigation history.** Back/Forward track a 50-entry cursor
  history with scroll restoration, Alt+Left/Right shortcuts and mouse
  side-button support; search edits update the active entry in place.
- **Richer lyrics.** Multi-source timed lyrics with duets, echo vocals and
  cache v7; redesigned immersive stage, glass HUD, unified toolbar, energy
  circle and sidebar sync controls.
- **UI polish across the app.** Refreshed desktop theme, cards, stats and the
  Infinity Blend app icon; refreshed vector icon set; restyled queue, context
  menus, downloads filter/sort controls and sidebar sections; About tab gains
  padded layout, cleaner high-contrast descriptions, clickable inline links,
  scroll edge fades and a Retry lyrics action.
- **Radio queueing.** Queue a generated radio station without interrupting the
  currently playing song.

### Fixes

- Native stream resolution now recovers from stale or rejected URLs by
  falling back through the resolver chain.
- YouTube playlist playback resolves the correct source.
- Lyrics parsing keeps trailing parenthetical echoes and preserves background
  text across providers.
- Sidebar collapse/expand no longer clips icons or jumps rows when the rail is
  scrolled or section labels fade.
- Download page filter, album/artist context actions, row actions, and About
  tab metadata handle missing data and narrow widths more cleanly.

## 0.7.7 - 2026-12-11

### New

- **Second native resolver: WEB_REMIX + Deno/EJS.** When YouTube refuses the
  JS-free `VISIONOS` client, the native backend now fetches a `WEB_REMIX`
  player response and solves its `sig`/`n` challenges with the bundled Deno
  runtime and a vendored `yt-dlp-ejs` solver. Fallback order is
  VISIONOS → Deno/EJS → Python, and the Deno path keeps yt-dlp out of the hot
  path.
- **Resolver benchmark** in Settings → Native backend: live attempts, success
  rate, average and last timing per resolver, plus on-demand benchmark buttons
  for VISIONOS, Deno/EJS and Python on the current track.
- **Rate-limit cooldowns.** A bot-check or HTTP 429 puts the affected resolver
  on a two-minute cooldown, pauses background prefetch, and shows one
  "YouTube is limiting playback" toast per incident instead of hammering the
  network until the block gets worse.

### Fixes

- yt-dlp now uses the signed-in session from `browser.json` (exported to a
  cookie file) instead of the browser profile, which fixed "Sign in to confirm
  you're not a bot" for uncached tracks.
- Bot checks, age gates and SABR-only replies are reported as "track
  unavailable" instead of a misleading sign-in problem.
- Updated `yt-dlp` to 2026.12.6 and `yt-dlp-ejs` to 0.9.0; the installer now
  upgrades pinned packages instead of keeping an old solver.
- Prefetch uses two workers and smaller batches, waits between rounds, skips
  the track that is already playing, and no longer triggers extra resolves.
- The Python backend is warm by default, removing the ~10 s one-shot start per
  uncached track.
- Native resolution sends account cookies and falls back to the home page when
  the watch page is rate-limited.

## 0.7.6 - 2026-12-11

### New

- **Immersive lyrics visual overhaul** (PR #8): redesigned stage and backdrop,
  glass HUD, reworked lyric spacing and click-to-seek on the full-screen view.
- Un-sung lyrics stay neutral until the karaoke sweep reaches them, so the
  upcoming text no longer looks pre-highlighted.

### Fixes

- MPRIS reports the Crossfade identity and spec-correct album art.

## 0.7.5 - 2026-12-10

### New

- **Unified playlists.** Local and YouTube Music playlists now live in the same
  Playlists tab and sidebar. Account playlists are pulled by default (cached,
  read-only), open in the same track pane, and appear in Add to playlist.
  YouTube playlist rows are right-clickable with Play all, Download all
  (audio + lyrics + artwork), Export MP3 and Refresh.
- **Per-playlist sync.** Local playlists gain a "Sync changes to YouTube Music"
  toggle in the header. It stays off by default; enabling creates a private
  server copy that follows edits, disabling keeps the playlist local.
- **Lyric translation language.** Settings > Lyrics chooses the language line
  translations are written in. Cached lyrics are fetched again when the target
  changes.
- **Faster playlist page actions.** Play all, Rename, Export MP3 and the sync
  toggle share one responsive row and reflow on narrow windows.

### Fixes

- Single-click play now works for songs inside local playlists.
- Playlist action pills no longer overlap when the window is small.
- Add to playlist closes after a pick and confirms with a toast; queue inserts
  still refuse duplicates.
- Immersive lyrics: long line-synced verses split into two rows, the sung
  syllable's glow finishes while the verse rises, and the translation card is
  centred with the app's type and glass styling.

## 0.7.4 - 2026-12-08

### New

- **Single-click plays tracks** (Settings → Playback → Controls). A plain
  click starts a song instead of requiring a double click. Ctrl/Shift clicks
  and the Liked/Downloads selection lists keep their click-to-select
  behaviour, and touch taps still play on a single tap.
- **Search only on Enter** (Settings → Playback → Controls). Typing
  prefetches the results and typeahead suggestions in the background, but the
  page only updates when you press Enter. The committed search is swapped in
  from the prefetched page, so it appears instantly instead of waiting for a
  round trip.
- **Esc exits full-screen lyrics**, including when the track context menu is
  not open above it.

## 0.7.3 - 2026-12-08

### Fixes

- Lyrics: multi-artist credits are measured at the size they are actually
  drawn at, so the comma and space can no longer overlap the next name at any
  text or layout scale.
- Song About: the "Loading comments and likes" line now starts only after the
  fast metadata has arrived and the copy is on screen. It no longer types a
  few letters, disappears while the description types, then reappears fully
  typed.
- Accent follows the cover: returning to the configured accent when playback
  pauses, stops, or the option is turned off now glides over the same ~0.7 s
  as the cover hand-off instead of snapping.
- Artist page: opening an artist from **Fans also like** now sends the real
  channel id. The old code passed a reference that was invalidated while
  navigating, which sent a garbage id and left the page on
  "Backend not running".
- Artist navigation: **Back** returns to the previous artist after drilling
  through **Fans also like**, and **Forward** restores it with its name.
- Artist page: removed the **Stickiness** card.

## 0.7.2 - 2026-12-07

### Song About

- Track rows have **About this song**: it opens instantly with the cover,
  description, views and publish date, then fills in likes, upload date and
  comments (with avatars and nested replies) as they arrive. The card types its
  description out letter by letter, counts the views/likes up, staggers the
  comments in, and fades/slides both ways; click outside or press Esc to
  dismiss.
- Comments load as threads: two replies per thread with **Show more replies**,
  and five more threads as you scroll. The "Loading comments and likes" line
  waits until the About copy has finished typing and only starts typing once
  it is actually on screen.

### Artist page

- Bios get **Read more**/**Show less**, links in bios and About text are
  clickable, and **Fans also like** shows related artists as cards.
- A **Stickiness** card draws after the popular songs, animating in like the
  listening stats.

### Playback and theme

- Settings → Appearance has **Accent follows the cover**. The accent eases to a
  new cover over ~0.7 s and blends between both covers across an automatic
  crossfade instead of flashing.
- Settings → Playback has **Skip silence**.
- The playlist sidebar can duplicate a playlist or send it to YouTube Music,
  and its right-click menu is shared with the playlist view.

### Backend and session

- The native backend answers first; the Python backend is only started for
  commands the native path cannot serve (persistent when enabled, otherwise a
  disposable one-shot process).
- Session restore always lands on Home instead of replaying the last search,
  and the search query is no longer persisted.

### Windows

- Immersive visuals react to the audio, and word-timed lyrics are cached.

### Vim-style keyboard navigation

- Settings → Shortcuts has a new **Vim-style navigation** switch (off by
  default). It adds a visible keyboard cursor: `j`/`k` move through track
  rows, card grids and the sidebar, `h`/`l` move between columns and panes,
  `Enter` plays or opens the focused item, `gg`/`G` jump to the ends,
  `Ctrl+D`/`Ctrl+U` move half a page and `Tab`/`Shift+Tab` cycle the sidebar,
  content and bottom bar. `Ctrl+1`…`Ctrl+9` jump straight to a tab.
- Focused track rows get single-key actions (`f` like, `e` queue, `a` add to
  playlist, `r` radio, `o` album, `Shift+O` artist, `y` copy link, `d`
  download, `Shift+D` delete, `x` select, `m` menu), all rebindable in the
  shortcut editor. Context menus and combo boxes keep using ImGui's arrow-key
  navigation, and text fields keep normal typing.
- **Hint mode** (`f`) labels every visible control, row and card with a short
  key sequence, Vimium-style; typing the label clicks it and `Esc` cancels.
  Over 26 targets the labels automatically become two letters.
- **Command palette** (`:`): `home`, `downloads`, `search <query>`, `play`,
  `pause`, `next`, `like`, `lyrics`, `theme`, `vim`, and the rest of the tabs.
- **Settings, lyrics and editing:** settings rails/toggles/sliders/text fields
  and combo boxes are reachable by keyboard (`h`/`l` adjusts a focused slider),
  lyric lines can be focused and seeked with `Enter`, `Shift+J`/`Shift+K`
  reorders queue and playlist rows, and `Shift+V` starts a visual range
  selection.
- The mode is disabled in Studio so songwriting keeps its own single-letter
  editing keys. `Shift+L` is the new full-screen lyrics binding while vim
  navigation is on (Enter activates the cursor). Like moved to `Shift+F` so
  `f` can be the Vimium hint key.

### Shortcuts

- Modifier shortcuts are compared correctly again: SDL's modifier bits are
  converted to the shortcut table's mask instead of being compared directly.
  Bindings such as `Ctrl+F`, `Ctrl+←/→`, `Shift+←/→` and `Shift+P` work as
  documented, and rebinding a modifier combination stores the right mask.

## 0.7.1 - 2026-12-04

### Search

- Playing a song from search now starts a YouTube Music station from that song
  instead of queueing the rest of the search results, so skipping no longer
  walks unrelated hits. The search list is queued immediately as a fallback and
  replaced by the station once it arrives; a newer selection wins, a non-search
  play cancels the fetch, and a failed or empty station leaves the fallback
  intact. Albums, playlists, artists, radio and likes keep their own order.

## 0.7.0 - 2026-12-04

### Crossfade

- Songs no longer hard-cut at the end of a track when the next one has not
  been downloaded yet. Tracks appended by endless radio are now predownloaded,
  the upcoming tracks are retried every few seconds while something plays, and
  a download is kicked off when the fade window opens without a cached copy.
  Previously a failed or capped download was retried only at the next track
  start -- already past the fade window -- so the transition became a cut.

## 0.6.5 - 2026-12-04

### Home feed

- The native Home feed now walks the section-level continuations of the YouTube
  Music home page, so a feed that used to show only the three cards from the
  first page fills with songs. Live radios and podcast episodes are dropped.
- When the home page is mostly playlist/album cards, the first few songs of up
  to five cards are expanded into the feed instead of showing a near-empty list.
- The previous session's Home feed is reused at startup (at any age) and
  refreshed in the background, so songs are on screen immediately.
- A tiny response from a refresh can no longer replace a healthy feed or its
  cache; the Python fallback feed got the same filters and card expansion.

### Window chrome and icon

- New app mark: transparent artwork used in the sidebar, the taskbar and the
  window icon, with dark- and light-background variants picked automatically
  from the Windows theme.
- Hidden title-bar icon on light captions (Windows 10) and a frame border that
  follows the UI theme; Windows 11 gets a caption colour matched to the app.
- The Windows installer points shortcuts at a shipped `.ico`, so upgrades pick
  up a changed icon instead of Explorer's cached copy.

### Immersive lyrics

- View album, View artist, Start Radio and video actions now leave immersive
  mode before navigating.

## 0.6.4 - 2026-12-03

### Playlist MP3 export

- Local and YouTube playlists now have an **Export MP3** action. Tracks are
  written as 320 kbps MP3 files with ID3v2.3 tags (title, artist, album, album
  artist, track number) and embedded cover art.
- Cached audio is reused when present and converted; uncached tracks are
  fetched with yt-dlp. Files are named `Artist - Title.mp3`, and an `.m3u8` index is
  written into the destination folder so normal players can use them.
- The export runs in a detached helper with progress and Cancel, skips files
  that already exist, and keeps going past a failed track. The result and
  per-track errors are written to `playlist-export.log`.
- The Downloads tab can export the whole library at once (**Export MP3s**).
- Windows releases bundle `ffmpeg.exe` next to the app; deb/rpm packages depend
  on `ffmpeg`. `mutagen` is now an explicit backend requirement for tagging.

### Session restore

- Fixed session restore never working on Windows. Path splitting only
  understood `/`, so `mkdir()` created a *directory* named `session.json`
  instead of creating its parent; every save then failed silently. Parent
  directories are now resolved for both separators, stray directories are
  repaired, and `radio_last.cache` had the same fix.
- The last track, position, volume and tab are restored again on launch.

### Interface

- Frosted glass: the right-click menus, export dialog, Spotify import window and
  export progress card now blur the frame behind them on the GPU (same-frame
  capture, no stale background) with a tinted glass body and hairline border.
- Track and playlist context menus use icon rows, roomier spacing and an
  animated size-up + fade intro; long menus keep their scroll indicator inside
  the glass and clamp themselves on screen.
- Playlist header actions (Play all / Rename / Export MP3) and the Downloads
  delete button use the shared pill style; "New playlist" fields were restyled.
- Spotify import uses the same window treatment as the export dialog, with pill
  actions and a progress line that no longer overflows its bar.
- Clicking the album artwork (docked lyrics panel, player bar, or the immersive
  view itself) toggles immersive mode.
- The export progress card sits above the player bar, can be hidden to a small
  chip, and fades in and out.

### Fixes

- JSON escaping now guarantees valid UTF-8, so metadata containing stray
  Windows-1252 bytes no longer produces manifests the export helper rejects.

## 0.6.3 - 2026-11-26

### Spotify import

- The importer no longer takes the first YouTube search hit. It searches the
  title plus primary artist, scores candidates on title, artist and duration,
  and rejects karaoke, covers, sped-up, live and other variants when the
  Spotify title does not name them. Tracks below the confidence gate are
  reported in the UI instead of silently importing the wrong song, and the
  rejected candidates are written to `spotify_match_debug.json` for tuning.
- The Windows Spotify sign-in helper is spawned detached with a result file
  and can show its pywebview window, instead of being run through `cmd.exe`
  with a hidden window.

### Immersive lyrics

- A no-lyrics track followed by another no-lyrics track now slides both
  centred cover cards straight up and down. The staged left → up → in path is
  reserved for a no-lyrics card followed by a track with lyrics. The incoming
  track's cached lyrics state is checked at the switch, with a short fallback
  when the payload arrives late.

### Room correction

- Corrections applied before the response curves were persisted now show the
  summed EQ response of their applied bands instead of leaving the Room EQ
  page blank. New calibrations store the measured, target and corrected
  curves with the settings and with each saved room, so the full graph
  survives restarts and saved-room switches.

## 0.6.2 - 2026-11-26

### Immersive lyrics

- Unsynced lyrics no longer scroll on a timer. The mouse wheel moves the block
  at the listener's pace and the position resets on a track change.
- The immersive takeover can be entered without lyrics. It shows the
  cover/title/artist card with a loading or "no lyrics" state and keeps the
  title and artist visible on narrow layouts while the chrome is hidden.
- A track with no lyrics is centred. On a song change its cover first slides
  up, then glides to the middle; when leaving it, the centred cover returns to
  the cover column, exits upward, and only then does the next cover rise in.
- Lyric lines now wait until the cover hand-off has finished before their
  staggered entrance, so text never paints over the artwork.

### Room correction

- The measured, target and corrected response graph is saved with the applied
  correction (and with each saved room). It is no longer limited to the live
  calibration session: reopening the page, switching rooms or restarting the
  app still shows the graph, and the target/strength/filter-detail controls
  keep re-fitting it.

### Playlists

- Native playlist replies use the `id` field while the parser only understood
  ytmusicapi's `videoId`; every native playlist was rejected as unreadable and
  never cached. Both shapes now parse, the playlist's own top-level id is
  skipped, and successful loads are written to the per-playlist cache.
- Playlist rows and continuations come only from the page's main track shelf.
  Following the first continuation on the page could append an unrelated
  start-radio/recommendation list (a one-track playlist grew to hundreds of
  rows).

### Playback

- Previous/Next now use a linear in-memory navigation history with a cursor
  instead of the de-duplicated History list, which could only bounce between
  the last two songs. Next walks the forward branch before the queue.
- At the beginning of the navigation history, Previous steps to the preceding
  row of the active list when it still contains the current track, and
  otherwise restarts the song.

## 0.6.1 - 2026-11-26

### Immersive lyrics

- Unison/Better Lyrics provider with TTML syllable/word timings and enhanced
  LRC, plus translations and romanization. The provider cascade still falls
  back to YouTube timed lyrics, LRCLIB and lyrics.ovh; the payload is cached
  with the new v2 format.
- The active line uses the provider's word timings for a karaoke sweep in the
  app's own typography, with a faint glow on the current letter. Line-only
  providers use the original line renderer.
- Split cover column on wide windows, cover/title/artist state while lyrics
  load or when a track has none, and high-resolution cover URLs (maxres/1080)
  with the original thumbnail as fallback.
- Song changes now slide the outgoing cover fully off the top and the incoming
  cover in from below, with a cubic ease-in-out, a crossfading blurred
  backdrop and staggered lyric lines. Lyrics for the next three queue rows
  are prefetched.

### Home

- Endless personalized feed: the native home continuation is followed page by
  page, then an endless radio mix picks up when the home token chain ends.
  The near-bottom loader appends instead of re-fetching the first page.

### Auth

- The Python fallback uses a private runtime auth copy instead of rewriting
  `browser.json`; the app no longer restarts the backend in a loop. A genuine
  sign-in keeps the current Home list while the new feed loads.

### Fixed

- TTML `<parameter>`/`<person>` tags are not parsed as lyric lines.
- The word sweep starts when the word is current, not as soon as its start time
  is reached.
- The sweep edge line is gone.

## 0.6.0 - 2026-11-25

### The native backend

Stream resolution, search, suggestions, the search Top result, album and artist pages,
playlists (all continuation pages), radio, the personalized Home feed, lyrics, podcasts,
library playlists, likes and playlist writes are now served by a native C++ InnerTube
client instead of Python and yt-dlp.

- `VISIONOS` player for streams: plain URLs, no JS challenge, no deno, no PoToken.
- `WEB_REMIX` for browse/search/radio/home/suggestions, with continuation tokens so a
  182-track playlist returns all 182 tracks in about a second.
- Three-hour shared session; browse/search work anonymously and do not wait for it.
- Warm resolve 111–126 ms, cold ~1.2 s. Native page on **F3** with per-request traces,
  p50/p95, session state and copy-as-JSON.
- The Python backend, yt-dlp and deno stay as a permanent fallback;
  `P100_BACKEND=python` forces the old path.
- Certificates/HTTP use the existing OpenSSL/httplib stack.

### Added

- Native downloads: the resolver picks the stream and `ffmpeg -c:a copy` writes the file,
  falling back to yt-dlp. Verified in-app and with external network access blocked.
- `P100_WINDOW_SIZE=WxH` launch size.
- Fresh SAPISIDHASH computed per native request and at Python backend startup, so an
  imported session no longer looks signed out when the stored hash expires.

### Fixed

- Album tracks showing "Unknown artist": individual album rows often omit the artist, so
  album pages now inherit the header artist/ID (same behavior as ytmusicapi).
- The player bar doubling in height when the window touched the bottom of the screen. The
  inactive edge band is now reserved only on GNOME-style autohide shells and is left as
  page background, so the bar keeps one fixed height.
- `search_all` now returns the Top result card and correctly classifies album/artist
  shelves instead of adding artist rows as songs.
- The native debug window is larger and its trace table is readable.

### License

- GPL-3.0 with third-party notices.

## 0.5.5 - 2026-11-24

### Added

- **Room correction.** Measure the system at the listening position with a
  phone (QR code over a self-signed HTTPS page) or a computer microphone,
  review the measured/target curves, and apply the result through the player's
  audio filter chain — same code path on Linux and Windows. Includes
  three-sweep averaging, a trust mask for bands the recording cannot resolve,
  Balanced/Warm/Dynamic targets, a 12/20/32 filter-detail choice, saved rooms,
  and automatic room switching when the output device changes.
- **Immersive full-screen lyrics** (thanks @Tommy47x): Enter opens a
  karaoke-style takeover with a colour wipe, audio-reactive backdrop and a
  smooth scrolling focus; Esc fades back to the app.
- Live bass/treble trim for room correction, independent of the measurement.
- Bundled JavaScript runtime provisioning for yt-dlp
  (`scripts/fetch-js-runtime.sh`), required by current YouTube
  signature/n challenges.

### Fixed

- **Uncached playback on accounts in YouTube's SABR-only experiment.** Stream
  resolution now extracts anonymously first and only retries with browser
  cookies, instead of failing the challenge and skipping the fallback.
- The download cache retries clients in the same order and logs one line per
  failure; the full yt-dlp output goes to `downloads.log`.
- Wrong-song cache rejection and the public-upload fallback for Premium-only
  tracks.
- Lyrics transitions no longer zoom or bloom (crisp glyphs), long lines keep a
  stable fitted size, and the takeover fades in and out instead of cutting.

### Changed

- The main backend channel answers commands concurrently (four workers); the
  play, prefetch and metadata channels stay serial.
- Room correction lives in `settings.json` (`rq_*`) with saved rooms under
  `<config>/rooms/`.

## 0.5.4 - 2026-11-23

Rolls up 0.5.2 (sign-in fixes) and 0.5.3 (Windows in-app update fix) and adds
the backend reliability fixes from 2026-11-22.

### Fixed

- **Backend restarts no longer leave the play/prefetch workers dead.** On
  Windows the channel reader's EOF sentinel is cleared before spawning a
  replacement, so a sign-in restart no longer reports "Backend not ready" and
  leaves the Home feed empty until a manual refresh. Transient backend errors
  are suppressed while the backend is booting or restarting, and the stale
  status is cleared after a successful sign-in restart.
- **Home refresh state is generation-tokened.** A pre-login fetch can no
  longer clear `home_refreshing` or publish an old/error feed after sign-in.
- **Liked Music shows the whole playlist.** The top-level playlist id is null
  and the first quoted "id" is the author's channel id; only the top-level
  value is validated now (null accepted) and the track cap went from 500 to
  1000, so all 673 tracks appear instead of being rejected or truncated.
- **Late backend replies cannot be parsed as the next result.** A timed-out
  channel is resynced with a nonce ping after the read deadline.
- **Playlist pre-caching moved to the prefetch channel** with a cap, gap and
  retry backoff, plus request tokens so a slow fetch cannot overwrite a newer
  selection.
- **Account-scoped caches are dropped after sign-in**, including
  recommendations and YouTube playlist contents, with auth-mtime checks across
  launches, so the next Home feed is fresh.
- Protocol regression tests cover ping/resync and the Liked Music-shaped
  playlist reply.

## 0.5.3 - 2026-11-19

### Fixed

- **Windows in-app updates no longer kill their own installer.**
  `install.ps1` used `taskkill /IM crossfade.exe /T /F`. When Settings ->
  Update now launches the installer, it is a child of crossfade.exe, so `/T`
  terminated the installer too — right after downloading and unpacking, which
  is why running the installer manually worked. It now stops crossfade by
  name and its per-user venv children by executable path, waits briefly, and
  retries the in-place copy.
- The duplicated “Open YouTube Music” and “Copy link” buttons now have unique
  ImGui IDs (`##signin_*` and `##paste_*`), so the two rows cannot share
  widget state.

## 0.5.2 - 2026-11-19

### Fixed

- **Windows WebView2 sign-in is now detected.** pywebview returns each cookie
  as an `http.cookies.SimpleCookie` morsel, not an object with
  `.name`/`.value`; the helper silently skipped them, so a successful login
  persisted but the app never saw it and closing the window counted as a
  cancel. SimpleCookie, dict and attribute forms are all handled, and cookie
  names (never values) are logged to `login.log`.
- **Chromium’s two-line request-header paste works.** Chrome often copies
  header names and values on alternating lines; the cleaner treated the value
  as a continuation and reported “No Cookie header found”. It now parses both
  formats.
- **Chrome/Edge import explains yt-dlp #7271** (“Could not copy cookie
  database”) and points at quitting the browser or using the paste panel.

## 0.5.1 - 2026-11-19

### Added

- **Resilient sign-in.** Settings → YouTube Music now has a sign-in panel that
  tries whatever webview engine is installed, with no hard dependency:
  WebKitGTK 6.0/4.1/4.0, Qt WebEngine (PyQt6/PySide6/PyQt5/PySide2), and
  Windows WebView2 through the optional `pywebview` package. It shows what was
  detected, surfaces the helper's output and errors in-app, and falls back to a
  paste box that accepts any browser's DevTools output. The old path only
  caught `RuntimeError`, so missing `gi`/WebKit typelibs skipped the fallback
  and left no visible error.
- **Import an existing browser session** from Firefox, LibreWolf, Chrome,
  Chromium, Edge or Brave. It is an explicit action (never automatic), and the
  imported snapshot is verified before it atomically replaces `browser.json`,
  so an expired session leaves the current one untouched. Chromium-family
  decryption is delegated to the already-required yt-dlp.
- A shared `cf_backend.login` module owns header cleaning, SAPISIDHASH,
  cookie filtering, verification and atomic replacement; `make_browser_json.py`
  is now a thin CLI over it. The webview cookie check now requires
  `__Secure-3PAPISID` as ytmusicapi does.
- Python regression tests for header cleaning, cookie mapping, SAPISIDHASH,
  atomic install, yt-dlp cookie extraction and the helper CLI/`--probe`.

### Changed

- **Refresh rate now defaults to Auto**, so 120/144/240 Hz monitors render at
  their native rate while the interface is moving. 60 Hz displays behave
  exactly as before; playback and idle budgets are unchanged.
- **OAuth is hidden from Settings** for now. The backend remains available as
  an experimental CLI path with your own Google Cloud client. An existing
  `auth_mode: "oauth"` config shows a one-click switch back to browser cookies.

## 0.5.0 - 2026-11-19

### Added

- **Display refresh rate setting.** Settings -> Appearance now offers 60, 120,
  144, 240 and Auto. Auto follows the monitor's current refresh rate (capped at
  240 Hz). The setting only raises the frame budget while the interface is
  animating, scrolling, handling input or showing video; playback and idle
  cadences are unchanged, so high-refresh rendering costs nothing while parked.
  The default stays 60, so existing setups keep their current power use. This
  replaces the old `ui.frame_active_ms` tunable.
- **Update checks on Linux.** The existing GitHub release check now runs on
  every platform (at most once a day), and **Settings -> Updates** shows the
  installed and latest versions, the last check, a manual **Check now**, and a
  toggle for automatic checks. A newer release still surfaces as a toast.
- **Linux self-update** for writable user installs: AppImage, the release
  tarball, and prefixes created by `./install.sh`. **Update now** downloads the
  matching asset, verifies it against the release's new `SHA256SUMS`, stages
  it, and then applies it on **Restart & update** or the next normal launch.
  Settings, library, downloads and the Python venv are preserved; only the venv
  requirements are refreshed when they change. Package-managed installs
  (deb/rpm/Arch/Gentoo, `/usr`, `/usr/local`) are never rewritten and fall back
  to opening the release page.
- The release workflow now publishes `SHA256SUMS`, and the rpm package now
  depends on `curl` (already required for thumbnails and update checks).

## 0.4.2 - 2026-11-19

### Added

- **Rebindable keyboard shortcuts.** Settings -> Shortcuts is now a full editor:
  click a binding, press the new keys (Esc cancels), reset per row or all,
  with duplicate bindings flagged. Overrides are stored in
  `<config>/shortcuts.json`. The shortcut help popup and the README table now
  follow the same registry.
- **Scroll to top** — press **T** (rebindable) to jump the current list back to
  the start, the same action as the floating back-to-top button.
- **Toggle low power mode** — press **Shift+P** with a toast confirming the new
  state (and a note when the battery setting keeps it on).
- **Settings -> Tunables.** A searchable panel with every value that used to be
  hardcoded: playback retries and fades, search/typeahead debounce and limits,
  prefetch counts, video sync thresholds, frame budgets, scroll physics, toast
  timing, layout spacing and radii, thumbnail decode limits, party rate limits,
  diagnostics watchdogs, and the backend's cache/timeout/alignment constants.
  Overrides are stored in `<config>/tunables.json`, each row has a reset button,
  and there is a **Reset all**. Backend values are marked `restart` because the
  Python process reads them at startup.
- The backend now reads `tunables.json` at startup, so tunables marked
  `restart` reach both C++ and Python without a rebuild.

### Fixed

- **Repeated touch drags on the bottom bar.** One drag could leave the tracked
  finger latched (a missed or rewritten FINGERUP), after which ImGui filtered
  every new press as a duplicate and the volume/seek sliders stopped responding
  to touch. A new touch now clears a stale gesture, a release from the same
  touch device ends it even if the finger id changed, and the input layer
  reconciles with ImGui's button state each frame.

## 0.4.1 - 2026-11-19

### Added

- **Search field on the guest Home page.** With no account the feed is empty, so
  Home now shows a search box centred on the page, with a "Log in to see
  YouTube's feed" hint and sign-in kept one button away. Signed-in users keep
  the populated feed and the header field.
- **Video and lyrics side by side.** The music-video page now replaces only the
  list: an open lyrics panel stays docked beside the picture. Theater mode
  still takes the full width.
- **Videos work from search results.** Starting a search still drops the video
  page, but pressing **V** on a search result now opens that song's video while
  the search stays up; before, the page closed itself on the next frame.
- **Scroll edge fades** on list pages and the lyrics panel (configurable height,
  0 disables them) with a floating **back to top** button.
- **Touch drags on the bottom bar.** The seek strip, the seek slider and the
  volume slider now follow a finger; the seek commits once, on release, so a
  drag does not hammer mpv.
- **Video stream recovery.** A video whose cached URL 403s, or a stream that
  never finishes loading, is re-resolved once in the background and falls back
  to audio-only with a notice when it still cannot play.

### Changed

- **Glowing separators are off by default.** The option is unchanged in
  Settings -> Appearance; new installs get the plain hairline.
- The ambient backdrop gets deeper glow spots and slow drift, and UI elements
  can be scaled individually.
- A new search query jumps the list back to the top instead of keeping the
  previous scroll offset.

### Documentation

- README: Windows is documented as a first-class platform alongside Linux, and
  the source-size table now lists line counts per folder.

## 0.4.0 - 2026-11-18

### Added

- **Studio (songwriting) mode.** A new **Studio** tab keeps song ideas as
  projects: pick a beat from the queue or from local audio files, see its
  waveform and beat analysis on a stationary-playhead timeline, set cues, and
  write lyrics with a 1:1 cue link per line. Each project is one JSON document,
  so it survives restarts and exports with the rest of your data.
- **Music video playback.** Press **V** (or the bottom-bar video button) to
  show the current track's video in the main area while the audio keeps playing
  on its own player — pause, seek and track changes stay in lockstep. The
  track's own upload appears immediately and a matched official video is
  hot-swapped in at the same position, with the audio/video offset measured
  once by cross-correlation. Matches are cached for 30 days, resolved stream
  URLs for an hour, matched videos can be downloaded for offline use, and
  **F** or double-click toggles theater mode.
- **Public party links.** A party can now be shared over a Cloudflare tunnel as
  well as over the same Wi-Fi. `cloudflared` is detected, and Settings → Party
  says so when it is missing.
- **Party guests can move a song to the top of the queue.** Every song in
  **Up next** on the guest page is now tappable (and keyboard accessible):
  tapping one moves it ahead of everything else so it plays next.
- **Optional guest media controls.** A new **Settings → Party → Let guests
  control playback** toggle (off by default) adds play/pause, previous and next
  buttons to the guest page, rate-limited per guest.
- **Guest mode.** Without `browser.json` the app now starts unauthenticated
  instead of failing: search, albums, artists, radio, lyrics, podcasts,
  downloads and local playlists work, and the Home, YouTube and Podcasts tabs
  link straight to sign-in.
- **Top result.** Search shows a hero band with the best match above the other
  results.
- **Local audio files** can be added to the library and used as Studio beats.
- **Backend debug window** (**F2**) shows the backend channels and their recent
  traffic.
- **Gentoo packaging** under `packaging/gentoo/media-sound/crossfade`.

### Fixed

- Playlist write-back parses ytmusicapi item ids correctly again, so removals
  and reorders reach the server.
- Scrolling over the bottom-bar volume slider changes the volume (5% per notch,
  with fractional touchpad deltas accumulating) as the README always claimed.
- MPRIS PlayPause updates the app's own play state, and promoting a crossfade
  preserves a pause.
- Session restore only seeks the restored track, local files are excluded from
  radio seeds, and restored queues keep their paused state.
- Endless radio retries with backoff when a refill comes back empty instead of
  silently stopping.
- A manual track pick cancels a stale fade target instead of leaving it set.

### Changed

- **Thread safety:** podcast and YouTube library state is published under a
  per-view mutex, artist detail data is locked, inline error strings share a
  leaf mutex, and backend status is read through accessors.
- The backend prunes and caps its in-memory stream URL cache like the disk
  cache; backend stdio is pinned to UTF-8 and yt-dlp resolves are time-bounded.
- ZIP import bounds the manifest size, the entry count and the staging path
  (including Windows backslash traversal), and export no longer follows
  symlinks when walking cache trees.
- On Windows, the backend writer loops until a command is fully sent and
  oversized replies are capped.
- Reviewed-but-deferred issues are recorded in `docs/KNOWN-ISSUES.md`.

## 0.3.3 - 2026-11-08

### Fixed

- **Smooth 60 FPS on Windows.** The main loop timed the next frame from the
  moment `SDL_GL_SwapWindow()` returned, so its 16 ms sleep stacked on top of
  vsync's own block and animated frames landed ~33 ms apart — a hard ~30 FPS
  cap, and lower once a frame took a few milliseconds to build. The deadline is
  now anchored to the start of the frame, so vsync alone paces 60 FPS and the
  sleep only fills whatever time is left. Linux looked fine because Mesa and
  compositing window managers return from the swap immediately.

## 0.3.2 - 2026-11-08

### Added

- **Right-click → Download is back.** Any track list can keep a song offline
  from its context menu; cached songs offer **Remove download** instead.
  Downloads appear in the Downloads tab as soon as the worker finishes, and
  the removal action updates the list immediately.

## 0.3.1 - 2026-11-08

### Added

- **Windows desktop integration.** Native System Media Transport Controls
  (media flyout, hardware media keys, lock screen, album art, timeline seek)
  and WinRT track notifications with cached cover art. Signing in now uses a
  Tkinter window plus your default browser instead of requiring WebKitGTK,
  Firefox cookie import works on Windows, and an already-running app picks up
  a new session automatically.
- **Windows warm start.** The single-instance warm start now works on Windows
  through a per-session named pipe: `--warm`, `--toggle`, `--quit` and
  `--new-instance` behave like the Linux build. The Windows installer asks
  whether to start crossfade hidden at sign-in, so reopening it from the Start
  Menu is instant.
- **No console window on Windows.** The app links as a GUI application; helper
  processes (backend, yt-dlp, curl, login) are started without console windows.
- **Reliable predownloading.** The installer now provides Deno and
  `yt-dlp[default]` (the EJS challenge solver), which current yt-dlp releases
  require to download YouTube audio. Downloads are launched directly (no
  `cmd.exe` quoting), fall back to the cookie-free `visionos` client, and
  failures are recorded in `<config>/downloads.log` instead of being silent.

### Fixed

- Windows sign-in no longer fails with `No module named 'gi'`, and the backend
  is found through a dev-tree or installed venv.
- Seeking on Windows no longer occasionally jumps to the next song: a natural
  crossfade is suppressed for a settling window after any seek, and the media
  flyout's duration refreshes when mpv reports the new track.

## 0.3.0 - 2026-11-08

### Added

- **Warm start.** Closing the window can park crossfade resident behind a
  single-instance socket. Launching `crossfade` again is **0 s of startup**:
  it raises the existing window instead of rebuilding the UI, backend and
  caches. `--warm`, `--toggle`, `--quit` and `--new-instance` expose the
  behaviour from the shell, and Settings chooses whether the backend stays
  warm or is parked.
- **Configurable multi-band equalizer.** Choose 5, 10, 15, 31 or a custom
  number of bands, with presets, per-band frequency/gain/Q, and vertically
  scrollable faders that stay usable at every UI scale.
- **In-app ZIP data transfer.** Settings → System → Data transfer exports
  selectable sections (settings, sign-in, library, album/artist caches, lyrics,
  thumbnails, downloaded audio, logs) to one portable ZIP and restores it on
  another machine. Import runs after the app closes, keeps a
  `crossfade-pre-import-*` safety copy, validates paths, and rebases old
  Linux/Windows audio paths by track id.
- **Full diagnostics report.** One bundle with system/CPU/GPU/SDL/mpv/Python
  versions, startup phase timings, task/backend timing, RSS/PSS, cache sizes,
  live state and recent logs, plus a history toggle.
- **Low power mode.** A Settings → System → Power toggle caps the UI at ~4 FPS
  during playback, disables motion, and skips speculative stream warming,
  background downloads and cover sweeps. It can turn itself on when the system
  reports battery power, and `--low-power` / `P100_LOW_POWER=1` force it for a
  session without changing saved settings. Playback itself is unaffected.
- **Shader-generated hero blur.** A cached glass/cover blur with aspect-preserving
  sampling replaces the old per-frame hero blur work.
- **Podcasts.** A first-class Podcasts tab backed by `ytmusicapi`: browse saved
  shows, search the YouTube Music podcast catalogue, open a show with its
  recent episodes, play episodes through the normal queue, save shows locally,
  and download a single episode or a whole show for offline listening.
- **Spotify playlist import.** Paste a public Spotify playlist link in
  Playlists; crossfade reads its track list, matches each song on YouTube
  Music, then creates a local playlist. Optional Spotify sign-in stores an
  `sp_dc` cookie for private playlists.
- **Seamless Google sign-in.** Settings can open a real WebKitGTK sign-in popup
  (WebKit 6/GTK4 or WebKit2GTK 4.1/GTK3) and write `browser.json` directly once
  the session cookie appears. If WebKitGTK is missing it imports the existing
  Firefox session instead. No OAuth client keys or manual header copying.

### Changed

- **Startup is much faster.** The Python backend, library data and optional
  workers load in parallel with window/GL init; the UI is shown before the
  backend is ready, and early commands are gated on readiness. Cold start to
  first audio is now ~0.35 s on the author's machine, with the window painted
  in ~0.30 s.
- **Settings redesigned.** A two-pane layout with a vertical category rail,
  rounded section cards, a live scale preview, custom sliders, switches and
  segmented controls. The centred column is gone; content stays left-aligned
  and reflows cleanly at 75%, 100% and 200% scale.
- **Fine-tune works for every element.** Top navigation, search bar, bottom bar,
  track thumbnails, row spacing, bottom cover, transport controls, seek/volume
  bars and the lyrics cover all honour their individual multiplier.
- **Downloads sync is ~60× faster.** The page updates from cached audio
  metadata in ~20 ms instead of ~1.2 s, and cached-audio lookups probe known
  extensions instead of scanning the whole cache.
- **AppImage** now ships `libjack.so.0` and puts the bundled library directory
  on the loader path, fixing the startup failure on systems without JACK.
- **Theme.** Spotify-style green accent and a header credit; albums, artists and
  podcasts share the same animated hero and staggered lists.

### Removed

- **Visualizer.** The experimental audio-reactive page and its `parec` capture
  thread were removed. It kept capturing system audio after the page was closed
  and pinned the UI at 60 FPS, so it was a poor trade for power.

### Fixed

- **Seek bar pinned the UI at 60 FPS.** The knob spring never settled while a
  track was playing (the target moved by more than its snap threshold each
  frame), so every song ran the full layout + GL redraw at 60 FPS. The spring
  now only runs while hovering/seeking or briefly after a seek; steady
  playback returns to the 10 FPS budget.
- **Settings pinned the UI at 60 FPS.** The animated equalizer in the live
  preview requested a frame forever. It is now static.
- **Per-frame style rescaling.** `apply_ui_scale()` no longer re-runs
  `ScaleAllSizes()` and the full palette assignment on every rendered frame.
- **Bottom bar read mpv properties synchronously every frame.** It now uses
  the cached time/duration observers.
- **Thumbnails were uploaded at full 1280×720 resolution.** Covers are now
  box-downscaled to at most 512 px before the GPU upload.
- **UI freezes after background work.** The worker registry could deadlock:
  a task published its `finished` flag before releasing the registry mutex, so
  `spawn()` could join it from inside that same mutex while the task waited for
  it. Browsing Radio, Podcasts or History could hang the main thread
  permanently. Finished is now published after the mutex is released, with a
  stress test covering it.
- **Hang diagnostics.** A watchdog now detects a main loop that has not ticked
  for ~60 s, writes `hang-<time>.log`, and signals the stuck thread so the
  normal crash log includes its stack.
- **Party search no longer freezes.** Speculative stream warming moved to a
  dedicated backend channel, so a slow yt-dlp resolve cannot hold up a guest
  search (or the app's own search/metadata requests). A failed lookup now
  reports "search unavailable" instead of being cached as no matches.
- **Radio station error panel.** The retry panel no longer trips ImGui's
  `SetCursorPos` boundary assert when the page is closed.
- **Download and history crashes.** Deletes are deferred and serialized against
  the background metadata finalizer, so a delete can no longer race a
  half-written sidecar or a widget rebuild.
- **yt-dlp cookies and user agent.** `cookiesfrombrowser` is passed as a tuple
  in the warm extractor, and the broken custom user-agent option was dropped.
- **Queue/session restore.** The startup split no longer drops the restored
  queue, and quitting with no track loaded keeps the last session instead of
  erasing it.
- **Album fetch race.** An album page closed while its fetch was still running
  can no longer touch freed state.
- **Persistence escaping.** JSON writes are escaped consistently, including
  notes, party names and playlist metadata.

## 0.2.0 - 2026-11-05

### Added

- **Local SQLite library.** Likes, playlists, the queue, history, play counts and log,
  saved albums/artists, and downloaded-track metadata now live in `library.db`, backed
  by the vendored SQLite amalgamation with FTS5. Audio files stay in `audio_cache/`.
  `settings.json` and `session.json` remain JSON. Existing JSON data is imported once,
  backed up to `library-backup-*`, and left in place as a fallback if the database can't
  be opened.
- **Local library in every search.** Normal search now merges library matches ahead of
  YouTube results, so downloaded and liked tracks are one query away. Search animates
  its first batch once and only new rows after that.
- **Diagnostics panel** in Settings: copy a diagnostics bundle, run an SQLite integrity
  check, back up the library, open the config folder, view recent log lines, and toggle
  **Safe mode on next launch**. Crashes now write local `crash-*.log` (Linux) or
  `crash-*.dmp` (Windows) files.
- **Undo** for clearing Up Next, deleting a playlist, and the Danger Zone reset buttons.
- **Onboarding copy** in the empty Home state.
- **Tests and CI.** CTest now covers the library, party queue/link helpers, crossfade
  decisions, cache eviction, JSON/lyrics parsing, sessions, playlists and settings.
  CI runs GCC and Clang builds, ASan/UBSan, TSan, the Python backend protocol test, and
  a `scripts/bench.sh` resource report.

### Changed

- Empty Home states now point at search, party mode, and the shortcut help instead of
  only suggesting a refresh.
- Search and Refresh stay pinned to the right edge and adapt to narrow windows.
- The source tree is split under `src/` (app, core, playback, data, net, ui, party).
- Cookie and OAuth backends share one command loop in `py/cf_backend/core.py`.
- Short-lived workers are tracked and drained on shutdown; SIGTERM exits cleanly and
  closes SQLite without leaving a WAL behind.

## 0.1.10 - 2026-11-04

### Added

- Artist pages now keep the original five top songs and offer a **Load 5 more
  songs** button, paging through the artist's full songs shelf. The backend
  caches the full list per artist, and expanded lists persist in the artist
  cache.

### Changed

- Crossfade visuals now switch the bottom bar metadata, progress, lyrics and
  backdrop around the visual midpoint. The volume slider stays at the user
  volume instead of showing the temporary fade gain.
- Added the optional **Smooth backdrop shader**: one full-screen pass with
  in-shader dithering, replacing the layered ImGui ellipses. It is toggleable
  in Settings and syncs its colour wash with the crossfade midpoint.
- Removed the dark panel-wide tab-switch fade; scroll edges now fade the
  content itself (track rows, media cards and lyric lines) so the backdrop is
  never covered by a sampled colour band.
- Radio seed cards keep their entrance pop but no longer fade their cover
  images, and the Station Tracks list waits for the seed cards to settle.
- README Party-mode docs refreshed with new host and Present QR screenshots.

## 0.1.9 - 2026-11-04

### Added

- **Windows auto-update.** At startup the app checks the latest GitHub release
  and offers **Update now** in a toast. The updater launches the one-click
  installer in its own console, which installs the new build and asks whether
  to restart crossfade. Linux remains on package-manager/manual updates.

## 0.1.8 - 2026-11-04

### Fixed

- Party guest page: cover art in Up Next now resolves for host playlist tracks
  too, not only the current song and guest requests. The host registers cached
  artwork for the next 40 queue rows and downloads missing thumbnails in the
  background; the phone retries until they are ready.

## 0.1.7 - 2026-11-04

### Added

- `Q` opens the Up Next queue, matching the bottom-bar queue button.

### Fixed

- **One global Up Next queue.** Starting a playlist/album/artist/radio now
  replaces the queue with that list, and both manual Next and natural
  end-of-track pop the same queue. Previously manual Next skipped the queue,
  so guest party requests (and other queued songs) only played when a track
  ended by itself.
- Guest requests still outrank the host playlist but stay below explicit
  **Play next** pins; the party queue cap now counts guest requests instead of
  the whole host playlist.

## 0.1.6 - 2026-11-04

### Changed

- Guest party page: ambient accent glow and glassy cards that follow the app's
  palette, clearer "Search YouTube or paste a link" copy, and an Add/Search
  button that switches automatically.
- Search result thumbnails retry the local art endpoint before falling back to
  a music-note placeholder, so results no longer show broken images while the
  host finishes caching artwork.

## 0.1.5 - 2026-11-04

### Added

- **Party mode** — start a local-network listening party from the new **Party**
  view (or press `P`). The host shows a QR code and link; guests on the same
  Wi-Fi open a self-contained mobile page to add YouTube / YouTube Music songs.
- Optional host approval for guest requests, fair round-robin guest queueing,
  per-guest limits (songs, cooldown, video length) and a queue cap.
- Fullscreen QR code for a TV or projector, with `Esc` to return.
- Guest page search with add, undo, now-playing progress and Up Next.
- `meta <video_id>` command in both Python backends for lightweight track
  metadata lookups without resolving a stream.
- Party settings persist across restarts; the party token, guest ids and guest
  names never touch disk, and the party never auto-starts.
- Android 16+ connection help: Chrome may require the **Nearby devices**
  permission before it can open a LAN address such as the party link.

### Changed

- **Party tab overhaul.** The tab now uses the same animated hero style as
  Radio. **Start party** puts a working QR code on the page immediately; setup
  fields moved to **Settings → Party**, with a direct shortcut from the hero.
- **Present QR** is now a true top-most modal: it dims the app, blocks clicks
  to tabs and lists, and closes with `Esc` or the close button. Starting a
  party no longer auto-opens fullscreen.
- The floating party indicator moved out of the now-playing panel and toast
  stack, and the connection help includes a `/healthz` link for phone-side
  diagnostics.

### Security

- Party HTTP server binds to one LAN IPv4 address, validates `Host`, requires a
  per-session token plus an HttpOnly `SameSite=Strict` cookie, and rejects
  state-changing requests without the `X-CF: 1` header.
- Inputs, guest count, queue length and the request inbox are bounded; only
  validated artwork ids are served from disk.

### Testing

- Added unit tests for link parsing, queue interleaving and input sanitising,
  plus a headless HTTP smoke test. Tests are opt-in with
  `-DCROSSFADE_BUILD_TESTS=ON`; `./mk` is unchanged.
