# Security Fixes — `security/fixes-0.8.0`

Branch bazat pe `main` (`12a9c34`, `v0.8.0`) care conține **exclusiv** remedierea vulnerabilităților identificate la auditul static al `crossfade` (desktop).

> **Notă:** modificările UI necomise de pe `feat/settings-and-immersive-0.8.0` nu sunt incluse în acest branch.

---

## 1. Ce a fost reparat

### Command Injection & validare URL / `video_id`

- **`src/net/texture.cpp`**
  - Înlocuit `popen("curl ... \"" + url + "\"")` (POSIX) cu `fork()` + `pipe()` + `execvp("curl", ...)` (fără shell).
  - Adăugat `is_safe_http_url()` (acceptă doar `http://` / `https://`, respinge caractere de control și whitespace).
  - Adăugat `--proto =https,http`, `--proto-redir =https,http` și separatorul `--` înaintea URL-ului (previne redirect-uri către `file://` și interpretarea URL-urilor care încep cu `-`).
  - Pe Windows, adăugată filtrarea metacaracterelor shell și restricția `--proto`/`--proto-redir`.
  - Verifică codul de ieșire al `curl` și șterge bufferul dacă se depășește limita de 50 MB sau download-ul eșuează.

- **`src/net/ytdlp.cpp`**
  - Adăugat `is_valid_video_id()` (strict 11 caractere `[A-Za-z0-9_-]`) la intrarea în:
    - `native_download_audio()`
    - `fetch_track_metadata()`
    - `get_cached_audio_path()`
    - `find_cached_video_path()`
    - `get_cached_video_path()`
    (elimină riscul de path traversal și injectare prin `video_id`).
  - Corectat `shell_quote()` pe Windows să implementeze escaping complet Win32 `CommandLineToArgvW` (folosit de `CreateProcessA` în `winproc::direct_capture()`).
  - Trecute prin `shell_quote()` toate argumentele dinamice (`cookie_arg()`, `js_runtime_arg()`, `output`, `url`).

- **`src/app/diagnostics.cpp`**
  - Înlocuit `std::system("xdg-open \"" + path + "\" ...")` cu `fork()` + `execvp("xdg-open", ...)`, cu `stdin`/`stdout`/`stderr` redirecționate la `/dev/null`.

- **`src/ui/ui_playlists.cpp`**
  - Înlocuit `std::system("python3 \"" + script + "\" --spotify")` cu `fork()` + `execvp("python3", ...)` + `waitpid()`.

- **`src/ui/ui_settings.cpp`**
  - Înlocuit `popen()` din `auth_capture()` pe POSIX cu `fork()` + `pipe()` + `execvp()`.
  - Pe Windows, mutat `auth_capture()` pe `winproc::direct_capture()` (fără `cmd.exe`) cu escaping complet Win32 în `auth_quote()`.
  - Izolate `auth_quote()` / `auth_join()` în `#ifdef P100_WINDOWS` (eliminat warning-ul `-Wunused-function` pe Linux).

### Hardening Room EQ Server (`src/eq/eq_server.cpp`)

- Directorul `room_eq` este creat și forțat la `0700` pe POSIX.
- Cheia privată TLS este creată direct cu `open(..., O_CREAT | O_TRUNC | O_WRONLY, 0600)` + `fchmod(0600)` (nu mai moștenește `umask`).
- Refuză pornirea dacă `cfg.token` este gol (eliminat fallback-ul slab `"e"`).
- Compararea token-ului se face în timp constant (`constant_time_eq()`).
- Adăugată validare a header-ului `Host` în pre-routing handler (inclusiv actualizarea `bind_ip = "0.0.0.0"` la fallback).
- Adăugate headere de securitate: `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`, `Referrer-Policy: no-referrer`.
- HTML escaping aplicat pentru `__TITLE__` și `__TOKEN__` în `page_html()`.
- Adăugat cooldown de 2 secunde pe `POST /e/<token>/upload` (`429 Too Many Requests` la flood).

### Hardening Party Mode (`src/party/party_server.cpp`, `CMakeLists.txt`)

- Înlocuit parserul JSON bazat pe `body.find("\"" + key + "\"")` în `parse_json_string_field()` cu parserul real `jsonv::Value::parse()` (și adăugat `src/core/json_value.cpp` la target-ul `party_smoke_server`).
- `is_https_request()` acceptă `X-Forwarded-Proto: https` **doar** când cererea vine de pe loopback (`127.0.0.1` / `::1`) sau `g_cfg.public_ip`, ori când `Host` se potrivește cu `g_cfg.public_host`.

### Self-updater & import de arhive

- **`src/net/updater.cpp`**
  - `fetch_version()` pe POSIX folosește `fork()` + `pipe()` + `execvp("curl", ...)` cu `--proto =https --proto-redir =https --`.
  - Pe Windows, adăugat `--proto =https --proto-redir =https`.

- **`src/net/update_apply.cpp`**
  - `download()` folosește `--proto =https --proto-redir =https --`.
  - `extract()` inspectează arhiva și cu `tar -tvzf` și respinge orice intrare care nu este fișier normal (`-`) sau director (`d`) — blochează symlink-uri, hardlink-uri, FIFO-uri și device-uri.

- **`scripts/crossfade-import.sh`**
  - Validează lista de intrări înainte de extragere: respinge căi absolute (`/`) și traversări (`..`), plus symlink-uri, hardlink-uri și fișiere speciale.

---

## 2. Ce a fost deja verificat (pe Linux, `feat/settings-and-immersive-0.8.0` + patch)

- `cmake --build build -j$(nproc)` — **OK, 0 warning-uri**
- `ctest --test-dir build --output-on-failure` — **20/20 teste trecute** (`party_link`, `party_queue`, `party_util`, `party_tunnel`, `crossfade`, `search_top`, `tasks`, `library`, `cache`, `json`, `session`, `playlists`, `settings`, `bans`, `rooms`, `version_compare`, `room_eq`, `sha256`, `update_apply`, `studio_project`)
- `bash scripts/party-smoke-test.sh` — **38/38 verificări trecute**
- `bash -n scripts/crossfade-import.sh` — **OK**
- Lansare reală a binarului nou instalat în `~/.local/bin/crossfade` — restaurare sesiune, prim frame și audio inițializate corect.

> **De re-rulat pe acest branch izolat (`security/fixes-0.8.0`):** build + `ctest` + `party-smoke-test.sh` direct din commit-ul curat de pe `main` (fără modificările UI din `feat/settings-and-immersive-0.8.0`), înainte de merge/PR.

---

## 3. Ce mai trebuie testat manual

### Linux / Desktop
- [ ] **Redare & cache audio/video (`ytdlp.cpp`):** redare piesă nouă, download offline audio, download offline video, piese locale (`local:...` trebuie ignorate de `yt-dlp` și să se redea normal).
- [ ] **Coperți (`texture.cpp`):** încărcare thumbnail-uri noi (album, artist, search, fallback WebP → JPEG) cu cache gol.
- [ ] **Party Mode (`party_server.cpp`):**
  - pornire Party Mode + tunel `cloudflared` (verificat pe date mobile și pe Wi-Fi local);
  - adăugare piesă (URL și căutare) — validează noul parser JSON (`jsonv::Value::parse()`);
  - nume guest cu caractere speciale/Unicode/ghilimele/emoji;
  - `bump` / `undo` / `control` (play/pause/next/prev);
  - verificare că un cookie `cf_guest` setat prin tunel primește flag-ul `Secure`.
- [ ] **Room EQ (`eq_server.cpp`):**
  - generare certificat nou → verifică `ls -la ~/.config/crossfade/room_eq/` (dir `0700`, `.key` `0600`);
  - acces de pe telefon (HTTP și HTTPS), upload măsurătoare reală;
  - titlu cu `<` / `>` / `&` / `"` apare escapat în HTML;
  - cerere cu `Host: evil.example` primește `404`;
  - două upload-uri consecutive în < 2s primesc `429` la al doilea.
- [ ] **Login & utilitare:**
  - butonul *Open folder* din Diagnostics (inclusiv pe o cale cu spații);
  - fluxul de login YouTube (probe + fereastră webview + Paste headers);
  - fluxul de import Spotify (`ui_playlists.cpp`, necesită scriptul helper).
- [ ] **Updater & import:**
  - verificare versiune nouă (`updater.cpp` check);
  - `scripts/crossfade-import.sh` cu o arhivă validă (`.tar.gz` și `.tar.zst`) și cu o arhivă de test care conține `../` sau un symlink (trebuie respinsă).

### Windows (necompilat încă în acest mediu)
- [ ] Build complet Windows (MinGW / MSVC) — verifică toate blocurile `#ifdef P100_WINDOWS` modificate în `texture.cpp`, `ytdlp.cpp`, `updater.cpp`, `ui_settings.cpp` și `eq_server.cpp`.
- [ ] Căi cu spații, backslash-uri și diacritice pentru `yt-dlp`, `ffmpeg`, `deno` și helper-ul de login (`auth_capture()` / `winproc::direct_capture()`).
- [ ] Download thumbnail-uri prin `curl` (inclusiv URL-uri cu query string `&` — **de verificat atent!** Filtrul Windows din `texture.cpp` blochează `&`, care poate apărea în URL-uri valide cu mai mulți parametri query! Recomandat să se treacă și pe Windows la `winproc::direct_capture` / `CreateProcess` cu argumente separate sau `URLDownloadToFile` / libcurl).

---

## 4. Rămas neacoperit (necesită cheie / decizie)

- **Semnătură criptografică detașată pe release-urile GitHub (`updater.cpp` / `update_apply.cpp`):** `SHA256SUMS` este descărcat din același release ca arhiva. Pentru protecție împotriva compromiterii contului GitHub sau CI, adaugă semnare `minisign` / `Ed25519` / `Cosign` (cheie privată în GitHub Secrets, cheie publică în cod).
- **Eliminarea `'unsafe-inline'` din CSP (`party_server.cpp` / `guest_page.h`):** acum riscul practic e foarte mic (DOM-ul folosește `textContent`), dar se poate întări suplimentar cu nonce aleatoriu per răspuns.
- **Note pentru `crossfade-iOS` (repo separat):** mutarea `browser.json` în iOS Keychain, creare temporar direct cu `open(..., 0600)` în `cf_bridge.cpp`, și stripping explicit al headerelor `Cookie`/`Authorization` la redirect-uri cross-origin în `http_apple.mm` / `http_httplib.cpp`.
