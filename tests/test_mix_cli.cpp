// Real crossfade-align --mode mix-analyze integration test.
//
// Generates 120 BPM and 124 BPM pulse/silence WAV fixtures, runs the actual
// helper binary twice, and validates the JSON sidecars (BPM, confidence,
// beats/downbeats, cue bounds). Temp output/config dirs are cleaned up.

#include "playback/automix.h"
#include "test_util.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

using testutil::check;

namespace
{
constexpr double kPi = 3.14159265358979323846;

void put_u16(std::vector<unsigned char> &b, uint16_t v)
{
    b.push_back((unsigned char)(v & 0xff));
    b.push_back((unsigned char)((v >> 8) & 0xff));
}

void put_u32(std::vector<unsigned char> &b, uint32_t v)
{
    b.push_back((unsigned char)(v & 0xff));
    b.push_back((unsigned char)((v >> 8) & 0xff));
    b.push_back((unsigned char)((v >> 16) & 0xff));
    b.push_back((unsigned char)((v >> 24) & 0xff));
}

bool write_pulse_wav(const std::filesystem::path &path, double bpm, double dur_sec)
{
    constexpr int sr = 44100;
    const int n = (int)std::lround(dur_sec * sr);
    const double period = 60.0 / bpm;
    std::vector<unsigned char> data;
    data.reserve((size_t)n * 2);
    for (int i = 0; i < n; ++i)
    {
        const double t = (double)i / (double)sr;
        const double ph = std::fmod(t, period);
        const double env = std::exp(-ph * 18.0);
        double s = 0.0;
        if (ph < 0.25)
            s += 0.85 * env * std::sin(2.0 * kPi * 85.0 * t) +
                 0.15 * env * std::sin(2.0 * kPi * 440.0 * t);
        s += 0.12 * std::sin(2.0 * kPi * 220.0 * t) +
             0.06 * std::sin(2.0 * kPi * 330.0 * t);
        s = std::max(-1.0, std::min(1.0, s));
        put_u16(data, (uint16_t)(int16_t)std::lround(s * 30000.0));
    }
    std::vector<unsigned char> wav;
    wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
    put_u32(wav, (uint32_t)(36 + data.size()));
    wav.insert(wav.end(), {'W', 'A', 'V', 'E'});
    wav.insert(wav.end(), {'f', 'm', 't', ' '});
    put_u32(wav, 16);
    put_u16(wav, 1); // PCM
    put_u16(wav, 1); // mono
    put_u32(wav, sr);
    put_u32(wav, sr * 2);
    put_u16(wav, 2);
    put_u16(wav, 16);
    wav.insert(wav.end(), {'d', 'a', 't', 'a'});
    put_u32(wav, (uint32_t)data.size());
    wav.insert(wav.end(), data.begin(), data.end());
    std::ofstream out(path, std::ios::binary);
    if (!out)
        return false;
    out.write((const char *)wav.data(), (std::streamsize)wav.size());
    return (bool)out;
}

std::string quote_arg(const std::string &arg)
{
    std::string out = "\"";
    for (char c : arg)
    {
        if (c == '"')
            out += "\\\"";
        else
            out += c;
    }
    out += '"';
    return out;
}

int run_cli(const std::string &cmd, std::string &output)
{
    output.clear();
    // cmd.exe strips the first and last quote when the command starts with a
    // quoted path; wrap the whole line in one extra pair for _popen.
    const std::string full = "\"" + cmd + "\"";
#ifdef _WIN32
    FILE *pipe = _popen(full.c_str(), "r");
#else
    FILE *pipe = popen(full.c_str(), "r");
#endif
    if (!pipe)
        return -1;
    char buf[1024];
    while (std::fgets(buf, sizeof(buf), pipe))
        output += buf;
#ifdef _WIN32
    return _pclose(pipe);
#else
    const int st = pclose(pipe);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
}

std::string read_file(const std::filesystem::path &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::string();
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}
} // namespace

int main()
{
    namespace fs = std::filesystem;
#ifdef _WIN32
    const long pid = _getpid();
#else
    const long pid = (long)getpid();
#endif
    const fs::path root =
        fs::temp_directory_path() / ("crossfade_mix_cli_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "config", ec);
    fs::create_directories(root / "mix", ec);
    fs::create_directories(root / "align", ec);

    auto set_env = [](const char *name, const std::string &value) {
#ifdef _WIN32
        _putenv_s(name, value.c_str());
#else
        setenv(name, value.c_str(), 1);
#endif
    };
    set_env("P100_CONFIG_DIR", (root / "config").string());
    set_env("CROSSFADE_MIX_CACHE_DIR", (root / "mix").string());
    set_env("CROSSFADE_ALIGN_CACHE_DIR", (root / "align").string());

    bool have_ffmpeg = false;
#ifdef CROSSFADE_TEST_FFMPEG
    if (fs::is_regular_file(CROSSFADE_TEST_FFMPEG, ec))
    {
        set_env("P100_FFMPEG", CROSSFADE_TEST_FFMPEG);
        have_ffmpeg = true;
    }
#endif
    if (!have_ffmpeg)
    {
        if (const char *env = std::getenv("P100_FFMPEG"))
        {
            if (*env && fs::is_regular_file(env, ec))
                have_ffmpeg = true;
        }
    }
    if (!have_ffmpeg)
    {
#ifdef _WIN32
        have_ffmpeg = std::system("ffmpeg -version >NUL 2>&1") == 0;
#else
        have_ffmpeg = std::system("ffmpeg -version >/dev/null 2>&1") == 0;
#endif
    }
    if (!have_ffmpeg)
    {
        std::printf("mix_cli: skipped (ffmpeg not found)\n");
        fs::remove_all(root, ec);
        return 0;
    }

#ifdef CROSSFADE_TEST_ALIGN_EXE
    const std::string cli = CROSSFADE_TEST_ALIGN_EXE;
#else
    const std::string cli = "crossfade-align";
#endif
    check(fs::is_regular_file(cli, ec), "crossfade-align executable exists");

    const double targets[2] = {120.0, 124.0};
    const double durs[2] = {16.0, 16.4};
    for (int idx = 0; idx < 2; ++idx)
    {
        const double bpm = targets[idx];
        const double fixture_dur = durs[idx];
        const fs::path wav = root / (idx == 0 ? "track120.wav" : "track124.wav");
        const fs::path out = root / (idx == 0 ? "track120.json" : "track124.json");
        // Slightly different durations keep the (size:mtime) audio fingerprint
        // distinct even when both fixtures are created within one clock tick.
        check(write_pulse_wav(wav, bpm, fixture_dur), "write pulse WAV fixture");
        const std::string cmd = quote_arg(cli) + " --mode mix-analyze --audio " +
                                quote_arg(wav.string()) + " --out " +
                                quote_arg(out.string()) + " --force --progress-json";
        std::string log;
        const int rc = run_cli(cmd, log);
        if (rc != 0)
            std::fprintf(stderr, "mix_cli output:\n%s\n", log.c_str());
        check(rc == 0, "mix-analyze CLI exits 0");
        const std::string raw = read_file(out);
        check(!raw.empty(), "mix analysis sidecar written");
        automix::MixAnalysis a;
        std::string err;
        const bool parsed =
            !raw.empty() && automix::parse_mix_analysis_json(raw, a, err);
        check(parsed, "mix analysis sidecar parses");
        if (!parsed)
            continue;
        check(a.schema_version == automix::kSchemaVersion, "sidecar schema current");
        check(std::fabs(a.bpm - bpm) <= 2.5,
              "analyzer BPM within tolerance of fixture");
        check(a.bpm_confidence >= 0.45, "analyzer reports usable BPM confidence");
        check(std::fabs(a.duration_sec - fixture_dur) <= 0.2,
              "analyzer duration matches WAV");
        check(!a.beat_times.empty(), "analyzer emits beat times");
        check(!a.downbeat_times.empty(), "analyzer emits downbeat times");
        check(!a.key.empty() && !a.camelot.empty(), "analyzer estimates key/camelot");
        bool beats_sane = true;
        for (double t : a.beat_times)
            if (!std::isfinite(t) || t < 0.0 || t > a.duration_sec + 0.001)
                beats_sane = false;
        check(beats_sane, "beat times within track bounds");
        check(std::isfinite(a.trim_start_sec) && std::isfinite(a.trim_end_sec) &&
                  a.trim_start_sec >= 0.0 && a.trim_end_sec <= a.duration_sec + 0.001 &&
                  a.trim_end_sec >= a.trim_start_sec,
              "trim cue bounds valid");
        check(std::isfinite(a.mix_out_sec) && std::isfinite(a.mix_in_sec) &&
                  a.mix_out_sec >= 0.0 && a.mix_out_sec <= a.duration_sec + 0.001 &&
                  a.mix_in_sec >= 0.0 && a.mix_in_sec <= a.duration_sec + 0.001,
              "mix cue bounds valid");
        check(a.mix_out_sec > a.mix_in_sec, "mix out cue follows mix in cue");

        // A second non-forced invocation should hit the cached sidecar.
        const fs::path out2 = root / (idx == 0 ? "cached120.json" : "cached124.json");
        const std::string cmd2 = quote_arg(cli) + " --mode mix-analyze --audio " +
                                 quote_arg(wav.string()) + " --out " +
                                 quote_arg(out2.string()) + " --progress-json";
        std::string log2;
        const int rc2 = run_cli(cmd2, log2);
        check(rc2 == 0 && fs::is_regular_file(out2, ec), "cached mix-analyze run succeeds");
    }
    check(automix::mix_cache_stats().count >= 2, "mix cache sidecars counted");

    fs::remove_all(root, ec);
    if (testutil::failures == 0)
        std::printf("mix_cli: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
