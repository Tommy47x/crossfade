#include "align_pipeline.h"
#include "align_audio.h"
#include "align_cache.h"
#include "align_ctc.h"
#ifdef CROSSFADE_ENABLE_VOICE_DIARIZATION
#include "align_diarize.h"
#endif
#include "align_onnx.h"
#include "align_profile.h"
#include "align_text.h"
#include "paths.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

namespace align
{
namespace
{

std::string read_file_text(const std::string &path, bool &ok)
{
    ok = false;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "";
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    ok = true;
    return text;
}

std::string basename_stem(const std::string &path)
{
    return std::filesystem::path(path).stem().string();
}

int count_vowels_in_utf8(const std::string &text)
{
    int vowels = 0;
    for (const Codepoint &cp : decode_utf8(text))
        if (is_latin_vowel(cp.cp) || is_cyrillic_vowel(cp.cp))
            ++vowels;
    return vowels;
}

struct CharTiming
{
    size_t start_byte = 0;
    size_t end_byte = 0;
    double start_sec = 0.0;
    double end_sec = 0.0;
};

struct FrameRow
{
    double center = 0.0;
    double duration = 0.02;
    std::vector<float> log_probs;
};

bool normalize_chunk(std::vector<float> &audio)
{
    if (audio.empty())
        return false;
    double sum = 0.0;
    for (float v : audio)
        sum += v;
    const double mean = sum / (double)audio.size();
    double var = 0.0;
    for (float v : audio)
    {
        const double d = (double)v - mean;
        var += d * d;
    }
    var /= (double)audio.size();
    const double inv = 1.0 / std::sqrt(var + 1e-7);
    for (float &v : audio)
        v = (float)(((double)v - mean) * inv);
    return true;
}

bool run_emissions_window(const std::vector<float> &audio_all, double win_start_sec,
                          double win_end_sec, CtcOnnxModel &model, int expected_vocab,
                          std::vector<FrameRow> &frames, int &work_done, int &work_total,
                          std::string &error)
{
    frames.clear();
    if (audio_all.empty())
    {
        error = "No audio samples available for alignment";
        return false;
    }
    const double sr = (double)kAlignSampleRate;
    int64_t start_sample = (int64_t)std::llround(win_start_sec * sr);
    int64_t end_sample = (int64_t)std::llround(win_end_sec * sr);
    start_sample = std::clamp<int64_t>(start_sample, 0, (int64_t)audio_all.size());
    end_sample = std::clamp<int64_t>(end_sample, 0, (int64_t)audio_all.size());
    if (end_sample <= start_sample)
    {
        error = "Alignment audio window is empty";
        return false;
    }
    // Fixed-shape DML runs one short chunk without overlap so the whole graph
    // fuses on GPU (8 s was fastest on RX550; the dynamic 25 s/20 s overlap
    // path is CPU-oriented). CPU and anchored runs keep 25 s / 5 s overlap.
    const int64_t model_fixed = model.fixed_sequence_samples();
    const double win_sec =
        model_fixed > 0 ? (double)model_fixed / (double)kAlignSampleRate : 25.0;
    const double step_sec = model_fixed > 0 ? win_sec : 20.0;
    const int64_t win_samples = (int64_t)std::llround(win_sec * kAlignSampleRate);
    const int64_t step_samples = (int64_t)std::llround(step_sec * kAlignSampleRate);
    const double overlap_trim = step_sec < win_sec ? (win_sec - step_sec) * 0.5 : 0.0;
    const int64_t total = end_sample - start_sample;
    const int chunks = (int)((total + step_samples - 1) / step_samples);
    if (work_total < 0)
        work_total = chunks;
    for (int64_t cs = start_sample; cs < end_sample; cs += step_samples)
    {
        const int64_t ce = std::min(end_sample, cs + win_samples);
        const bool first = cs == start_sample;
        const bool last = ce >= end_sample;
        std::vector<float> chunk(audio_all.begin() + (ptrdiff_t)cs,
                                 audio_all.begin() + (ptrdiff_t)ce);
        if (!normalize_chunk(chunk))
        {
            error = "Audio chunk is empty";
            return false;
        }
        const size_t fixed_len = model_fixed > 0 ? (size_t)model_fixed : chunk.size();
        const bool padded_fixed = model_fixed > 0 && chunk.size() < fixed_len;
        const double model_input_dur =
            padded_fixed ? (double)fixed_len / (double)kAlignSampleRate : 0.0;
        if (padded_fixed)
            chunk.resize(fixed_len, 0.0f);
        std::vector<float> logits;
        int model_frames = 0;
        int model_vocab = 0;
        if (!model.infer(chunk, logits, model_frames, model_vocab, error))
            return false;
        if (model_frames <= 0 || model_vocab <= 0 ||
            logits.size() < (size_t)model_frames * (size_t)model_vocab)
        {
            error = "CTC model returned an empty or malformed output";
            return false;
        }
        if (expected_vocab > 0 && model_vocab != expected_vocab)
        {
            error = "CTC model vocabulary size (" + std::to_string(model_vocab) +
                    ") does not match vocab.json (" + std::to_string(expected_vocab) + ")";
            return false;
        }
        const double chunk_start = (double)cs / sr;
        const double chunk_end = (double)ce / sr;
        const double chunk_dur = chunk_end - chunk_start;
        // Dynamic frame duration; never assume a fixed 20 ms stride. With a
        // fixed-shape DML input the padded length defines the frame grid while
        // keep ranges still clip to the real audio end.
        const double frame_grid_dur = padded_fixed ? model_input_dur : chunk_dur;
        const double frame_dur = frame_grid_dur / (double)model_frames;
        if (!(frame_dur > 0.0) || !std::isfinite(frame_dur))
        {
            error = "CTC model produced an invalid frame duration";
            return false;
        }
        const double keep_lo = first ? chunk_start : chunk_start + overlap_trim;
        const double keep_hi = last ? chunk_end : chunk_end - overlap_trim;
        bool kept_any = false;
        for (int f = 0; f < model_frames; ++f)
        {
            const double center = chunk_start + ((double)f + 0.5) * frame_dur;
            const bool keep = (center >= keep_lo && center < keep_hi) ||
                              (last && center >= keep_lo && center <= chunk_end);
            if (!keep)
                continue;
            std::vector<float> lp(logits.begin() + (ptrdiff_t)((size_t)f * (size_t)model_vocab),
                                  logits.begin() + (ptrdiff_t)((size_t)(f + 1) * (size_t)model_vocab));
            for (float v : lp)
                if (!std::isfinite(v))
                {
                    error = "CTC model returned NaN or infinite logits";
                    return false;
                }
            log_softmax_inplace(lp);
            FrameRow row;
            row.center = center;
            row.duration = frame_dur;
            row.log_probs = std::move(lp);
            frames.push_back(std::move(row));
            kept_any = true;
        }
        if (!kept_any && last)
        {
            // Very short trailing chunk; keep all its frames.
            for (int f = 0; f < model_frames; ++f)
            {
                const double center = chunk_start + ((double)f + 0.5) * frame_dur;
                std::vector<float> lp(logits.begin() + (ptrdiff_t)((size_t)f * (size_t)model_vocab),
                                      logits.begin() + (ptrdiff_t)((size_t)(f + 1) * (size_t)model_vocab));
                for (float v : lp)
                    if (!std::isfinite(v))
                    {
                        error = "CTC model returned NaN or infinite logits";
                        return false;
                    }
                log_softmax_inplace(lp);
                FrameRow row;
                row.center = center;
                row.duration = frame_dur;
                row.log_probs = std::move(lp);
                frames.push_back(std::move(row));
            }
        }
        ++work_done;
    }
    if (frames.empty())
    {
        error = "CTC alignment produced no frames";
        return false;
    }
    return true;
}

bool align_frames(const std::vector<FrameRow> &frames, const std::vector<int> &target_ids,
                  int blank_id, int star_id, std::vector<double> &starts,
                  std::vector<double> &ends, std::string &error)
{
    if (frames.empty())
    {
        error = "No CTC frames to align";
        return false;
    }
    std::vector<std::vector<float>> log_probs;
    std::vector<double> centers;
    log_probs.reserve(frames.size());
    centers.reserve(frames.size());
    double dur_sum = 0.0;
    for (const FrameRow &f : frames)
    {
        log_probs.push_back(f.log_probs);
        centers.push_back(f.center);
        dur_sum += f.duration;
    }
    const double avg_dur = dur_sum / (double)frames.size();
    return ctc_forced_align(log_probs, centers, avg_dur, target_ids, blank_id, star_id,
                            starts, ends, error);
}

void fill_missing_syllables(WordTiming &word, double word_start, double word_end)
{
    if (word.syllables.empty())
        return;
    std::vector<int> weights(word.syllables.size(), 1);
    int total_weight = 0;
    for (size_t i = 0; i < word.syllables.size(); ++i)
    {
        const int v = count_vowels_in_utf8(word.syllables[i].text);
        weights[i] = std::max(1, v);
        total_weight += weights[i];
    }
    const double span = std::max(0.001, word_end - word_start);
    double cursor = word_start;
    for (size_t i = 0; i < word.syllables.size(); ++i)
    {
        SyllableTiming &s = word.syllables[i];
        const double share = span * (double)weights[i] / (double)std::max(1, total_weight);
        const bool degenerate = !(s.end_sec > s.start_sec + 1e-4);
        if (degenerate || s.start_sec < word_start - 0.02 || s.end_sec > word_end + 0.02)
        {
            s.start_sec = cursor;
            s.end_sec = cursor + share;
        }
        cursor += share;
    }
    normalize_syllable_spans(word.syllables, word_start, word_end);
}

void clamp_word_to_energy(WordTiming &word, const std::vector<float> &rms,
                          double hop_sec, float threshold, double pad_sec)
{
    if (rms.empty() || threshold <= 0.0f)
        return;
    auto frame_index = [&](double t) -> int {
        if (hop_sec <= 0.0)
            return -1;
        const int idx = (int)std::floor(t / hop_sec + 1e-6);
        return std::clamp(idx, 0, (int)rms.size() - 1);
    };
    const double orig_start = word.start_sec;
    const double orig_end = word.end_sec;
    if (orig_end <= orig_start)
        return;
    const int i0 = frame_index(orig_start);
    const int i1 = std::max(i0, frame_index(orig_end - 1e-4));
    int first_active = -1;
    for (int i = i0; i <= i1; ++i)
        if (rms[(size_t)i] >= threshold)
        {
            first_active = i;
            break;
        }
    int last_active = -1;
    for (int i = i1; i >= i0; --i)
        if (rms[(size_t)i] >= threshold)
        {
            last_active = i;
            break;
        }
    if (first_active >= 0)
    {
        const double active_start = first_active * hop_sec;
        if (active_start - orig_start > 0.20)
            word.start_sec = std::max(orig_start, active_start - pad_sec);
    }
    if (last_active >= 0)
    {
        const double active_end = (last_active + 1) * hop_sec;
        if (orig_end - active_end > 0.20)
            word.end_sec = std::min(orig_end, active_end + pad_sec);
    }
    if (word.end_sec <= word.start_sec)
    {
        word.start_sec = orig_start;
        word.end_sec = orig_end;
    }
}

void apply_energy_and_syllables(LineTiming &line, const std::vector<float> &rms,
                                double hop_sec, float threshold, double duration)
{
    double prev_end = 0.0;
    for (WordTiming &word : line.words)
    {
        word.start_sec = std::clamp(word.start_sec, 0.0, duration);
        word.end_sec = std::clamp(word.end_sec, 0.0, duration);
        if (word.end_sec <= word.start_sec)
            word.end_sec = std::min(duration, word.start_sec + 0.05);
        if (word.start_sec < prev_end)
            word.start_sec = std::min(prev_end, std::max(0.0, word.end_sec - 0.01));
        clamp_word_to_energy(word, rms, hop_sec, threshold, 0.05);
        if (word.end_sec <= word.start_sec)
            word.end_sec = word.start_sec + 0.01;
        // Re-derive syllable fallbacks inside the clamped word span.
        if (!word.syllables.empty())
        {
            for (SyllableTiming &s : word.syllables)
            {
                if (s.start_sec < word.start_sec - 0.03 || s.end_sec > word.end_sec + 0.03)
                {
                    s.start_sec = 0.0;
                    s.end_sec = 0.0;
                }
            }
            fill_missing_syllables(word, word.start_sec, word.end_sec);
            // Clamp syllable starts/ends back to the word bounds.
            normalize_syllable_spans(word.syllables, word.start_sec, word.end_sec);
        }
        prev_end = word.end_sec;
    }
    if (!line.words.empty())
    {
        line.start_ms = (int)std::lround(line.words.front().start_sec * 1000.0);
        line.end_ms = (int)std::lround(line.words.back().end_sec * 1000.0);
        if (line.end_ms < line.start_ms)
            line.end_ms = line.start_ms;
    }
}

bool choose_stem(const AlignOptions &opt, const std::string &cache_dir,
                 const std::string &audio_path, bool &use_vocal_sep,
                 std::string &vocal_model, MdxMeta &mdx_meta,
                 std::vector<float> &samples, std::vector<float> &rms, int &hop_samples,
                 const ProgressCallback &progress, std::string &error)
{
    use_vocal_sep = !opt.no_vocal_sep && !opt.vocal_model.empty();
    vocal_model = opt.vocal_model;
    std::string vocal_model_id = "none";
    if (use_vocal_sep)
    {
        if (!load_mdx_meta(vocal_model, mdx_meta, error))
            return false;
        vocal_model_id = model_id(vocal_model);
    }
    const std::string audio_fp = audio_fingerprint(audio_path);
    // Stage 1's vocal stem cache key keeps karaoke as "none" so toggling the
    // optional second pass never invalidates the reusable first stage.
    const std::string stem_key =
        make_stem_cache_key(audio_fp, vocal_model_id, "none", kCacheSchemaVersion);
    const std::string stem_path = vocal_stem_path(cache_dir, stem_key);
    if (opt.cache_vocal_stems)
    {
        std::string stem_err;
        if (read_vocal_stem(stem_path, samples, rms, hop_samples, stem_err) &&
            !samples.empty())
        {
            return true;
        }
    }
    if (use_vocal_sep)
    {
        const std::string tmp_dir = cache_dir + "/tmp";
        ProfileScope stage1_total("stage1_total");
        if (!separate_vocals_to_16k_mono(
                audio_path, vocal_model, mdx_meta, opt.ep, opt.threads, tmp_dir,
                samples,
                [&](int pct) {
                    progress.emit("Separating vocals", std::clamp(pct * 55 / 100, 0, 55),
                                  "Separating vocals");
                },
                error, opt.device_id, "stage1"))
            return false;
        progress.emit("Separating vocals", 55, "Separating vocals");
    }
    else
    {
        ProfileScope decode_scope("decode");
        progress.emit("Loading audio", 10, "Loading audio");
        if (!decode_mono_16k(audio_path, samples, error))
            return false;
        progress.emit("Loading audio", 55, "Loading audio");
    }
    hop_samples = kAlignSampleRate / 100; // 10 ms
    compute_rms_envelope(samples, hop_samples, rms);
    if (opt.cache_vocal_stems && !samples.empty())
    {
        std::string stem_err;
        if (write_vocal_stem(stem_path, samples, rms, hop_samples, stem_err))
            prune_vocal_stem_cache(cache_dir, opt.vocal_stem_cap_bytes);
    }
    return true;
}

bool align_all_lines(const std::vector<RawLyricLine> &raw_lines,
                     const PreparedLyrics &prepared, const Vocab &vocab,
                     const std::vector<float> &samples, const std::vector<float> &rms,
                     int hop_samples, bool use_anchors, CtcOnnxModel &model,
                     double duration, const ProgressCallback &progress,
                     std::vector<LineTiming> &line_timings, std::string &error)
{
    const size_t nlines = raw_lines.size();
    typedef std::vector<CharTiming> WordCharTimes;
    std::vector<std::vector<WordCharTimes>> char_times(
        nlines, std::vector<WordCharTimes>(0));
    for (size_t li = 0; li < nlines; ++li)
    {
        const PreparedLine &pl = prepared.lines[li];
        std::vector<WordCharTimes> words(pl.words.size());
        for (const PreparedWord &pw : pl.words)
        {
            if (pw.word_idx >= (int)words.size())
                continue;
        }
        char_times[li] = std::move(words);
    }

    int work_done = 0;
    int work_total = -1;
    std::vector<float> chroma_dummy;
    (void)chroma_dummy;
    if (use_anchors)
    {
        // Align each anchored line inside a padded window around its LRC span.
        work_total = (int)nlines;
        for (size_t li = 0; li < nlines; ++li)
        {
            const PreparedLine &pl = prepared.lines[li];
            if (pl.filtered || pl.tokens.empty())
            {
                ++work_done;
                continue;
            }
            const RawLyricLine &rl = raw_lines[li];
            double line_start = rl.start_ms / 1000.0;
            double line_end = rl.end_ms > rl.start_ms ? rl.end_ms / 1000.0
                                                       : line_start + 4.0;
            double win_start = std::max(0.0, line_start - 1.5);
            double win_end = std::min(duration, line_end + 1.5);
            // Keep the padded window from swallowing a neighbouring line.
            double prev_end = 0.0;
            for (size_t pj = li; pj-- > 0;)
            {
                if (prepared.lines[pj].filtered || prepared.lines[pj].tokens.empty())
                    continue;
                if (raw_lines[pj].start_ms >= 0)
                    prev_end = raw_lines[pj].end_ms > raw_lines[pj].start_ms
                                   ? raw_lines[pj].end_ms / 1000.0
                                   : raw_lines[pj].start_ms / 1000.0 + 4.0;
                break;
            }
            double next_start = duration;
            for (size_t nj = li + 1; nj < nlines; ++nj)
            {
                if (prepared.lines[nj].filtered || prepared.lines[nj].tokens.empty())
                    continue;
                if (raw_lines[nj].start_ms >= 0)
                    next_start = raw_lines[nj].start_ms / 1000.0;
                break;
            }
            if (prev_end > 0.0 && prev_end <= line_start)
                win_start = std::max(win_start, std::min(line_start, prev_end - 0.05));
            if (prev_end > 0.0)
                win_start = std::max(win_start, prev_end - 0.05);
            if (next_start > line_start)
                win_end = std::min(win_end, std::max(line_end + 0.05, next_start + 0.15));
            // Keep padded windows strictly non-decreasing: a broken/short
            // neighbouring anchor must never let this line align before the
            // previous line's end or collapse its own window.
            if (line_start < prev_end)
                line_start = prev_end;
            if (line_end < line_start)
                line_end = line_start;
            win_start = std::clamp(win_start, 0.0, std::max(0.0, duration - 0.05));
            win_end = std::clamp(win_end, win_start + 0.05, duration);
            if (win_end <= win_start)
                win_end = std::min(duration, win_start + 0.05);
            std::vector<FrameRow> frames;
            int local_done = 0;
            int local_total = 0;
            if (!run_emissions_window(samples, win_start, win_end, model,
                                      vocab.size, frames, local_done, local_total, error))
                return false;
            std::vector<int> target_ids;
            std::vector<const PreparedToken *> sources;
            for (const PreparedToken &t : pl.tokens)
            {
                target_ids.push_back(t.id);
                sources.push_back(&t);
            }
            std::vector<double> starts, ends;
            if (!align_frames(frames, target_ids, vocab.blank_id, vocab.star_id,
                              starts, ends, error))
            {
                error = "Line " + std::to_string(li + 1) + ": " + error;
                return false;
            }
            for (size_t k = 0; k < sources.size() && k < starts.size(); ++k)
            {
                const PreparedToken &src = *sources[k];
                if (src.line_idx < 0 || src.word_idx < 0)
                    continue;
                if (src.line_idx < 0 || (size_t)src.line_idx >= char_times.size())
                    continue;
                auto &words = char_times[(size_t)src.line_idx];
                if ((size_t)src.word_idx >= words.size())
                    continue;
                words[(size_t)src.word_idx].push_back(
                    {src.char_start_byte, src.char_end_byte, starts[k], ends[k]});
            }
            ++work_done;
            progress.emit("Aligning lyrics",
                          std::clamp(55 + (int)(45.0 * work_done / std::max(1, work_total)),
                                     55, 99),
                          "Aligning lyrics");
        }
    }
    else
    {
        // Full-song alignment: one target stream with delimiter tokens between
        // words and between lines.
        std::vector<int> target_ids;
        std::vector<PreparedToken> sources;
        for (size_t li = 0; li < nlines; ++li)
        {
            const PreparedLine &pl = prepared.lines[li];
            if (pl.filtered || pl.tokens.empty())
                continue;
            if (!sources.empty() && vocab.delimiter_id >= 0)
            {
                PreparedToken delim;
                delim.line_idx = -1;
                delim.word_idx = -1;
                delim.id = vocab.delimiter_id;
                delim.mapped = "|";
                sources.push_back(delim);
                target_ids.push_back(vocab.delimiter_id);
            }
            for (const PreparedToken &t : pl.tokens)
            {
                sources.push_back(t);
                target_ids.push_back(t.id);
            }
        }
        if (target_ids.empty())
        {
            error = "No alignable lyric text found";
            return false;
        }
        std::vector<FrameRow> frames;
        int local_done = 0;
        int local_total = 0;
        progress.emit("Aligning lyrics", 56, "Aligning lyrics");
        if (!run_emissions_window(samples, 0.0, duration, model, vocab.size, frames,
                                  local_done, local_total, error))
            return false;
        std::vector<double> starts, ends;
        if (!align_frames(frames, target_ids, vocab.blank_id, vocab.star_id,
                          starts, ends, error))
            return false;
        for (size_t k = 0; k < sources.size() && k < starts.size(); ++k)
        {
            const PreparedToken &src = sources[k];
            if (src.line_idx < 0 || src.word_idx < 0)
                continue;
            if ((size_t)src.line_idx >= char_times.size())
                continue;
            auto &words = char_times[(size_t)src.line_idx];
            if ((size_t)src.word_idx >= words.size())
                continue;
            words[(size_t)src.word_idx].push_back(
                {src.char_start_byte, src.char_end_byte, starts[k], ends[k]});
        }
        progress.emit("Aligning lyrics", 96, "Aligning lyrics");
    }

    // Build the public LineTiming / WordTiming / SyllableTiming structure.
    line_timings.assign(nlines, LineTiming{});
    for (size_t li = 0; li < nlines; ++li)
    {
        const RawLyricLine &rl = raw_lines[li];
        const PreparedLine &pl = prepared.lines[li];
        LineTiming &lt = line_timings[li];
        lt.text = rl.text;
        lt.filtered = pl.filtered || pl.tokens.empty();
        lt.start_ms = rl.start_ms >= 0 ? rl.start_ms : 0;
        lt.end_ms = rl.end_ms > 0 ? rl.end_ms : lt.start_ms;
        if (lt.filtered)
            continue;

        // Determine line-level fallback bounds for words without tokens.
        double anchor_start = rl.start_ms >= 0 ? rl.start_ms / 1000.0 : -1.0;
        double anchor_end = rl.end_ms > rl.start_ms ? rl.end_ms / 1000.0 : -1.0;
        if (anchor_start < 0.0)
        {
            // Use neighboring timed lines if available.
            for (size_t pj = li; pj-- > 0;)
                if (line_timings[pj].end_ms > 0)
                {
                    anchor_start = line_timings[pj].end_ms / 1000.0;
                    break;
                }
            if (anchor_start < 0.0)
                anchor_start = 0.0;
        }
        if (anchor_end <= anchor_start)
            anchor_end = anchor_start + std::max(0.5, 0.03 * (double)std::max<size_t>(1, pl.words.size()));

        double prev_word_end = anchor_start;
        std::vector<int> valid_words;
        for (size_t wi = 0; wi < pl.words.size(); ++wi)
        {
            const PreparedWord &pw = pl.words[wi];
            WordTiming wt;
            wt.text = pw.text;
            double ws = 1e9, we = -1e9;
            bool have_time = false;
            const auto &times = (li < char_times.size() && wi < char_times[li].size())
                                    ? char_times[li][wi]
                                    : WordCharTimes{};
            for (const CharTiming &ct : times)
            {
                ws = std::min(ws, ct.start_sec);
                we = std::max(we, ct.end_sec);
                have_time = true;
            }
            if (!have_time || !(we > ws))
            {
                wt.start_sec = 0.0;
                wt.end_sec = 0.0;
            }
            else
            {
                wt.start_sec = ws;
                wt.end_sec = we;
                valid_words.push_back((int)wi);
            }
            const std::vector<SyllableSpan> spans = split_word_syllables(pw.text);
            for (const SyllableSpan &sp : spans)
            {
                SyllableTiming st;
                st.text = sp.text;
                double ss = 1e9, se = -1e9;
                bool have_syl = false;
                for (const CharTiming &ct : times)
                {
                    if (ct.end_byte <= sp.start_byte || ct.start_byte >= sp.end_byte)
                        continue;
                    ss = std::min(ss, ct.start_sec);
                    se = std::max(se, ct.end_sec);
                    have_syl = true;
                }
                if (have_syl && se > ss + 1e-4)
                {
                    st.start_sec = ss;
                    st.end_sec = se;
                }
                else
                {
                    st.start_sec = 0.0;
                    st.end_sec = 0.0;
                }
                wt.syllables.push_back(std::move(st));
            }
            lt.words.push_back(std::move(wt));
        }

        // Fill any words that had no mapped characters using a vowel-weighted
        // share of the line's available span.
        double line_last_valid_end = -1.0;
        for (const WordTiming &w : lt.words)
            if (w.end_sec > w.start_sec)
                line_last_valid_end = std::max(line_last_valid_end, w.end_sec);
        if (line_last_valid_end < 0.0)
            line_last_valid_end = anchor_end;
        bool in_missing_run = false;
        for (size_t wi = 0; wi < lt.words.size(); ++wi)
        {
            WordTiming &w = lt.words[wi];
            if (w.end_sec > w.start_sec)
            {
                prev_word_end = w.end_sec;
                in_missing_run = false;
                continue;
            }
            // Find next timed word so the fallback run is bounded.
            double run_start = in_missing_run ? prev_word_end : prev_word_end;
            double run_end = line_last_valid_end;
            for (size_t nj = wi; nj < lt.words.size(); ++nj)
                if (lt.words[nj].end_sec > lt.words[nj].start_sec)
                {
                    run_end = lt.words[nj].start_sec;
                    break;
                }
            if (run_end <= run_start + 1e-3)
            {
                run_start = anchor_start;
                run_end = std::max(anchor_end, run_start + 0.05 * (double)lt.words.size());
            }
            // Collect the contiguous missing run's weight.
            size_t run_end_idx = wi;
            int total_weight = 0;
            while (run_end_idx < lt.words.size() &&
                   !(lt.words[run_end_idx].end_sec > lt.words[run_end_idx].start_sec))
            {
                const int vw = std::max(1, count_vowels_in_utf8(lt.words[run_end_idx].text));
                total_weight += vw;
                ++run_end_idx;
            }
            double cursor = run_start;
            const double run_span = std::max(0.001, run_end - run_start);
            for (size_t k = wi; k < run_end_idx; ++k)
            {
                const int vw = std::max(1, count_vowels_in_utf8(lt.words[k].text));
                const double share = run_span * (double)vw / (double)std::max(1, total_weight);
                lt.words[k].start_sec = cursor;
                lt.words[k].end_sec = cursor + share;
                cursor += share;
            }
            wi = run_end_idx - 1;
            prev_word_end = cursor;
            in_missing_run = true;
        }

        // Vocal-energy clamping and syllable normalization.
        float peak = 0.0f;
        for (float v : rms)
            peak = std::max(peak, v);
        const float threshold = peak > 1e-5f ? std::max(0.002f, peak * 0.035f) : 0.0f;
        const double hop_sec = hop_samples > 0 ? (double)hop_samples / (double)kAlignSampleRate
                                               : 0.01;
        apply_energy_and_syllables(lt, rms, hop_sec, threshold, duration);
        for (WordTiming &w : lt.words)
            if (w.syllables.empty())
                fill_missing_syllables(w, w.start_sec, w.end_sec);
    }

    // Fill gaps for filtered / annotation rows so the Enhanced LRC preserves
    // every original display line with a sane timestamp.
    for (size_t li = 0; li < nlines; ++li)
    {
        LineTiming &lt = line_timings[li];
        if (!lt.filtered && !lt.words.empty())
            continue;
        if (raw_lines[li].start_ms >= 0)
        {
            lt.start_ms = raw_lines[li].start_ms;
            lt.end_ms = raw_lines[li].end_ms > raw_lines[li].start_ms
                            ? raw_lines[li].end_ms
                            : lt.start_ms + 1000;
            continue;
        }
        int prev_end = 0;
        for (size_t pj = li; pj-- > 0;)
            if (line_timings[pj].end_ms > 0)
            {
                prev_end = line_timings[pj].end_ms;
                break;
            }
        int next_start = -1;
        for (size_t nj = li + 1; nj < nlines; ++nj)
            if (line_timings[nj].start_ms > 0 && !line_timings[nj].filtered)
            {
                next_start = line_timings[nj].start_ms;
                break;
            }
        int start = prev_end;
        if (start <= 0 && next_start > 0)
            start = std::max(0, next_start - 1000);
        int end = next_start > start ? next_start : start + 1000;
        if (end > (int)std::lround(duration * 1000.0) && duration > 0.0)
            end = std::max(start, (int)std::lround(duration * 1000.0));
        lt.start_ms = start;
        lt.end_ms = end;
    }
    return true;
}

float mean_rms_over(const std::vector<float> &rms, double hop_sec,
                    int start_ms, int end_ms)
{
    if (rms.empty() || hop_sec <= 0.0 || end_ms <= start_ms)
        return 0.0f;
    int i0 = (int)std::floor((start_ms / 1000.0) / hop_sec);
    int i1 = (int)std::floor((end_ms / 1000.0) / hop_sec);
    i0 = std::clamp(i0, 0, (int)rms.size() - 1);
    i1 = std::clamp(i1, i0, (int)rms.size() - 1);
    double sum = 0.0;
    for (int i = i0; i <= i1; ++i)
        sum += rms[(size_t)i];
    return (float)(sum / (double)(i1 - i0 + 1));
}

bool backing_substantially_exceeds(const std::vector<float> &lead_rms,
                                   const std::vector<float> &backing_rms,
                                   double hop_sec, int start_ms, int end_ms)
{
    if (lead_rms.empty() || backing_rms.empty())
        return false;
    const float lead = mean_rms_over(lead_rms, hop_sec, start_ms, end_ms);
    const float back = mean_rms_over(backing_rms, hop_sec, start_ms, end_ms);
    // Conservative: backing must clearly dominate lead, not just be similar.
    return back > 0.004f && back > lead * 1.35f;
}

bool align_backing_parts(const std::vector<RawLyricLine> &raw_lines,
                         const Vocab &vocab,
                         const std::vector<float> &backing_samples,
                         const std::vector<float> &backing_rms,
                         const std::vector<float> &lead_rms, int hop_samples,
                         bool use_anchors, CtcOnnxModel &model, double duration,
                         const ProgressCallback &progress,
                         std::vector<LineTiming> &line_timings, std::string &error)
{
    if (backing_samples.empty())
        return true;
    std::vector<RawLyricLine> bg_raw;
    std::vector<size_t> origin;
    for (size_t i = 0; i < raw_lines.size(); ++i)
    {
        if (raw_lines[i].bg_text.empty())
            continue;
        RawLyricLine br;
        br.text = raw_lines[i].bg_text;
        br.start_ms = raw_lines[i].start_ms;
        br.end_ms = raw_lines[i].end_ms;
        bg_raw.push_back(std::move(br));
        origin.push_back(i);
    }
    if (bg_raw.empty())
        return true;
    PreparedLyrics bg_prep = prepare_lyrics(bg_raw, vocab);
    if (!bg_prep.any_tokens)
    {
        for (size_t j = 0; j < bg_raw.size(); ++j)
            line_timings[origin[j]].bg_text = bg_raw[j].text;
        return true;
    }
    bool bg_anchors = use_anchors;
    if (bg_anchors)
    {
        for (const RawLyricLine &rl : bg_raw)
            if (rl.start_ms < 0 || rl.end_ms <= rl.start_ms ||
                rl.start_ms >= (int)(duration * 1000.0))
            {
                bg_anchors = false;
                break;
            }
    }
    std::vector<LineTiming> bg_timings;
    if (!align_all_lines(bg_raw, bg_prep, vocab, backing_samples, backing_rms,
                         hop_samples, bg_anchors, model, duration, progress,
                         bg_timings, error))
        return false;
    const double hop_sec = hop_samples > 0 ? (double)hop_samples / (double)kAlignSampleRate : 0.01;
    for (size_t j = 0; j < origin.size() && j < bg_timings.size(); ++j)
    {
        const size_t li = origin[j];
        LineTiming &lt = line_timings[li];
        const RawLyricLine &rl = raw_lines[li];
        lt.bg_text = bg_raw[j].text;
        lt.bg_words = bg_timings[j].words;
        if (rl.bg_candidate)
        {
            // Parenthetical backing lines are aligned against the backing stem.
            if (!bg_timings[j].words.empty())
            {
                lt.words = bg_timings[j].words;
                const int ws = (int)std::lround(lt.words.front().start_sec * 1000.0);
                const int we = (int)std::lround(lt.words.back().end_sec * 1000.0);
                if (ws > 0)
                    lt.start_ms = ws;
                if (we >= lt.start_ms)
                    lt.end_ms = we;
            }
            lt.filtered = false;
            const int span_start = lt.start_ms;
            const int span_end = std::max(span_start, lt.end_ms);
            lt.is_bg = backing_substantially_exceeds(lead_rms, backing_rms, hop_sec,
                                                     span_start, span_end);
        }
        else if (lt.words.empty())
        {
            // Standalone [bg:...] line with no lead words.
            lt.filtered = false;
            lt.is_bg = true;
            if (!lt.bg_words.empty())
            {
                lt.words = lt.bg_words;
                const int ws = (int)std::lround(lt.words.front().start_sec * 1000.0);
                const int we = (int)std::lround(lt.words.back().end_sec * 1000.0);
                if (ws > 0)
                    lt.start_ms = ws;
                if (we >= lt.start_ms)
                    lt.end_ms = we;
            }
            if (lt.text.empty())
                lt.text = lt.bg_text;
        }
    }
    return true;
}

} // namespace

bool run_alignment(const AlignOptions &options, const ProgressCallback &progress,
                   AlignmentResult &out)
{
    ProfileScope total_scope("total");
    out = AlignmentResult{};
    const std::string cache_dir = options.cache_dir.empty() ? default_align_cache_dir()
                                                            : options.cache_dir;
    std::string audio_path = options.audio_path;
    std::string lyrics_path = options.lyrics_path;
    if (audio_path.empty() || lyrics_path.empty())
    {
        out.error = "Missing audio or lyrics path";
        return false;
    }
    std::string error;
    double probe_duration = 0.0;
    if (!probe_audio_duration(audio_path, probe_duration, error))
    {
        out.error = error;
        return false;
    }
    if (probe_duration > kMaxAudioSeconds)
    {
        out.error = "Audio is too long for local auto-sync (max 30 minutes). "
                    "Use a shorter excerpt to avoid excessive memory/CPU use.";
        return false;
    }
    // Resolve model paths, falling back to the user-accessible models folder.
    std::string align_model = options.align_model;
    std::string vocab_path = options.vocab_path;
    std::string vocal_model = options.vocal_model;
    std::string karaoke_model = options.karaoke_model;
    std::string seg_model = options.seg_model;
    std::string embed_model = options.embed_model;
    std::string models_dir = default_models_dir();
    ModelFilesStatus mfs = detect_model_files(models_dir);
    if (align_model.empty())
        align_model = mfs.align_model;
    if (vocab_path.empty())
        vocab_path = mfs.vocab;
    if (vocal_model.empty() && !options.no_vocal_sep)
    {
        if (mfs.vocal_ok && mfs.vocal_meta_ok)
            vocal_model = mfs.vocal_model;
    }
    if (karaoke_model.empty() && !options.no_karaoke_sep)
    {
        if (mfs.karaoke_ok && mfs.karaoke_meta_ok)
            karaoke_model = mfs.karaoke_model;
    }
    if (seg_model.empty() && mfs.seg_ok)
        seg_model = mfs.seg_model;
    if (embed_model.empty() && mfs.embed_ok)
        embed_model = mfs.embed_model;
    if (align_model.empty())
    {
        out.error = "No CTC aligner ONNX model configured. Put one in " + models_dir +
                    " or pass --align-model.";
        return false;
    }
    if (vocab_path.empty())
    {
        out.error = "No vocab.json configured. Put it in " + models_dir +
                    " or pass --vocab.";
        return false;
    }
    bool lyrics_ok = false;
    const std::string lyrics_text = read_file_text(lyrics_path, lyrics_ok);
    if (!lyrics_ok)
    {
        out.error = "Could not read lyrics file: " + lyrics_path;
        return false;
    }
    bool had_anchors = false;
    std::vector<RawLyricLine> raw_lines = parse_lyrics_text(lyrics_text, had_anchors);
    if (raw_lines.empty())
    {
        out.error = "Lyrics file contains no lines";
        return false;
    }
    bool effective_anchors = had_anchors;
    if (effective_anchors)
    {
        for (const RawLyricLine &rl : raw_lines)
        {
            if (is_filtered_annotation_line(rl.text))
                continue;
            if (rl.start_ms < 0 || rl.start_ms >= (int)(probe_duration * 1000.0) ||
                rl.end_ms <= rl.start_ms)
            {
                effective_anchors = false;
                break;
            }
        }
    }
    bool use_vocal_sep = !options.no_vocal_sep && !vocal_model.empty();
    const bool use_karaoke_sep = use_vocal_sep && !options.no_karaoke_sep &&
                                 !karaoke_model.empty();
    const std::string audio_fp = audio_fingerprint(audio_path);
    const std::string vocal_model_id = use_vocal_sep ? model_id(vocal_model) : "none";
    const std::string karaoke_model_id = use_karaoke_sep ? model_id(karaoke_model) : "none";
    const std::string align_model_id = model_id(align_model);
    bool use_diarization = false;
#ifdef CROSSFADE_ENABLE_VOICE_DIARIZATION
    use_diarization = options.enable_diarization && diarization_enabled_in_build();
#else
    (void)seg_model;
    (void)embed_model;
#endif
    const std::string seg_model_id =
        use_diarization && !seg_model.empty() ? model_id(seg_model) : "none";
    const std::string embed_model_id =
        use_diarization && !embed_model.empty() ? model_id(embed_model) : "none";
    bool vocab_ok = false;
    const std::string vocab_text = read_file_text(vocab_path, vocab_ok);
    if (!vocab_ok)
    {
        out.error = "Could not read vocab file: " + vocab_path;
        return false;
    }
    const std::string vocab_hash = hash_hex(vocab_text);
    const std::string track_id = options.track_id.empty() ? basename_stem(audio_path)
                                                          : options.track_id;
    CacheKeyInput cki;
    cki.track_id = track_id;
    cki.audio_fingerprint = audio_fp;
    cki.lyrics_text = lyrics_text;
    // Match the app worker's key: anchor_aware reflects whether the input
    // carries line timestamps, even if they are too broken to use later.
    cki.anchor_aware = had_anchors;
    cki.no_vocal_sep = !use_vocal_sep;
    cki.vocal_model_id = vocal_model_id;
    cki.karaoke_model_id = karaoke_model_id;
    cki.align_model_id = align_model_id;
    cki.vocab_hash = vocab_hash;
    cki.diarization_enabled = use_diarization;
    cki.seg_model_id = seg_model_id;
    cki.embed_model_id = embed_model_id;
    cki.num_speakers = std::max(0, options.num_speakers);
    cki.schema_version = kCacheSchemaVersion;
    const std::string cache_key = make_cache_key(cki);
    std::string out_path = options.out_path;
    if (out_path.empty())
        out_path = alignment_cache_path(cache_dir, cache_key);

    // Cache hit: no model load, no ffmpeg, no vocal separation.
    if (!options.force)
    {
        AlignmentResult cached;
        std::string cache_err;
        if (load_alignment_result(out_path, cache_key, cached, cache_err))
        {
            cached.cached = true;
            cached.ok = true;
            out = std::move(cached);
            progress.emit("Cached", 100, "Cached");
            return true;
        }
        cleanup_stale_tmp_files(cache_dir + "/lyrics");
        cleanup_stale_tmp_files(cache_dir + "/tmp");
    }

    Vocab vocab;
    if (!parse_vocab_json(vocab_text, vocab, error))
    {
        out.error = error;
        return false;
    }
    PreparedLyrics prepared = prepare_lyrics(raw_lines, vocab);
    if (!prepared.any_tokens)
    {
        out.error = "No sung lyric text found to align (annotations were filtered)";
        return false;
    }

    // Stage 1: audio / optional vocal separation (with stem cache reuse).
    std::vector<float> samples;
    std::vector<float> rms;
    int hop_samples = 160;
    MdxMeta mdx_meta;
    AlignOptions stem_opts = options;
    stem_opts.vocal_model = vocal_model;
    if (!choose_stem(stem_opts, cache_dir, audio_path, use_vocal_sep, vocal_model,
                     mdx_meta, samples, rms, hop_samples, progress, error))
    {
        out.error = error;
        return false;
    }
    if (samples.empty())
    {
        out.error = "Decoded audio is empty";
        return false;
    }
    const double duration = (double)samples.size() / (double)kAlignSampleRate;

    // Stage 1b: optional second MDX pass on the vocal stem -> lead/backing.
    std::vector<float> align_samples = samples;
    std::vector<float> align_rms = rms;
    std::vector<float> backing_samples;
    std::vector<float> backing_rms;
    if (use_karaoke_sep)
    {
        ProfileScope stage1b_total("stage1b_total");
        MdxMeta karaoke_meta;
        if (!load_mdx_meta(karaoke_model, karaoke_meta, error))
        {
            out.error = error;
            return false;
        }
        const std::string karaoke_key =
            make_stem_cache_key(audio_fp, vocal_model_id, karaoke_model_id,
                                kCacheSchemaVersion);
        const std::string lead_path = lead_stem_path(cache_dir, karaoke_key);
        const std::string back_path = backing_stem_path(cache_dir, karaoke_key);
        bool loaded = false;
        if (options.cache_vocal_stems)
        {
            std::vector<float> lead_s, lead_r, back_s, back_r;
            int lead_hop = hop_samples, back_hop = hop_samples;
            std::string err1, err2;
            if (read_vocal_stem(lead_path, lead_s, lead_r, lead_hop, err1) &&
                read_vocal_stem(back_path, back_s, back_r, back_hop, err2) &&
                !lead_s.empty() && lead_s.size() == back_s.size())
            {
                align_samples = std::move(lead_s);
                align_rms = std::move(lead_r);
                backing_samples = std::move(back_s);
                backing_rms = std::move(back_r);
                hop_samples = lead_hop;
                loaded = true;
            }
        }
        if (!loaded)
        {
            progress.emit("Separating lead/backing", 45, "Separating lead/backing");
            if (!separate_stem_to_16k_mono(
                    samples, karaoke_model, karaoke_meta, options.ep,
                    options.threads, cache_dir + "/tmp", align_samples,
                    [&](int pct) {
                        progress.emit("Separating lead/backing",
                                      std::clamp(30 + pct * 25 / 100, 0, 55),
                                      "Separating lead/backing");
                    },
                    error, options.device_id, "stage1b"))
            {
                out.error = error;
                return false;
            }
            if (align_samples.size() != samples.size())
                align_samples.resize(samples.size(), 0.0f);
            backing_samples.resize(samples.size(), 0.0f);
            for (size_t i = 0; i < samples.size(); ++i)
                backing_samples[i] = samples[i] - align_samples[i];
            hop_samples = kAlignSampleRate / 100;
            compute_rms_envelope(align_samples, hop_samples, align_rms);
            compute_rms_envelope(backing_samples, hop_samples, backing_rms);
            progress.emit("Separating lead/backing", 55, "Separating lead/backing");
            if (options.cache_vocal_stems)
            {
                std::string stem_err;
                if (write_vocal_stem(lead_path, align_samples, align_rms,
                                     hop_samples, stem_err))
                    write_vocal_stem(back_path, backing_samples, backing_rms,
                                     hop_samples, stem_err);
                prune_vocal_stem_cache(cache_dir, options.vocal_stem_cap_bytes);
            }
        }
    }

    // Decide anchor strategy before loading the CTC session: DML uses a
    // fixed 8 s sequence shape for full-song runs (single fused graph, lower
    // dispatch overhead); line-anchored windows stay dynamic.
    bool use_anchors = effective_anchors;
    if (use_anchors)
    {
        for (size_t li = 0; li < raw_lines.size() && use_anchors; ++li)
        {
            const PreparedLine &pl = prepared.lines[li];
            if (pl.filtered || pl.tokens.empty())
                continue;
            if (raw_lines[li].start_ms < 0 ||
                raw_lines[li].start_ms >= (int)(duration * 1000.0))
                use_anchors = false;
            else if (raw_lines[li].end_ms <= raw_lines[li].start_ms)
                use_anchors = false;
        }
    }
    CtcOnnxModel ctc_model;
    std::string ep_lower = options.ep;
    for (char &c : ep_lower)
        c = (char)std::tolower((unsigned char)c);
    const bool wants_dml = ep_lower.empty() || ep_lower == "auto" || ep_lower == "dml";
    constexpr int kDmlFullSongChunkSec = 8;
    const int64_t fixed_ctc_samples =
        (!use_anchors && wants_dml && dml_compiled())
            ? (int64_t)kDmlFullSongChunkSec * kAlignSampleRate
            : 0;
    if (!ctc_model.load(align_model, options.ep, options.threads, error,
                        options.device_id, fixed_ctc_samples))
    {
        out.error = error;
        return false;
    }

    // Re-check the cache key with the effective anchor mode (a timestamp
    progress.emit("Aligning lyrics", 56, "Aligning lyrics");
    std::vector<LineTiming> timings;
    if (!align_all_lines(raw_lines, prepared, vocab, align_samples, align_rms,
                         hop_samples, use_anchors, ctc_model, duration, progress,
                         timings, error))
    {
        out.error = error;
        return false;
    }
    if (!backing_samples.empty())
    {
        if (!align_backing_parts(raw_lines, vocab, backing_samples, backing_rms,
                                 align_rms, hop_samples, use_anchors, ctc_model,
                                 duration, progress, timings, error))
        {
            out.error = error;
            return false;
        }
    }

#ifdef CROSSFADE_ENABLE_VOICE_DIARIZATION
    bool diarization_ran = false;
    if (use_diarization)
    {
        // Release the CTC session before loading any optional diarization
        // session so multiple models never occupy VRAM simultaneously.
        ctc_model.unload();
    }
    if (use_diarization && !align_samples.empty() && !timings.empty())
    {
        std::vector<int> line_starts, line_ends;
        line_starts.reserve(timings.size());
        line_ends.reserve(timings.size());
        for (const LineTiming &lt : timings)
        {
            line_starts.push_back(std::max(0, lt.start_ms));
            line_ends.push_back(std::max(lt.start_ms, lt.end_ms));
        }
        std::vector<std::string> voices;
        std::string diar_err;
        if (run_line_diarization(align_samples, line_starts, line_ends,
                                 options.num_speakers, voices, diar_err))
        {
            diarization_ran = true;
            for (size_t i = 0; i < timings.size() && i < voices.size(); ++i)
                if (timings[i].voice_id.empty() && !voices[i].empty())
                    timings[i].voice_id = voices[i];
        }
    }
#endif

    // Strict monotonic sanitization after centisecond rounding.
    ProfileScope clamp_write_scope("clamp_write");
    sanitize_and_round_timings(timings);

    out = AlignmentResult{};
    out.lines = std::move(timings);
    out.enhanced_lrc = serialize_enhanced_lrc(out.lines);
    out.audio_duration_sec = duration;
    out.used_anchor_windows = use_anchors;
    out.used_vocal_separation = use_vocal_sep;
    out.used_karaoke_separation = use_karaoke_sep;
#ifdef CROSSFADE_ENABLE_VOICE_DIARIZATION
    out.used_diarization = diarization_ran;
#endif
    out.source_provider = options.source_provider;
    out.karaoke_model_id = karaoke_model_id;
    out.vocal_model_id = vocal_model_id;
    out.align_model_id = align_model_id;
    out.diarization_enabled = use_diarization;
    out.seg_model_id = seg_model_id;
    out.embed_model_id = embed_model_id;
    out.num_speakers = std::max(0, options.num_speakers);
    out.ok = true;
    if (!write_alignment_result(out_path, cache_key, track_id, hash_hex(lyrics_text),
                                vocal_model_id, align_model_id, "Crossfade",
                                options.source_provider, out, error))
    {
        out.ok = false;
        out.error = error;
        return false;
    }
    progress.emit("Done", 100, "Done");
    return true;
}

bool diarization_supported()
{
#ifdef CROSSFADE_ENABLE_VOICE_DIARIZATION
    return true;
#else
    return false;
#endif
}

} // namespace align
