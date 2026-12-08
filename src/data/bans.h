#pragma once

// Artist/song bans ("filters"): tracks by banned artists, or individually
// banned songs, are hidden from feeds, search, radio, playlists and the queue,
// and are never auto-played. The lists live in <config>/bans.json.
//
// Reads are thread-safe (backend workers filter parsed replies) and writes go
// through a copy-on-write snapshot so a worker never sees a half-mutated list.

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "ytdlp.h"

struct BanArtist
{
    std::string id;   // stable channel id when known
    std::string name; // display name, also the fallback match key
};

struct BanTrack
{
    std::string id;
    std::string title;
    std::string artist;
};

struct BanList
{
    std::vector<BanArtist> artists;
    std::vector<BanTrack> tracks;
};

// Load <config>/bans.json. Safe to call once at startup (empty list on error).
void bans_load();

// Immutable snapshot for readers (copied shared_ptr; safe across threads).
std::shared_ptr<const BanList> bans_snapshot();

bool bans_artist_banned(const std::string &artist_id,
                        const std::string &artist_names);
bool bans_track_banned(const Track &track);
bool bans_track_banned(const std::string &id, const std::string &title,
                       const std::string &artist);

// Removes banned entries in place.
void bans_filter_tracks(std::vector<Track> &tracks);

// Returns true when the ban list changed; newly_added reports whether this was
// a new entry (false when it was already banned).
bool bans_add_artist(const std::string &artist_id, const std::string &name,
                     bool *newly_added = nullptr);
bool bans_add_track(const Track &track, bool *newly_added = nullptr);
bool bans_remove_artist(std::size_t index);
bool bans_remove_track(std::size_t index);
void bans_clear();

// Undo plumbing for ui_notify()'s action button (plain function pointer).
void bans_undo_toast_action();
bool bans_undo_last();

// "A, B & C" -> {"A", "B", "C"}; strips "feat."/"ft."/"with" credits.
std::vector<std::string> bans_split_artists(const std::string &artists);
