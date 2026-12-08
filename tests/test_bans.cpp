#include "bans.h"
#include "test_util.h"

using testutil::check;

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

int main()
{
    const fs::path root = fs::temp_directory_path() / "p100-bans-test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
#ifdef _WIN32
    _putenv_s("P100_CONFIG_DIR", root.string().c_str());
#else
    setenv("P100_CONFIG_DIR", root.string().c_str(), 1);
#endif

    bans_load();
    check(bans_snapshot()->artists.empty(), "starts empty");

    Track banned_artist;
    banned_artist.id = "vid1";
    banned_artist.title = "Song";
    banned_artist.artist = "Banned Artist";
    banned_artist.artist_id = "UC_banned";

    Track fine;
    fine.id = "vid2";
    fine.title = "Fine Song";
    fine.artist = "Good Artist";
    fine.artist_id = "UC_good";

    check(!bans_track_banned(banned_artist), "visible before ban");

    bool added = false;
    bans_add_artist("UC_banned", "Banned Artist", &added);
    check(added, "artist ban added");
    check(bans_track_banned(banned_artist), "artist ban hides track");
    check(!bans_track_banned(fine), "other artists untouched");

    Track collab;
    collab.id = "vid3";
    collab.title = "Feature";
    collab.artist = "Somebody, Banned Artist & Third";
    check(bans_track_banned(collab), "multi-artist credits match");

    Track by_id;
    by_id.id = "vid4";
    by_id.title = "Renamed";
    by_id.artist = "Someone Else";
    by_id.artist_id = "UC_banned";
    check(bans_track_banned(by_id), "artist id match survives name changes");

    std::vector<Track> list = {banned_artist, fine, collab, by_id};
    bans_filter_tracks(list);
    check(list.size() == 1 && list[0].id == "vid2", "filter removes banned rows");

    // Persisted across a reload.
    bans_load();
    check(bans_track_banned(banned_artist), "artist ban persisted");

    // Song ban: exact id and the same title+artist under another id.
    bans_add_track(fine, &added);
    check(added, "song ban added");
    check(bans_track_banned(fine), "exact song hidden");
    Track reupload;
    reupload.id = "vid_other";
    reupload.title = "Fine Song";
    reupload.artist = "Good Artist";
    check(bans_track_banned(reupload), "re-upload of the same song hidden");
    Track same_title;
    same_title.id = "vid_x";
    same_title.title = "Fine Song";
    same_title.artist = "Another Band";
    check(!bans_track_banned(same_title), "same title by another artist allowed");

    bans_remove_artist(0);
    check(!bans_track_banned(banned_artist), "unban restores artist");
    check(bans_track_banned(fine), "song ban unaffected");

    bans_clear();
    check(!bans_track_banned(fine), "clear removes everything");
    check(!bans_track_banned(collab), "clear removes artist bans too");

    std::printf("bans: all checks passed\n");
    return 0;
}
