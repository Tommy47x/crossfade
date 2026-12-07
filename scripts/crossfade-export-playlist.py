#!/usr/bin/env python3
"""Export a playlist as MP3 files with ID3 tags and cover art.

Invoked as a detached child by the C++ app. The app writes a UTF-8 JSON
manifest, then polls the progress file while this process works. One MP3 is
written per track, named `Artist - Title.mp3` inside the destination folder, plus
an `.m3u8` index so the files are usable in ordinary players.

Existing files in ``audio_cache/`` are reused (converted with ffmpeg) instead of
re-downloading. Tracks with no cache entry are fetched with yt-dlp.
"""

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

try:
    from mutagen.id3 import APIC, ID3, ID3NoHeaderError, TALB, TIT2, TPE1, TPE2, TRCK
except Exception as exc:  # pragma: no cover - reported through the result file
    APIC = ID3 = ID3NoHeaderError = TALB = TIT2 = TPE1 = TPE2 = TRCK = None
    _MUTAGEN_ERROR = str(exc)
else:
    _MUTAGEN_ERROR = ""

AUDIO_EXTS = ("mp3", "opus", "m4a", "webm", "flac", "aac", "ogg", "wav")
UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36")
VIDEO_ID = re.compile(r"^[A-Za-z0-9_-]{11}$")


def now():
    return time.strftime("%H:%M:%S")


_LOG_LOCK = threading.Lock()


def log_line(logf, text):
    if not logf:
        return
    try:
        with _LOG_LOCK:
            logf.write(f"[{now()}] {text}\n")
            logf.flush()
    except (OSError, ValueError):
        pass


def atomic_write(path, text):
    directory = os.path.dirname(os.path.abspath(path)) or "."
    try:
        os.makedirs(directory, exist_ok=True)
    except OSError:
        pass
    fd, tmp = tempfile.mkstemp(prefix=".crossfade-export-", dir=directory)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, path)
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass


def safe_name(name):
    name = re.sub(r'[<>:"/\\|?*\x00-\x1f]', "_", str(name or "")).strip(" .")
    return name or "playlist"


WINDOWS_RESERVED = {
    "CON", "PRN", "AUX", "NUL",
    *(f"COM{i}" for i in range(1, 10)),
    *(f"LPT{i}" for i in range(1, 10)),
}


def friendly_filename(track, index, used):
    """Artist - Title.mp3, de-duplicated case-insensitively."""
    title = str(track.get("title") or "").strip()
    artist = str(track.get("artist") or "").strip()
    if artist and title:
        base = f"{artist} - {title}"
    elif title:
        base = title
    elif artist:
        base = artist
    else:
        base = str(track.get("id") or f"Track {index + 1}")
    base = re.sub(r'[<>:"/\\|?*\x00-\x1f]', "_", base)
    base = re.sub(r"\s+", " ", base).strip(" .")
    if len(base) > 150:
        base = base[:150].rstrip(" .")
    if not base:
        base = f"Track {index + 1}"
    if base.upper() in WINDOWS_RESERVED:
        base = "_" + base
    candidate = base + ".mp3"
    suffix = 2
    while candidate.casefold() in used:
        candidate = f"{base} ({suffix}).mp3"
        suffix += 1
    used.add(candidate.casefold())
    return candidate


def find_cached(cache_dir, track):
    if not cache_dir or not os.path.isdir(cache_dir):
        return None
    tid = str(track.get("id") or "")
    if tid.startswith("local:"):
        path = str(track.get("url") or "")
        return path if os.path.isfile(path) else None
    for ext in AUDIO_EXTS:
        path = os.path.join(cache_dir, f"{tid}.{ext}")
        try:
            if os.path.isfile(path) and os.path.getsize(path) > 1024:
                return path
        except OSError:
            pass
    return None


def resolve_tool(manifest, key, names, env_key):
    value = str(manifest.get(key) or "").strip()
    if value and os.path.isfile(value):
        return value
    value = os.environ.get(env_key, "").strip()
    if value and os.path.isfile(value):
        return value
    for name in names:
        found = shutil.which(name)
        if found:
            return found
        candidate = os.path.join(os.path.dirname(sys.executable), name)
        if os.path.isfile(candidate):
            return candidate
    return ""


def deno_from(ytdlp):
    value = os.environ.get("P100_DENO", "").strip()
    if value and os.path.isfile(value):
        return value
    roots = []
    if ytdlp:
        roots.append(os.path.dirname(os.path.abspath(ytdlp)))
    roots.append(os.path.dirname(os.path.abspath(sys.executable)))
    for root in roots:
        for name in ("deno.exe", "deno"):
            candidate = os.path.join(root, name)
            if os.path.isfile(candidate):
                return candidate
    return shutil.which("deno") or ""


_COVER_CACHE = {}


def fetch_cover(track, logf):
    url = str(track.get("thumbnail_url") or "")
    tid = str(track.get("id") or "")
    if not url and VIDEO_ID.fullmatch(tid):
        url = f"https://i.ytimg.com/vi/{tid}/hqdefault.jpg"
    if not url:
        return b"", "image/jpeg"
    if url in _COVER_CACHE:
        return _COVER_CACHE[url]
    try:
        req = urllib.request.Request(url, headers={"User-Agent": UA})
        with urllib.request.urlopen(req, timeout=8) as resp:
            data = resp.read(2 * 1024 * 1024)
            ctype = (resp.headers.get("Content-Type") or "").split(";")[0].strip()
            if not ctype.startswith("image/"):
                ctype = "image/jpeg"
            if data:
                _COVER_CACHE[url] = (data, ctype)
                return data, ctype
    except Exception as exc:
        log_line(logf, f"cover fetch failed for {tid or url}: {exc}")
    _COVER_CACHE[url] = (b"", "image/jpeg")
    return b"", "image/jpeg"


def tag_mp3(path, track, index, cover, cover_mime, logf):
    if ID3 is None:
        raise RuntimeError(f"mutagen is unavailable: {_MUTAGEN_ERROR}")
    try:
        tags = ID3(path)
    except ID3NoHeaderError:
        tags = ID3()
    tags.delete()
    title = str(track.get("title") or os.path.basename(path))
    artist = str(track.get("artist") or "")
    album = str(track.get("album") or "")
    number = int(track.get("track_number") or 0) or (index + 1)
    # ID3v2.3 + UTF-16 text frames: best compatibility with car stereos and
    # older players. Mutagen writes the BOM itself for encoding=1.
    tags.add(TIT2(encoding=1, text=[title]))
    if artist:
        tags.add(TPE1(encoding=1, text=[artist]))
        tags.add(TPE2(encoding=1, text=[artist]))
    if album:
        tags.add(TALB(encoding=1, text=[album]))
    tags.add(TRCK(encoding=1, text=[str(number)]))
    if cover:
        tags.add(APIC(encoding=3, mime=cover_mime or "image/jpeg", type=3,
                      desc="Cover", data=cover))
    tags.save(path, v2_version=3)


def download(track, dest_path, ytdlp, ffmpeg, browser, deno, logf):
    tid = str(track.get("id") or "")
    url = str(track.get("url") or "")
    if not url.startswith(("http://", "https://")):
        url = f"https://www.youtube.com/watch?v={tid}"
    dest_dir = os.path.dirname(dest_path)
    stem = os.path.splitext(os.path.basename(dest_path))[0]
    template = os.path.join(dest_dir, stem + ".%(ext)s")
    base = [ytdlp, "-x", "--audio-format", "mp3", "--audio-quality", "320K",
            "--no-playlist", "--no-progress", "--newline", "-o", template]
    if ffmpeg:
        base += ["--ffmpeg-location", ffmpeg]
    if deno:
        base += ["--js-runtimes", f"deno:{deno}"]
    # The visionos client avoids YouTube's JS challenge path (the app uses it
    # for its own downloads). yt-dlp drops that client when cookies are
    # supplied, so try it cookie-free first; public playlists need no login.
    # Fall back to the logged-in clients for private or age-gated tracks.
    attempts = [base + ["--extractor-args", "youtube:player_client=visionos", url]]
    logged_in = list(base)
    if browser:
        logged_in += ["--cookies-from-browser", browser]
    logged_in.append(url)
    attempts.append(logged_in)
    last_rc = -1
    for extra in attempts:
        log_line(logf, "download: " + " ".join(extra))
        proc = subprocess.run(extra, cwd=dest_dir, stdout=logf, stderr=logf,
                              timeout=900)
        last_rc = proc.returncode
        if proc.returncode == 0 and os.path.isfile(dest_path) \
                and os.path.getsize(dest_path) > 1024:
            return
    if last_rc != 0:
        raise RuntimeError(f"yt-dlp exited with code {last_rc}")
    if not os.path.isfile(dest_path) or os.path.getsize(dest_path) <= 1024:
        raise RuntimeError("yt-dlp produced no MP3")


def convert(source, dest_path, ffmpeg, logf):
    if not ffmpeg:
        raise RuntimeError("ffmpeg is not available")
    cmd = [ffmpeg, "-y", "-i", source, "-vn", "-map_metadata", "-1",
           "-c:a", "libmp3lame", "-b:a", "320k",
           "-id3v2_version", "3", "-write_id3v1", "1", "-f", "mp3", dest_path]
    log_line(logf, "convert: " + " ".join(cmd))
    proc = subprocess.run(cmd, stdout=logf, stderr=logf, timeout=600)
    if proc.returncode != 0:
        raise RuntimeError(f"ffmpeg exited with code {proc.returncode}")
    if not os.path.isfile(dest_path) or os.path.getsize(dest_path) <= 1024:
        raise RuntimeError("ffmpeg produced no MP3")


def write_m3u8(dest, playlist, tracks, names, done_names):
    name = safe_name(playlist) + ".m3u8"
    lines = ["#EXTM3U"]
    for index, track in enumerate(tracks):
        filename = names[index] if index < len(names) else ""
        if not filename or filename not in done_names:
            continue
        if not os.path.isfile(os.path.join(dest, filename)):
            continue
        duration = int(track.get("duration_sec") or 0)
        title = str(track.get("title") or filename)
        artist = str(track.get("artist") or "")
        label = f"{artist} - {title}" if artist else title
        lines.append(f"#EXTINF:{duration},{label}")
        lines.append(filename)
    if len(lines) == 1:
        return
    atomic_write(os.path.join(dest, name), "\n".join(lines) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--progress", required=True)
    ap.add_argument("--result", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--cancel", required=True)
    args = ap.parse_args()

    logf = open(args.log, "a", encoding="utf-8", buffering=1)
    try:
        with open(args.manifest, encoding="utf-8-sig", errors="replace") as f:
            manifest = json.load(f)
    except Exception as exc:
        atomic_write(args.result, f"ok=0\nerror=Bad manifest: {exc}\n")
        log_line(logf, f"bad manifest: {exc}")
        return 2

    playlist = str(manifest.get("playlist") or "Playlist")
    dest = str(manifest.get("destination") or "")
    cache = str(manifest.get("audio_cache") or "")
    tracks = manifest.get("tracks") or []
    total = len(tracks)
    os.makedirs(dest, exist_ok=True)
    if not tracks:
        # Make the failure explicit instead of reporting "0 exported" as if the
        # playlist had been processed successfully.
        log_line(logf, "no tracks in manifest")
        atomic_write(args.result,
                     "ok=0\nexported=0\nskipped=0\nfailed=0\ncancelled=0\n"
                     "error=Nothing to export (empty track list)\n")
        return 3

    ytdlp = resolve_tool(manifest, "ytdlp", ("yt-dlp.exe", "yt-dlp"), "P100_YTDLP")
    ffmpeg = resolve_tool(manifest, "ffmpeg", ("ffmpeg.exe", "ffmpeg"), "P100_FFMPEG")
    browser = str(manifest.get("browser") or "").strip()
    deno = deno_from(ytdlp)
    if not ytdlp:
        log_line(logf, "warning: yt-dlp not found; uncached tracks will fail")
    if not ffmpeg:
        log_line(logf, "warning: ffmpeg not found; conversion will fail")

    exported = skipped = failed = 0
    errors = []
    used_names = set()
    dest_names = [friendly_filename(track, index, used_names)
                  for index, track in enumerate(tracks)]
    done_names = set()
    cancelled = False
    lock = threading.Lock()
    processed = 0

    def write_progress(current):
        atomic_write(args.progress,
                     f"done={min(total, processed)}\ntotal={total}\nfailed={failed}\n"
                     f"current={str(current).replace(chr(10), ' ')}\n")

    jobs = []
    for index, track in enumerate(tracks):
        filename = dest_names[index]
        dest_path = os.path.join(dest, filename)
        if os.path.isfile(dest_path) and os.path.getsize(dest_path) > 1024:
            skipped += 1
            processed += 1
            done_names.add(filename)
            log_line(logf, f"skip existing: {dest_path}")
            continue
        jobs.append((index, track, filename, dest_path))

    write_progress("")

    def run_one(job):
        nonlocal exported, skipped, failed, cancelled, processed
        index, track, filename, dest_path = job
        if cancelled or os.path.exists(args.cancel):
            with lock:
                cancelled = True
            return
        tid = str(track.get("id") or "")
        title = str(track.get("title") or tid or "track")
        artist = str(track.get("artist") or "")
        label = f"{artist} - {title}" if artist else title
        try:
            source = find_cached(cache, track)
            if source:
                if source.lower().endswith(".mp3"):
                    log_line(logf, f"copy cached MP3: {source}")
                    shutil.copyfile(source, dest_path)
                else:
                    log_line(logf, f"convert cached: {source}")
                    convert(source, dest_path, ffmpeg, logf)
            else:
                if not ytdlp:
                    raise RuntimeError("yt-dlp is not available")
                with download_slots:
                    if cancelled or os.path.exists(args.cancel):
                        with lock:
                            cancelled = True
                        return
                    log_line(logf, f"download: {tid} ({title})")
                    download(track, dest_path, ytdlp, ffmpeg, browser, deno, logf)
            cover, mime = fetch_cover(track, logf)
            tag_mp3(dest_path, track, index, cover, mime, logf)
            with lock:
                exported += 1
                processed += 1
                done_names.add(filename)
                log_line(logf, f"tagged: {dest_path}")
                write_progress(label)
        except Exception as exc:
            message = str(exc).replace("\n", " ").strip()[:300]
            with lock:
                failed += 1
                processed += 1
                errors.append(f"{title}: {message}")
                log_line(logf, f"FAILED {tid} ({title}): {exc}")
                write_progress(label)
            try:
                if os.path.isfile(dest_path):
                    os.unlink(dest_path)
            except OSError:
                pass

    # CPU-bound conversions scale with the core count; network fetches are
    # capped so we do not hammer YouTube (or trip its rate limits).
    cpus = max(1, os.cpu_count() or 4)
    workers = max(1, min(cpus, 12))
    download_slots = threading.Semaphore(max(1, min(4, cpus)))
    if jobs:
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            list(pool.map(run_one, jobs))

    try:
        write_m3u8(dest, playlist, tracks, dest_names, done_names)
    except Exception as exc:
        log_line(logf, f"m3u8 failed: {exc}")

    first_error = errors[0] if errors else ""
    atomic_write(args.result,
                 f"ok=1\nexported={exported}\nskipped={skipped}\nfailed={failed}\n"
                 f"cancelled={1 if cancelled else 0}\nerror={first_error}\n")
    processed = total if not cancelled else exported + skipped + failed
    write_progress("")
    log_line(logf, f"done exported={exported} skipped={skipped} failed={failed} "
                   f"cancelled={cancelled}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as exc:  # pragma: no cover - last-resort reporting
        try:
            manifest = sys.argv[sys.argv.index("--result") + 1] if "--result" in sys.argv else ""
        except Exception:
            manifest = ""
        if manifest:
            atomic_write(manifest, f"ok=0\nerror={str(exc).replace(chr(10), ' ')}\n")
        print(f"export failed: {exc}", file=sys.stderr)
        raise SystemExit(1)
