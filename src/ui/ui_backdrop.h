#pragma once
#include "imgui.h"
#include <GL/gl.h>
#include <string>

struct AppState;

// Album-colour ambient backdrop.
//
// `ui_backdrop_update()` is called once per frame after NewFrame(), before the
// main panels are drawn. It eases the current tint toward the playing track's
// dominant cover colour (falling back to the app accent), and drives the
// fade-in/out when the setting is toggled.
//
// `ui_backdrop_draw()` paints the (very faint) coloured wash into the ImGui
// background draw list. The main panels become translucent by exactly the
// same amount via `ui_backdrop_window_bg()`, so the wash reads as one
// continuous surface instead of a patchwork.
void ui_backdrop_update(const AppState &state);
void ui_backdrop_draw();

// Optional full-screen shader path. Call after glClear() and before
// ImGui_ImplOpenGL3_RenderDrawData(); it is a no-op unless the setting is on
// and the album backdrop is visible. Using a shader lets the gradient be
// dithered before 8-bit output, removing the bands OLED panels expose.
void ui_backdrop_render_shader();

// Inputs that fully determine the sampled backdrop colour. The list edge
// fades compare two of these to skip re-sampling a still backdrop.
struct BackdropSampleInputs
{
    ImVec4 tint = ImVec4(0.0f, 0.0f, 0.0f, 1.0f);
    float visibility = 0.0f;
    float strength = 0.0f;
    float pulse = 0.0f;
    float spin = 0.0f;
    float theme = 0.0f;
    float display_w = 0.0f;
    float display_h = 0.0f;
    bool accent_fallback = false;
    bool shader = false;
};

// Snapshot of the animation state that feeds ui_backdrop_sample().
BackdropSampleInputs ui_backdrop_sample_inputs();

// Visible background colour at a screen position: the wash and blooms
// composited at the current visibility over the base surface. Mirrors both the
// primitive and the shader draw paths, so anything painted with it (list edge
// fades) dissolves into the real backdrop without a seam.
ImVec4 ui_backdrop_sample(const ImVec2 &screen_pos);

// 0 = fully hidden (panels opaque), 1 = fully visible (panels transparent).
float ui_backdrop_visibility();

// ---------------------------------------------------------------------------
// Popup frosted glass
//
// The popup background is a real GPU blur of whatever sits behind it. The host
// renders the frame up to the popup's draw list, copies that framebuffer
// region into a texture, blurs it (two separable passes) and then renders the
// popup on top of the result. There is no previous-frame lag: the capture is
// taken from the same frame, right before the popup is drawn.
//
// Usage from UI code:
//   const bool glass = ui_popup_glass_supported();
//   push PopupBg transparent when glass...
//   BeginPopup(...)
//   ImTextureID tex = ui_popup_blur_attach(dl, min, max);
//   if (tex) ui_popup_glass_paint(dl, tex, min, max, rounding);
// ---------------------------------------------------------------------------
bool ui_popup_glass_supported();

// Cleared once per frame before the UI is built (`ui_popup_blur_attach` adds
// one entry per visible popup, in draw order).
void ui_popup_blur_reset();

// Registers the popup's draw list + screen rect. Returns the texture the popup
// should paint as its background (0 when the blur is unavailable).
ImTextureID ui_popup_blur_attach(ImDrawList *list, ImVec2 min, ImVec2 max);

// Paints the blurred backdrop, its glass tint and the rounded border.
void ui_popup_glass_paint(ImDrawList *dl, ImTextureID texture, ImVec2 min,
                          ImVec2 max, float rounding, float alpha = 1.0f);

int ui_popup_blur_count();

// Index of registration `index` inside `draw_data->CmdLists`, or -1.
int ui_popup_blur_index(int index, ImDrawData *draw_data);

// Captures + blurs the region for registration `index` into its texture.
// Must run after the draw lists before that popup have been rendered.
void ui_popup_blur_apply(int index, ImVec2 display_pos, ImVec2 framebuffer_scale,
                         int fb_width, int fb_height);

// Background colour for the four top-level app panels. Opaque when the
// backdrop is off, transparent as it fades in.
ImVec4 ui_backdrop_window_bg();

// Background for floating surfaces (right-click menus, small popups). Unlike
// the app panels these must stay readable over busy content, so they are a
// near-opaque elevated surface with just a hint of the backdrop.
ImVec4 ui_popup_bg();

// Current ambient tint (lifted dominant cover colour, or the app accent when
// nothing is loaded). Independent of whether the full backdrop is enabled, so
// the glowing separators can follow the album colour on their own. Alpha = 1.
ImVec4 ui_backdrop_tint();

// Hero card background blur. The shader-generated texture is produced once
// per cover URL (128x64, two separable passes) and then reused; request it
// while drawing, then call ui_hero_blur_process() once on the render thread
// before ImGui_ImplOpenGL3_RenderDrawData(). Returns 0 until it is ready.
void ui_hero_blur_request(const std::string &url);
void ui_hero_blur_process();
GLuint ui_hero_blur_texture(const std::string &url);
bool ui_hero_blur_size(const std::string &url, int &w, int &h);
void ui_hero_blur_clear();

// Higher-resolution version for the full-screen lyrics takeover. The hero's
// 128px blur looks pixelated when stretched across a whole window, so the
// immersive view requests a 512px texture with the same visual blur radius.
// It shares the shader and is generated by ui_hero_blur_process(), so callers
// don't need a second per-frame hook. Only the most recent covers are cached.
void ui_immersive_blur_request(const std::string &url);
GLuint ui_immersive_blur_texture(const std::string &url);
bool ui_immersive_blur_size(const std::string &url, int &w, int &h);
