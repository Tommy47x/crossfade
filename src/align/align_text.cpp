#include "align_text.h"
#include "json_value.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <unordered_map>

namespace align
{
namespace
{

std::string trim_copy(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a]))
        ++a;
    while (b > a && std::isspace((unsigned char)s[b - 1]))
        --b;
    return s.substr(a, b - a);
}

std::string lower_ascii(std::string s)
{
    for (char &c : s)
        if ((unsigned char)c < 0x80)
            c = (char)std::tolower((unsigned char)c);
    return s;
}

bool parse_clock(const std::string &s, int &out_ms)
{
    // Supported: mm:ss, mm:ss.x, mm:ss.xx, mm:ss.xxx, hh:mm:ss.xx? at least mm:ss
    const size_t colon = s.find(':');
    if (colon == std::string::npos)
        return false;
    int parts[3] = {0, 0, 0};
    int part_count = 0;
    size_t pos = 0;
    while (pos <= s.size() && part_count < 3)
    {
        const size_t next = s.find(':', pos);
        const std::string item = s.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        if (item.empty())
            return false;
        for (char c : item)
        {
            if (!std::isdigit((unsigned char)c) && c != '.')
                return false;
        }
        if (next == std::string::npos)
        {
            // seconds part (or minutes if hh:mm)
            const size_t dot = item.find('.');
            const std::string whole = item.substr(0, dot);
            const std::string frac = dot == std::string::npos ? "" : item.substr(dot + 1);
            if (whole.empty())
                return false;
            parts[part_count++] = std::atoi(whole.c_str());
            int frac_ms = 0;
            if (!frac.empty())
            {
                std::string f = frac.substr(0, 3);
                while (f.size() < 3)
                    f.push_back('0');
                frac_ms = std::atoi(f.c_str());
            }
            if (part_count == 2)
                out_ms = (parts[0] * 60 + parts[1]) * 1000 + frac_ms;
            else if (part_count == 3)
                out_ms = ((parts[0] * 60 + parts[1]) * 60 + parts[2]) * 1000 + frac_ms;
            else
                return false;
            return true;
        }
        const size_t dot = item.find('.');
        if (dot != std::string::npos)
            return false;
        parts[part_count++] = std::atoi(item.c_str());
        pos = next + 1;
    }
    return false;
}

bool is_special_token(const std::string &s)
{
    return s.size() >= 2 && s.front() == '<' && s.back() == '>';
}

int find_in_vocab(const Vocab &v, const std::string &s)
{
    for (const auto &p : v.entries)
        if (p.first == s)
            return p.second;
    return -1;
}

bool is_letterish_cp(uint32_t cp)
{
    if (cp < 0x80)
        return std::isalnum((unsigned char)cp) != 0;
    if (cp >= 0x1F000 && cp <= 0x1FAFF)
        return false; // emoji
    if (cp >= 0x2600 && cp <= 0x27BF)
        return false; // symbols/dingbats/music notes
    if (cp == 0x266A || cp == 0x266B || cp == 0x266C || cp == 0x2669)
        return false;
    return true;
}

} // namespace

int Vocab::find(const std::string &token) const
{
    auto it = lookup.find(token);
    return it == lookup.end() ? -1 : it->second;
}

bool parse_vocab_json(const std::string &json, Vocab &out, std::string &error)
{
    out = Vocab{};
    jsonv::Value root;
    std::string parse_err;
    if (!jsonv::Value::parse(json, root, parse_err))
    {
        error = "Invalid vocab.json: " + parse_err;
        return false;
    }
    const jsonv::Value *obj = &root;
    if (root.is_object() && root.get("vocab").is_object())
        obj = &root.get("vocab");
    if (!obj->is_object())
    {
        error = "vocab.json must be a JSON object mapping tokens to ids";
        return false;
    }
    int max_id = -1;
    for (const auto &m : obj->members())
    {
        int id = (int)m.second.as_int(-1);
        if (id < 0)
            continue;
        out.entries.emplace_back(m.first, id);
        out.lookup[m.first] = id;
        max_id = std::max(max_id, id);
    }
    if (out.entries.empty() || max_id < 0)
    {
        error = "vocab.json has no token ids";
        return false;
    }
    out.size = max_id + 1;
    out.id_to_token.assign((size_t)out.size, std::string());
    for (const auto &p : out.entries)
        if (p.second >= 0 && p.second < out.size)
            out.id_to_token[(size_t)p.second] = p.first;

    out.pad_id = out.find("<pad>");
    out.blank_id = out.find("<blank>");
    if (out.blank_id < 0)
        out.blank_id = out.pad_id >= 0 ? out.pad_id : 0;
    out.star_id = out.find("<star>");
    if (out.star_id < 0)
        out.star_id = out.find("<star>");
    if (out.star_id < 0)
        out.star_id = out.find("*");
    out.unk_id = out.find("<unk>");
    out.delimiter_id = out.find("|");
    if (out.delimiter_id < 0)
        out.delimiter_id = out.find("\xE2\x96\x81"); // sentencepiece â–
    return true;
}

bool load_vocab_file(const std::string &path, Vocab &out, std::string &error)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        error = "Could not open vocab: " + path;
        return false;
    }
    std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!parse_vocab_json(json, out, error))
        return false;
    if (out.blank_id < 0 || out.blank_id >= out.size)
    {
        error = "vocab.json has an invalid blank token id";
        return false;
    }
    return true;
}

std::vector<Codepoint> decode_utf8(const std::string &text)
{
    std::vector<Codepoint> out;
    size_t i = 0;
    while (i < text.size())
    {
        const unsigned char c = (unsigned char)text[i];
        size_t len = 1;
        uint32_t cp = c;
        if (c >= 0xF0)
        {
            len = 4;
            cp = c & 0x07;
        }
        else if (c >= 0xE0)
        {
            len = 3;
            cp = c & 0x0F;
        }
        else if (c >= 0xC0)
        {
            len = 2;
            cp = c & 0x1F;
        }
        if (i + len > text.size())
        {
            len = 1;
            cp = c;
        }
        else
        {
            for (size_t k = 1; k < len; ++k)
            {
                const unsigned char cc = (unsigned char)text[i + k];
                if ((cc & 0xC0) != 0x80)
                {
                    len = 1;
                    cp = c;
                    break;
                }
                cp = (cp << 6) | (cc & 0x3F);
            }
        }
        out.push_back({cp, i, i + len});
        i += len;
    }
    return out;
}

std::string encode_utf8(uint32_t cp)
{
    std::string out;
    if (cp <= 0x7F)
    {
        out.push_back((char)cp);
    }
    else if (cp <= 0x7FF)
    {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
    else if (cp <= 0xFFFF)
    {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
    else
    {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
    return out;
}

uint32_t fold_lower_codepoint(uint32_t cp)
{
    if (cp >= 'A' && cp <= 'Z')
        return cp + 32;
    // Cyrillic Ð-Ð¯ / Ð -> Ð°-Ñ / Ñ‘
    if (cp >= 0x0410 && cp <= 0x042F)
        return cp + 0x20;
    if (cp == 0x0401)
        return 0x0451;
    // Latin-1 uppercase accented range
    if (cp >= 0x00C0 && cp <= 0x00DE && cp != 0x00D7)
        return cp + 0x20;
    // Romanian / Serbian / Croatian uppercase
    if (cp == 0x0102) return 0x0103; // Ä‚ -> Äƒ
    if (cp == 0x010C) return 0x010D; // ÄŒ
    if (cp == 0x0106) return 0x0107; // Ä†
    if (cp == 0x0110) return 0x0111; // Ä
    if (cp == 0x0160) return 0x0161; // Å 
    if (cp == 0x017D) return 0x017E; // Å½
    if (cp == 0x0218) return 0x0219; // È˜
    if (cp == 0x021A) return 0x021B; // Èš
    if (cp == 0x00C2) return 0x00E2;
    if (cp == 0x00CE) return 0x00EE;
    // Ukrainian / Serbian extras uppercase
    if (cp >= 0x0400 && cp <= 0x040F)
        return cp + 0x50;
    if (cp == 0x0404) return 0x0454;
    if (cp == 0x0406) return 0x0456;
    if (cp == 0x0407) return 0x0457;
    if (cp == 0x0408) return 0x0458;
    if (cp == 0x0409) return 0x0459;
    if (cp == 0x040A) return 0x045A;
    if (cp == 0x040B) return 0x045B;
    if (cp == 0x040C) return 0x045C;
    if (cp == 0x040E) return 0x045E;
    if (cp == 0x040F) return 0x045F;
    if (cp == 0x0490) return 0x0491; // Ò
    if (cp == 0x0405) return 0x0455; // Ð…
    if (cp == 0x0402) return 0x0452; // Ð‚
    if (cp == 0x0409) return 0x0459; // Ð‰
    if (cp == 0x040A) return 0x045A; // ÐŠ
    if (cp == 0x040F) return 0x045F; // Ð
    if (cp == 0x040B) return 0x045B; // Ð‹
    return cp;
}

bool is_latin_vowel(uint32_t cp)
{
    cp = fold_lower_codepoint(cp);
    switch (cp)
    {
    case 'a': case 'e': case 'i': case 'o': case 'u': case 'y':
    case 0x0103: // Äƒ
    case 0x00E2: // Ã¢
    case 0x00EE: // Ã®
    case 0x0101: case 0x0113: case 0x012B: case 0x014D: case 0x016B: // macrons
        return true;
    default:
        return false;
    }
}

bool is_cyrillic_vowel(uint32_t cp)
{
    cp = fold_lower_codepoint(cp);
    switch (cp)
    {
    case 0x0430: // Ð°
    case 0x0435: // Ðµ
    case 0x0451: // Ñ‘
    case 0x0438: // Ð¸
    case 0x043E: // Ð¾
    case 0x0443: // Ñƒ
    case 0x044B: // Ñ‹
    case 0x044D: // Ñ
    case 0x044E: // ÑŽ
    case 0x044F: // Ñ
    case 0x0456: // Ñ–
    case 0x0457: // Ñ—
    case 0x0454: // Ñ”
        return true;
    default:
        return false;
    }
}

std::string transliterate_codepoint(uint32_t cp)
{
    cp = fold_lower_codepoint(cp);
    // Latin accents / Romanian / Serbian
    switch (cp)
    {
    case 0x0103: return "a"; // Äƒ
    case 0x00E2: return "a"; // Ã¢
    case 0x00EE: return "i"; // Ã®
    case 0x0219: return "s"; // È™
    case 0x021B: return "t"; // È›
    case 0x015F: return "s"; // ÅŸ
    case 0x0163: return "t"; // Å£
    case 0x010D: return "c"; // Ä
    case 0x0107: return "c"; // Ä‡
    case 0x0111: return "dj"; // Ä‘
    case 0x0161: return "s"; // Å¡
    case 0x017E: return "z"; // Å¾
    case 0x00E0: case 0x00E1: case 0x00E4: case 0x00E5: case 0x0105: return "a";
    case 0x00E7: return "c";
    case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB: case 0x0119: return "e";
    case 0x00EC: case 0x00ED: case 0x00EF: case 0x012F: return "i";
    case 0x00F1: return "n";
    case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5: case 0x00F6: case 0x00F8: case 0x014D: return "o";
    case 0x0159: return "r";
    case 0x015B: case 0x015D: case 0x0167: return "s";
    case 0x00F9: case 0x00FA: case 0x00FB: case 0x00FC: case 0x016F: return "u";
    case 0x00FD: case 0x00FF: return "y";
    case 0x017A: case 0x017C: return "z";
    case 0x00DF: return "ss";
    default:
        break;
    }
    // Cyrillic transliteration (Russian base + Ukrainian/Serbian letters)
    switch (cp)
    {
    case 0x0430: return "a";
    case 0x0431: return "b";
    case 0x0432: return "v";
    case 0x0433: return "g";
    case 0x0491: return "g";
    case 0x0434: return "d";
    case 0x0435: return "e";
    case 0x0451: return "e";
    case 0x0454: return "ye";
    case 0x0436: return "zh";
    case 0x0437: return "z";
    case 0x0438: return "i";
    case 0x0456: return "i";
    case 0x0457: return "yi";
    case 0x0439: return "y";
    case 0x043A: return "k";
    case 0x043B: return "l";
    case 0x0459: return "lj";
    case 0x043C: return "m";
    case 0x043D: return "n";
    case 0x045A: return "nj";
    case 0x043E: return "o";
    case 0x043F: return "p";
    case 0x0440: return "r";
    case 0x0441: return "s";
    case 0x0442: return "t";
    case 0x045B: return "c";
    case 0x0452: return "dj";
    case 0x0443: return "u";
    case 0x0444: return "f";
    case 0x0445: return "kh";
    case 0x0446: return "ts";
    case 0x0447: return "ch";
    case 0x045F: return "dz";
    case 0x0448: return "sh";
    case 0x0449: return "shch";
    case 0x044A: return "";
    case 0x044B: return "y";
    case 0x044C: return "";
    case 0x044D: return "e";
    case 0x044E: return "yu";
    case 0x044F: return "ya";
    case 0x0455: return "dz";
    default:
        break;
    }
    if (cp < 0x80)
    {
        if (std::isalnum((unsigned char)cp))
            return std::string(1, (char)cp);
        return "";
    }
    // Generic Latin characters are left for the caller to drop (they are
    // punctuation/symbols unless they were direct vocab entries).
    return "";
}

bool map_codepoint_to_ids(uint32_t cp, const Vocab &vocab,
                          std::vector<int> &ids, std::vector<std::string> &mapped)
{
    ids.clear();
    mapped.clear();
    auto try_direct = [&](uint32_t c) -> bool {
        const std::string glyph = encode_utf8(c);
        const int id = vocab.find(glyph);
        if (id >= 0 && !is_special_token(glyph))
        {
            ids.push_back(id);
            mapped.push_back(glyph);
            return true;
        }
        return false;
    };
    if (try_direct(cp))
        return true;
    const uint32_t lower = fold_lower_codepoint(cp);
    if (lower != cp && try_direct(lower))
        return true;
    // Directly check the lowered codepoint's glyph only if the vocab has it;
    // otherwise transliterate into the model alphabet.
    const std::string trans = transliterate_codepoint(cp);
    if (trans.empty())
        return false;
    for (const Codepoint &tc : decode_utf8(trans))
    {
        if (try_direct(tc.cp))
            continue;
        const uint32_t tl = fold_lower_codepoint(tc.cp);
        if (tl != tc.cp && try_direct(tl))
            continue;
        // If vocab has no direct char, try lowercase/ASCII letters.
        const std::string s = encode_utf8(tl);
        const int id = vocab.find(s);
        if (id >= 0 && !is_special_token(s))
        {
            ids.push_back(id);
            mapped.push_back(s);
        }
    }
    return !ids.empty();
}

std::string normalize_word_for_test(const std::string &word, const Vocab &vocab)
{
    std::string out;
    for (const Codepoint &cp : decode_utf8(word))
    {
        std::vector<int> ids;
        std::vector<std::string> mapped;
        if (map_codepoint_to_ids(cp.cp, vocab, ids, mapped))
            for (const std::string &m : mapped)
                out += m;
    }
    return out;
}

bool is_filtered_annotation_line(const std::string &text)
{
    const std::string t = trim_copy(text);
    if (t.empty())
        return true;
    if (t.front() == '[' && t.back() == ']')
        return true;
    if (t.front() == '(' && t.back() == ')')
    {
        const std::string inside = lower_ascii(trim_copy(t.substr(1, t.size() - 2)));
        if (inside.empty())
            return true;
        bool all_digits_x = true;
        for (char c : inside)
            if (!std::isdigit((unsigned char)c) && c != 'x' && c != 'X' && !std::isspace((unsigned char)c))
                all_digits_x = false;
        if (all_digits_x || inside.find("repeat") != std::string::npos ||
            inside.find("instrumental") != std::string::npos ||
            inside.find("chorus") != std::string::npos ||
            inside.find("verse") != std::string::npos ||
            inside.find("bridge") != std::string::npos ||
            inside.find("solo") != std::string::npos ||
            inside.find("ad-lib") != std::string::npos ||
            inside.find("x2") != std::string::npos || inside.find("x3") != std::string::npos ||
            inside.find("2x") != std::string::npos || inside.find("3x") != std::string::npos)
            return true;
    }
    const std::string low = lower_ascii(t);
    static const char *const credits[] = {
        "lyrics by", "lyric by", "written by", "produced by", "composed by",
        "mixed by", "mastered by", "arranged by", "performed by", "vocals by",
        "music by", "words by", "published by", "copyright", "credits:"};
    for (const char *c : credits)
        if (low.rfind(c, 0) == 0)
            return true;
    // Remove bracketed annotations and repeat markers, then require some
    // actual letter/digit content. This filters lines like
    // "[Chorus] (x2) â™ª" while leaving real sung lines that happen to contain
    // an inline annotation.
    std::string residue;
    for (size_t i = 0; i < t.size();)
    {
        if (t[i] == '[')
        {
            const size_t close = t.find(']', i + 1);
            if (close != std::string::npos)
            {
                i = close + 1;
                continue;
            }
        }
        if (t[i] == '(')
        {
            const size_t close = t.find(')', i + 1);
            if (close != std::string::npos)
            {
                const std::string inside = lower_ascii(trim_copy(t.substr(i + 1, close - i - 1)));
                bool repeat_like = inside.empty();
                bool only_repeat_chars = true;
                for (char c : inside)
                    if (!std::isdigit((unsigned char)c) && c != 'x' && c != 'X' &&
                        !std::isspace((unsigned char)c))
                        only_repeat_chars = false;
                if (only_repeat_chars || inside.find("repeat") != std::string::npos ||
                    inside.find("instrumental") != std::string::npos ||
                    inside.find("chorus") != std::string::npos ||
                    inside.find("verse") != std::string::npos ||
                    inside.find("bridge") != std::string::npos ||
                    inside.find("solo") != std::string::npos ||
                    inside.find("ad-lib") != std::string::npos)
                    repeat_like = true;
                if (repeat_like)
                {
                    i = close + 1;
                    continue;
                }
            }
        }
        residue.push_back(t[i++]);
    }
    bool has_letter = false;
    for (const Codepoint &cp : decode_utf8(residue))
    {
        if (is_letterish_cp(cp.cp))
        {
            has_letter = true;
            break;
        }
    }
    return !has_letter;
}

// Parse an optional Apple-Music style voice prefix (`v1:`, `v2:`, `v12:`) at
// the start of a lyric body. Returns true and advances `body` when present.
bool strip_voice_prefix(std::string &body, std::string &voice_id)
{
    size_t i = 0;
    while (i < body.size() && (body[i] == ' ' || body[i] == '\t'))
        ++i;
    size_t j = i;
    if (j >= body.size() || body[j] != 'v')
        return false;
    ++j;
    size_t digits_start = j;
    while (j < body.size() && std::isdigit((unsigned char)body[j]))
        ++j;
    if (j == digits_start || j >= body.size() || body[j] != ':')
        return false;
    voice_id = body.substr(i, j - i);
    body.erase(0, j + 1);
    return true;
}

std::string strip_word_timestamps(const std::string &raw)
{
    std::string out;
    size_t i = 0;
    while (i < raw.size())
    {
        if (raw[i] == '<')
        {
            const size_t close = raw.find('>', i + 1);
            if (close != std::string::npos)
            {
                int dummy = 0;
                if (parse_clock(raw.substr(i + 1, close - i - 1), dummy))
                {
                    i = close + 1;
                    continue;
                }
            }
        }
        out.push_back(raw[i++]);
    }
    return out;
}

// Remove inline [bg:...] spans from `raw`, collecting their timestamp-free
// text into `bg_text`. Nested word timestamps inside the span are ignored for
// the plain backing display text.
std::string extract_bg_spans(const std::string &raw, std::string &bg_text)
{
    std::string out;
    size_t i = 0;
    while (i < raw.size())
    {
        if (i + 4 <= raw.size() && raw.compare(i, 4, "[bg:") == 0)
        {
            const size_t close = raw.find(']', i + 4);
            if (close != std::string::npos)
            {
                std::string inside = strip_word_timestamps(raw.substr(i + 4, close - (i + 4)));
                std::string trimmed = trim_copy(xml_unescape(inside));
                if (!trimmed.empty())
                {
                    if (!bg_text.empty())
                        bg_text += " ";
                    bg_text += trimmed;
                }
                if (!out.empty() && out.back() != ' ')
                    out.push_back(' ');
                i = close + 1;
                continue;
            }
        }
        out.push_back(raw[i++]);
    }
    return out;
}

std::string strip_inline_tags_for_display(const std::string &raw)
{
    return trim_copy(strip_word_timestamps(raw));
}

std::vector<RawLyricLine> parse_lyrics_text(const std::string &text, bool &had_anchors)
{
    std::vector<RawLyricLine> lines;
    had_anchors = false;
    bool any_timed = false;
    std::string input = text;
    if (input.size() >= 3 && (unsigned char)input[0] == 0xEF &&
        (unsigned char)input[1] == 0xBB && (unsigned char)input[2] == 0xBF)
        input.erase(0, 3);
    size_t pos = 0;
    while (pos < input.size())
    {
        size_t end = input.find('\n', pos);
        if (end == std::string::npos)
            end = input.size();
        std::string raw = input.substr(pos, end - pos);
        if (!raw.empty() && raw.back() == '\r')
            raw.pop_back();
        pos = end + 1;
        if (raw.empty())
        {
            lines.push_back({std::string(), -1, -1});
            continue;
        }
        if (raw[0] == '[')
        {
            const size_t close = raw.find(']');
            if (close != std::string::npos)
            {
                const std::string tag = raw.substr(1, close - 1);
                if (tag.find(':') != std::string::npos)
                {
                    int ms = 0;
                    if (parse_clock(tag, ms))
                    {
                        RawLyricLine line;
                        line.start_ms = ms;
                        line.end_ms = -1;
                        std::string body = raw.substr(close + 1);
                        strip_voice_prefix(body, line.voice_id);
                        std::string bg_text;
                        std::string main = extract_bg_spans(body, bg_text);
                        line.text = strip_inline_tags_for_display(main);
                        line.bg_text = trim_copy(bg_text);
                        // Parenthetical full lyric lines are backing-vocal
                        // candidates when a karaoke stem is available.
                        const std::string trimmed = trim_copy(line.text);
                        if (line.bg_text.empty() && trimmed.size() > 2 &&
                            trimmed.front() == '(' && trimmed.back() == ')' &&
                            !is_filtered_annotation_line(trimmed))
                        {
                            line.bg_candidate = true;
                            line.bg_text = trim_copy(trimmed.substr(1, trimmed.size() - 2));
                        }
                        lines.push_back(std::move(line));
                        any_timed = true;
                        continue;
                    }
                    // [ar:artist] and other metadata tags are not lyric lines.
                    if (tag.find_first_of("0123456789") == std::string::npos)
                        continue;
                }
            }
        }
        {
            RawLyricLine line;
            std::string body = raw;
            strip_voice_prefix(body, line.voice_id);
            std::string bg_text;
            std::string main = extract_bg_spans(body, bg_text);
            line.text = strip_inline_tags_for_display(main);
            line.bg_text = trim_copy(bg_text);
            const std::string trimmed = trim_copy(line.text);
            if (line.bg_text.empty() && trimmed.size() > 2 &&
                trimmed.front() == '(' && trimmed.back() == ')' &&
                !is_filtered_annotation_line(trimmed))
            {
                line.bg_candidate = true;
                line.bg_text = trim_copy(trimmed.substr(1, trimmed.size() - 2));
            }
            lines.push_back(std::move(line));
        }
    }
    if (!any_timed)
    {
        for (RawLyricLine &l : lines)
        {
            l.start_ms = -1;
            l.end_ms = -1;
        }
    }
    else
    {
        // Trim trailing blank lines; compute end timestamps from the next
        // timed line where available.
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (lines[i].start_ms < 0)
                continue;
            int next_start = -1;
            for (size_t j = i + 1; j < lines.size(); ++j)
            {
                if (lines[j].start_ms >= 0)
                {
                    next_start = lines[j].start_ms;
                    break;
                }
            }
            lines[i].end_ms = next_start > lines[i].start_ms ? next_start
                                                             : lines[i].start_ms + 4000;
        }
        while (!lines.empty() && trim_copy(lines.back().text).empty())
            lines.pop_back();
        bool all = !lines.empty();
        for (const RawLyricLine &l : lines)
        {
            if (trim_copy(l.text).empty())
                continue;
            if (is_filtered_annotation_line(l.text))
                continue;
            if (l.start_ms < 0)
                all = false;
        }
        had_anchors = all;
    }
    return lines;
}

PreparedLyrics prepare_lyrics(const std::vector<RawLyricLine> &lines, const Vocab &vocab)
{
    PreparedLyrics out;
    for (size_t li = 0; li < lines.size(); ++li)
    {
        PreparedLine pl;
        pl.line_idx = (int)li;
        pl.text = lines[li].text;
        pl.voice_id = lines[li].voice_id;
        pl.bg_text = lines[li].bg_text;
        pl.bg_candidate = lines[li].bg_candidate;
        pl.filtered = is_filtered_annotation_line(lines[li].text);
        if (pl.filtered)
        {
            out.lines.push_back(std::move(pl));
            continue;
        }
        // Defensive: callers may hand us text that still carries voice/tag
        // markers (e.g. direct test input); normalize them away before CTC.
        std::string line = lines[li].text;
        {
            std::string voice_tmp;
            strip_voice_prefix(line, voice_tmp);
            if (pl.voice_id.empty())
                pl.voice_id = voice_tmp;
            std::string bg_tmp;
            line = extract_bg_spans(line, bg_tmp);
            if (pl.bg_text.empty())
                pl.bg_text = trim_copy(bg_tmp);
            line = strip_inline_tags_for_display(line);
        }
        size_t pos = 0;
        bool prev_word_had_tokens = false;
        while (pos < line.size())
        {
            while (pos < line.size() && std::isspace((unsigned char)line[pos]))
                ++pos;
            if (pos >= line.size())
                break;
            size_t wend = pos;
            while (wend < line.size() && !std::isspace((unsigned char)line[wend]))
                ++wend;
            PreparedWord pw;
            pw.word_idx = (int)pl.words.size();
            pw.text = line.substr(pos, wend - pos);
            const std::string &word = pw.text;
            for (const Codepoint &cp : decode_utf8(word))
            {
                std::vector<int> ids;
                std::vector<std::string> mapped;
                if (!map_codepoint_to_ids(cp.cp, vocab, ids, mapped))
                    continue;
                const std::string src = encode_utf8(cp.cp);
                for (size_t k = 0; k < ids.size() && k < mapped.size(); ++k)
                {
                    PreparedToken tok;
                    tok.line_idx = (int)li;
                    tok.word_idx = pw.word_idx;
                    tok.char_start_byte = cp.start_byte;
                    tok.char_end_byte = cp.end_byte;
                    tok.id = ids[k];
                    tok.mapped = mapped[k];
                    tok.source = src;
                    pw.tokens.push_back(std::move(tok));
                }
            }
            if (!pw.tokens.empty())
            {
                if (prev_word_had_tokens && vocab.delimiter_id >= 0)
                {
                    PreparedToken delim;
                    delim.line_idx = (int)li;
                    delim.word_idx = -1;
                    delim.id = vocab.delimiter_id;
                    delim.mapped = "|";
                    pl.tokens.push_back(std::move(delim));
                }
                for (const PreparedToken &t : pw.tokens)
                    pl.tokens.push_back(t);
                prev_word_had_tokens = true;
                out.any_tokens = true;
            }
            pl.words.push_back(std::move(pw));
            pos = wend;
        }
        out.lines.push_back(std::move(pl));
    }
    return out;
}

std::vector<SyllableSpan> split_word_syllables(const std::string &word)
{
    const std::vector<Codepoint> cps = decode_utf8(word);
    std::vector<SyllableSpan> out;
    if (cps.empty())
        return out;
    auto is_vowel = [](uint32_t cp) {
        return is_latin_vowel(cp) || is_cyrillic_vowel(cp);
    };
    std::vector<size_t> group_start, group_end;
    for (size_t i = 0; i < cps.size();)
    {
        if (!is_vowel(cps[i].cp))
        {
            ++i;
            continue;
        }
        const size_t s = i;
        while (i < cps.size() && is_vowel(cps[i].cp))
            ++i;
        group_start.push_back(s);
        group_end.push_back(i);
    }
    if (group_start.size() <= 1)
    {
        out.push_back({word, 0, word.size()});
        return out;
    }
    std::vector<size_t> split_cp;
    split_cp.push_back(0);
    for (size_t g = 1; g < group_start.size(); ++g)
    {
        const size_t prev_end = group_end[g - 1];
        const size_t next_start = group_start[g];
        const size_t run = next_start > prev_end ? next_start - prev_end : 0;
        size_t split = next_start;
        if (run == 1)
            split = prev_end; // single consonant belongs to the next onset
        else if (run >= 2)
            split = prev_end + 1; // split after the first consonant (coda/onset)
        if (split <= split_cp.back() || split >= cps.size())
            continue;
        split_cp.push_back(split);
    }
    split_cp.push_back(cps.size());
    for (size_t i = 0; i + 1 < split_cp.size(); ++i)
    {
        const size_t b0 = cps[split_cp[i]].start_byte;
        const size_t b1 = split_cp[i + 1] >= cps.size() ? word.size()
                                                        : cps[split_cp[i + 1]].start_byte;
        if (b1 > b0)
            out.push_back({word.substr(b0, b1 - b0), b0, b1});
    }
    if (out.empty())
        out.push_back({word, 0, word.size()});
    return out;
}

std::string format_lrc_time(int ms)
{
    if (ms < 0)
        ms = 0;
    const int minutes = ms / 60000;
    const int seconds = (ms % 60000) / 1000;
    const int cs = (ms % 1000) / 10;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d.%02d", minutes, seconds, cs);
    return buf;
}

std::string xml_escape(const std::string &text)
{
    std::string out;
    out.reserve(text.size() + 4);
    for (char c : text)
    {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
        else
            out.push_back(c);
    }
    return out;
}

std::string xml_unescape(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();)
    {
        if (text[i] == '&')
        {
            if (text.compare(i, 5, "&amp;") == 0) { out += '&'; i += 5; continue; }
            if (text.compare(i, 4, "&lt;") == 0) { out += '<'; i += 4; continue; }
            if (text.compare(i, 4, "&gt;") == 0) { out += '>'; i += 4; continue; }
            if (text.compare(i, 6, "&quot;") == 0) { out += '"'; i += 6; continue; }
            if (text.compare(i, 6, "&apos;") == 0) { out += '\''; i += 6; continue; }
        }
        out.push_back(text[i++]);
    }
    return out;
}

static void sanitize_parsed_lrc_words(std::vector<ParsedLrcWord> &words,
                                      int parent_start_ms, int parent_end_ms)
{
    if (parent_end_ms < parent_start_ms)
        parent_end_ms = parent_start_ms;
    int prev_start = parent_start_ms;
    for (ParsedLrcWord &w : words)
    {
        int start = std::clamp(w.start_ms, parent_start_ms, parent_end_ms);
        if (start < prev_start)
            start = prev_start;
        start = std::clamp(start, parent_start_ms, parent_end_ms);
        const int end = std::clamp(w.end_ms, start, parent_end_ms);
        w.start_ms = start;
        w.end_ms = end;
        prev_start = start;
    }
}

static void sanitize_parsed_lrc_lines(std::vector<ParsedLrcLine> &lines)
{
    int prev_line_start = 0;
    for (ParsedLrcLine &line : lines)
    {
        if (!line.synced)
            continue;
        int start = std::max(0, line.start_ms);
        if (start < prev_line_start)
            start = prev_line_start;
        line.start_ms = start;
        prev_line_start = start;
        int end = line.end_ms;
        if (end < start)
            end = start;
        line.end_ms = end;
        sanitize_parsed_lrc_words(line.words, line.start_ms, line.end_ms);
        sanitize_parsed_lrc_words(line.bg_words, line.start_ms, line.end_ms);
    }
}

std::vector<ParsedLrcLine> parse_enhanced_lrc(const std::string &text)
{
    std::vector<ParsedLrcLine> out;
    size_t pos = 0;
    while (pos <= text.size())
    {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
            end = text.size();
        std::string raw = text.substr(pos, end - pos);
        if (!raw.empty() && raw.back() == '\r')
            raw.pop_back();
        pos = end + 1;
        if (raw.empty())
            continue;
        if (raw[0] != '[')
        {
            ParsedLrcLine line;
            std::string body = raw;
            strip_voice_prefix(body, line.voice_id);
            std::string bg;
            body = extract_bg_spans(body, bg);
            line.text = strip_inline_tags_for_display(body);
            line.bg_text = trim_copy(bg);
            if (!line.bg_text.empty())
                line.is_bg = line.text.empty();
            line.synced = false;
            if (!line.text.empty() || !line.bg_text.empty())
                out.push_back(std::move(line));
            continue;
        }
        const size_t close = raw.find(']');
        if (close == std::string::npos || close + 1 >= raw.size())
            continue;
        int line_start_ms = 0;
        if (!parse_clock(raw.substr(1, close - 1), line_start_ms))
            continue;
        ParsedLrcLine line;
        line.start_ms = line_start_ms;
        line.synced = true;
        std::string body = raw.substr(close + 1);
        strip_voice_prefix(body, line.voice_id);

        auto parse_segment = [&](const std::string &seg,
                                 std::vector<ParsedLrcWord> &words,
                                 std::string &plain) -> bool {
            bool saw_inline = false;
            bool any_word = false;
            int cur_start = -1;
            std::string cur;
            auto flush = [&]() {
                if (cur.empty())
                    return;
                if (!saw_inline)
                {
                    cur.clear();
                    return;
                }
                ParsedLrcWord w;
                w.text = xml_unescape(cur);
                w.start_ms = cur_start >= 0 ? cur_start : line_start_ms;
                if (w.text.find_first_not_of(" \t") != std::string::npos)
                {
                    words.push_back(std::move(w));
                    any_word = true;
                }
                cur.clear();
            };
            size_t i = 0;
            while (i < seg.size())
            {
                if (seg[i] == '<')
                {
                    const size_t gt = seg.find('>', i + 1);
                    if (gt != std::string::npos)
                    {
                        int ms = 0;
                        if (parse_clock(seg.substr(i + 1, gt - i - 1), ms))
                        {
                            saw_inline = true;
                            flush();
                            cur_start = ms;
                            i = gt + 1;
                            continue;
                        }
                    }
                }
                cur.push_back(seg[i++]);
            }
            flush();
            if (!any_word)
            {
                words.clear();
                plain = trim_copy(xml_unescape(strip_word_timestamps(seg)));
                return false;
            }
            std::string joined;
            for (const ParsedLrcWord &w : words)
                joined += w.text;
            plain = trim_copy(joined);
            return true;
        };

        // Split the body into lead and [bg:...] segments while respecting any
        // inline <MM:SS.cc> timestamps inside each segment.
        std::vector<std::pair<std::string, bool>> segments;
        std::string pending;
        for (size_t i = 0; i < body.size();)
        {
            if (i + 4 <= body.size() && body.compare(i, 4, "[bg:") == 0)
            {
                const size_t bclose = body.find(']', i + 4);
                if (bclose != std::string::npos)
                {
                    if (!pending.empty())
                    {
                        segments.emplace_back(std::move(pending), false);
                        pending.clear();
                    }
                    segments.emplace_back(body.substr(i + 4, bclose - (i + 4)), true);
                    i = bclose + 1;
                    continue;
                }
            }
            pending.push_back(body[i++]);
        }
        if (!pending.empty() || segments.empty())
            segments.emplace_back(std::move(pending), false);

        std::string lead_plain, bg_plain;
        bool have_lead_text = false;
        for (const auto &seg : segments)
        {
            if (!seg.second)
            {
                if (seg.first.empty())
                    continue;
                const bool timed = parse_segment(seg.first, line.words, lead_plain);
                if (timed)
                {
                    have_lead_text = true;
                    line.start_ms = line.words.front().start_ms;
                }
                else if (!lead_plain.empty())
                    have_lead_text = true;
            }
            else
            {
                std::string part;
                parse_segment(seg.first, line.bg_words, part);
                if (!part.empty())
                {
                    if (!line.bg_text.empty())
                        line.bg_text += " ";
                    line.bg_text += part;
                }
            }
        }
        // Plain lead text: if there were no word timestamps, preserve the
        // original display string (tags stripped, XML unescaped).
        if (line.words.empty())
        {
            if (!have_lead_text)
                lead_plain = trim_copy(xml_unescape(strip_word_timestamps(body)));
            line.text = lead_plain;
        }
        else
        {
            std::string joined;
            for (const ParsedLrcWord &w : line.words)
                joined += w.text;
            line.text = trim_copy(joined);
        }
        if (line.words.empty() && !line.bg_words.empty())
        {
            line.is_bg = true;
            if (line.text.empty())
            {
                std::string joined;
                for (const ParsedLrcWord &w : line.bg_words)
                    joined += w.text;
                line.text = trim_copy(joined);
            }
        }
        else if (line.words.empty() && line.text.empty() && !line.bg_text.empty())
        {
            line.is_bg = true;
            line.text = line.bg_text;
        }
        if (!line.text.empty() || !line.words.empty() || !line.bg_words.empty() ||
            !line.bg_text.empty())
            out.push_back(std::move(line));
    }
    auto resolve_end = [](std::vector<ParsedLrcWord> &words, int next_ms,
                          int fallback_start) {
        for (size_t w = 0; w < words.size(); ++w)
        {
            if (words[w].start_ms < 0)
                words[w].start_ms = fallback_start;
            if (words[w].end_ms <= words[w].start_ms)
            {
                int end = w + 1 < words.size() ? words[w + 1].start_ms : next_ms;
                if (end <= words[w].start_ms)
                    end = words[w].start_ms + 50;
                words[w].end_ms = end;
            }
        }
    };
    for (size_t i = 0; i < out.size(); ++i)
    {
        ParsedLrcLine &l = out[i];
        int next = -1;
        for (size_t j = i + 1; j < out.size(); ++j)
            if (out[j].synced)
            {
                next = out[j].start_ms;
                break;
            }
        resolve_end(l.words, next, l.start_ms);
        resolve_end(l.bg_words, next, l.start_ms);
        if (!l.words.empty() && l.start_ms > l.words.front().start_ms)
            l.start_ms = l.words.front().start_ms;
        l.end_ms = next > l.start_ms ? next
                                    : (l.bg_words.empty()
                                           ? (l.words.empty() ? l.start_ms + 4000
                                                              : l.words.back().end_ms)
                                           : l.bg_words.back().end_ms);
        if (l.end_ms < l.start_ms)
            l.end_ms = l.start_ms;
    }
    sanitize_parsed_lrc_lines(out);
    return out;
}

static void serialize_lrc_words(std::string &out,
                                const std::vector<WordTiming> &words)
{
    for (size_t w = 0; w < words.size(); ++w)
    {
        const WordTiming &word = words[w];
        int start_ms = (int)std::lround(std::max(0.0, word.start_sec) * 1000.0);
        out += "<" + format_lrc_time(start_ms) + ">";
        out += xml_escape(word.text);
        if (w + 1 < words.size() &&
            (word.text.empty() ||
             !std::isspace((unsigned char)word.text.back())))
            out += " ";
    }
}

std::string serialize_enhanced_lrc(const std::vector<LineTiming> &lines)
{
    std::string out;
    for (const LineTiming &line : lines)
    {
        int start = std::max(0, line.start_ms);
        out += "[" + format_lrc_time(start) + "]";
        if (!line.voice_id.empty())
            out += line.voice_id + ":";
        if (line.filtered)
        {
            out += line.text;
            out += "\n";
            continue;
        }
        if (line.words.empty() && line.bg_words.empty() && line.bg_text.empty())
        {
            out += line.text;
            out += "\n";
            continue;
        }
        bool primary = !line.words.empty() && !line.is_bg;
        if (primary)
            serialize_lrc_words(out, line.words);
        if (!line.is_bg && !line.bg_words.empty())
        {
            if (primary && !out.empty() && out.back() != ' ')
                out += " ";
            out += "[bg:";
            serialize_lrc_words(out, line.bg_words);
            out += "]";
        }
        else if (!line.is_bg && !line.bg_text.empty())
        {
            if (primary && !out.empty() && out.back() != ' ')
                out += " ";
            out += "[bg:" + xml_escape(line.bg_text) + "]";
        }
        else if (line.is_bg && !line.words.empty())
        {
            out += "[bg:";
            serialize_lrc_words(out, line.words);
            out += "]";
        }
        else if (line.is_bg && !line.bg_words.empty())
        {
            out += "[bg:";
            serialize_lrc_words(out, line.bg_words);
            out += "]";
        }
        else if (!primary)
        {
            out += line.text;
        }
        out += "\n";
    }
    return out;
}

std::string serialize_enhanced_lrc(const std::vector<ParsedLrcLine> &lines)
{
    std::vector<LineTiming> tmp;
    for (const ParsedLrcLine &l : lines)
    {
        LineTiming lt;
        lt.text = l.text;
        lt.start_ms = l.start_ms;
        lt.end_ms = l.end_ms;
        lt.voice_id = l.voice_id;
        lt.is_bg = l.is_bg;
        lt.bg_text = l.bg_text;
        for (const ParsedLrcWord &w : l.words)
        {
            WordTiming wt;
            wt.text = w.text;
            wt.start_sec = w.start_ms / 1000.0;
            wt.end_sec = w.end_ms / 1000.0;
            lt.words.push_back(std::move(wt));
        }
        for (const ParsedLrcWord &w : l.bg_words)
        {
            WordTiming wt;
            wt.text = w.text;
            wt.start_sec = w.start_ms / 1000.0;
            wt.end_sec = w.end_ms / 1000.0;
            lt.bg_words.push_back(std::move(wt));
        }
        tmp.push_back(std::move(lt));
    }
    return serialize_enhanced_lrc(tmp);
}
void normalize_syllable_spans(std::vector<SyllableTiming> &syllables,
                              double word_start, double word_end)
{
    if (syllables.empty())
        return;
    const size_t n = syllables.size();
    if (word_end <= word_start)
        word_end = word_start + 0.001 * (double)n;
    const double min_span = 0.001;
    if (word_end - word_start < min_span * (double)n)
        word_end = word_start + min_span * (double)n;
    // First clamp every span into the word range.
    for (SyllableTiming &s : syllables)
    {
        s.start_sec = std::clamp(s.start_sec, word_start, word_end);
        s.end_sec = std::clamp(s.end_sec, word_start, word_end);
        if (s.end_sec <= s.start_sec)
            s.end_sec = std::min(word_end, s.start_sec + min_span);
    }
    // Forward pass: start >= previous end, end > start.
    for (size_t i = 0; i < n; ++i)
    {
        if (i > 0 && syllables[i].start_sec < syllables[i - 1].end_sec)
            syllables[i].start_sec = syllables[i - 1].end_sec;
        if (syllables[i].start_sec >= word_end)
            syllables[i].start_sec = std::max(word_start, word_end - min_span);
        if (syllables[i].end_sec <= syllables[i].start_sec)
            syllables[i].end_sec = std::min(word_end,
                                            syllables[i].start_sec + min_span);
    }
    // If monotonic clamping pushed a later span's start to word_end, pull
    // earlier spans back so every syllable remains non-empty inside the word.
    for (size_t i = n; i-- > 0;)
    {
        if (syllables[i].end_sec > word_end)
            syllables[i].end_sec = word_end;
        if (syllables[i].start_sec >= syllables[i].end_sec)
        {
            const double latest = std::max(word_start,
                                           word_end - min_span * (double)(n - i));
            syllables[i].start_sec = std::min(latest, syllables[i].end_sec - min_span);
            if (syllables[i].start_sec < word_start)
                syllables[i].start_sec = word_start;
            syllables[i].end_sec = std::min(word_end,
                                            std::max(syllables[i].start_sec + min_span,
                                                     syllables[i].end_sec));
        }
        if (i + 1 < n)
        {
            syllables[i].end_sec = std::min(syllables[i].end_sec,
                                            syllables[i + 1].start_sec);
            if (syllables[i].end_sec <= syllables[i].start_sec)
            {
                const double room = syllables[i + 1].start_sec - syllables[i].start_sec;
                if (room > min_span)
                    syllables[i].end_sec = syllables[i].start_sec + room;
                else
                {
                    syllables[i + 1].start_sec = std::min(word_end - min_span,
                                                          syllables[i].start_sec + min_span);
                    syllables[i].end_sec = syllables[i + 1].start_sec;
                }
            }
        }
    }
    // Final monotonic guard.
    double prev_end = word_start;
    for (size_t i = 0; i < n; ++i)
    {
        SyllableTiming &s = syllables[i];
        if (s.start_sec < prev_end)
            s.start_sec = prev_end;
        if (s.start_sec >= word_end)
            s.start_sec = std::max(word_start, word_end - min_span);
        if (s.end_sec <= s.start_sec)
            s.end_sec = std::min(word_end, s.start_sec + min_span);
        if (s.end_sec <= s.start_sec)
            s.end_sec = s.start_sec + min_span;
        prev_end = s.end_sec;
    }
}

namespace
{
int quantize_cs_ms(int ms)
{
    if (ms < 0)
        ms = 0;
    return (ms / 10) * 10;
}

void sanitize_word_list(std::vector<WordTiming> &words, int line_start_ms,
                        int &line_end_ms)
{
    if (words.empty())
        return;
    auto w_start_ms = [](const WordTiming &w) {
        return (int)std::lround(std::max(0.0, w.start_sec) * 1000.0);
    };
    auto w_end_ms = [](const WordTiming &w) {
        return (int)std::lround(std::max(0.0, w.end_sec) * 1000.0);
    };
    // Ensure the parent line span is large enough to contain its words.
    int max_end = line_start_ms;
    for (const WordTiming &w : words)
        max_end = std::max(max_end, std::max(w_start_ms(w), w_end_ms(w)));
    if (line_end_ms < max_end)
        line_end_ms = max_end;
    const int line_end_bound = std::max(line_start_ms, line_end_ms);
    int prev_start = line_start_ms;
    int prev_end = line_start_ms;
    for (size_t i = 0; i < words.size(); ++i)
    {
        WordTiming &w = words[i];
        int ws = quantize_cs_ms(w_start_ms(w));
        int we = quantize_cs_ms(w_end_ms(w));
        ws = std::clamp(ws, line_start_ms, line_end_bound);
        if (i > 0)
        {
            // Prefer non-overlap when there is room before the next word/end.
            const int next_room = line_end_bound;
            int target = std::max(ws, prev_end);
            if (target > next_room)
                target = next_room;
            // If clamped at the end with no room, fall back to non-decreasing
            // starts so the timestamp order is still strict.
            if (target < prev_start)
                target = prev_start;
            ws = target;
        }
        else
        {
            ws = std::max(ws, line_start_ms);
            if (ws < prev_start)
                ws = prev_start;
        }
        we = std::max(we, ws + 10);
        if (we > line_end_bound)
        {
            // Allow the parent span to extend for a real word tail instead of
            // crushing the word to a zero-width span.
            line_end_ms = std::max(line_end_ms, we);
        }
        w.start_sec = ws / 1000.0;
        w.end_sec = we / 1000.0;
        prev_start = ws;
        prev_end = we;
        // Squeeze syllables into the sanitized word span and enforce strict
        // non-overlapping monotonicity after centisecond quantization.
        if (!w.syllables.empty())
        {
            for (SyllableTiming &s : w.syllables)
            {
                const int ss = quantize_cs_ms((int)std::lround(std::max(0.0, s.start_sec) * 1000.0));
                const int se = quantize_cs_ms((int)std::lround(std::max(0.0, s.end_sec) * 1000.0));
                s.start_sec = std::clamp(ss, ws, std::max(ws, we - 10)) / 1000.0;
                s.end_sec = std::clamp(se, ws + 10, std::max(ws + 10, we)) / 1000.0;
            }
            normalize_syllable_spans(w.syllables, w.start_sec, w.end_sec);
            // Final cs-quantized strict monotonic pass for syllables.
            int s_prev_start = ws;
            int s_prev_end = ws;
            const int max_s = std::max(ws + 10, we);
            for (size_t si = 0; si < w.syllables.size(); ++si)
            {
                SyllableTiming &s = w.syllables[si];
                int ss = quantize_cs_ms((int)std::lround(s.start_sec * 1000.0));
                int se = quantize_cs_ms((int)std::lround(s.end_sec * 1000.0));
                if (si > 0)
                {
                    ss = std::max(ss, s_prev_end);
                    if (ss < s_prev_start)
                        ss = s_prev_start;
                }
                ss = std::clamp(ss, ws, max_s - 10);
                se = std::max(se, ss + 10);
                if (si + 1 < w.syllables.size() && se > max_s)
                    se = max_s;
                s.start_sec = ss / 1000.0;
                s.end_sec = se / 1000.0;
                s_prev_start = ss;
                s_prev_end = se;
            }
        }
    }
    if (line_end_ms < prev_end)
        line_end_ms = prev_end;
    if (line_end_ms < line_start_ms)
        line_end_ms = line_start_ms;
}

void apply_final_stem_bounds(std::vector<WordTiming> &words)
{
    // Defensive final guard for callers that mutate times directly.
    int prev_end_ms = 0;
    bool have_prev = false;
    for (WordTiming &w : words)
    {
        int ws = w.start_sec < 0.0 ? 0 : (int)std::lround(w.start_sec * 1000.0);
        int we = w.end_sec < 0.0 ? 0 : (int)std::lround(w.end_sec * 1000.0);
        if (have_prev && ws < prev_end_ms)
            ws = prev_end_ms;
        if (we < ws + 10)
            we = ws + 10;
        w.start_sec = ws / 1000.0;
        w.end_sec = we / 1000.0;
        prev_end_ms = we;
        have_prev = true;
        if (!w.syllables.empty())
        {
            int s_prev = ws;
            for (size_t si = 0; si < w.syllables.size(); ++si)
            {
                SyllableTiming &s = w.syllables[si];
                int ss = s.start_sec < 0.0 ? ws : (int)std::lround(s.start_sec * 1000.0);
                int se = s.end_sec < 0.0 ? ws : (int)std::lround(s.end_sec * 1000.0);
                if (si > 0 && ss < s_prev)
                    ss = s_prev;
                if (ss < ws)
                    ss = ws;
                if (se < ss + 10)
                    se = ss + 10;
                s.start_sec = ss / 1000.0;
                s.end_sec = se / 1000.0;
                s_prev = se;
            }
        }
    }
}
} // namespace

void round_timings_to_centiseconds(std::vector<LineTiming> &lines)
{
    for (LineTiming &line : lines)
    {
        line.start_ms = quantize_cs_ms(line.start_ms);
        line.end_ms = quantize_cs_ms(line.end_ms);
        auto quant_words = [](std::vector<WordTiming> &words) {
            for (WordTiming &w : words)
            {
                const int ws = quantize_cs_ms((int)std::lround(std::max(0.0, w.start_sec) * 1000.0));
                const int we = quantize_cs_ms((int)std::lround(std::max(0.0, w.end_sec) * 1000.0));
                w.start_sec = ws / 1000.0;
                w.end_sec = std::max(we, ws + 10) / 1000.0;
                for (SyllableTiming &s : w.syllables)
                {
                    const int ss = quantize_cs_ms((int)std::lround(std::max(0.0, s.start_sec) * 1000.0));
                    const int se = quantize_cs_ms((int)std::lround(std::max(0.0, s.end_sec) * 1000.0));
                    s.start_sec = ss / 1000.0;
                    s.end_sec = std::max(se, ss + 10) / 1000.0;
                }
            }
        };
        quant_words(line.words);
        quant_words(line.bg_words);
    }
}

void sanitize_line_timings(std::vector<LineTiming> &lines)
{
    int prev_line_start = 0;
    int prev_line_end = 0;
    for (LineTiming &line : lines)
    {
        line.start_ms = std::max(0, line.start_ms);
        if (line.start_ms < prev_line_start)
            line.start_ms = prev_line_start;
        if (line.end_ms < line.start_ms)
            line.end_ms = line.start_ms;
        // Preserve the previous line's start ordering; keep line ends sane.
        sanitize_word_list(line.words, line.start_ms, line.end_ms);
        apply_final_stem_bounds(line.words);
        sanitize_word_list(line.bg_words, line.start_ms, line.end_ms);
        apply_final_stem_bounds(line.bg_words);
        if (!line.words.empty())
        {
            const int first = (int)std::lround(line.words.front().start_sec * 1000.0);
            const int last = (int)std::lround(line.words.back().end_sec * 1000.0);
            if (line.start_ms < first && line.start_ms == 0)
                line.start_ms = first;
            if (line.end_ms < last)
                line.end_ms = last;
        }
        if (!line.bg_words.empty())
        {
            const int last = (int)std::lround(line.bg_words.back().end_sec * 1000.0);
            if (line.end_ms < last)
                line.end_ms = last;
        }
        if (line.end_ms < line.start_ms)
            line.end_ms = line.start_ms;
        prev_line_start = line.start_ms;
        prev_line_end = line.end_ms;
        (void)prev_line_end;
    }
}

void sanitize_and_round_timings(std::vector<LineTiming> &lines)
{
    round_timings_to_centiseconds(lines);
    sanitize_line_timings(lines);
    round_timings_to_centiseconds(lines);
    sanitize_line_timings(lines);
}

} // namespace align
