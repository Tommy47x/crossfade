#pragma once

#include "align_types.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace align
{

struct Vocab
{
    std::vector<std::string> id_to_token;
    std::vector<std::pair<std::string, int>> entries;
    std::unordered_map<std::string, int> lookup;
    int size = 0;
    int blank_id = 0;
    int star_id = -1;
    int unk_id = -1;
    int delimiter_id = -1;
    int pad_id = -1;

    int find(const std::string &token) const;
    bool has_token(const std::string &token) const { return find(token) >= 0; }
};

bool load_vocab_file(const std::string &path, Vocab &out, std::string &error);
bool parse_vocab_json(const std::string &json, Vocab &out, std::string &error);

struct Codepoint
{
    uint32_t cp = 0;
    size_t start_byte = 0;
    size_t end_byte = 0;
};

std::vector<Codepoint> decode_utf8(const std::string &text);
std::string encode_utf8(uint32_t cp);
uint32_t fold_lower_codepoint(uint32_t cp);
bool is_cyrillic_vowel(uint32_t cp);
bool is_latin_vowel(uint32_t cp);

// Deterministic transliteration used when the vocab does not carry the native
// glyph. Handles Romanian/Serbian diacritics, common Latin accents and
// Russian/Ukrainian/Serbian Cyrillic.
std::string transliterate_codepoint(uint32_t cp);

// Map one unicode code point into one or more vocab token ids. Returns false
// when the glyph is punctuation/symbol that the model vocab cannot represent.
bool map_codepoint_to_ids(uint32_t cp, const Vocab &vocab,
                          std::vector<int> &ids, std::vector<std::string> &mapped);
std::string normalize_word_for_test(const std::string &word, const Vocab &vocab);

bool is_filtered_annotation_line(const std::string &text);
std::vector<RawLyricLine> parse_lyrics_text(const std::string &text, bool &had_anchors);

PreparedLyrics prepare_lyrics(const std::vector<RawLyricLine> &lines,
                              const Vocab &vocab);

std::vector<SyllableSpan> split_word_syllables(const std::string &word);

struct ParsedLrcWord
{
    int start_ms = 0;
    int end_ms = 0;
    std::string text;
};

struct ParsedLrcLine
{
    int start_ms = 0;
    int end_ms = 0;
    std::string text; // plain display text with tags removed
    std::vector<ParsedLrcWord> words;
    std::vector<ParsedLrcWord> bg_words;
    std::string bg_text;
    std::string voice_id;
    bool is_bg = false;
    bool synced = false;
};

std::vector<ParsedLrcLine> parse_enhanced_lrc(const std::string &text);
std::string serialize_enhanced_lrc(const std::vector<LineTiming> &lines);
std::string serialize_enhanced_lrc(const std::vector<ParsedLrcLine> &lines);

std::string format_lrc_time(int ms);
std::string xml_escape(const std::string &text);
std::string xml_unescape(const std::string &text);

// Monotonic, non-overlapping syllable clamping after CTC mapping / fallback.
void normalize_syllable_spans(std::vector<SyllableTiming> &syllables,
                              double word_start, double word_end);

// Strict monotonic timestamp sanitization (used after alignment and after
// rounding to centiseconds / reloading Enhanced LRC).
void sanitize_line_timings(std::vector<LineTiming> &lines);
void round_timings_to_centiseconds(std::vector<LineTiming> &lines);
void sanitize_and_round_timings(std::vector<LineTiming> &lines);

} // namespace align
