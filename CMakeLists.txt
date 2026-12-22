cmake_minimum_required(VERSION 3.16)
project(crossfade VERSION 0.8.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Single source of truth for the C++ version string. CMakeLists.txt's project()
# version is checked against packaging metadata in CI.
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/version.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/version.h
    @ONLY
)

find_package(SDL2 REQUIRED)
find_package(OpenGL REQUIRED)
find_package(Threads REQUIRED)
# Optional TLS. Used by the room-correction HTTPS page and by the native
# backend's HTTP client; without it the native path reports unavailable and
# the Python backend stays in use.
find_package(OpenSSL QUIET)

if(WIN32)
    # No glib / libnotify on Windows: the Linux desktop-integration code is
    # compiled out (see win32/ stubs). libmpv is discovered automatically via
    # pkg-config (MSYS2) or find_library/find_path; an explicit
    # -DMPV_LIBRARY=... / -DMPV_INCLUDE_DIR=... still takes precedence.
    set(P100_WIN TRUE)
    add_compile_definitions(P100_WINDOWS)

    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(MPV QUIET mpv)
    endif()
    find_library(MPV_LIBRARY NAMES mpv libmpv HINTS ${MPV_LIBRARY_DIRS})
    find_path(MPV_INCLUDE_DIR mpv/client.h HINTS ${MPV_INCLUDE_DIRS})
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(MPV REQUIRED mpv)
    pkg_check_modules(NOTIFY REQUIRED libnotify)
    pkg_check_modules(GLIB REQUIRED glib-2.0 gobject-2.0 gio-2.0)
endif()

# ---- ImGui ----
add_library(imgui STATIC
    external/imgui/imgui.cpp
    external/imgui/imgui_draw.cpp
    external/imgui/imgui_tables.cpp
    external/imgui/imgui_widgets.cpp
    external/imgui/backends/imgui_impl_sdl2.cpp
    external/imgui/backends/imgui_impl_opengl3.cpp
    external/imgui/misc/cpp/imgui_stdlib.cpp
)
target_include_directories(imgui PUBLIC external/imgui external/imgui/backends)
target_link_libraries(imgui PUBLIC SDL2::SDL2 OpenGL::GL)

# ---- Native backend core ----
# Shared by the app and by the tests that link the backend. PUBLIC so the TLS
# definitions reach ytdlp.cpp and the room-correction server too.
add_library(crossfade_native STATIC
    src/core/json_value.cpp
    src/backend/native/http.cpp
    src/backend/native/browse.cpp
    src/backend/native/innertube.cpp
)
target_include_directories(crossfade_native PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/external
)
target_link_libraries(crossfade_native PUBLIC Threads::Threads)
if(WIN32)
    # cpp-httplib compiles winsock calls into the static library. The app used
    # to link these itself, but every test target that pulls in ytdlp.cpp also
    # pulls the native library, so make the dependency part of the library.
    target_link_libraries(crossfade_native PUBLIC ws2_32 crypt32 iphlpapi)
endif()
if(OpenSSL_FOUND)
    target_compile_definitions(crossfade_native PUBLIC
        P100_HAVE_OPENSSL
        CPPHTTPLIB_OPENSSL_SUPPORT)
    target_link_libraries(crossfade_native PUBLIC OpenSSL::SSL OpenSSL::Crypto)
endif()

# Optional local ONNX auto-sync (vocal separation + CTC forced alignment).
# Off by default so regular builds have no ONNX Runtime dependency. When ON,
# CMake searches common install hints and falls back cleanly to disabled mode
# if the runtime is not available.
option(CROSSFADE_ENABLE_ONNX_SYNC "Enable ONNX Runtime vocal separation and CTC lyric alignment" ON)
set(CROSSFADE_HAVE_ONNX_SYNC OFF)
if(CROSSFADE_ENABLE_ONNX_SYNC)
    # Look in an explicit ONNXRUNTIME_ROOT as well as the installer's build
    # cache (build/onnxruntime) and a source-tree third_party folder. The
    # versioned release archive nests headers under onnxruntime-<os>-<arch>-<ver>.
    file(GLOB _ORT_HEADER_CANDIDATES
        "${CMAKE_SOURCE_DIR}/build/onnxruntime-dml/*/include/onnxruntime_cxx_api.h"
        "${CMAKE_SOURCE_DIR}/build/onnxruntime-dml/include/onnxruntime_cxx_api.h"
        "${CMAKE_BINARY_DIR}/onnxruntime/include/onnxruntime_cxx_api.h"
        "${CMAKE_BINARY_DIR}/onnxruntime/*/include/onnxruntime_cxx_api.h"
        "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/include/onnxruntime_cxx_api.h"
        "${CMAKE_SOURCE_DIR}/third_party/onnxruntime/*/include/onnxruntime_cxx_api.h"
        "${CMAKE_SOURCE_DIR}/build/onnxruntime/*/include/onnxruntime_cxx_api.h"
    )
    set(_ORT_HINTS "")
    foreach(_h ${_ORT_HEADER_CANDIDATES})
        get_filename_component(_d "${_h}" DIRECTORY)
        get_filename_component(_d "${_d}" DIRECTORY)
        list(APPEND _ORT_HINTS "${_d}")
    endforeach()
    find_path(ONNXRUNTIME_INCLUDE_DIR onnxruntime_cxx_api.h
        HINTS
            ENV ONNXRUNTIME_ROOT
            ENV ONNXRUNTIME_DIR
            $ENV{ONNXRUNTIME_ROOT}/include
            $ENV{ONNXRUNTIME_DIR}/include
            ${_ORT_HINTS}
            /usr/include /usr/local/include
            /opt/onnxruntime/include
    )
    set(_ORT_LIB_HINTS "")
    foreach(_d ${_ORT_HINTS})
        list(APPEND _ORT_LIB_HINTS "${_d}/lib")
    endforeach()
    find_library(ONNXRUNTIME_LIBRARY NAMES onnxruntime
        HINTS
            ENV ONNXRUNTIME_ROOT
            ENV ONNXRUNTIME_DIR
            $ENV{ONNXRUNTIME_ROOT}/lib
            $ENV{ONNXRUNTIME_DIR}/lib
            ${_ORT_LIB_HINTS}
            /usr/lib /usr/local/lib
            /opt/onnxruntime/lib
    )
    if(ONNXRUNTIME_INCLUDE_DIR AND ONNXRUNTIME_LIBRARY)
        set(CROSSFADE_HAVE_ONNX_SYNC ON)
        message(STATUS "ONNX auto-sync enabled: ${ONNXRUNTIME_LIBRARY}")
    else()
        message(STATUS
            "ONNX auto-sync: ONNX Runtime not found; building with the local helper "
            "disabled. Run scripts/fetch-onnxruntime.sh (or install ONNX Runtime and "
            "set ONNXRUNTIME_ROOT) to enable it.")
    endif()
endif()

set(CROSSFADE_ONNX_RUNTIME_FILES "")
set(CROSSFADE_USE_DML OFF)
if(CROSSFADE_HAVE_ONNX_SYNC)
    get_filename_component(_ORT_LIB_DIR "${ONNXRUNTIME_LIBRARY}" DIRECTORY)
    if(WIN32)
        file(GLOB CROSSFADE_ONNX_RUNTIME_FILES "${_ORT_LIB_DIR}/*.dll")
        # DirectML package detection: header + DirectML.dll must both exist.
        set(_DML_HINTS
            "${ONNXRUNTIME_INCLUDE_DIR}"
            "${_ORT_LIB_DIR}"
            "${_ORT_LIB_DIR}/../include"
            "${_ORT_LIB_DIR}/../../include"
            $ENV{ONNXRUNTIME_ROOT}
            $ENV{ONNXRUNTIME_DIR}
            $ENV{DIRECTML_ROOT})
        find_path(DIRECTML_INCLUDE_DIR dml_provider_factory.h HINTS ${_DML_HINTS})
        find_file(DIRECTML_DLL NAMES DirectML.dll HINTS ${_DML_HINTS}
            "${_ORT_LIB_DIR}/../bin" "${_ORT_LIB_DIR}")
        if(DIRECTML_INCLUDE_DIR AND DIRECTML_DLL)
            set(CROSSFADE_USE_DML ON)
            list(APPEND CROSSFADE_ONNX_RUNTIME_FILES "${DIRECTML_DLL}")
            message(STATUS "DirectML execution provider enabled: ${DIRECTML_DLL}")
        else()
            message(STATUS "DirectML ONNX Runtime package not found; ONNX auto-sync uses CPU/XNNPACK")
        endif()
    else()
        file(GLOB CROSSFADE_ONNX_RUNTIME_FILES
            "${_ORT_LIB_DIR}/libonnxruntime.so*"
            "${_ORT_LIB_DIR}/libonnxruntime.dylib*")
    endif()
    list(FILTER CROSSFADE_ONNX_RUNTIME_FILES EXCLUDE REGEX "\\.pdb$")
    list(REMOVE_DUPLICATES CROSSFADE_ONNX_RUNTIME_FILES)
endif()

# Windows MinGW binaries (crossfade and crossfade-align) dynamically depend on
# the compiler runtime DLLs. Copy them next to every built/installed executable
# so the helper can start without inheriting an MSYS2 PATH (CreateProcess from
# Explorer or a test runner otherwise fails with 0xC0000135).
set(CROSSFADE_WIN_RUNTIME_FILES "")
if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    get_filename_component(_MINGW_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    foreach(_rt_dll
            libgcc_s_seh-1.dll
            libstdc++-6.dll
            libwinpthread-1.dll)
        if(EXISTS "${_MINGW_COMPILER_DIR}/${_rt_dll}")
            list(APPEND CROSSFADE_WIN_RUNTIME_FILES "${_MINGW_COMPILER_DIR}/${_rt_dll}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES CROSSFADE_WIN_RUNTIME_FILES)
endif()

# ---- Pure C++ auto-sync core (text/CTC/audio/ONNX/cache) ----
option(CROSSFADE_ENABLE_VOICE_DIARIZATION
    "Enable optional sherpa-onnx-style line-level multi-voice diarization" OFF)
option(CROSSFADE_ENABLE_KEYFINDER
    "Opt-in GPLv3 libkeyfinder key detection (requires FFTW3); built-in chroma is used otherwise" OFF)
if(CROSSFADE_ENABLE_KEYFINDER)
    message(STATUS "libkeyfinder opt-in requested; built-in C++ chroma remains available as fallback")
endif()
add_library(crossfade_align_core STATIC
    src/align/align_text.cpp
    src/align/align_ctc.cpp
    src/align/align_fft.cpp
    src/align/align_onnx.cpp
    src/align/align_audio.cpp
    src/align/align_cache.cpp
    src/align/align_profile.cpp
    src/align/align_pipeline.cpp
    src/playback/automix.cpp
)
if(CROSSFADE_ENABLE_VOICE_DIARIZATION)
    target_sources(crossfade_align_core PRIVATE src/align/align_diarize.cpp)
    target_compile_definitions(crossfade_align_core PUBLIC CROSSFADE_ENABLE_VOICE_DIARIZATION=1)
else()
    target_compile_definitions(crossfade_align_core PUBLIC CROSSFADE_VOICE_DIARIZATION_OFF=1)
endif()
target_include_directories(crossfade_align_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/align
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/data
    ${CMAKE_CURRENT_SOURCE_DIR}/src/net
    ${CMAKE_CURRENT_SOURCE_DIR}/external
)
target_link_libraries(crossfade_align_core PUBLIC Threads::Threads)
if(WIN32)
    target_compile_definitions(crossfade_align_core PUBLIC P100_WINDOWS)
endif()
if(CROSSFADE_HAVE_ONNX_SYNC)
    target_compile_definitions(crossfade_align_core PUBLIC CROSSFADE_ENABLE_ONNX_SYNC=1)
    target_include_directories(crossfade_align_core PUBLIC ${ONNXRUNTIME_INCLUDE_DIR})
    target_link_libraries(crossfade_align_core PUBLIC ${ONNXRUNTIME_LIBRARY})
    if(CROSSFADE_USE_DML)
        target_compile_definitions(crossfade_align_core PUBLIC CROSSFADE_USE_DML=1)
        target_include_directories(crossfade_align_core PUBLIC ${DIRECTML_INCLUDE_DIR})
        if(WIN32)
            target_link_libraries(crossfade_align_core PUBLIC dxgi)
        endif()
    endif()
else()
    target_compile_definitions(crossfade_align_core PUBLIC CROSSFADE_ONNX_SYNC_DISABLED=1)
endif()

add_executable(crossfade-align src/align/align_cli.cpp)
target_link_libraries(crossfade-align PRIVATE crossfade_align_core)
target_sources(crossfade-align PRIVATE
    src/core/json_value.cpp
    src/net/sha256.cpp
    src/data/paths.cpp
)
if(WIN32)
    target_sources(crossfade-align PRIVATE src/core/win_process.cpp)
endif()

function(crossfade_copy_onnx_runtime target)
    foreach(_ort_file ${CROSSFADE_ONNX_RUNTIME_FILES} ${CROSSFADE_WIN_RUNTIME_FILES})
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_ort_file}" "$<TARGET_FILE_DIR:${target}>/"
            COMMENT "Copying runtime library")
    endforeach()
endfunction()
crossfade_copy_onnx_runtime(crossfade-align)

# ---- crossfade sources ----
set(SOURCES
    src/main.cpp
    src/app/app.cpp
    src/app/app_input.cpp
    src/app/app_playback.cpp
    src/app/app_workers.cpp
    src/app/playlist_export.cpp
    src/app/search_top.cpp
    src/app/warm_start.cpp
    src/app/data_transfer.cpp
    src/app/auto_sync.cpp
    src/app/inspector_format.cpp
    src/app/sync_queue.cpp
    src/app/sync_governor.cpp
    src/core/power.cpp
    src/core/lyrics_clock.cpp
    src/core/tasks.cpp
    src/core/tunables.cpp
    src/core/shortcuts.cpp
    src/data/accent.cpp
    src/data/bans.cpp
    src/data/paths.cpp
    src/net/ytdlp.cpp
    src/playback/crossfade.cpp
    src/playback/session.cpp
    src/playback/mpvplayer.cpp
    src/playback/video_surface.cpp
    src/playback/local_audio.cpp
    src/dsp/fft.cpp
    src/dsp/room_eq.cpp
    src/eq/eq_server.cpp
    src/eq/calibration.cpp
    src/eq/rooms.cpp
    src/ui/ui_helpers.cpp
    src/ui/ui_kbd.cpp
    src/ui/format.cpp
    src/ui/playlists_io.cpp
    src/ui/ui_theme.cpp
    src/ui/ui_backdrop.cpp
    src/ui/ui_layout.cpp
    src/ui/ui_components.cpp
    src/ui/ui_hero.cpp
    src/ui/ui_icons.cpp
    src/ui/ui_top.cpp
    src/ui/ui_main.cpp
    src/ui/ui_playlists.cpp
    src/ui/ui_youtube.cpp
    src/ui/ui_album.cpp
    src/ui/ui_artists.cpp
    src/ui/ui_bottom.cpp
    src/ui/ui_seek.cpp
    src/ui/ui_queue.cpp
    src/ui/ui_radio.cpp
    src/ui/ui_lyrics.cpp
    src/ui/ui_lyrics_immersive.cpp
    src/ui/ui_song_about.cpp
    src/ui/ui_audio_reactive.cpp
    src/ui/ui_notify.cpp
    src/ui/ui_settings.cpp
    src/ui/ui_stats.cpp
    src/ui/ui_party.cpp
    src/ui/ui_room_eq.cpp
    src/ui/ui_podcasts.cpp
    src/ui/ui_studio.cpp
    src/ui/ui_auto_sync.cpp
    src/ui/ui_backend_debug.cpp
    src/ui/ui_native_backend.cpp
    src/ui/ui_inspectors.cpp
    src/net/texture.cpp
    src/data/writeback.cpp
    src/party/party.cpp
    src/party/party_link.cpp
    src/party/party_queue.cpp
    src/party/party_util.cpp
    src/party/party_net.cpp
    src/party/party_server.cpp
    src/party/party_tunnel.cpp
    src/net/updater.cpp
    src/net/update_apply.cpp
    src/net/version_compare.cpp
    src/net/sha256.cpp
    src/data/library.cpp
    src/data/store.cpp
    src/data/cache.cpp
    src/data/studio_project.cpp
    src/app/diagnostics.cpp
    external/qrcodegen.cpp
    external/sqlite/sqlite3.c
)

if(P100_WIN)
    # Windows desktop integration: System Media Transport Controls (SMTC) for
    # the media flyout/media keys and WinRT toasts for track notifications.
    # win_process.cpp keeps helper processes console-free for the GUI build.
    list(APPEND SOURCES
        src/core/win_process.cpp
        win32/crossfade.rc
        win32/media_session.cpp
        win32/mpris_windows.cpp
        win32/notifications.cpp
        win32/discord_rpc_stub.cpp)
else()
    list(APPEND SOURCES src/playback/mpris.cpp src/net/discord_rpc.cpp)
endif()

add_executable(crossfade ${SOURCES})

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(CROSSFADE_WARNINGS -Wall -Wextra -Wno-unused-parameter)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        list(APPEND CROSSFADE_WARNINGS -Wno-ignored-attributes)
    endif()
    target_compile_options(crossfade PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:${CROSSFADE_WARNINGS}>)
endif()

# Bake in the source directory so the Python backend / venv can still be
# found when the binary is copied elsewhere (e.g. /bin) or run from build/.
target_compile_definitions(crossfade PRIVATE
    P100_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    SQLITE_ENABLE_FTS5=1
    SQLITE_OMIT_LOAD_EXTENSION=1
    SQLITE_THREADSAFE=1
)

target_include_directories(crossfade PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/party
    ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/eq
    ${CMAKE_CURRENT_SOURCE_DIR}/src/data
    ${CMAKE_CURRENT_SOURCE_DIR}/src/net
    ${CMAKE_CURRENT_SOURCE_DIR}/src/playback
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app
    ${CMAKE_CURRENT_SOURCE_DIR}/external/sqlite
)

if(P100_WIN)
    # GUI subsystem: no console window when launched from Explorer. stdout/
    # stderr still work when started from a terminal; child processes are
    # created with CREATE_NO_WINDOW (see win_process.cpp).
    set_target_properties(crossfade PROPERTIES WIN32_EXECUTABLE TRUE)

    target_include_directories(crossfade PRIVATE ${MPV_INCLUDE_DIR} external
        ${CMAKE_CURRENT_SOURCE_DIR}/win32)
    target_link_libraries(crossfade
        imgui
        crossfade_native
        crossfade_align_core
        SDL2::SDL2main
        ${MPV_LIBRARY}
        Threads::Threads
        winmm
        ws2_32
        iphlpapi
        bcrypt
        # httplib uses the Windows chain verifier when OpenSSL is enabled; its
        # #pragma comment(lib, "crypt32") only applies to MSVC, so MinGW needs
        # the library on the link line.
        crypt32
        shell32
        advapi32
        dwmapi
        uxtheme
        runtimeobject
        dbghelp
        dxgi
    )
else()
    target_include_directories(crossfade PRIVATE
        ${MPV_INCLUDE_DIRS}
        ${NOTIFY_INCLUDE_DIRS}
        ${GLIB_INCLUDE_DIRS}
        external
    )
    target_link_libraries(crossfade
        imgui
        crossfade_native
        crossfade_align_core
        ${MPV_LIBRARIES}
        ${NOTIFY_LIBRARIES}
        ${GLIB_LIBRARIES}
        Threads::Threads
    )
endif()

# ---- Install ----
include(GNUInstallDirs)
crossfade_copy_onnx_runtime(crossfade)

install(TARGETS crossfade crossfade-align RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(WIN32 AND (CROSSFADE_ONNX_RUNTIME_FILES OR CROSSFADE_WIN_RUNTIME_FILES))
    install(FILES ${CROSSFADE_ONNX_RUNTIME_FILES} ${CROSSFADE_WIN_RUNTIME_FILES}
            DESTINATION ${CMAKE_INSTALL_BINDIR})
elseif(CROSSFADE_HAVE_ONNX_SYNC AND CROSSFADE_ONNX_RUNTIME_FILES)
    install(FILES ${CROSSFADE_ONNX_RUNTIME_FILES} DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(UNIX AND CROSSFADE_HAVE_ONNX_SYNC)
    set_target_properties(crossfade crossfade-align PROPERTIES
        INSTALL_RPATH "$ORIGIN"
        BUILD_RPATH "$ORIGIN")
endif()
install(FILES
    p100-backend.py
    p100-backend-oauth.py
    requirements.txt
    DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade
)
install(DIRECTORY py/cf_backend
    DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/py
)
install(DIRECTORY assets/fonts DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/assets)
install(DIRECTORY runtime/ejs DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/runtime)
install(FILES assets/crossfade-mark-dark-256.png assets/crossfade-mark-light-256.png DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/assets)
install(PROGRAMS scripts/crossfade-login DESTINATION ${CMAKE_INSTALL_BINDIR})
install(PROGRAMS scripts/crossfade-login-helper.py
    DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/scripts)
install(PROGRAMS scripts/crossfade-export-playlist.py
    DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/scripts)
install(PROGRAMS scripts/bootstrap-venv.sh
    DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/scripts)
install(PROGRAMS scripts/fetch-js-runtime.sh
    DESTINATION ${CMAKE_INSTALL_DATADIR}/crossfade/scripts)

# ---- Party mode unit tests (off by default; ./mk stays unchanged) ----
option(CROSSFADE_BUILD_TESTS "Build crossfade unit tests" ON)
if(CROSSFADE_BUILD_TESTS)
    enable_testing()

    # Every test shares the same include/library surface. Keeping it in one
    # helper avoids five copies of the same twelve include directories.
    function(p100_test target)
        target_include_directories(${target} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/core
            ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
            ${CMAKE_CURRENT_SOURCE_DIR}/src/party
            ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp
            ${CMAKE_CURRENT_SOURCE_DIR}/src/eq
            ${CMAKE_CURRENT_SOURCE_DIR}/src/data
            ${CMAKE_CURRENT_SOURCE_DIR}/src/net
            ${CMAKE_CURRENT_SOURCE_DIR}/src/playback
            ${CMAKE_CURRENT_SOURCE_DIR}/src/app
            ${CMAKE_CURRENT_SOURCE_DIR}/external/sqlite
            ${CMAKE_CURRENT_SOURCE_DIR}/external/imgui
            ${CMAKE_CURRENT_SOURCE_DIR}/external
            ${MPV_INCLUDE_DIRS}
            ${MPV_INCLUDE_DIR})
        target_compile_definitions(${target} PRIVATE
            P100_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
            SQLITE_ENABLE_FTS5=1
            SQLITE_OMIT_LOAD_EXTENSION=1
            SQLITE_THREADSAFE=1)
        target_link_libraries(${target} Threads::Threads crossfade_native)
    endfunction()

    foreach(party_test party_link party_queue party_util party_tunnel)
        add_executable(test_${party_test} tests/test_${party_test}.cpp
            src/party/${party_test}.cpp)
        if(party_test STREQUAL "party_tunnel")
            target_sources(test_party_tunnel PRIVATE src/core/tunables.cpp src/data/paths.cpp)
        endif()
        p100_test(test_${party_test})
        add_test(NAME ${party_test} COMMAND test_${party_test})
    endforeach()
    if(WIN32)
        target_link_libraries(test_party_util bcrypt)
    endif()

    add_executable(test_crossfade tests/test_crossfade.cpp
        src/playback/crossfade.cpp src/core/tunables.cpp src/data/paths.cpp)
    p100_test(test_crossfade)
    add_test(NAME crossfade COMMAND test_crossfade)

    add_executable(test_search_top tests/test_search_top.cpp
        src/app/search_top.cpp)
    p100_test(test_search_top)
    add_test(NAME search_top COMMAND test_search_top)

    add_executable(test_tasks tests/test_tasks.cpp src/core/tasks.cpp)
    p100_test(test_tasks)
    add_test(NAME tasks COMMAND test_tasks)

    add_executable(test_library tests/test_library.cpp
        src/data/library.cpp src/net/ytdlp.cpp src/data/paths.cpp
        src/data/bans.cpp src/core/tunables.cpp external/sqlite/sqlite3.c)
    p100_test(test_library)
    add_test(NAME library COMMAND test_library)

    add_executable(test_cache tests/test_cache.cpp
        src/data/cache.cpp src/ui/playlists_io.cpp src/core/tasks.cpp
        src/net/ytdlp.cpp src/data/paths.cpp src/data/library.cpp
        src/data/bans.cpp src/core/tunables.cpp external/sqlite/sqlite3.c)
    p100_test(test_cache)
    add_test(NAME cache COMMAND test_cache)

    add_executable(test_json tests/test_json.cpp
        src/net/ytdlp.cpp src/data/paths.cpp src/data/library.cpp
        src/data/bans.cpp src/core/tunables.cpp external/sqlite/sqlite3.c)
    p100_test(test_json)
    add_test(NAME json COMMAND test_json)

    add_executable(test_session tests/test_session.cpp
        src/playback/session.cpp src/data/cache.cpp src/ui/playlists_io.cpp
        src/core/tasks.cpp src/net/ytdlp.cpp src/data/paths.cpp
        src/data/bans.cpp
        src/data/library.cpp src/core/tunables.cpp external/sqlite/sqlite3.c)
    p100_test(test_session)
    add_test(NAME session COMMAND test_session)

    add_executable(test_playlists tests/test_playlists.cpp
        src/ui/playlists_io.cpp src/core/tasks.cpp src/net/ytdlp.cpp
        src/data/paths.cpp src/data/library.cpp src/data/bans.cpp
        src/core/tunables.cpp external/sqlite/sqlite3.c)
    p100_test(test_playlists)
    add_test(NAME playlists COMMAND test_playlists)

    add_executable(test_settings tests/test_settings.cpp)
    p100_test(test_settings)
    add_test(NAME settings COMMAND test_settings)

    add_executable(test_bans tests/test_bans.cpp
        src/data/bans.cpp src/data/paths.cpp)
    p100_test(test_bans)
    add_test(NAME bans COMMAND test_bans)

    add_executable(test_rooms tests/test_rooms.cpp
        src/eq/rooms.cpp src/data/paths.cpp)
    p100_test(test_rooms)
    add_test(NAME rooms COMMAND test_rooms)

    add_executable(test_version_compare tests/test_version_compare.cpp
        src/net/version_compare.cpp)
    p100_test(test_version_compare)
    add_test(NAME version_compare COMMAND test_version_compare)
    add_executable(test_room_eq tests/test_room_eq.cpp
        src/dsp/fft.cpp src/dsp/room_eq.cpp)
    p100_test(test_room_eq)
    add_test(NAME room_eq COMMAND test_room_eq)

    add_executable(test_sha256 tests/test_sha256.cpp src/net/sha256.cpp)
    p100_test(test_sha256)
    add_test(NAME sha256 COMMAND test_sha256)

    # Self-update file replacement is POSIX-only; the Windows build uses the
    # one-click installer instead.
    if(UNIX)
        add_executable(test_update_apply tests/test_update_apply.cpp
            src/net/update_apply.cpp src/net/sha256.cpp)
        p100_test(test_update_apply)
        add_test(NAME update_apply COMMAND test_update_apply)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(test_update_apply PRIVATE ${CROSSFADE_WARNINGS})
        endif()
    endif()

    add_executable(test_studio_project tests/test_studio_project.cpp
        src/data/studio_project.cpp src/data/paths.cpp src/net/sha256.cpp)
    p100_test(test_studio_project)
    add_test(NAME studio_project COMMAND test_studio_project)

    add_executable(test_align tests/test_align.cpp src/core/json_value.cpp
        src/core/lyrics_clock.cpp src/net/sha256.cpp src/data/paths.cpp)
    p100_test(test_align)
    target_link_libraries(test_align crossfade_align_core)
    crossfade_copy_onnx_runtime(test_align)
    add_test(NAME align COMMAND test_align)

    add_executable(test_sync_scheduler tests/test_sync_scheduler.cpp
        src/app/sync_governor.cpp src/app/sync_queue.cpp
        src/app/inspector_format.cpp)
    p100_test(test_sync_scheduler)
    if(WIN32)
        target_link_libraries(test_sync_scheduler shell32 dxgi)
    endif()
    add_test(NAME sync_scheduler COMMAND test_sync_scheduler)

    add_executable(test_automix tests/test_automix.cpp src/core/json_value.cpp
        src/net/sha256.cpp src/data/paths.cpp)
    p100_test(test_automix)
    target_link_libraries(test_automix crossfade_align_core)
    if(WIN32)
        target_sources(test_automix PRIVATE src/core/win_process.cpp)
    endif()
    crossfade_copy_onnx_runtime(test_automix)
    add_test(NAME automix COMMAND test_automix)

    # Real crossfade-align --mode mix-analyze CLI test (generated WAV fixtures).
    add_executable(test_mix_cli tests/test_mix_cli.cpp
        src/core/json_value.cpp src/net/sha256.cpp src/data/paths.cpp)
    p100_test(test_mix_cli)
    target_link_libraries(test_mix_cli crossfade_align_core)
    if(WIN32)
        target_sources(test_mix_cli PRIVATE src/core/win_process.cpp)
    endif()
    target_compile_definitions(test_mix_cli PRIVATE
        CROSSFADE_TEST_ALIGN_EXE="$<TARGET_FILE:crossfade-align>")
    if(WIN32 AND EXISTS "${_MINGW_COMPILER_DIR}/ffmpeg.exe")
        target_compile_definitions(test_mix_cli PRIVATE
            CROSSFADE_TEST_FFMPEG="${_MINGW_COMPILER_DIR}/ffmpeg.exe")
    endif()
    crossfade_copy_onnx_runtime(test_mix_cli)
    add_test(NAME mix_cli COMMAND test_mix_cli)

    # Headless dual-libmpv (ao=null) crossfade/AutoMix integration test.
    add_executable(test_dual_mpv tests/test_dual_mpv.cpp
        src/playback/mpvplayer.cpp src/playback/crossfade.cpp
        src/core/tunables.cpp src/core/json_value.cpp
        src/net/sha256.cpp src/data/paths.cpp)
    p100_test(test_dual_mpv)
    target_link_libraries(test_dual_mpv crossfade_align_core)
    if(WIN32)
        target_sources(test_dual_mpv PRIVATE src/core/win_process.cpp)
        target_link_libraries(test_dual_mpv ${MPV_LIBRARY})
        if(EXISTS "${_MINGW_COMPILER_DIR}/ffmpeg.exe")
            target_compile_definitions(test_dual_mpv PRIVATE
                CROSSFADE_TEST_FFMPEG="${_MINGW_COMPILER_DIR}/ffmpeg.exe")
        endif()
    else()
        target_link_libraries(test_dual_mpv ${MPV_LIBRARIES})
    endif()
    crossfade_copy_onnx_runtime(test_dual_mpv)
    if(WIN32 AND EXISTS "${_MINGW_COMPILER_DIR}/libmpv-2.dll")
        add_test(NAME dual_mpv COMMAND ${CMAKE_COMMAND} -E env
            "PATH=${_MINGW_COMPILER_DIR};$ENV{PATH}"
            $<TARGET_FILE:test_dual_mpv>)
    else()
        add_test(NAME dual_mpv COMMAND test_dual_mpv)
    endif()

    # Headless HTTP harness used by scripts/party-smoke-test.sh.
    add_executable(party_smoke_server
        tests/party_smoke_server.cpp
        src/party/party_server.cpp
        src/party/party_util.cpp
    )
    target_include_directories(party_smoke_server PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core
        ${CMAKE_CURRENT_SOURCE_DIR}/src/party
        ${CMAKE_CURRENT_SOURCE_DIR}/src/net
        external)
    target_link_libraries(party_smoke_server Threads::Threads)
    if(WIN32)
        target_link_libraries(party_smoke_server ws2_32 iphlpapi bcrypt)
    endif()

    # Windows desktop-integration smoke test (SMTC + toasts). Standalone: it
    # links only the win32 modules so failures point at the platform layer.
    if(WIN32)
        add_executable(test_win_platform
            tests/test_win_platform.cpp
            win32/media_session.cpp
            win32/notifications.cpp)
        target_include_directories(test_win_platform PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/win32)
        target_link_libraries(test_win_platform
            Threads::Threads
            runtimeobject
            user32
            shell32
            advapi32)
        # Not part of ctest: the deep check needs an interactive desktop (the
        # system media flyout / notification platform). scripts/windows-platform-smoke.ps1
        # drives this executable end-to-end.
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(test_win_platform PRIVATE ${CROSSFADE_WARNINGS})
        endif()
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(tgt test_party_link test_party_queue test_party_util test_library
                    test_crossfade test_cache test_json test_session test_playlists
                    test_settings test_studio_project test_version_compare test_sha256
                    test_room_eq test_rooms)
            target_compile_options(${tgt} PRIVATE ${CROSSFADE_WARNINGS})
        endforeach()
    endif()

    # Tests that compile ytdlp.cpp need the Windows hidden-process helpers.
    if(WIN32)
        foreach(tgt test_library test_cache test_json test_session test_playlists)
            target_sources(${tgt} PRIVATE src/core/win_process.cpp)
        endforeach()
    endif()
endif()

if(UNIX)
    install(FILES packaging/crossfade.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES assets/crossfade.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
endif()
