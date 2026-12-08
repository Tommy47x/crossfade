#include "bans.h"

#include "paths.h"
#include "json_util.h"
#include "json_value.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>

namespace
{
std::shared_mutex g_mutex;
std::shared_ptr<const BanList> g_list = std::make_shared<BanList>();

enum class UndoKind
{
    None,
    Artist,
    Track,
};

struct UndoEntry
{
    UndoKind kind = UndoKind::None;
    std::string id;
    std::string name;
    std::string title;
    std::string artist;
};

UndoEntry g_undo;

std::string bans_path()
{
    return p100_config_path("bans.json");
}

// ASCII-lowercase, punctuation collapsed to single spaces, UTF-8 bytes kept
// so non-Latin names still compare byte-for-byte. "- Topic" channel suffixes
// and a leading "the" are dropped: "The Weeknd - Topic" == "The Weeknd".
std::string norm_name(const std::string &value)
{
    std::string s = value;
    auto lower = s;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return (char)(c < 0x80 ? std::tolower(c) : c);
    });
    const std::string topic = " - topic";
    if (lower.size() > topic.size() &&
        lower.compare(lower.size() - topic.size(), topic.size(), topic) == 0)
        s.erase(s.size() - topic.size());
    if (s.rfind("the ", 0) == 0)
        s.erase(0, 4);

    std::string out;
    for (unsigned char c : s)
    {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80)
            out.push_back((char)c);
        else if (c >= 'A' && c <= 'Z')
            out.push_back((char)(c - 'A' + 'a'));
        else if (!out.empty() && out.back() != ' ')
            out.push_back(' ');
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

bool norm_equal(const std::string &a, const std::string &b)
{
    if (a.empty() || b.empty())
        return false;
    return norm_name(a) == norm_name(b);
}

bool artist_in_list(const BanList &list, const std::string &id,
                    const std::string &names)
{
    for (const BanArtist &ban : list.artists)
        if (!id.empty() && !ban.id.empty() && id == ban.id)
            return true;
    for (const std::string &part : bans_split_artists(names))
    {
        const std::string key = norm_name(part);
        if (key.empty())
            continue;
        for (const BanArtist &ban : list.artists)
            if (norm_name(ban.name) == key)
                return true;
    }
    return false;
}

bool track_in_list(const BanList &list, const std::string &id,
                   const std::string &title, const std::string &artist)
{
    const std::string t_title = norm_name(title);
    for (const BanTrack &ban : list.tracks)
    {
        if (!id.empty() && !ban.id.empty() && id == ban.id)
            return true;
        // Same recording re-uploaded under another id: title and artist must
        // both agree (artist compared per credited name).
        if (!t_title.empty() && t_title == norm_name(ban.title))
        {
            for (const std::string &part : bans_split_artists(artist))
            {
                if (norm_equal(part, ban.artist))
                    return true;
            }
        }
    }
    return false;
}

void store_locked(const BanList &list)
{
    g_list = std::make_shared<const BanList>(list);

    const std::string path = bans_path();
    {
        std::error_code dir_ec;
        std::filesystem::create_directories(
            std::filesystem::path(path).parent_path(), dir_ec);
    }
    std::string out = "{\"version\":1,\"artists\":[";
    for (std::size_t i = 0; i < list.artists.size(); ++i)
    {
        if (i)
            out += ",";
        out += "{\"id\":\"" + jsonutil::escape(list.artists[i].id) + "\",\"name\":\"" +
               jsonutil::escape(list.artists[i].name) + "\"}";
    }
    out += "],\"tracks\":[";
    for (std::size_t i = 0; i < list.tracks.size(); ++i)
    {
        if (i)
            out += ",";
        out += "{\"id\":\"" + jsonutil::escape(list.tracks[i].id) + "\",\"title\":\"" +
               jsonutil::escape(list.tracks[i].title) + "\",\"artist\":\"" +
               jsonutil::escape(list.tracks[i].artist) + "\"}";
    }
    out += "]}";

    // Write via a temp file so a crash cannot leave a half-written ban list.
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f)
            return;
        f << out;
        f.close();
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec)
    {
        std::filesystem::remove(path, ec);
        std::filesystem::rename(tmp, path, ec);
    }
}
} // namespace

std::vector<std::string> bans_split_artists(const std::string &artists)
{
    std::vector<std::string> parts;
    std::string current;
    auto flush = [&]() {
        std::string value = current;
        current.clear();
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.erase(0, 1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
            value.pop_back();
        if (value.empty())
            return;
        std::string lower = value;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        for (const char *prefix : {"feat. ", "feat ", "ft. ", "ft ", "featuring ",
                                   "with "})
        {
            const std::size_t n = std::char_traits<char>::length(prefix);
            if (lower.rfind(prefix, 0) == 0)
            {
                value.erase(0, n);
                break;
            }
        }
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.erase(0, 1);
        if (!value.empty())
            parts.push_back(value);
    };

    for (char c : artists)
    {
        if (c == ',' || c == '&' || c == '/' || c == ';' || c == '|')
            flush();
        else
            current.push_back(c);
    }
    flush();
    return parts;
}

void bans_load()
{
    BanList list;
    std::ifstream in(bans_path());
    if (in)
    {
        std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        jsonv::Value root;
        std::string error;
        if (!text.empty() && jsonv::Value::parse(text, root, error))
        {
            for (const jsonv::Value &v : root["artists"].items())
            {
                BanArtist artist;
                artist.id = v.str("id");
                artist.name = v.str("name");
                if (!artist.id.empty() || !artist.name.empty())
                    list.artists.push_back(std::move(artist));
            }
            for (const jsonv::Value &v : root["tracks"].items())
            {
                BanTrack track;
                track.id = v.str("id");
                track.title = v.str("title");
                track.artist = v.str("artist");
                if (!track.id.empty() || !track.title.empty())
                    list.tracks.push_back(std::move(track));
            }
        }
    }

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    g_list = std::make_shared<const BanList>(std::move(list));
}

std::shared_ptr<const BanList> bans_snapshot()
{
    std::shared_lock<std::shared_mutex> lock(g_mutex);
    return g_list;
}

bool bans_artist_banned(const std::string &artist_id,
                        const std::string &artist_names)
{
    std::shared_lock<std::shared_mutex> lock(g_mutex);
    if (g_list->artists.empty())
        return false;
    return artist_in_list(*g_list, artist_id, artist_names);
}

bool bans_track_banned(const Track &track)
{
    return bans_track_banned(track.id, track.title, track.artist);
}

bool bans_track_banned(const std::string &id, const std::string &title,
                       const std::string &artist)
{
    std::shared_lock<std::shared_mutex> lock(g_mutex);
    if (!g_list->artists.empty() && artist_in_list(*g_list, "", artist))
        return true;
    if (g_list->tracks.empty())
        return false;
    return track_in_list(*g_list, id, title, artist);
}

void bans_filter_tracks(std::vector<Track> &tracks)
{
    if (tracks.empty())
        return;
    const std::shared_ptr<const BanList> list = bans_snapshot();
    if (list->artists.empty() && list->tracks.empty())
        return;
    tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
                                [&](const Track &track) {
                                    if (!list->artists.empty() &&
                                        artist_in_list(*list, "", track.artist))
                                        return true;
                                    return track_in_list(*list, track.id, track.title,
                                                         track.artist);
                                }),
                 tracks.end());
}

bool bans_add_artist(const std::string &artist_id, const std::string &name,
                     bool *newly_added)
{
    if (name.empty() && artist_id.empty())
        return false;
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    const std::string key = norm_name(name);
    for (const BanArtist &ban : g_list->artists)
    {
        if ((!artist_id.empty() && artist_id == ban.id) ||
            (!key.empty() && norm_name(ban.name) == key))
        {
            if (newly_added)
                *newly_added = false;
            return false;
        }
    }
    BanList copy = *g_list;
    copy.artists.push_back(BanArtist{artist_id, name});
    g_undo = UndoEntry{UndoKind::Artist, artist_id, name, "", ""};
    store_locked(copy);
    if (newly_added)
        *newly_added = true;
    return true;
}

bool bans_add_track(const Track &track, bool *newly_added)
{
    if (track.id.empty() && track.title.empty())
        return false;
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (track_in_list(*g_list, track.id, track.title, track.artist))
    {
        if (newly_added)
            *newly_added = false;
        return false;
    }
    BanList copy = *g_list;
    copy.tracks.push_back(BanTrack{track.id, track.title, track.artist});
    g_undo = UndoEntry{UndoKind::Track, track.id, "", track.title, track.artist};
    store_locked(copy);
    if (newly_added)
        *newly_added = true;
    return true;
}

bool bans_remove_artist(std::size_t index)
{
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (index >= g_list->artists.size())
        return false;
    BanList copy = *g_list;
    copy.artists.erase(copy.artists.begin() + (std::ptrdiff_t)index);
    store_locked(copy);
    return true;
}

bool bans_remove_track(std::size_t index)
{
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (index >= g_list->tracks.size())
        return false;
    BanList copy = *g_list;
    copy.tracks.erase(copy.tracks.begin() + (std::ptrdiff_t)index);
    store_locked(copy);
    return true;
}

void bans_clear()
{
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    if (g_list->artists.empty() && g_list->tracks.empty())
        return;
    store_locked(BanList{});
}

bool bans_undo_last()
{
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    const UndoEntry entry = g_undo;
    g_undo = UndoEntry{};
    if (entry.kind == UndoKind::None)
        return false;

    BanList copy = *g_list;
    if (entry.kind == UndoKind::Artist)
    {
        const std::string key = norm_name(entry.name);
        copy.artists.erase(
            std::remove_if(copy.artists.begin(), copy.artists.end(),
                           [&](const BanArtist &ban) {
                               return (!entry.id.empty() && ban.id == entry.id) ||
                                      (!key.empty() && norm_name(ban.name) == key);
                           }),
            copy.artists.end());
    }
    else
    {
        copy.tracks.erase(
            std::remove_if(copy.tracks.begin(), copy.tracks.end(),
                           [&](const BanTrack &ban) {
                               return (!entry.id.empty() && ban.id == entry.id) ||
                                      (norm_name(ban.title) == norm_name(entry.title) &&
                                       norm_equal(ban.artist, entry.artist));
                           }),
            copy.tracks.end());
    }
    store_locked(copy);
    return true;
}

void bans_undo_toast_action()
{
    bans_undo_last();
}
