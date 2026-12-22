#include "auto_sync.h"

#include "align/align_cache.h"
#include "align/align_onnx.h"
#include "align/align_pipeline.h"
#include "align/align_text.h"
#include "atomic_file.h"
#include "json_value.h"
#include "paths.h"
#include "playback/automix.h"
#include "power.h"
#include "studio_project.h"
#include "sync_governor.h"
#include "sync_queue.h"
#include "ytdlp.h"
#include "local_audio.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef P100_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace autosync
{
namespace
{

struct Job
{
    std::string track_id;
    std::string cache_key;
    std::string out_path;
    std::string audio_path;
    std::string lyrics_path;
    std::string align_model;
    std::string vocab_path;
    std::string vocal_model;
    std::string karaoke_model;
    std::string seg_model;
    std::string embed_model;
    std::string lyrics_hash;
    std::string source_provider;
    std::string ep;
    int threads = 0;
    int num_speakers = 0;
    bool use_vocal = false;
    bool use_karaoke = false;
    bool cache_stems = true;
    bool enable_diarization = false;
    bool force = false;
    bool from_studio = false;
    bool auto_started = false;
    bool requeue_on_cancel = false;
    int tier = 0;
    int kind = 0; // 0 = lyric alignment, 1 = AutoMix analysis
    int device_id = 0;
    std::string beat_model;
    std::string lyrics_text; // kept for queue re-creation after governor pause
};

struct LiveState
{
    bool started = false;
    bool worker_running = false;
    bool done = false;
    bool ok = false;
    bool cached = false;
    bool cancel_requested = false;
    Job job;
    std::string stage;
    int percent = 0;
    std::string error;
#ifdef P100_WINDOWS
    HANDLE process = nullptr;
#else
    pid_t pid = 0;
#endif
};

struct GlobalState
{
    LiveState live;
    bool pending_valid = false;
    Job pending;

    bool has_result = false;
    std::string result_track;
    align::AlignmentResult result;
    std::string result_out_path;
    std::string result_key;
    std::string result_track_for_file;
    std::string result_lyrics_hash;
    std::string result_vocal_id;
    std::string result_align_id;
    bool applied = false;
    bool reverted = false;
    bool cached_hit = false;
    std::shared_ptr<const LyricsView> previous_lyrics;

    std::string error;
    std::string error_track;
};

std::mutex g_mutex;
GlobalState g_state;
std::atomic<bool> g_busy{false};
std::string g_seen_stage;
int g_seen_percent = -1;
bool g_seen_running = false;

// ---- Automatic background scheduler / governor (main thread) ----
syncsched::Queue g_sched;
std::unordered_map<std::string, Job> g_sched_jobs;
syncgov::State g_gov_state;
syncgov::Config g_gov_cfg;
syncgov::Snapshot g_gov_snapshot;
double g_gov_last_poll = 0.0;
std::string g_gov_reason = "Idle";
double g_last_upnext_scan = 0.0;
double g_last_backfill_scan = 0.0;
std::string g_upnext_sig;
int g_stats_synced = 0;
int g_stats_total = 0;
std::string g_stats_cache_dir;

double now_seconds()
{
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    return std::chrono::duration<double>(clock::now() - start).count();
}

syncgov::Config governor_config(const Settings &s)
{
    syncgov::Config cfg;
    cfg.ac_power_only = s.auto_sync_ac_only;
    cfg.idle_only_tier3 = s.auto_sync_idle_only_tier3;
    cfg.idle_seconds = 300.0;
    cfg.cooldown_seconds = 45.0;
    cfg.cpu_load_pct = s.auto_sync_cpu_pct;
    cfg.gpu_load_pct = s.auto_sync_gpu_pct;
    cfg.min_free_vram_mb = s.auto_sync_min_free_vram_mb;
    if (!s.auto_sync_blocklist.empty())
        cfg.process_blocklist = s.auto_sync_blocklist;
    return cfg;
}

bool lyrics_is_instrumental_cached(const std::string &track_id)
{
    if (track_id.empty())
        return false;
    if (lyrics_ui_marked_instrumental(track_id))
        return true;
    Lyrics lx;
    return load_lyrics_cache(track_id, lx) && lx.ok && lx.none;
}

std::string read_file_text(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "";
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool text_has_word_timings(const Lyrics &lx)
{
    for (const RichLyricLine &rl : lx.rich)
        if (!rl.words.empty() || !rl.bg_words.empty())
            return true;
    return false;
}

bool track_is_multiartist(const Track &track)
{
    std::string text = track.title + " " + track.artist;
    for (char &c : text)
        if ((unsigned char)c < 0x80)
            c = (char)std::tolower((unsigned char)c);
    if (text.find("feat.") != std::string::npos ||
        text.find("feat ") != std::string::npos ||
        text.find(" ft.") != std::string::npos ||
        text.find(" ft ") != std::string::npos ||
        text.find(" with ") != std::string::npos ||
        text.find(" x ") != std::string::npos)
        return true;
    const size_t amp = track.artist.find(" & ");
    const size_t comma = track.artist.find(", ");
    return amp != std::string::npos || comma != std::string::npos;
}

bool studio_has_manual_lyrics(const std::string &track_id)
{
    if (track_id.empty())
        return false;
    static std::string cached_id;
    static bool cached_value = false;
    if (cached_id == track_id)
        return cached_value;
    bool result = false;
    for (const auto &item : list_projects_for_beat(track_id))
    {
        SongProject project;
        if (!load_song_project(item.first, project))
            continue;
        for (const LyricLine &line : project.lyrics)
            if (!line.text.empty())
            {
                result = true;
                break;
            }
        if (result)
            break;
    }
    cached_id = track_id;
    cached_value = result;
    return result;
}

std::string source_provider_from_lyrics(const Lyrics &lx)
{
    if (!lx.source_provider.empty())
        return lx.source_provider;
    if (!lx.auto_synced && !lx.source.empty() && lx.source != "Crossfade")
        return lx.source;
    return "";
}

std::string source_provider_for_track(AppState &state, const std::string &track_id)
{
    if (track_id.empty())
        return "";
    if (g_state.has_result && g_state.result_track == track_id &&
        !g_state.result.source_provider.empty())
        return g_state.result.source_provider;
    auto snap = std::atomic_load(&state.lyrics);
    if (snap && snap->track_id == track_id)
    {
        const std::string p = source_provider_from_lyrics(snap->lyrics);
        if (!p.empty())
            return p;
    }
    if (g_state.previous_lyrics && g_state.previous_lyrics->track_id == track_id)
    {
        const std::string p = source_provider_from_lyrics(g_state.previous_lyrics->lyrics);
        if (!p.empty())
            return p;
    }
    return "";
}

std::string format_lrc_ms(int ms)
{
    return align::format_lrc_time(ms);
}

std::vector<align::RawLyricLine> raw_lines_from_lyrics(const Lyrics &lx)
{
    std::vector<align::RawLyricLine> lines;
    const size_t n = std::max(lx.lines.size(), lx.rich.size());
    for (size_t i = 0; i < n; ++i)
    {
        align::RawLyricLine rl;
        rl.text = i < lx.lines.size() ? lx.lines[i]
                                      : (i < lx.rich.size() ? lx.rich[i].text : std::string());
        int start = -1;
        int end = -1;
        if (i < lx.rich.size())
        {
            if (lx.rich[i].start_ms > 0)
                start = lx.rich[i].start_ms;
            if (lx.rich[i].end_ms > 0)
                end = lx.rich[i].end_ms;
        }
        if (start < 0 && lx.synced && i < lx.times.size() && lx.times[i] > 0)
            start = lx.times[i] * 1000;
        if (start >= 0 && end <= start)
            end = start + 4000;
        rl.start_ms = start;
        rl.end_ms = end;
        lines.push_back(std::move(rl));
    }
    return lines;
}

std::string lrc_text_from_lines(const std::vector<align::RawLyricLine> &lines)
{
    std::string out;
    bool any_timed = false;
    for (const auto &l : lines)
        if (l.start_ms >= 0)
            any_timed = true;
    for (const auto &l : lines)
    {
        if (any_timed && l.start_ms >= 0)
            out += "[" + format_lrc_ms(l.start_ms) + "]";
        out += l.text;
        out += "\n";
    }
    return out;
}

std::string lrc_text_from_lyrics(const Lyrics &lx)
{
    return lrc_text_from_lines(raw_lines_from_lyrics(lx));
}

std::string lrc_text_from_studio(const SongProject &project)
{
    std::string out;
    for (const LyricLine &line : project.lyrics)
    {
        int start_ms = -1;
        if (!line.cue_id.empty())
        {
            for (const auto &cue : project.cues)
                if (cue.id == line.cue_id)
                {
                    start_ms = (int)std::lround(cue.time * 1000.0);
                    break;
                }
        }
        if (start_ms >= 0)
            out += "[" + format_lrc_ms(start_ms) + "]";
        out += line.text;
        out += "\n";
    }
    return out;
}

std::string local_audio_for(const Track &track)
{
    if (track.id.empty())
        return "";
    std::string path = find_cached_audio_path(track.id);
    if (!path.empty())
        return path;
    if (!track.url.empty() &&
        track.url.find("://") == std::string::npos)
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(track.url, ec))
            return track.url;
    }
    return "";
}

std::string helper_path()
{
#ifdef P100_WINDOWS
    const char *exe = "crossfade-align.exe";
#else
    const char *exe = "crossfade-align";
#endif
    const std::string dir = p100_exe_dir();
    const std::string suffix =
#ifdef P100_WINDOWS
        ".exe";
#else
        "";
#endif
    const std::vector<std::string> candidates = {
        dir + "/" + exe,
        dir + "/../" + exe,
        dir + "/../../" + exe,
        "crossfade-align" + suffix,
    };
    std::error_code ec;
    for (const std::string &c : candidates)
        if (std::filesystem::is_regular_file(c, ec))
            return c;
    return candidates.front();
}

std::string nth_ep_string(int ep)
{
    if (ep == 1)
        return "cpu";
#ifdef P100_WINDOWS
    if (ep == 2)
        return "dml";
#else
    if (ep == 2)
        return "cuda";
#endif
    return "auto";
}

#ifdef P100_WINDOWS
struct WindowVisibilitySearch
{
    DWORD pid = 0;
    bool visible = false;
};

BOOL CALLBACK find_visible_window_cb(HWND hwnd, LPARAM lp)
{
    WindowVisibilitySearch *search = reinterpret_cast<WindowVisibilitySearch *>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != search->pid)
        return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
        return TRUE;
    RECT r{};
    if (!GetWindowRect(hwnd, &r) || r.right <= r.left || r.bottom <= r.top)
        return TRUE;
    search->visible = true;
    return FALSE;
}
#endif

// Automatic GPU jobs compete with the OpenGL UI on single-GPU systems (e.g.
// RX550) and drop frames while the Crossfade window is on screen. Yield
// background helpers to CPU while the window is visible; GPU work resumes
// when the window is minimized or hidden. Manual Re-sync keeps the chosen EP.
bool gpu_background_job_should_yield_to_ui()
{
#ifdef P100_WINDOWS
    WindowVisibilitySearch search;
    search.pid = GetCurrentProcessId();
    EnumWindows(find_visible_window_cb, reinterpret_cast<LPARAM>(&search));
    return search.visible;
#else
    return false;
#endif
}

Job effective_job_for_launch(Job job)
{
    if (job.auto_started && job.ep != "cpu" &&
        gpu_background_job_should_yield_to_ui())
        job.ep = "cpu";
    return job;
}

Lyrics build_lyrics_from_result(const align::AlignmentResult &res)
{
    Lyrics lx;
    lx.ok = true;
    lx.none = false;
    lx.synced = true;
    lx.source = "Crossfade";
    lx.source_provider = res.source_provider;
    lx.auto_synced = true;
    lx.version = 7;
    lx.translation_state = "not_needed";
    auto map_words = [](const std::vector<align::WordTiming> &src) {
        std::vector<LyricWord> out;
        for (const align::WordTiming &w : src)
        {
            LyricWord lw;
            lw.start_ms = (int)std::lround(w.start_sec * 1000.0);
            lw.end_ms = (int)std::lround(w.end_sec * 1000.0);
            lw.text = w.text;
            for (const align::SyllableTiming &s : w.syllables)
            {
                LyricSyllable ls;
                ls.start_ms = (int)std::lround(s.start_sec * 1000.0);
                ls.end_ms = (int)std::lround(s.end_sec * 1000.0);
                ls.text = s.text;
                lw.syllables.push_back(std::move(ls));
            }
            out.push_back(std::move(lw));
        }
        return out;
    };
    for (const align::LineTiming &l : res.lines)
    {
        RichLyricLine rl;
        rl.start_ms = l.start_ms;
        rl.end_ms = l.end_ms;
        rl.text = l.text;
        rl.voice_id = l.voice_id;
        rl.is_bg = l.is_bg;
        rl.bg_text = l.bg_text;
        if (!l.filtered && (!l.words.empty() || !l.bg_words.empty()))
        {
            rl.words = map_words(l.words);
            rl.bg_words = map_words(l.bg_words);
        }
        lx.times.push_back(l.start_ms / 1000);
        lx.lines.push_back(l.text);
        lx.rich.push_back(std::move(rl));
    }
    return lx;
}

void apply_result(AppState &state, const std::string &track_id,
                  const align::AlignmentResult &result, bool cached_hit)
{
    if (!g_state.applied || g_state.result_track != track_id)
    {
        auto current = std::atomic_load(&state.lyrics);
        if (current && current->track_id == track_id &&
            current->lyrics.source.rfind("Auto-sync", 0) != 0 &&
            !current->lyrics.auto_synced)
            g_state.previous_lyrics = current;
    }
    std::string provider = result.source_provider;
    if (provider.empty() && g_state.previous_lyrics &&
        g_state.previous_lyrics->track_id == track_id)
        provider = source_provider_from_lyrics(g_state.previous_lyrics->lyrics);
    if (provider.empty())
    {
        auto current = std::atomic_load(&state.lyrics);
        if (current && current->track_id == track_id)
            provider = source_provider_from_lyrics(current->lyrics);
    }
    g_state.has_result = true;
    g_state.result_track = track_id;
    g_state.result = result;
    if (g_state.result.source_provider.empty())
        g_state.result.source_provider = provider;
    g_state.cached_hit = cached_hit;
    g_state.reverted = false;
    g_state.error.clear();
    g_state.error_track.clear();
    if (state.current_track_id == track_id)
    {
        auto view = std::make_shared<LyricsView>();
        view->track_id = track_id;
        view->lyrics = build_lyrics_from_result(g_state.result);
        view->lyrics.source = "Crossfade";
        view->lyrics.source_provider = provider;
        view->lyrics.auto_synced = true;
        std::atomic_store(&state.lyrics, std::shared_ptr<const LyricsView>(std::move(view)));
        g_state.applied = true;
        state.lyrics_loading = false;
    }
    else
    {
        g_state.applied = false;
    }
    state.repaint_requested = true;
}

bool load_and_publish_result(AppState &state, const Job &job, bool cached,
                             std::string &error)
{
    align::AlignmentResult result;
    std::string err;
    if (!align::load_alignment_result(job.out_path, job.cache_key, result, err))
    {
        error = err;
        return false;
    }
    result.cached = cached;
    g_state.result_out_path = job.out_path;
    g_state.result_key = job.cache_key;
    g_state.result_track_for_file = job.track_id;
    g_state.result_lyrics_hash = job.lyrics_hash;
    g_state.result_vocal_id = job.use_vocal ? align::model_id(job.vocal_model) : "none";
    g_state.result_align_id = align::model_id(job.align_model);
    apply_result(state, job.track_id, result, cached);
    return true;
}

void parse_progress_line(const std::string &raw_line)
{
    std::string line = raw_line;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.pop_back();
    if (line.empty())
        return;
    jsonv::Value root;
    std::string parse_err;
    if (!jsonv::Value::parse(line, root, parse_err) || !root.is_object())
        return;
    const std::string status = root.str("status");
    if (root.get("stage").is_string())
    {
        const std::string stage = root.get("stage").as_string();
        const int pct = (int)root.get("percent").as_int(0);
        const std::string msg = root.str("message");
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.stage = stage;
        g_state.live.percent = std::clamp(pct, 0, 100);
        (void)msg;
    }
    if (!status.empty())
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (status == "cached")
            g_state.live.cached = true;
        else if (status == "error")
            g_state.live.error = root.str("error");
    }
}

std::string quote_arg(const std::string &arg)
{
#ifdef P100_WINDOWS
    std::string out = "\"";
    for (char c : arg)
    {
        if (c == '"')
            out += "\\\"";
        else
            out += c;
    }
    return out + "\"";
#else
    std::string out = "'";
    for (char c : arg)
    {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    return out + "'";
#endif
}

std::vector<std::string> build_helper_args(const Job &job)
{
    std::vector<std::string> args;
    args.push_back(helper_path());
    if (job.kind == 1)
    {
        args.push_back("--mode");
        args.push_back("mix-analyze");
        args.push_back("--audio");
        args.push_back(job.audio_path);
        args.push_back("--out");
        args.push_back(job.out_path);
        if (!job.beat_model.empty())
        {
            args.push_back("--beat-model");
            args.push_back(job.beat_model);
        }
        if (job.force)
            args.push_back("--force");
        args.push_back("--ep");
        args.push_back(job.ep.empty() ? "auto" : job.ep);
        args.push_back("--threads");
        args.push_back(std::to_string(job.threads));
        args.push_back("--device-id");
        args.push_back(std::to_string(std::max(0, job.device_id)));
        if (job.auto_started)
            args.push_back("--background");
        return args;
    }
    args.push_back("--audio");
    args.push_back(job.audio_path);
    args.push_back("--lyrics");
    args.push_back(job.lyrics_path);
    args.push_back("--out");
    args.push_back(job.out_path);
    args.push_back("--track-id");
    args.push_back(job.track_id);
    args.push_back("--align-model");
    args.push_back(job.align_model);
    args.push_back("--vocab");
    args.push_back(job.vocab_path);
    args.push_back("--ep");
    args.push_back(job.ep.empty() ? "auto" : job.ep);
    args.push_back("--threads");
    args.push_back(std::to_string(job.threads));
    args.push_back("--cache-dir");
    args.push_back(align::default_align_cache_dir());
    args.push_back("--progress-json");
    if (job.use_vocal && !job.vocal_model.empty())
    {
        args.push_back("--vocal-model");
        args.push_back(job.vocal_model);
    }
    else
        args.push_back("--no-vocal-sep");
    if (job.use_vocal && job.use_karaoke && !job.karaoke_model.empty())
    {
        args.push_back("--karaoke-model");
        args.push_back(job.karaoke_model);
    }
    else
        args.push_back("--no-karaoke-sep");
    if (!job.source_provider.empty())
    {
        args.push_back("--source-provider");
        args.push_back(job.source_provider);
    }
    if (job.enable_diarization)
    {
        args.push_back("--enable-diarization");
        if (!job.seg_model.empty())
        {
            args.push_back("--seg-model");
            args.push_back(job.seg_model);
        }
        if (!job.embed_model.empty())
        {
            args.push_back("--embed-model");
            args.push_back(job.embed_model);
        }
        args.push_back("--num-speakers");
        args.push_back(job.num_speakers > 0 ? std::to_string(job.num_speakers)
                                            : std::string("auto"));
    }
    args.push_back("--device-id");
    args.push_back(std::to_string(std::max(0, job.device_id)));
    if (!job.cache_stems)
        args.push_back("--no-stem-cache");
    if (job.auto_started)
        args.push_back("--background");
    if (job.force)
        args.push_back("--force");
    return args;
}

struct ProcessResult
{
    int exit_code = -1;
    bool canceled = false;
};

ProcessResult run_process_and_read(const Job &job)
{
    ProcessResult res;
    const std::vector<std::string> args = build_helper_args(job);
#ifdef P100_WINDOWS
    std::string cmdline;
    for (size_t i = 0; i < args.size(); ++i)
    {
        if (i)
            cmdline += ' ';
        cmdline += quote_arg(args[i]);
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &sa, 0))
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.error = "Could not create helper output pipe";
        g_state.live.done = true;
        g_state.live.worker_running = false;
        return res;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = write_end;
    si.hStdError = write_end;
    PROCESS_INFORMATION pi{};
    std::string mutable_cmd = cmdline;
    BOOL ok = CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (nul)
        CloseHandle(nul);
    CloseHandle(write_end);
    if (!ok)
    {
        CloseHandle(read_end);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.error = "Could not start crossfade-align helper";
        g_state.live.done = true;
        g_state.live.worker_running = false;
        return res;
    }
    CloseHandle(pi.hThread);
    bool should_cancel = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.process = pi.hProcess;
        should_cancel = g_state.live.cancel_requested;
    }
    if (should_cancel)
        TerminateProcess(pi.hProcess, 1);
    std::string pending;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(read_end, buf, sizeof(buf), &got, nullptr) && got > 0)
    {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos)
        {
            parse_progress_line(pending.substr(0, nl));
            pending.erase(0, nl + 1);
        }
    }
    if (!pending.empty())
        parse_progress_line(pending);
    CloseHandle(read_end);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    res.exit_code = (int)code;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.process = nullptr;
        res.canceled = g_state.live.cancel_requested;
    }
    CloseHandle(pi.hProcess);
#else
    int pipefd[2];
    if (pipe(pipefd) != 0)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.error = "Could not create helper output pipe";
        g_state.live.done = true;
        g_state.live.worker_running = false;
        return res;
    }
    std::vector<char *> argv;
    for (const std::string &a : args)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid = fork();
    if (pid == 0)
    {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        execv(argv[0], argv.data());
        _exit(127);
    }
    close(pipefd[1]);
    if (pid < 0)
    {
        close(pipefd[0]);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.error = "Could not start crossfade-align helper";
        g_state.live.done = true;
        g_state.live.worker_running = false;
        return res;
    }
    bool should_cancel = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.pid = pid;
        should_cancel = g_state.live.cancel_requested;
    }
    if (should_cancel)
        kill(pid, SIGTERM);
    std::string pending;
    char buf[4096];
    ssize_t got = 0;
    while ((got = read(pipefd[0], buf, sizeof(buf))) > 0)
    {
        pending.append(buf, (size_t)got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos)
        {
            parse_progress_line(pending.substr(0, nl));
            pending.erase(0, nl + 1);
        }
    }
    if (!pending.empty())
        parse_progress_line(pending);
    close(pipefd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state.live.pid = 0;
        res.canceled = g_state.live.cancel_requested;
    }
#endif
    return res;
}

void run_job_thread(Job job)
{
    ProcessResult pr = run_process_and_read(job);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.live.ok = pr.exit_code == 0;
    if (pr.canceled)
    {
        g_state.live.ok = false;
        g_state.live.error = "Auto-sync canceled";
    }
    else if (pr.exit_code != 0)
    {
        if (g_state.live.error.empty())
            g_state.live.error = "crossfade-align failed (exit " +
                                 std::to_string(pr.exit_code) + ")";
    }
    g_state.live.done = true;
    g_state.live.worker_running = false;
}

void launch_job_thread(const Job &job)
{
    std::thread(run_job_thread, job).detach();
}

bool start_job(const Job &job, AppState &state)
{
    bool launch = false;
    bool duplicate = false;
    const Job eff = effective_job_for_launch(job);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_state.live.started && !g_state.live.done &&
            (g_state.live.started) &&
            g_state.live.job.cache_key == eff.cache_key &&
            g_state.live.job.track_id == eff.track_id)
            duplicate = true;
        else if (g_state.pending_valid &&
                 g_state.pending.cache_key == eff.cache_key &&
                 g_state.pending.track_id == eff.track_id)
            duplicate = true;
        else if (!g_state.live.started && !g_state.pending_valid)
        {
            g_state.live = LiveState{};
            g_state.live.started = true;
            g_state.live.worker_running = true;
            g_state.live.job = eff;
            g_state.live.stage = "Queued";
            g_state.live.percent = 0;
            launch = true;
        }
        else
        {
            g_state.pending = eff;
            g_state.pending_valid = true;
        }
    }
    if (duplicate)
        return true;
    if (launch)
    {
        g_busy.store(true);
        launch_job_thread(eff);
        state.repaint_requested = true;
    }
    else
        state.repaint_requested = true;
    return true;
}

bool make_job(AppState &state, const Track &track, const std::string &lyrics_text,
              bool force, bool from_studio, Job &job, std::string &error,
              bool defer_heavy = false)
{
    if (!onnx_compiled())
    {
        error = "Auto-Sync requires ONNX Runtime support. Rebuild with "
                "-DCROSSFADE_ENABLE_ONNX_SYNC=ON.";
        return false;
    }
    const std::string audio = local_audio_for(track);
    if (audio.empty())
    {
        error = "Download track to auto-sync";
        return false;
    }
    if (lyrics_text.empty())
    {
        error = "No lyrics to align";
        return false;
    }
    const std::string models_dir = align::default_models_dir();
    const align::ModelFilesStatus mfs = align::detect_model_files(models_dir);
    const std::string align_model = mfs.align_model;
    const std::string vocab = mfs.vocab;
    const bool use_vocal =
        state.settings.auto_sync_use_vocal_sep && mfs.vocal_ok && mfs.vocal_meta_ok;
    const std::string vocal_model = use_vocal ? mfs.vocal_model : std::string();
    const bool use_karaoke =
        use_vocal && !defer_heavy && state.settings.auto_sync_karaoke_sep &&
        mfs.karaoke_ok && mfs.karaoke_meta_ok;
    const std::string karaoke_model = use_karaoke ? mfs.karaoke_model : std::string();
    if (align_model.empty() || vocab.empty())
    {
        error = "Auto-Sync models missing in " + models_dir +
                " (need aligner .onnx + vocab.json; optional vocal/karaoke .onnx + .onnx.json)";
        return false;
    }
    const bool multiartist = track_is_multiartist(track);
    const int diar_mode = std::clamp(state.settings.auto_sync_diarization_mode, 0, 2);
    bool enable_diar = false;
    int num_speakers = 0;
    if (align::diarization_supported() && !defer_heavy)
    {
        if (diar_mode == 1 && multiartist)
        {
            enable_diar = true;
            num_speakers = 2;
        }
        else if (diar_mode == 2)
        {
            enable_diar = true;
            num_speakers = multiartist ? 0 : 1;
        }
    }
    const std::string seg_model =
        enable_diar && mfs.seg_ok ? mfs.seg_model : std::string();
    const std::string embed_model =
        enable_diar && mfs.embed_ok ? mfs.embed_model : std::string();

    job = Job{};
    job.track_id = track.id;
    job.audio_path = audio;
    job.align_model = align_model;
    job.vocab_path = vocab;
    job.vocal_model = vocal_model;
    job.use_vocal = use_vocal;
    job.karaoke_model = karaoke_model;
    job.use_karaoke = use_karaoke;
    job.seg_model = seg_model;
    job.embed_model = embed_model;
    job.enable_diarization = enable_diar;
    job.num_speakers = num_speakers;
    job.ep = nth_ep_string(state.settings.auto_sync_ep);
    job.threads = state.settings.auto_sync_threads;
    job.cache_stems = state.settings.auto_sync_cache_vocal_stems;
    job.force = force;
    job.from_studio = from_studio;
    job.device_id = std::max(0, state.settings.auto_sync_device_id);
    job.lyrics_text = lyrics_text;
    job.lyrics_hash = align::hash_hex(lyrics_text);
    job.source_provider = source_provider_for_track(state, track.id);
    const std::string cache_dir = align::default_align_cache_dir();
    bool had_anchors = false;
    auto parsed_lines = align::parse_lyrics_text(lyrics_text, had_anchors);
    align::CacheKeyInput cki;
    cki.track_id = job.track_id;
    cki.audio_fingerprint = align::audio_fingerprint(audio);
    cki.lyrics_text = lyrics_text;
    cki.anchor_aware = had_anchors;
    cki.no_vocal_sep = !use_vocal;
    cki.vocal_model_id = use_vocal ? align::model_id(vocal_model) : "none";
    cki.karaoke_model_id =
        use_karaoke && !karaoke_model.empty() ? align::model_id(karaoke_model) : "none";
    cki.align_model_id = align::model_id(align_model);
    cki.vocab_hash = align::hash_hex(read_file_text(vocab));
    cki.diarization_enabled = enable_diar;
    cki.seg_model_id =
        enable_diar && !seg_model.empty() ? align::model_id(seg_model) : "none";
    cki.embed_model_id =
        enable_diar && !embed_model.empty() ? align::model_id(embed_model) : "none";
    cki.num_speakers = std::max(0, num_speakers);
    cki.schema_version = align::kCacheSchemaVersion;
    job.cache_key = align::make_cache_key(cki);
    job.out_path = align::alignment_cache_path(cache_dir, job.cache_key);
    job.lyrics_path = cache_dir + "/tmp/auto_" + job.cache_key + ".lrc";
    {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(job.lyrics_path).parent_path(), ec);
    }
    if (!atomic_file::replace_text(job.lyrics_path, lyrics_text))
    {
        error = "Could not write auto-sync input";
        return false;
    }
    (void)parsed_lines;
    return true;
}

void mix_log(const std::string &msg)
{
    std::fprintf(stderr, "[AutoMix] %s\n", msg.c_str());
    std::fflush(stderr);
}

bool make_mix_job(AppState &state, const Track &track, bool force, Job &job,
                  std::string &error)
{
    const std::string audio = local_audio_for(track);
    if (audio.empty())
    {
        error = "Track has no cached audio";
        return false;
    }
    // AutoMix has its own 15-minute analyzer cap; it must not inherit the
    // Auto-Sync duration setting (the two features are independent).
    if (track.duration_sec > (int)automix::kMaxAnalysisSeconds)
    {
        error = "Track exceeds AutoMix analysis duration cap";
        return false;
    }
    std::string beat_model;
    if (state.settings.automix_analyzer == 1)
        beat_model = automix::default_beat_model_path();
    const std::string beat_id = automix::beat_model_id_for(beat_model);
    const std::string fp = align::audio_fingerprint(audio);
    const std::string key = automix::mix_cache_key(fp, automix::kSchemaVersion, beat_id);
    const std::string out_path = automix::mix_cache_path(fp, beat_id);
    if (!force && automix::mix_cache_contains(audio, beat_model))
    {
        error = "Mix analysis already cached";
        return false;
    }
    // Mix failures are retried by the scheduler; never let a stale negative
    // cache entry block analysis forever (e.g. after fixing a helper install).
    const std::string mix_dir = automix::mix_cache_dir();
    if (align::negative_cache_contains(mix_dir, fp, key))
        align::negative_cache_clear(mix_dir, fp, key);
    job = Job{};
    job.kind = 1;
    job.track_id = track.id;
    job.audio_path = audio;
    job.out_path = out_path;
    job.cache_key = key;
    job.beat_model = beat_model;
    job.force = force;
    job.auto_started = true;
    job.ep = nth_ep_string(state.settings.auto_sync_ep);
    job.device_id = std::max(0, state.settings.auto_sync_device_id);
    job.threads = state.settings.auto_sync_threads;
    return true;
}

} // namespace

bool onnx_compiled()
{
#ifdef CROSSFADE_ENABLE_ONNX_SYNC
    return true;
#else
    return false;
#endif
}

bool is_busy()
{
    return g_busy.load();
}

bool is_busy_for(const std::string &track_id)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state.live.started && g_state.live.job.track_id == track_id && !g_state.live.done)
        return true;
    if (g_state.pending_valid && g_state.pending.track_id == track_id)
        return true;
    return false;
}

bool can_auto_sync(const Track &track)
{
    return !local_audio_for(track).empty();
}

std::string disabled_reason()
{
    if (!onnx_compiled())
        return "Auto-Sync requires ONNX Runtime support (rebuild with -DCROSSFADE_ENABLE_ONNX_SYNC=ON)";
    return "";
}

bool has_result(const std::string &track_id)
{
    return g_state.has_result && g_state.result_track == track_id;
}

bool is_applied(const std::string &track_id)
{
    return g_state.applied && g_state.result_track == track_id;
}

bool was_cached_hit(const std::string &track_id)
{
    return g_state.cached_hit && g_state.result_track == track_id;
}

std::string error_for(const std::string &track_id)
{
    if (g_state.error_track == track_id)
        return g_state.error;
    return "";
}

std::string progress_stage(const std::string &track_id)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state.live.started && g_state.live.job.track_id == track_id && !g_state.live.done)
        return g_state.live.stage.empty() ? "Starting" : g_state.live.stage;
    if (g_state.pending_valid && g_state.pending.track_id == track_id)
        return "Queued";
    return "";
}

int progress_percent(const std::string &track_id)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state.live.started && g_state.live.job.track_id == track_id)
        return g_state.live.percent;
    return 0;
}

bool studio_result_matches(const std::string &track_id)
{
    return has_result(track_id) && g_state.result_track == track_id;
}

int result_line_count()
{
    return g_state.has_result ? (int)g_state.result.lines.size() : 0;
}

std::string result_line_text(int index)
{
    if (!g_state.has_result || index < 0 || index >= (int)g_state.result.lines.size())
        return "";
    return g_state.result.lines[(size_t)index].text;
}

void publish_cached_result(AppState &state, const Job &job,
                           const align::AlignmentResult &cached)
{
    g_state.result_out_path = job.out_path;
    g_state.result_key = job.cache_key;
    g_state.result_track_for_file = job.track_id;
    g_state.result_lyrics_hash = job.lyrics_hash;
    g_state.result_vocal_id = job.use_vocal ? align::model_id(job.vocal_model) : "none";
    g_state.result_align_id = align::model_id(job.align_model);
    apply_result(state, job.track_id, cached, true);
}

bool start_for_track(AppState &state, const Track &track, bool force)
{
    const std::string cache_dir = align::default_align_cache_dir();
    if (align::is_prefer_original(cache_dir, track.id))
    {
        align::set_prefer_original(cache_dir, track.id, false);
        force = true;
    }
    std::string lyrics_text;
    {
        auto snap = std::atomic_load(&state.lyrics);
        if (g_state.has_result && g_state.result_track == track.id && g_state.previous_lyrics &&
            g_state.previous_lyrics->track_id == track.id)
            lyrics_text = lrc_text_from_lyrics(g_state.previous_lyrics->lyrics);
        else if (snap && snap->track_id == track.id)
            lyrics_text = lrc_text_from_lyrics(snap->lyrics);
    }
    if (lyrics_text.empty())
    {
        g_state.error = "Load lyrics before auto-syncing";
        g_state.error_track = track.id;
        return false;
    }
    Job job;
    std::string error;
    if (!make_job(state, track, lyrics_text, force, false, job, error))
    {
        g_state.error = error;
        g_state.error_track = track.id;
        state.repaint_requested = true;
        return false;
    }
    align::negative_cache_clear(cache_dir, align::audio_fingerprint(job.audio_path),
                                job.cache_key);
    align::negative_cache_clear_all(cache_dir); // manual Re-sync clears stale failures
    g_sched.remove_pending_track(track.id);
    for (auto it = g_sched_jobs.begin(); it != g_sched_jobs.end();)
    {
        if (it->second.track_id == track.id)
            it = g_sched_jobs.erase(it);
        else
            ++it;
    }
    if (!force)
    {
        align::AlignmentResult cached;
        std::string err;
        if (align::load_alignment_result(job.out_path, job.cache_key, cached, err))
        {
            publish_cached_result(state, job, cached);
            return true;
        }
    }
    g_state.error.clear();
    g_state.error_track.clear();
    g_state.reverted = false;
    return start_job(job, state);
}

bool start_for_studio(AppState &state, bool force)
{
    if (!state.studio_project_loaded || state.studio_project.lyrics.empty() ||
        state.studio_beat.id.empty())
    {
        g_state.error = "Add lyrics in Studio before auto-syncing";
        g_state.error_track = state.studio_beat.id;
        return false;
    }
    align::set_prefer_original(align::default_align_cache_dir(), state.studio_beat.id, false);
    const std::string lyrics_text = lrc_text_from_studio(state.studio_project);
    Job job;
    std::string error;
    if (!make_job(state, state.studio_beat, lyrics_text, force, true, job, error))
    {
        g_state.error = error;
        g_state.error_track = state.studio_beat.id;
        return false;
    }
    align::negative_cache_clear(align::default_align_cache_dir(),
                                align::audio_fingerprint(job.audio_path), job.cache_key);
    align::negative_cache_clear_all(align::default_align_cache_dir());
    g_sched.remove_pending_track(state.studio_beat.id);
    for (auto it = g_sched_jobs.begin(); it != g_sched_jobs.end();)
    {
        if (it->second.track_id == state.studio_beat.id)
            it = g_sched_jobs.erase(it);
        else
            ++it;
    }
    if (!force)
    {
        align::AlignmentResult cached;
        std::string err;
        if (align::load_alignment_result(job.out_path, job.cache_key, cached, err))
        {
            publish_cached_result(state, job, cached);
            return true;
        }
    }
    g_state.error.clear();
    g_state.error_track.clear();
    g_state.reverted = false;
    return start_job(job, state);
}

void cancel()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.pending_valid = false;
    if (g_state.live.started && !g_state.live.done)
    {
        g_state.live.cancel_requested = true;
#ifdef P100_WINDOWS
        if (g_state.live.process)
            TerminateProcess(g_state.live.process, 1);
#else
        if (g_state.live.pid > 0)
            kill(g_state.live.pid, SIGTERM);
#endif
    }
}

void revert(AppState &state)
{
    if (!g_state.has_result || !g_state.previous_lyrics ||
        g_state.previous_lyrics->track_id != g_state.result_track)
    {
        g_state.error = "No previous lyrics to restore";
        g_state.error_track = g_state.result_track;
        state.repaint_requested = true;
        return;
    }
    std::atomic_store(&state.lyrics,
                      std::shared_ptr<const LyricsView>(g_state.previous_lyrics));
    g_state.applied = false;
    g_state.reverted = true;
    g_state.error.clear();
    align::set_prefer_original(align::default_align_cache_dir(), g_state.result_track,
                               true);
    state.repaint_requested = true;
}

void drop_track_from_scheduler(const std::string &track_id)
{
    if (track_id.empty())
        return;
    g_sched.remove_pending_track(track_id);
    for (auto it = g_sched_jobs.begin(); it != g_sched_jobs.end();)
    {
        if (it->second.track_id == track_id)
            it = g_sched_jobs.erase(it);
        else
            ++it;
    }
}

void cancel_stale_auto_jobs(const std::string &current_track_id)
{
    bool need_cancel = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_state.pending_valid && g_state.pending.auto_started &&
            g_state.pending.track_id != current_track_id)
            g_state.pending_valid = false;
        if (g_state.live.started && !g_state.live.done &&
            g_state.live.job.auto_started &&
            g_state.live.job.track_id != current_track_id)
        {
            g_state.live.job.requeue_on_cancel = false;
            need_cancel = true;
        }
    }
    if (need_cancel)
        cancel();
}

bool enqueue_auto_job(const std::string &track_id, Job job, syncsched::Tier tier,
                      double now)
{
    if (track_id.empty() || job.cache_key.empty())
        return false;
    if (g_sched.contains(track_id, job.cache_key))
        return false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_state.live.started && !g_state.live.done &&
            g_state.live.job.track_id == track_id &&
            g_state.live.job.cache_key == job.cache_key)
            return false;
        if (g_state.pending_valid && g_state.pending.track_id == track_id &&
            g_state.pending.cache_key == job.cache_key)
            return false;
    }
    // Background helpers are capped to ~50% of logical cores (and respect a
    // stricter user thread cap); never more than half on 2-4 GB laptops.
    const int hw = std::max(1, (int)std::thread::hardware_concurrency());
    const int bg_cap = std::max(1, hw / 2);
    if (job.threads <= 0 || job.threads > bg_cap)
        job.threads = bg_cap;
    job.auto_started = true;
    job.tier = (int)tier;
    job.force = false;
    job.requeue_on_cancel = false;
    const std::string key = syncsched::Queue::key_for(track_id, job.cache_key);
    syncsched::QueueItem item;
    item.track_id = track_id;
    item.cache_key = job.cache_key;
    item.tier = tier;
    item.enqueued_at = now;
    g_sched_jobs[key] = job;
    if (!g_sched.add(item, now))
    {
        g_sched_jobs.erase(key);
        return false;
    }
    return true;
}

bool auto_duration_ok(const AppState &state, const Track &track)
{
    const int cap_min = std::max(1, std::min(180, state.settings.auto_sync_max_duration_min));
    const int cap_sec = cap_min * 60;
    if (track.duration_sec > cap_sec)
        return false;
    return true;
}

// Automatically prefer a valid cached alignment for the loaded lyrics, and
// enqueue background auto-sync for unsynced / line-only lyrics.
void maybe_auto_sync(AppState &state)
{
    struct Watch
    {
        std::string track_id;
        std::shared_ptr<const LyricsView> view;
    };
    static Watch watch;

    const std::string track_id = state.current_track_id;
    if (track_id.empty())
    {
        watch = Watch{};
        return;
    }
    const double now = now_seconds();
    if (watch.track_id != track_id)
    {
        const std::string old = watch.track_id;
        drop_track_from_scheduler(old);
        watch = Watch{};
        watch.track_id = track_id;
        cancel_stale_auto_jobs(track_id);
    }
    if (state.lyrics_loading.load())
        return;
    auto snap = std::atomic_load(&state.lyrics);
    if (!snap || snap->track_id != track_id)
        return;
    if (watch.view.get() == snap.get())
        return;
    watch.view = snap;

    const Lyrics &lx = snap->lyrics;
    if (!lx.ok || lx.none || lx.lines.empty() || lx.auto_synced)
        return;
    if (power::low_power())
        return; // AI background features stay off on low power
    const std::string cache_dir = align::default_align_cache_dir();
    if (align::is_prefer_original(cache_dir, track_id))
        return;
    if (studio_has_manual_lyrics(track_id))
        return;

    Track track;
    track.id = track_id;
    track.title = state.current_title;
    track.artist = state.current_artist;
    track.thumbnail_url = state.current_thumbnail_url;
    track.url = state.current_track_url;
    track.album_id = state.current_album_id;
    track.artist_id = state.current_artist_id;
    const std::string lyrics_text = lrc_text_from_lyrics(lx);
    if (lyrics_text.empty())
        return;

    // Preferred cache hit: always apply a valid alignment for the loaded lyrics
    // (independent of the background mode), unless Revert/manual draft wins.
    Job full_job;
    std::string full_err;
    const bool have_full_job =
        make_job(state, track, lyrics_text, false, false, full_job, full_err, false);
    if (have_full_job)
    {
        align::AlignmentResult cached;
        std::string err;
        if (align::load_alignment_result(full_job.out_path, full_job.cache_key, cached, err))
        {
            publish_cached_result(state, full_job, cached);
            return;
        }
    }

    if (state.settings.auto_sync_mode <= 0)
        return;
    if (text_has_word_timings(lx))
        return;
    if (lyrics_is_instrumental_cached(track_id))
        return;
    if (!auto_duration_ok(state, track))
        return;
    if (local_audio_for(track).empty())
        return;

    const bool defer_heavy = state.settings.auto_sync_defer_heavy;
    Job job;
    std::string err;
    if (defer_heavy || !have_full_job)
    {
        if (!make_job(state, track, lyrics_text, false, false, job, err, defer_heavy))
            return;
    }
    else
        job = full_job;
    job.source_provider = source_provider_from_lyrics(lx);
    // A fast (deferred) cache hit can also be reused directly.
    if (defer_heavy && have_full_job && false)
        return;
    align::AlignmentResult cached;
    std::string cache_err;
    if (align::load_alignment_result(job.out_path, job.cache_key, cached, cache_err))
    {
        publish_cached_result(state, job, cached);
        return;
    }
    const std::string audio_fp = align::audio_fingerprint(job.audio_path);
    if (align::negative_cache_contains(cache_dir, audio_fp, job.cache_key))
        return;
    job.source_provider = source_provider_from_lyrics(lx);
    enqueue_auto_job(track_id, std::move(job), syncsched::Tier::NowPlaying, now);
}

int approximate_track_duration(const AppState &state, const std::string &track_id)
{
    if (track_id.empty())
        return 0;
    for (const Track &t : state.playback_history)
        if (t.id == track_id && t.duration_sec > 0)
            return t.duration_sec;
    for (const Track &t : state.downloaded_tracks)
        if (t.id == track_id && t.duration_sec > 0)
            return t.duration_sec;
    for (const Track &t : state.liked_tracks)
        if (t.id == track_id && t.duration_sec > 0)
            return t.duration_sec;
    return 0;
}

void maybe_enqueue_current_mix(AppState &state, double now)
{
    if (!state.settings.automix_enabled)
        return;
    if (power::low_power())
        return;
    if (state.current_track_id.empty() || state.current_tab == Tab::Podcasts)
        return;
    static std::string s_last_track;
    static double s_next_attempt = -1e9;
    static double s_last_fail_log = -1e9;
    if (s_last_track != state.current_track_id)
    {
        s_last_track = state.current_track_id;
        s_next_attempt = now;
    }
    if (now < s_next_attempt)
        return;
    // Retry is throttled (12 s) so a missing helper or transient decode error
    // never permanently disables AutoMix; when analysis succeeds the cache
    // check below short-circuits.
    s_next_attempt = now + 12.0;
    Track t;
    t.id = state.current_track_id;
    t.title = state.current_title;
    t.artist = state.current_artist;
    t.thumbnail_url = state.current_thumbnail_url;
    t.url = state.current_track_url;
    t.album_id = state.current_album_id;
    t.artist_id = state.current_artist_id;
    t.duration_sec = approximate_track_duration(state, t.id);
    Job job;
    std::string err;
    if (!make_mix_job(state, t, false, job, err))
    {
        if (err == "Mix analysis already cached")
            s_next_attempt = now + 12.0; // re-check after cache clear/track change
        else if (now - s_last_fail_log >= 30.0)
        {
            s_last_fail_log = now;
            mix_log("analysis skip track=" + t.id + " reason=" + err);
        }
        return;
    }
    if (enqueue_auto_job(t.id, std::move(job), syncsched::Tier::NowPlaying, now))
        mix_log("analysis enqueue track=" + t.id + " tier=now audio=" +
                local_audio_for(t));
    else
        s_next_attempt = now + 5.0;
}

void enqueue_up_next(AppState &state, double now)
{
    const bool want_align = state.settings.auto_sync_mode > 0;
    const bool want_mix = state.settings.automix_enabled;
    if (!want_align && !want_mix)
        return;
    std::vector<Track> lookahead;
    for (const Track &t : state.play_queue)
    {
        if (lookahead.size() >= 2)
            break;
        if (t.id.empty() || t.id == state.current_track_id)
            continue;
        lookahead.push_back(t);
    }
    std::string sig = state.current_track_id;
    for (const Track &t : lookahead)
        sig += "|" + t.id;
    if (sig == g_upnext_sig && now - g_last_upnext_scan < 20.0)
        return;
    g_upnext_sig = sig;
    g_last_upnext_scan = now;
    if (lookahead.empty())
        return;

    const std::string cache_dir = align::default_align_cache_dir();
    if (want_align)
    {
        for (const Track &t : lookahead)
        {
            if (align::is_prefer_original(cache_dir, t.id))
                continue;
            if (studio_has_manual_lyrics(t.id))
                continue;
            if (!auto_duration_ok(state, t))
                continue;
            if (local_audio_for(t).empty())
                continue;
            if (lyrics_is_instrumental_cached(t.id))
                continue;
            Lyrics lx;
            if (!load_lyrics_cache(t.id, lx) || !lx.ok || lx.none || lx.lines.empty())
                continue;
            if (text_has_word_timings(lx))
                continue;
            const std::string lyrics_text = lrc_text_from_lyrics(lx);
            if (lyrics_text.empty())
                continue;
            Job job;
            std::string err;
            if (!make_job(state, t, lyrics_text, false, false, job, err,
                          state.settings.auto_sync_defer_heavy))
                continue;
            job.source_provider = source_provider_from_lyrics(lx);
            align::AlignmentResult cached;
            std::string cache_err;
            if (align::load_alignment_result(job.out_path, job.cache_key, cached, cache_err))
                continue;
            if (align::negative_cache_contains(cache_dir,
                                               align::audio_fingerprint(job.audio_path),
                                               job.cache_key))
                continue;
            enqueue_auto_job(t.id, std::move(job), syncsched::Tier::UpNext, now);
        }
    }

    // AutoMix analysis is independent of Auto-Sync: its lookahead runs
    // whenever AutoMix is enabled, even with background lyric sync off.
    if (want_mix && !power::low_power() && state.current_tab != Tab::Podcasts)
    {
        for (const Track &t : lookahead)
        {
            if (t.id.empty() || t.id == state.current_track_id)
                continue;
            if (local_audio_for(t).empty())
                continue;
            Job mj;
            std::string merr;
            if (!make_mix_job(state, t, false, mj, merr))
                continue;
            if (enqueue_auto_job(t.id, std::move(mj), syncsched::Tier::UpNext, now))
                mix_log("analysis enqueue track=" + t.id + " tier=upnext audio=" +
                        local_audio_for(t));
        }
    }
}

void enqueue_backfill(AppState &state, double now)
{
    const bool want_align = state.settings.auto_sync_mode >= 2;
    const bool want_mix = state.settings.automix_enabled && !power::low_power() &&
                          state.current_tab != Tab::Podcasts;
    if (!want_align && !want_mix)
        return;
    if (g_last_backfill_scan > 0.0 && now - g_last_backfill_scan < 30.0)
        return;
    if (g_sched.size() >= 24)
        return;
    g_last_backfill_scan = now;

    std::unordered_map<std::string, Track> by_id;
    auto remember = [&](const Track &t) {
        if (!t.id.empty() && by_id.find(t.id) == by_id.end())
            by_id.emplace(t.id, t);
    };
    for (const Track &t : state.playback_history)
        remember(t);
    for (const Track &t : state.downloaded_tracks)
        remember(t);
    for (const Track &t : state.liked_tracks)
        remember(t);

    std::vector<Track> ordered;
    std::unordered_set<std::string> seen;
    auto take = [&](const Track &t) {
        if (t.id.empty() || seen.count(t.id))
            return;
        seen.insert(t.id);
        ordered.push_back(t);
    };
    // Liked first.
    for (const Track &t : state.liked_tracks)
        take(t);
    // Most-played next.
    std::vector<std::pair<int, std::string>> plays;
    plays.reserve(state.play_counts.size());
    for (const auto &kv : state.play_counts)
        plays.emplace_back(kv.second, kv.first);
    std::sort(plays.begin(), plays.end(),
              [](const auto &a, const auto &b) {
                  if (a.first != b.first)
                      return a.first > b.first;
                  return a.second < b.second;
              });
    for (const auto &p : plays)
    {
        auto it = by_id.find(p.second);
        if (it != by_id.end())
            take(it->second);
    }
    for (const Track &t : state.downloaded_tracks)
        take(t);
    for (const Track &t : state.playback_history)
        take(t);

    const std::string cache_dir = align::default_align_cache_dir();
    int added = 0;
    if (want_align)
    {
        for (const Track &t : ordered)
        {
            if (g_sched.size() >= 24 || added >= 20)
                break;
            if (t.id == state.current_track_id)
                continue;
            if (align::is_prefer_original(cache_dir, t.id) ||
                studio_has_manual_lyrics(t.id) ||
                lyrics_is_instrumental_cached(t.id) ||
                !auto_duration_ok(state, t) ||
                local_audio_for(t).empty())
                continue;
            Lyrics lx;
            if (!load_lyrics_cache(t.id, lx) || !lx.ok || lx.none || lx.lines.empty())
                continue;
            if (text_has_word_timings(lx))
                continue;
            const std::string lyrics_text = lrc_text_from_lyrics(lx);
            if (lyrics_text.empty())
                continue;
            Job job;
            std::string err;
            if (!make_job(state, t, lyrics_text, false, false, job, err, false))
                continue;
            job.source_provider = source_provider_from_lyrics(lx);
            align::AlignmentResult cached;
            std::string cache_err;
            if (align::load_alignment_result(job.out_path, job.cache_key, cached, cache_err))
                continue;
            if (align::negative_cache_contains(cache_dir,
                                               align::audio_fingerprint(job.audio_path),
                                               job.cache_key))
                continue;
            if (enqueue_auto_job(t.id, std::move(job), syncsched::Tier::Backfill, now))
                ++added;
        }
    }

    if (want_mix)
    {
        int mix_added = 0;
        for (const Track &t : ordered)
        {
            if (g_sched.size() >= 24 || mix_added >= 20)
                break;
            if (t.id == state.current_track_id ||
                t.duration_sec > (int)automix::kMaxAnalysisSeconds ||
                local_audio_for(t).empty() || t.is_video)
                continue;
            Job mj;
            std::string merr;
            if (!make_mix_job(state, t, false, mj, merr))
                continue;
            if (enqueue_auto_job(t.id, std::move(mj), syncsched::Tier::Backfill, now))
                ++mix_added;
        }
    }
}

void refresh_sync_stats(AppState &state, double now)
{
    static double last = 0.0;
    static std::string last_dir;
    const std::string dir = align::default_align_cache_dir();
    if (now - last < 5.0 && dir == last_dir)
        return;
    last = now;
    last_dir = dir;
    std::unordered_set<std::string> library;
    auto add_id = [&](const std::string &id) {
        if (!id.empty())
            library.insert(id);
    };
    for (const Track &t : state.downloaded_tracks)
        add_id(t.id);
    for (const Track &t : state.liked_tracks)
        add_id(t.id);
    for (const Track &t : state.playback_history)
        add_id(t.id);
    std::unordered_set<std::string> synced;
    std::error_code ec;
    const std::filesystem::path lyrics_dir = std::filesystem::path(dir) / "lyrics";
    if (std::filesystem::is_directory(lyrics_dir, ec))
    {
        for (const auto &it : std::filesystem::directory_iterator(lyrics_dir, ec))
        {
            if (ec)
                break;
            if (!it.is_regular_file(ec))
                continue;
            const std::string name = it.path().filename().string();
            if (name.size() < 9 || name.compare(name.size() - 9, 9, ".lrc.json") != 0)
                continue;
            const std::string txt = read_file_text(it.path().string());
            const size_t pos = txt.find("\"track_id\":\"");
            if (pos == std::string::npos)
                continue;
            const size_t b = pos + 12;
            const size_t e = txt.find('"', b);
            if (e == std::string::npos)
                continue;
            const std::string tid = txt.substr(b, e - b);
            if (library.empty() || library.count(tid))
                synced.insert(tid);
        }
    }
    g_stats_total = (int)library.size();
    g_stats_synced = (int)synced.size();
    if (g_stats_total == 0)
        g_stats_total = g_stats_synced;
}

void scheduler_tick(AppState &state, double now)
{
    const bool low_power = power::low_power();
    if (low_power)
    {
        g_gov_reason = "Paused (low power)";
        bool live_auto = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_state.live.started && !g_state.live.done &&
                g_state.live.job.auto_started)
            {
                g_state.live.job.requeue_on_cancel = true;
                live_auto = true;
            }
        }
        if (live_auto)
            cancel();
        return;
    }
    const syncgov::Config cfg = governor_config(state.settings);
    if (g_gov_last_poll <= 0.0 || now - g_gov_last_poll >= 2.5)
    {
        g_gov_last_poll = now;
        g_gov_cfg = cfg;
        g_gov_snapshot = syncgov::collect_snapshot(
            syncgov::runtime(), g_gov_cfg, std::max(0, state.settings.auto_sync_device_id), now);
    }

    // Inspect current job.
    bool live_auto = false;
    bool busy = false;
    int live_tier = 3;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_state.live.started && !g_state.live.done)
        {
            live_auto = g_state.live.job.auto_started;
            live_tier = g_state.live.job.tier > 0 ? g_state.live.job.tier : 3;
            busy = true;
        }
        if (g_state.pending_valid)
            busy = true;
    }
    if (live_auto)
    {
        const syncgov::Decision d = syncgov::evaluate(
            g_gov_cfg, g_gov_state, g_gov_snapshot, false,
            live_tier == (int)syncsched::Tier::Backfill);
        if (d != syncgov::Decision::Allow)
        {
            g_gov_reason = syncgov::reason_label(d);
            if (!g_gov_snapshot.blocked_process.empty() &&
                d == syncgov::Decision::PausedGame)
                g_gov_reason += " (" + g_gov_snapshot.blocked_process + ")";
            // Terminate the helper cleanly (no SuspendThread/SIGSTOP) and
            // requeue so the LRU stem cache lets it resume when calm.
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_state.live.started && !g_state.live.done &&
                    g_state.live.job.auto_started)
                    g_state.live.job.requeue_on_cancel = true;
            }
            cancel();
        }
        else
            g_gov_reason = "Running";
        return;
    }
    if (busy)
    {
        g_gov_reason = "Manual sync active";
        return;
    }

    syncsched::QueueItem item;
    if (!g_sched.peek_ready(now, 6.0, item))
    {
        if (g_gov_reason.empty() || g_gov_reason == "Running")
            g_gov_reason = "Waiting";
        return;
    }
    const bool tier3 = item.tier == syncsched::Tier::Backfill;
    const syncgov::Decision d = syncgov::evaluate(g_gov_cfg, g_gov_state,
                                                   g_gov_snapshot, false, tier3);
    if (d != syncgov::Decision::Allow)
    {
        g_gov_reason = syncgov::reason_label(d);
        if (!g_gov_snapshot.blocked_process.empty() &&
            d == syncgov::Decision::PausedGame)
            g_gov_reason += " (" + g_gov_snapshot.blocked_process + ")";
        return;
    }
    syncsched::QueueItem popped;
    if (!g_sched.pop_ready(now, 6.0, popped))
        return;
    const std::string key = syncsched::Queue::key_for(popped.track_id, popped.cache_key);
    auto jt = g_sched_jobs.find(key);
    if (jt == g_sched_jobs.end())
        return;
    Job job = std::move(jt->second);
    g_sched_jobs.erase(jt);
    job.auto_started = true;
    job.tier = (int)popped.tier;
    job.requeue_on_cancel = false;
    const std::string cache_dir = align::default_align_cache_dir();
    if (job.kind == 1)
    {
        // AutoMix analysis retries are scheduled by the enqueue pass; a stale
        // negative-cache entry must never disable the track permanently.
        if (align::is_prefer_original(cache_dir, job.track_id))
            return;
    }
    else if (align::negative_cache_contains(cache_dir,
                                            align::audio_fingerprint(job.audio_path),
                                            job.cache_key) ||
             align::is_prefer_original(cache_dir, job.track_id))
        return;
    g_sched.mark_active(job.track_id, job.cache_key);
    g_gov_reason = popped.tier == syncsched::Tier::Backfill ? "Idle backfill" : "Running";
    if (job.kind == 1)
        mix_log("analysis start track=" + job.track_id + " audio=" + job.audio_path);
    start_job(job, state);
}
void poll(AppState &state)
{
    bool launch_pending = false;
    bool completed = false;
    bool ok = false;
    bool cached = false;
    Job done_job;
    Job launch_job;
    std::string done_error;
    std::string stage;
    int percent = 0;
    bool running = false;
    std::string active_track;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        running = g_state.live.started && !g_state.live.done;
        if (g_state.live.started && !g_state.live.done)
        {
            active_track = g_state.live.job.track_id;
            stage = g_state.live.stage;
            percent = g_state.live.percent;
        }
        if (g_state.live.started && !g_state.live.worker_running && g_state.live.done)
        {
            completed = true;
            ok = g_state.live.ok;
            cached = g_state.live.cached;
            done_job = g_state.live.job;
            done_error = g_state.live.error;
            g_state.live = LiveState{};
        }
        if (!g_state.live.started && g_state.pending_valid)
        {
            g_state.pending_valid = false;
            g_state.live = LiveState{};
            g_state.live.started = true;
            g_state.live.worker_running = true;
            g_state.live.job = g_state.pending;
            g_state.live.stage = "Queued";
            g_state.live.percent = 0;
            launch_job = g_state.pending;
            launch_pending = true;
        }
    }
    if (running && (stage != g_seen_stage || percent != g_seen_percent ||
                    running != g_seen_running))
    {
        g_seen_stage = stage;
        g_seen_percent = percent;
        g_seen_running = running;
        state.repaint_requested = true;
    }
    if (completed)
    {
        g_seen_stage.clear();
        g_seen_percent = -1;
        g_seen_running = false;
        if (done_job.auto_started)
        {
            g_sched.clear_active(done_job.track_id, done_job.cache_key);
            g_sched_jobs.erase(
                syncsched::Queue::key_for(done_job.track_id, done_job.cache_key));
        }
        if (ok)
        {
            if (done_job.kind == 1)
            {
                if (done_job.auto_started)
                    align::negative_cache_clear(
                        automix::mix_cache_dir(),
                        align::audio_fingerprint(done_job.audio_path),
                        done_job.cache_key);
                mix_log("analysis ok track=" + done_job.track_id +
                        " cached=" + (cached ? "1" : "0") +
                        " out=" + done_job.out_path);
            }
            else
            {
                if (done_job.auto_started)
                    align::negative_cache_clear(align::default_align_cache_dir(),
                                                align::audio_fingerprint(done_job.audio_path),
                                                done_job.cache_key);
                const bool publish =
                    !done_job.auto_started || state.current_track_id == done_job.track_id;
                if (publish)
                {
                    std::string err;
                    if (!load_and_publish_result(state, done_job, cached, err))
                    {
                        g_state.error = err;
                        g_state.error_track = done_job.track_id;
                    }
                }
            }
        }
        else if (done_job.requeue_on_cancel)
        {
            // Paused by the system governor: requeue silently so cached stems
            // let the job resume once conditions calm down.
            Job retry = done_job;
            retry.ep = nth_ep_string(state.settings.auto_sync_ep);
            retry.requeue_on_cancel = false;
            retry.auto_started = true;
            const std::string key =
                syncsched::Queue::key_for(retry.track_id, retry.cache_key);
            g_sched_jobs[key] = retry;
            syncsched::QueueItem item;
            item.track_id = retry.track_id;
            item.cache_key = retry.cache_key;
            item.tier = retry.tier <= 1 ? syncsched::Tier::NowPlaying
                                        : (retry.tier == 2 ? syncsched::Tier::UpNext
                                                           : syncsched::Tier::Backfill);
            item.enqueued_at = now_seconds();
            g_sched.add(item, item.enqueued_at);
            if (g_state.error_track == retry.track_id)
            {
                g_state.error.clear();
                g_state.error_track.clear();
            }
        }
        else
        {
            const std::string msg = done_error.empty() ? "Auto-sync failed" : done_error;
            if (done_job.kind == 1)
            {
                // Not sticky: the enqueue pass throttles retries and clears
                // any stale negative entry, so AutoMix recovers after a
                // transient helper/decode failure.
                mix_log("analysis failed track=" + done_job.track_id +
                        " error=" + msg);
            }
            else
            {
                if (done_job.auto_started && msg != "Auto-sync canceled")
                    align::negative_cache_set(align::default_align_cache_dir(),
                                              align::audio_fingerprint(done_job.audio_path),
                                              done_job.cache_key, msg);
                if (!done_job.auto_started || msg != "Auto-sync canceled")
                {
                    g_state.error = msg;
                    g_state.error_track = done_job.track_id;
                }
            }
        }
        state.repaint_requested = true;
    }
    if (launch_pending)
    {
        g_busy.store(true);
        launch_job_thread(launch_job);
    }
    else if (!completed)
    {
        bool busy = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            busy = (g_state.live.started && !g_state.live.done) || g_state.pending_valid;
            if (!busy && g_state.live.started && g_state.live.done)
                busy = true;
        }
        g_busy.store(busy);
    }
    else
    {
        bool busy = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            busy = (g_state.live.started && !g_state.live.done) || g_state.pending_valid;
        }
        g_busy.store(busy);
    }
    maybe_auto_sync(state);
    const double now = now_seconds();
    maybe_enqueue_current_mix(state, now);
    enqueue_up_next(state, now);
    enqueue_backfill(state, now);
    scheduler_tick(state, now);
    refresh_sync_stats(state, now);
}

std::string status_line(AppState &state)
{
    const double now = now_seconds();
    refresh_sync_stats(state, now);
    std::string reason = g_gov_reason.empty() ? "Idle" : g_gov_reason;
    if (is_pause_one_hour_active())
        reason = "Paused (Pause 1h)";
    else if (state.settings.auto_sync_mode == 0)
        reason = "Off";
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%d / %d synced \xC2\xB7 %s",
                  g_stats_synced, g_stats_total, reason.c_str());
    return buf;
}

void set_pause_one_hour(bool paused)
{
    const double now = now_seconds();
    if (paused)
        syncgov::set_pause_seconds(g_gov_state, now, 3600.0);
    else
        g_gov_state.pause_until = -1.0;
    if (!paused)
        g_gov_reason = "Waiting";
}

bool is_pause_one_hour_active()
{
    return syncgov::is_paused(g_gov_state, now_seconds());
}

double pause_remaining_seconds()
{
    return syncgov::pause_remaining(g_gov_state, now_seconds());
}

std::string governor_reason(AppState &state)
{
    (void)state;
    return g_gov_reason;
}

inspector::AutosyncSnapshot inspector_snapshot(AppState &state)
{
    inspector::AutosyncSnapshot s;
    const double now = now_seconds();
    s.enabled = state.settings.auto_sync_mode != 0;
    s.onnx_compiled = onnx_compiled();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        s.busy = (g_state.live.started && !g_state.live.done) ||
                 g_state.pending_valid;
        if (g_state.live.started && !g_state.live.done)
        {
            s.auto_started = g_state.live.job.auto_started;
            s.manual = !g_state.live.job.auto_started;
            s.tier = g_state.live.job.tier;
            s.kind = g_state.live.job.kind;
            s.track_id = g_state.live.job.track_id;
            s.stage = g_state.live.stage;
            s.percent = g_state.live.percent;
        }
        else if (g_state.pending_valid)
        {
            s.auto_started = g_state.pending.auto_started;
            s.manual = !g_state.pending.auto_started;
            s.tier = g_state.pending.tier;
            s.kind = g_state.pending.kind;
            s.track_id = g_state.pending.track_id;
            s.stage = "Queued";
        }
        s.has_result = g_state.has_result;
        s.result_track = g_state.result_track;
        s.result_lines = (int)g_state.result.lines.size();
        s.last_error = g_state.error;
        s.error_track = g_state.error_track;
    }
    const std::vector<syncsched::QueueItem> q = g_sched.snapshot();
    for (const syncsched::QueueItem &item : q)
    {
        if (item.tier == syncsched::Tier::NowPlaying)
            ++s.queue_now;
        else if (item.tier == syncsched::Tier::UpNext)
            ++s.queue_upnext;
        else
            ++s.queue_backfill;
        char buf[192];
        std::snprintf(buf, sizeof(buf), "T%d %s", (int)item.tier,
                      item.track_id.c_str());
        s.queue_tracks.emplace_back(buf);
    }
    s.paused_one_hour = is_pause_one_hour_active();
    s.pause_remaining_sec = pause_remaining_seconds();
    s.synced = g_stats_synced;
    s.total = g_stats_total;
    s.governor_reason = g_gov_reason.empty() ? "Idle" : g_gov_reason;
    if (s.paused_one_hour)
        s.governor_reason = "Paused (Pause 1h)";
    else if (!s.enabled)
        s.governor_reason = "Off";
    s.game_blocked = g_gov_snapshot.game_blocked;
    s.blocked_process = g_gov_snapshot.blocked_process;
    s.on_battery = g_gov_snapshot.on_battery;
    s.battery_saver = g_gov_snapshot.battery_saver;
    s.foreground_fullscreen = g_gov_snapshot.foreground_fullscreen_other;
    s.system_busy = g_gov_snapshot.system_busy;
    s.cpu_pct = g_gov_snapshot.cpu_load_pct;
    s.gpu_pct = g_gov_snapshot.gpu_load_pct;
    s.idle_sec = g_gov_snapshot.idle_seconds;
    s.free_vram_mb = g_gov_snapshot.free_vram_mb;
    s.total_vram_mb = g_gov_snapshot.total_vram_mb;
    s.helper_path = helper_path();
    s.ep = state.settings.auto_sync_ep == 1 ? "cpu"
           : state.settings.auto_sync_ep == 2 ? "dml"
                                              : "auto";
    s.threads = state.settings.auto_sync_threads;
    s.device_id = state.settings.auto_sync_device_id;
    (void)now;
    return s;
}

void nudge_result_line(AppState &state, int line_index, int delta_ms)
{
    if (!g_state.has_result || line_index < 0 ||
        line_index >= (int)g_state.result.lines.size())
        return;
    const double delta = delta_ms / 1000.0;
    align::LineTiming &line = g_state.result.lines[(size_t)line_index];
    auto shift = [&](double &t) {
        t = std::max(0.0, t + delta);
    };
    auto shift_words = [&](std::vector<align::WordTiming> &words) {
        for (align::WordTiming &w : words)
        {
            shift(w.start_sec);
            shift(w.end_sec);
            if (w.end_sec <= w.start_sec)
                w.end_sec = w.start_sec + 0.01;
            for (align::SyllableTiming &s : w.syllables)
            {
                shift(s.start_sec);
                shift(s.end_sec);
                if (s.end_sec <= s.start_sec)
                    s.end_sec = s.start_sec + 0.005;
            }
            align::normalize_syllable_spans(w.syllables, w.start_sec, w.end_sec);
        }
    };
    shift_words(line.words);
    shift_words(line.bg_words);
    if (!line.words.empty())
    {
        line.start_ms = (int)std::lround(line.words.front().start_sec * 1000.0);
        line.end_ms = (int)std::lround(line.words.back().end_sec * 1000.0);
    }
    else
    {
        line.start_ms = std::max(0, line.start_ms + delta_ms);
        line.end_ms = std::max(line.start_ms, line.end_ms + delta_ms);
    }
    if (!line.bg_words.empty())
    {
        const int bg_end = (int)std::lround(line.bg_words.back().end_sec * 1000.0);
        if (bg_end > line.end_ms)
            line.end_ms = bg_end;
    }
    align::sanitize_and_round_timings(g_state.result.lines);
    g_state.result.enhanced_lrc = align::serialize_enhanced_lrc(g_state.result.lines);
    if (!g_state.result_out_path.empty() && !g_state.result_key.empty())
    {
        std::string err;
        align::write_alignment_result(
            g_state.result_out_path, g_state.result_key,
            g_state.result_track_for_file, g_state.result_lyrics_hash,
            g_state.result_vocal_id, g_state.result_align_id, "Crossfade",
            g_state.result.source_provider, g_state.result, err);
    }
    if (g_state.applied && state.current_track_id == g_state.result_track)
    {
        auto view = std::make_shared<LyricsView>();
        view->track_id = g_state.result_track;
        view->lyrics = build_lyrics_from_result(g_state.result);
        view->lyrics.source = "Crossfade";
        view->lyrics.auto_synced = true;
        if (view->lyrics.source_provider.empty() && g_state.previous_lyrics &&
            g_state.previous_lyrics->track_id == g_state.result_track)
            view->lyrics.source_provider =
                source_provider_from_lyrics(g_state.previous_lyrics->lyrics);
        std::atomic_store(&state.lyrics, std::shared_ptr<const LyricsView>(std::move(view)));
    }
    state.repaint_requested = true;
}

} // namespace autosync
