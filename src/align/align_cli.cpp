#include "align_onnx.h"
#include "align_pipeline.h"
#include "align_profile.h"
#include "playback/automix.h"
#include "json_value.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef P100_WINDOWS
#include <io.h>
#include <windows.h>
#else
#include <poll.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace
{
bool g_daemon_requested = false;
bool g_background_requested = false;
bool g_require_gpu = false;
std::string g_mode = "auto-sync";
std::string g_beat_model;
std::string g_beat_backend = "auto";
std::string g_key_model;

void apply_background_priority()
{
#ifdef P100_WINDOWS
    if (!SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS))
        SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
    setpriority(PRIO_PROCESS, 0, 19);
#ifdef SYS_ioprio_set
    // IOPRIO_WHO_PROCESS=1, IOPRIO_CLASS_IDLE=3 << IOPRIO_CLASS_SHIFT=13
    (void)syscall(SYS_ioprio_set, 1, 0, (3 << 13) | 7);
#endif
#endif
}

bool read_stdin_line(std::string &pending, std::string &out, int timeout_ms)
{
    out.clear();
    for (;;)
    {
        const size_t nl = pending.find('\n');
        if (nl != std::string::npos)
        {
            out = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            if (!out.empty() && out.back() == '\r')
                out.pop_back();
            return true;
        }
#ifdef P100_WINDOWS
        HANDLE h = (HANDLE)_get_osfhandle(0);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        if (GetFileType(h) == FILE_TYPE_PIPE)
        {
            DWORD avail = 0;
            int waited = 0;
            while (true)
            {
                if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr))
                    return false; // pipe closed
                if (avail > 0)
                    break;
                if (waited >= timeout_ms)
                    return false;
                const int slice = std::min(100, timeout_ms - waited);
                Sleep((DWORD)std::max(1, slice));
                waited += slice;
            }
        }
        else if (timeout_ms >= 0 &&
                 WaitForSingleObject(h, (DWORD)std::max(0, timeout_ms)) != WAIT_OBJECT_0)
        {
            return false;
        }
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(h, buf, sizeof(buf), &got, nullptr) || got == 0)
            return false;
        pending.append(buf, got);
#else
        struct pollfd pfd;
        pfd.fd = 0;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int pr = poll(&pfd, 1, std::max(0, timeout_ms));
        if (pr <= 0)
            return false;
        char buf[4096];
        const ssize_t got = ::read(0, buf, sizeof(buf));
        if (got <= 0)
            return false;
        pending.append(buf, (size_t)got);
#endif
    }
}

std::string jstr(const jsonv::Value &root, const char *key)
{
    const jsonv::Value &v = root.get(key);
    return v.is_string() ? v.as_string() : std::string();
}

std::string json_escape(const std::string &s)
{
    std::string out;
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
                out.push_back((char)c);
        }
    }
    return out;
}

void print_usage()
{
    std::printf(
        "crossfade-align - local ONNX vocal separation + CTC lyric alignment\n"
        "Usage:\n"
        "  crossfade-align --audio <path> --lyrics <path> --out <path>\n"
        "                  --align-model <onnx> --vocab <json>\n"
        "                  [--vocal-model <onnx>] [--ep auto|cpu|dml|cuda]\n"
        "                  [--karaoke-model <onnx>] [--no-karaoke-sep]\n"
        "                  [--threads N] [--no-vocal-sep] [--progress-json]\n"
        "                  [--track-id ID] [--force] [--cache-dir DIR]\n"
        "                  [--no-stem-cache] [--stem-cap-mb N]\n"
        "                  [--source-provider NAME]\n"
        "                  [--enable-diarization] [--seg-model <onnx>]\n"
        "                  [--embed-model <onnx>] [--num-speakers auto|N]\n"
        "                  [--device-id N] [--daemon] [--background]\n"
        "                  [--mode auto-sync|mix-analyze] [--beat-model <onnx>]\n"
        "                  [--beat-backend auto|dsp|beat-this] [--key-model <onnx>]\n"
        "                  [--require-gpu]\n");
}

int run_daemon()
{
    std::printf("{\"status\":\"ready\"}\n");
    std::fflush(stdout);
    std::string pending;
    std::string line;
    int idle_seconds = 0;
    while (true)
    {
        if (!read_stdin_line(pending, line, 1000))
        {
            if (++idle_seconds >= 150) // 2.5 minutes empty queue -> exit
                return 0;
            continue;
        }
        idle_seconds = 0;
        if (line.empty())
            continue;
        jsonv::Value root;
        std::string perr;
        if (!jsonv::Value::parse(line, root, perr) || !root.is_object())
        {
            std::printf("{\"status\":\"error\",\"error\":\"Invalid daemon request\"}\n");
            std::fflush(stdout);
            continue;
        }
        if (root.get("cmd").is_string() && root.get("cmd").as_string() == "quit")
            return 0;
        if (jstr(root, "mode") == "mix-analyze")
        {
            automix::AnalyzeOptions mo;
            mo.audio_path = jstr(root, "audio");
            mo.out_path = jstr(root, "out");
            mo.beat_model = jstr(root, "beat_model");
            mo.force = root.get("force").as_bool(false);
            if (mo.audio_path.empty())
            {
                std::printf("{\"status\":\"error\",\"error\":\"Missing audio\"}\n");
                std::fflush(stdout);
                continue;
            }
            automix::AnalyzeProgress progress;
            progress = [](const std::string &stage, int percent) {
                std::printf("{\"stage\":\"%s\",\"percent\":%d,\"message\":\"%s\"}\n",
                            json_escape(stage).c_str(), std::max(0, std::min(100, percent)),
                            json_escape(stage).c_str());
                std::fflush(stdout);
            };
            automix::MixAnalysis analysis;
            std::string err;
            if (!automix::analyze_audio(mo, analysis, progress, err))
                std::printf("{\"status\":\"error\",\"error\":\"%s\"}\n",
                            json_escape(err).c_str());
            else
                std::printf("{\"status\":\"ok\",\"out\":\"%s\",\"bpm\":%.2f,\"key\":\"%s\",\"camelot\":\"%s\"}\n",
                            json_escape(mo.out_path).c_str(), analysis.bpm,
                            json_escape(analysis.key).c_str(),
                            json_escape(analysis.camelot).c_str());
            std::fflush(stdout);
            continue;
        }
        align::AlignOptions opt;
        opt.audio_path = jstr(root, "audio");
        opt.lyrics_path = jstr(root, "lyrics");
        opt.out_path = jstr(root, "out");
        opt.track_id = jstr(root, "track_id");
        opt.align_model = jstr(root, "align_model");
        opt.vocab_path = jstr(root, "vocab");
        opt.vocal_model = jstr(root, "vocal_model");
        opt.karaoke_model = jstr(root, "karaoke_model");
        opt.seg_model = jstr(root, "seg_model");
        opt.embed_model = jstr(root, "embed_model");
        opt.ep = jstr(root, "ep");
        if (opt.ep.empty())
            opt.ep = "auto";
        opt.cache_dir = jstr(root, "cache_dir");
        opt.source_provider = jstr(root, "source_provider");
        opt.threads = (int)root.get("threads").as_int(0);
        opt.device_id = (int)root.get("device_id").as_int(0);
        opt.num_speakers = (int)root.get("num_speakers").as_int(0);
        opt.no_vocal_sep = root.get("no_vocal_sep").as_bool(false);
        opt.no_karaoke_sep = root.get("no_karaoke_sep").as_bool(false);
        opt.force = root.get("force").as_bool(false);
        opt.cache_vocal_stems = root.get("cache_vocal_stems").as_bool(true);
        opt.enable_diarization = root.get("enable_diarization").as_bool(false);
        align::ProgressCallback progress;
        progress.fn = [](const std::string &stage, int percent, const std::string &message) {
            if (percent < 0)
                percent = 0;
            if (percent > 100)
                percent = 100;
            std::printf("{\"stage\":\"%s\",\"percent\":%d,\"message\":\"%s\"}\n",
                        json_escape(stage).c_str(), percent,
                        json_escape(message.empty() ? stage : message).c_str());
            std::fflush(stdout);
        };
        align::AlignmentResult result;
        const bool ok = align::run_alignment(opt, progress, result);
        if (!ok)
            std::printf("{\"status\":\"error\",\"error\":\"%s\"}\n",
                        json_escape(result.error).c_str());
        else
            std::printf("{\"status\":\"%s\",\"cached\":%s,\"out\":\"%s\",\"error\":\"\"}\n",
                        result.cached ? "cached" : "ok",
                        result.cached ? "true" : "false",
                        json_escape(opt.out_path).c_str());
        std::fflush(stdout);
    }
}
} // namespace

int main(int argc, char **argv)
{
    align::AlignOptions opt;
    bool help = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto value = [&](std::string &dst) -> bool {
            if (i + 1 >= argc)
                return false;
            dst = argv[++i];
            return true;
        };
        if (a == "--audio")
        {
            if (!value(opt.audio_path)) { std::fprintf(stderr, "Missing --audio value\n"); return 2; }
        }
        else if (a == "--lyrics")
        {
            if (!value(opt.lyrics_path)) { std::fprintf(stderr, "Missing --lyrics value\n"); return 2; }
        }
        else if (a == "--out")
        {
            if (!value(opt.out_path)) { std::fprintf(stderr, "Missing --out value\n"); return 2; }
        }
        else if (a == "--vocal-model")
        {
            if (!value(opt.vocal_model)) { std::fprintf(stderr, "Missing --vocal-model value\n"); return 2; }
        }
        else if (a == "--karaoke-model")
        {
            if (!value(opt.karaoke_model)) { std::fprintf(stderr, "Missing --karaoke-model value\n"); return 2; }
        }
        else if (a == "--no-karaoke-sep")
            opt.no_karaoke_sep = true;
        else if (a == "--source-provider")
        {
            if (!value(opt.source_provider)) { std::fprintf(stderr, "Missing --source-provider value\n"); return 2; }
        }
        else if (a == "--enable-diarization")
            opt.enable_diarization = true;
        else if (a == "--seg-model")
        {
            if (!value(opt.seg_model)) { std::fprintf(stderr, "Missing --seg-model value\n"); return 2; }
        }
        else if (a == "--embed-model")
        {
            if (!value(opt.embed_model)) { std::fprintf(stderr, "Missing --embed-model value\n"); return 2; }
        }
        else if (a == "--num-speakers")
        {
            std::string v;
            if (!value(v)) { std::fprintf(stderr, "Missing --num-speakers value\n"); return 2; }
            if (v == "auto")
                opt.num_speakers = 0;
            else
                opt.num_speakers = std::max(0, std::min(3, std::atoi(v.c_str())));
        }
        else if (a == "--device-id")
        {
            std::string v;
            if (!value(v)) { std::fprintf(stderr, "Missing --device-id value\n"); return 2; }
            opt.device_id = std::max(0, std::atoi(v.c_str()));
        }
        else if (a == "--daemon")
            g_daemon_requested = true;
        else if (a == "--background")
            g_background_requested = true;
        else if (a == "--mode")
        {
            if (!value(g_mode)) { std::fprintf(stderr, "Missing --mode value\n"); return 2; }
        }
        else if (a == "--beat-model")
        {
            if (!value(g_beat_model)) { std::fprintf(stderr, "Missing --beat-model value\n"); return 2; }
        }
        else if (a == "--beat-backend")
        {
            if (!value(g_beat_backend)) { std::fprintf(stderr, "Missing --beat-backend value\n"); return 2; }
        }
        else if (a == "--key-model")
        {
            if (!value(g_key_model)) { std::fprintf(stderr, "Missing --key-model value\n"); return 2; }
        }
        else if (a == "--align-model")
        {
            if (!value(opt.align_model)) { std::fprintf(stderr, "Missing --align-model value\n"); return 2; }
        }
        else if (a == "--vocab")
        {
            if (!value(opt.vocab_path)) { std::fprintf(stderr, "Missing --vocab value\n"); return 2; }
        }
        else if (a == "--ep")
        {
            if (!value(opt.ep)) { std::fprintf(stderr, "Missing --ep value\n"); return 2; }
        }
        else if (a == "--threads")
        {
            std::string v;
            if (!value(v)) { std::fprintf(stderr, "Missing --threads value\n"); return 2; }
            opt.threads = std::max(0, std::atoi(v.c_str()));
        }
        else if (a == "--no-vocal-sep")
            opt.no_vocal_sep = true;
        else if (a == "--progress-json")
            opt.progress_json = true;
        else if (a == "--require-gpu")
            g_require_gpu = true;
        else if (a == "--track-id")
        {
            if (!value(opt.track_id)) { std::fprintf(stderr, "Missing --track-id value\n"); return 2; }
        }
        else if (a == "--force")
            opt.force = true;
        else if (a == "--cache-dir")
        {
            if (!value(opt.cache_dir)) { std::fprintf(stderr, "Missing --cache-dir value\n"); return 2; }
        }
        else if (a == "--no-stem-cache")
            opt.cache_vocal_stems = false;
        else if (a == "--stem-cap-mb")
        {
            std::string v;
            if (!value(v)) { std::fprintf(stderr, "Missing --stem-cap-mb value\n"); return 2; }
            opt.vocal_stem_cap_bytes = (int64_t)std::max(0, std::atoi(v.c_str())) * 1024LL * 1024LL;
        }
        else if (a == "--help" || a == "-h")
            help = true;
        else
        {
            std::fprintf(stderr, "Unknown argument: %s\n", a.c_str());
            print_usage();
            return 2;
        }
    }
    if (help)
    {
        print_usage();
        return 0;
    }
    if (g_daemon_requested)
    {
        apply_background_priority();
        return run_daemon();
    }
    if (g_background_requested)
        apply_background_priority();
    if (g_mode == "mix-analyze")
    {
        if (opt.audio_path.empty())
        {
            if (opt.progress_json)
                std::printf("{\"status\":\"error\",\"error\":\"Missing --audio\"}\n");
            else
                std::fprintf(stderr, "Missing --audio\n");
            return 2;
        }
        align::profile_reset();
        align::set_require_gpu(g_require_gpu);
        automix::AnalyzeOptions mo;
        mo.audio_path = opt.audio_path;
        mo.out_path = opt.out_path;
        mo.beat_model = g_beat_model;
        mo.beat_backend = g_beat_backend;
        mo.key_model = g_key_model;
        mo.ep = opt.ep;
        mo.threads = opt.threads;
        mo.device_id = opt.device_id;
        mo.require_gpu = g_require_gpu;
        mo.force = opt.force;
        automix::AnalyzeProgress progress;
        progress = [&](const std::string &stage, int percent) {
            if (!opt.progress_json)
                return;
            std::printf("{\"stage\":\"%s\",\"percent\":%d,\"message\":\"%s\"}\n",
                        json_escape(stage).c_str(), std::max(0, std::min(100, percent)),
                        json_escape(stage).c_str());
            std::fflush(stdout);
        };
        automix::MixAnalysis analysis;
        std::string err;
        if (!automix::analyze_audio(mo, analysis, progress, err))
        {
            align::profile_log("timing");
            if (opt.progress_json)
                std::printf("{\"status\":\"error\",\"error\":\"%s\"}\n",
                            json_escape(err).c_str());
            else
                std::fprintf(stderr, "Mix analysis failed: %s\n", err.c_str());
            return 1;
        }
        align::profile_log("timing");
        if (opt.progress_json)
            std::printf("{\"status\":\"ok\",\"out\":\"%s\",\"bpm\":%.2f,\"key\":\"%s\",\"camelot\":\"%s\"}\n",
                        json_escape(opt.out_path).c_str(), analysis.bpm,
                        json_escape(analysis.key).c_str(),
                        json_escape(analysis.camelot).c_str());
        else
            std::printf("done: %s (%.1f BPM, %s %s)\n", opt.out_path.c_str(),
                        analysis.bpm, analysis.key.c_str(), analysis.camelot.c_str());
        return 0;
    }
    if (opt.audio_path.empty() || opt.lyrics_path.empty())
    {
        if (opt.progress_json)
            std::printf("{\"status\":\"error\",\"error\":\"Missing --audio or --lyrics\"}\n");
        else
            std::fprintf(stderr, "Missing --audio or --lyrics\n");
        return 2;
    }

    int last_percent = -1;
    std::string last_stage;
    align::ProgressCallback progress;
    progress.fn = [&](const std::string &stage, int percent, const std::string &message) {
        if (percent < 0)
            percent = 0;
        if (percent > 100)
            percent = 100;
        if (opt.progress_json)
        {
            std::printf("{\"stage\":\"%s\",\"percent\":%d,\"message\":\"%s\"}\n",
                        json_escape(stage).c_str(), percent,
                        json_escape(message.empty() ? stage : message).c_str());
            std::fflush(stdout);
        }
        else if (stage != last_stage || percent != last_percent)
        {
            std::fprintf(stderr, "%s... %d%%\n", stage.c_str(), percent);
            last_stage = stage;
            last_percent = percent;
        }
    };

    align::profile_reset();
    align::set_require_gpu(g_require_gpu);
    align::AlignmentResult result;
    const bool ok = align::run_alignment(opt, progress, result);
    const std::string provider = align::onnx_last_provider();
    std::fprintf(stderr, "[crossfade-align] provider=%s\n", provider.c_str());
    align::profile_log("timing");
    if (ok && g_require_gpu &&
        provider.rfind("DirectML", 0) != 0)
    {
        if (opt.progress_json)
            std::printf("{\"status\":\"error\",\"error\":\"GPU required but "
                        "provider is %s\"}\n",
                        json_escape(provider).c_str());
        else
            std::fprintf(stderr, "GPU required but provider is %s\n",
                         provider.c_str());
        return 1;
    }
    if (!ok)
    {
        if (opt.progress_json)
            std::printf("{\"status\":\"error\",\"error\":\"%s\"}\n",
                        json_escape(result.error).c_str());
        else
            std::fprintf(stderr, "Auto-sync failed: %s\n", result.error.c_str());
        return 1;
    }
    if (opt.progress_json)
    {
        std::printf("{\"status\":\"%s\",\"cached\":%s,\"out\":\"%s\",\"error\":\"\"}\n",
                    result.cached ? "cached" : "ok",
                    result.cached ? "true" : "false",
                    json_escape(opt.out_path).c_str());
    }
    else
    {
        std::printf("%s: %s\n", result.cached ? "cached" : "done", opt.out_path.c_str());
    }
    return 0;
}
