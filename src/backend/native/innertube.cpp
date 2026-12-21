#include "innertube.h"

#include "http.h"
#include "json_value.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

#ifdef P100_HAVE_OPENSSL
#include <openssl/sha.h>
#endif

namespace native
{
namespace
{
// Client config used by yt-dlp for its "JSLess" path. VISIONOS currently
// returns plain streaming URLs and never asks for a JS challenge or a PoToken,
// which is why this resolver needs neither.
constexpr const char *kClientName = "VISIONOS";
constexpr const char *kClientVersion = "1.02";
constexpr const char *kClientId = "101";
constexpr const char *kClientUa =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 "
    "(KHTML, like Gecko) Version/26.0 Safari/605.1.15";
constexpr const char *kPageUa =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/120.0.0.0 Safari/537.36";
// WEB_REMIX player requests: yt-dlp uses a current desktop Chrome UA and the
// rolled client version from the watch page (extracted into the session).
constexpr const char *kWebUa =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, "
    "like Gecko) Chrome/157.0.0.0 Safari/537.36";
constexpr const char *kWebVersionFallback = "1.20261208.11.00";

struct Session
{
    std::string cookies;
    std::string visitor;
    std::string account; // browser.json Cookie header the session was built from
    std::string player_js_url;
    std::string client_version;
    std::chrono::steady_clock::time_point at{};
    bool valid = false;
};

std::mutex g_session_mutex;
Session g_session;

// The app signs in through a WebView and stores the request headers it uses in
// <config>/browser.json. The `cookie` value is a full Cookie header, so it can
// be handed to the native resolver unchanged. Without it the anonymous VISIONOS
// client is refused (LOGIN_REQUIRED) for most licensed music, which is why the
// native path used to fall back to yt-dlp for everything that was not cached.
std::string config_dir()
{
    if (const char *override_dir = getenv("P100_CONFIG_DIR");
        override_dir && *override_dir)
        return override_dir;
#ifdef P100_WINDOWS
    if (const char *appdata = getenv("APPDATA"); appdata && *appdata)
        return (std::filesystem::path(appdata) / "crossfade").string();
    if (const char *home = getenv("USERPROFILE"); home && *home)
        return (std::filesystem::path(home) / ".config" / "crossfade").string();
#else
    if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        return (std::filesystem::path(xdg) / "crossfade").string();
    if (const char *home = getenv("HOME"); home && *home)
        return (std::filesystem::path(home) / ".config" / "crossfade").string();
#endif
    return ".";
}

std::string file_text(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "";
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string account_cookies()
{
    const std::string path =
        (std::filesystem::path(config_dir()) / "browser.json").string();
    const std::string text = file_text(path);
    if (text.empty())
        return "";
    jsonv::Value root;
    std::string error;
    if (!jsonv::Value::parse(text, root, error))
        return "";
    std::string cookies = root.str("cookie");
    // A header value with line breaks would corrupt the Cookie header.
    cookies.erase(std::remove_if(cookies.begin(), cookies.end(),
                                 [](char c) { return c == '\r' || c == '\n'; }),
                  cookies.end());
    return cookies;
}

std::mutex g_trace_mutex;
std::vector<ResolveTrace> g_traces;

std::string percent_decode(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] == '%' && i + 2 < s.size())
        {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                out += (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

std::string cookie_value(const std::string &jar, const std::string &name)
{
    std::size_t pos = 0;
    while (pos < jar.size())
    {
        while (pos < jar.size() && (jar[pos] == ' ' || jar[pos] == ';'))
            ++pos;
        const std::size_t end = jar.find(';', pos);
        const std::string pair = jar.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == name)
            return pair.substr(eq + 1);
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    return "";
}

std::string sha1_hex(const std::string &s)
{
#ifdef P100_HAVE_OPENSSL
    unsigned char digest[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char *>(s.data()), s.size(), digest);
    char out[SHA_DIGEST_LENGTH * 2 + 1];
    for (int i = 0; i < SHA_DIGEST_LENGTH; ++i)
        std::snprintf(out + i * 2, 3, "%02x", digest[i]);
    return std::string(out, SHA_DIGEST_LENGTH * 2);
#else
    (void)s;
    return "";
#endif
}

std::string sapisid_authorization(const std::string &jar)
{
    std::string sapisid = cookie_value(jar, "SAPISID");
    if (sapisid.empty())
        sapisid = cookie_value(jar, "__Secure-3PAPISID");
    if (sapisid.empty())
        return "";
    const long long ts = (long long)std::time(nullptr);
    const std::string prefix = std::to_string(ts) + " ";
    const std::string origin = " https://music.youtube.com";
    std::string auth = "SAPISIDHASH " + std::to_string(ts) + "_" +
                       sha1_hex(prefix + sapisid + origin);
    const std::pair<const char *, const char *> extra[] = {
        {"__Secure-1PAPISID", "SAPISID1PHASH"},
        {"__Secure-3PAPISID", "SAPISID3PHASH"},
    };
    for (const auto &[cookie, scheme] : extra)
    {
        const std::string value = cookie_value(jar, cookie);
        if (!value.empty())
            auth += " " + std::string(scheme) + " " + std::to_string(ts) + "_" +
                    sha1_hex(prefix + value + origin);
    }
    return auth;
}

std::string query_value(const std::string &url, const std::string &name)
{
    const std::size_t q = url.find('?');
    if (q == std::string::npos)
        return "";
    std::size_t pos = q + 1;
    while (pos < url.size())
    {
        const std::size_t end = url.find('&', pos);
        const std::string pair = url.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == name)
            return percent_decode(pair.substr(eq + 1));
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    return "";
}

std::string set_query_value(const std::string &url, const std::string &name,
                            const std::string &value)
{
    const std::size_t q = url.find('?');
    if (q == std::string::npos)
        return url + (url.empty() ? "" : "?") + name + "=" + value;
    std::size_t pos = q + 1;
    while (pos <= url.size())
    {
        const std::size_t end = url.find('&', pos);
        const std::string pair = url.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == name)
            return url.substr(0, pos) + name + "=" + value +
                   (end == std::string::npos ? "" : url.substr(end));
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    return url + "&" + name + "=" + value;
}

constexpr long long kSessionTtlSec = 3 * 60 * 60;
constexpr std::size_t kTraceMax = 64;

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
                char b[8];
                std::snprintf(b, sizeof(b), "\\u%04x", c);
                out += b;
            }
            else
                out += static_cast<char>(c);
        }
    }
    return out;
}

std::string trim_str(const std::string &s)
{
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r' || s[a] == 0xC2))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r'))
        --b;
    // A leading UTF-8 non-breaking space (C2 A0) survives the byte checks above.
    if (a + 1 < b && (unsigned char)s[a] == 0xC2 && (unsigned char)s[a + 1] == 0xA0)
        a += 2;
    return s.substr(a, b - a);
}

int parse_duration(const std::string &s)
{
    int parts[3] = {0, 0, 0};
    int n = 0, value = 0;
    bool any = false;
    for (char c : s)
    {
        if (c >= '0' && c <= '9')
        {
            value = value * 10 + (c - '0');
            any = true;
        }
        else if (c == ':')
        {
            if (n < 2)
                parts[n++] = value;
            value = 0;
        }
    }
    if (!any)
        return 0;
    if (n == 0)
        return value;
    if (n == 1)
        return parts[0] * 60 + value;
    return parts[0] * 3600 + parts[1] * 60 + value;
}

// Manifest text of a runs array ("a", " • ", "b" -> "a • b").
std::string runs_text(const jsonv::Value &runs)
{
    std::string out;
    if (!runs.is_array())
        return out;
    for (std::size_t i = 0; i < runs.size(); ++i)
        out += runs.at(i).str("text");
    return out;
}

// Split a subtitle's runs into segments at the " • " separators.
std::vector<std::string> split_runs(const jsonv::Value &runs)
{
    std::vector<std::string> out(1);
    if (!runs.is_array())
        return out;
    for (std::size_t i = 0; i < runs.size(); ++i)
    {
        const std::string t = runs.at(i).str("text");
        if (t.find("\xE2\x80\xA2") != std::string::npos) // UTF-8 bullet
        {
            out.push_back(std::string());
            continue;
        }
        out.back() += t;
    }
    for (std::string &s : out)
        s = trim_str(s);
    return out;
}

void collect_rows(const jsonv::Value &node, std::vector<const jsonv::Value *> &out,
                  int depth)
{
    if (depth > 64)
        return;
    if (node.is_object())
    {
        const jsonv::Value &r = node["musicResponsiveListItemRenderer"];
        if (!r.is_null())
            out.push_back(&r);
        for (const auto &kv : node.members())
            collect_rows(kv.second, out, depth + 1);
    }
    else if (node.is_array())
    {
        for (std::size_t i = 0; i < node.size(); ++i)
            collect_rows(node.at(i), out, depth + 1);
    }
}

std::string row_title(const jsonv::Value &r)
{
    const jsonv::Value &runs =
        r["flexColumns"].at(0)["musicResponsiveListItemFlexColumnRenderer"]["text"]["runs"];
    return trim_str(runs_text(runs));
}

std::vector<std::string> row_subtitle(const jsonv::Value &r)
{
    const jsonv::Value &runs =
        r["flexColumns"].at(1)["musicResponsiveListItemFlexColumnRenderer"]["text"]["runs"];
    return split_runs(runs);
}

std::string row_thumb(const jsonv::Value &r)
{
    const jsonv::Value &th =
        r["thumbnail"]["musicThumbnailRenderer"]["thumbnail"]["thumbnails"];
    std::string best;
    if (th.is_array())
        for (std::size_t i = 0; i < th.size(); ++i)
        {
            const std::string u = th.at(i).str("url");
            if (!u.empty())
                best = u;
        }
    return best;
}

long long age_seconds(const Session &s)
{
    if (!s.valid)
        return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::steady_clock::now() - s.at)
        .count();
}

bool session_fresh(const Session &s)
{
    return s.valid && age_seconds(s) < kSessionTtlSec && !s.visitor.empty();
}

std::string extract_visitor(const std::string &html)
{
    const std::string needle = "\"VISITOR_DATA\":\"";
    const std::size_t at = html.find(needle);
    if (at == std::string::npos)
        return "";
    const std::size_t begin = at + needle.size();
    const std::size_t end = html.find('"', begin);
    if (end == std::string::npos || end == begin)
        return "";
    return html.substr(begin, end - begin);
}

std::string extract_client_version(const std::string &html)
{
    const char *needle = "\"INNERTUBE_CLIENT_VERSION\":\"";
    const std::size_t pos = html.find(needle);
    if (pos == std::string::npos)
        return "";
    const std::size_t begin = pos + std::strlen(needle);
    const std::size_t end = html.find('"', begin);
    return end == std::string::npos ? "" : html.substr(begin, end - begin);
}

// The player JS URL is in the watch page's ytcfg. The web client needs it to
// solve the sig/n challenges; it changes with each player rollout.
std::string extract_player_js(const std::string &html){
    const char *keys[] = {"\"PLAYER_JS_URL\":\"", "\"jsUrl\":\""};
    for (const char *needle : keys)
    {
        const std::size_t pos = html.find(needle);
        if (pos == std::string::npos)
            continue;
        const std::size_t begin = pos + std::strlen(needle);
        const std::size_t end = html.find('"', begin);
        if (end != std::string::npos && end > begin)
            return html.substr(begin, end - begin);
    }
    return "";
}

// scheme://host/path, query stripped: URLs carry the client IP and signature.
std::string url_prefix(const std::string &url){
    const std::size_t scheme = url.find("://");
    const std::size_t path = url.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    return url.substr(0, path == std::string::npos ? url.size() : path);
}

bool refresh_session(ResolveTrace &trace)
{
    // Start from the signed-in session so the VISITOR_DATA belongs to the
    // account (and so licensed tracks stop being LOGIN_REQUIRED).
    std::string jar = account_cookies();
    const bool signed_in = !jar.empty();
    std::vector<HttpHeader> headers = {
        {"User-Agent", kPageUa},
        {"Accept-Language", "en-US,en;q=0.9"},
        {"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
    };
    // The watch page sets the visitor cookies and embeds VISITOR_DATA in
    // ytcfg. Any video id works; the session is not tied to the content.
    // A blocked watch page (HTTP 429 / google.com/sorry) is common after a
    // burst of resolves, and the home page carries the same VISITOR_DATA.
    const char *pages[] = {"https://www.youtube.com/watch?v=dQw4w9WgXcQ",
                           "https://www.youtube.com/"};
    std::string visitor;
    std::string player_js;
    std::string client_version;
    HttpResult res;
    for (const char *url : pages)
    {
        res = http_get(url, headers, jar);
        trace.page_bytes = res.bytes;
        trace.session_ms = res.ms;
        if (!res.ok)
            continue;
        visitor = extract_visitor(res.body);
        if (player_js.empty())
            player_js = extract_player_js(res.body);
        if (client_version.empty())
            client_version = extract_client_version(res.body);
        if (!visitor.empty())
            break;
    }
    trace.account = signed_in;
    if (!res.ok)
    {
        trace.error = "session: " + res.error;
        return false;
    }
    if (visitor.empty())
    {
        trace.error = "session: no VISITOR_DATA";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_session_mutex);
    g_session.cookies = jar;
    g_session.visitor = visitor;
    g_session.account = signed_in ? account_cookies() : "";
    g_session.player_js_url = player_js;
    g_session.client_version = client_version;
    g_session.at = std::chrono::steady_clock::now();
    g_session.valid = true;
    return true;
}

std::string player_body(const std::string &video_id, const std::string &visitor)
{
    // Constructed by hand: a few fixed fields, no user data, no escaping
    // issues (video ids are [A-Za-z0-9_-]{11} and the visitor id is
    // URL-safe base64).
    std::string body;
    body.reserve(512);
    body += "{\"context\":{\"client\":{";
    body += "\"clientName\":\"" + std::string(kClientName) + "\",";
    body += "\"clientVersion\":\"" + std::string(kClientVersion) + "\",";
    body += "\"deviceMake\":\"Apple\",";
    body += "\"deviceModel\":\"RealityDevice17,1\",";
    body += "\"userAgent\":\"" + std::string(kClientUa) + "\",";
    body += "\"osName\":\"visionOS\",";
    body += "\"osVersion\":\"26.5.23O471\",";
    body += "\"hl\":\"en\",\"gl\":\"US\",";
    body += "\"visitorData\":\"" + visitor + "\"";
    body += "}},\"videoId\":\"" + video_id + "\",";
    body += "\"contentCheckOk\":true,\"racyCheckOk\":true}";
    return body;
}

bool pick_format(const jsonv::Value &root, StreamResult &out, ResolveTrace &trace)
{
    const jsonv::Value &sd = root["streamingData"];
    if (sd.is_null())
    {
        trace.error = "no streamingData";
        return false;
    }

    struct Candidate
    {
        int score;
        int itag;
        int bitrate;
        std::string mime;
        std::string url;
    };
    std::vector<Candidate> found;
    auto scan = [&](const jsonv::Value &list) {
        if (!list.is_array())
            return;
        trace.formats += (int)list.size();
        for (std::size_t i = 0; i < list.size(); ++i)
        {
            const jsonv::Value &f = list.at(i);
            const std::string mime = f.str("mimeType");
            const std::string url = f.str("url");
            if (mime.rfind("audio/", 0) != 0 || url.empty())
                continue;
            const int itag = (int)f["itag"].as_int();
            const int bitrate = (int)f["bitrate"].as_int();
            // Prefer the known audio-only itags, then bitrate.
            int score = bitrate;
            if (itag == 251)
                score += 10000000; // opus 160k
            else if (itag == 250)
                score += 5000000;
            else if (itag == 140)
                score += 2000000;
            if (mime.find("opus") != std::string::npos || mime.find("webm") != std::string::npos)
                score += 100000;
            found.push_back({score, itag, bitrate, mime, url});
        }
    };
    scan(sd["adaptiveFormats"]);
    scan(sd["formats"]);
    trace.audio_formats = (int)found.size();

    if (!found.empty())
    {
        const Candidate &best =
            *std::max_element(found.begin(), found.end(),
                              [](const Candidate &a, const Candidate &b) {
                                  return a.score < b.score;
                              });
        out.ok = true;
        out.url = best.url;
        out.itag = best.itag;
        out.bitrate = best.bitrate;
        out.mime = best.mime;
        return true;
    }

    // Some clients only expose a master HLS playlist. mpv/ffmpeg can play it.
    const std::string hls = sd.str("hlsManifestUrl");
    if (!hls.empty())
    {
        out.ok = true;
        out.url = hls;
        out.hls = true;
        out.mime = "application/vnd.apple.mpegurl";
        return true;
    }
    trace.error = "no audio formats";
    return false;
}

bool player_call(const std::string &video_id, bool refresh, jsonv::Value &root,
                 ResolveTrace &trace)
{
    trace.video_id = video_id;
    trace.epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const auto total_start = std::chrono::steady_clock::now();

    const std::string account = account_cookies();
    bool reuse_session = false;
    bool session_account = false;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        reuse_session = !refresh && session_fresh(g_session) &&
                        account == g_session.account;
        session_account = !g_session.account.empty();
    }
    if (!reuse_session)
    {
        trace.session_hit = false;
        trace.session_refreshed = refresh;
        if (!refresh_session(trace))
            return false;
    }
    else
    {
        trace.session_hit = true;
        trace.account = session_account;
    }

    std::string cookies, visitor;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        cookies = g_session.cookies;
        visitor = g_session.visitor;
    }

    std::vector<HttpHeader> headers = {
        {"User-Agent", kClientUa},
        {"X-YouTube-Client-Name", kClientId},
        {"X-YouTube-Client-Version", kClientVersion},
        {"X-Goog-Visitor-Id", visitor},
        {"Origin", "https://www.youtube.com"},
        {"Referer", "https://www.youtube.com/"},
        {"Accept-Language", "en"},
    };
    const HttpResult res = http_post_json(
        "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
        player_body(video_id, visitor), headers, cookies);
    trace.player_ms = res.ms;
    trace.player_bytes = res.bytes;
    trace.total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - total_start)
                         .count();
    if (!res.ok)
    {
        trace.error = "player: " + res.error;
        return false;
    }

    std::string parse_error;
    if (!jsonv::Value::parse(res.body, root, parse_error))
    {
        trace.error = "player json: " + parse_error;
        return false;
    }
    trace.status = root["playabilityStatus"].str("status");
    trace.reason = root["playabilityStatus"].str("reason");
    return true;
}

bool attempt(const std::string &video_id, StreamResult &out, bool refresh)
{
    ResolveTrace &trace = out.trace;
    jsonv::Value root;
    if (!player_call(video_id, refresh, root, trace))
        return false;
    if (trace.status != "OK")
    {
        trace.error = trace.reason.empty() ? ("playability " + trace.status)
                                           : trace.reason;
        return false;
    }
    if (!pick_format(root, out, trace))
        return false;
    trace.itag = out.itag;
    trace.bitrate = out.bitrate;
    trace.hls = out.hls;
    trace.url_prefix = url_prefix(out.url);
    return true;
}

void record(const ResolveTrace &trace)
{
    std::lock_guard<std::mutex> lock(g_trace_mutex);
    g_traces.insert(g_traces.begin(), trace);
    if (g_traces.size() > kTraceMax)
        g_traces.resize(kTraceMax);
}
} // namespace

StreamResult resolve_audio(const std::string &video_id)
{
    StreamResult out;
    out.trace.video_id = video_id;
    if (video_id.size() != 11)
    {
        out.error = "bad video id";
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }
    if (!http_available())
    {
        out.error = "native backend needs TLS (OpenSSL)";
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }

    // One retry with a fresh session: stale visitor cookies are the usual
    // reason a player call starts returning LOGIN_REQUIRED. A bot-check or a
    // 429 is not a session problem, and refreshing the (2 MB) watch page for
    // it just feeds the rate limiter, so those return immediately.
    if (!attempt(video_id, out, false))
    {
        const bool throttled =
            out.trace.status == "LOGIN_REQUIRED" ||
            out.trace.error.find("429") != std::string::npos ||
            out.trace.error.find("Too Many Requests") != std::string::npos;
        if (throttled)
        {
            out.error = out.trace.error;
            record(out.trace);
            return out;
        }
        StreamResult retry;
        retry.trace = out.trace;
        if (attempt(video_id, retry, true))
        {
            retry.trace.session_refreshed = true;
            record(retry.trace);
            return retry;
        }
        out.error = retry.trace.error;
        out.trace = retry.trace;
    }
    if (!out.ok)
        out.error = out.trace.error;
    record(out.trace);
    return out;
}

WebStreamResult resolve_web_stream(const std::string &video_id)
{
    WebStreamResult out;
    out.trace.video_id = video_id;
    out.trace.client = "WEB_REMIX";
    if (video_id.size() != 11)
    {
        out.error = "bad video id";
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }
    if (!http_available())
    {
        out.error = "native backend needs TLS (OpenSSL)";
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }
    const std::string account = account_cookies();
    bool reuse_session = false;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        reuse_session = session_fresh(g_session) &&
                        account == g_session.account &&
                        !g_session.player_js_url.empty() &&
                        !g_session.client_version.empty();
    }
    if (!reuse_session)
    {
        if (!refresh_session(out.trace))
        {
            out.error = out.trace.error;
            record(out.trace);
            return out;
        }
    }
    else
        out.trace.session_hit = true;

    std::string cookies, visitor, player_js, version;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        cookies = g_session.cookies;
        visitor = g_session.visitor;
        player_js = g_session.player_js_url;
        version = g_session.client_version;
    }
    out.player_js_url = player_js;
    if (visitor.empty())
    {
        out.error = "session: no VISITOR_DATA";
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }
    if (version.empty() || version[0] != '1')
        version = kWebVersionFallback;
    out.trace.account = !account.empty();

    std::string body;
    body.reserve(512);
    body += "{\"context\":{\"client\":{\"clientName\":\"WEB_REMIX\",";
    body += "\"clientVersion\":\"" + version + "\",";
    body += "\"hl\":\"en\",\"gl\":\"US\",";
    body += "\"userAgent\":\"" + std::string(kWebUa) + "\",";
    body += "\"visitorData\":\"" + visitor + "\"";
    body += "}},\"videoId\":\"" + video_id + "\",";
    body += "\"contentCheckOk\":true,\"racyCheckOk\":true}";

    std::vector<HttpHeader> headers = {
        {"User-Agent", kWebUa},
        {"Content-Type", "application/json"},
        {"X-YouTube-Client-Name", "67"},
        {"X-YouTube-Client-Version", version},
        {"X-Goog-Visitor-Id", visitor},
        {"X-Origin", "https://music.youtube.com"},
        {"Origin", "https://music.youtube.com"},
        {"Referer", "https://music.youtube.com/"},
        {"Accept-Language", "en-US,en;q=0.9"},
    };
    const std::string auth = sapisid_authorization(cookies);
    if (!auth.empty())
    {
        headers.push_back({"Authorization", auth});
        headers.push_back({"X-Goog-AuthUser", "0"});
        headers.push_back({"X-YouTube-Bootstrap-Logged-In", "true"});
    }

    const auto total_start = std::chrono::steady_clock::now();
    const HttpResult res = http_post_json(
        "https://music.youtube.com/youtubei/v1/player?prettyPrint=false",
        body, headers, cookies);
    out.trace.player_ms = res.ms;
    out.trace.player_bytes = res.bytes;
    out.trace.total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - total_start)
                             .count();
    if (!res.ok)
    {
        out.error = "player: " + res.error;
        if (!res.body.empty())
            out.error += " " + res.body.substr(0, 140);
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }
    jsonv::Value root;
    std::string parse_error;
    if (!jsonv::Value::parse(res.body, root, parse_error))
    {
        out.error = "player json: " + parse_error;
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }
    out.trace.status = root["playabilityStatus"].str("status");
    out.trace.reason = root["playabilityStatus"].str("reason");
    if (out.trace.status != "OK")
    {
        out.error = out.trace.reason.empty()
                        ? ("playability " + out.trace.status)
                        : out.trace.reason;
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }

    struct Candidate
    {
        int score = 0;
        int itag = 0;
        int bitrate = 0;
        std::string mime;
        std::string url;
        std::string sig;
        std::string sp;
        std::string n;
    };
    Candidate best;
    std::size_t formats = 0, audio = 0;
    auto scan = [&](const jsonv::Value &list) {
        if (!list.is_array())
            return;
        formats += list.size();
        for (std::size_t i = 0; i < list.size(); ++i)
        {
            const jsonv::Value &f = list.at(i);
            const std::string mime = f.str("mimeType");
            if (mime.rfind("audio/", 0) != 0)
                continue;
            Candidate c;
            c.mime = mime;
            c.itag = (int)f["itag"].as_int();
            c.bitrate = (int)f["bitrate"].as_int();
            c.url = f.str("url");
            std::string cipher = f.str("signatureCipher");
            if (cipher.empty())
                cipher = f.str("cipher");
            if (!cipher.empty())
            {
                // cipher is a small query string: s=...&sp=sig&url=https%3A...
                std::string s, sp, u;
                std::size_t pos = 0;
                while (pos <= cipher.size())
                {
                    const std::size_t end = cipher.find('&', pos);
                    const std::string pair = cipher.substr(
                        pos, end == std::string::npos ? std::string::npos
                                                     : end - pos);
                    const std::size_t eq = pair.find('=');
                    if (eq != std::string::npos)
                    {
                        const std::string key = pair.substr(0, eq);
                        const std::string value = pair.substr(eq + 1);
                        if (key == "s")
                            s = percent_decode(value);
                        else if (key == "sp")
                            sp = percent_decode(value);
                        else if (key == "url")
                            u = percent_decode(value);
                    }
                    if (end == std::string::npos)
                        break;
                    pos = end + 1;
                }
                if (u.empty())
                    continue;
                c.url = u;
                c.sig = s;
                c.sp = sp.empty() ? "sig" : sp;
            }
            if (c.url.empty())
                continue;
            c.n = query_value(c.url, "n");
            int score = c.bitrate;
            if (c.itag == 251)
                score += 10000000;
            else if (c.itag == 250)
                score += 5000000;
            else if (c.itag == 140)
                score += 2000000;
            if (mime.find("opus") != std::string::npos ||
                mime.find("webm") != std::string::npos)
                score += 100000;
            ++audio;
            if (score > best.score)
            {
                best = c;
                best.score = score;
            }
        }
    };
    scan(root["streamingData"]["adaptiveFormats"]);
    scan(root["streamingData"]["formats"]);
    out.trace.formats = (int)formats;
    out.trace.audio_formats = (int)audio;
    if (best.url.empty())
    {
        out.error = "no audio formats";
        out.trace.error = out.error;
        record(out.trace);
        return out;
    }
    out.ok = true;
    out.url = best.url;
    out.sig = best.sig;
    out.sig_param = best.sp;
    out.n = best.n;
    out.itag = best.itag;
    out.bitrate = best.bitrate;
    out.mime = best.mime;
    out.trace.itag = best.itag;
    out.trace.bitrate = best.bitrate;
    out.trace.url_prefix = url_prefix(best.url);
    record(out.trace);
    return out;
}

bool search_root(const std::string &query, const std::string &params,
                 jsonv::Value &root, ResolveTrace &trace, std::string &error)
{
    if (query.empty())
    {
        error = "Missing query";
        return false;
    }
    if (!http_available())
    {
        error = "native backend needs TLS (OpenSSL)";
        return false;
    }
    trace.client = "WEB_REMIX";
    trace.epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const auto start = std::chrono::steady_clock::now();
    bool reuse_session = false;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        reuse_session = session_fresh(g_session);
    }
    if (!reuse_session && !refresh_session(trace))
    {
        error = trace.error;
        record(trace);
        return false;
    }
    trace.session_hit = true;
    std::string cookies, visitor;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        cookies = g_session.cookies;
        visitor = g_session.visitor;
    }
    std::string body;
    body += "{\"context\":{\"client\":{";
    body += "\"clientName\":\"WEB_REMIX\",\"clientVersion\":\"1.20241104.01.00\",";
    body += "\"hl\":\"en\",\"gl\":\"US\",\"visitorData\":\"" + visitor + "\"";
    body += "}},\"query\":\"" + json_escape(query) + "\"";
    if (!params.empty())
        body += ",\"params\":\"" + params + "\"";
    body += "}";
    std::vector<HttpHeader> headers = {
        {"User-Agent", kPageUa},
        {"X-YouTube-Client-Name", "67"},
        {"X-YouTube-Client-Version", "1.20241104.01.00"},
        {"X-Goog-Visitor-Id", visitor},
        {"Origin", "https://music.youtube.com"},
        {"Referer", "https://music.youtube.com/"},
        {"Accept-Language", "en"},
    };
    const HttpResult res = http_post_json(
        "https://music.youtube.com/youtubei/v1/search?prettyPrint=false", body, headers,
        cookies);
    trace.player_ms = res.ms;
    trace.player_bytes = res.bytes;
    if (!res.ok)
    {
        trace.error = "search: " + res.error;
        error = trace.error;
        record(trace);
        return false;
    }
    std::string parse_error;
    if (!jsonv::Value::parse(res.body, root, parse_error))
    {
        trace.error = "search json: " + parse_error;
        error = trace.error;
        record(trace);
        return false;
    }
    trace.total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count();
    return true;
}

bool search(const std::string &query, int limit, std::string &json,
            std::string &error)
{
    jsonv::Value root;
    ResolveTrace trace;
    if (!search_root(query, "EgWKAQIIAWoMEA4QChADEAQQCRAF", root, trace, error))
        return false;
    std::vector<const jsonv::Value *> rows;
    collect_rows(root, rows, 0);

    std::string out = "[";
    int found = 0;
    std::vector<std::string> seen;
    const int cap = limit > 0 ? std::min(limit, 50) : 20;
    for (const jsonv::Value *row : rows)
    {
        if (found >= cap)
            break;
        const std::string id = trim_str(row->get("playlistItemData").str("videoId"));
        if (id.size() != 11 || std::find(seen.begin(), seen.end(), id) != seen.end())
            continue;
        const std::string title = row_title(*row);
        if (title.empty())
            continue;
        const std::vector<std::string> sub = row_subtitle(*row);
        const std::string artist = sub.empty() ? std::string() : sub[0];
        const std::string album = sub.size() > 1 ? sub[1] : std::string();
        const int duration = sub.size() > 2 ? parse_duration(sub[2]) : 0;
        std::string thumb = row_thumb(*row);
        if (thumb.empty())
            thumb = "https://i.ytimg.com/vi/" + id + "/hqdefault.jpg";
        seen.push_back(id);
        if (found++)
            out += ",";
        out += "{\"id\":\"" + json_escape(id) + "\",\"title\":\"" + json_escape(title);
        out += "\",\"artist\":\"" + json_escape(artist) + "\",\"artist_id\":\"\"";
        out += ",\"album\":\"" + json_escape(album) + "\",\"album_id\":\"\"";
        out += ",\"track_number\":0,\"thumbnail_url\":\"" + json_escape(thumb) + "\"";
        out += ",\"duration_sec\":" + std::to_string(duration);
        out += ",\"url\":\"https://www.youtube.com/watch?v=" + id + "\"}";
    }
    out += "]";
    trace.status = "SEARCH";
    trace.formats = found;
    record(trace);
    if (found == 0)
    {
        error = "No results";
        return false;
    }
    json = out;
    return true;
}

bool search_albums(const std::string &query, int limit, std::string &json,
                   std::string &error)
{
    jsonv::Value root;
    ResolveTrace trace;
    if (!search_root(query, "EgWKAQIYAWoMEA4QChADEAQQCRAF", root, trace, error))
        return false;
    std::vector<const jsonv::Value *> rows;
    collect_rows(root, rows, 0);
    std::string out = "[";
    int found = 0;
    std::vector<std::string> seen;
    const int cap = limit > 0 ? std::min(limit, 50) : 20;
    for (const jsonv::Value *row : rows)
    {
        if (found >= cap)
            break;
        const std::string id =
            trim_str(row->get("navigationEndpoint")["browseEndpoint"].str("browseId"));
        const std::string title = row_title(*row);
        if (id.empty() || title.empty() ||
            std::find(seen.begin(), seen.end(), id) != seen.end())
            continue;
        const std::vector<std::string> sub = row_subtitle(*row);
        // "Album | Daft Punk | 2013"
        const std::string artist = sub.size() > 1 ? sub[1] : std::string();
        const std::string year = sub.size() > 2 ? sub[2] : std::string();
        seen.push_back(id);
        if (found++)
            out += ",";
        out += "{\"browse_id\":\"" + json_escape(id) + "\",\"title\":\"" +
               json_escape(title) + "\",\"artist\":\"" + json_escape(artist) +
               "\",\"year\":\"" + json_escape(year) + "\",\"thumbnail_url\":\"" +
               json_escape(row_thumb(*row)) + "\",\"track_count\":0}";
    }
    out += "]";
    trace.status = "SEARCH";
    trace.formats = found;
    record(trace);
    if (found == 0)
    {
        error = "No results";
        return false;
    }
    json = out;
    return true;
}

bool search_artists(const std::string &query, int limit, std::string &json,
                    std::string &error)
{
    jsonv::Value root;
    ResolveTrace trace;
    if (!search_root(query, "EgWKAQIgAWoMEA4QChADEAQQCRAF", root, trace, error))
        return false;
    std::vector<const jsonv::Value *> rows;
    collect_rows(root, rows, 0);
    std::string out = "[";
    int found = 0;
    std::vector<std::string> seen;
    const int cap = limit > 0 ? std::min(limit, 50) : 20;
    for (const jsonv::Value *row : rows)
    {
        if (found >= cap)
            break;
        const std::string id =
            trim_str(row->get("navigationEndpoint")["browseEndpoint"].str("browseId"));
        const std::string name = row_title(*row);
        if (id.empty() || name.empty() ||
            std::find(seen.begin(), seen.end(), id) != seen.end())
            continue;
        const std::vector<std::string> sub = row_subtitle(*row);
        // "Artist | 65M monthly audience"
        const std::string subscribers = sub.size() > 1 ? sub[1] : std::string();
        seen.push_back(id);
        if (found++)
            out += ",";
        out += "{\"browse_id\":\"" + json_escape(id) + "\",\"name\":\"" +
               json_escape(name) + "\",\"thumbnail_url\":\"" +
               json_escape(row_thumb(*row)) + "\",\"subscribers\":\"" +
               json_escape(subscribers) + "\"}";
    }
    out += "]";
    trace.status = "SEARCH";
    trace.formats = found;
    record(trace);
    if (found == 0)
    {
        error = "No results";
        return false;
    }
    json = out;
    return true;
}

bool watch_next(const std::string &video_id, std::string &json, std::string &error)
{
    if (video_id.size() != 11)
    {
        error = "Invalid video id";
        return false;
    }
    if (!http_available())
    {
        error = "native backend needs TLS (OpenSSL)";
        return false;
    }
    ResolveTrace trace;
    trace.video_id = video_id;
    bool reuse_session = false;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        reuse_session = session_fresh(g_session);
    }
    if (!reuse_session && !refresh_session(trace))
    {
        error = trace.error;
        return false;
    }
    std::string cookies, visitor;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        cookies = g_session.cookies;
        visitor = g_session.visitor;
    }
    std::vector<HttpHeader> headers = {
        {"User-Agent", "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36"},
        {"X-YouTube-Client-Name", "1"},
        {"X-YouTube-Client-Version", "2.20241111.01.00"},
        {"X-Goog-Visitor-Id", visitor},
        {"Origin", "https://www.youtube.com"},
        {"Referer", "https://www.youtube.com/watch?v=" + video_id},
        {"Accept-Language", "en"},
    };
    const std::string body =
        "{\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20241111.01.00\","
        "\"hl\":\"en\",\"gl\":\"US\",\"visitorData\":\"" +
        visitor + "\"}},\"videoId\":\"" + video_id + "\"}";
    const HttpResult res = http_post_json(
        "https://www.youtube.com/youtubei/v1/next?prettyPrint=false", body, headers, cookies);
    if (!res.ok)
    {
        error = "next: " + (res.error.empty() ? std::to_string(res.status) : res.error);
        return false;
    }
    json = res.body;
    return !json.empty();
}

bool fetch_meta(const std::string &video_id, std::string &json, std::string &error)
{
    if (video_id.size() != 11)
    {
        error = "Invalid video id";
        return false;
    }
    if (!http_available())
    {
        error = "native backend needs TLS (OpenSSL)";
        return false;
    }
    ResolveTrace trace;
    jsonv::Value root;
    if (!player_call(video_id, false, root, trace))
    {
        error = trace.error;
        record(trace);
        return false;
    }
    const jsonv::Value &vd = root["videoDetails"];
    if (vd.is_null())
    {
        error = "Video not found";
        record(trace);
        return false;
    }
    const std::string title = vd.str("title");
    if (title.empty())
    {
        error = "Video not found";
        record(trace);
        return false;
    }
    if (vd.boolean("isLive"))
    {
        error = "Live streams are not supported";
        record(trace);
        return false;
    }
    const std::string author = vd.str("author");
    long long length = vd["lengthSeconds"].as_int();
    if (length <= 0 && vd["lengthSeconds"].is_string())
        length = std::atoll(vd["lengthSeconds"].as_string().c_str());
    if (length <= 0)
    {
        const jsonv::Value &mf_len =
            root["microformat"]["playerMicroformatRenderer"]["lengthSeconds"];
        length = mf_len.as_int();
        if (length <= 0 && mf_len.is_string())
            length = std::atoll(mf_len.as_string().c_str());
    }
    std::string thumb;
    const jsonv::Value &thumbs = vd["thumbnail"]["thumbnails"];
    if (thumbs.is_array())
        for (std::size_t i = 0; i < thumbs.size(); ++i)
        {
            const std::string u = thumbs.at(i).str("url");
            if (!u.empty())
                thumb = u;
        }
    if (thumb.empty())
        thumb = "https://i.ytimg.com/vi/" + video_id + "/hqdefault.jpg";

    json = "{\"ok\":true,\"id\":\"" + json_escape(video_id) +
           "\",\"title\":\"" + json_escape(title) +
           "\",\"artist\":\"" + json_escape(author) +
           "\",\"durationSec\":" + std::to_string(length) +
           ",\"videoType\":\"" + json_escape(vd.str("musicVideoType")) +
           "\",\"thumbUrl\":\"" + json_escape(thumb) + "\"" +
           ",\"description\":\"" + json_escape(vd.str("shortDescription")) + "\"" +
           ",\"viewCount\":\"" +
           json_escape(root["microformat"]["playerMicroformatRenderer"].str("viewCount").empty()
                           ? vd.str("viewCount")
                           : root["microformat"]["playerMicroformatRenderer"].str("viewCount")) +
           "\",\"publishDate\":\"" +
           json_escape(root["microformat"]["playerMicroformatRenderer"].str("publishDate")) +
           "\",\"category\":\"" +
           json_escape(root["microformat"]["playerMicroformatRenderer"].str("category")) +
           "\"}";
    record(trace);
    return true;
}

bool resolve_video(const std::string &video_id, int max_height, bool fresh,
                   std::string &json, std::string &error)
{
    if (video_id.size() != 11)
    {
        error = "Invalid video id";
        return false;
    }
    if (!http_available())
    {
        error = "native backend needs TLS (OpenSSL)";
        return false;
    }
    if (max_height <= 0)
        max_height = 720;
    ResolveTrace trace;
    jsonv::Value root;
    if (!player_call(video_id, fresh, root, trace))
    {
        error = trace.error;
        record(trace);
        return false;
    }
    if (trace.status != "OK")
    {
        trace.error = trace.reason.empty() ? ("playability " + trace.status)
                                           : trace.reason;
        error = trace.error;
        record(trace);
        return false;
    }

    const jsonv::Value &adaptive = root["streamingData"]["adaptiveFormats"];
    std::string video_url, audio_url, video_mime;
    long long best_height = -1, best_audio = -1;
    bool best_video_avc = false;
    int formats = 0;
    for (std::size_t i = 0; adaptive.is_array() && i < adaptive.size(); ++i)
    {
        const jsonv::Value &f = adaptive.at(i);
        const std::string url = f.str("url");
        if (url.empty())
            continue;
        const std::string mime = f.str("mimeType");
        if (mime.rfind("video/", 0) == 0)
        {
            ++formats;
            const long long h = f["height"].as_int();
            const bool avc = mime.find("avc1") != std::string::npos;
            if (h > max_height)
                continue;
            if (h > best_height || (h == best_height && avc && !best_video_avc))
            {
                best_height = h;
                best_video_avc = avc;
                video_url = url;
                video_mime = mime;
                trace.itag = (int)f["itag"].as_int();
                trace.bitrate = (int)f["bitrate"].as_int();
            }
        }
        else if (mime.rfind("audio/", 0) == 0)
        {
            ++trace.audio_formats;
            const long long rate = f["bitrate"].as_int();
            if (rate > best_audio)
            {
                best_audio = rate;
                audio_url = url;
            }
        }
    }
    // Progressive muxed formats (rare on music.youtube.com, common on the
    // main site) carry both tracks; use one when there is no adaptive video.
    if (video_url.empty())
    {
        const jsonv::Value &progressive = root["streamingData"]["formats"];
        for (std::size_t i = 0; progressive.is_array() && i < progressive.size(); ++i)
        {
            const jsonv::Value &f = progressive.at(i);
            const std::string url = f.str("url");
            if (url.empty())
                continue;
            const long long h = f["height"].as_int();
            if (h > 0 && h <= max_height && h > best_height)
            {
                best_height = h;
                video_url = url;
                video_mime = f.str("mimeType");
                trace.itag = (int)f["itag"].as_int();
            }
        }
        if (!video_url.empty())
            audio_url.clear();
    }
    trace.formats = formats;
    if (video_url.empty())
    {
        trace.error = "no video format";
        error = trace.error;
        record(trace);
        return false;
    }
    json = "{\"video\":\"" + json_escape(video_url) + "\"";
    if (!audio_url.empty())
        json += ",\"audio\":\"" + json_escape(audio_url) + "\"";
    json += "}";
    record(trace);
    return true;
}

SessionInfo session_info()
{
    std::lock_guard<std::mutex> lock(g_session_mutex);
    SessionInfo info;
    info.valid = session_fresh(g_session);
    info.age_seconds = age_seconds(g_session);
    info.visitor_prefix = g_session.visitor.substr(0, std::min<std::size_t>(8, g_session.visitor.size()));
    int count = 0;
    std::size_t pos = 0;
    while (pos < g_session.cookies.size())
    {
        const std::size_t end = g_session.cookies.find("; ", pos);
        ++count;
        if (end == std::string::npos)
            break;
        pos = end + 2;
    }
    info.cookies = count;
    return info;
}

void reset_session()
{
    std::lock_guard<std::mutex> lock(g_session_mutex);
    g_session = Session{};
}

std::vector<ResolveTrace> recent_traces()
{
    std::lock_guard<std::mutex> lock(g_trace_mutex);
    return g_traces;
}

bool get_session(std::string &cookies, std::string &visitor, std::string &error)
{
    bool reuse_session = false;
    {
        std::lock_guard<std::mutex> lock(g_session_mutex);
        reuse_session = session_fresh(g_session);
    }
    if (!reuse_session)
    {
        ResolveTrace trace;
        if (!refresh_session(trace))
        {
            error = trace.error.empty() ? "could not open a YouTube session" : trace.error;
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(g_session_mutex);
    cookies = g_session.cookies;
    visitor = g_session.visitor;
    return true;
}

bool peek_session(std::string &cookies, std::string &visitor)
{
    std::lock_guard<std::mutex> lock(g_session_mutex);
    if (!session_fresh(g_session))
        return false;
    cookies = g_session.cookies;
    visitor = g_session.visitor;
    return true;
}

void record_trace(const ResolveTrace &trace)
{
    record(trace);
}

const char *web_user_agent()
{
    return kPageUa;
}
} // namespace native
