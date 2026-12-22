#include "align/align_cache.h"
#include "align/align_ctc.h"
#include "align/align_text.h"
#include "lyrics_clock.h"
#include "test_util.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

using namespace align;
using testutil::check;

static Vocab ascii_vocab()
{
    std::string json = "{\"<pad>\":0,\"<star>\":1,\"|\":2,";
    for (char c = 'a'; c <= 'z'; ++c)
    {
        if (c != 'a')
            json += ",";
        json += "\"";
        json += c;
        json += "\":" + std::to_string(3 + (c - 'a'));
    }
    json += "}";
    Vocab v;
    std::string err;
    check(parse_vocab_json(json, v, err), "parse ascii vocab");
    return v;
}

static std::vector<float> one_hot_row(int vocab, int hot)
{
    std::vector<float> row((size_t)vocab, -12.0f);
    if (hot >= 0 && hot < vocab)
        row[(size_t)hot] = 0.0f;
    return row;
}

static bool near(double a, double b, double eps = 0.03)
{
    return std::fabs(a - b) <= eps;
}

int main()
{
    // ---- UTF-8 normalization + source byte mapping ----
    {
        Vocab v = ascii_vocab();
        std::vector<RawLyricLine> lines = {
            {"It's șarpe țară", -1, -1},
            {"не виновен", -1, -1},
            {"čćđšž", -1, -1},
            {"[Chorus] (x2) ♪ 🎵", -1, -1},
        };
        PreparedLyrics p = prepare_lyrics(lines, v);
        check(p.lines.size() == 4, "prepared line count");
        check(p.lines[0].words.size() == 3, "english/romanian word count");
        check(p.lines[0].words[0].text == "It's", "raw display preserved");
        check(p.lines[0].words[1].text == "\xC8\x99" "arpe", "romanian raw preserved");
        check(p.lines[0].words[2].text == "\xC8\x9B" "ar" "\xC4\x83", "romanian raw word preserved");
        check(normalize_word_for_test(p.lines[0].words[0].text, v) == "its",
              "english apostrophe folded");
        check(normalize_word_for_test(p.lines[0].words[1].text, v) == "sarpe",
              "romanian s-comma lower");
        check(normalize_word_for_test(p.lines[0].words[2].text, v) == "tara",
              "romanian t-comma + a-breve");
        check(p.lines[1].words.size() == 2, "cyrillic word count");
        check(p.lines[1].words[0].text == "\xD0\xBD\xD0\xB5", "cyrillic raw preserved");
        check(normalize_word_for_test(p.lines[1].words[0].text, v) == "ne",
              "cyrillic ne");
        check(normalize_word_for_test(p.lines[1].words[1].text, v) == "vinoven",
              "cyrillic vinoven");
        check(normalize_word_for_test(p.lines[2].words[0].text, v) == "ccdjsz",
              "serbian diacritics");
        check(p.lines[3].filtered, "annotation line filtered");
        check(p.lines[3].tokens.empty(), "annotation line has no tokens");
        // Byte mapping stays attached to the original word bytes.
        const auto &tokens = p.lines[0].words[1].tokens; // șarpe, ș = 2 bytes
        check(!tokens.empty(), "romanian tokens exist");
        if (!tokens.empty())
        {
            check(tokens[0].char_start_byte == 0 && tokens[0].char_end_byte == 2,
                  "romanian first token byte span");
            check(tokens[0].source == "\xC8\x99", "romanian source char");
            check(tokens.back().char_end_byte == p.lines[0].words[1].text.size(),
                  "romanian last token byte span");
        }
        // Word delimiter tokens exist between words.
        bool has_delim = false;
        for (const PreparedToken &t : p.lines[0].tokens)
            if (t.id == v.delimiter_id)
                has_delim = true;
        check(has_delim, "word delimiter token inserted");
    }

    // Direct vocab characters win over transliteration.
    {
        Vocab v;
        std::string err;
        check(parse_vocab_json("{\"<pad>\":0,\"\\u043d\":1,\"\\u0219\":2,\"a\":3,\"|\":4}", v, err),
              "parse native vocab");
        std::vector<int> ids;
        std::vector<std::string> mapped;
        check(map_codepoint_to_ids(0x043D, v, ids, mapped) && ids.size() == 1 && ids[0] == 1,
              "direct cyrillic vocab char used");
        check(map_codepoint_to_ids(0x0219, v, ids, mapped) && ids.size() == 1 && ids[0] == 2,
              "direct romanian vocab char used");
    }

    // ---- Syllable splitting ----
    {
        auto texts = [](const std::string &w) {
            std::vector<std::string> out;
            for (const auto &s : split_word_syllables(w))
                out.push_back(s.text);
            return out;
        };
        auto eq = [](const std::vector<std::string> &a, const std::vector<std::string> &b) {
            return a == b;
        };
        check(eq(texts("water"), {"wa", "ter"}), "syllables water");
        check(eq(texts("hello"), {"hel", "lo"}), "syllables hello");
        check(eq(texts("c\xC3\xA2ntec"), {"c\xC3\xA2n", "tec"}), "syllables romanian cantec");
        check(eq(texts("\xD0\xB2\xD0\xB8\xD0\xBD\xD0\xBE\xD0\xB2\xD0\xB5\xD0\xBD"),
                 {"\xD0\xB2\xD0\xB8", "\xD0\xBD\xD0\xBE", "\xD0\xB2\xD0\xB5\xD0\xBD"}),
              "syllables cyrillic vinoven");
        check(eq(texts("\xD0\xBF\xD0\xB5\xD1\x81\xD0\xBC\xD0\xB0"),
                 {"\xD0\xBF\xD0\xB5\xD1\x81", "\xD0\xBC\xD0\xB0"}),
              "syllables serbian pesma");
    }

    // ---- CTC Viterbi ----
    {
        // Vocab: 0 blank, 1 A, 2 B, 3 star
        const int V = 4;
        const int blank = 0, star = 3;
        const double dur = 0.02;
        std::vector<std::vector<float>> lp;
        std::vector<double> centers;
        auto add = [&](int hot, double t) {
            auto row = one_hot_row(V, hot);
            log_softmax_inplace(row);
            lp.push_back(std::move(row));
            centers.push_back(t);
        };
        // A blank A B -> target [A, A, B]
        for (int i = 0; i < 4; ++i)
            add(i == 0 ? 1 : i == 1 ? 0 : i == 2 ? 1 : 2, i * dur + dur * 0.5);
        std::vector<double> starts, ends;
        std::string err;
        check(ctc_forced_align(lp, centers, dur, {1, 1, 2}, blank, star, starts, ends, err),
              "ctc repeated A with blank");
        check(starts.size() == 3 && ends.size() == 3, "ctc output count");
        check(near(starts[0], 0.0) && near(starts[1], 0.04) && near(starts[2], 0.06),
              "ctc repeated token positions");

        // Degenerate: too few frames for repeated target.
        std::vector<std::vector<float>> tiny = {one_hot_row(V, 1), one_hot_row(V, 2)};
        std::vector<double> tcent = {0.01, 0.03};
        check(!ctc_forced_align(tiny, tcent, dur, {1, 1, 2}, blank, star, starts, ends, err),
              "ctc rejects too-short target");

        // Star wildcard gap: A star star star B
        lp.clear();
        centers.clear();
        for (int i = 0; i < 5; ++i)
            add(i == 0 ? 1 : i == 4 ? 2 : star, i * dur + dur * 0.5);
        check(ctc_forced_align(lp, centers, dur, {1, 2}, blank, star, starts, ends, err),
              "ctc star gap");
        check(starts.size() == 2 && near(starts[0], 0.0) && near(starts[1], 0.08),
              "ctc star silence gap positions");

        // Anchor bounds: frame centers start at 10 s.
        lp.clear();
        centers.clear();
        for (int i = 0; i < 2; ++i)
            add(i == 0 ? 1 : 2, 10.0 + i * dur + dur * 0.5);
        check(ctc_forced_align(lp, centers, dur, {1, 2}, blank, star, starts, ends, err),
              "ctc anchored window");
        check(starts.size() == 2 && starts[0] >= 9.98 && starts[1] >= 10.0,
              "ctc anchor bounds");

        // NaN emissions must fail cleanly.
        lp[0][0] = std::nanf("");
        check(!ctc_forced_align(lp, centers, dur, {1, 2}, blank, star, starts, ends, err),
              "ctc rejects NaN emissions");
    }

    // ---- Enhanced LRC parse/serialize round-trip ----
    {
        std::vector<LineTiming> lines;
        LineTiming l;
        l.text = "It's not so bad";
        l.start_ms = 42100;
        l.end_ms = 44000;
        const char *words[] = {"It's", "not", "so", "bad"};
        const double ws[] = {42.10, 42.38, 42.65, 42.92};
        const double we[] = {42.36, 42.62, 42.90, 43.40};
        for (int i = 0; i < 4; ++i)
        {
            WordTiming w;
            w.text = words[i];
            w.start_sec = ws[i];
            w.end_sec = we[i];
            l.words.push_back(std::move(w));
        }
        lines.push_back(std::move(l));
        const std::string lrc = serialize_enhanced_lrc(lines);
        check(lrc.find("[00:42.10]<00:42.10>It's <00:42.38>not <00:42.65>so <00:42.92>bad") == 0,
              "enhanced lrc exact format");
        auto parsed = parse_enhanced_lrc(lrc);
        check(parsed.size() == 1, "enhanced lrc parse count");
        if (!parsed.empty())
        {
            check(parsed[0].start_ms == 42100, "enhanced lrc line start");
            check(parsed[0].words.size() == 4, "enhanced lrc word count");
            if (parsed[0].words.size() == 4)
            {
                check(parsed[0].words[0].start_ms == 42100, "enhanced lrc word 0");
                check(parsed[0].words[1].start_ms == 42380, "enhanced lrc word 1");
                check(parsed[0].words[2].start_ms == 42650, "enhanced lrc word 2");
                check(parsed[0].words[3].start_ms == 42920, "enhanced lrc word 3");
            }
            const std::string round = serialize_enhanced_lrc(parsed);
            check(round == lrc, "enhanced lrc round-trip");
        }
        // Plain LRC still parses.
        auto plain = parse_enhanced_lrc("[00:01.00]Hello world\n[00:03.50]Second line");
        check(plain.size() == 2 && plain[0].words.empty() && plain[0].text == "Hello world",
              "plain lrc compatibility");
    }

    // ---- Monotonic syllable clamping ----
    {
        std::vector<SyllableTiming> syl;
        syl.push_back({"a", 1.5, 1.5});
        syl.push_back({"b", 1.0, 1.2});
        syl.push_back({"c", 2.5, 3.0});
        normalize_syllable_spans(syl, 1.0, 2.0);
        check(syl.size() == 3, "syllable clamp count");
        for (size_t i = 0; i < syl.size(); ++i)
        {
            check(syl[i].end_sec > syl[i].start_sec, "syllable positive span");
            if (i > 0)
                check(syl[i].start_sec >= syl[i - 1].end_sec - 1e-6,
                      "syllable monotonic");
        }
        std::vector<SyllableTiming> same = {{"x", 0.5, 0.5}, {"y", 0.5, 0.5}};
        normalize_syllable_spans(same, 0.5, 0.5);
        check(same[0].end_sec > same[0].start_sec &&
                  same[1].start_sec >= same[0].end_sec - 1e-6 &&
                  same[1].end_sec > same[1].start_sec,
              "syllable equal timestamp clamp");
    }

    // ---- Extended Enhanced LRC: voices + [bg:...] round-trip ----
    {
        const std::string lrc =
            "[00:12.00]v1:<00:12.00>First <00:12.35>singer <00:12.70>line\n"
            "[00:14.20]v2:<00:14.20>Second <00:14.55>singer <00:14.90>line "
            "[bg:<00:15.10>backing <00:15.45>vocal]\n";
        auto parsed = parse_enhanced_lrc(lrc);
        check(parsed.size() == 2, "extended lrc parses two lines");
        if (parsed.size() == 2)
        {
            check(parsed[0].voice_id == "v1", "v1 voice prefix parsed");
            check(parsed[0].words.size() == 3, "lead words parsed with v1 prefix");
            check(parsed[1].voice_id == "v2", "v2 voice prefix parsed");
            check(parsed[1].words.size() == 3, "lead words parsed for v2 line");
            check(parsed[1].bg_words.size() == 2, "bg span words parsed");
            check(parsed[1].bg_text == "backing vocal", "bg text aggregated");
            check(!parsed[1].is_bg, "inline bg span does not hide lead line");
            const std::string round = serialize_enhanced_lrc(parsed);
            check(round.find("v1:") != std::string::npos &&
                      round.find("v2:") != std::string::npos &&
                      round.find("[bg:") != std::string::npos,
                  "extended lrc serializes voice and bg tags");
            auto reparsed = parse_enhanced_lrc(round);
            check(reparsed.size() == 2 && reparsed[1].bg_words.size() == 2,
                  "extended lrc round-trips");
        }
        const std::string utf8_lrc =
            "[00:01.00]v1:<00:01.00>\xC8\x99" "arpe <00:01.30>\xC8\x9B" "ar\xC4\x83\n"
            "[00:03.00]v2:<00:03.00>\xD0\xBD\xD0\xB5 <00:03.40>\xD0\xB2\xD0\xB8\xD0\xBD\xD0\xBE\xD0\xB2\xD0\xB5\xD0\xBD\n"
            "[00:05.00]v1:<00:05.00>\xC4\x8D\xC4\x87\xC4\x91\xC5\xA1\xC5\xBE\n";
        auto u = parse_enhanced_lrc(utf8_lrc);
        check(u.size() == 3 && u[0].text == "\xC8\x99" "arpe \xC8\x9B" "ar\xC4\x83" &&
                  u[1].text == "\xD0\xBD\xD0\xB5 \xD0\xB2\xD0\xB8\xD0\xBD\xD0\xBE\xD0\xB2\xD0\xB5\xD0\xBD" &&
                  u[2].text == "\xC4\x8D\xC4\x87\xC4\x91\xC5\xA1\xC5\xBE",
              "extended lrc preserves Romanian/Cyrillic/Serbian UTF-8");
    }

    // ---- Strict monotonic timestamp sanitization ----
    {
        std::vector<LineTiming> lines;
        LineTiming a;
        a.text = "first";
        a.start_ms = 2000;
        a.end_ms = 2500;
        WordTiming w1;
        w1.text = "one";
        w1.start_sec = 2.10;
        w1.end_sec = 2.00; // reversed
        w1.syllables = {{"o", 2.30, 2.20}, {"ne", 2.10, 2.05}};
        WordTiming w2;
        w2.text = "two";
        w2.start_sec = 1.80; // before previous word and line
        w2.end_sec = 2.60;
        a.words = {w1, w2};
        LineTiming b;
        b.text = "second";
        b.start_ms = 1500; // before previous line start
        b.end_ms = 2200;
        WordTiming bw;
        bw.text = "word";
        bw.start_sec = 1.50;
        bw.end_sec = 2.40;
        b.words = {bw};
        lines = {a, b};
        sanitize_and_round_timings(lines);
        check(lines[1].start_ms >= lines[0].start_ms,
              "line start timestamps are non-decreasing");
        for (const LineTiming &l : lines)
        {
            for (size_t i = 0; i < l.words.size(); ++i)
            {
                check(l.words[i].end_sec > l.words[i].start_sec,
                      "word has a positive span after sanitize");
                if (i > 0)
                    check(l.words[i].start_sec >= l.words[i - 1].start_sec - 1e-6,
                          "word starts are monotonic");
                for (size_t s = 0; s < l.words[i].syllables.size(); ++s)
                {
                    const SyllableTiming &syl = l.words[i].syllables[s];
                    check(syl.end_sec > syl.start_sec, "syllable span positive");
                    if (s > 0)
                        check(syl.start_sec >= l.words[i].syllables[s - 1].end_sec - 1e-6,
                              "syllables non-overlapping monotonic");
                }
            }
        }
    }

    // ---- Monotonic lyric visual clock + progress ratchet ----
    {
        check(near(lyrics_clock::span_fill(1.0, 2.0, 1.5), 0.5, 1e-5),
              "span_fill midpoint");
        check(near(lyrics_clock::span_fill(1.0, 1.0, 0.99), 0.0, 1e-6) &&
                  near(lyrics_clock::span_fill(1.0, 1.0, 1.0), 1.0, 1e-6) &&
                  near(lyrics_clock::span_fill(2.0, 1.0, 2.0), 1.0, 1e-6) &&
                  std::isfinite(lyrics_clock::span_fill(
                      std::numeric_limits<double>::quiet_NaN(), 2.0, 1.0)),
              "span_fill zero/reversed/NaN safe");

        bool did_reset = false;
        bool snapped_back = false;
        double v = lyrics_clock::clamp_visual_time(10.0, 9.8, true, 1.0 / 60.0,
                                                   false, did_reset, snapped_back);
        check(v >= 10.0 && !did_reset && !snapped_back,
              "small backward mpv jitter never steps visual clock backward");
        v = lyrics_clock::clamp_visual_time(10.0, 8.8, true, 1.0 / 60.0,
                                            false, did_reset, snapped_back);
        check(v >= 10.0 && !did_reset && !snapped_back,
              "single 1.2 s bogus backward sample never resets");
        v = lyrics_clock::clamp_visual_time(10.0, 2.0, true, 1.0 / 60.0,
                                            false, did_reset, snapped_back);
        check(v >= 10.0 && !did_reset && !snapped_back,
              "loose threshold backward jump is ignored");
        v = lyrics_clock::clamp_visual_time(10.0, 10.0, false, 0.5, false,
                                            did_reset, snapped_back);
        check(near(v, 10.0, 1e-6), "paused clock freezes");
        v = lyrics_clock::clamp_visual_time(10.0, 12.5, true, 1.0 / 60.0, true,
                                            did_reset, snapped_back);
        check(did_reset && near(v, 12.5, 1e-6), "explicit epoch reset snaps to target");
        v = lyrics_clock::clamp_visual_time(10.0, 20.0, true, 1.0 / 60.0,
                                            false, did_reset, snapped_back);
        check(v > 10.0 && v <= 10.0 + (1.0 / 60.0) + 0.05 + 1e-6 &&
                  !did_reset && !snapped_back,
              "forward mpv jump catches up with a bounded tiny step");

        // Once-per-frame guard: same frame id cannot double-advance/revert.
        lyrics_clock::State st;
        lyrics_clock::FrameGate gate;
        const auto r1 = lyrics_clock::advance_frame(
            st, gate, 7, "track", 1, 1, 10.0, true, 1.0 / 60.0, false, 1.0);
        const auto r2 = lyrics_clock::advance_frame(
            st, gate, 7, "track", 1, 1, 30.0, true, 1.0 / 60.0, true, 2.0);
        check(r1.reset && near(r1.visual_time, 10.0, 1e-6) &&
                  near(r2.visual_time, r1.visual_time, 1e-9) &&
                  r2.reset == r1.reset && near(r2.visual_time, 10.0, 1e-6),
              "same frame id returns cached result without double advance");
        const double before_jitter = r1.visual_time;
        const auto r3 = lyrics_clock::advance_frame(
            st, gate, 8, "track", 1, 1, before_jitter - 1.2, true,
            1.0 / 60.0, false, 1.02);
        check(r3.visual_time >= before_jitter && !r3.reset && !r3.snapped_backward,
              "clock ignores a single bogus 1.2 s backward poll");

        // Optional external-seek safety net: >1.5 s behind for >=300 ms.
        lyrics_clock::State safety;
        lyrics_clock::FrameGate sgate;
        const auto s0 = lyrics_clock::advance_frame(
            safety, sgate, 1, "track", 1, 1, 20.0, true, 1.0 / 60.0, false, 10.0);
        check(near(s0.visual_time, 20.0, 1e-6), "safety setup reset");
        const auto s1 = lyrics_clock::advance_frame(
            safety, sgate, 2, "track", 1, 1, 5.0, true, 1.0 / 60.0, false, 11.0);
        check(!s1.reset && s1.visual_time >= 20.0, "safety first behind sample ignored");
        const auto s2 = lyrics_clock::advance_frame(
            safety, sgate, 3, "track", 1, 1, 5.0, true, 1.0 / 60.0, false, 11.2);
        check(!s2.reset && s2.visual_time >= 20.0, "safety 200 ms still ignored");
        const auto s3 = lyrics_clock::advance_frame(
            safety, sgate, 4, "track", 1, 1, 5.0, true, 1.0 / 60.0, false, 11.31);
        check(s3.reset && s3.safety_reset && s3.snapped_backward &&
                  near(s3.visual_time, 5.0, 1e-6),
              "safety net resets after >1.5 s behind for >=300 ms");
        const auto s4 = lyrics_clock::advance_frame(
            safety, sgate, 5, "track", 1, 2, 3.0, true, 1.0 / 60.0, false, 11.4);
        check(s4.reset && near(s4.visual_time, 3.0, 1e-6),
              "explicit seek_epoch reset snaps to new position");

        std::vector<int> starts = {1000, 900, 1200};
        lyrics_clock::sanitize_line_starts(starts);
        check(starts[0] == 1000 && starts[1] == 1000 && starts[2] == 1200,
              "line start monotonization");
        check(lyrics_clock::active_line_binary_search(starts, 950) == -1 &&
                  lyrics_clock::active_line_binary_search(starts, 1000) == 1 &&
                  lyrics_clock::active_line_binary_search(starts, 1250) == 2,
              "binary search active line on monotonic/duplicate starts");
        check(lyrics_clock::resolve_provider_label(true, false, "Crossfade",
                                                   "LRCLIB") == "Crossfade",
              "provider label is Crossfade when auto-synced");
        check(lyrics_clock::resolve_provider_label(false, true, "Crossfade",
                                                   "LRCLIB") == "LRCLIB",
              "provider label restores source_provider on Revert");

        // ProgressLatch: one-way ratchet at line/word/syllable/fill levels.
        lyrics_clock::ProgressLatch lead;
        lyrics_clock::LyricProgress p = lead.update(1, 1, {0, 0, 0, 0.0f});
        check(p.line == 0 && p.word == 0 && p.syllable == 0 && near(p.fill, 0.0f),
              "latch initial segment");
        p = lead.update(1, 1, {0, 0, 0, 0.45f});
        check(near(p.fill, 0.45f), "latch advances fill");
        p = lead.update(1, 1, {0, 0, 0, 0.20f});
        check(near(p.fill, 0.45f), "latch ignores backward fill jitter");
        p = lead.update(1, 1, {0, 0, 0, std::numeric_limits<float>::quiet_NaN()});
        check(near(p.fill, 0.45f) && std::isfinite(p.fill),
              "latch rejects NaN fill");
        p = lead.update(1, 1, {-1, -1, -1, 0.0f});
        check(p.line == 0 && p.word == 0 && near(p.fill, 0.45f),
              "latch holds line/word/fill on regression");
        p = lead.update(1, 1, {0, 1, 0, 0.0f});
        check(p.word == 1 && p.syllable == 0 && near(p.fill, 0.0f),
              "latch resets fill when word advances");
        p = lead.update(1, 1, {0, 1, 0, 0.5f});
        check(near(p.fill, 0.5f), "latch advances new word fill");
        p = lead.update(1, 1, {0, 0, 0, 1.0f});
        check(p.word == 1 && near(p.fill, 0.5f),
              "earlier word cannot pull latch back");
        p = lead.update(1, 1, {0, 1, 1, 0.1f});
        check(p.syllable == 1 && near(p.fill, 0.1f),
              "latch resets fill when syllable advances");
        p = lead.update(1, 1, {0, 1, 0, 1.0f});
        check(p.syllable == 1 && near(p.fill, 0.1f),
              "earlier syllable cannot pull latch back");
        p = lead.update(1, 1, {1, 0, 0, 0.0f});
        check(p.line == 1 && p.word == 0 && near(p.fill, 0.0f),
              "latch advances to later line");
        p = lead.update(1, 1, {0, 2, 2, 1.0f});
        check(p.line == 1 && p.word == 0 && near(p.fill, 0.0f),
              "earlier line cannot pull latch back");
        p = lead.update(1, 2, {2, 1, 2, 0.25f});
        check(p.line == 2 && p.word == 1 && p.syllable == 2 &&
                  near(p.fill, 0.25f),
              "seek_epoch bump resets latch cleanly then ratchets");
        p = lead.update(2, 1, {1, 0, 0, 0.0f});
        check(p.line == 1 && p.word == 0, "track_gen bump resets latch");

        // Independent per-[bg:...] span latch never pulls the lead latch.
        lyrics_clock::ProgressLatch lead2;
        lyrics_clock::SpanLatch bg1, bg2;
        lyrics_clock::LyricProgress bp =
            bg1.update(5, 9, {0, 0, 0, 0.0f});
        check(bp.word == 0, "bg span latch initial word");
        bp = bg1.update(5, 9, {0, 0, 0, 0.4f});
        check(near(bp.fill, 0.4f), "bg span advances fill");
        bp = bg1.update(5, 9, {0, 0, 0, 0.15f});
        check(near(bp.fill, 0.4f), "bg span ignores backward fill");
        bp = bg1.update(5, 9, {0, 1, 0, 0.05f});
        check(bp.word == 1 && near(bp.fill, 0.05f),
              "bg span word advance resets fill");
        bp = bg2.update(5, 9, {0, 0, 1, 0.9f});
        check(bp.word == 0 && bp.syllable == 1 && near(bp.fill, 0.9f),
              "second bg span has its own independent latch");
        lyrics_clock::LyricProgress lp =
            lead2.update(5, 9, {0, 2, 0, 0.7f});
        check(lp.line == 0 && lp.word == 2 && near(lp.fill, 0.7f) &&
                  near(bg2.update(5, 9, {0, 0, 1, 0.2f}).fill, 0.9f) &&
                  near(bg1.update(5, 9, {0, 1, 0, 0.01f}).fill, 0.05f),
              "lead and backing spans ratchet independently");

        // Inter-syllable / inter-word gap progression with duplicate starts
        // and zero-duration spans stays finite and monotonic.
        {
            lyrics_clock::ProgressLatch seq;
            const double times[] = {0.0, 0.1, 0.15, 0.2, 0.3, 0.5, 0.8, 1.0};
            const lyrics_clock::LyricProgress raw[] = {
                {0, 0, 0, lyrics_clock::span_fill(0.1, 0.15, times[0])},
                {0, 0, 0, lyrics_clock::span_fill(0.1, 0.15, times[1])},
                {0, 0, 0, lyrics_clock::span_fill(0.1, 0.15, times[2])},
                {0, 0, 0, lyrics_clock::span_fill(0.1, 0.15, times[3])}, // gap
                {0, 1, 0, lyrics_clock::span_fill(0.3, 0.3, times[4])},  // zero span
                {0, 1, 0, lyrics_clock::span_fill(0.3, 0.3, times[5])},
                {0, 1, 0, lyrics_clock::span_fill(0.3, 0.3, times[6])},
                {0, 2, 0, lyrics_clock::span_fill(0.9, 1.0, times[7])},
            };
            int prev_line = -1, prev_word = -1, prev_syll = -1;
            float prev_fill = 0.0f;
            bool monotonic = true;
            for (const auto &r : raw)
            {
                const auto o = seq.update(1, 1, r);
                if (o.line < prev_line ||
                    (o.line == prev_line && o.word < prev_word) ||
                    (o.line == prev_line && o.word == prev_word &&
                     o.syllable < prev_syll) ||
                    (o.line == prev_line && o.word == prev_word &&
                     o.syllable == prev_syll && o.fill < prev_fill - 1e-6f) ||
                    !std::isfinite(o.fill))
                    monotonic = false;
                prev_line = o.line;
                prev_word = o.word;
                prev_syll = o.syllable;
                prev_fill = o.fill;
            }
            check(monotonic, "gap/duplicate/zero-span sequence is monotonic and finite");
        }
    }

    // ---- Enhanced LRC timestamp sanitizer ----
    {
        const std::string lrc =
            "[00:05.00]v1:<00:05.00>B <00:04.00>A "
            "[bg:<00:03.00>back <00:04.50>vocal]\n"
            "[00:02.00]v2:<00:02.00>early <00:04.00>line\n";
        const auto parsed = parse_enhanced_lrc(lrc);
        check(parsed.size() == 2, "unsorted LRC still parses two lines");
        int prev_line_start = 0;
        for (const auto &l : parsed)
        {
            check(l.start_ms >= prev_line_start && l.end_ms >= l.start_ms,
                  "parsed LRC line starts monotonic and end >= start");
            prev_line_start = l.start_ms;
            int prev_w = l.start_ms;
            for (const auto &w : l.words)
            {
                check(w.start_ms >= l.start_ms && w.start_ms >= prev_w &&
                          w.end_ms >= w.start_ms && w.end_ms <= l.end_ms,
                      "parsed LRC word clamped/monotonic inside line");
                prev_w = w.start_ms;
            }
            int prev_b = l.start_ms;
            for (const auto &w : l.bg_words)
            {
                check(w.start_ms >= l.start_ms && w.start_ms >= prev_b &&
                          w.end_ms >= w.start_ms && w.end_ms <= l.end_ms,
                      "parsed LRC bg word clamped/monotonic inside line");
                prev_b = w.start_ms;
            }
        }
    }

    // ---- Cache key: EP-independent, model/schema-sensitive ----
    {
        CacheKeyInput a;
        a.track_id = "track1";
        a.audio_fingerprint = "123:456";
        a.lyrics_text = "hello world";
        a.anchor_aware = false;
        a.no_vocal_sep = false;
        a.vocal_model_id = "vocal:1";
        a.karaoke_model_id = "none";
        a.align_model_id = "mms:1";
        a.vocab_hash = "vh";
        a.schema_version = kCacheSchemaVersion;
        const std::string k1 = make_cache_key(a);
        const std::string k2 = make_cache_key(a); // EP/device are not inputs
        check(k1 == k2, "cache key is invariant across provider/device switch");
        CacheKeyInput b = a;
        b.karaoke_model_id = "karaoke:1";
        check(make_cache_key(b) != k1, "cache key invalidates on karaoke toggle");
        CacheKeyInput c = a;
        c.diarization_enabled = true;
        c.seg_model_id = "seg:1";
        c.embed_model_id = "embed:1";
        c.num_speakers = 2;
        check(make_cache_key(c) != k1, "cache key invalidates on diarization toggle");
        CacheKeyInput d = a;
        d.schema_version = kCacheSchemaVersion + 1;
        check(make_cache_key(d) != k1, "cache key invalidates on schema bump");
    }

    // ---- Negative cache + sticky prefer_original ----
    {
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path() / "crossfade_test_align_cache";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        const std::string d = dir.string();
        check(!negative_cache_contains(d, "fpa", "keyA"),
              "negative cache starts empty");
        check(negative_cache_set(d, "fpa", "keyA", "broken file"),
              "negative cache records failure");
        check(negative_cache_contains(d, "fpa", "keyA"),
              "negative cache skips recorded failure");
        check(!negative_cache_contains(d, "fpb", "keyA"),
              "negative cache matches audio fingerprint too");
        negative_cache_set(d, "fpa", "keyB", "lyrics issue");
        negative_cache_clear(d, "fpa", "keyA");
        check(!negative_cache_contains(d, "fpa", "keyA") &&
                  negative_cache_contains(d, "fpa", "keyB"),
              "manual Re-sync clears only matching negative entry");
        negative_cache_clear_all(d);
        check(!negative_cache_contains(d, "fpa", "keyB"),
              "clear-all clears negative cache");
        check(!is_prefer_original(d, "t1"), "prefer_original defaults false");
        check(set_prefer_original(d, "t1", true) && is_prefer_original(d, "t1"),
              "Revert sets sticky prefer_original");
        check(set_prefer_original(d, "t1", false) && !is_prefer_original(d, "t1"),
              "Re-sync clears prefer_original");
        std::filesystem::remove_all(dir, ec);
    }

    if (testutil::failures == 0)
        std::printf("align: all checks passed\n");
    return testutil::failures == 0 ? 0 : 1;
}
