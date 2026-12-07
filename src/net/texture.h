#pragma once
#include <string>
#include <GL/gl.h>

// GL 1.2 enum used for texture wrapping; the Windows GL/gl.h only covers 1.1.
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

struct TextureInfo
{
    GLuint id = 0;
    int width = 0;
    int height = 0;
};

// Dominant, display-friendly colour extracted from a decoded thumbnail.
// `ready` means the image has been decoded and analysed; `valid` means the
// result is colourful enough to use (grey/monochrome covers fall back to the
// app accent). Both are false while the thumbnail is still loading.
struct TextureColor
{
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    bool ready = false;
    bool valid = false;
};

// Best-effort high-resolution version of a YouTube thumbnail URL: maxres for
// i.ytimg.com, 1080px for googleusercontent album art. Returns the original
// when it cannot be upgraded. Callers should fall back to the original if the
// high-res texture does not exist.
std::string texture_highres_url(const std::string &url,
                                const std::string &video_id = std::string());

// Returns id + pixel dimensions for a URL, kicking off a background load
// if it isn't cached yet. id == 0 while loading / after a failed fetch.
TextureInfo texture_info(const std::string &url);

// Best available cover for a track: the upgraded (maxres/1080) URL first, then
// the 640px YouTube cut if the upgrade is missing, then the original URL.
// Same lazy async loading as texture_info(); returns the best texture that is
// ready right now.
TextureInfo texture_cover_info(const std::string &url,
                               const std::string &video_id = std::string());
// Cached dominant colour for a thumbnail. Cheap to call every frame: the
// analysis happens once, in the loader, while the image is already decoded.
TextureColor texture_dominant_color(const std::string &url);
// Three colour samples from the left / centre / right of the cover, computed
// alongside the dominant colour in the same decode pass. Invalid entries mean
// that band had no usable colour (e.g. a monochrome sleeve); callers fall back
// to the dominant colour or the app accent.
bool texture_cover_palette(const std::string &url, TextureColor out[3]);
// Cover-fit UVs: fills a box of box_w x box_h with the texture, cropping
// the longer axis so the aspect ratio is preserved (i.e. no stretching).
// Returns false if the box or texture is degenerate.
bool cover_uv(const TextureInfo &info, float box_w, float box_h,
              float &u0, float &v0, float &u1, float &v1);
// Bundled artwork (the app mark, window logo, ...). Decoded once from a disk
// path on the main thread and cached under that path. Returns id == 0 when the
// file is missing.
TextureInfo texture_local_file(const std::string &path);
void process_texture_queue();// True when at least one decoded thumbnail is waiting for a main-thread GPU
// upload. The main loop uses it to trigger an immediate repaint instead of
// waiting out the idle frame interval.
bool has_pending_textures();
void clear_texture_cache();
void ensure_cache_dir();

// Returns the local file path of a cached thumbnail, downloads if missing.
std::string get_cached_thumbnail_path(const std::string &url);
// Same lookup without touching the network: "" when not already cached.
std::string thumbnail_cache_path(const std::string &url);
// True if the thumbnail is already present in the on-disk cache (no download).
bool thumbnail_is_cached(const std::string &url);