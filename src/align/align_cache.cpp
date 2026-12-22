#include "align_cache.h"
#include "align_text.h"
#include "atomic_file.h"
#include "json_value.h"
#include "paths.h"
#include "sha256.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

namespace align
{
namespace
{
std::string json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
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

std::string read_all(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "";
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool file_exists(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

uint64_t file_size_safe(const std::string &path)
{
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    return ec ? 0 : (uint64_t)sz;
}

int64_t file_mtime_safe(const std::string &path)
{
    std::error_code ec;
    const auto ft = std::filesystem::last_write_time(path, ec);
    if (ec)
        return 0;
    return (int64_t)std::chrono::duration_cast<std::chrono::seconds>(ft.time_since_epoch()).count();
}

std::string basename_of(const std::string &path)
{
    std::filesystem::path p(path);
    return p.filename().string();
}

bool mkdirs_for(const std::string &file_path)
{
    std::error_code ec;
    const auto parent = std::filesystem::path(file_path).parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, ec);
    return !ec;
}

std::string format_time_ms(int ms)
{
    return format_lrc_time(ms);
}
} // namespace

std::string hash_hex(const std::string &data)
{
    return sha256::hex_digest(data);
}

std::string audio_fingerprint(const std::string &audio_path)
{
    return std::to_string(file_size_safe(audio_path)) + ":" +
           std::to_string(file_mtime_safe(audio_path));
}

std::string model_id(const std::string &model_path)
{
    if (model_path.empty())
        return "none";
    return basename_of(model_path) + ":" + std::to_string(file_size_safe(model_path));
}

std::string make_cache_key(const CacheKeyInput &in)
{
    std::string material;
    material += "schema=" + std::to_string(in.schema_version) + "\n";
    material += "track=" + in.track_id + "\n";
    material += "audio=" + in.audio_fingerprint + "\n";
    material += "lyrics=" + hash_hex(in.lyrics_text) + "\n";
    material += "anchors=" + std::string(in.anchor_aware ? "1" : "0") + "\n";
    material += "novocalsep=" + std::string(in.no_vocal_sep ? "1" : "0") + "\n";
    material += "vocal=" + in.vocal_model_id + "\n";
    material += "karaoke=" + in.karaoke_model_id + "\n";
    material += "align=" + in.align_model_id + "\n";
    material += "vocab=" + in.vocab_hash + "\n";
    material += "diarization=" + std::string(in.diarization_enabled ? "1" : "0") + "\n";
    material += "seg=" + in.seg_model_id + "\n";
    material += "embed=" + in.embed_model_id + "\n";
    material += "speakers=" + std::to_string(in.num_speakers) + "\n";
    return hash_hex(material);
}

std::string default_align_cache_dir()
{
    if (const char *env = std::getenv("CROSSFADE_ALIGN_CACHE_DIR"))
        if (*env)
            return env;
    return p100_config_path("align_cache");
}

std::string default_models_dir()
{
    if (const char *env = std::getenv("CROSSFADE_ALIGN_MODELS_DIR"))
        if (*env)
            return env;
    if (const char *env = std::getenv("P100_ALIGN_MODELS_DIR"))
        if (*env)
            return env;
    return p100_config_path("models");
}

std::string alignment_cache_path(const std::string &cache_dir, const std::string &key)
{
    return cache_dir + "/lyrics/" + key + ".lrc";
}

std::string alignment_sidecar_path(const std::string &lrc_path)
{
    return lrc_path + ".json";
}

std::string vocal_stem_path(const std::string &cache_dir, const std::string &stem_key)
{
    return cache_dir + "/vocal_stems/" + stem_key + ".stem";
}

std::string lead_stem_path(const std::string &cache_dir, const std::string &stem_key)
{
    return cache_dir + "/vocal_stems/lead_" + stem_key + ".stem";
}

std::string backing_stem_path(const std::string &cache_dir, const std::string &stem_key)
{
    return cache_dir + "/vocal_stems/backing_" + stem_key + ".stem";
}

std::string make_stem_cache_key(const std::string &audio_fp,
                                const std::string &vocal_model_id,
                                const std::string &karaoke_model_id,
                                int schema_version)
{
    return hash_hex("stem-v" + std::to_string(schema_version) + "|" + audio_fp + "|" +
                    vocal_model_id + "|" + karaoke_model_id);
}

bool write_alignment_result(const std::string &lrc_path, const std::string &cache_key,
                            const std::string &track_id, const std::string &lyrics_hash,
                            const std::string &vocal_model_id,
                            const std::string &align_model_id,
                            const std::string &source,
                            const std::string &source_provider,
                            const AlignmentResult &result,
                            std::string &error)
{
    if (lrc_path.empty())
    {
        error = "Missing alignment output path";
        return false;
    }
    if (!mkdirs_for(lrc_path))
    {
        error = "Could not create alignment cache directory";
        return false;
    }
    const std::string lrc = result.enhanced_lrc.empty()
                                ? serialize_enhanced_lrc(result.lines)
                                : result.enhanced_lrc;
    auto emit_words = [&](std::vector<WordTiming> const &words) {
        std::string out;
        out += "[";
        for (size_t wi = 0; wi < words.size(); ++wi)
        {
            if (wi)
                out += ",";
            const WordTiming &w = words[wi];
            out += "{\"s\":" + std::to_string((int)std::lround(w.start_sec * 1000.0)) +
                   ",\"e\":" + std::to_string((int)std::lround(w.end_sec * 1000.0)) +
                   ",\"text\":\"" + json_escape(w.text) + "\",\"syllables\":[";
            for (size_t si = 0; si < w.syllables.size(); ++si)
            {
                if (si)
                    out += ",";
                const SyllableTiming &s = w.syllables[si];
                out += "{\"s\":" + std::to_string((int)std::lround(s.start_sec * 1000.0)) +
                       ",\"e\":" + std::to_string((int)std::lround(s.end_sec * 1000.0)) +
                       ",\"text\":\"" + json_escape(s.text) + "\"}";
            }
            out += "]}";
        }
        out += "]";
        return out;
    };
    std::string json = "{";
    json += "\"schema_version\":" + std::to_string(kCacheSchemaVersion);
    json += ",\"cache_key\":\"" + json_escape(cache_key) + "\"";
    json += ",\"track_id\":\"" + json_escape(track_id) + "\"";
    json += ",\"lyrics_hash\":\"" + json_escape(lyrics_hash) + "\"";
    json += ",\"vocal_model_id\":\"" + json_escape(vocal_model_id) + "\"";
    json += ",\"karaoke_model_id\":\"" + json_escape(result.karaoke_model_id) + "\"";
    json += ",\"align_model_id\":\"" + json_escape(align_model_id) + "\"";
    json += ",\"source\":\"" + json_escape(source.empty() ? "Crossfade" : source) + "\"";
    json += ",\"source_provider\":\"" + json_escape(source_provider) + "\"";
    json += ",\"audio_duration_sec\":" + std::to_string(result.audio_duration_sec);
    json += ",\"used_anchor_windows\":" + std::string(result.used_anchor_windows ? "true" : "false");
    json += ",\"used_vocal_separation\":" +
            std::string(result.used_vocal_separation ? "true" : "false");
    json += ",\"used_karaoke_separation\":" +
            std::string(result.used_karaoke_separation ? "true" : "false");
    json += ",\"used_diarization\":" +
            std::string(result.used_diarization ? "true" : "false");
    json += ",\"diarization_enabled\":" +
            std::string(result.diarization_enabled ? "true" : "false");
    json += ",\"seg_model_id\":\"" + json_escape(result.seg_model_id) + "\"";
    json += ",\"embed_model_id\":\"" + json_escape(result.embed_model_id) + "\"";
    json += ",\"num_speakers\":" + std::to_string(result.num_speakers);
    json += ",\"enhanced_lrc\":\"" + json_escape(lrc) + "\"";
    json += ",\"lines\":[";
    for (size_t li = 0; li < result.lines.size(); ++li)
    {
        if (li)
            json += ",";
        const LineTiming &l = result.lines[li];
        json += "{\"t_ms\":" + std::to_string(l.start_ms) +
                ",\"end_ms\":" + std::to_string(l.end_ms) +
                ",\"text\":\"" + json_escape(l.text) + "\"" +
                ",\"filtered\":" + (l.filtered ? "true" : "false") +
                ",\"voice_id\":\"" + json_escape(l.voice_id) + "\"" +
                ",\"is_bg\":" + (l.is_bg ? "true" : "false") +
                ",\"bg_text\":\"" + json_escape(l.bg_text) + "\"" +
                ",\"words\":" + emit_words(l.words) +
                ",\"bg_spans\":" + emit_words(l.bg_words) + "}";
    }
    json += "]}";
    if (!atomic_file::replace_text(lrc_path, lrc))
    {
        error = "Could not write alignment output: " + lrc_path;
        return false;
    }
    if (!atomic_file::replace_text(alignment_sidecar_path(lrc_path), json))
    {
        error = "Could not write alignment sidecar: " + alignment_sidecar_path(lrc_path);
        return false;
    }
    return true;
}

bool load_alignment_result(const std::string &lrc_path,
                           const std::string &expected_cache_key,
                           AlignmentResult &out, std::string &error)
{
    out = AlignmentResult{};
    if (!file_exists(lrc_path))
    {
        error = "Alignment output not found";
        return false;
    }
    const std::string sidecar = read_all(alignment_sidecar_path(lrc_path));
    if (sidecar.empty())
    {
        error = "Alignment sidecar missing or empty";
        return false;
    }
    jsonv::Value root;
    std::string parse_err;
    if (!jsonv::Value::parse(sidecar, root, parse_err) || !root.is_object())
    {
        error = "Alignment sidecar is corrupt";
        return false;
    }
    if ((int)root.get("schema_version").as_int(0) != kCacheSchemaVersion)
    {
        error = "Alignment cache schema version mismatch";
        return false;
    }
    if (!expected_cache_key.empty())
    {
        const std::string key = root.str("cache_key");
        if (key != expected_cache_key)
        {
            error = "Alignment cache key mismatch";
            return false;
        }
    }
    const jsonv::Value &lines = root.get("lines");
    if (!lines.is_array())
    {
        error = "Alignment sidecar has no lines";
        return false;
    }
    const std::string lrc_text = read_all(lrc_path);
    if (root.str("enhanced_lrc").empty() && lrc_text.empty())
    {
        error = "Alignment output is empty";
        return false;
    }
    auto parse_words_value = [&](const jsonv::Value &words, std::vector<WordTiming> &dest) {
        if (!words.is_array())
            return;
        for (const jsonv::Value &wv : words.items())
        {
            WordTiming w;
            w.start_sec = wv.get("s").as_double(0.0) / 1000.0;
            w.end_sec = wv.get("e").as_double(0.0) / 1000.0;
            w.text = wv.str("text");
            const jsonv::Value &syls = wv.get("syllables");
            if (syls.is_array())
            {
                for (const jsonv::Value &sv : syls.items())
                {
                    SyllableTiming s;
                    s.start_sec = sv.get("s").as_double(0.0) / 1000.0;
                    s.end_sec = sv.get("e").as_double(0.0) / 1000.0;
                    s.text = sv.str("text");
                    w.syllables.push_back(std::move(s));
                }
            }
            dest.push_back(std::move(w));
        }
    };
    for (const jsonv::Value &lv : lines.items())
    {
        LineTiming line;
        line.start_ms = (int)lv.get("t_ms").as_int(0);
        line.end_ms = (int)lv.get("end_ms").as_int(line.start_ms);
        line.text = lv.str("text");
        line.filtered = lv.boolean("filtered", false);
        line.voice_id = lv.str("voice_id");
        line.is_bg = lv.boolean("is_bg", false);
        line.bg_text = lv.str("bg_text");
        parse_words_value(lv.get("words"), line.words);
        const jsonv::Value &bg_spans = lv.get("bg_spans");
        if (bg_spans.is_array())
            parse_words_value(bg_spans, line.bg_words);
        else
            parse_words_value(lv.get("bg_words"), line.bg_words);
        out.lines.push_back(std::move(line));
    }
    if (out.lines.empty())
    {
        error = "Alignment sidecar contains no lines";
        return false;
    }
    sanitize_and_round_timings(out.lines);
    out.ok = true;
    out.audio_duration_sec = root.get("audio_duration_sec").as_double(0.0);
    out.used_anchor_windows = root.boolean("used_anchor_windows", false);
    out.used_vocal_separation = root.boolean("used_vocal_separation", false);
    out.used_karaoke_separation = root.boolean("used_karaoke_separation", false);
    out.used_diarization = root.boolean("used_diarization", false);
    out.source_provider = root.str("source_provider");
    out.karaoke_model_id = root.str("karaoke_model_id");
    if (out.karaoke_model_id.empty())
        out.karaoke_model_id = "none";
    out.vocal_model_id = root.str("vocal_model_id");
    out.align_model_id = root.str("align_model_id");
    out.diarization_enabled = root.boolean("diarization_enabled", false);
    out.seg_model_id = root.str("seg_model_id");
    out.embed_model_id = root.str("embed_model_id");
    out.num_speakers = (int)root.get("num_speakers").as_int(0);
    out.enhanced_lrc = root.str("enhanced_lrc");
    if (out.enhanced_lrc.empty())
        out.enhanced_lrc = lrc_text;
    return true;
}

bool write_vocal_stem(const std::string &path, const std::vector<float> &samples_16k,
                      const std::vector<float> &rms, int hop_samples,
                      std::string &error)
{
    if (!mkdirs_for(path))
    {
        error = "Could not create stem cache directory";
        return false;
    }
    const uint32_t rate = (uint32_t)kAlignSampleRate;
    const uint32_t hop = (uint32_t)std::max(1, hop_samples);
    const uint64_t sample_count = (uint64_t)samples_16k.size();
    const uint64_t rms_count = (uint64_t)rms.size();
    std::vector<unsigned char> bytes;
    const std::string magic = "CFSTEM1\n";
    bytes.insert(bytes.end(), magic.begin(), magic.end());
    auto put_u32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i)
            bytes.push_back((unsigned char)((v >> (8 * i)) & 0xFF));
    };
    auto put_u64 = [&](uint64_t v) {
        for (int i = 0; i < 8; ++i)
            bytes.push_back((unsigned char)((v >> (8 * i)) & 0xFF));
    };
    put_u32(rate);
    put_u32(hop);
    put_u64(sample_count);
    put_u64(rms_count);
    const size_t pcm_off = bytes.size();
    bytes.resize(pcm_off + samples_16k.size() * sizeof(float));
    if (!samples_16k.empty())
        std::memcpy(bytes.data() + pcm_off, samples_16k.data(),
                    samples_16k.size() * sizeof(float));
    const size_t rms_off = bytes.size();
    bytes.resize(rms_off + rms.size() * sizeof(float));
    if (!rms.empty())
        std::memcpy(bytes.data() + rms_off, rms.data(), rms.size() * sizeof(float));
    if (!atomic_file::replace_bytes(path, bytes))
    {
        error = "Could not write cached vocal stem";
        return false;
    }
    return true;
}

bool read_vocal_stem(const std::string &path, std::vector<float> &samples_16k,
                     std::vector<float> &rms, int &hop_samples, std::string &error)
{
    samples_16k.clear();
    rms.clear();
    hop_samples = 160;
    const std::string bytes = read_all(path);
    const std::string magic = "CFSTEM1\n";
    if (bytes.size() < magic.size() + 24 ||
        bytes.compare(0, magic.size(), magic) != 0)
    {
        error = "Cached vocal stem header is invalid";
        return false;
    }
    size_t off = magic.size();
    auto get_u32 = [&]() -> uint32_t {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v |= (uint32_t)(unsigned char)bytes[off++] << (8 * i);
        return v;
    };
    auto get_u64 = [&]() -> uint64_t {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i)
            v |= (uint64_t)(unsigned char)bytes[off++] << (8 * i);
        return v;
    };
    const uint32_t rate = get_u32();
    hop_samples = (int)std::max<uint32_t>(1, get_u32());
    const uint64_t n = get_u64();
    const uint64_t nr = get_u64();
    if (rate != (uint32_t)kAlignSampleRate ||
        n > (uint64_t)50 * 60 * 60 * (uint64_t)kAlignSampleRate || nr > n + 100000)
    {
        error = "Cached vocal stem has invalid dimensions";
        return false;
    }
    const size_t need = off + (size_t)n * sizeof(float) + (size_t)nr * sizeof(float);
    if (bytes.size() != need)
    {
        error = "Cached vocal stem is truncated or corrupt";
        return false;
    }
    samples_16k.resize((size_t)n);
    if (n)
        std::memcpy(samples_16k.data(), bytes.data() + off, (size_t)n * sizeof(float));
    off += (size_t)n * sizeof(float);
    rms.resize((size_t)nr);
    if (nr)
        std::memcpy(rms.data(), bytes.data() + off, (size_t)nr * sizeof(float));
    return true;
}

bool prune_vocal_stem_cache(const std::string &cache_dir, int64_t max_bytes)
{
    std::error_code ec;
    const auto dir = std::filesystem::path(cache_dir) / "vocal_stems";
    if (!std::filesystem::is_directory(dir, ec))
        return true;
    struct Entry
    {
        std::filesystem::path path;
        uint64_t size = 0;
        int64_t mtime = 0;
    };
    std::vector<Entry> entries;
    uint64_t total = 0;
    for (const auto &it : std::filesystem::directory_iterator(dir, ec))
    {
        if (ec)
            break;
        if (!it.is_regular_file(ec))
            continue;
        if (it.path().extension() != ".stem")
            continue;
        Entry e;
        e.path = it.path();
        e.size = it.file_size(ec);
        e.mtime = (int64_t)std::chrono::duration_cast<std::chrono::seconds>(
                      it.last_write_time(ec).time_since_epoch())
                      .count();
        total += e.size;
        entries.push_back(std::move(e));
    }
    if (max_bytes <= 0 || total <= (uint64_t)max_bytes)
        return true;
    std::sort(entries.begin(), entries.end(),
              [](const Entry &a, const Entry &b) { return a.mtime < b.mtime; });
    for (const Entry &e : entries)
    {
        if (total <= (uint64_t)max_bytes)
            break;
        std::filesystem::remove(e.path, ec);
        if (!ec)
            total -= e.size;
    }
    return true;
}

std::string negative_cache_path(const std::string &cache_dir);

void clear_align_cache(const std::string &cache_dir, bool clear_stems, bool clear_alignments)
{
    std::error_code ec;
    if (clear_alignments)
        std::filesystem::remove_all(std::filesystem::path(cache_dir) / "lyrics", ec);
    if (clear_stems)
        std::filesystem::remove_all(std::filesystem::path(cache_dir) / "vocal_stems", ec);
    std::filesystem::remove_all(std::filesystem::path(cache_dir) / "tmp", ec);
    std::filesystem::remove(negative_cache_path(cache_dir), ec);
}

CacheUsage align_cache_usage(const std::string &cache_dir)
{
    CacheUsage u;
    std::error_code ec;
    auto dir_size = [&](const char *sub) -> uint64_t {
        uint64_t total = 0;
        const auto dir = std::filesystem::path(cache_dir) / sub;
        if (!std::filesystem::is_directory(dir, ec))
            return 0;
        for (const auto &it : std::filesystem::recursive_directory_iterator(dir, ec))
        {
            if (ec)
                break;
            if (it.is_regular_file(ec))
                total += it.file_size(ec);
        }
        return total;
    };
    u.alignment_bytes = dir_size("lyrics");
    u.stem_bytes = dir_size("vocal_stems");
    return u;
}

void cleanup_stale_tmp_files(const std::string &dir)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
        return;
    for (const auto &it : std::filesystem::directory_iterator(dir, ec))
    {
        if (ec)
            break;
        if (!it.is_regular_file(ec))
            continue;
        const std::string name = it.path().filename().string();
        // atomic_file temporaries and the decoded/separation scratch raw files
        // left behind if a helper process was killed mid-run.
        const bool scratch = name.rfind("mono16_", 0) == 0 ||
                             name.rfind("stereo44in_", 0) == 0 ||
                             name.rfind("stereo44stem_", 0) == 0;
        if (name.find(".tmp.") != std::string::npos || scratch)
            std::filesystem::remove(it.path(), ec);
    }
}

std::string prefer_original_path(const std::string &cache_dir)
{
    return cache_dir + "/prefer_original.json";
}

std::string negative_cache_path(const std::string &cache_dir)
{
    return cache_dir + "/negative_cache.json";
}

std::string negative_key(const std::string &audio_fp, const std::string &cache_key)
{
    return audio_fp + "|" + cache_key;
}

bool negative_cache_contains(const std::string &cache_dir,
                             const std::string &audio_fp,
                             const std::string &cache_key)
{
    if (audio_fp.empty() || cache_key.empty())
        return false;
    const std::string text = read_all(negative_cache_path(cache_dir));
    if (text.empty())
        return false;
    jsonv::Value root;
    std::string err;
    if (!jsonv::Value::parse(text, root, err) || !root.is_object())
        return false;
    const jsonv::Value &v = root.get(negative_key(audio_fp, cache_key));
    return v.is_string() && !v.as_string().empty();
}

bool negative_cache_set(const std::string &cache_dir, const std::string &audio_fp,
                        const std::string &cache_key, const std::string &error)
{
    if (cache_dir.empty() || audio_fp.empty() || cache_key.empty())
        return false;
    std::vector<std::pair<std::string, std::string>> entries;
    const std::string path = negative_cache_path(cache_dir);
    const std::string text = read_all(path);
    if (!text.empty())
    {
        jsonv::Value root;
        std::string err;
        if (jsonv::Value::parse(text, root, err) && root.is_object())
            for (const auto &m : root.members())
                if (m.second.is_string() && !m.second.as_string().empty())
                    entries.emplace_back(m.first, m.second.as_string());
    }
    const std::string key = negative_key(audio_fp, cache_key);
    bool found = false;
    for (auto &e : entries)
        if (e.first == key)
        {
            e.second = error.empty() ? "failed" : error;
            found = true;
        }
    if (!found)
        entries.emplace_back(key, error.empty() ? "failed" : error);
    // Keep the cache bounded; drop oldest entries past 512.
    if (entries.size() > 512)
        entries.erase(entries.begin(), entries.end() - 512);
    std::string json = "{";
    for (size_t i = 0; i < entries.size(); ++i)
    {
        if (i)
            json += ",";
        json += "\"" + json_escape(entries[i].first) + "\":\"" +
                json_escape(entries[i].second) + "\"";
    }
    json += "}";
    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    return atomic_file::replace_text(path, json);
}

void negative_cache_clear(const std::string &cache_dir, const std::string &audio_fp,
                          const std::string &cache_key)
{
    if (cache_dir.empty())
        return;
    const std::string path = negative_cache_path(cache_dir);
    const std::string text = read_all(path);
    if (text.empty())
        return;
    jsonv::Value root;
    std::string err;
    if (!jsonv::Value::parse(text, root, err) || !root.is_object())
        return;
    const std::string key = negative_key(audio_fp, cache_key);
    std::string json = "{";
    bool first = true;
    for (const auto &m : root.members())
    {
        if (!m.second.is_string() || m.second.as_string().empty() || m.first == key)
            continue;
        if (!first)
            json += ",";
        first = false;
        json += "\"" + json_escape(m.first) + "\":\"" +
                json_escape(m.second.as_string()) + "\"";
    }
    json += "}";
    atomic_file::replace_text(path, json);
}

void negative_cache_clear_all(const std::string &cache_dir)
{
    if (cache_dir.empty())
        return;
    std::error_code ec;
    std::filesystem::remove(negative_cache_path(cache_dir), ec);
}

bool is_prefer_original(const std::string &cache_dir, const std::string &track_id)
{
    if (track_id.empty())
        return false;
    const std::string text = read_all(prefer_original_path(cache_dir));
    if (text.empty())
        return false;
    jsonv::Value root;
    std::string err;
    if (!jsonv::Value::parse(text, root, err) || !root.is_object())
        return false;
    const jsonv::Value &v = root.get(track_id);
    return v.type() == jsonv::Value::Type::Bool && v.as_bool(false);
}

bool set_prefer_original(const std::string &cache_dir, const std::string &track_id,
                         bool value)
{
    if (cache_dir.empty() || track_id.empty())
        return false;
    std::vector<std::pair<std::string, bool>> entries;
    const std::string path = prefer_original_path(cache_dir);
    const std::string text = read_all(path);
    if (!text.empty())
    {
        jsonv::Value root;
        std::string err;
        if (jsonv::Value::parse(text, root, err) && root.is_object())
            for (const auto &m : root.members())
                if (m.second.type() == jsonv::Value::Type::Bool && m.second.as_bool(false))
                    entries.emplace_back(m.first, true);
    }
    bool found = false;
    for (auto &e : entries)
        if (e.first == track_id)
        {
            found = true;
            e.second = value;
        }
    if (!found && value)
        entries.emplace_back(track_id, true);
    std::string json = "{";
    bool first = true;
    for (const auto &e : entries)
    {
        if (!e.second)
            continue;
        if (!first)
            json += ",";
        first = false;
        json += "\"" + json_escape(e.first) + "\":true";
    }
    json += "}";
    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    return atomic_file::replace_text(path, json);
}

ModelFilesStatus detect_model_files(const std::string &models_dir)
{
    ModelFilesStatus st;
    st.models_dir = models_dir;
    std::error_code ec;
    if (!std::filesystem::is_directory(models_dir, ec))
        return st;
    std::vector<std::filesystem::path> onnx_files;
    for (const auto &it : std::filesystem::directory_iterator(models_dir, ec))
    {
        if (ec)
            break;
        if (!it.is_regular_file(ec))
            continue;
        const std::string name = it.path().filename().string();
        const std::string lower = [&]() {
            std::string s = name;
            for (char &c : s)
                c = (char)std::tolower((unsigned char)c);
            return s;
        }();
        if (it.path().extension() == ".onnx")
            onnx_files.push_back(it.path());
        if (lower == "vocab.json")
        {
            st.vocab = it.path().string();
            st.vocab_ok = true;
        }
    }
    auto lower_of = [](const std::filesystem::path &p) {
        std::string s = p.filename().string();
        for (char &c : s)
            c = (char)std::tolower((unsigned char)c);
        return s;
    };
    auto find_meta = [&](const std::string &model,
                         std::string &out_meta) -> bool {
        const std::vector<std::string> candidates = {
            model + ".json",
            std::filesystem::path(model).replace_extension(".json").string(),
            model + ".meta.json"};
        for (const std::string &c : candidates)
            if (file_exists(c))
            {
                out_meta = c;
                return true;
            }
        return false;
    };
    // First pass: identify purpose by filename so karaoke models containing
    // "mdx" are never mistaken for the Stage 1 vocal model.
    for (const auto &p : onnx_files)
    {
        const std::string lo = lower_of(p);
        if (st.karaoke_model.empty() &&
            (lo.find("kara") != std::string::npos ||
             lo.find("uvr_mdxnet_kara") != std::string::npos ||
             lo.find("lead_back") != std::string::npos))
        {
            st.karaoke_model = p.string();
            continue;
        }
        if (st.seg_model.empty() &&
            (lo.find("seg") != std::string::npos ||
             lo.find("segmentation") != std::string::npos) &&
            lo.find("embed") == std::string::npos)
        {
            st.seg_model = p.string();
            continue;
        }
        if (st.embed_model.empty() &&
            (lo.find("embed") != std::string::npos ||
             lo.find("campplus") != std::string::npos ||
             lo.find("speaker") != std::string::npos))
        {
            st.embed_model = p.string();
            continue;
        }
        if (st.align_model.empty() &&
            (lo.find("align") != std::string::npos ||
             lo.find("mms") != std::string::npos ||
             lo.find("wav2vec") != std::string::npos))
        {
            st.align_model = p.string();
            continue;
        }
        if (st.vocal_model.empty() &&
            (lo.find("vocal") != std::string::npos ||
             lo.find("mdx") != std::string::npos ||
             lo.find("separat") != std::string::npos))
        {
            st.vocal_model = p.string();
            continue;
        }
    }
    if (st.align_model.empty() && onnx_files.size() >= 2)
    {
        for (const auto &p : onnx_files)
        {
            const std::string s = p.string();
            if (s != st.vocal_model && s != st.karaoke_model &&
                s != st.seg_model && s != st.embed_model)
            {
                st.align_model = s;
                break;
            }
        }
    }
    st.vocal_ok = !st.vocal_model.empty();
    if (st.vocal_ok)
        st.vocal_meta_ok = find_meta(st.vocal_model, st.vocal_meta);
    st.karaoke_ok = !st.karaoke_model.empty();
    if (st.karaoke_ok)
        st.karaoke_meta_ok = find_meta(st.karaoke_model, st.karaoke_meta);
    st.seg_ok = !st.seg_model.empty();
    st.embed_ok = !st.embed_model.empty();
    st.align_ok = !st.align_model.empty();
    return st;
}

} // namespace align
