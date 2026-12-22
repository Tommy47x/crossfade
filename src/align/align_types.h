#pragma once

// Auto-Sync core data types shared by the standalone crossfade-align helper,
// the optional ONNX inference backend, the app worker and the unit tests.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace align
{

static constexpr int kCacheSchemaVersion = 2;
static constexpr int kAlignSampleRate = 16000;
static constexpr double kMaxAudioSeconds = 30.0 * 60.0;

struct SyllableTiming
{
    std::string text;
    double start_sec = 0.0;
    double end_sec = 0.0;
};

struct WordTiming
{
    std::string text;
    double start_sec = 0.0;
    double end_sec = 0.0;
    std::vector<SyllableTiming> syllables;
};

struct LineTiming
{
    std::string text;       // original display text (never transliterated)
    int start_ms = 0;
    int end_ms = 0;
    bool filtered = false;  // annotation/blank line: kept in output, not aligned
    std::vector<WordTiming> words;
    // Optional multi-voice metadata parsed from Enhanced LRC (v1:/v2: and
    // inline [bg:...] spans). Empty/default for backward-compatible payloads.
    std::string voice_id;
    bool is_bg = false;
    std::string bg_text;
    std::vector<WordTiming> bg_words;
};

struct AlignmentResult
{
    bool ok = false;
    bool cached = false;
    std::string error;
    std::string enhanced_lrc;
    std::vector<LineTiming> lines;
    double audio_duration_sec = 0.0;
    bool used_anchor_windows = false;
    bool used_vocal_separation = false;
    bool used_karaoke_separation = false;
    bool used_diarization = false;
    std::string source_provider;
    std::string karaoke_model_id = "none";
    std::string vocal_model_id = "none";
    std::string align_model_id = "none";
    bool diarization_enabled = false;
    std::string seg_model_id = "none";
    std::string embed_model_id = "none";
    int num_speakers = 0;
};

struct AlignOptions
{
    std::string audio_path;
    std::string lyrics_path;
    std::string out_path;
    std::string track_id;
    std::string vocal_model;
    std::string align_model;
    std::string vocab_path;
    std::string ep = "auto"; // auto | cpu | dml | cuda
    int threads = 0;
    bool no_vocal_sep = false;
    bool progress_json = false;
    bool force = false;
    bool cache_vocal_stems = true;
    std::string cache_dir;
    std::string stem_cache_dir;
    int64_t vocal_stem_cap_bytes = 700LL * 1024 * 1024;
    // Optional Stage 1b: second MDX pass on the vocal stem for lead/backing.
    std::string karaoke_model;
    bool no_karaoke_sep = false;
    // Preserved original provider for sidecar metadata.
    std::string source_provider;
    // Optional multi-voice diarization (compiled only when enabled).
    bool enable_diarization = false;
    std::string seg_model;
    std::string embed_model;
    int num_speakers = 0; // 0 = auto
    // DirectML adapter index (not part of the cache key).
    int device_id = 0;
};

struct ProgressCallback
{
    std::function<void(const std::string &stage, int percent, const std::string &message)> fn;
    void emit(const std::string &stage, int percent, const std::string &message = "") const
    {
        if (fn)
            fn(stage, percent, message);
    }
};

struct RawLyricLine
{
    std::string text;
    int start_ms = -1;
    int end_ms = -1;
    // Extended Enhanced LRC metadata; empty/default for plain LRC.
    std::string voice_id;
    std::string bg_text;
    bool bg_candidate = false; // parenthetical (backing) line candidate
};

struct PreparedToken
{
    int line_idx = 0;
    int word_idx = 0;
    size_t char_start_byte = 0; // relative to the original word text
    size_t char_end_byte = 0;
    int id = 0;
    std::string mapped;
    std::string source; // original UTF-8 character
};

struct PreparedWord
{
    int word_idx = 0;
    std::string text;
    std::vector<PreparedToken> tokens;
};

struct PreparedLine
{
    int line_idx = 0;
    bool filtered = false;
    std::string text;
    std::vector<PreparedWord> words;
    std::vector<PreparedToken> tokens; // includes delimiter tokens between words
    std::string voice_id;
    std::string bg_text;
    bool bg_candidate = false;
};

struct PreparedLyrics
{
    std::vector<PreparedLine> lines;
    bool any_tokens = false;
};

struct SyllableSpan
{
    std::string text;
    size_t start_byte = 0;
    size_t end_byte = 0;
};

struct EmissionFrame
{
    double center_sec = 0.0;
    double duration_sec = 0.02;
    std::vector<float> log_probs; // log-softmax over the model vocabulary
};

} // namespace align
