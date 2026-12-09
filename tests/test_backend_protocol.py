#!/usr/bin/env python3
"""Protocol regression test for the shared backend command loop.

The entry points only differ in auth setup; every command is handled by
cf_backend.core.run_command_loop. This test monkeypatches the metadata and
stream helpers, drives the loop with a fixed command list, and checks that the
replies are JSON objects with the expected shape and error kinds.
"""

import io
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "py"))

import cf_backend.core as core  # noqa: E402


class FakeYT:
    def __init__(self):
        self.rated = []
        self.created = []

    def get_liked_songs(self, limit=200):
        return {"tracks": [{"videoId": "liked1"}], "limit": limit}

    def get_library_playlists(self, limit=100):
        return {"playlists": [{"playlistId": "LP1"}], "limit": limit}

    def get_playlist(self, playlist_id, limit=1000):
        return {"id": playlist_id, "limit": limit}

    def rate_song(self, video_id, rating):
        self.rated.append((video_id, rating))

    def create_playlist(self, **kwargs):
        self.created.append(kwargs)
        return "PL_NEW"

    def delete_playlist(self, playlist_id):
        self.deleted = playlist_id

    def edit_playlist(self, playlist_id, **kwargs):
        self.edited = (playlist_id, kwargs)

    def add_playlist_items(self, playlist_id, videoIds=None, duplicates=False):
        self.added = (playlist_id, videoIds)

    def remove_playlist_items(self, playlist_id, videos):
        self.removed = (playlist_id, videos)


def run(commands, yt=None, guest=False):
    out = io.StringIO()
    core.run_command_loop(yt or FakeYT(), stdin=io.StringIO("\n".join(commands) + "\n"),
                          stdout=out, guest=guest)
    return [json.loads(line) for line in out.getvalue().splitlines()]


def main():
    failures = 0

    def check(cond, what):
        nonlocal failures
        if not cond:
            print("FAIL:", what, file=sys.stderr)
            failures += 1

    # JavaScript runtime plumbing for yt-dlp (--js-runtimes).
    saved_runtime = core._JS_RUNTIME
    try:
        core._JS_RUNTIME = "deno:/opt/deno"
        check(core._js_runtime_opts() == {'js_runtimes': {'deno': {'path': '/opt/deno'}}},
              "runtime spec becomes js_runtimes options")
        check(core._js_runtime_args() == ['--js-runtimes', 'deno:/opt/deno'],
              "runtime spec becomes a yt-dlp argument")
        core._JS_RUNTIME = ""
        check(core._js_runtime_opts() == {}, "no runtime means no options")
        check(core._js_runtime_args() == [], "no runtime means no argument")
    finally:
        core._JS_RUNTIME = saved_runtime
    check(core._format_dead_end("ERROR: Requested format is not available"),
          "format errors stop the client cascade")
    check(core._format_dead_end("Signature solving failed: missing runtime"),
          "challenge failures stop the client cascade")
    check(not core._format_dead_end("connection reset by peer"),
          "network errors still walk the client cascade")
    check("JavaScript runtime" in core._missing_runtime_hint(
              "Requested format is not available"),
          "a missing runtime is explained to the user")

    core.get_home_tracks = lambda yt, limit=40: [{"id": "home", "limit": limit}]
    core.search_tracks = lambda yt, query, limit=20: [{"id": "s", "q": query}]
    core.search_all = lambda yt, query, limit=20: {
        "songs": [{"id": "s", "q": query}], "albums": [], "artists": []}
    core.search_artists = lambda yt, query, limit=20: [{"id": "a", "q": query}]
    core.get_radio_tracks = lambda yt, video_id, limit=50: [{"id": "r", "v": video_id}]
    core.get_album_data = lambda yt, browse_id: {"id": browse_id, "tracks": []}
    core.album_for_track = lambda yt, video_id: {"album": video_id}
    core.get_artist_data = lambda yt, channel_id: {"id": channel_id, "songs": []}
    core.get_artist_songs = lambda yt, browse_id, offset, count: {
        "id": browse_id, "offset": offset, "count": count}
    core.artist_for_track = lambda yt, video_id: {"artist": video_id}
    core.get_track_meta = lambda yt, video_id: {"id": video_id}
    core.get_lyrics = lambda yt, video_id, target_lang='en': {"id": video_id, "lines": []}
    core.get_stream_url = lambda video_id, fresh=False: {"url": f"url:{video_id}"}
    out = run([
        "recommendations",
        "recommendations 7",
        "search hello world",
        "search_all hello",
        "artist_search someone",
        "radio VID",
        "album ALB",
        "album_of VID",
        "artist ART",
        "artist_songs ART 10 5",
        "artist_of VID",
        "play VID",
        "play_fresh VID",
        "lyrics VID",
        "meta VID",
        "library_playlists",
        "playlist PL1",
        'rate_song {"videoId":"VID","rating":"LIKE"}',
        'create_playlist {"title":"T","privacyStatus":"PRIVATE"}',
        'delete_playlist {"playlistId":"PL1"}',
        'edit_playlist {"playlistId":"PL1","title":"T2"}',
        'add_playlist_items {"playlistId":"PL1","videoIds":["V1"]}',
        'remove_playlist_items {"playlistId":"PL1","videos":[{"videoId":"V1"}]}',
        "unknown",
        "search",
        "quit",
        "recommendations",
    ])

    check(out[0][0]["limit"] == 40, "default recommendations limit")
    check(out[1][0]["limit"] == 7, "explicit recommendations limit")
    check(out[2][0]["q"] == "hello world", "search argument")
    check(out[3]["songs"][0]["q"] == "hello", "search_all argument")
    check(out[4][0]["q"] == "someone", "artist_search")
    check(out[5][0]["v"] == "VID", "radio")
    check(out[6]["id"] == "ALB", "album")
    check(out[7]["album"] == "VID", "album_of")
    check(out[8]["id"] == "ART", "artist")
    check(out[9]["offset"] == 10 and out[9]["count"] == 5, "artist_songs")
    check(out[10]["artist"] == "VID", "artist_of")
    check(out[11]["url"] == "url:VID", "play")
    check(out[12]["url"] == "url:VID", "play_fresh")
    check(out[13]["id"] == "VID", "lyrics")
    check(out[14]["id"] == "VID", "meta")
    check(out[15]["playlists"][0]["playlistId"] == "LP1", "library_playlists")
    check(out[16]["id"] == "PL1", "playlist")
    check(out[17]["status"] == "ok", "rate_song")
    check(out[18]["playlistId"] == "PL_NEW", "create_playlist")
    check(out[19]["status"] == "ok", "delete_playlist")
    check(out[20]["status"] == "ok", "edit_playlist")
    check(out[21]["status"] == "ok", "add_playlist_items")
    check(out[22]["status"] == "ok", "remove_playlist_items")
    check(out[23]["error"] == "Unknown command: unknown", "unknown command")
    check(out[23]["kind"] == "backend", "unknown command kind")
    check(out[24]["error"] == "Missing query", "missing query")
    check(out[24]["kind"] == "backend", "missing query kind")
    check(len(out) == 25, "quit stops the loop")

    # Timeout resync: the pipe is realigned by a nonce-bearing ping, which must
    # also work while the backend is in guest mode.
    ping_out = run(["ping 4242", "quit"])
    check(ping_out[0].get("nonce") == 4242 and ping_out[0].get("ok") is True,
          "ping echoes the resync nonce")
    guest_ping = run(["ping 7", "quit"], guest=True)
    check(guest_ping[0].get("nonce") == 7, "ping works in guest mode")

    # Guest mode: public browsing still works; account surfaces return auth.
    guest_out = run([
        "recommendations",
        "search hello",
        "library_playlists",
        'create_playlist {"title":"T"}',
        "quit",
    ], guest=True)
    check(guest_out[0].get("kind") == "auth", "guest recommendations need sign-in")
    check(guest_out[1][0]["q"] == "hello", "guest search works")
    check(guest_out[2].get("kind") == "auth", "guest library needs sign-in")
    check(guest_out[3].get("kind") == "auth", "guest write needs sign-in")
    check(len(guest_out) == 4, "guest quit stops the loop")

    # Auth/network classifier is shared and deterministic.
    check(core._classify_error("auth failed") == "auth", "auth classifier")
    check(core._classify_error("connection reset") == "network", "network classifier")
    check(core._classify_error("boom") == "backend", "backend classifier")

    # Translation: symbol-only lines never reach the endpoint, and a payload
    # that defeats language detection as a whole is retried in smaller chunks.
    import urllib.error

    class FakeResponse:
        def __init__(self, data):
            self._data = data

        def read(self):
            return self._data

        def __enter__(self):
            return self

        def __exit__(self, *exc):
            return False

    sent = []

    def fake_urlopen(req, timeout=None):
        lines = json.loads(req.data.decode("utf-8"))["lines"]
        sent.append(list(lines))
        if len(lines) > 8:
            raise urllib.error.HTTPError(
                req.full_url, 400, "Bad Request", {},
                io.BytesIO(b'{"error":"Could not detect source language"}'))
        return FakeResponse(json.dumps({
            "detectedLang": "ro",
            "lines": [{"translation": "en: " + t} for t in lines],
        }).encode("utf-8"))

    saved_open = core.urllib.request.urlopen
    core.urllib.request.urlopen = fake_urlopen
    try:
        source = [{"text": "\u266a"}]
        source += [{"text": "linia %d" % i} for i in range(12)]
        result = core._translate_lyrics({"lines": [dict(x) for x in source]})
        check(result.get("translation_state") == "done",
              "chunk fallback marks mixed lyrics translated")
        check(sum(1 for x in result["lines"] if x.get("translation")) == 12,
              "chunk fallback translates every real line")
        check(all("\u266a" not in line for chunk in sent for line in chunk),
              "symbol-only line is not sent to the translator")
        check(len(sent) > 1, "whole-list detection failure retries in chunks")

        def always_400(req, timeout=None):
            raise urllib.error.HTTPError(
                req.full_url, 400, "Bad Request", {},
                io.BytesIO(b'{"error":"Could not detect source language"}'))

        core.urllib.request.urlopen = always_400
        undetectable = core._translate_lyrics({"lines": [{"text": "Call 911 now"}]})
        check(undetectable.get("translation_state") == "not_needed",
              "undetectable text is cached instead of retried forever")
    finally:
        core.urllib.request.urlopen = saved_open

    # Both entry points must stay thin and call the shared loop.
    for name in ("p100-backend.py", "p100-backend-oauth.py"):
        path = os.path.join(ROOT, name)
        with open(path, encoding="utf-8") as f:
            text = f.read()
        check(len(text.splitlines()) < 170, f"{name} stays thin")
        check("run_command_loop" in text, f"{name} uses shared loop")

    if failures:
        print(f"backend protocol: {failures} failure(s)", file=sys.stderr)
        return 1
    print("backend protocol: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
