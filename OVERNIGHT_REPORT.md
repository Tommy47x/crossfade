# Overnight Hardening Report

Date: 2026-12-22
Branch: `overnight/hardening` (based on `main` @ `12a9c34`, untouched)
Status: Overnight gates originally recorded as **Release Blocked** below.
Subsequent explicit maintainer instruction overrode the release gate; this
branch is merged and released as `v0.8.1` (see `CHANGELOG.md`).

## Commit Log (branch only)

| Commit | Phase | Summary |
|---|---|---|
| `59cacb7` | baseline | checkpoint AutoMix/AutoSync baseline before overnight hardening |
| `42f9143` | pre-1 | robust idle detection when Windows last-input probe stays pinned at zero |
| `993c09d` | 1 | DirectML GPU lyric sync with fixed-shape CTC and stage profiling |
| `a74721e` | 2 | Beat This GPU analysis, structure sections, drum-suppressed key and adaptive profiles |
| `a65eb91` | 3 | F3 AutoMix and F4 Auto-Sync inspector overlays (default off) |
| `528dccd` | 4 | strict GPU errors, planner/cache fuzz guards, 8 s DML CTC and 64-transition soak harness |
| (this report) | 4/report | `OVERNIGHT_REPORT.md` |

## Phase 1 — DirectML GPU Lyric Sync

Implementation:
- Official Windows DirectML ORT `1.24.4` + `Microsoft.AI.DirectML 1.15.4` provisioned by `scripts/fetch-onnxruntime.ps1` with pinned NuGet SHA-256s, laid out as `build/onnxruntime-dml/win-x64-1.24.4/{include,lib}`; runtime DLLs copied beside executables.
- `CROSSFADE_USE_DML` detection in CMake; `align_onnx.cpp` selects `OrtSessionOptionsAppendExecutionProvider_DML` with `DisableMemPattern` + `ORT_SEQUENTIAL`, logs the selected adapter, and records provider.
- Strict `--require-gpu`: rejects `--ep cpu`, rejects missing/unsupported EP compilation, rejects session fallback to CPU; CLI exits non-zero with explicit error. `--require-gpu` also bypasses mix-analysis cache so it cannot pass without exercising GPU.
- Full-song DML uses a fixed `sequence_length` shape to fuse the whole CTC graph; 8 s chunk without overlap chosen after chunk sweep. Anchored windows remain dynamic.
- Stage profiler `align_profile.{h,cpp}` logs decode / stage load / inference / clamp / total; verbose per-call timing gated by `CROSSFADE_ORT_VERBOSE`.

Benchmark fixture: 236.56 s `track.webm` + plain `lyrics.lrc`, `--no-vocal-sep --no-stem-cache`, temp config/cache dirs. Ryzen 7 5700G (8C/16T), Radeon RX550/550 Series (only GPU).

| Run | Provider / settings | Wall | `stage2_infer` | Chunks | Output |
|---|---|---:|---:|---:|---|
| CPU baseline, final ORT | `--ep cpu --threads 8` | 46.82 s | 45.39 s | 12 (25 s/5 s overlap) | 31 lines, exit 0 |
| DML 12 s fixed (initial) | `--ep dml --require-gpu --threads 16` | 33.67 s | 31.03 s | 20 | exit 0 |
| DML 10 s fixed | same | 31.78 s | 29.62 s | 24 | exit 0 |
| **DML 8 s fixed (final)** | same | **30.89 s** | **28.80 s** | **30** | **31 lines, exit 0** |
| DML 6 s fixed | same | 31.08 s | 28.87 s | 40 | exit 0 |

Final apples-to-apples speedup: **~1.52× wall / total process time** (wall 46.82 s → 30.89 s; total 46.79 s → 30.76 s). A separate final DML 8 s run with concurrent `Get-Counter` sampling took 32.25 s wall / 31.38 s total (counter overhead), i.e. still **1.45–1.49×**; that sampled run measured `\GPU Engine(*)\Utilization Percentage`: **87.9 % average, 102.5 % max** across process instances (13 samples, ~2 s cadence). DirectML adapter log: `adapter 0 (Radeon RX550/550 Series)`; provider line: `provider=DirectML adapter 0 (Radeon RX550/550 Series)`.

Strict gate checks:
- `--ep cpu --require-gpu` (align): exit `1`, stderr `--require-gpu rejects --ep cpu`.
- `--ep cpu --require-gpu` (mix-analyze with Beat This model): exit `1`, `Mix analysis failed: --require-gpu rejects --ep cpu`.
- `--beat-backend dsp --require-gpu`: exit non-zero, `--require-gpu rejects --beat-backend dsp`.

Limitation: on this RX550 the final speedup is ~1.45–1.52×, not the earlier hoped-for ~1.8–1.9× (the previous CPU number compared against old ORT 1.20.1; current CPU baseline uses ORT 1.24.4). GPU execution is verified real and end-to-end, but see **Release Blocked**.

## Phase 2 — AutoMix on GPU

Implemented in `src/playback/automix.{h,cpp}`, `crossfade.{h,cpp}`, `app_playback.cpp`:
- **Beat This! ONNX** (MIT, `danigb/beat-this-rs` `model-large/beat_this.onnx`, 83,162,650 bytes, SHA-256 `5F810DEBE53459B559127FB55BBAD40035BB47CC567B20E501670F968C770F02`, stored only at `%APPDATA%\crossfade\models\beat_this.onnx`, never committed).
- Exact upstream Mel preprocessing: 22.05 kHz mono resample, n_fft=1024, hop=441, 128 Slaney mel 30–11000 Hz, reflect pad, Hann window, amplitude/√win, `log1p(1000 * max(mel, 1e-10))`. Filterbank is stored sparse (per-bin non-zero mel bands) to cut ~15× multiply-adds.
- Fixed `[1,1500,128]` frame chunks with 6-frame border, keep-first reverse aggregation, beat/downbeat peak picking + mean-cluster dedupe + downbeat-to-nearest-beat snap matching the reference postprocessor.
- DirectML shared fixed-shape session (`time` dimension override to 1500); strict GPU when requested; provider logged. Pure C++ runtime — no Python, no yt-dlp for analysis.
- Sidecar schema bumped to v2 (`schema_version=2`, `analyzer_schema_version=2`): adds `sections[]` (start/end/energy/novelty/label_hint), `first_vocal_sec`, `last_vocal_sec`. Cache keys and loaders reject v1/stale analyzer versions.
- Structure segmentation: 15-d frame features (12 chroma + energy + vocal + spectral centroid, constant dims zeroed, unit-normalised), Foote checkerboard novelty with Gaussian kernel, peak thresholds and downbeat snapping; labels intro/body/breakdown/outro. Fixes cancellation bug in initial novelty kernel.
- Drum-suppressed chroma key: per-bin temporal median harmonic estimate minus 1.6× per-frame broadband percussive floor; returns key/Camelot.
- Vocal clash: `vocal_clash_score_at` from outgoing last-vocal / incoming first-vocal overlap; planner slides fade to outgoing vocal tail, shortens overlap, or sets `use_vocal_dip`.
- Adaptive profiles: `Gapless` (explicit guardrails only: same-album consecutive / exclusive audio), `SmartTrimFade` (`TrimCrossfade`), `BeatMatchPhrase` (`BeatMatch`), `SmoothFilterFade`, plain `Crossfade` fallback. Low beat confidence and missing/pending/stale/invalid analysis now fall back to **plain Crossfade** (configured plain duration, or 4.0 s default when plain disabled); never silent Gapless. Planner sanitizes NaN/inf inputs and cues.
- Runtime: `RuntimeMixState` adds vocal-pocket outgoing gain bell (~−3.4 dB at midpoint when `use_vocal_dip`) and `warm_filter`; outgoing/incoming gains multiplied in the dual-deck ramp. `SmoothFilterFade` appends `treble=g=-4:f=6500` warm shelf to the audio filter chain during the blend (cleared after swap).
- Optional Signalsmith Stretch stem bridge remains default OFF/disabled (`use_stem_bridge=false`); not downloaded because overnight download allowance was limited to ORT DirectML + Beat This model.

Benchmarks (temp config, 236.56 s `track.webm`):

| Analyzer | Provider | Wall | `beat_this_infer` | Result |
|---|---|---:|---:|---|
| Built-in DSP (`--beat-backend dsp`) | CPU | 1.73 s | — | BPM 93.8 (inaccurate), F major 7B |
| Beat This!, `--ep dml --require-gpu` | DirectML | 12.00 s | 8.46 s (8 chunks) | BPM 136.36, F major 7B, 481 beats, 179 downbeats, 18 sections |
| Beat This!, `--ep cpu` | CPU | 12.21 s | 8.90 s (8 chunks) | same BPM/key |

Synthetic validation (`test_mix_cli`, generated fixtures, no committed model):
- Accented 120 BPM click, 24 s: **BPM 120.00**, 48 beats, **12 downbeats exactly every 2.0 s** (bar-1 every 4 beats); log shows `provider=DirectML`, exit 0 under `--require-gpu`. Optional GPU check runs when model found and ONNX support compiled.
- Drum-suppressed key fixture (C major triad under loud broadband drums): **C major / 8B**.
- Existing pulse fixtures 120/124 BPM pass schema-v2 sections/cue bounds checks; cache sidecar second run hit verified.

## Phase 3 — F3 / F4 Developer Overlays (default OFF)

- New `src/ui/ui_inspectors.cpp` + `src/app/inspector_format.{h,cpp}`.
- `F3` = **AutoMix Inspector**: live state/pending/active/progress, current plan/profile/reason/cues/ratio/bars/bass-swap/vocal-dip/warm-filter/clash/compat/stem-bridge, planner gate checklist, A/B cached analysis blocks (BPM/key/trim/cues/vocal bounds/beats/downbeats), scrollable sections list, formatted snapshot + copy button, 60-line recent AutoMix decision ring.
- `F4` = **Auto-Sync Inspector**: scheduler busy/job/tier/kind/stage/percent, pause 1h, governor reason/blocked process/CPU/GPU/idle/VRAM/battery/fullscreen, queue counts and item list, helper path/EP/threads/device, last result/error, formatted snapshot + copy button.
- `native_backend_debug` moved to `F5` to free `F3`; both new shortcuts registered in Developer shortcut group and work through shortcut system.
- Closed state: both draw functions return immediately before accessing any state, allocating, or calling ImGui; frame interval cap (100 ms) only applies when one flag is true; flags default false and are session-only/not persisted. No normal UI redesign.
- Unit tests: `test_automix` validates `mode_name` profile names, snapshot/checklist formatters, 60-line ring cap, NaN/missing sidecar output; `test_sync_scheduler` validates `format_autosync_snapshot` state/governor/queue/helper fields and idle vs running output.
- F3/F4 GUI interaction was not manually clicked in a live window during the run (unit-tested formatters + successful full app compile); residual visual risk noted under Deferred.

## Phase 4 — Hardening, Fuzz, Soak, Benchmarks, Read-Only Audit

Test matrix:
- ONNX ON build (`build-dml`, DirectML 1.24.4): **24/24 ctest passed** (including `automix`, `mix_cli`, `dual_mpv`).
- ONNX OFF build (`build-onnx-off`): **24/24 ctest passed**; optional Beat This test correctly skips when ONNX support is not compiled.
- `test_mix_cli` manually with `CROSSFADE_TEST_REQUIRE_GPU=1`: pass, DirectML strict Beat This 120.00 BPM / 12 downbeats.
- DRM/ORT warnings: only benign ORT `VerifyEachNodeIsAssignedToAnEp` shape-op notice; no test failures.

Hardening fixes found by audit/fuzz:
- Planner guardrails: NaN/inf BPM, confidence, duration, mix/vocal cues, energy curves sanitized; finite fallback plan guaranteed. Low-confidence fallback corrected to plain Crossfade.
- Parser/cache: rejects non-finite numeric fields; truncations and 400 deterministic byte mutations parsed safely/rejected with no crash; stale analyzer-schema and corrupt mix sidecars rejected by `load_cached_mix_analysis`/`mix_cache_contains`.
- Strict GPU rejection for mix-analyze (`--beat-backend dsp`, `--ep cpu`, missing model, DML unavailable) and `--require-gpu` cache bypass.
- Sparse Beat This Mel filterbank (~15× fewer filter multiply-adds; real-track total 14.4 s → 12.0 s).
- `automix::set_last_decision_line` no longer double-appends the log ring; `align::profile_log` no longer emits blank `[timing]` lines.
- Removed legacy `audio-crossfade` mpv property/option access (mpv no longer provides it; app ramps decks itself), eliminating harmless per-load `[mpv] set audio-crossfade failed` noise.

Dual-mpv soak:
- Existing real-mpv (`ao=null`) tests pass.
- New optional soak mode `CROSSFADE_SOAK_TRANSITIONS=N` in `test_dual_mpv`: **64 transitions passed in 91.5 s, 0 errors**: plain 11, missing-analysis fallback 11, BeatMatch 11, SmoothFilterFade+warm 11, SmartTrimFade 11, mid-blend abort 9. Verified no mpv errors, post-swap speed 1.0/volume 100/clean chain, aborts keep outgoing playing and stop standby without swap.

Fuzz/cache tests:
- `test_automix`: truncation sweep, 400 byte mutations, inf JSON rejection, NaN/inf planner inputs, valid/stale/corrupt sidecar cache acceptance/rejection.
- `test_mix_cli`: 120/124 BPM fixtures, schema-v2 fields/sections, drum-suppressed key, strict `--require-gpu` DSP rejection, optional DirectML 120 BPM click/bar-1 downbeats.
- `test_sync_scheduler`: F4 snapshot formatter and existing governor/queue coverage.

DSP benchmarks summary: built-in DSP mix analysis 1.73 s for 236.56 s audio (~137× realtime) but BPM estimate 93.8 vs Beat This 136.36; Beat This DML 12.0 s (~20× realtime); lyric CTC CPU 46.8 s / DML 31.4 s.

Read-only / licensing audit:
- Default builds contain **no FFTW3, no libkeyfinder, no BTrack, no Signalsmith source**. `CROSSFADE_ENABLE_KEYFINDER` remains opt-in default `OFF`. No GPLv3 component is fetched or linked by default.
- New align/AutoMix/inspector runtime paths contain **no Python or `.py` references**; `crossfade-align` and Beat This run in C++/ONNX Runtime. Note: the pre-existing app still launches its Python YouTube Music metadata backend per repository architecture — see Blockers if "zero Python" was intended app-wide.
- Beat This weights are not tracked in git (`git ls-files` contains no `.onnx`/`beat_this`); only external model path used; SHA-256 re-verified.
- User data audit (read-only enumeration): `%APPDATA%\crossfade` currently contains 1,572 audio_cache files, 838 lyrics files, 355 mix_cache files, 386 align_cache entries, `library.db` present. No user library/config/Studio lyrics/cache was deleted or reset. Benchmarks used temp fixtures + temp config/cache dirs; note an early mix-analyze run before env isolation may have appended derived sidecar(s) in the default mix_cache (no user-authored files modified). Night instance remained running (`PID 9016`, `build-night/crossfade.exe`, Responding; mix analysis log shows completed tracks through `YaYKExV4MTg`).

## Deferred

- **Signalsmith Stretch stem bridge**: optional/default OFF (`use_stem_bridge=false`); not downloaded due allowed-download restriction; deferred.
- **F3/F4 live visual/click smoke test**: formatters and app compile tested; no GUI click-through performed while night instance was left undisturbed.
- **Beat This GPU speedup**: DirectML works with fixed session and synthetic validation, but on RX550 it is only ~5 % faster than CPU inference (8.46 s vs 8.90 s for 4 min). No third optimization avenue succeeded beyond sparse Mel (~9 % total speedup) and 1500-frame fixed shape.
- **DML CTC speedup >1.52×**: chunk-size sweep (12/10/8/6 s, fixed-25 s/dynamic earlier) plateaued at ~28.9 s inference / ~31.4 s total on RX550; no further gains after 3 optimization attempts (per-chunk attention/bandwidth bound, GPU ~88 % utilized).

## Release Blocked (overnight gate state)

> Note: the blockers below were the state at the end of automated hardening.
> After explicit maintainer instruction, `v0.8.1` was merged, tagged and
> pushed with the foreground-GPU Auto-Sync yield included.

Release `v0.8.1` was **not** created at the overnight gate.

1. **Phase 1 "major speedup" gate**: End-to-end GPU lyric sync is verified (`DirectML adapter 0 RX550`, GPU avg 87.9 %, strict `--require-gpu` fails loudly), but apples-to-apples speedup with current ORT 1.24.4 is only **~1.5×** (**1.52× normal: CPU 46.82 s → DML 30.89 s wall; 1.45–1.49× under GPU-counter sampling: 31.38 s total / 32.25 s wall**). This does not meet an honest "major speedup" threshold; earlier ~1.8–1.9× figure compared against an older CPU runtime. Further hardware/algorithm optimization or explicit acceptance of ~1.5× is required.
2. **No GitHub release tooling**: `gh` CLI is not installed in this environment; even with gates met, publishing would require another authenticated path. No `v0.8.1` tag/merge/push was attempted (respecting strict git rule).
3. **Scope ambiguity on "zero Python at runtime"**: New sync/AutoMix/inspector paths are pure C++/ONNX, but the existing application still launches its Python YouTube Music metadata backend (per CLAUDE.md). If "zero Python at runtime" applies to the whole shipped application rather than the new feature paths, release is additionally blocked.
4. **Beat This GPU speedup** on RX550 is ~5 % over CPU; if AutoMix GPU is required to be materially faster than CPU (not just GPU-verified), this also blocks release.
5. Version remains `0.8.0` in `CMakeLists.txt`; no release artifact or release notes were generated.

Recommended next action before any `v0.8.1`: decide whether ~1.5× CPU→DirectML on RX550 satisfies the speed gate (or provide stronger GPU target/hardware), confirm Python scope, install/authenticate `gh`, then rerun release gates and only then merge/tag/push.
