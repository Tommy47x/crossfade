#pragma once
#include <string>

#ifdef P100_WINDOWS
#include <direct.h>
// POSIX mkdir(path, mode): the mode argument does not exist on Windows.
inline int mkdir(const char *path, int)
{
    return _mkdir(path);
}
#endif

// Central path resolution for p100.
//
// Config rule: $P100_CONFIG_DIR, else $XDG_CONFIG_HOME/crossfade, else
// ~/.config/crossfade. Legacy p100 directories are migrated once on first
// launch, so installs (and data copied from another machine) keep working.

std::string p100_exe_dir();

std::string p100_config_dir();
bool p100_ensure_config_dir();
std::string p100_config_path(const std::string &leaf);

// Parent directory of `path`, handling both '/' and '\\'. std::filesystem on
// Windows produces backslashes, so the old `rfind('/')` split returned the
// whole path and `mkdir()` then created a directory named after the file.
std::string p100_parent_dir(const std::string &path);

// Removes a stray directory that occupies a file path (artifact of the old
// split bug). Only an empty directory is removed; anything else is left alone.
void p100_clear_stray_dir(const std::string &path);

// Read-only app files: backend scripts and assets/fonts. Resolves the
// installed layout (<prefix>/share/p100), the dev tree, and $P100_SHARE_DIR.
std::string p100_share_dir();

// Directory containing the fonts: <share>/assets.
std::string p100_asset_dir();
