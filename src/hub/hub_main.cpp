#include "hub/hub_boxart.hpp"
#include "hub/hub_model.hpp"
#include "hub/hub_osk.hpp"
#include "hub/hub_search.hpp"
#include "hub/hub_import.hpp"
#include "hub/hub_overlay.hpp"
#include "hub/hub_touch.hpp"
#if defined(RETCOMM_HUB_HAVE_PLAY)
#include "hub/hub_play.hpp"
#include "hub/hub_game_control_socket.hpp"
#include "hub/hub_title.hpp"
#include "hub/hub_vru.hpp"
#include "hub/hub_vru_mic.hpp"
#include "hub/hub_update.hpp"
#include "runner_probe.hpp" // Retro-Runtime: probe_runner
#include "transport.hpp"    // Retro-Runtime: utf8_args, path_utf8
#include "retcomm/process_env.hpp"
#include "link_protocol.hpp" // Retro-Runtime: kProtocolMajor / kProtocolMinor
#include "rcore/rcore.h"     // Retro-Runtime: RCORE_ABI_MAJOR / RCORE_DRAFT_REVISION
#endif
#include "hub/hub_theme.hpp"
#include "hub/hub_widgets.hpp"
#include "hub/hub_netplay.hpp"
#include "hub/hub_netplay_options.hpp"

#if !defined(RETCOMM_COMMIT)
#define RETCOMM_COMMIT ""
#endif
// A CI release sets RETCOMM_RELEASE_BUILD (CMake -DRETCOMM_RELEASE_BUILD=ON,
// .github/workflows/release.yml); every other build is a local one, and only a
// local build offers Direct mode's Developer page and the Update page's
// developer paths.
#if defined(RETCOMM_RELEASE_BUILD)
constexpr bool kLocalBuild = false;
#else
constexpr bool kLocalBuild = true;
#endif

#include "retcomm/catalog_sync.hpp"
#include "retcomm/config.hpp"
#include "retcomm/hash.hpp"
#include "retcomm/http.hpp"
#include "retcomm/paths.hpp"
#include "retcomm/runtime_update.hpp"
#include "retcomm/netplay_module.hpp"
#include "retcomm/platform_settings.hpp"
#include "retcomm/psx_input_profiles.hpp"
#include "retcomm/snes_platform_settings.hpp"
#include "retcomm/romm_saves.hpp"
#include "retcomm/mods.hpp"
#include "retcomm/romhacks.hpp"
#include "retcomm/core_titles.hpp"
#include "retcomm/self_update.hpp"

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_sdl3.h"
#if defined(IMGUI_ENABLE_FREETYPE)
#include "misc/freetype/imgui_freetype.h"
#endif

#include <SDL3/SDL.h>
#if defined(__ANDROID__)
#include <SDL3/SDL_main.h>
#endif
#include <SDL3/SDL_dialog.h>
#include "hub/hub_gl.hpp"
#if defined(__ANDROID__)
#include "hub/hub_android.hpp"
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h> // execv: --hub; the stderr tee
#endif

#include <set>
#include <unordered_set>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <fstream>
#include <future>
#include <map>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <charconv>
#include <sstream>
#include <cerrno>
#include <filesystem>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

// Resolve hub assets (fonts, platform icons). Prefer packaged locations, then
// walk up from the app base path for a source-tree assets/<kind> (local builds).
fs::path find_hub_asset_file(const char* kind, const char* filename) {
    std::error_code ec;
    auto try_file = [&](const fs::path& p) -> fs::path {
        if (p.empty()) return {};
        const fs::path c = fs::weakly_canonical(p, ec);
        const fs::path& use = (!ec && !c.empty()) ? c : p;
        if (fs::is_regular_file(use, ec)) return use;
        return {};
    };

    std::vector<fs::path> dirs;
    if (const char* assets = std::getenv("RETCOMM_ASSET_DIR"))
        dirs.push_back(fs::path(assets) / kind);
    // AppImage runtime sets APPDIR to the mounted squashfs root.
    if (const char* appdir = std::getenv("APPDIR")) {
        const fs::path ad(appdir);
        dirs.push_back(ad / "usr" / "share" / "retcomm" / kind);
        dirs.push_back(ad / "usr" / "bin" / kind);
        dirs.push_back(ad / kind);
    }
    // SDL3: cached string — do not free. Often …/usr/bin/ inside an AppImage.
    if (const char* base = SDL_GetBasePath()) {
        fs::path b(base);
        dirs.push_back(b);
        dirs.push_back(b / kind);
        dirs.push_back(b / ".." / "share" / "retcomm" / kind);
        dirs.push_back(b / ".." / "Resources" / kind);
        dirs.push_back(b / ".." / ".." / "Resources" / kind);
        // Local cmake: build/ → ../assets/<kind>
        fs::path walk = b;
        for (int i = 0; i < 6 && !walk.empty(); ++i) {
            dirs.push_back(walk / "assets" / kind);
            dirs.push_back(walk / kind);
            dirs.push_back(walk / "share" / "retcomm" / kind);
            walk = walk.parent_path();
        }
    }

    for (const auto& dir : dirs) {
        if (auto hit = try_file(dir / filename); !hit.empty()) return hit;
    }
    return {};
}

fs::path find_hub_font_file(const char* filename) {
    return find_hub_asset_file("fonts", filename);
}

// Fill a fixed-size UI text buffer, always NUL-terminated.
void copy_buf(char* dest, size_t dest_n, const std::string& src) {
    if (!dest || dest_n == 0) return;
    const size_t n = std::min(src.size(), dest_n - 1);
    std::memcpy(dest, src.data(), n);
    dest[n] = '\0';
}

std::string human_bytes(std::uintmax_t n) {
    const char* unit[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(n);
    int i = 0;
    while (v >= 1024.0 && i < 4) {
        v /= 1024.0;
        ++i;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), (i == 0 ? "%.0f %s" : "%.1f %s"), v, unit[i]);
    return buf;
}

// Catalog platform slug → human-readable label for library cards.
const char* platform_display_name(const std::string& slug) {
    if (slug.empty()) return "Library";
    if (slug == "psx" || slug == "ps1" || slug == "ps") return "PlayStation";
    if (slug == "snes") return "Super Nintendo";
    if (slug == "nes") return "NES";
    if (slug == "gba") return "Game Boy Advance";
    if (slug == "n64") return "Nintendo 64";
    if (slug == "genesis" || slug == "md" || slug == "megadrive") return "Genesis / Mega Drive";
    if (slug == "gb" || slug == "dmg") return "Game Boy";
    if (slug == "gbc") return "Game Boy Color";
    if (slug == "nds") return "Nintendo DS";
    if (slug == "psp") return "PlayStation Portable";
    return slug.c_str();
}

// Resolve assets/platforms/<slug>.png (falls back to all.png).
fs::path platform_icon_path(const std::string& slug) {
    std::string key = slug.empty() ? "all" : slug;
    for (char& c : key) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    // Nintendo 64's card is its controller: the same art the controller
    // settings draw (assets/src/n64_controller.py), not a second picture.
    if (key == "n64") {
        fs::path pad = find_hub_asset_file("controllers", "n64_controller.png");
        if (!pad.empty()) return pad;
    }
    fs::path hit = find_hub_asset_file("platforms", (key + ".png").c_str());
    if (!hit.empty()) return hit;
    if (key == "ps1" || key == "ps") {
        hit = find_hub_asset_file("platforms", "psx.png");
        if (!hit.empty()) return hit;
    }
    if (key == "md" || key == "megadrive") {
        hit = find_hub_asset_file("platforms", "genesis.png");
        if (!hit.empty()) return hit;
    }
    return find_hub_asset_file("platforms", "all.png");
}

// Load Lato like recomp-ui (18px body, oversample 2). Falls back to ImGui default.
// Merge symbols + (when FreeType is enabled) CBDT color emoji (Noto Color Emoji).
// `density` is the display scale (see UiScale below): glyphs are rasterized that
// much larger while keeping their 18-unit logical size, so text stays sharp on a
// scaled display instead of being a magnified 18px bitmap.
void load_hub_fonts(float density) {
    ImGuiIO& io = ImGui::GetIO();
#if defined(IMGUI_ENABLE_FREETYPE)
    // Color-layered glyphs (CBDT/CBLC) for Noto Color Emoji / Segoe UI Emoji.
    io.Fonts->FontBuilderFlags |= ImGuiFreeTypeBuilderFlags_LoadColor;
#endif
    const fs::path regular = find_hub_font_file("LatoLatin-Regular.ttf");
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.RasterizerDensity = density;
    static const ImWchar kRanges[] = {
        0x0020, 0x00FF, // Basic Latin + Latin-1
        0x2010, 0x2027, // dashes, curly quotes, ellipsis
        0,
    };
    constexpr float kBody = 18.0f;
    bool loaded = false;
    if (!regular.empty()) {
        loaded = io.Fonts->AddFontFromFileTTF(regular.string().c_str(), kBody, &cfg, kRanges) !=
                 nullptr;
        if (loaded) {
            std::fprintf(stderr, "retro-hub: loaded UI font %s\n", regular.string().c_str());
        } else {
            std::fprintf(stderr, "retro-hub: failed to load UI font %s\n",
                         regular.string().c_str());
        }
    }
    if (!loaded) {
        const char* appdir = std::getenv("APPDIR");
        const char* base = SDL_GetBasePath();
        std::fprintf(stderr,
                     "retro-hub: using ImGui default font (LatoLatin-Regular.ttf not found; "
                     "APPDIR=%s SDL_GetBasePath=%s)\n",
                     appdir ? appdir : "(null)", base ? base : "(null)");
        cfg.SizePixels = kBody;
        io.Fonts->AddFontDefault(&cfg);
    }

    auto merge_font_if_present = [&](const char* path, const ImWchar* ranges,
                                     bool color_emoji) -> bool {
        if (!path || !*path || !ranges) return false;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) return false;
        ImFontConfig merge_cfg;
        merge_cfg.MergeMode = true;
        merge_cfg.PixelSnapH = true;
        // Color emoji bitmaps ignore oversampling; keep outline fonts crisp.
        merge_cfg.OversampleH = color_emoji ? 1 : 2;
        merge_cfg.OversampleV = color_emoji ? 1 : 2;
        merge_cfg.RasterizerDensity = density;
#if defined(IMGUI_ENABLE_FREETYPE)
        if (color_emoji) merge_cfg.FontBuilderFlags |= ImGuiFreeTypeBuilderFlags_LoadColor;
#else
        if (color_emoji) return false;
#endif
        if (!io.Fonts->AddFontFromFileTTF(path, kBody, &merge_cfg, ranges)) return false;
        std::fprintf(stderr, "retro-hub: merged %s font %s\n",
                     color_emoji ? "color-emoji" : "symbol/emoji", path);
        return true;
    };
    static const ImWchar kSymbolRanges[] = {
        0x2000, 0x206F, // General Punctuation
        0x2190, 0x21FF, // Arrows
        0x2300, 0x23FF, // Misc Technical
        0x2460, 0x24FF, // Enclosed Alphanumerics
        0x25A0, 0x25FF, // Geometric Shapes
        0x2600, 0x26FF, // Misc Symbols (⚠)
        0x2700, 0x27BF, // Dingbats
        0x2B00, 0x2BFF, // Misc Symbols and Arrows
        0xFE00, 0xFE0F, // Variation Selectors
        0,
    };
    const char* kSymbolCandidates[] = {
        "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf",
        "/usr/share/fonts/noto/NotoSansSymbols-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansSymbols2-Regular.ttf",
#if defined(_WIN32)
        "C:\\Windows\\Fonts\\seguisym.ttf",
#elif defined(__APPLE__)
        "/System/Library/Fonts/Apple Symbols.ttf",
        "/System/Library/Fonts/Supplemental/Apple Symbols.ttf",
#endif
        nullptr,
    };
    bool merged_symbols = false;
    for (int i = 0; kSymbolCandidates[i]; ++i) {
        if (merge_font_if_present(kSymbolCandidates[i], kSymbolRanges, false)) {
            merged_symbols = true;
            break;
        }
    }
#ifdef IMGUI_USE_WCHAR32
    static const ImWchar kEmojiRanges[] = {
        0x2600, 0x26FF,   // Misc Symbols (color ⚠ when available)
        0x2700, 0x27BF,   // Dingbats
        0x1F300, 0x1F5FF, // Misc Symbols and Pictographs
        0x1F600, 0x1F64F, // Emoticons
        0x1F680, 0x1F6FF, // Transport and Map
        0x1F900, 0x1F9FF, // Supplemental Symbols and Pictographs
        0,
    };
    const char* kColorEmojiCandidates[] = {
#if defined(IMGUI_ENABLE_FREETYPE)
        "/usr/share/fonts/noto/NotoColorEmoji.ttf",
        "/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf",
        "/usr/share/fonts/google-noto-color-emoji/NotoColorEmoji.ttf",
#if defined(_WIN32)
        "C:\\Windows\\Fonts\\seguiemj.ttf",
#elif defined(__APPLE__)
        "/System/Library/Fonts/Apple Color Emoji.ttc",
#endif
#endif
        nullptr,
    };
    const char* kOutlineEmojiCandidates[] = {
        "/usr/share/fonts/noto/NotoEmoji-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoEmoji-Regular.ttf",
#if defined(_WIN32)
        "C:\\Windows\\Fonts\\seguiemj.ttf",
#endif
        nullptr,
    };
    bool merged_emoji = false;
    for (int i = 0; kColorEmojiCandidates[i]; ++i) {
        if (merge_font_if_present(kColorEmojiCandidates[i], kEmojiRanges, true)) {
            merged_emoji = true;
            break;
        }
    }
    if (!merged_emoji) {
        for (int i = 0; kOutlineEmojiCandidates[i]; ++i) {
            if (merge_font_if_present(kOutlineEmojiCandidates[i], kEmojiRanges, false)) {
                merged_emoji = true;
                break;
            }
        }
    }
    if (!merged_emoji) {
#if defined(IMGUI_ENABLE_FREETYPE)
        std::fprintf(stderr, "retro-hub: no color/outline emoji font found\n");
#else
        std::fprintf(stderr,
                     "retro-hub: no outline emoji font found (rebuild with FreeType for "
                     "color emoji)\n");
#endif
    }
#endif
    if (!merged_symbols) {
        std::fprintf(stderr,
                     "retro-hub: no symbol fallback font found (⚠ may not render)\n");
    }

    io.FontGlobalScale = 1.0f;
}

// ---------------------------------------------------------------------------
// Display scaling
// ---------------------------------------------------------------------------
// SDL3 hands us a window measured in *pixels* on Windows: with "Scale and
// layout" at 150% a 1280x800 window is still 1280x800 physical pixels, so the
// 18px body font and every hard-coded padding in this file came out a third
// smaller than the rest of the desktop.
//
// Rather than multiply ~600 layout constants, the UI keeps drawing in logical
// units and the frame is stretched instead: io.DisplaySize becomes the pixel
// size divided by the scale, io.DisplayFramebufferScale carries the factor into
// the GL backend's viewport/scissor, and the atlas is rasterized at that density
// so text is genuinely sharper rather than a magnified bitmap. At scale 1.0
// nothing below changes a single value.
struct UiScale {
    // Pixels per logical unit — what the framebuffer and the font atlas use.
    float px = 1.f;
    // SDL screen coordinates per logical unit — what mouse events and window
    // sizes use. Equals `px` on Windows (screen coords are pixels there) and
    // 1.0 where SDL reports the density through the pixel size instead
    // (macOS retina, Wayland with SDL_WINDOW_HIGH_PIXEL_DENSITY).
    float coords = 1.f;

    bool identity() const { return px == 1.f && coords == 1.f; }
};

// Config / env preference, else the display's own scale. Auto never shrinks:
// a display reporting under 100% still draws 1:1.
float resolve_ui_scale_px(SDL_Window* window, float pref) {
    float s = 0.f;
    if (const char* env = std::getenv("RETCOMM_UI_SCALE")) s = std::strtof(env, nullptr);
    if (!(s > 0.f)) s = pref;
    if (s > 0.f) return std::clamp(s, 0.5f, 4.f);
    if (window) s = SDL_GetWindowDisplayScale(window);
    if (!(s > 0.f)) s = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (!(s > 0.f)) return 1.f;
#if defined(__ANDROID__)
    // Android's display scale is its density, sized for touch-first apps. At
    // that scale a landscape phone is ~890x410 logical units against the
    // 1280x800 this UI is laid out for, and the setup wizard and pages fill and
    // crowd the screen. Draw a little smaller; the presets still pin a size.
    s *= 0.85f;
#endif
    return std::clamp(s, 1.f, 4.f);
}

UiScale resolve_ui_scale(SDL_Window* window, float pref) {
    UiScale out;
    out.px = resolve_ui_scale_px(window, pref);
    // display scale = pixel density * content scale, so the pixel density is
    // exactly the part SDL already applied to the window's pixel size.
    float density = window ? SDL_GetWindowPixelDensity(window) : 1.f;
    if (!(density > 0.f)) density = 1.f;
    out.coords = std::max(out.px / density, 0.05f);
    return out;
}

// Re-rasterize the atlas after the scale changed (monitor swap, settings edit).
// Only safe between frames.
void rebuild_hub_fonts(float density) {
    ImGuiIO& io = ImGui::GetIO();
    ImGui_ImplOpenGL3_DestroyFontsTexture();
    io.Fonts->Clear();
    load_hub_fonts(density);
    io.Fonts->Build();
    ImGui_ImplOpenGL3_CreateFontsTexture();
}

// Mouse input reaches ImGui in window coordinates; move it into logical units.
// The backend reads only the fields touched here, and the hub's own handlers
// (gamepad/key bind capture) never look at mouse coordinates.
void scale_mouse_event(SDL_Event& e, float coords) {
    if (coords == 1.f) return;
    switch (e.type) {
    case SDL_EVENT_MOUSE_MOTION:
        e.motion.x /= coords;
        e.motion.y /= coords;
        e.motion.xrel /= coords;
        e.motion.yrel /= coords;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        e.button.x /= coords;
        e.button.y /= coords;
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        e.wheel.mouse_x /= coords;
        e.wheel.mouse_y /= coords;
        break;
    default:
        break;
    }
}

// True where ImGui_ImplSDL3 re-asserts the cursor from the global mouse state
// every frame (same driver whitelist it uses). Elsewhere — Wayland — there is
// no global cursor and motion events are the only source.
bool sdl_has_global_mouse() {
    const char* drv = SDL_GetCurrentVideoDriver();
    if (!drv) return false;
    static const char* kWhitelist[] = {"windows", "cocoa", "x11", "DIVE", "VMAN"};
    for (const char* w : kWhitelist) {
        if (std::strncmp(drv, w, std::strlen(w)) == 0) return true;
    }
    return false;
}

// Install the logical coordinate space for the frame about to be built. Runs
// after ImGui_ImplSDL3_NewFrame(), which fills io.DisplaySize with the window's
// pixel size and queues an unscaled cursor position; ours is queued last, so it
// is the one ImGui::NewFrame() ends up applying.
void apply_ui_scale_frame(SDL_Window* window, const UiScale& s) {
    if (s.identity()) return;
    ImGuiIO& io = ImGui::GetIO();
    int px_w = 0, px_h = 0;
    SDL_GetWindowSizeInPixels(window, &px_w, &px_h);
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) px_w = px_h = 0;
    io.DisplaySize = ImVec2(static_cast<float>(px_w) / s.px, static_cast<float>(px_h) / s.px);
    io.DisplayFramebufferScale = ImVec2(s.px, s.px);

    if (sdl_has_global_mouse() && SDL_GetKeyboardFocus() == window) {
        float gx = 0.f, gy = 0.f;
        int wx = 0, wy = 0;
        SDL_GetGlobalMouseState(&gx, &gy);
        SDL_GetWindowPosition(window, &wx, &wy);
        io.AddMousePosEvent((gx - static_cast<float>(wx)) / s.coords,
                            (gy - static_cast<float>(wy)) / s.coords);
    }
}

// Size and place the window for the resolved scale, keeping every part the user
// has to grab — title bar, borders — inside the desktop's work area.
//
// The 1280x800 this UI is written against is a LOGICAL size, so at 150% it asks
// for 1920x1200 pixels and at 300% for 3840x2400: on most monitors that does not
// fit. The old code clamped those numbers to the usable bounds and centred the
// result, which failed twice over. SDL sizes and positions the CLIENT area, so
// the caption lives above y and was never paid for; and SDL_WINDOWPOS_CENTERED
// centres on the DISPLAY bounds, not the usable bounds the size was clamped to,
// so a window as tall as the work area was pushed up by half the taskbar's
// height and its title bar ended up off the top of the screen — unreachable,
// with no grabbable edges either, because it already spanned the work area.
void fit_window_to_display(SDL_Window* window, const UiScale& s) {
    const int want_w = static_cast<int>(std::lround(1280.f * s.coords));
    const int want_h = static_cast<int>(std::lround(800.f * s.coords));

    SDL_Rect usable{};
    const SDL_DisplayID did = SDL_GetDisplayForWindow(window);
    if (!did || !SDL_GetDisplayUsableBounds(did, &usable) || usable.w <= 0 || usable.h <= 0) {
        // No work area to reason about: honour the scale and let the window
        // manager place it, which is what this did before any of the above.
        if (s.coords != 1.f) {
            SDL_SetWindowSize(window, want_w, want_h);
            SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        }
        return;
    }

    // Frame extents come from the live window, so they are already in the
    // display's own scale. Platforms without server-side decorations report
    // nothing and leave these at 0, where the margin alone is the slack.
    int frame_t = 0, frame_l = 0, frame_b = 0, frame_r = 0;
    SDL_GetWindowBordersSize(window, &frame_t, &frame_l, &frame_b, &frame_r);
    const int margin = static_cast<int>(std::lround(16.f * s.coords));

    // Centre the whole FRAME in the work area, never letting the caption cross
    // the top edge. Runs before a maximize too, so Restore lands somewhere sane.
    auto place = [&](int w, int h) {
        SDL_SetWindowSize(window, w, h);
        int x = usable.x + frame_l + (usable.w - (w + frame_l + frame_r)) / 2;
        int y = usable.y + frame_t + (usable.h - (h + frame_t + frame_b)) / 2;
        if (x < usable.x + frame_l) x = usable.x + frame_l;
        if (y < usable.y + frame_t) y = usable.y + frame_t;
        SDL_SetWindowPosition(window, x, y);
    };

    const int max_w = usable.w - frame_l - frame_r - margin * 2;
    const int max_h = usable.h - frame_t - frame_b - margin * 2;
    if (max_w <= 0 || max_h <= 0) {   // a work area smaller than its own chrome
        place(want_w, want_h);
        return;
    }

    if (want_w > max_w || want_h > max_h) {
        // Too big to place by hand. Maximizing is the honest version of what the
        // clamp was reaching for: the OS owns the geometry, the title bar is
        // always reachable, snapping works, and Restore gives back the size set
        // here. This is also the 100% path on a small laptop panel, where an
        // 800-tall window never fit a 768-tall screen and nothing clamped it.
        place(std::min(want_w, max_w), std::min(want_h, max_h));
        SDL_MaximizeWindow(window);
        return;
    }
    place(want_w, want_h);
}

using retcomm::hub::BoxartCache;
using retcomm::hub::BoxartTexture;
using retcomm::hub::FolderPickTarget;
using retcomm::hub::SetupPath;
using retcomm::hub::HubJob;
using retcomm::hub::HubModel;
using retcomm::hub::Theme;
using retcomm::hub::TitleRow;

#if defined(RETCOMM_HUB_HAVE_PLAY)
// The core settings page ("n64lle Settings"), defined with Direct mode below:
// the library reaches it from a platform header's Configure button.
bool core_settings_platform(const std::string& platform);
const char* core_settings_button_label(const std::string& platform);
bool core_settings_dirty();
// The page's title and its System / Gamepads switch, drawn by the header
// (draw_marquee) rather than inside the page. The label is null where the page
// has no switch.
bool pad_capture_active();
bool core_settings_step_back(HubModel& hub);
bool core_settings_is_global();
void open_global_settings(HubModel& hub, const char* section);
std::string core_settings_header_title();
const char* core_settings_switch_label();
void core_settings_switch();
bool save_core_settings(HubModel& hub, std::string* err);
void close_core_settings(HubModel& hub);
void open_core_settings_for_library(HubModel& hub, const std::string& platform,
                                    const TitleRow* row);
bool core_settings_capture_event(HubModel& hub, const SDL_Event& e);
void draw_core_settings_panel(HubModel& hub, const Theme& th, BoxartCache& boxart);
#else
bool core_settings_platform(const std::string&) { return false; }
bool core_settings_is_global() { return false; }
#endif

void SDLCALL on_folder_dialog(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* hub = static_cast<HubModel*>(userdata);
    if (!hub) return;
    std::lock_guard<std::mutex> lock(hub->folder_pick_mu);
    hub->folder_pick_busy = false;
    if (!filelist) {
        hub->folder_pick_target = FolderPickTarget::None;
        hub->folder_pick_path.clear();
        return; // error
    }
    if (!filelist[0]) {
        hub->folder_pick_target = FolderPickTarget::None;
        hub->folder_pick_path.clear();
        return; // canceled
    }
    hub->folder_pick_path = filelist[0];
}

void begin_folder_pick(HubModel& hub, SDL_Window* window, FolderPickTarget target,
                       const char* current_path) {
    {
        std::lock_guard<std::mutex> lock(hub.folder_pick_mu);
        if (hub.folder_pick_busy) return;
        hub.folder_pick_busy = true;
        hub.folder_pick_target = target;
        hub.folder_pick_path.clear();
    }
    const char* start = nullptr;
    if (current_path && current_path[0] != '\0') start = current_path;
#if defined(__ANDROID__)
    (void)window;
    (void)start;
    retcomm::hub::android_show_folder_dialog(on_folder_dialog, &hub);  // SDL has no folder dialog here
#else
    SDL_ShowOpenFolderDialog(on_folder_dialog, &hub, window, start, false);
#endif
}

void SDLCALL on_file_dialog(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* hub = static_cast<HubModel*>(userdata);
    if (!hub) return;
    std::lock_guard<std::mutex> lock(hub->file_pick_mu);
    hub->file_pick_busy = false;
    hub->file_pick_paths.clear();
    if (!filelist || !filelist[0]) {
        hub->file_pick_kind = retcomm::hub::FilePickKind::None;
        hub->file_pick_platform.clear();
        hub->file_pick_title_id.clear();
        return;
    }
    for (const char* const* p = filelist; *p; ++p) hub->file_pick_paths.emplace_back(*p);
}

std::string strip_dot_ext(std::string e) {
    if (!e.empty() && e.front() == '.') e.erase(e.begin());
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

std::string join_ext_pattern(const std::set<std::string>& exts) {
    std::string pat;
    for (const auto& e : exts) {
        if (e.empty() || e == "*") continue;
        if (!pat.empty()) pat.push_back(';');
        pat += e;
    }
    return pat;
}

std::set<std::string> rom_exts_for_platform(const retcomm::Catalog& catalog,
                                            const std::string& platform) {
    const bool is_psx = platform == "psx" || platform == "ps1" || platform == "ps";
    std::set<std::string> exts;
    for (const auto& t : catalog.titles) {
        const bool t_is_psx =
            t.platform == "psx" || t.platform == "ps1" || t.platform == "ps";
        if (is_psx ? !t_is_psx : t.platform != platform) continue;
        for (const auto& e : t.rom_extensions) {
            const std::string s = strip_dot_ext(e);
            if (s.empty()) continue;
            // PSX: no cooked ISO / CHD ever (no reliable multi-track TOC).
            if (is_psx && (s == "iso" || s == "chd")) continue;
            exts.insert(s);
        }
    }
    if (is_psx) {
        // Library baseline: cue sheets + bin tracks; catalog titles may add
        // self-contained official images (e.g. Tomba!'s Steam .car payload).
        exts.insert("cue");
        exts.insert("bin");
        return exts;
    }
    if (!exts.empty()) return exts;
    // Fallbacks aligned with Retro-Catalog platform-defaults.json
    if (platform == "snes") return {"sfc", "smc", "fig", "swc"};
    if (platform == "gba") return {"gba"};
    if (platform == "n64") return {"z64", "n64", "v64"};
    if (platform == "genesis" || platform == "md" || platform == "megadrive")
        return {"bin", "md", "gen", "smd"};
    return {"bin", "rom", "iso", "cue"};
}

std::set<std::string> save_exts_for_platform(const retcomm::Catalog& catalog,
                                             const std::string& platform) {
    if (platform == "psx" || platform == "ps1" || platform == "ps") return {"mcd"};
    std::set<std::string> exts;
    auto add_glob = [&](const std::string& g) {
        const auto dot = g.find_last_of('.');
        if (dot == std::string::npos) return;
        const std::string s = strip_dot_ext(g.substr(dot));
        if (!s.empty()) exts.insert(s);
    };
    for (const auto& t : catalog.titles) {
        if (t.platform != platform) continue;
        for (const auto& g : t.saves_memcard_glob) add_glob(g);
        for (const auto& g : t.saves_sram_glob) add_glob(g);
    }
    if (!exts.empty()) return exts;
    if (platform == "gba") return {"sav"};
    return {"srm", "sav", "mcd", "mcr"};
}

std::set<std::string> bios_exts_for_platform(const std::string& platform) {
    if (platform == "psx" || platform == "ps1" || platform == "ps") return {"bin"};
    return {"bin", "rom", "bios", "img"};
}

void begin_file_pick(HubModel& hub, SDL_Window* window, retcomm::hub::FilePickKind kind,
                     const std::string& platform, const std::string& filter_name,
                     const std::set<std::string>& exts, bool allow_many,
                     const std::string& title_id = {}) {
    const std::string pattern = join_ext_pattern(exts);
    if (pattern.empty()) return;
    {
        std::lock_guard<std::mutex> lock(hub.file_pick_mu);
        if (hub.file_pick_busy) return;
        hub.file_pick_busy = true;
        hub.file_pick_kind = kind;
        hub.file_pick_platform = platform;
        hub.file_pick_title_id = title_id;
        hub.file_pick_paths.clear();
        hub.file_pick_filter_name = filter_name;
        hub.file_pick_filter_pattern = pattern;
    }
    // Pointers must remain valid until the callback runs.
    static SDL_DialogFileFilter filters[1];
    filters[0].name = hub.file_pick_filter_name.c_str();
    filters[0].pattern = hub.file_pick_filter_pattern.c_str();
    SDL_ShowOpenFileDialog(on_file_dialog, &hub, window, filters, 1, nullptr, allow_many);
}

void begin_export_activity_log(HubModel& hub, SDL_Window* window) {
    {
        std::lock_guard<std::mutex> lock(hub.file_pick_mu);
        if (hub.file_pick_busy) return;
        hub.file_pick_busy = true;
        hub.file_pick_kind = retcomm::hub::FilePickKind::ExportActivityLog;
        hub.file_pick_platform.clear();
        hub.file_pick_title_id.clear();
        hub.file_pick_paths.clear();
        hub.file_pick_filter_name = "Log files";
        hub.file_pick_filter_pattern = "log";
        hub.file_pick_default_location =
            (retcomm::user_home_dir() / "retcomm-launcher.log").string();
    }
    static SDL_DialogFileFilter filters[1];
    filters[0].name = hub.file_pick_filter_name.c_str();
    filters[0].pattern = hub.file_pick_filter_pattern.c_str();
    SDL_ShowSaveFileDialog(on_file_dialog, &hub, window, filters, 1,
                           hub.file_pick_default_location.c_str());
}

// ImGui opens a text field for editing only when the activation carries
// ImGuiActivateFlags_PreferInput. A pad produces that on the north face button
// alone: A is a "tweak", and tweaking a text field does nothing, so on a
// controller the field simply refuses to open. A is the button a player will
// press on a controller-first shell, so when the ring is on a text field and A
// goes down, re-issue the activation as an input one and tell the on-screen
// keyboard it is wanted. Must be called immediately after the widget, while it
// is still the last item.
void pad_a_opens_text_field() {
    ImGuiContext& g = *ImGui::GetCurrentContext();
    if (g.NavInputSource != ImGuiInputSource_Gamepad) return;
    const ImGuiID id = ImGui::GetItemID();
    if (id == 0 || g.ActiveId == id || !ImGui::IsItemFocused()) return;
    if (!ImGui::IsKeyPressed(ImGuiKey_NavGamepadActivate, false)) return;
    // Queued rather than applied: NavUpdate has already run for this frame, so
    // the field picks it up at the top of the next one.
    g.NavNextActivateId = id;
    g.NavNextActivateFlags =
        ImGuiActivateFlags_PreferInput | ImGuiActivateFlags_TryToPreserveState;
    retcomm::hub::osk_arm_for_pad();
}

// Every text field in the hub goes through these so the pad rule above holds
// everywhere, rather than on whichever fields someone remembered.
bool hub_input_text(const char* id, char* buf, size_t buf_n, ImGuiInputTextFlags flags = 0) {
    const bool changed = ImGui::InputText(id, buf, buf_n, flags);
    pad_a_opens_text_field();
    return changed;
}

bool hub_input_text_hint(const char* id, const char* hint, char* buf, size_t buf_n,
                         ImGuiInputTextFlags flags = 0) {
    const bool changed = ImGui::InputTextWithHint(id, hint, buf, buf_n, flags);
    pad_a_opens_text_field();
    return changed;
}

// Path field + native Browse button. Returns true if the text field changed.
bool path_field_with_browse(const char* label, const char* input_id, char* buf, size_t buf_n,
                            HubModel& hub, SDL_Window* window, FolderPickTarget target,
                            const Theme& th) {
    ImGui::TextColored(th.text_muted, "%s", label);
    const float browse_w = 96.f;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float input_w = ImGui::GetContentRegionAvail().x - browse_w - gap;
    bool changed = false;
    if (input_w > 80.f) ImGui::SetNextItemWidth(input_w);
    changed = hub_input_text(input_id, buf, buf_n);
    ImGui::SameLine();
    bool busy = false;
    {
        std::lock_guard<std::mutex> lock(hub.folder_pick_mu);
        busy = hub.folder_pick_busy;
    }
    ImGui::BeginDisabled(busy);
    ImGui::PushID(input_id);
    if (ImGui::Button("Browse", ImVec2(browse_w, 0)))
        begin_folder_pick(hub, window, target, buf);
    ImGui::PopID();
    ImGui::EndDisabled();
    return changed;
}

bool title_has_rom_source(const TitleRow& r) { return r.has_rom || r.has_romm; }

bool library_search_active(const HubModel& hub) {
    return !retcomm::hub::search_query_empty(hub.library_search);
}

// The search box, then Filter Unsupported Titles: keep rows with a ROM source,
// or anything already installed.
bool title_passes_library_filter(const TitleRow& r, const HubModel& hub) {
    if (!retcomm::hub::title_matches_search(r.name, r.id, r.author, hub.library_search))
        return false;
    if (!hub.cfg.filter_unsupported_titles) return true;
    if (title_has_rom_source(r)) return true;
    if (r.installed || r.install_dir_present || r.has_preserved_state) return true;
    return false;
}

// Set while the search field holds the keyboard (or let go of it this frame),
// so the Escape that clears or leaves the field does not also go Back.
bool g_search_field_busy = false;

// The library's search box: a field and a Clear button on one line. A pad
// reaches it with up from the grid and opens it with A (pad_a_opens_text_field
// raises the on-screen keyboard); Ctrl+F jumps to it from a keyboard. Escape in
// the field clears it, then leaves it.
void draw_library_search(HubModel& hub) {
    const bool active = library_search_active(hub);
    const float clear_w = 90.f;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(std::max(160.f, std::min(520.f, ImGui::GetContentRegionAvail().x -
                                                                 clear_w - gap)));
    if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_F, ImGuiInputFlags_RouteGlobal))
        ImGui::SetKeyboardFocusHere();
    hub_input_text_hint("##library_search", "Search games (name, id, author)  Ctrl+F",
                        hub.library_search, sizeof hub.library_search,
                        ImGuiInputTextFlags_EscapeClearsAll | ImGuiInputTextFlags_AutoSelectAll);
    g_search_field_busy = ImGui::IsItemActive() || ImGui::IsItemDeactivated();
    ImGui::SameLine();
    ImGui::BeginDisabled(!active);
    if (ImGui::Button("Clear##library_search", ImVec2(clear_w, 0)))
        hub.library_search[0] = '\0';
    ImGui::EndDisabled();
}

// What an empty page says while a search is narrowing it.
void draw_search_no_matches(const HubModel& hub, const Theme& th) {
    ImGui::Dummy(ImVec2(0, 12.f));
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped("No matches for \"%s\". Clear the search to see every game.",
                       hub.library_search);
    ImGui::PopStyleColor();
}

const char* chip_label(const TitleRow& r) {
    if (r.update_available) return "UPDATE";
    if (r.installed && r.runtime == "wine") return "WINE";
    if (r.installed) return "INSTALLED";
    if (r.install_dir_present) return "NEEDS SETUP";
    // Keep-saves uninstall: catalog/ROM state, not a broken install.
    if (r.has_rom) return "ROM READY";
    if (r.has_romm) return "ON ROMM";
    if (r.has_preserved_state) return "SAVES KEPT";
    return "CATALOG";
}

ImVec4 chip_color(const TitleRow& r, const Theme& th) {
    if (r.update_available) return th.warn;
    if (r.installed && r.runtime == "wine") return th.good;
    if (r.installed) return th.good;
    if (r.install_dir_present) return th.warn;
    if (r.has_rom) return th.focus;
    if (r.has_romm) return th.accent;
    if (r.has_preserved_state) return th.focus;
    return th.text_muted;
}

// Corner glyph on library boxart (drawn inside the status badge).
enum class TileStatusIcon : int {
    None = 0,
    Catalog,    // installable / catalog-only (no ROM gate)
    NoRom,      // local build needs a ROM; none matched
    RomReady,   // verified ROM on disk — ready to install
    OnRomm,     // RomM match (download) — same download glyph as RomReady
    Installed,  // checkmark
    NeedsSetup, // partial install
    Update,     // small up-chevron (center update overlay still shown)
    Queued,     // pause mark — waiting in Install/Update backlog
};

TileStatusIcon tile_status_icon(const TitleRow& r) {
    if (r.update_available) return TileStatusIcon::Update;
    if (r.installed) return TileStatusIcon::Installed;
    if (r.install_dir_present) return TileStatusIcon::NeedsSetup;
    if (r.has_rom) return TileStatusIcon::RomReady;
    if (r.has_romm) return TileStatusIcon::OnRomm;
    // Default Install builds whenever a local recipe exists (even if a zip is
    // also advertised) — surface the missing-ROM badge for those titles.
    if (r.supports_local_build) return TileStatusIcon::NoRom;
    return TileStatusIcon::Catalog;
}

// Glyph ink on the badge fill (dark on bright accents, light on muted).
ImU32 status_glyph_ink(const ImVec4& badge_col, const Theme& th) {
    const float lum = 0.2126f * badge_col.x + 0.7152f * badge_col.y + 0.0722f * badge_col.z;
    if (lum > 0.55f) return ImGui::ColorConvertFloat4ToU32(th.background);
    return IM_COL32(245, 247, 252, 255);
}

void draw_status_badge_glyph(ImDrawList* dl, const ImVec2& c, float rad, TileStatusIcon icon,
                             ImU32 ink) {
    switch (icon) {
    case TileStatusIcon::None:
        break;
    case TileStatusIcon::Installed: {
        // Checkmark.
        const ImVec2 a(c.x - rad * 0.45f, c.y + rad * 0.02f);
        const ImVec2 b(c.x - rad * 0.08f, c.y + rad * 0.38f);
        const ImVec2 d(c.x + rad * 0.48f, c.y - rad * 0.36f);
        dl->AddLine(a, b, ink, 2.1f);
        dl->AddLine(b, d, ink, 2.1f);
        break;
    }
    case TileStatusIcon::NeedsSetup: {
        // Exclamation.
        dl->AddLine(ImVec2(c.x, c.y - rad * 0.42f), ImVec2(c.x, c.y + rad * 0.08f), ink, 2.2f);
        dl->AddCircleFilled(ImVec2(c.x, c.y + rad * 0.38f), rad * 0.14f, ink, 8);
        break;
    }
    case TileStatusIcon::Update: {
        // Up chevron.
        const float h = rad * 0.42f;
        const float w = rad * 0.40f;
        dl->AddTriangleFilled(ImVec2(c.x, c.y - h), ImVec2(c.x - w, c.y + h * 0.35f),
                              ImVec2(c.x + w, c.y + h * 0.35f), ink);
        break;
    }
    case TileStatusIcon::Queued: {
        // Pause bars (download waiting in queue).
        const float bw = rad * 0.22f;
        const float bh = rad * 0.55f;
        const float gap = rad * 0.18f;
        dl->AddRectFilled(ImVec2(c.x - gap - bw, c.y - bh * 0.5f),
                          ImVec2(c.x - gap, c.y + bh * 0.5f), ink, 1.4f);
        dl->AddRectFilled(ImVec2(c.x + gap, c.y - bh * 0.5f),
                          ImVec2(c.x + gap + bw, c.y + bh * 0.5f), ink, 1.4f);
        break;
    }
    case TileStatusIcon::RomReady: {
        // Check in a circle — local ROM verified / ready to install.
        dl->AddCircle(c, rad * 0.55f, ink, 16, 1.7f);
        const ImVec2 a(c.x - rad * 0.32f, c.y + rad * 0.02f);
        const ImVec2 b(c.x - rad * 0.06f, c.y + rad * 0.30f);
        const ImVec2 d(c.x + rad * 0.38f, c.y - rad * 0.28f);
        dl->AddLine(a, b, ink, 1.9f);
        dl->AddLine(b, d, ink, 1.9f);
        break;
    }
    case TileStatusIcon::OnRomm: {
        // Download: arrow into tray.
        const float h = rad * 0.36f;
        const float w = rad * 0.34f;
        const ImVec2 tip(c.x, c.y + h * 0.55f);
        dl->AddTriangleFilled(tip, ImVec2(c.x - w, c.y - h * 0.15f),
                              ImVec2(c.x + w, c.y - h * 0.15f), ink);
        const float stem_w = w * 0.38f;
        dl->AddRectFilled(ImVec2(c.x - stem_w * 0.5f, c.y - h * 0.70f),
                          ImVec2(c.x + stem_w * 0.5f, c.y - h * 0.05f), ink, 1.2f);
        dl->AddLine(ImVec2(c.x - rad * 0.48f, c.y + rad * 0.55f),
                    ImVec2(c.x + rad * 0.48f, c.y + rad * 0.55f), ink, 1.8f);
        break;
    }
    case TileStatusIcon::NoRom: {
        // Slash-circle (unavailable).
        dl->AddCircle(c, rad * 0.55f, ink, 16, 1.8f);
        dl->AddLine(ImVec2(c.x - rad * 0.38f, c.y + rad * 0.38f),
                    ImVec2(c.x + rad * 0.38f, c.y - rad * 0.38f), ink, 1.8f);
        break;
    }
    case TileStatusIcon::Catalog: {
        // Soft disc / catalog mark.
        dl->AddCircle(c, rad * 0.48f, ink, 16, 1.7f);
        dl->AddCircleFilled(c, rad * 0.14f, ink, 10);
        break;
    }
    }
}

// A button as wide as its label plus the same padding at both ends, so a
// fixed width never crowds (or clips) the text at one side.
float padded_button_width(const char* label, float pad = 20.f) {
    return ImGui::CalcTextSize(label).x + 2.f * pad;
}

// RomM brand purple (docs.romm.app brand guidelines: #553e98 / #371f69).
// When inside BeginDisabled (e.g. RomM not configured), keep default grey chrome.
bool romm_button(const char* label, const Theme& /*th*/, const ImVec2& size = ImVec2(0, 0)) {
    const bool disabled =
        (GImGui != nullptr) && ((GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0);
    if (disabled) return ImGui::Button(label, size);

    const ImVec4 btn(0.333f, 0.243f, 0.596f, 1.f);         // #553E98
    const ImVec4 hovered(0.420f, 0.322f, 0.690f, 1.f);     // #6B52B0
    const ImVec4 active(0.216f, 0.122f, 0.412f, 1.f);      // #371F69
    const ImVec4 text(0.929f, 0.898f, 0.973f, 1.f);        // #EDE5F8
    ImGui::PushStyleColor(ImGuiCol_Button, btn);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return clicked;
}

// Settings pages fill the window, so their Save / Cancel appear twice: in the
// page footer and in the header. One implementation of each keeps the two from
// ever disagreeing about what Cancel throws away.
void cancel_psx_bind_capture(HubModel& hub);
void cancel_snes_bind_capture(HubModel& hub);
void cancel_snes_gesture_capture(HubModel& hub);

bool any_settings_page_open(const HubModel& hub) {
    return hub.show_settings || hub.show_romm_settings || hub.show_psx_settings ||
           hub.show_snes_settings || hub.show_core_settings;
}

bool active_settings_dirty(const HubModel& hub) {
    if (hub.show_settings) return hub.settings.dirty;
    if (hub.show_romm_settings) return hub.romm_settings.dirty;
    if (hub.show_psx_settings) return hub.psx_settings.dirty;
    if (hub.show_snes_settings) return hub.snes_settings.dirty;
#if defined(RETCOMM_HUB_HAVE_PLAY)
    if (hub.show_core_settings) return core_settings_dirty();
#endif
    return false;
}

// Write the open page to disk. False on failure — the caller must leave the
// page open then, or the edits vanish with no way back to them.
bool save_active_settings(HubModel& hub) {
    std::string err;
    const char* what = nullptr;
    bool ok = false;
    if (hub.show_settings) {
        what = "settings";
        ok = hub.save_settings(&err);
    } else if (hub.show_romm_settings) {
        what = "RomM settings";
        ok = hub.save_romm_settings(&err);
    } else if (hub.show_psx_settings) {
        what = "PlayStation settings";
        ok = hub.save_psx_settings(&err);
    } else if (hub.show_snes_settings) {
        what = "Super Nintendo settings";
        ok = hub.save_snes_settings(&err);
#if defined(RETCOMM_HUB_HAVE_PLAY)
    } else if (hub.show_core_settings) {
        what = "core settings";
        ok = save_core_settings(hub, &err);
#endif
    } else {
        return false;
    }
    if (!ok) {
        hub.append_log(std::string(what) + " save failed: " + err);
        hub.set_status("Save failed");
        return false;
    }
    hub.show_toast("Saved!");
    return true;
}

// Hand the nav ring back to whichever body page is in front. Each page owns a
// separate child window, so the flag has to name the page rather than "content".
void request_page_focus(HubModel& hub) {
    switch (hub.library_nav) {
        case retcomm::hub::LibraryNav::Platforms: hub.home_focus_pending = true; break;
        case retcomm::hub::LibraryNav::Titles: hub.grid_focus_pending = true; break;
        case retcomm::hub::LibraryNav::Detail: hub.detail_focus_pending = true; break;
    }
}

// Home = the platform cards, the page the hub starts on.
void go_home(HubModel& hub) {
    hub.library_nav = retcomm::hub::LibraryNav::Platforms;
    hub.library_platform.clear();
    hub.home_focus_pending = true;
}

// Leave a title page for the grid it was opened from.
void go_back_to_titles(HubModel& hub) {
    hub.library_nav = retcomm::hub::LibraryNav::Titles;
    hub.grid_focus_pending = true;
}

// Leave every settings page and drop the drafts. Also ends any in-progress key
// or pad capture — walking away from the page must not leave the next keypress
// bound to a button the user can no longer see.
void close_settings_pages(HubModel& hub) {
    request_page_focus(hub);
    hub.show_mods_page = false;
    hub.show_netplay = false; // its connection and seat carry on (hub_netplay.hpp)
    hub.show_library_panel = false;
    hub.show_settings = false;
    hub.show_romm_settings = false;
    hub.show_psx_settings = false;
    hub.show_snes_settings = false;
    hub.settings.dirty = false;
    hub.romm_settings.dirty = false;
    hub.psx_settings.dirty = false;
    hub.psx_settings.capturing_hotkey = -1;
    hub.psx_settings.configuring_player = -1;
    hub.psx_settings.gamepads_tab = false;
    cancel_psx_bind_capture(hub);
    hub.snes_settings.dirty = false;
    hub.snes_settings.capturing_hotkey = -1;
    hub.snes_settings.configuring_player = -1;
    cancel_snes_bind_capture(hub);
    cancel_snes_gesture_capture(hub);
#if defined(RETCOMM_HUB_HAVE_PLAY)
    if (hub.show_core_settings) close_core_settings(hub); // drops the draft
#endif
}

// Panel width. Shared by the slide, the dim and the click-outside test.
float nav_drawer_width() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    return std::min(360.f, vp->WorkSize.x * 0.85f);
}

// While the drawer is over the page, the wheel must not scroll what is behind
// it. BeginDisabled covers hover, clicks and nav, but not scrolling, so the
// page's scrolling children opt out of the wheel for the duration.
ImGuiWindowFlags page_wheel_flags(const HubModel& hub) {
    return hub.drawer_t > 0.f ? ImGuiWindowFlags_NoScrollWithMouse : 0;
}

void shell_home(HubModel& hub); // the overlay shell's way back to Home (below)

void open_nav_drawer(HubModel& hub) {
    // The overlay shell has no drawer: its tabs are the navigation, and the
    // gestures that opened the drawer (Start, L3 + R3, the edge swipe) go Home.
    if (retcomm::hub::overlay::enabled()) {
        shell_home(hub);
        return;
    }
    hub.drawer_open = true;
    hub.drawer_focus_pending = true;
}

void close_nav_drawer(HubModel& hub) {
    if (!hub.drawer_open) return;
    hub.drawer_open = false;
    hub.hub_refocus_pending = true;
    // Send the ring back to the page content. ImGui's nav init would otherwise
    // put it on the window's first item — the hamburger — so the next A press
    // reopened the drawer that was just closed.
    request_page_focus(hub);
}

void toggle_nav_drawer(HubModel& hub) {
    if (hub.drawer_open) close_nav_drawer(hub);
    else open_nav_drawer(hub);
}

// Advance the drawer slide and return the eased position (0 = gone, 1 = open).
// Ticked before the page is drawn, so the page can be made inert by the same
// value that places the panel.
float tick_nav_drawer(HubModel& hub) {
    if (hub.pending_open_menu) {
        hub.pending_open_menu = false;
        open_nav_drawer(hub);
    }
    const float target = hub.drawer_open ? 1.f : 0.f;
    constexpr float kSlideSeconds = 0.16f;
    const float dt = ImGui::GetIO().DeltaTime;
    const float step = dt > 0.f ? dt / kSlideSeconds : 1.f;
    if (hub.drawer_t < target) hub.drawer_t = std::min(target, hub.drawer_t + step);
    else if (hub.drawer_t > target) hub.drawer_t = std::max(target, hub.drawer_t - step);
    const float inv = 1.f - hub.drawer_t;
    return 1.f - inv * inv * inv;  // ease-out cubic
}

void draw_marquee(HubModel& hub, const Theme& th, float width) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float h = 72.f;
    dl->AddRectFilledMultiColor(p0, ImVec2(p0.x + width, p0.y + h),
                                ImGui::ColorConvertFloat4ToU32(th.background2),
                                ImGui::ColorConvertFloat4ToU32(th.background2),
                                ImGui::ColorConvertFloat4ToU32(th.background),
                                ImGui::ColorConvertFloat4ToU32(th.background));
    // Neon underline: CRT violet → icon green.
    dl->AddRectFilledMultiColor(ImVec2(p0.x, p0.y + h - 3), ImVec2(p0.x + width, p0.y + h),
                                ImGui::ColorConvertFloat4ToU32(th.accent),
                                ImGui::ColorConvertFloat4ToU32(th.good),
                                ImGui::ColorConvertFloat4ToU32(th.good),
                                ImGui::ColorConvertFloat4ToU32(th.accent));

    ImGui::Dummy(ImVec2(width, h));
    const bool in_settings = any_settings_page_open(hub);

    // Hamburger, top-left: the one place every page keeps. Disabled while a
    // settings page holds edits, because switching pages would drop them.
    constexpr float kHamburger = 40.f;
    constexpr float kBrandX = 16.f + kHamburger + 16.f;
    {
        const float ham_y = p0.y + (h - kHamburger) * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(p0.x + 16.f, ham_y));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.f);
        ImGui::BeginDisabled(in_settings);
        if (ImGui::Button("##hamburger", ImVec2(kHamburger, kHamburger))) toggle_nav_drawer(hub);
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip(in_settings ? "Save or cancel the open settings page first"
                                          : "Menu  (Start on a controller)");
        const ImVec2 c(p0.x + 16.f + kHamburger * 0.5f, ham_y + kHamburger * 0.5f);
        const ImU32 bar = ImGui::ColorConvertFloat4ToU32(in_settings ? th.text_muted : th.text);
        for (int i = -1; i <= 1; ++i) {
            const float yy = c.y + static_cast<float>(i) * 6.f;
            dl->AddLine(ImVec2(c.x - 9.f, yy), ImVec2(c.x + 9.f, yy), bar, 2.f);
        }
    }

    // A core's settings page names itself here ("<core> Settings") in place of
    // the product name and its tagline.
    std::string brand = "Retro Launcher";
    bool core_page = false;
#if defined(RETCOMM_HUB_HAVE_PLAY)
    if (hub.show_core_settings) {
        core_page = true;
        brand = core_settings_header_title();
    }
#endif
    ImGui::SetCursorScreenPos(ImVec2(p0.x + kBrandX,
                                     core_page ? p0.y + (h - ImGui::GetTextLineHeight()) * 0.5f
                                               : p0.y + 14.f));
    ImGui::PushStyleColor(ImGuiCol_Text, th.good);
    ImGui::TextUnformatted(brand.c_str());
    ImGui::PopStyleColor();
    if (!core_page) {
        ImGui::SetCursorScreenPos(ImVec2(p0.x + kBrandX, p0.y + 40.f));
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextUnformatted("Retro Compilation Manager");
        ImGui::PopStyleColor();
    }

    // Status chip (left of top-right actions).
    std::string chip = "Ready";
    ImVec4 chip_col = th.good;
    {
        std::string st;
        bool game_upd = false;
        {
            std::lock_guard<std::mutex> lock(hub.mu);
            st = hub.status;
            for (const auto& r : hub.rows) {
                if (r.update_available) {
                    game_upd = true;
                    break;
                }
            }
        }
        if (hub.job_running.load()) {
            chip = st.empty() ? "Working…" : st;
            if (chip.size() > 42) chip = chip.substr(0, 39) + "…";
            chip_col = th.accent;
        } else if (hub.launch_running.load()) {
            chip = (!st.empty() && st != "Ready") ? st : "Launching…";
            if (chip.size() > 42) chip = chip.substr(0, 39) + "…";
            chip_col = th.accent;
        } else if (hub.launcher_update_prompt_pending.load() ||
                   hub.toolchain_prompt_pending.load() || hub.toolchain_update_available ||
                   game_upd) {
            chip = "Update available";
            chip_col = th.warn;
        } else if (!st.empty() && st != "Ready") {
            // Keep last notable status briefly as chip when idle.
            if (st == "Up to date" || st.find("complete") != std::string::npos) {
                chip = st.size() > 42 ? st.substr(0, 39) + "…" : st;
                chip_col = th.text_muted;
            }
        }
    }
    {
        const ImVec2 chip_sz = ImGui::CalcTextSize(chip.c_str());
        const float chip_pad_x = 10.f;
        const float chip_pad_y = 5.f;
        const float chip_w = chip_sz.x + chip_pad_x * 2.f;
        const float chip_h = chip_sz.y + chip_pad_y * 2.f;
        // Clear of both brand lines (title + subtitle), not just the name.
        const float brand_w =
            core_page ? ImGui::CalcTextSize(brand.c_str()).x
                      : std::max(ImGui::CalcTextSize(brand.c_str()).x,
                                 ImGui::CalcTextSize("Retro Compilation Manager").x);
        const float chip_x = p0.x + kBrandX + brand_w + 28.f;
        const float chip_y = p0.y + (h - chip_h) * 0.5f;
        const ImVec2 c0(chip_x, chip_y);
        const ImVec2 c1(chip_x + chip_w, chip_y + chip_h);
        dl->AddRectFilled(c0, c1, ImGui::ColorConvertFloat4ToU32(th.background2), 6.f);
        dl->AddRect(c0, c1, ImGui::ColorConvertFloat4ToU32(chip_col), 6.f, 0, 1.5f);
        dl->AddText(ImVec2(chip_x + chip_pad_x, chip_y + chip_pad_y),
                    ImGui::ColorConvertFloat4ToU32(chip_col), chip.c_str());

        // Second chip: waiting Install/Update queue (only when non-empty).
        const std::size_t qn = hub.queued_job_count();
        if (qn > 0) {
            char qbuf[48];
            if (qn == 1)
                std::snprintf(qbuf, sizeof(qbuf), "1 queued");
            else
                std::snprintf(qbuf, sizeof(qbuf), "%zu queued", qn);
            const ImVec2 qsz = ImGui::CalcTextSize(qbuf);
            const float qw = qsz.x + chip_pad_x * 2.f;
            const float qh = qsz.y + chip_pad_y * 2.f;
            const float qx = chip_x + chip_w + 8.f;
            const float qy = p0.y + (h - qh) * 0.5f;
            const ImVec2 q0(qx, qy);
            const ImVec2 q1(qx + qw, qy + qh);
            dl->AddRectFilled(q0, q1, ImGui::ColorConvertFloat4ToU32(th.background2), 6.f);
            dl->AddRect(q0, q1, ImGui::ColorConvertFloat4ToU32(th.focus), 6.f, 0, 1.5f);
            dl->AddText(ImVec2(qx + chip_pad_x, qy + chip_pad_y),
                        ImGui::ColorConvertFloat4ToU32(th.focus), qbuf);
        }
    }

    // Top-right: Add/Scan Files + Check for Updates + Menu, or Save / Cancel
    // while a settings page is open — the header is where the eye lands, so it
    // carries the commit/discard choice rather than a bare way out.
    constexpr float kMenuH = 36.f;
    constexpr float kBtnGap = 8.f;
    const float btn_y = p0.y + (h - kMenuH) * 0.5f;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.f, 8.f));
    const float frame_pad_x = ImGui::GetStyle().FramePadding.x;

    if (hub.show_library_panel) {
        // Add/Scan Files has nothing to commit, so it gets a way out rather
        // than Save/Cancel — and Check for Updates would be the wrong action to
        // leave under the cursor on a page about importing files.
        const char* cancel_label = "Cancel";
        const float cancel_w =
            std::max(96.f, ImGui::CalcTextSize(cancel_label).x + frame_pad_x * 2.f);
        ImGui::SetCursorScreenPos(ImVec2(p0.x + width - 16.f - cancel_w, btn_y));
        if (ImGui::Button(cancel_label, ImVec2(cancel_w, kMenuH)))
            hub.show_library_panel = false;
    } else if (core_page) {
        // Save and Cancel live in the page's footer; the corner holds the one
        // switch between the page's two halves.
#if defined(RETCOMM_HUB_HAVE_PLAY)
        if (const char* label = core_settings_switch_label()) {
            const float w = std::max(120.f, ImGui::CalcTextSize(label).x + frame_pad_x * 2.f);
            ImGui::SetCursorScreenPos(ImVec2(p0.x + width - 16.f - w, btn_y));
            if (good_button(label, th, ImVec2(w, kMenuH))) core_settings_switch();
        }
#endif
    } else if (in_settings) {
        const char* save_label = "Save";
        const char* cancel_label = "Cancel";
        const float save_w =
            std::max(96.f, ImGui::CalcTextSize(save_label).x + frame_pad_x * 2.f);
        const float cancel_w =
            std::max(96.f, ImGui::CalcTextSize(cancel_label).x + frame_pad_x * 2.f);
        const float cancel_x = p0.x + width - 16.f - cancel_w;
        const float save_x = cancel_x - kBtnGap - save_w;

        // Say plainly that edits are pending, so Cancel never reads as "done".
        if (active_settings_dirty(hub)) {
            const char* warn_text = "unsaved changes";
            const ImVec2 ws = ImGui::CalcTextSize(warn_text);
            dl->AddText(ImVec2(save_x - 12.f - ws.x, p0.y + (h - ws.y) * 0.5f),
                        ImGui::ColorConvertFloat4ToU32(th.warn), warn_text);
        }

        ImGui::SetCursorScreenPos(ImVec2(save_x, btn_y));
        // Only leave on a save that landed; a failed write must keep the page
        // (and the edits) in front of the user.
        if (accent_button(save_label, th, ImVec2(save_w, kMenuH)) && save_active_settings(hub))
            close_settings_pages(hub);
        ImGui::SetCursorScreenPos(ImVec2(cancel_x, btn_y));
        if (ImGui::Button(cancel_label, ImVec2(cancel_w, kMenuH))) close_settings_pages(hub);
    } else {
        // Add/Scan Files and the old Menu button moved into the drawer; the
        // header keeps only the one action people reach for between sessions —
        // plus Back, which belongs beside it in the corner rather than down in
        // the page's own header band.
        float right_x = p0.x + width - 16.f;
        const bool show_back = hub.show_mods_page || hub.show_netplay ||
                               hub.library_nav != retcomm::hub::LibraryNav::Platforms;
        if (show_back) {
            const char* back_label = "Back";
            const float back_w =
                std::max(96.f, ImGui::CalcTextSize(back_label).x + frame_pad_x * 2.f);
            right_x -= back_w;
            ImGui::SetCursorScreenPos(ImVec2(right_x, btn_y));
            if (ImGui::Button(back_label, ImVec2(back_w, kMenuH))) {
                if (hub.show_mods_page) hub.show_mods_page = false;
                else if (hub.show_netplay) hub.show_netplay = false;
                else if (hub.library_nav == retcomm::hub::LibraryNav::Detail)
                    go_back_to_titles(hub);
                else go_home(hub);
            }
            right_x -= kBtnGap;
        }

        const char* updates_label = "Check for Updates";
        const float updates_w =
            std::max(120.f, ImGui::CalcTextSize(updates_label).x + frame_pad_x * 2.f);
        ImGui::SetCursorScreenPos(ImVec2(right_x - updates_w, btn_y));
        ImGui::BeginDisabled(hub.job_running.load());
        if (ImGui::Button(updates_label, ImVec2(updates_w, kMenuH)))
            hub.start_job(HubJob::CheckUpdates);
        ImGui::EndDisabled();
    }
    ImGui::PopStyleVar();

    ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + h + 8.f));
}

// Typical Named_Boxarts width/height per platform (placeholder when art missing).
// Real textures always size with their own aspect — never stretched to this.
float platform_boxart_aspect(const std::string& slug) {
    if (slug == "psx" || slug == "ps1" || slug == "ps" || slug == "psp") return 1.0f;
    if (slug == "gba" || slug == "gb" || slug == "gbc" || slug == "dmg") return 0.62f;
    if (slug == "nds") return 0.90f;
    // Cartridge / NA retail boxes tend to be portrait.
    if (slug == "snes" || slug == "n64" || slug == "genesis" || slug == "md" ||
        slug == "megadrive")
        return 0.72f;
    return 0.75f;
}

// Fit image into max box without cropping or stretching (letterbox unused space).
ImVec2 contain_size(float src_w, float src_h, float max_w, float max_h) {
    if (src_w <= 0.f || src_h <= 0.f) return ImVec2(max_w, max_h);
    const float scale = std::min(max_w / src_w, max_h / src_h);
    return ImVec2(src_w * scale, src_h * scale);
}

void draw_ellipsized_centered(const char* text, float max_w, const ImVec4& col) {
    if (!text || !text[0] || max_w <= 4.f) return;
    std::string shown = text;
    ImVec2 sz = ImGui::CalcTextSize(shown.c_str());
    if (sz.x > max_w) {
        const char* ell = "...";
        while (shown.size() > 1 &&
               ImGui::CalcTextSize((shown + ell).c_str()).x > max_w)
            shown.pop_back();
        shown += ell;
        sz = ImGui::CalcTextSize(shown.c_str());
    }
    const float x = ImGui::GetCursorScreenPos().x;
    const float y = ImGui::GetCursorScreenPos().y;
    ImGui::SetCursorScreenPos(ImVec2(x + std::max(0.f, (max_w - sz.x) * 0.5f), y));
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextUnformatted(shown.c_str());
    ImGui::PopStyleColor();
}

// Slightly smaller title under cover art: up to two centered lines, then ellipsis.
// Returns pixel height used (always reserves room for two lines when drawing).
float draw_wrapped_title_centered(const char* text, float max_w, const ImVec4& col,
                                  float font_scale = 0.84f) {
    ImGui::SetWindowFontScale(font_scale);
    const float line_h = ImGui::GetTextLineHeight();
    const float block_h = line_h * 2.f;
    if (!text || !text[0] || max_w <= 4.f) {
        ImGui::SetWindowFontScale(1.f);
        return block_h;
    }

    ImFont* font = ImGui::GetFont();
    const float font_size = ImGui::GetFontSize();
    const float scale = (font && font->FontSize > 0.f) ? (font_size / font->FontSize) : 1.f;
    const char* end = text + std::strlen(text);
    const char* mid =
        font ? font->CalcWordWrapPositionA(scale, text, end, max_w) : end;

    std::string l1(text, mid);
    while (!l1.empty() && (l1.back() == ' ' || l1.back() == '\t')) l1.pop_back();

    std::string l2;
    if (mid < end) {
        while (mid < end && (*mid == ' ' || *mid == '\t')) ++mid;
        l2.assign(mid, end);
        if (ImGui::CalcTextSize(l2.c_str()).x > max_w) {
            const char* ell = "...";
            while (l2.size() > 1 && ImGui::CalcTextSize((l2 + ell).c_str()).x > max_w)
                l2.pop_back();
            l2 += ell;
        }
    }

    const ImVec2 base = ImGui::GetCursorScreenPos();
    // Vertically center one-line titles inside the reserved two-line block.
    const float used_h = l2.empty() ? line_h : (line_h * 2.f);
    const float y0 = base.y + std::max(0.f, (block_h - used_h) * 0.5f);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    auto draw_line = [&](const std::string& s, float y) {
        if (s.empty()) return;
        const ImVec2 sz = ImGui::CalcTextSize(s.c_str());
        ImGui::SetCursorScreenPos(ImVec2(base.x + std::max(0.f, (max_w - sz.x) * 0.5f), y));
        ImGui::TextUnformatted(s.c_str());
    };
    draw_line(l1, y0);
    if (!l2.empty()) draw_line(l2, y0 + line_h);
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(1.f);
    return block_h;
}

// Portrait/platform grid tile: art on top (aspect preserved), labels below.
// Content is clipped inside the frame; colored border is drawn last on top.
// Returns total tile height used.
void draw_art_dim(ImDrawList* dl, const ImVec2& art0, const ImVec2& art1, float radius) {
    dl->AddRectFilled(art0, art1, IM_COL32(8, 10, 18, 155), radius, ImDrawFlags_RoundCornersTop);
}

void draw_busy_spinner(ImDrawList* dl, const ImVec2& art0, const ImVec2& art1, const Theme& th) {
    const ImVec2 c((art0.x + art1.x) * 0.5f, (art0.y + art1.y) * 0.5f);
    const float rad = std::min(art1.x - art0.x, art1.y - art0.y) * 0.16f;
    const float t = static_cast<float>(ImGui::GetTime()) * 4.8f;
    constexpr int kSeg = 11;
    for (int i = 0; i < kSeg; ++i) {
        const float a0 = t + (static_cast<float>(i) / static_cast<float>(kSeg)) * 6.2831853f;
        const float a1 = a0 + 0.5f;
        ImVec4 col = th.accent;
        col.w = 0.22f + 0.78f * (static_cast<float>(i + 1) / static_cast<float>(kSeg));
        dl->PathClear();
        dl->PathArcTo(c, rad, a0, a1, 10);
        dl->PathStroke(ImGui::ColorConvertFloat4ToU32(col), 0, 3.0f);
    }
}

void draw_queued_overlay(ImDrawList* dl, const ImVec2& art0, const ImVec2& art1, const Theme& th) {
    // Soft “paused download” disc — waiting in the Install/Update backlog.
    const ImVec2 c((art0.x + art1.x) * 0.5f, (art0.y + art1.y) * 0.5f);
    const float s = std::min(art1.x - art0.x, art1.y - art0.y);
    const float rad = s * 0.20f;
    dl->AddCircleFilled(c, rad, IM_COL32(12, 16, 28, 230), 36);
    dl->AddCircle(c, rad, ImGui::ColorConvertFloat4ToU32(th.focus), 36, 2.2f);
    const ImU32 ink = ImGui::ColorConvertFloat4ToU32(th.focus);
    // Pause bars.
    const float bw = rad * 0.20f;
    const float bh = rad * 0.52f;
    const float gap = rad * 0.16f;
    dl->AddRectFilled(ImVec2(c.x - gap - bw, c.y - bh * 0.55f),
                      ImVec2(c.x - gap, c.y + bh * 0.35f), ink, 2.f);
    dl->AddRectFilled(ImVec2(c.x + gap, c.y - bh * 0.55f),
                      ImVec2(c.x + gap + bw, c.y + bh * 0.35f), ink, 2.f);
    // Slim download tray under the pause — “download held”.
    dl->AddLine(ImVec2(c.x - rad * 0.42f, c.y + rad * 0.52f),
                ImVec2(c.x + rad * 0.42f, c.y + rad * 0.52f), ink, 2.0f);
}

void draw_rom_ready_overlay(ImDrawList* dl, const ImVec2& art0, const ImVec2& art1,
                            const Theme& th) {
    // Soft circle + check — verified local ROM ready to install.
    const ImVec2 c((art0.x + art1.x) * 0.5f, (art0.y + art1.y) * 0.5f);
    const float s = std::min(art1.x - art0.x, art1.y - art0.y);
    const float rad = s * 0.20f;
    dl->AddCircleFilled(c, rad, IM_COL32(12, 16, 28, 220), 36);
    dl->AddCircle(c, rad, ImGui::ColorConvertFloat4ToU32(th.focus), 36, 2.2f);
    const ImU32 ink = ImGui::ColorConvertFloat4ToU32(th.focus);
    const ImVec2 a(c.x - rad * 0.38f, c.y + rad * 0.02f);
    const ImVec2 b(c.x - rad * 0.06f, c.y + rad * 0.36f);
    const ImVec2 d(c.x + rad * 0.46f, c.y - rad * 0.34f);
    dl->AddLine(a, b, ink, 2.6f);
    dl->AddLine(b, d, ink, 2.6f);
}

// ---- Card lift -------------------------------------------------------------
// A focused or hovered card grows a few percent over ~an eighth of a second.
// The grid slot never changes size, so neighbours stay put; only the paint and
// the focus ring expand around the slot's centre.
constexpr float kTileGrow = 0.06f;   // fraction of the card's size at full lift
constexpr float kTileRise = 0.11f;   // seconds, rest → lifted
constexpr float kTileFall = 0.15f;   // seconds, lifted → rest

struct TilePop {
    float t = 0.f;        // 0 = resting, 1 = fully lifted
    bool active = false;  // focus/hover as of the frame that last drew this card
    int frame = -1;
};
std::unordered_map<std::string, TilePop> g_tile_pop;

// Advance this card's lift and report the scale to paint it at. The driving
// focus/hover is only known *after* the card's button is submitted, so the
// state read here is the one tile_pop_end() stored last frame — a frame of lag
// no one can see in a 110 ms ramp.
float tile_pop_begin(const std::string& key) {
    auto it = g_tile_pop.find(key);
    if (it == g_tile_pop.end()) return 1.f;  // first sight: rest, created by _end
    TilePop& e = it->second;
    const int frame = ImGui::GetFrameCount();
    // Off-screen since before last frame (another page was in front): a card
    // must come back resting, not still lifted from whenever it left.
    if (e.frame < frame - 1) {
        e.t = 0.f;
        e.active = false;
    }
    const float dt = ImGui::GetIO().DeltaTime > 0.f ? ImGui::GetIO().DeltaTime : 0.f;
    e.t = e.active ? std::min(1.f, e.t + dt / kTileRise)
                   : std::max(0.f, e.t - dt / kTileFall);
    e.frame = frame;
    const float ease = e.t * e.t * (3.f - 2.f * e.t);  // smoothstep
    return 1.f + kTileGrow * ease;
}

void tile_pop_end(const std::string& key, bool active) {
    const int frame = ImGui::GetFrameCount();
    TilePop& e = g_tile_pop[key];
    e.active = active;
    e.frame = frame;
    // The working set is whatever grid is on screen; drop the rest rather than
    // letting a big library leave an entry per title behind forever.
    if (g_tile_pop.size() > 1024) {
        for (auto it = g_tile_pop.begin(); it != g_tile_pop.end();)
            it = (it->second.frame < frame - 4) ? g_tile_pop.erase(it) : std::next(it);
    }
}

// The rectangle a card actually paints into once `pop` has lifted it: the slot
// grown about its own centre.
void tile_pop_rect(const ImVec2& tile_min, float tile_w, float tile_h, float pop,
                   ImVec2* out_min, ImVec2* out_max) {
    const float w = tile_w * pop;
    const float h = tile_h * pop;
    out_min->x = tile_min.x - (w - tile_w) * 0.5f;
    out_min->y = tile_min.y - (h - tile_h) * 0.5f;
    out_max->x = out_min->x + w;
    out_max->y = out_min->y + h;
}

float draw_grid_tile(const ImVec2& tile_min, float tile_w, bool selected, const Theme& th,
                     const BoxartTexture* tex, float art_aspect_wh, const char* title,
                     const char* subtitle, const ImVec4* badge_col, bool busy_spinner = false,
                     bool dim_art = false, bool update_overlay = false,
                     TileStatusIcon status_icon = TileStatusIcon::None,
                     bool queued_overlay = false, bool rom_ready_overlay = false,
                     float pop = 1.f) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    constexpr float kArtPad = 8.f;
    constexpr float kLabelGap = 6.f;
    constexpr float kFrameInset = 2.f; // keep art/badge inside the border stroke
    constexpr float kTitleScale = 0.84f;
    ImGui::SetWindowFontScale(kTitleScale);
    const float title_line_h = ImGui::GetTextLineHeight();
    ImGui::SetWindowFontScale(1.f);
    const float line_h = ImGui::GetTextLineHeight();
    // Always reserve two title lines so long names wrap instead of ellipsizing early.
    const float title_block_h = title_line_h * 2.f + 2.f;
    const float label_h =
        title_block_h + (subtitle && subtitle[0] ? line_h + 2.f : 0.f) + 8.f;

    // Art frame height follows platform/boxart aspect (width fixed by grid column).
    // `tile_h` is the resting height — what the grid lays out with. Painting
    // happens inside the lifted rect, which grows about the slot's centre; the
    // label keeps its type size, so only the art absorbs the extra height.
    const float rest_art_h = tile_w / std::max(0.35f, art_aspect_wh);
    const float tile_h = rest_art_h + kLabelGap + label_h;
    ImVec2 box_min, tile_max;
    tile_pop_rect(tile_min, tile_w, tile_h, pop, &box_min, &tile_max);
    const float art_box_w = tile_max.x - box_min.x;
    const float art_box_h = std::max(8.f, (tile_max.y - box_min.y) - kLabelGap - label_h);

    const ImU32 bg = ImGui::ColorConvertFloat4ToU32(selected ? th.panel_hovered : th.panel);
    dl->AddRectFilled(box_min, tile_max, bg, th.radius_sm);

    // Clip all inner content so it cannot paint over the frame edge.
    dl->PushClipRect(ImVec2(box_min.x + kFrameInset, box_min.y + kFrameInset),
                     ImVec2(tile_max.x - kFrameInset, tile_max.y - kFrameInset), true);

    const ImVec2 art0(box_min.x, box_min.y);
    const ImVec2 art1(box_min.x + art_box_w, box_min.y + art_box_h);
    dl->AddRectFilled(art0, art1, ImGui::ColorConvertFloat4ToU32(th.control), th.radius_sm,
                      ImDrawFlags_RoundCornersTop);

    if (tex && tex->gl_id && tex->width > 0 && tex->height > 0) {
        const ImVec2 fit =
            contain_size(static_cast<float>(tex->width), static_cast<float>(tex->height),
                         art_box_w - kArtPad * 2.f, art_box_h - kArtPad * 2.f);
        const float ix = art0.x + (art_box_w - fit.x) * 0.5f;
        const float iy = art0.y + (art_box_h - fit.y) * 0.5f;
        dl->AddImage((ImTextureID)(intptr_t)tex->gl_id, ImVec2(ix, iy),
                     ImVec2(ix + fit.x, iy + fit.y));
    }

    if (dim_art || busy_spinner || queued_overlay || rom_ready_overlay)
        draw_art_dim(dl, art0, art1, th.radius_sm);
    if (busy_spinner) draw_busy_spinner(dl, art0, art1, th);

    // Queued Install/Update: pause-download disc (wins over update / ROM ready).
    if (queued_overlay && !busy_spinner) {
        draw_queued_overlay(dl, art0, art1, th);
    } else if (update_overlay && !busy_spinner) {
        // Update-available: centered soft disc + up arrow over dimmed cover.
        const ImVec2 c((art0.x + art1.x) * 0.5f, (art0.y + art1.y) * 0.5f);
        const float s = std::min(art1.x - art0.x, art1.y - art0.y);
        const float rad = s * 0.20f;
        dl->AddCircleFilled(c, rad, IM_COL32(12, 16, 28, 220), 36);
        dl->AddCircle(c, rad, ImGui::ColorConvertFloat4ToU32(th.good), 36, 2.2f);
        const ImU32 arrow = ImGui::ColorConvertFloat4ToU32(th.good);
        const float h = rad * 0.58f;
        const float w = rad * 0.48f;
        const ImVec2 tip(c.x, c.y - h * 0.72f);
        const ImVec2 bl(c.x - w, c.y + h * 0.08f);
        const ImVec2 br(c.x + w, c.y + h * 0.08f);
        dl->AddTriangleFilled(tip, bl, br, arrow);
        const float stem_w = w * 0.42f;
        dl->AddRectFilled(ImVec2(c.x - stem_w * 0.5f, c.y - h * 0.08f),
                          ImVec2(c.x + stem_w * 0.5f, c.y + h * 0.72f), arrow, 2.f);
    } else if (rom_ready_overlay && !busy_spinner) {
        draw_rom_ready_overlay(dl, art0, art1, th);
    }

    if (badge_col) {
        // Slightly larger when carrying a glyph so the mark stays legible.
        const float r = (status_icon != TileStatusIcon::None) ? 10.f : 7.f;
        const ImVec2 c(art1.x - (12.f + (r - 7.f)), art0.y + (12.f + (r - 7.f)));
        dl->AddCircleFilled(c, r, ImGui::ColorConvertFloat4ToU32(*badge_col), 20);
        dl->AddCircle(c, r, ImGui::ColorConvertFloat4ToU32(th.background), 20, 1.5f);
        if (status_icon != TileStatusIcon::None)
            draw_status_badge_glyph(dl, c, r, status_icon, status_glyph_ink(*badge_col, th));
    }

    ImGui::SetCursorScreenPos(ImVec2(box_min.x + 4.f, box_min.y + art_box_h + kLabelGap));
    draw_wrapped_title_centered(title, art_box_w - 8.f, th.text, kTitleScale);
    if (subtitle && subtitle[0]) {
        ImGui::SetCursorScreenPos(
            ImVec2(box_min.x + 4.f, box_min.y + art_box_h + kLabelGap + title_block_h));
        draw_ellipsized_centered(subtitle, art_box_w - 8.f, th.text_muted);
    }

    dl->PopClipRect();

    // Frame stroke last so selection/border always sits above clipped content.
    const float border_t = selected ? 2.5f : 1.5f;
    dl->AddRect(box_min, tile_max,
                ImGui::ColorConvertFloat4ToU32(selected ? th.accent : th.border), th.radius_sm,
                0, border_t);
    return tile_h;
}

void select_first_visible_title(HubModel& hub) {
    hub.selected = 0;
    for (int i = 0; i < static_cast<int>(hub.rows.size()); ++i) {
        const TitleRow& cand = hub.rows[static_cast<size_t>(i)];
        if (!title_passes_library_filter(cand, hub)) continue;
        if (hub.library_platform.empty() || cand.platform == hub.library_platform) {
            hub.selected = i;
            break;
        }
    }
}

void enter_platform_titles(HubModel& hub, const char* platform_id) {
    hub.grid_focus_pending = true;
    if (!platform_id || !platform_id[0]) return;
    hub.library_nav = retcomm::hub::LibraryNav::Titles;
    hub.library_platform = platform_id;
    bool ok = hub.selected >= 0 && hub.selected < static_cast<int>(hub.rows.size());
    if (ok) {
        const TitleRow& sel = hub.rows[static_cast<size_t>(hub.selected)];
        if (!title_passes_library_filter(sel, hub)) ok = false;
        if (ok && sel.platform != hub.library_platform) ok = false;
    }
    if (!ok) select_first_visible_title(hub);
}

// A card press opens that title's own page; the grid no longer shares the
// window with a detail column, so selecting and opening are one gesture.
void open_title_page(HubModel& hub, int index) {
    hub.selected = index;
    hub.library_nav = retcomm::hub::LibraryNav::Detail;
    hub.detail_scroll_top = true;
    hub.detail_focus_pending = true;
    // Steam may have been edited from Steam itself since the last look.
    hub.steam_state_valid = false;
}

// The band at the top of a body page: page name on the left, the platform's
// Configure button and Back on the right.
//
// One function, not one per page: the grid and the title page sit either side
// of a single press, so any difference in band height or type size shows up as
// the header jumping. They were two copies of the same block, and the title
// page's copy had already lost the Configure button.
//
// `config_platform` empty → no Configure button. Back is not here: it lives in
// the top bar beside Check for Updates, where the eye already goes for the
// window's own controls.
enum class PageHeaderAction { None, Configure };

PageHeaderAction draw_page_header(const Theme& th, const char* header,
                                  const std::string& config_platform) {
    PageHeaderAction action = PageHeaderAction::None;

    constexpr float kHeaderScale = 1.45f;
    constexpr float kBtnPadX = 14.f;
    constexpr float kBtnPadY = 6.f;
    // Height of a padded button in this band, measured off a line of text.
    const float btn_h = ImGui::GetTextLineHeight() + kBtnPadY * 2.f;

    ImGui::SetWindowFontScale(kHeaderScale);
    const float title_h = ImGui::GetTextLineHeight();
    ImGui::SetWindowFontScale(1.f);
    // Same band on every page — tall enough for the padded controls.
    const float row_h = std::max(title_h, btn_h);

    const ImVec2 row0 = ImGui::GetCursorScreenPos();
    const float content_right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, row_h));

    const bool core_cfg = !config_platform.empty() && core_settings_platform(config_platform);
    const bool show_configure =
        !config_platform.empty() &&
        (retcomm::platform_has_config_section(config_platform) || core_cfg);
#if defined(RETCOMM_HUB_HAVE_PLAY)
    const char* cfg_label =
        !show_configure ? ""
        : core_cfg      ? core_settings_button_label(config_platform)
                        : retcomm::platform_config_button_label(config_platform);
#else
    const char* cfg_label =
        show_configure ? retcomm::platform_config_button_label(config_platform) : "";
#endif
    const float cfg_w =
        show_configure ? ImGui::CalcTextSize(cfg_label).x + kBtnPadX * 2.f : 0.f;

    // Clip the name to whatever Configure leaves: at this type size a long
    // platform name would otherwise run under it on a narrow window.
    ImGui::SetWindowFontScale(kHeaderScale);
    const ImVec2 title_sz = ImGui::CalcTextSize(header);
    const float name_right = content_right - cfg_w - 12.f;
    ImGui::SetCursorScreenPos(ImVec2(row0.x, row0.y + (row_h - title_sz.y) * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::PushClipRect(ImVec2(row0.x, row0.y),
                        ImVec2((std::max)(row0.x + 16.f, name_right), row0.y + row_h), true);
    ImGui::TextUnformatted(header);
    ImGui::PopClipRect();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(1.f);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kBtnPadX, kBtnPadY));
    if (show_configure) {
        const bool snes = retcomm::is_snes_platform(config_platform);
        ImGui::SetCursorScreenPos(
            ImVec2(content_right - cfg_w, row0.y + (row_h - btn_h) * 0.5f));
        if (accent_button(cfg_label, th, ImVec2(cfg_w, btn_h)))
            action = PageHeaderAction::Configure;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            if (core_cfg)
                ImGui::SetTooltip("Controllers and the core's options for every %s title.\n"
                                  "Read by each game when it starts.",
                                  platform_display_name(config_platform));
            else
                ImGui::SetTooltip(
                    "Global %s settings (Display, Audio, Input, Hotkeys).\n"
                    "Applied to titles on install, update, and launch unless excluded.",
                    snes ? "Super Nintendo" : "PlayStation");
        }
    }
    ImGui::PopStyleVar();

    ImGui::SetCursorScreenPos(ImVec2(row0.x, row0.y + row_h + 4.f));
    ImGui::Separator();
    return action;
}

void draw_library(HubModel& hub, BoxartCache& boxart, const Theme& th) {
    const bool job_busy = hub.job_running.load();
    const bool install_busy = job_busy && retcomm::hub::hub_job_is_install(hub.job);
    std::string busy_title_id;
    if (install_busy) busy_title_id = hub.job_title_id;
    ImGui::BeginChild("library", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      page_wheel_flags(hub));

    // Header: HOME on the platform picker; the platform's own name on its grid.
    {
        const bool on_titles = hub.library_nav == retcomm::hub::LibraryNav::Titles;
        const char* header = retcomm::hub::overlay::enabled() ? "LIBRARY" : "HOME";
        if (on_titles && !hub.library_platform.empty())
            header = platform_display_name(hub.library_platform);
        const std::string config_platform = on_titles ? hub.library_platform : std::string();
        switch (draw_page_header(th, header, config_platform)) {
            case PageHeaderAction::Configure:
#if defined(RETCOMM_HUB_HAVE_PLAY)
                if (core_settings_platform(hub.library_platform)) {
                    open_core_settings_for_library(hub, hub.library_platform, nullptr);
                    break;
                }
#endif
                if (retcomm::is_snes_platform(hub.library_platform)) hub.open_snes_settings();
                else hub.open_psx_settings();
                break;
            case PageHeaderAction::None:
                break;
        }
    }
    draw_library_search(hub);
    const bool searching = library_search_active(hub);

    std::lock_guard<std::mutex> lock(hub.mu);

    // Snapshot while mu is held — do not call is_title_queued() here (it locks mu
    // again and deadlocks on a non-recursive mutex when entering a title grid).
    std::unordered_set<std::string> queued_titles;
    for (const auto& q : hub.job_queue) {
        if (!q.title_id.empty() && retcomm::hub::hub_job_is_queueable(q.job))
            queued_titles.insert(q.title_id);
    }

    // Cards sit at their intended size and spend the leftover width on the gap
    // between them rather than stretching to fill the row — a page of covers
    // reads better with air around each one, and the lift needs somewhere to go.
    constexpr float kGapMin = 20.f;
    constexpr float kGapMax = 36.f;
    // Slack kept at the grid's edges so a lifted card in the first/last column
    // is not clipped by the child window.
    const float pop_pad = 10.f;
    const float avail_w = std::max(80.f, ImGui::GetContentRegionAvail().x - pop_pad * 2.f);

    // Wrapping grid: tile width capped at the preferred size, gap takes the rest.
    struct GridMetrics {
        float tile_w;
        float gap;
        int cols;
    };
    auto begin_grid = [&](float prefer_tile_w, int min_cols, int max_cols) -> GridMetrics {
        int cols =
            (std::max)(min_cols, static_cast<int>((avail_w + kGapMin) / (prefer_tile_w + kGapMin)));
        cols = (std::clamp)(cols, min_cols, max_cols);
        const float fcols = static_cast<float>(cols);
        float tile_w = (avail_w - kGapMin * (fcols - 1.f)) / fcols;
        float gap = kGapMin;
        if (tile_w > prefer_tile_w) {
            tile_w = prefer_tile_w;
            if (cols > 1)
                gap = (std::clamp)((avail_w - tile_w * fcols) / (fcols - 1.f), kGapMin, kGapMax);
        }
        return {(std::max)(72.f, tile_w), gap, cols};
    };

    if (hub.library_nav == retcomm::hub::LibraryNav::Platforms) {
        std::map<std::string, int> counts;
        for (const auto& r : hub.rows) {
            if (!title_passes_library_filter(r, hub)) continue;
            if (!r.platform.empty()) counts[r.platform]++;
        }
        std::vector<std::string> platforms;
        platforms.reserve(counts.size());
        for (const auto& [plat, _] : counts) platforms.push_back(plat);
        std::sort(platforms.begin(), platforms.end());

        struct PlatCard {
            std::string id;
            std::string title;
            std::string subtitle;
        };
        std::vector<PlatCard> cards;
        for (const auto& plat : platforms) {
            const int n = counts[plat];
            cards.push_back({plat, platform_display_name(plat),
                             std::to_string(n) + (n == 1 ? " title" : " titles")});
        }
        if (cards.empty() && searching) draw_search_no_matches(hub, th);
#if defined(__ANDROID__)
        // The library lists only what plays here (title_runs_on_host): until a
        // title bundle is installed, nothing.
        if (cards.empty() && !searching) {
            ImGui::Dummy(ImVec2(0, 24.f));
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            ImGui::TextWrapped(
                "No games for this device yet. Games run here through a core: install a "
                "title bundle from Settings, Add / scan files, Install title (.zip).");
            ImGui::PopStyleColor();
        }
#endif

        // Home tiles: portrait cards (~ES style), larger than the title grid
        // and centred on both axes so the page reads as a dashboard from a
        // couch, not a list hugging the top-left corner.
        const GridMetrics g = begin_grid(176.f, 1, 6);
        const float tile_w = g.tile_w;
        const float gap = g.gap;
        const int cols = g.cols;
        const int n = static_cast<int>(cards.size());
        const int rows = n > 0 ? (n + cols - 1) / cols : 0;
        const int used_cols = std::min(cols, std::max(n, 1));
        const float grid_w =
            static_cast<float>(used_cols) * tile_w + static_cast<float>(used_cols - 1) * gap;
        // Tile height comes out of draw_grid_tile; use last frame's measure to
        // centre vertically (one frame top-aligned on first draw is invisible).
        static float s_home_tile_h = 0.f;
        const float grid_h =
            rows > 0 ? static_cast<float>(rows) * s_home_tile_h + static_cast<float>(rows - 1) * gap
                     : 0.f;
        const float avail_h = ImGui::GetContentRegionAvail().y;
        const float start_x =
            ImGui::GetCursorPosX() + pop_pad + std::max(0.f, (avail_w - grid_w) * 0.5f);
        const float start_y = ImGui::GetCursorPosY() + std::max(0.f, (avail_h - grid_h) * 0.5f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 focus_col = ImGui::ColorConvertFloat4ToU32(th.focus);
        const ImU32 hover_col = ImGui::ColorConvertFloat4ToU32(th.accent);
        float row_h = 0.f;
        float y = start_y;

        for (int i = 0; i < n; ++i) {
            const auto& card = cards[static_cast<size_t>(i)];
            const int col = i % cols;
            if (i > 0 && col == 0) {
                y += row_h + gap;
                row_h = 0.f;
            }
            ImGui::PushID(card.id.c_str());
            ImGui::SetCursorPos(ImVec2(start_x + static_cast<float>(col) * (tile_w + gap), y));
            const ImVec2 tile_min = ImGui::GetCursorScreenPos();

            const std::string pop_key = "platform:" + card.id;
            const float pop = tile_pop_begin(pop_key);

            const fs::path icon = platform_icon_path(card.id);
            const BoxartTexture* tex =
                icon.empty() ? nullptr : boxart.get(std::string("platform:") + card.id, icon);
            // Controller icons are landscape; tile frame is portrait — contain, no stretch.
            constexpr float kPlatAspect = 0.78f;
            const float tile_h = draw_grid_tile(
                tile_min, tile_w, false, th, tex, kPlatAspect, card.title.c_str(),
                card.subtitle.c_str(), nullptr, false, false, false, TileStatusIcon::None, false,
                false, pop);

            ImGui::SetCursorScreenPos(tile_min);
            // First card is where the focus ring starts, so A on a pad goes
            // straight into the library. SetItemDefaultFocus only works on an
            // appearing window and the rows load after it appeared, so hand
            // the focus over explicitly: a tabbing request onto the next item,
            // and the cursor made visible because activation is gated on it.
            if (i == 0 && hub.home_focus_pending &&
                ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                hub.home_focus_pending = false;
                ImGui::SetKeyboardFocusHere();
                ImGui::SetNavCursorVisible(true);
            }
            // InvisibleButton opts out of nav unless told otherwise (1.90+);
            // without EnableNav a controller could never reach a card.
            if (retcomm::hub::overlay::nav_button("##plat", ImVec2(tile_w, tile_h),
                                       ImGuiButtonFlags_EnableNav))
                enter_platform_titles(hub, card.id.c_str());
            // InvisibleButton draws no nav cursor of its own; ring the card so
            // a controller always knows where it is. Hover gets a softer ring.
            // The ring follows the lifted rect, not the slot.
            const bool lifted = ImGui::IsItemFocused() || ImGui::IsItemHovered();
            tile_pop_end(pop_key, lifted);
            ImVec2 ring_min, ring_max;
            tile_pop_rect(tile_min, tile_w, tile_h, pop, &ring_min, &ring_max);
            if (ImGui::IsItemFocused())
                dl->AddRect(ring_min, ring_max, focus_col, th.radius_sm, 0, 3.f);
            else if (ImGui::IsItemHovered())
                dl->AddRect(ring_min, ring_max, hover_col, th.radius_sm, 0, 2.f);

            row_h = (std::max)(row_h, tile_h);
            s_home_tile_h = tile_h;
            ImGui::PopID();
        }
        ImGui::SetCursorPos(ImVec2(start_x, y + row_h + gap));
        ImGui::Dummy(ImVec2(0, 0));
    } else {
        // Title cover grid for one platform (no mixed "All" view).
        const std::string& plat_filter = hub.library_platform;
        const float filter_aspect = platform_boxart_aspect(plat_filter);
        const float prefer_w = (filter_aspect >= 0.95f) ? 208.f : 174.f;
        const GridMetrics g = begin_grid(prefer_w, 1, 7);
        const float tile_w = g.tile_w;
        const float gap = g.gap;
        const int cols = g.cols;

        // The ring is handed to the selected card, not to card zero: Back from a
        // title page has to return to the card it was opened from. Pin the
        // selection to something this grid actually draws first, or the hand-off
        // would never find its target and the ring would be left behind.
        {
            bool sel_drawn = false;
            int first_drawn = -1;
            for (int i = 0; i < static_cast<int>(hub.rows.size()); ++i) {
                const TitleRow& r = hub.rows[static_cast<size_t>(i)];
                if (r.platform != plat_filter) continue;
                if (!title_passes_library_filter(r, hub)) continue;
                if (first_drawn < 0) first_drawn = i;
                if (i == hub.selected) sel_drawn = true;
            }
            if (!sel_drawn) hub.selected = first_drawn >= 0 ? first_drawn : 0;
            // Its last title went (an uninstalled local recomp): back to Home,
            // where the platform no longer is. A search that matches nothing
            // here stays on the page and says so instead.
            if (first_drawn < 0 && searching) draw_search_no_matches(hub, th);
            else if (first_drawn < 0 && !plat_filter.empty()) go_home(hub);
        }

        // Centre the block of columns and leave the lift room at the top, the
        // same way Home does — a grid pinned to the left edge reads as a list.
        const float grid_w = static_cast<float>(cols) * tile_w + static_cast<float>(cols - 1) * gap;
        const float start_x =
            ImGui::GetCursorPosX() + pop_pad + std::max(0.f, (avail_w - grid_w) * 0.5f);
        int col = 0;
        float y = ImGui::GetCursorPosY() + pop_pad;
        float row_h = 0.f;

        for (int i = 0; i < static_cast<int>(hub.rows.size()); ++i) {
            const TitleRow& r = hub.rows[static_cast<size_t>(i)];
            if (r.platform != plat_filter) continue;
            if (!title_passes_library_filter(r, hub)) continue;

            const float aspect = filter_aspect;

            if (col >= cols) {
                col = 0;
                y += row_h + gap;
                row_h = 0.f;
            }

            ImGui::PushID(r.id.c_str());
            ImGui::SetCursorPos(ImVec2(start_x + static_cast<float>(col) * (tile_w + gap), y));
            const ImVec2 tile_min = ImGui::GetCursorScreenPos();
            const bool selected = (hub.selected == i);
            const bool title_busy = install_busy && r.id == busy_title_id;
            const bool title_queued = !title_busy && queued_titles.count(r.id) > 0;
            const bool needs_update = r.update_available;
            const bool rom_ready =
                r.has_rom && !r.installed && !r.install_dir_present && !needs_update;
            const bool dim_art = !r.installed || needs_update || title_queued;
            const BoxartTexture* tex =
                r.boxart_path.empty() ? nullptr : boxart.get(r.id, r.boxart_path);
            ImVec4 badge = chip_color(r, th);
            TileStatusIcon status = tile_status_icon(r);
            if (title_queued) {
                badge = th.focus;
                status = TileStatusIcon::Queued;
            }
            const float pop = tile_pop_begin(r.id);
            const float tile_h = draw_grid_tile(
                tile_min, tile_w, selected, th, tex, aspect, r.name.c_str(), nullptr, &badge,
                title_busy, dim_art, needs_update && !title_queued, status, title_queued,
                rom_ready && !title_queued, pop);

            ImGui::SetCursorScreenPos(tile_min);
            if (hub.grid_focus_pending && selected &&
                ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                hub.grid_focus_pending = false;
                ImGui::SetKeyboardFocusHere();
                ImGui::SetNavCursorVisible(true);
            }
            if (retcomm::hub::overlay::nav_button("##row", ImVec2(tile_w, tile_h),
                                       ImGuiButtonFlags_EnableNav))
                open_title_page(hub, i);
            tile_pop_end(r.id, ImGui::IsItemFocused() || ImGui::IsItemHovered());
            if (ImGui::IsItemFocused()) {
                ImVec2 ring_min, ring_max;
                tile_pop_rect(tile_min, tile_w, tile_h, pop, &ring_min, &ring_max);
                ImGui::GetWindowDrawList()->AddRect(
                    ring_min, ring_max, ImGui::ColorConvertFloat4ToU32(th.focus), th.radius_sm, 0,
                    3.f);
                // Keep the selection under the ring: Back from a title page
                // returns the ring to the card the page was opened from.
                if (hub.selected != i) {
                    hub.selected = i;
                    hub.detail_scroll_top = true;
                }
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip("%s\n%s · %s\n%s", r.name.c_str(),
                                  platform_display_name(r.platform), r.kind.c_str(),
                                  title_queued ? "QUEUED" : chip_label(r));
            }

            row_h = (std::max)(row_h, tile_h);
            ++col;
            ImGui::PopID();
        }
        ImGui::SetCursorPos(ImVec2(start_x, y + row_h + gap));
        ImGui::Dummy(ImVec2(0, 0));
    }
    // B (or Escape) on a title grid goes back to Home, unless something modal
    // or the drawer is in front and owns that key.
    if (hub.library_nav == retcomm::hub::LibraryNav::Titles && !hub.drawer_open &&
        !hub.log_overlay_open &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        !ImGui::IsAnyItemActive() && !g_search_field_busy &&
        (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
         ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        go_home(hub);
    ImGui::EndChild();
}

void center_modal_next() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
}

// Dismiss the topmost modal when the user clicks the dimmed backdrop (not the
// modal itself). Nested confirms stay sticky until they are topmost. Call just
// before EndPopup() inside BeginPopupModal. Skip first-run setup wizard.
void close_modal_on_outside_click() {
    if (!ImGui::IsMouseClicked(ImGuiMouseButton_Left)) return;
    if (ImGui::GetTopMostPopupModal() != ImGui::GetCurrentWindow()) return;
    const ImVec2 tl = ImGui::GetWindowPos();
    const ImVec2 br(tl.x + ImGui::GetWindowSize().x, tl.y + ImGui::GetWindowSize().y);
    const ImVec2 m = ImGui::GetIO().MousePos;
    if (m.x >= tl.x && m.y >= tl.y && m.x < br.x && m.y < br.y) return;
    ImGui::CloseCurrentPopup();
}

void draw_detail_save_controls(HubModel& hub, const TitleRow& row, const Theme& th, bool busy,
                               SDL_Window* window) {
    struct PickerState {
        std::string title_id;
        int slot = 0;   // 0 = cart/save file, 1 = memcard 1, 2 = memcard 2
        int sel = -2;   // -1 = Empty Card Slot (slot 2 only), >=0 = save index
        bool renaming = false;
        char rename_buf[256]{};
    };
    static PickerState ps;

    auto slot_button_label = [](const TitleRow& r, int index, bool is_card2) -> std::string {
        if (is_card2 && index < 0) return "Empty Card Slot";
        if (index >= 0 && index < static_cast<int>(r.save_labels.size()))
            return r.save_labels[static_cast<size_t>(index)];
        if (!r.save_labels.empty() && !is_card2) return r.save_labels.front();
        return "None";
    };

    auto open_picker = [&](int slot) {
        ps.title_id = row.id;
        ps.slot = slot;
        ps.renaming = false;
        ps.rename_buf[0] = '\0';
        if (slot == 2)
            ps.sel = row.preferred_save_card2_index;
        else if (row.preferred_save_index >= 0)
            ps.sel = row.preferred_save_index;
        else
            ps.sel = row.save_labels.empty() ? -2 : 0;
        ImGui::OpenPopup("###memcard_picker");
    };

    if (row.dual_memcard) {
        ImGui::TextColored(th.text_muted, "Memory card 1 & 2");
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(ImGui::GetStyle().ItemSpacing.x, 4.f));
        {
            const std::string lab =
                slot_button_label(row, row.preferred_save_index, false) + "##memcard1_btn";
            if (ImGui::Button(lab.c_str(), ImVec2(-1, 0))) open_picker(1);
        }
        {
            const std::string lab =
                slot_button_label(row, row.preferred_save_card2_index, true) + "##memcard2_btn";
            if (ImGui::Button(lab.c_str(), ImVec2(-1, 0))) open_picker(2);
        }
        ImGui::PopStyleVar();
    } else {
        ImGui::TextColored(th.text_muted, "Save file");
        const std::string lab =
            slot_button_label(row, row.preferred_save_index, false) + "##save_btn";
        if (ImGui::Button(lab.c_str(), ImVec2(-1, 0))) open_picker(0);
    }

    if (!ImGui::IsPopupOpen("###memcard_picker")) return;
    constexpr float kW = 560.f;
    constexpr float kH = 720.f;
    center_modal_next();
    ImGui::SetNextWindowSizeConstraints(ImVec2(kW, kH), ImVec2(kW, kH));
    ImGui::SetNextWindowSize(ImVec2(kW, kH), ImGuiCond_Appearing);

    const char* slot_title = "Save file";
    if (ps.slot == 1) slot_title = "Memory Card 1";
    else if (ps.slot == 2) slot_title = "Memory Card 2";
    char picker_title[96];
    std::snprintf(picker_title, sizeof(picker_title), "%s###memcard_picker", slot_title);
    if (!ImGui::BeginPopupModal(
            picker_title, nullptr,
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        return;

    const TitleRow* live = nullptr;
    for (const auto& r : hub.rows) {
        if (r.id == ps.title_id) {
            live = &r;
            break;
        }
    }
    if (!live) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    ImGui::TextWrapped("%s", live->name.c_str());
    ImGui::Separator();

    const bool allow_empty = (ps.slot == 2);
    // Negative height: fill remaining space after the footer (list scrolls; window does not).
    // Include ItemSpacing after every widget (Dummy / button rows / Close), plus a safety
    // margin — under-reserving clips Close under NoScrollbar.
    constexpr float kPadTop = 12.f;
    constexpr float kPadClose = 14.f;
    constexpr float kFooterSafety = 12.f;
    const float fh = ImGui::GetFrameHeight();
    const float sp = ImGui::GetStyle().ItemSpacing.y;
    const float footer =
        ps.renaming
            // Dummy + InputText + Confirm + Cancel + Dummy + Close (+ spacing each)
            ? (sp + kPadTop + sp + fh + sp + fh + sp + fh + sp + kPadClose + sp + fh +
               kFooterSafety)
            // Dummy + 2 action rows + Dummy + Close (+ spacing each)
            : (sp + kPadTop + sp + fh + sp + fh + sp + kPadClose + sp + fh + kFooterSafety);
    ImGui::BeginChild("##memcard_list", ImVec2(-FLT_MIN, -footer), ImGuiChildFlags_Borders);

    auto apply_selection = [&](int sel) {
        std::string err;
        bool ok = false;
        if (ps.slot == 2) {
            if (sel < 0)
                ok = hub.set_title_preferred_save_card2(ps.title_id, retcomm::kBlankMemcardId,
                                                        &err);
            else if (sel < static_cast<int>(live->save_ids.size()))
                ok = hub.set_title_preferred_save_card2(ps.title_id, live->save_ids[static_cast<size_t>(sel)],
                                                        &err);
        } else if (sel >= 0 && sel < static_cast<int>(live->save_ids.size())) {
            ok = hub.set_title_preferred_save(ps.title_id, live->save_ids[static_cast<size_t>(sel)],
                                              &err);
        }
        if (!ok && !err.empty()) hub.append_log("Could not save preference: " + err);
        return ok;
    };

    // Theme Header matches panel bg, so Selectable selection is invisible without a push.
    auto selectable_row = [&](const char* label, bool sel) -> bool {
        if (sel) {
            ImGui::PushStyleColor(ImGuiCol_Header, th.accent_button);
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, th.accent_button_hovered);
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, th.accent_button_active);
        }
        const bool clicked =
            ImGui::Selectable(label, sel, ImGuiSelectableFlags_AllowDoubleClick);
        if (sel) {
            ImGui::PopStyleColor(3);
            ImGui::SetItemDefaultFocus();
        }
        return clicked;
    };

    if (allow_empty) {
        const bool sel = (ps.sel == -1);
        if (selectable_row("Empty Card Slot", sel)) {
            ps.sel = -1;
            ps.renaming = false;
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                if (apply_selection(-1)) ImGui::CloseCurrentPopup();
            }
        }
    }

    for (size_t i = 0; i < live->save_labels.size(); ++i) {
        const bool sel = (ps.sel == static_cast<int>(i));
        const std::string item = live->save_labels[i] + "##mc" + std::to_string(i);
        if (selectable_row(item.c_str(), sel)) {
            ps.sel = static_cast<int>(i);
            ps.renaming = false;
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                if (apply_selection(ps.sel)) ImGui::CloseCurrentPopup();
            }
        }
    }
    if (live->save_labels.empty() && !allow_empty) {
        ImGui::TextColored(th.text_muted, "No save files yet.");
    }
    ImGui::EndChild();

    const bool has_file = ps.sel >= 0 && ps.sel < static_cast<int>(live->save_ids.size());
    const bool can_select = has_file || (allow_empty && ps.sel == -1);

    if (ps.renaming && has_file) {
        ImGui::Dummy(ImVec2(0, 12));
        ImGui::SetNextItemWidth(-1);
        hub_input_text("##rename_save", ps.rename_buf, sizeof(ps.rename_buf));
        if (ImGui::Button("Confirm rename", ImVec2(-1, 0))) {
            std::string err;
            const std::string id = live->save_ids[static_cast<size_t>(ps.sel)];
            if (hub.rename_title_save(ps.title_id, id, ps.rename_buf, &err)) {
                ps.renaming = false;
                // Re-resolve selection after refresh.
                for (const auto& r : hub.rows) {
                    if (r.id != ps.title_id) continue;
                    live = &r;
                    break;
                }
                if (live) {
                    const std::string want = std::string("saves/") + ps.rename_buf;
                    ps.sel = -2;
                    for (size_t i = 0; i < live->save_ids.size(); ++i) {
                        if (live->save_ids[i] == want ||
                            live->save_labels[i] == ps.rename_buf) {
                            ps.sel = static_cast<int>(i);
                            break;
                        }
                    }
                    if (ps.sel < 0) {
                        // Extension may have been added by rename.
                        const std::string base = ps.rename_buf;
                        for (size_t i = 0; i < live->save_labels.size(); ++i) {
                            if (live->save_labels[i].rfind(base, 0) == 0) {
                                ps.sel = static_cast<int>(i);
                                break;
                            }
                        }
                    }
                }
            } else {
                hub.append_log("Rename failed: " + err);
            }
        }
        if (ImGui::Button("Cancel rename", ImVec2(-1, 0))) ps.renaming = false;
    } else {
        ImGui::Dummy(ImVec2(0, 12));
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float third = (ImGui::GetContentRegionAvail().x - gap * 2.f) / 3.f;
        ImGui::BeginDisabled(!can_select);
        if (good_button("Select", th, ImVec2(third, 0))) {
            if (apply_selection(ps.sel)) ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0, gap);
        ImGui::BeginDisabled(!has_file);
        if (danger_button("Delete", th, ImVec2(third, 0))) {
            std::string err;
            const std::string id = live->save_ids[static_cast<size_t>(ps.sel)];
            if (hub.delete_title_save(ps.title_id, id, &err)) {
                ps.sel = allow_empty ? -1 : -2;
                ps.renaming = false;
            } else {
                hub.append_log("Delete failed: " + err);
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0, gap);
        ImGui::BeginDisabled(busy);
        if (ImGui::Button("Create", ImVec2(third, 0))) {
            std::string err;
            if (hub.create_title_save(ps.title_id, &err, ps.slot == 2)) {
                ps.renaming = false;
                for (const auto& r : hub.rows) {
                    if (r.id != ps.title_id) continue;
                    if (ps.slot == 2)
                        ps.sel = r.preferred_save_card2_index;
                    else
                        ps.sel = r.preferred_save_index;
                    break;
                }
            } else {
                hub.append_log("Create failed: " + err);
            }
        }
        ImGui::EndDisabled();

        bool file_busy = false;
        {
            std::lock_guard<std::mutex> lock(hub.file_pick_mu);
            file_busy = hub.file_pick_busy;
        }
        ImGui::BeginDisabled(!has_file);
        if (ImGui::Button("Rename", ImVec2(third, 0))) {
            const std::string& lab = live->save_labels[static_cast<size_t>(ps.sel)];
            std::snprintf(ps.rename_buf, sizeof(ps.rename_buf), "%s", lab.c_str());
            ps.renaming = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0, gap);
        ImGui::BeginDisabled(busy || file_busy || window == nullptr);
        if (ImGui::Button("Import Save File", ImVec2(third, 0))) {
            const auto exts = save_exts_for_platform(hub.catalog, live->platform);
            begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportSave, live->platform,
                            "Save files", exts, /*allow_many=*/false, ps.title_id);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0, gap);
        ImGui::BeginDisabled(busy || !live->romm_ready || !live->installed);
        if (romm_button("Sync with RomM", th, ImVec2(third, 0))) {
            hub.start_job(HubJob::SyncRommSaves, ps.title_id);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
    }

    ImGui::Dummy(ImVec2(0, 14));
    if (ImGui::Button("Close", ImVec2(-1, 0))) {
        ps.renaming = false;
        ImGui::CloseCurrentPopup();
    }
    close_modal_on_outside_click();
    ImGui::EndPopup();
}

// Per-title HD texture packs: install several, run one. Coverage comes from the
// coverage.json psxrecomp writes at exit, so it reflects what the last session
// actually drew — a pack can be fully installed and still show a low number
// simply because you have not reached those screens yet.
void draw_detail_texture_packs_popup(HubModel& hub, const TitleRow& row, const Theme& th,
                                     bool busy, SDL_Window* window) {
    if (!ImGui::IsPopupOpen("Texture Packs###detail_texture_packs")) return;
    constexpr float kW = 620.f;
    center_modal_next();
    ImGui::SetNextWindowSizeConstraints(ImVec2(kW, 0.f), ImVec2(kW, FLT_MAX));
    ImGui::SetNextWindowSize(ImVec2(kW, 0.f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Texture Packs###detail_texture_packs", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize))
        return;

    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + kW - 40.f);
    ImGui::TextWrapped("%s", row.name.c_str());
    ImGui::TextColored(th.text_muted,
                       "Beetle PSX HW format packs. One pack is active at a time.");
    ImGui::Separator();
    ImGui::BeginDisabled(busy);

    const auto& packs = hub.texpack_list;
    if (packs.empty()) {
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::TextColored(th.text_muted, "No texture packs installed for this title.");
        ImGui::Dummy(ImVec2(0, 6));
    } else if (ImGui::BeginTable("texpack_table", 5,
                                 ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                     ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Use", ImGuiTableColumnFlags_WidthFixed, 38.f);
        ImGui::TableSetupColumn("Pack", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Textures", ImGuiTableColumnFlags_WidthFixed, 74.f);
        ImGui::TableSetupColumn("Coverage", ImGuiTableColumnFlags_WidthFixed, 116.f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 74.f);
        ImGui::TableHeadersRow();

        for (const auto& p : packs) {
            ImGui::PushID(p.id.c_str());
            ImGui::TableNextRow();

            ImGui::TableSetColumnIndex(0);
            const bool active = (row.active_texture_pack == p.id);
            if (ImGui::RadioButton("##use", active))
                hub.set_texture_pack(row.id, active ? std::string{} : p.id);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                ImGui::SetTooltip(active ? "Click again to use native textures"
                                         : "Use this pack when the game launches");

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(p.name.c_str());
            if (!p.author.empty() || !p.version.empty()) {
                std::string sub = p.author;
                if (!p.version.empty()) sub += (sub.empty() ? "" : " · ") + p.version;
                ImGui::TextColored(th.text_muted, "%s", sub.c_str());
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !p.description.empty())
                ImGui::SetTooltip("%s", p.description.c_str());

            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%d", p.texture_count);

            ImGui::TableSetColumnIndex(3);
            if (p.has_coverage && p.coverage_entries > 0) {
                const int pct = (int)((100.0 * p.coverage_matched) / p.coverage_entries + 0.5);
                ImGui::Text("%d / %d (%d%%)", p.coverage_matched, p.coverage_entries, pct);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                    ImGui::SetTooltip(
                        "Textures this pack replaced during the last session (%llds of play).\n"
                        "Play further to raise it — unseen screens cannot count.",
                        (long long)p.coverage_seconds);
            } else {
                ImGui::TextColored(th.text_muted, "—");
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                    ImGui::SetTooltip("Play the game with this pack to measure coverage.");
            }

            ImGui::TableSetColumnIndex(4);
            if (danger_button("Remove", th, ImVec2(-1, 0)))
                ImGui::OpenPopup("Remove texture pack?");
            if (ImGui::BeginPopupModal("Remove texture pack?", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("Delete '%s' from disk?", p.name.c_str());
                ImGui::TextColored(th.text_muted, "The game's own textures are untouched.");
                ImGui::Separator();
                if (danger_button("Remove", th, ImVec2(140, 0))) {
                    hub.remove_texture_pack_now(row.id, p.id);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(140, 0))) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::Separator();
    if (accent_button("Install Pack…", th, ImVec2(180, 0))) {
        begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportTexturePack,
                        row.platform, "Texture pack (.zip)", {"zip"}, false, row.id);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("A .zip of <hash>-<hash>.png files, as dumped by\n"
                          "Beetle PSX HW or this game's own texture dumper.\n"
                          "A wrapping folder inside the zip is handled for you.");
    ImGui::SameLine();
    if (ImGui::Button("Open Folder", ImVec2(150, 0))) {
        const fs::path dir = retcomm::texture_packs_dir(hub.paths, row.id);
        std::error_code ec;
        fs::create_directories(dir, ec);
        std::string err;
        if (!retcomm::open_path_in_file_manager(dir, &err))
            hub.append_log("Open Folder failed: " + err);
    }

    if (!hub.texpack_status.empty()) {
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::TextWrapped("%s", hub.texpack_status.c_str());
    }

    ImGui::EndDisabled();
    ImGui::Separator();
    if (ImGui::Button("Close", ImVec2(-1, 0))) ImGui::CloseCurrentPopup();
    ImGui::PopTextWrapPos();
    ImGui::EndPopup();
}

// Left column of Manage Game Data: everything that acts on the install itself.
void draw_manage_install_column(HubModel& hub, const TitleRow& row, const Theme& th) {

    const bool can_open =
        row.installed || row.install_dir_present || row.has_preserved_state;
    if (can_open && ImGui::Button("Open Folder", ImVec2(-1, 0))) {
        fs::path open_dir;
        if (!row.install_root.empty())
            open_dir = retcomm::resolve_current_release_dir(row.install_root);
        if (open_dir.empty() && !row.binary_path.empty()) {
            fs::path walk = fs::path(row.binary_path).parent_path();
            while (!walk.empty() && walk.has_parent_path()) {
                if (walk.parent_path().filename() == "releases") {
                    open_dir = walk;
                    break;
                }
                const fs::path parent = walk.parent_path();
                if (parent == walk) break;
                walk = parent;
            }
            if (open_dir.empty()) open_dir = fs::path(row.binary_path).parent_path();
        }
        if (open_dir.empty()) open_dir = row.install_root;
        std::string err;
        if (!retcomm::open_path_in_file_manager(open_dir, &err))
            hub.append_log("Open Folder failed: " + err);
    }
    // A core title's folders are its project's, not an install to move.
    if (can_open && row.core_manifest.empty()) {
        const auto roots = retcomm::effective_install_roots(hub.cfg, hub.paths);
        const bool can_move = roots.size() > 1;
        ImGui::BeginDisabled(!can_move);
        if (ImGui::Button("Move Installation Dir", ImVec2(-1, 0))) {
            hub.begin_move_install(row.id);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal |
                                 ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (can_move) {
                ImGui::SetTooltip(
                    "Move this title's install folder (releases, build data, preserved "
                    "saves/config) to another configured install location.");
            } else {
                ImGui::SetTooltip(
                    "Add another install location in Library Settings to enable Move.");
            }
        }
    }

    if (retcomm::platform_has_config_section(row.platform)) {
        ImGui::Dummy(ImVec2(0, 6));
        bool exclude = retcomm::title_excludes_platform_config(hub.app_state, row.id);
        if (ImGui::Checkbox("Exclude from platform config", &exclude)) {
            std::string err;
            if (!hub.set_title_exclude_platform_config(row.id, exclude, &err)) {
                hub.append_log("Exclude toggle failed: " + err);
            } else {
                hub.app_state = retcomm::load_app_state(hub.paths.state_path);
            }
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "When checked, Retro will not overwrite this title's settings.toml / "
                "config.ini from global PlayStation Configure on install, update, or "
                "launch.\nExisting files are left as-is.");
        }
    }

    const bool can_uninstall =
        row.installed || row.install_dir_present || row.has_preserved_state;
    // Keep-saves uninstall left only apps/<title>/preserved/ — second action is a purge.
    const bool preserved_only =
        row.has_preserved_state && !row.installed && !row.install_dir_present;
    if (can_uninstall) {
        ImGui::Dummy(ImVec2(0, 6));
        if (preserved_only) {
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            ImGui::TextWrapped(
                "Game files are already removed. Preserved saves/config remain under "
                "preserved/ for the next install.");
            ImGui::PopStyleColor();
            ImGui::Dummy(ImVec2(0, 4));
            if (ImGui::Button("Remove Saves & Config", ImVec2(-1, 0))) {
                hub.start_job(HubJob::UninstallPurge, row.id);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "Deletes preserved/ (saves, settings, keybinds stashed from the last "
                    "uninstall).\n"
                    "Library ROMs and managed saves_root files are not deleted.");
            }
        } else {
            if (row.supports_local_build &&
                (row.installed || row.install_dir_present || row.install_method == "build")) {
                ImGui::BeginDisabled(!row.has_cmake_build_data);
                if (ImGui::Button("Delete Build Data", ImVec2(-1, 0))) {
                    hub.start_job(HubJob::DeleteBuildData, row.id);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal |
                                         ImGuiHoveredFlags_AllowWhenDisabled)) {
                    if (row.has_cmake_build_data) {
                        ImGui::SetTooltip(
                            "Deletes cmake build intermediates (src/*/build/) to free disk "
                            "space.\n"
                            "The next app update will need a full rebuild instead of an "
                            "incremental one.\n"
                            "Does not remove the installed game, saves, or ROM library.");
                    } else {
                        ImGui::SetTooltip("No cmake build data on disk.");
                    }
                }
                ImGui::Dummy(ImVec2(0, 4));
            }
            static bool keep_saves = true;
            static std::string keep_saves_for_id;
            if (keep_saves_for_id != row.id) {
                keep_saves_for_id = row.id;
                keep_saves = true;
            }
            const bool core_registration = !row.core_manifest.empty();
            if (core_registration) {
                ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
                ImGui::TextWrapped("Uninstall removes it from the library. Its files are not "
                                   "Retro's and stay where they are.");
                ImGui::PopStyleColor();
                ImGui::Dummy(ImVec2(0, 4));
            }
            if (ImGui::Button("Uninstall", ImVec2(-1, 0))) {
                hub.start_job(keep_saves ? HubJob::Uninstall : HubJob::UninstallPurge, row.id);
                ImGui::CloseCurrentPopup();
            }
            // Removing a registration touches no files, saves included.
            if (!core_registration) {
                ImGui::Dummy(ImVec2(0, 4));
                ImGui::Checkbox("Keep save data", &keep_saves);
            }
        }
    } else {
        ImGui::TextColored(th.text_muted, "No install folder or preserved data yet.");
    }
}

// Right column: the files behind the install — where its ROM comes from, what
// RomM can re-fetch, and the Steam entry that starts it.
void draw_manage_files_column(HubModel& hub, const TitleRow& row, const Theme& th) {

    // Add to Steam. A non-Steam shortcut is another way of pressing Play, so it
    // belongs with the rest of this install's management rather than beside the
    // button itself. The shortcut runs this launcher's CLI, not the game binary,
    // so disc, BIOS, save and memory cards resolve exactly as they do here — and
    // the CLI waits for the game, so Steam's session stays attached to it.
    if (row.installed) {
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::TextColored(th.text_muted, "Steam");
        if (!hub.steam_state_valid.load()) hub.refresh_steam_state();
        const std::string steam_name = hub.steam_shortcut_name(row);
        const bool in_steam = hub.steam_shortcut_ids.count(row.id) > 0;
        const bool steam_busy = hub.steam_busy.load();
        if (!hub.steam_found) {
            ImGui::TextColored(th.text_muted, "%s", hub.steam_hint.c_str());
        } else {
            // Steam keeps its shortcut list in memory and writes it back on exit,
            // so a write made while it runs is silently thrown away. Asked at the
            // moment of the press, not shown as standing text, because it is only
            // ever true or false right now.
            static bool steam_confirm_remove = false;
            ImGui::BeginDisabled(steam_busy);
            const char* add_label = steam_busy ? "Working…"
                                    : in_steam ? "Update Steam Entry"
                                               : "Add to Steam";
            if (good_button(add_label, th, ImVec2(-1, 0))) {
                if (retcomm::steam_is_running()) {
                    steam_confirm_remove = false;
                    ImGui::OpenPopup("Steam is running###steam_running");
                } else {
                    hub.begin_steam_shortcut(row.id, false);
                }
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "Creates a non-Steam shortcut called \"%s\" that starts this game "
                    "through Retro Launcher,\nand fills Steam's library grid, hero and "
                    "icon from this title's cover art.",
                    steam_name.c_str());
            }
            if (in_steam) {
                ImGui::BeginDisabled(steam_busy);
                if (ImGui::Button("Remove from Steam", ImVec2(-1, 0))) {
                    if (retcomm::steam_is_running()) {
                        steam_confirm_remove = true;
                        ImGui::OpenPopup("Steam is running###steam_running");
                    } else {
                        hub.begin_steam_shortcut(row.id, true);
                    }
                }
                ImGui::EndDisabled();
            }
            if (row.boxart_path.empty()) {
                ImGui::TextColored(th.text_muted,
                                   "No cover art for this title yet, so the Steam entry "
                                   "would have none either.");
            }

            if (ImGui::IsPopupOpen("Steam is running###steam_running")) {
                constexpr float kCW = 400.f;
                center_modal_next();
                ImGui::SetNextWindowSizeConstraints(ImVec2(kCW, 0.f), ImVec2(kCW, FLT_MAX));
                if (ImGui::BeginPopupModal("Steam is running###steam_running", nullptr,
                                           ImGuiWindowFlags_AlwaysAutoResize)) {
                    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + kCW - 40.f);
                    ImGui::TextWrapped(
                        "Steam holds its shortcut list in memory and writes the whole "
                        "file back when it exits, so anything written now is discarded "
                        "the moment you close Steam.");
                    ImGui::Dummy(ImVec2(0, 4));
                    ImGui::TextWrapped(
                        "Close Steam and try again to be sure, or continue and restart "
                        "Steam straight afterwards so it reloads the file.");
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0, 8));
                    const float half = (kCW - 40.f - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
                    if (ImGui::Button("Continue anyway", ImVec2(half, 0))) {
                        hub.begin_steam_shortcut(row.id, steam_confirm_remove);
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel", ImVec2(half, 0))) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
            }
        }
    }

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::TextColored(th.text_muted, "ROM / disc");
    if (row.has_rom)
        ImGui::TextWrapped("%s", row.rom_path.c_str());
    else if (row.has_romm) {
        ImGui::TextColored(th.accent, "Available on RomM");
        if (!row.romm_file_name.empty()) ImGui::TextWrapped("%s", row.romm_file_name.c_str());
    } else {
        ImGui::TextColored(th.warn, "No library match");
        if (!row.suggested_rom.empty()) {
            ImGui::TextColored(th.text_muted, "Looking for:");
            ImGui::TextWrapped("%s", row.suggested_rom.c_str());
        }
    }

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::TextColored(th.text_muted, "RomM");
    if (!row.romm_ready) {
        ImGui::TextColored(th.text_muted, "Not configured — Menu → RomM Sync Settings.");
    } else {
        if (row.has_rom_identity) {
            const char* rom_label = row.has_rom ? "Re-download ROM" : "Download ROM";
            if (romm_button(rom_label, th, ImVec2(-1, 0))) {
                hub.start_job(HubJob::FetchRommRom, row.id);
                ImGui::CloseCurrentPopup();
            }
        }
        if (row.needs_bios) {
            const char* bios_label = row.has_bios ? "Re-download BIOS" : "Download BIOS";
            if (romm_button(bios_label, th, ImVec2(-1, 0))) {
                hub.start_job(HubJob::FetchRommBios, row.id);
                ImGui::CloseCurrentPopup();
            }
        }
        if (!row.has_rom_identity && !row.needs_bios) {
            ImGui::TextColored(th.text_muted, "No RomM download actions for this title.");
        }
    }
}

void draw_detail_manage_game_popup(HubModel& hub, const TitleRow& row, const Theme& th, bool busy) {
    if (!ImGui::IsPopupOpen("Manage Game Data###detail_manage_game")) return;
    // Two columns: the single stack had grown to the height of the window.
    constexpr float kW = 840.f;
    center_modal_next();
    ImGui::SetNextWindowSizeConstraints(ImVec2(kW, 0.f), ImVec2(kW, FLT_MAX));
    ImGui::SetNextWindowSize(ImVec2(kW, 0.f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Manage Game Data###detail_manage_game", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize))
        return;

    // Wrap at the content edge rather than a fixed offset: inside a table cell
    // that edge is the column's, so the same push serves both columns.
    ImGui::PushTextWrapPos(0.f);
    ImGui::TextWrapped("%s", row.name.c_str());
    ImGui::Separator();
    ImGui::BeginDisabled(busy);

    // A table rather than two child windows: the row is as tall as its tallest
    // cell, so the columns stay aligned without either being given a height,
    // and the popup still auto-resizes to its content.
    if (ImGui::BeginTable("##manage_cols", 2,
                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextColored(th.text_muted, "Installation");
        draw_manage_install_column(hub, row, th);

        ImGui::TableSetColumnIndex(1);
        draw_manage_files_column(hub, row, th);
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 8));
    if (ImGui::Button("Close", ImVec2(-1, 0))) ImGui::CloseCurrentPopup();
    close_modal_on_outside_click();
    ImGui::EndPopup();
}

// `t` is the eased slide from tick_nav_drawer(), already advanced this frame.
void draw_nav_drawer(HubModel& hub, const Theme& th, float t) {
    if (hub.drawer_t <= 0.f) return;

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float w = nav_drawer_width();
    const ImVec2 vp_max(vp->WorkPos.x + vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y);

    // Panel.
    const float x = vp->WorkPos.x - w * (1.f - t);
    ImGui::SetNextWindowPos(ImVec2(x, vp->WorkPos.y));
    ImGui::SetNextWindowSize(ImVec2(w, vp->WorkSize.y));
    if (hub.drawer_focus_pending) ImGui::SetNextWindowFocus();
    ImGui::PushStyleColor(ImGuiCol_WindowBg, th.background2);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.f, 20.f));
    // Scrolls (wheel, touch drag) once its items outgrow the screen — a phone
    // in landscape is about 480 logical units tall. No scrollbar: it would sit
    // on the neon edge.
    ImGui::Begin("##nav_drawer", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();

        // Shade the page behind the panel. This is painted from the drawer's
        // own draw list — the panel is the front-most window, so it is the one
        // surface guaranteed to land on top of the page. A separate full-screen
        // scrim window used to do this and never worked: a window carrying
        // NoBringToFrontOnFocus sinks below ##hub in ImGui's display order no
        // matter when it is created, so its rect was painted over by the page
        // and its hit box never saw a click. The panel's own strip is left out
        // of the rect rather than drawn over.
        dl->PushClipRectFullScreen();
        dl->AddRectFilled(ImVec2(wp.x + ws.x, vp->WorkPos.y), vp_max,
                          IM_COL32(0, 0, 0, static_cast<int>(165.f * t)));
        dl->PopClipRect();

        // Neon edge, same gradient as the header underline.
        dl->AddRectFilledMultiColor(ImVec2(wp.x + ws.x - 3.f, wp.y), ImVec2(wp.x + ws.x, wp.y + ws.y),
                                    ImGui::ColorConvertFloat4ToU32(th.accent),
                                    ImGui::ColorConvertFloat4ToU32(th.accent),
                                    ImGui::ColorConvertFloat4ToU32(th.good),
                                    ImGui::ColorConvertFloat4ToU32(th.good));

        ImGui::PushStyleColor(ImGuiCol_Text, th.good);
        ImGui::TextUnformatted("Retro Launcher");
        ImGui::PopStyleColor();
        ImGui::SameLine(ws.x - 20.f - 32.f);
        // The close mark is drawn, not typed. As a text label the font's "X"
        // sits off-centre in a square frame (its glyph box is not the frame's)
        // and is too light a stroke at this size to read as a close control.
        {
            constexpr float kClose = 32.f;
            constexpr float kMarkPad = 9.f;    // equal inset on all four sides
            constexpr float kMarkThick = 2.6f;
            if (ImGui::Button("##drawer_close", ImVec2(kClose, kClose))) close_nav_drawer(hub);
            // Span the frame ImGui actually laid out, inset equally, so the
            // mark's box is the button's box minus the same padding on every
            // side — no centre arithmetic to drift.
            const ImVec2 bmin = ImGui::GetItemRectMin();
            const ImVec2 bmax = ImGui::GetItemRectMax();
            const float x0 = bmin.x + kMarkPad, x1 = bmax.x - kMarkPad;
            const float y0 = bmin.y + kMarkPad, y1 = bmax.y - kMarkPad;
            const ImU32 col = ImGui::ColorConvertFloat4ToU32(
                ImGui::IsItemHovered() || ImGui::IsItemFocused() ? th.text : th.text_muted);
            // PathStroke, not AddLine: AddLine adds (+0.5,+0.5) to both
            // endpoints to pixel-align hairlines, which shifted the whole mark
            // down and right inside the frame — the reason it read as
            // off-centre however the endpoints were computed.
            ImDrawList* mark = ImGui::GetWindowDrawList();
            mark->PathLineTo(ImVec2(x0, y0));
            mark->PathLineTo(ImVec2(x1, y1));
            mark->PathStroke(col, 0, kMarkThick);
            mark->PathLineTo(ImVec2(x0, y1));
            mark->PathLineTo(ImVec2(x1, y0));
            mark->PathStroke(col, 0, kMarkThick);
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextUnformatted("Menu");
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 10.f));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 10.f));

        // Tall targets: a thumb on a D-pad wants rows it cannot miss.
        const ImVec2 item_sz(-FLT_MIN, 56.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(18.f, 16.f));
        // Hand the ring to the first item, and make the cursor visible: a
        // mouse click on the hamburger hides it (ConfigNavCursorVisibleAuto),
        // and ImGui gates activation on it — so without this, A on a pad did
        // nothing on a drawer that had been opened by mouse.
        if (hub.drawer_focus_pending &&
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
            hub.drawer_focus_pending = false;
            ImGui::SetKeyboardFocusHere();
            ImGui::SetNavCursorVisible(true);
        }
        // Home first: the way back to the platform cards from anywhere,
        // including a settings page that has nothing else to back out to.
        if (accent_button("Home", th, item_sz)) {
            close_settings_pages(hub);
            go_home(hub);
            close_nav_drawer(hub);
        }
        ImGui::Dummy(ImVec2(0, 4.f));
        // Settings stay reachable during Build & Install / library jobs.
        if (ImGui::Button("Library Settings", item_sz)) {
            close_nav_drawer(hub);
            hub.open_settings();
        }
        ImGui::Dummy(ImVec2(0, 4.f));
        if (romm_button("RomM Sync Settings", th, item_sz)) {
            close_nav_drawer(hub);
            hub.open_romm_settings();
        }
        ImGui::Dummy(ImVec2(0, 4.f));
        if (ImGui::Button("Add/Scan Files", item_sz)) {
            close_nav_drawer(hub);
            hub.pending_open_library = true;
        }
        ImGui::Dummy(ImVec2(0, 4.f));
        if (ImGui::Button("Netplay", item_sz)) {
            close_nav_drawer(hub);
            close_settings_pages(hub);
            hub.show_netplay = true;
        }
        ImGui::PopStyleVar();

        // Version block pinned to the bottom (was the Menu modal's footer).
        std::vector<std::pair<std::string, bool>> lines;  // text, warn
        {
            const std::string ver = retcomm::retcomm_app_version();
            const retcomm::RetcommInstallInfo install = retcomm::retcomm_install_info();
            lines.emplace_back("Launcher " + ver, false);
            if (install.self_update_supported && !install.channel_id.empty())
                lines.emplace_back("Channel " + install.channel_id, false);
            std::string tc_line;
            bool tc_upd = false;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                tc_upd = hub.toolchain_update_available;
                tc_line = hub.toolchain_status;
                if (tc_line.empty() && !hub.toolchain_current_version.empty())
                    tc_line = "Toolchain " + hub.toolchain_current_version;
            }
            if (!tc_line.empty()) lines.emplace_back(tc_line, tc_upd);
            lines.emplace_back("Alt+Enter fullscreen", false);
            lines.emplace_back("` (tilde) console", false);
        }
        const float line_h = ImGui::GetTextLineHeightWithSpacing();
        const float block_h = line_h * static_cast<float>(lines.size());
        const float bottom_y = ws.y - 20.f - block_h;
        if (ImGui::GetCursorPosY() < bottom_y) ImGui::SetCursorPosY(bottom_y);
        ImGui::PushTextWrapPos(0.f);
        for (const auto& [text, warn] : lines) {
            ImGui::PushStyleColor(ImGuiCol_Text, warn ? th.warn : th.text_muted);
            ImGui::TextUnformatted(text.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    // Escape or B backs out, from wherever the focus is.
    if (hub.drawer_open && !hub.log_overlay_open &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        close_nav_drawer(hub);

    // So does a click anywhere off the panel. Tested against the panel's own
    // rect: the page behind is inert (BeginDisabled), so the click reaches
    // nothing, and there is no hit box to miss.
    if (hub.drawer_open && !hub.log_overlay_open &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
        ImGui::GetIO().MousePos.x > x + w)
        close_nav_drawer(hub);
}

// The platforms the catalog has titles for, sorted by display name: the systems
// the launcher supports, offered wherever a system is picked.
std::vector<std::string> catalog_platforms(const HubModel& hub) {
    std::vector<std::string> plats;
    std::unordered_set<std::string> seen;
    for (const auto& t : hub.catalog.titles) {
        if (t.platform.empty() || !seen.insert(t.platform).second) continue;
        plats.push_back(t.platform);
    }
    std::sort(plats.begin(), plats.end(), [](const std::string& a, const std::string& b) {
        return std::string(platform_display_name(a)) < std::string(platform_display_name(b));
    });
    return plats;
}

// Add/Scan Files, as a page rather than a modal: two cards side by side in the
// same frame the settings pages use, so importing a ROM and kicking off a scan
// are things you do *in* the hub instead of through a dialog stacked over it.
void draw_library_panel(HubModel& hub, const Theme& th, SDL_Window* window) {
    ImGui::BeginChild("library_panel", ImVec2(0, 0), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("ADD / SCAN FILES");
    ImGui::PopStyleColor();
    ImGui::TextWrapped(
        "Bring ROMs, save files, BIOS dumps and texture packs into your library, and "
        "re-scan the folders Retro watches. Imports are copied into the library roots "
        "set in Library Settings.");
    ImGui::Separator();

    const bool busy = hub.job_running.load();
    bool file_busy = false;
    {
        std::lock_guard<std::mutex> lock(hub.file_pick_mu);
        file_busy = hub.file_pick_busy;
    }

    const std::vector<std::string> plats = catalog_platforms(hub);
    if (!hub.library_import_platform.empty() &&
        std::find(plats.begin(), plats.end(), hub.library_import_platform) == plats.end())
        hub.library_import_platform.clear();
    if (!hub.scans_platform_filter.empty() &&
        std::find(plats.begin(), plats.end(), hub.scans_platform_filter) == plats.end())
        hub.scans_platform_filter.clear();

    // Two cards side by side, same frame the platform settings pages use. The
    // footer row is reserved first so neither card runs under Close.
    const float footer_h = ImGui::GetFrameHeight() + 24.f;
    const float gap = 12.f;
    const float card_w = std::max(280.f, (ImGui::GetContentRegionAvail().x - gap) * 0.5f);
    const float card_h = std::max(140.f, ImGui::GetContentRegionAvail().y - footer_h);

    ImGui::BeginChild("library_add", ImVec2(card_w, card_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "ADD FILES");
    ImGui::Separator();
    {
        const char* preview = hub.library_import_platform.empty()
                                  ? "Select a Platform"
                                  : platform_display_name(hub.library_import_platform);
        ImGui::BeginDisabled(file_busy || busy);
        if (ImGui::BeginCombo("##library_import_platform", preview)) {
            for (const auto& p : plats) {
                const bool sel = hub.library_import_platform == p;
                if (ImGui::Selectable(platform_display_name(p), sel))
                    hub.library_import_platform = p;
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        const bool plat_ok = !hub.library_import_platform.empty();
        ImGui::BeginDisabled(!plat_ok);
        if (ImGui::Button("Import ROM", ImVec2(-1, 0))) {
            const auto exts = rom_exts_for_platform(hub.catalog, hub.library_import_platform);
            begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportRom,
                            hub.library_import_platform, "ROM files", exts, /*allow_many=*/true);
        }
        if (ImGui::Button("Import save file", ImVec2(-1, 0))) {
            const auto exts = save_exts_for_platform(hub.catalog, hub.library_import_platform);
            begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportSave,
                            hub.library_import_platform, "Save files", exts, /*allow_many=*/false);
        }
        if (ImGui::Button("Import BIOS", ImVec2(-1, 0))) {
            const auto exts = bios_exts_for_platform(hub.library_import_platform);
            begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportBios,
                            hub.library_import_platform, "BIOS files", exts, /*allow_many=*/false);
        }
        ImGui::EndDisabled();
        // Not tied to the platform above: the bundle's title.json says which.
        if (ImGui::Button("Install title (.zip)", ImVec2(-1, 0))) {
            begin_file_pick(hub, window, retcomm::hub::FilePickKind::InstallTitle, std::string(),
                            "Title bundles", {"zip"}, /*allow_many=*/false);
        }
        ImGui::EndDisabled();
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Copies into your library / saves / BIOS folders, then scans new files for that "
            "platform. Multi-track discs: select the .cue and .bin tracks together. A title "
            "bundle (title.json with its core and game package) installs a game that runs "
            "through a core.");
        ImGui::PopStyleColor();
    }

    ImGui::EndChild();

    ImGui::SameLine(0.f, gap);
    ImGui::BeginChild("library_scan", ImVec2(0, card_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "SCAN");
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "For files you already placed in your folders, or to drop deleted entries.");
    ImGui::PopStyleColor();
    {
        const std::string& filt = hub.scans_platform_filter;
        const char* scope_preview = filt.empty() ? "All Platforms" : platform_display_name(filt);
        const bool any_scan_queued = hub.has_queued_scan();
        auto scan_active = [&](HubJob j) -> bool {
            return busy && hub.job == j && hub.job_platform_filter == filt;
        };
        auto scan_btn_label = [&](HubJob j, const char* idle, const char* active_lbl,
                                  const char* queue_lbl) -> const char* {
            if (scan_active(j)) return active_lbl;
            if (hub.is_job_queued(j, {}, filt)) return "Queued";
            // Another scan already waiting — keep idle label; button is disabled.
            if (any_scan_queued) return idle;
            if (busy) return queue_lbl;
            return idle;
        };

        ImGui::BeginDisabled(file_busy);
        if (ImGui::BeginCombo("##library_advanced_scope", scope_preview)) {
            if (ImGui::Selectable("All Platforms", hub.scans_platform_filter.empty()))
                hub.scans_platform_filter.clear();
            for (const auto& p : plats) {
                const bool sel = hub.scans_platform_filter == p;
                if (ImGui::Selectable(platform_display_name(p), sel))
                    hub.scans_platform_filter = p;
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();

        // One queued library scan max (any type) — avoid spamming the backlog.
        ImGui::BeginDisabled(file_busy || scan_active(HubJob::ScanRoms) || any_scan_queued);
        if (ImGui::Button(scan_btn_label(HubJob::ScanRoms, "Scan new files", "Scanning…",
                                         "Queue Scan new files"),
                          ImVec2(-1, 0))) {
            hub.pending_scan_missing_rom_id.clear();
            hub.start_job(HubJob::ScanRoms);
        }
        ImGui::EndDisabled();

        ImGui::BeginDisabled(file_busy || scan_active(HubJob::PurgeMissingFiles) ||
                             any_scan_queued);
        if (ImGui::Button(scan_btn_label(HubJob::PurgeMissingFiles, "Clean missing files",
                                         "Cleaning…", "Queue Clean missing files"),
                          ImVec2(-1, 0))) {
            hub.start_job(HubJob::PurgeMissingFiles);
        }
        ImGui::EndDisabled();

        // Always open the confirmation modal (including when queueing).
        ImGui::BeginDisabled(file_busy || scan_active(HubJob::FullScanRoms) || any_scan_queued);
        if (ImGui::Button(scan_btn_label(HubJob::FullScanRoms, "Full rebuild index…", "Scanning…",
                                         "Queue Full rebuild index…"),
                          ImVec2(-1, 0)))
            ImGui::OpenPopup("Full rebuild###confirm_full_rescan");
        ImGui::EndDisabled();
    }

    // Same ID scope as the OpenPopup above: a popup opened inside a child
    // window is keyed to that child, so beginning it outside never finds it.
    if (ImGui::BeginPopupModal("Full rebuild###confirm_full_rescan", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 360.f);
        if (hub.scans_platform_filter.empty()) {
            ImGui::TextWrapped(
                "Re-hash every ROM and BIOS candidate and rebuild the indexes from scratch. "
                "On a large collection this often takes many minutes and will keep the "
                "worker busy until it finishes.");
        } else {
            ImGui::TextWrapped(
                "Re-hash every ROM and BIOS candidate for %s and rebuild that platform's "
                "index from scratch. Other platforms are left alone. On a large collection "
                "this often takes many minutes.",
                platform_display_name(hub.scans_platform_filter));
        }
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 8));
        const bool full_busy = hub.job_running.load();
        const bool any_scan_queued = hub.has_queued_scan();
        const bool this_active = full_busy && hub.job == HubJob::FullScanRoms &&
                                 hub.job_platform_filter == hub.scans_platform_filter;
        const bool this_queued =
            hub.is_job_queued(HubJob::FullScanRoms, {}, hub.scans_platform_filter);
        const char* rebuild_lbl = this_active  ? "Scanning…"
                                  : this_queued ? "Queued"
                                  : full_busy   ? "Queue Rebuild"
                                                : "Rebuild";
        ImGui::BeginDisabled(this_active || this_queued || any_scan_queued);
        if (accent_button(rebuild_lbl, th, ImVec2(120, 0))) {
            hub.pending_scan_missing_rom_id.clear();
            hub.start_job(HubJob::FullScanRoms);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
        close_modal_on_outside_click();
        ImGui::EndPopup();
    }
    ImGui::EndChild();

    ImGui::Dummy(ImVec2(0, 12));
    if (ImGui::Button("Close", ImVec2(160, 0))) hub.show_library_panel = false;


    ImGui::EndChild();
}

fs::path find_hub_logo_path() {
    // Packaged icon location + source-tree assets/retcomm.png via walk.
    std::error_code ec;
    auto try_file = [&](const fs::path& p) -> fs::path {
        if (p.empty()) return {};
        if (fs::is_regular_file(p, ec)) return p;
        return {};
    };
    if (const char* assets = std::getenv("RETCOMM_ASSET_DIR"))
        if (auto h = try_file(fs::path(assets) / "retcomm.png"); !h.empty()) return h;
    if (const char* appdir = std::getenv("APPDIR")) {
        const fs::path ad(appdir);
        if (auto h = try_file(ad / "usr" / "share" / "icons" / "hicolor" / "512x512" / "apps" /
                             "retcomm.png");
            !h.empty())
            return h;
        if (auto h = try_file(ad / "usr" / "share" / "retcomm" / "retcomm.png"); !h.empty())
            return h;
    }
    if (const char* base = SDL_GetBasePath()) {
        fs::path walk(base);
        for (int i = 0; i < 6 && !walk.empty(); ++i) {
            if (auto h = try_file(walk / "assets" / "retcomm.png"); !h.empty()) return h;
            if (auto h = try_file(walk / "retcomm.png"); !h.empty()) return h;
            if (auto h = try_file(walk / "share" / "retcomm" / "retcomm.png"); !h.empty())
                return h;
            if (auto h = try_file(walk / "share" / "icons" / "hicolor" / "512x512" / "apps" /
                                  "retcomm.png");
                !h.empty())
                return h;
            walk = walk.parent_path();
        }
    }
    return {};
}

void draw_welcome_panel(BoxartCache& boxart, const Theme& th) {
    ImGui::BeginChild("detail", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float logo_max = std::min(220.f, std::min(avail.x - 24.f, avail.y * 0.45f));

    const fs::path logo = find_hub_logo_path();
    const BoxartTexture* tex =
        logo.empty() ? nullptr : boxart.get("hub:logo", logo);

    float block_h = ImGui::GetTextLineHeight() * 2.5f;
    float logo_w = 0.f, logo_h = 0.f;
    if (tex && tex->gl_id && tex->width > 0 && tex->height > 0) {
        const ImVec2 fit = contain_size(static_cast<float>(tex->width),
                                        static_cast<float>(tex->height), logo_max, logo_max);
        logo_w = fit.x;
        logo_h = fit.y;
        block_h += logo_h + 16.f;
    }

    const float start_y = ImGui::GetCursorPosY() + std::max(0.f, (avail.y - block_h) * 0.35f);
    ImGui::SetCursorPosY(start_y);

    if (tex && tex->gl_id && logo_w > 0.f) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (avail.x - logo_w) * 0.5f));
        ImGui::Image((ImTextureID)(intptr_t)tex->gl_id, ImVec2(logo_w, logo_h));
        ImGui::Dummy(ImVec2(0, 12.f));
    }

    const char* welcome = "Welcome to Retro";
    const ImVec2 tw = ImGui::CalcTextSize(welcome);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (avail.x - tw.x) * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Text, th.accent);
    ImGui::TextUnformatted(welcome);
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 6.f));
    const char* hint = "Choose a platform, then a title.";
    const ImVec2 hw = ImGui::CalcTextSize(hint);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (avail.x - hw.x) * 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted(hint);
    ImGui::PopStyleColor();
    ImGui::EndChild();
}

// Left column of a title page: what the title *is*. Nothing here is pressable —
// every control lives in the actions column, so a pad reaches them in one place.
void draw_title_info_panel(HubModel& hub, const TitleRow& row, BoxartCache& boxart,
                           const Theme& th) {
    ImGui::BeginChild("title_info", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      page_wheel_flags(hub));
    if (hub.detail_scroll_top) ImGui::SetScrollY(0.f);

    // Cover art, centred and given real size — this column exists to be looked at.
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const BoxartTexture* tex =
        row.boxart_path.empty() ? nullptr : boxart.get(row.id, row.boxart_path);
    if (tex && tex->gl_id && tex->width > 0 && tex->height > 0) {
        const ImVec2 fit = contain_size(static_cast<float>(tex->width),
                                        static_cast<float>(tex->height),
                                        std::min(avail_w, 380.f), 440.f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (avail_w - fit.x) * 0.5f));
        ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), fit);
        ImGui::Dummy(ImVec2(0, 14));
    }

    ImGui::SetWindowFontScale(1.3f);
    ImGui::TextWrapped("%s", row.name.c_str());
    ImGui::SetWindowFontScale(1.f);

    ImGui::TextColored(th.text_muted, "%s \xC2\xB7 %s", platform_display_name(row.platform),
                       row.kind.c_str());
    ImGui::TextColored(chip_color(row, th), "%s", chip_label(row));

    // App status: installed tag, a stalled install folder, or what a fresh
    // install would restore.
    ImGui::Dummy(ImVec2(0, 12));
    ImGui::TextColored(th.text_muted, "App");
    if (row.installed) {
        const std::string& shown_tag =
            !row.release_compare_tag.empty() ? row.release_compare_tag : row.installed_tag;
        ImGui::TextColored(th.good, "Installed %s%s",
                           shown_tag.empty() ? "" : shown_tag.c_str(),
                           row.runtime == "wine" ? " (Wine)" : "");
        if (row.update_available)
            ImGui::TextColored(th.warn, "Update available: %s", row.latest_tag.c_str());
    } else if (row.install_dir_present) {
        ImGui::TextColored(th.warn, "Install folder present — launch binary not found");
        if (!row.install_issue.empty()) ImGui::TextWrapped("%s", row.install_issue.c_str());
        if (!row.expected_binary.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            ImGui::TextWrapped(
                "Looking for executable \"%s\". Use Reinstall to clear the install folder "
                "and start over, or Manage Game Data → Open Folder to fix setup manually.",
                row.expected_binary.c_str());
            ImGui::PopStyleColor();
        }
    } else {
        ImGui::TextColored(th.text_muted, "Not installed");
        if (row.has_preserved_state) {
            ImGui::TextColored(th.focus, "Preserved saves/config ready");
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            ImGui::TextWrapped(
                "Previous uninstall kept user data under preserved/. The next install "
                "will restore it into the new release.");
            ImGui::PopStyleColor();
        }
    }

    ImGui::Dummy(ImVec2(0, 12));
    const char* author_label =
        (row.kind == "decomp") ? "Decomp Author" : "Recomp Author";
    ImGui::TextColored(th.text_muted, "%s", author_label);
    if (!row.author.empty())
        ImGui::Text("%s", row.author.c_str());
    else
        ImGui::TextColored(th.text_muted, "(unknown)");
    if (!row.author_notes.empty()) {
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::TextColored(th.text_muted, "Author's Notes");
        ImGui::TextWrapped("%s", row.author_notes.c_str());
    }

    if (!row.description.empty()) {
        ImGui::Dummy(ImVec2(0, 12));
        ImGui::TextColored(th.text_muted, "About");
        ImGui::TextWrapped("%s", row.description.c_str());
    }

    ImGui::EndChild();
}

// Where a game runs from, which is where its mods/ tree lives. For a build
// install that is the release dir; for an AppImage it is the data dir AppRun
// cds into, not the read-only payload.
fs::path title_game_dir(const HubModel& hub, const TitleRow& row) {
    if (!row.game_dir_override.empty()) return fs::path(row.game_dir_override);
    if (row.binary_path.empty()) return {};
    const fs::path bin(row.binary_path);
    if (bin.filename() == "AppRun" && !row.install_root.empty()) {
        if (const retcomm::Title* t = hub.catalog.find(row.id))
            return retcomm::appimage_data_dir(*t, fs::path(row.install_root));
    }
    return bin.parent_path();
}

// The game's mod packages, read straight from their manifests, laid out the way
// the engines' own mods window is: a grouped feature list on the left, the
// selected feature's detail and settings on the right. A player moving between
// the two should not have to relearn the screen.
//
// Toggling writes mods/state.toml; the engine still re-resolves at boot, so a
// selection it refuses (guard mismatch, conflicting features) fails there
// rather than being silently half-applied here.
struct ModsPageState {
    retcomm::ModScanResult scan;
    std::string title_id;
    std::string sel_package;      // which feature the right panel describes
    std::string sel_feature;
    char search[96]{};
    // Hand-offs between the two panels. ImGui's directional nav only accepts a
    // candidate lying in the pressed direction's quadrant, so a row near the
    // bottom of the list can never reach a setting near the top of the detail
    // column: nothing overlaps it horizontally. The panels therefore pass the
    // ring to each other explicitly.
    bool focus_detail = false;    // set by the list, consumed the same frame
    bool focus_list = false;      // set by the detail column, consumed next frame
    bool pending_rescan = false;  // a write landed; re-read once the panel is done
    bool detail = false;          // the overlay: one feature's page is open
    bool record_gameplay = true;
};

// Right / Left as a player produces them: d-pad, left stick, or the arrow keys
// when driving the same UI from a keyboard.
bool nav_right_pressed() {
    if (retcomm::hub::overlay::nav_moved()) return false; // the overlay already moved the ring
    return ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight, false) ||
           ImGui::IsKeyPressed(ImGuiKey_RightArrow, false);
}

bool nav_left_pressed() {
    if (retcomm::hub::overlay::nav_moved()) return false;
    return ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, false) ||
           ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft, false) ||
           ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false);
}

ModsPageState& mods_page_state() {
    static ModsPageState s;
    return s;
}

bool has_gameplay_diagnostics(const TitleRow& row) {
    return row.platform == "n64" && !row.id.empty() &&
           (row.kind == "core" || !row.core_manifest.empty());
}

void refresh_mods_page(HubModel& hub, const TitleRow& row) {
    ModsPageState& st = mods_page_state();
    st.scan = retcomm::scan_game_mods(title_game_dir(hub, row), fs::path(row.install_root),
                                      fs::path(row.mods_state_dir));
    st.title_id = row.id;
    if (has_gameplay_diagnostics(row))
        st.record_gameplay = retcomm::hub::load_gameplay_diagnostics(hub.paths.data_dir, row.id);
}

void set_gameplay_diagnostics(HubModel& hub, const TitleRow& row, bool enabled) {
    std::string error;
    if (retcomm::hub::save_gameplay_diagnostics(hub.paths.data_dir, row.id, enabled, &error))
        mods_page_state().record_gameplay = enabled;
    else
        hub.append_log("Gameplay diagnostics: " + error);
}

// Every (package, feature) pair, flattened and grouped the way the left panel
// shows them. Kept as indices so a rescan cannot leave dangling pointers.
struct ModRowRef {
    size_t pkg = 0;
    size_t feat = 0;              // npos for an all-or-nothing package
    static constexpr size_t kNoFeature = static_cast<size_t>(-1);
};

bool mod_row_matches(const retcomm::ModPackageInfo& p, const retcomm::ModFeatureInfo* f,
                     const std::string& needle) {
    if (needle.empty()) return true;
    auto has = [&](const std::string& hay) {
        return std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                           [](char a, char b) {
                               return std::tolower(static_cast<unsigned char>(a)) ==
                                      std::tolower(static_cast<unsigned char>(b));
                           }) != hay.end();
    };
    if (has(p.name) || has(p.id)) return true;
    if (f && (has(f->name) || has(f->id) || has(f->group))) return true;
    return false;
}

// The romhack base the Mods page is drawn for (Direct mode sets it before each
// draw; empty: the stock game). Each package shows where it stands on it.
std::optional<retcomm::InstalledRomhack> g_mods_page_base;

void draw_mods_page(HubModel& hub, const Theme& th) {
    ModsPageState& st = mods_page_state();

    TitleRow row;
    bool have_row = false;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        have_row = hub.selected >= 0 && hub.selected < static_cast<int>(hub.rows.size());
        if (have_row) row = hub.rows[static_cast<size_t>(hub.selected)];
    }
    if (!have_row) {
        hub.show_mods_page = false;
        return;
    }
    if (st.title_id != row.id) refresh_mods_page(hub, row);

    ImGui::BeginChild("mods_page", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("MODS");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::TextUnformatted(row.name.c_str());
    ImGui::TextColored(th.text_muted, "%s", st.scan.root.string().c_str());
    ImGui::Separator();
    if (has_gameplay_diagnostics(row)) {
        bool enabled = st.record_gameplay;
        if (ImGui::Checkbox("Gameplay diagnostics", &enabled))
            set_gameplay_diagnostics(hub, row, enabled);
        ImGui::TextWrapped("Record offline gameplay automatically. Find recordings in Replays.");
        ImGui::Separator();
    }

    auto set_all = [&](bool on) {
        std::string err;
        bool ok = true;
        for (const retcomm::ModPackageInfo& p : st.scan.packages) {
            if (!p.builtin)
                ok &= retcomm::set_scanned_mod_all(st.scan, title_game_dir(hub, row), p, on, &err);
        }
        if (!ok) hub.append_log("Mod toggle failed: " + err);
        refresh_mods_page(hub, row);
    };

    ImGui::BeginDisabled(st.scan.packages.empty());
    if (ImGui::Button("Enable all", ImVec2(120, 0))) set_all(true);
    ImGui::SameLine();
    if (ImGui::Button("Disable all", ImVec2(120, 0))) set_all(false);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Rescan", ImVec2(100, 0))) refresh_mods_page(hub, row);
    ImGui::SameLine();
    ImGui::BeginDisabled(!st.scan.root_exists);
    if (ImGui::Button("Open Folder", ImVec2(130, 0))) {
        std::string err;
        if (!retcomm::open_path_in_file_manager(st.scan.root, &err))
            hub.append_log("Open folder failed: " + err);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1.f);
    hub_input_text_hint("##mods_search", "Search features, groups, packages…", st.search,
                        sizeof(st.search));
    ImGui::Dummy(ImVec2(0, 6));

    const std::string needle = st.search;
    constexpr float kListMinW = 300.f;
    constexpr float kDetailMinW = 320.f;
    const float total_w = ImGui::GetContentRegionAvail().x;
    const float gap = 12.f;
    float list_w = std::clamp(total_w * 0.40f, kListMinW,
                              std::max(kListMinW, total_w - kDetailMinW - gap));

    // ---- left: features, grouped -------------------------------------------
    // NavFlattened, like every other page's panels: a non-flattened child is a
    // single nav item, so a pad lands on the border and the D-pad stops there
    // until A is pressed to step inside. Flattened, Down walks straight from the
    // toolbar into the rows and Right crosses into the detail panel.
    ImGui::BeginChild("mods_list", ImVec2(list_w, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      page_wheel_flags(hub));
    if (!st.scan.root_exists) {
        ImGui::TextWrapped("No mods folder yet. The engine creates mods/bundled at build time; "
                           "mods/installed is where packages are added.");
    } else if (st.scan.packages.empty()) {
        ImGui::TextColored(th.text_muted, "No mod packages installed for this title.");
    }
    if (st.scan.packages.empty() && st.scan.unstaged_manifests > 0) {
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextColored(th.warn,
                           "%d manifest(s) sit in this title's build tree but were never staged "
                           "into the release, so the game cannot load them either:",
                           st.scan.unstaged_manifests);
        for (const fs::path& u : st.scan.unstaged_roots)
            ImGui::TextColored(th.text_muted, "%s", u.string().c_str());
        ImGui::TextColored(th.text_muted, "Generate & Rebuild restages a build's own packages.");
        ImGui::PopTextWrapPos();
    }

    // Group headings in first-seen order, so a manifest's own ordering shows.
    std::vector<std::string> groups;
    for (const retcomm::ModPackageInfo& p : st.scan.packages) {
        if (p.has_features()) {
            for (const retcomm::ModFeatureInfo& f : p.features)
                if (std::find(groups.begin(), groups.end(), f.group) == groups.end())
                    groups.push_back(f.group);
        } else if (std::find(groups.begin(), groups.end(), "Packages") == groups.end()) {
            groups.push_back("Packages");
        }
    }
    std::sort(groups.begin(), groups.end());

    // Opening the page hands the ring to the first togglable row, the way the
    // grid hands it to the selected card. Only one row may claim it.
    bool focus_handed = false;

    for (const std::string& g : groups) {
        std::vector<ModRowRef> rows;
        for (size_t pi = 0; pi < st.scan.packages.size(); ++pi) {
            const retcomm::ModPackageInfo& p = st.scan.packages[pi];
            if (p.has_features()) {
                for (size_t fi = 0; fi < p.features.size(); ++fi) {
                    if (p.features[fi].group != g) continue;
                    if (!mod_row_matches(p, &p.features[fi], needle)) continue;
                    rows.push_back({pi, fi});
                }
            } else if (g == "Packages" && mod_row_matches(p, nullptr, needle)) {
                rows.push_back({pi, ModRowRef::kNoFeature});
            }
        }
        if (rows.empty()) continue;

        ImGui::PushID(g.c_str());
        if (ImGui::CollapsingHeader(g.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            for (const ModRowRef& r : rows) {
                const retcomm::ModPackageInfo& p = st.scan.packages[r.pkg];
                const bool is_feature = r.feat != ModRowRef::kNoFeature;
                const retcomm::ModFeatureInfo* f = is_feature ? &p.features[r.feat] : nullptr;
                const std::string fid = is_feature ? f->id : std::string();

                ImGui::PushID(static_cast<int>(r.pkg * 1000 + (is_feature ? r.feat : 999)));
                bool on = is_feature ? f->enabled : p.enabled;
                if (hub.mods_focus_pending && !focus_handed && !p.builtin &&
                    ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                    hub.mods_focus_pending = false;
                    focus_handed = true;
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                // A built-in provider's mods are the game's to switch; a
                // checkbox here would write state.toml, which it never reads.
                ImGui::BeginDisabled(p.builtin);
                if (ImGui::Checkbox("##en", &on) && !p.builtin) {
                    std::string err;
                    if (retcomm::set_scanned_mod_enabled(st.scan, title_game_dir(hub, row), p,
                                                         fid, on, &err))
                        refresh_mods_page(hub, row);
                    else
                        hub.append_log("Mod toggle failed: " + err);
                    ImGui::EndDisabled();
                    ImGui::PopID();
                    break;          // the vectors were just rebuilt under us
                }
                ImGui::EndDisabled();
                // The right panel follows the ring, the way the library grid's
                // detail follows the focused card: a pad walking the list should
                // not have to also press A to find out what a row does. Down/Up
                // land on the checkbox, Right steps onto the label, so both
                // items claim the row.
                const bool checkbox_focused = ImGui::IsItemFocused();
                ImGui::SameLine();
                // Two lines per row, as the engines' list shows: what the
                // feature is, and which package it came from.
                const bool selected = st.sel_package == p.id && st.sel_feature == fid;
                const std::string label = (is_feature ? f->name : p.name) + "##row";
                const bool clicked = ImGui::Selectable(label.c_str(), selected,
                                                       ImGuiSelectableFlags_AllowOverlap);
                const bool row_focused = ImGui::IsItemFocused();
                if (clicked || checkbox_focused || row_focused) {
                    st.sel_package = p.id;
                    st.sel_feature = fid;
                }
                // Left out of the settings column returns the ring to the row it
                // was reading, not to the top of the list. SetKeyboardFocusHere()
                // cannot do this: it only queues a request, and ImGui::SetNavWindow()
                // clears every pending request — which the still-focused control in
                // the column, drawn after this panel, calls each frame from its own
                // NavProcessItem(). So the request never survives to be applied. Set
                // the focus outright instead.
                if (st.focus_list && selected) {
                    st.focus_list = false;
                    ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                    ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
                    ImGui::SetNavCursorVisible(true);
                }
                // The label runs to the panel edge, so Right has nowhere else to
                // go inside the list: cross into this feature's settings.
                if (row_focused && nav_right_pressed()) st.focus_detail = true;
                ImGui::Indent(ImGui::GetFrameHeight() + 8.f);
                ImGui::TextColored(th.text_muted, "%s", p.name.c_str());
                ImGui::Unindent(ImGui::GetFrameHeight() + 8.f);
                ImGui::PopID();
            }
        }
        ImGui::PopID();
    }
    for (const std::string& e : st.scan.errors) ImGui::TextColored(th.warn, "%s", e.c_str());
    ImGui::EndChild();

    // ---- right: the selected feature ---------------------------------------
    ImGui::SameLine(0.f, gap);
    ImGui::BeginChild("mods_detail", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      page_wheel_flags(hub));
    const retcomm::ModPackageInfo* sp = nullptr;
    const retcomm::ModFeatureInfo* sf = nullptr;
    for (const retcomm::ModPackageInfo& p : st.scan.packages) {
        if (p.id != st.sel_package) continue;
        sp = &p;
        for (const retcomm::ModFeatureInfo& f : p.features)
            if (f.id == st.sel_feature) sf = &f;
        break;
    }
    if (!sp) {
        ImGui::TextColored(th.text_muted, "Select a feature to see what it does.");
    } else {
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextColored(th.accent, "%s", sf ? sf->name.c_str() : sp->name.c_str());
        if (sf && !sf->group.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(th.text_muted, "%s", sf->group.c_str());
        }
        ImGui::TextColored(th.text_muted, "From %s %s", sp->name.c_str(), sp->version.c_str());
        if (!sp->author.empty()) ImGui::TextColored(th.text_muted, "by: %s", sp->author.c_str());
        ImGui::Dummy(ImVec2(0, 6));
        const std::string& desc = sf ? sf->description : sp->description;
        if (!desc.empty()) ImGui::TextWrapped("%s", desc.c_str());

        ImGui::Dummy(ImVec2(0, 6));
        const bool on = sf ? sf->enabled : sp->enabled;
        ImGui::TextColored(on ? th.good : th.text_muted, "%s", on ? "Enabled" : "Disabled");
        if (sf && sf->channel == "experimental")
            ImGui::TextColored(th.warn, "Experimental — default-off and not validated here.");
        if (g_mods_page_base) {
            const auto& b = *g_mods_page_base;
            switch (retcomm::mod_base_standing(*sp, &b)) {
            case retcomm::ModBaseStanding::Declared:
                ImGui::TextColored(th.good, "Made for %s.", b.title.c_str());
                break;
            case retcomm::ModBaseStanding::Unverified:
                ImGui::TextColored(th.warn,
                                   "Unverified on %s: its author does not list this romhack. "
                                   "The game refuses it if it conflicts with the romhack; it may "
                                   "still depend on something the romhack changed.",
                                   b.title.c_str());
                break;
            case retcomm::ModBaseStanding::Stock:
                break;
            }
        }
        if (sp->builtin) {
            ImGui::TextColored(th.warn,
                               "Built into the game. Switch it in the game's own Mods menu — "
                               "it keeps its own state, not mods/state.toml.");
        }
        ImGui::TextColored(th.text_muted, "%s · %s", retcomm::mod_origin_name(sp->origin),
                           sp->manifest.string().c_str());

        // Settings. Read-only: their values live in a [feature.values]
        // sub-table that the surgical enable/disable writer does not touch, and
        // a half-written option is worse than one edited where the game already
        // edits it.
        std::vector<const retcomm::ModOptionInfo*> opts;
        for (const retcomm::ModOptionInfo& o : sp->options)
            if (!sf || o.feature_id == sf->id) opts.push_back(&o);
        if (!opts.empty()) {
            ImGui::Dummy(ImVec2(0, 10));
            ImGui::Separator();
            ImGui::TextColored(th.accent, "%s",
                               sf && !sf->group.empty() ? sf->group.c_str() : "Settings");
            const std::string feat_for_opts = sf ? sf->id : std::string();
            // The rescan is deferred: it reassigns st.scan, and everything the
            // rest of this panel is walking — sp, the option, its choices, the
            // opts vector — points into the packages it replaces.
            auto write_option = [&](const retcomm::ModOptionInfo& o, const std::string& v) {
                std::string err;
                if (retcomm::set_scanned_mod_option(st.scan, title_game_dir(hub, row), *sp,
                                                    feat_for_opts, o.id, v, &err))
                    st.pending_rescan = true;
                else
                    hub.append_log("Mod option failed: " + err);
            };

            constexpr float kOptW = 220.f;
            for (size_t oi = 0; oi < opts.size(); ++oi) {
                const retcomm::ModOptionInfo& o = *opts[oi];
                ImGui::PushID(static_cast<int>(oi));
                ImGui::Dummy(ImVec2(0, 4));
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(o.label.c_str());
                ImGui::SameLine();
                const float right = ImGui::GetWindowContentRegionMax().x;
                ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - kOptW));
                ImGui::SetNextItemWidth(kOptW);

                // The list handed the ring over; land it on the first setting.
                // Consume the request either way, so a feature whose settings
                // are all read-only does not leave it armed for a later frame.
                if (st.focus_detail && oi == 0) {
                    st.focus_detail = false;
                    if (!sp->builtin) {
                        ImGui::SetKeyboardFocusHere();
                        ImGui::SetNavCursorVisible(true);
                    }
                }
                // A built-in provider keeps its own state, so its rows are
                // readouts; everything else is editable.
                ImGui::BeginDisabled(sp->builtin);
                const std::string cur = o.value.empty() ? o.default_value : o.value;
                if (!o.choices.empty()) {
                    // Show the choice's label, write its value.
                    const char* preview = cur.c_str();
                    for (const retcomm::ModChoice& c : o.choices)
                        if (c.value == cur) preview = c.label.c_str();
                    if (ImGui::BeginCombo("##opt", preview)) {
                        for (const retcomm::ModChoice& c : o.choices) {
                            const bool selected = c.value == cur;
                            if (ImGui::Selectable(c.label.c_str(), selected) && !selected)
                                write_option(o, c.value);
                            if (selected) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                } else if (o.type == "boolean") {
                    bool on = cur == "true" || cur == "1" || cur == "yes";
                    if (ImGui::Checkbox("##opt", &on)) write_option(o, on ? "true" : "false");
                } else if (o.type == "integer") {
                    int v = std::atoi(cur.c_str());
                    const int lo = o.has_range ? static_cast<int>(o.min) : 0;
                    const int hi = o.has_range ? static_cast<int>(o.max) : 0;
                    if (ImGui::InputInt("##opt", &v, o.step ? static_cast<int>(o.step) : 1, 0,
                                        ImGuiInputTextFlags_EnterReturnsTrue)) {
                        if (o.has_range) v = std::clamp(v, lo, hi);
                        write_option(o, std::to_string(v));
                    }
                } else {
                    char buf[128];
                    std::snprintf(buf, sizeof(buf), "%s", cur.c_str());
                    if (hub_input_text("##opt", buf, sizeof(buf),
                                       ImGuiInputTextFlags_EnterReturnsTrue))
                        write_option(o, buf);
                }
                ImGui::EndDisabled();
                // Settings sit hard against the panel's right edge, so Left has
                // nowhere to go inside the column: go back to the feature list.
                if (ImGui::IsItemFocused() && nav_left_pressed()) st.focus_list = true;

                if (o.type == "integer" && o.has_range)
                    ImGui::TextColored(th.text_muted, "%ld\xe2\x80\x93%ld", o.min, o.max);
                if (!o.description.empty())
                    ImGui::TextColored(th.text_muted, "%s", o.description.c_str());
                ImGui::PopID();
            }
            if (sp->builtin) {
                ImGui::Dummy(ImVec2(0, 4));
                ImGui::TextColored(th.text_muted,
                                   "Set these in the game's own Mods menu \xe2\x80\x94 the "
                                   "provider keeps their values, not mods/state.toml.");
            }
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
    // Unclaimed because the selected feature has no settings at all: forget it
    // rather than let it fire on whatever the next selection turns out to be.
    st.focus_detail = false;
    ImGui::EndChild();

    if (st.pending_rescan) {
        st.pending_rescan = false;
        refresh_mods_page(hub, row);
    }
}


// ---- the overlay's Mods page -----------------------------------------------------------------
//
// The same packages and writes as draw_mods_page, as rows: a list of features (a switch to
// turn one on or off, and Details beside it), and one feature's page with its description,
// where it stands and its options. Every control is a row or a button, so a controller reaches
// all of it. Writes are deferred until the lists have been walked: a rescan replaces them.

void overlay_group_label(const char* text);

void draw_shell_mods(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    ModsPageState& st = mods_page_state();
    TitleRow row;
    bool have_row = false;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        have_row = hub.selected >= 0 && hub.selected < static_cast<int>(hub.rows.size());
        if (have_row) row = hub.rows[static_cast<size_t>(hub.selected)];
    }
    if (!have_row) {
        hub.show_mods_page = false;
        return;
    }
    if (st.title_id != row.id) {
        refresh_mods_page(hub, row);
        st.detail = false;
    }
    const fs::path game_dir = title_game_dir(hub, row);
    std::function<void()> pending; // the write this frame asked for, applied after the walk

    ImGui::BeginChild("##mods", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    const retcomm::ModPackageInfo* sp = nullptr;
    const retcomm::ModFeatureInfo* sf = nullptr;
    if (st.detail)
        for (const retcomm::ModPackageInfo& p : st.scan.packages) {
            if (p.id != st.sel_package) continue;
            sp = &p;
            for (const retcomm::ModFeatureInfo& f : p.features)
                if (f.id == st.sel_feature) sf = &f;
            break;
        }
    if (st.detail && !sp) st.detail = false;

    // Header: where this is, and Back out of a feature.
    ImGui::SetWindowFontScale(1.1f);
    const ImVec4 muted(0.60f, 0.64f, 0.74f, 1.f);
    ImGui::TextColored(muted, "Mods  >  ");
    ImGui::SameLine(0, 0);
    if (sp) {
        ImGui::TextColored(muted, "%s  >  ", row.name.c_str());
        ImGui::SameLine(0, 0);
        ImGui::TextUnformatted(sf ? sf->name.c_str() : sp->name.c_str());
    } else {
        ImGui::TextUnformatted(row.name.c_str());
    }
    ImGui::SetWindowFontScale(1.f);
    if (st.detail) {
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 130.f);
        ImGui::SetCursorPosY(0.f);
        if (ov::action_button("< Back", false, 130.f)) {
            st.detail = false;
            ov::row_info_reset();
        }
    }
    ImGui::Dummy(ImVec2(0, 4));

    if (!st.detail) {
        // Toolbar.
        const bool none = st.scan.packages.empty();
        ImGui::BeginDisabled(none);
        if (ov::action_button("Enable all", false, 0.f))
            pending = [&] {
                std::string err;
                for (const retcomm::ModPackageInfo& p : st.scan.packages)
                    if (!p.builtin && !retcomm::set_scanned_mod_all(st.scan, game_dir, p, true, &err))
                        hub.append_log("Mod toggle failed: " + err);
            };
        ImGui::SameLine(0, 8.f);
        if (ov::action_button("Disable all", false, 0.f))
            pending = [&] {
                std::string err;
                for (const retcomm::ModPackageInfo& p : st.scan.packages)
                    if (!p.builtin && !retcomm::set_scanned_mod_all(st.scan, game_dir, p, false, &err))
                        hub.append_log("Mod toggle failed: " + err);
            };
        ImGui::EndDisabled();
        ImGui::SameLine(0, 8.f);
        if (ov::action_button("Rescan", false, 0.f)) pending = [] {};
        ImGui::SameLine(0, 8.f);
        ImGui::BeginDisabled(!st.scan.root_exists);
        if (ov::action_button("Open folder", false, 0.f)) {
            std::string err;
            if (!retcomm::open_path_in_file_manager(st.scan.root, &err)) hub.append_log("Open folder failed: " + err);
        }
        ImGui::EndDisabled();
        ImGui::Dummy(ImVec2(0, 8));

        ImGui::BeginChild("##modlist", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
        {
            std::string q = st.search;
            if (ov::setting_row(m, "search", "Search", q.empty() ? std::string("all features") : q,
                                "Filter features by name, group or package.")) {
                ImGui::OpenPopup("##msearch");
            }
            const int r = ov::text_dialog("##msearch", "Search features", q, "name, group or package");
            if (r == 1) std::snprintf(st.search, sizeof st.search, "%s", q.c_str());
            else if (r == 2) st.search[0] = '\0';
        }
        const std::string needle = st.search;
        if (has_gameplay_diagnostics(row)) {
            retcomm::ModPackageInfo diagnostics;
            diagnostics.name = "Gameplay diagnostics";
            if (mod_row_matches(diagnostics, nullptr, needle) &&
                ov::setting_row(m, "gameplay_diagnostics", "Gameplay diagnostics",
                                st.record_gameplay ? "On" : "Off",
                                "Record offline gameplay automatically. Find recordings in Replays."))
                set_gameplay_diagnostics(hub, row, !st.record_gameplay);
        }
        if (!st.scan.root_exists)
            ov::muted("No mods folder yet. The engine creates mods/bundled at build time; mods/installed is where "
                      "packages are added.");
        else if (st.scan.packages.empty())
            ov::muted("No mod packages installed for this title.");
        if (st.scan.packages.empty() && st.scan.unstaged_manifests > 0) {
            ov::banner((std::to_string(st.scan.unstaged_manifests) +
                        " manifest(s) sit in this title's build tree but were never staged into the release, so the "
                        "game cannot load them either. Generate & Rebuild restages a build's own packages.")
                           .c_str());
        }
        std::vector<std::string> groups;
        for (const retcomm::ModPackageInfo& p : st.scan.packages) {
            if (p.has_features()) {
                for (const retcomm::ModFeatureInfo& f : p.features)
                    if (std::find(groups.begin(), groups.end(), f.group) == groups.end()) groups.push_back(f.group);
            } else if (std::find(groups.begin(), groups.end(), "Packages") == groups.end()) {
                groups.push_back("Packages");
            }
        }
        std::sort(groups.begin(), groups.end());
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (const std::string& g : groups) {
            std::vector<ModRowRef> rows;
            for (size_t pi = 0; pi < st.scan.packages.size(); ++pi) {
                const retcomm::ModPackageInfo& p = st.scan.packages[pi];
                if (p.has_features()) {
                    for (size_t fi = 0; fi < p.features.size(); ++fi) {
                        if (p.features[fi].group != g || !mod_row_matches(p, &p.features[fi], needle)) continue;
                        rows.push_back({pi, fi});
                    }
                } else if (g == "Packages" && mod_row_matches(p, nullptr, needle)) {
                    rows.push_back({pi, ModRowRef::kNoFeature});
                }
            }
            if (rows.empty()) continue;
            overlay_group_label(g.empty() ? "Other" : g.c_str());
            for (const ModRowRef& r : rows) {
                const retcomm::ModPackageInfo& p = st.scan.packages[r.pkg];
                const bool is_feature = r.feat != ModRowRef::kNoFeature;
                const retcomm::ModFeatureInfo* f = is_feature ? &p.features[r.feat] : nullptr;
                const std::string fid = is_feature ? f->id : std::string();
                const bool on = is_feature ? f->enabled : p.enabled;
                ImGui::PushID(static_cast<int>(r.pkg * 1000 + (is_feature ? r.feat : 999)));
                const float w = ImGui::GetContentRegionAvail().x;
                const float h = m.compact ? 66.f : 78.f;
                const float det_w = 150.f;
                const ImVec2 p0 = ImGui::GetCursorScreenPos();
                // Left: the feature and its switch.
                ImGui::BeginDisabled(p.builtin);
                const bool toggled = ov::nav_button("##tog", ImVec2(w - det_w - 8.f, h), ImGuiButtonFlags_EnableNav);
                ImGui::EndDisabled();
                const bool hot = !p.builtin && (ImGui::IsItemHovered() || ImGui::IsItemFocused());
                const bool ring = ImGui::IsItemFocused() && ImGui::GetIO().NavVisible;
                if (ImGui::IsItemFocused() && (st.sel_package != p.id || st.sel_feature != fid)) {
                    st.sel_package = p.id;
                    st.sel_feature = fid;
                }
                const ImVec2 p1(p0.x + w - det_w - 8.f, p0.y + h);
                ov::card_frame(p0, p1, hot, ring);
                const std::string name = is_feature ? f->name : p.name;
                dl->PushClipRect(p0, ImVec2(p1.x - 84.f, p1.y), true);
                dl->AddText(ImVec2(p0.x + 18.f, p0.y + 11.f), IM_COL32(233, 237, 248, 255), name.c_str());
                dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 0.88f,
                            ImVec2(p0.x + 18.f, p0.y + 11.f + ImGui::GetTextLineHeight() + 3.f),
                            IM_COL32(153, 163, 188, 255),
                            (p.builtin ? "Built into the game  \xC2\xB7  " + p.name : p.name).c_str());
                dl->PopClipRect();
                {
                    constexpr float kTrackW = 52.f, kTrackH = 28.f;
                    const ImVec2 t0(p1.x - 18.f - kTrackW, p0.y + (h - kTrackH) * 0.5f);
                    const ImVec2 t1(t0.x + kTrackW, t0.y + kTrackH);
                    dl->AddRectFilled(t0, t1, on ? IM_COL32(139, 92, 246, 245) : IM_COL32(255, 255, 255, 40), kTrackH * 0.5f);
                    const float kx = on ? t1.x - kTrackH * 0.5f : t0.x + kTrackH * 0.5f;
                    dl->AddCircleFilled(ImVec2(kx, t0.y + kTrackH * 0.5f), kTrackH * 0.5f - 3.f,
                                        p.builtin ? IM_COL32(255, 255, 255, 120) : IM_COL32_WHITE);
                }
                if (toggled && !p.builtin) {
                    const size_t pkg = r.pkg;
                    pending = [&, pkg, fid, on] {
                        std::string err;
                        if (!retcomm::set_scanned_mod_enabled(st.scan, game_dir, st.scan.packages[pkg], fid, !on, &err))
                            hub.append_log("Mod toggle failed: " + err);
                    };
                }
                // Right: its page.
                ImGui::SameLine(0, 8.f);
                const ImVec2 d0 = ImGui::GetCursorScreenPos();
                if (ov::nav_button("##det", ImVec2(det_w, h), ImGuiButtonFlags_EnableNav)) {
                    st.sel_package = p.id;
                    st.sel_feature = fid;
                    st.detail = true;
                    ov::row_info_reset();
                }
                ov::card_frame(d0, ImVec2(d0.x + det_w, d0.y + h), ImGui::IsItemHovered() || ImGui::IsItemFocused(),
                               ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
                const ImVec2 ts = ImGui::CalcTextSize("Details  >");
                dl->AddText(ImVec2(d0.x + (det_w - ts.x) * 0.5f, d0.y + (h - ts.y) * 0.5f),
                            IM_COL32(233, 237, 248, 255), "Details  >");
                ImGui::PopID();
                ImGui::Dummy(ImVec2(0, 6));
            }
        }
        for (const std::string& e : st.scan.errors) ov::banner(e.c_str());
        ImGui::EndChild();
    } else {
        // One feature.
        ImGui::BeginChild("##modpage", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
        {
            bool on = sf ? sf->enabled : sp->enabled;
            if (sp->builtin) {
                ov::value_row(m, "state", "State", on ? "Enabled" : "Disabled");
            } else if (ov::toggle_row(m, "enabled", "Enabled", &on,
                                      "Turns this on or off for the game. The engine re-resolves the selection when "
                                      "it starts; one it refuses (a guard mismatch, conflicting features) fails "
                                      "there.")) {
                const size_t pkg = static_cast<size_t>(sp - st.scan.packages.data());
                const std::string fid = sf ? sf->id : std::string();
                pending = [&, pkg, fid, on] {
                    std::string err;
                    if (!retcomm::set_scanned_mod_enabled(st.scan, game_dir, st.scan.packages[pkg], fid, on, &err))
                        hub.append_log("Mod toggle failed: " + err);
                };
            }
        }
        {
            const std::string& desc = sf ? sf->description : sp->description;
            if (!desc.empty()) ov::muted(desc.c_str());
        }
        ov::value_row(m, "from", "From", sp->name + " " + sp->version + (sp->author.empty() ? "" : "  \xC2\xB7  by " + sp->author));
        if (sf && sf->channel == "experimental") ov::banner("Experimental: default-off and not validated here.");
        if (g_mods_page_base) {
            const auto& b = *g_mods_page_base;
            switch (retcomm::mod_base_standing(*sp, &b)) {
            case retcomm::ModBaseStanding::Declared:
                ov::muted(("Made for " + b.title + ".").c_str());
                break;
            case retcomm::ModBaseStanding::Unverified:
                ov::banner(("Unverified on " + b.title + ": its author does not list this romhack. The game refuses it "
                            "if it conflicts with the romhack; it may still depend on something the romhack changed.")
                               .c_str());
                break;
            case retcomm::ModBaseStanding::Stock:
                break;
            }
        }
        if (sp->builtin)
            ov::banner("Built into the game. Switch it in the game's own Mods menu: it keeps its own state, not "
                       "mods/state.toml.");
        ov::value_row(m, "origin", retcomm::mod_origin_name(sp->origin), sp->manifest.string());

        std::vector<const retcomm::ModOptionInfo*> opts;
        for (const retcomm::ModOptionInfo& o : sp->options)
            if (!sf || o.feature_id == sf->id) opts.push_back(&o);
        if (!opts.empty()) {
            overlay_group_label(sf && !sf->group.empty() ? sf->group.c_str() : "Settings");
            const std::string feat_for_opts = sf ? sf->id : std::string();
            const size_t pkg = static_cast<size_t>(sp - st.scan.packages.data());
            auto write_option = [&, pkg, feat_for_opts](const std::string& oid, const std::string& v) {
                pending = [&, pkg, feat_for_opts, oid, v] {
                    std::string err;
                    if (!retcomm::set_scanned_mod_option(st.scan, game_dir, st.scan.packages[pkg], feat_for_opts, oid, v, &err))
                        hub.append_log("Mod option failed: " + err);
                };
            };
            for (size_t oi = 0; oi < opts.size(); ++oi) {
                const retcomm::ModOptionInfo& o = *opts[oi];
                ImGui::PushID(static_cast<int>(oi));
                const std::string cur = o.value.empty() ? o.default_value : o.value;
                const char* desc = o.description.empty() ? nullptr : o.description.c_str();
                if (sp->builtin) {
                    ov::value_row(m, "ro", o.label.c_str(), cur);
                } else if (!o.choices.empty()) {
                    std::string shown = cur;
                    int current = -1;
                    std::vector<ov::PickerChoice> choices;
                    for (size_t ci = 0; ci < o.choices.size(); ++ci) {
                        choices.push_back({o.choices[ci].label, ""});
                        if (o.choices[ci].value == cur) {
                            shown = o.choices[ci].label;
                            current = static_cast<int>(ci);
                        }
                    }
                    if (ov::setting_row(m, "row", o.label.c_str(), shown, desc)) ov::open_picker("##pick");
                    const int pick = ov::picker(m, "##pick", o.label.c_str(), choices, current);
                    if (pick >= 0 && pick != current) write_option(o.id, o.choices[static_cast<size_t>(pick)].value);
                } else if (o.type == "boolean") {
                    bool on = cur == "true" || cur == "1" || cur == "yes";
                    if (ov::toggle_row(m, "row", o.label.c_str(), &on, desc)) write_option(o.id, on ? "true" : "false");
                } else if (o.type == "integer") {
                    int v = std::atoi(cur.c_str());
                    const int lo = o.has_range ? static_cast<int>(o.min) : -1000000;
                    const int hi = o.has_range ? static_cast<int>(o.max) : 1000000;
                    if (ov::stepper_row(m, "row", o.label.c_str(), &v, lo, hi, o.step ? static_cast<int>(o.step) : 1, "", desc))
                        write_option(o.id, std::to_string(std::clamp(v, lo, hi)));
                } else {
                    std::string v = cur;
                    if (ov::setting_row(m, "row", o.label.c_str(), cur.empty() ? std::string("not set") : cur, desc))
                        ImGui::OpenPopup("##edit");
                    const int r = ov::text_dialog("##edit", o.label.c_str(), v, "value");
                    if (r == 1) write_option(o.id, v);
                    else if (r == 2) write_option(o.id, "");
                }
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();
    (void)th;
    if (pending) {
        pending();
        refresh_mods_page(hub, row);
    }
}

// Right column of a title page: every control that used to live in the detail
// strip beside the grid — Play/Install, disc, saves, data, texture packs, BIOS.
void draw_title_actions_panel(HubModel& hub, const TitleRow& row, const Theme& th,
                              SDL_Window* window) {
    const bool job_busy = hub.job_running.load();
    const bool install_op = job_busy && retcomm::hub::hub_job_is_install(hub.job);
    // Any exclusive worker job blocks starting another install/scan/mutate.
    const bool block_title_mutate = job_busy;

    ImGui::BeginChild("title_actions", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      page_wheel_flags(hub));
    if (hub.detail_scroll_top) ImGui::SetScrollY(0.f);

    // The ring lands on the primary action, so opening a title and pressing A
    // plays it. Same hand-off the grid and the drawer use: the child arrives a
    // frame after the window, so ImGui's own default focus never fires.
    if (hub.detail_focus_pending &&
        ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        hub.detail_focus_pending = false;
        ImGui::SetKeyboardFocusHere();
        ImGui::SetNavCursorVisible(true);
    }

    // Primary actions.
    const float btn_w = (ImGui::GetContentRegionAvail().x - 8.f) * 0.5f;
    if (row.installed) {
        // OpenBIOS-only build + retail dump selected → rebuild with SCPH + OpenBIOS.
        const bool reinstall_w_bios =
            row.built_with_openbios && row.supports_local_build &&
            row.bios_choice != retcomm::kOpenBiosChoice && !row.bios_choice.empty();
        if (reinstall_w_bios) {
            // Same queue pattern as Update — GenerateRebuild is hub_job_is_queueable.
            const bool reb_active =
                job_busy && hub.job == HubJob::GenerateRebuild && hub.job_title_id == row.id;
            const bool reb_queued = hub.is_job_queued(HubJob::GenerateRebuild, row.id);
            const char* reb_label =
                reb_active  ? "Reinstalling…"
                : reb_queued ? "Queued"
                : job_busy   ? "Queue Reinstall w BIOS"
                             : "Reinstall w BIOS";
            ImGui::BeginDisabled(reb_active || reb_queued ||
                                 (!job_busy && block_title_mutate));
            const bool reb_click = good_button(reb_label, th, ImVec2(btn_w, 0));
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "This install was built with OpenBIOS only.\n"
                    "Regenerate and rebuild with your selected retail BIOS "
                    "(SCPH1001) and OpenBIOS.\n"
                    "Can be queued while another install/update is running.");
            }
            if (reb_click) hub.start_job(HubJob::GenerateRebuild, row.id);
            ImGui::EndDisabled();
        } else {
            // Play (+ update preflight) uses launch_worker — stays free during Install.
            ImGui::BeginDisabled(hub.launch_running.load());
            const bool play_clicked =
                row.update_available ? ImGui::Button("Play", ImVec2(btn_w, 0))
                                     : good_button("Play", th, ImVec2(btn_w, 0));
            if (play_clicked) {
                if (hub.cfg.check_updates_before_launch) {
                    const auto* t = hub.catalog.find(row.id);
                    if (t && !t->release.github.empty())
                        hub.start_job(HubJob::CheckLaunchUpdate, row.id);
                    else
                        hub.start_job(HubJob::Launch, row.id);
                } else {
                    hub.start_job(HubJob::Launch, row.id);
                }
            }
            ImGui::EndDisabled();
        }
        ImGui::SameLine(0, 8);
        {
            const bool upd_active =
                job_busy && hub.job == HubJob::Update && hub.job_title_id == row.id;
            const bool upd_queued = hub.is_job_queued(HubJob::Update, row.id);
            const char* upd_label =
                upd_active  ? "Updating…"
                : upd_queued ? "Queued"
                : job_busy   ? "Queue Update"
                             : "Update";
            ImGui::BeginDisabled(upd_active || upd_queued ||
                                 (!job_busy && block_title_mutate));
            const bool upd_click = row.update_available
                                       ? good_button(upd_label, th, ImVec2(btn_w, 0))
                                       : ImGui::Button(upd_label, ImVec2(btn_w, 0));
            if (upd_click) hub.start_job(HubJob::Update, row.id);
            ImGui::EndDisabled();
        }
    } else if (row.supports_local_build) {
        // Default Install uses local generate+cmake whenever a build recipe
        // exists (install_title_auto); release zip is source, not a Play shortcut.
        if (!row.has_rom) {
            ImGui::PushStyleColor(ImGuiCol_Text, th.warn);
            ImGui::TextWrapped(
                "No verified .cue / ROM in your library yet. Install will prompt to "
                "rescan %s, import files, or download from RomM.",
                platform_display_name(row.platform));
            ImGui::PopStyleColor();
        }
        const bool inst_active =
            job_busy && retcomm::hub::hub_job_is_install(hub.job) &&
            hub.job_title_id == row.id && hub.job != HubJob::Update;
        const bool inst_queued = hub.is_job_queued(HubJob::Install, row.id);
        const char* inst_label =
            inst_active ? (row.install_dir_present ? "Reinstalling…" : "Installing…")
            : inst_queued ? "Queued"
            : job_busy
                ? (row.install_dir_present ? "Queue Reinstall" : "Queue Install")
                : (row.install_dir_present ? "Reinstall" : "Install");
        ImGui::BeginDisabled(inst_active || inst_queued ||
                             (!job_busy && block_title_mutate));
        if (good_button(inst_label, th, ImVec2(-1, 0))) hub.begin_install(row.id);
        ImGui::EndDisabled();
    } else {
        const bool inst_active =
            job_busy && retcomm::hub::hub_job_is_install(hub.job) &&
            hub.job_title_id == row.id && hub.job != HubJob::Update;
        const bool inst_queued = hub.is_job_queued(HubJob::Install, row.id);
        const char* inst_label =
            inst_active ? (row.install_dir_present ? "Reinstalling…" : "Installing…")
            : inst_queued ? "Queued"
            : job_busy
                ? (row.install_dir_present ? "Queue Reinstall" : "Queue Install")
                : (row.install_dir_present ? "Reinstall" : "Install");
        ImGui::BeginDisabled(inst_active || inst_queued ||
                             (!job_busy && block_title_mutate));
        if (good_button(inst_label, th, ImVec2(-1, 0))) hub.begin_install(row.id);
        ImGui::EndDisabled();
    }

    // Skip Launcher, directly under Play: it changes what pressing Play lands
    // you in. Per-install and engine-specific (settings.toml [launcher] for
    // psxrecomp, config.ini [General] for snesrecomp), so it is read from and
    // written to this title's own files rather than the platform defaults.
    if (row.installed) {
        const fs::path game_dir = title_game_dir(hub, row);
        if (!game_dir.empty()) {
            bool skip = retcomm::title_skip_launcher(game_dir, row.platform);
            if (ImGui::Checkbox("Skip Launcher", &skip)) {
                std::string err;
                if (!retcomm::set_title_skip_launcher(game_dir, row.platform, skip, &err)) {
                    hub.append_log("Skip Launcher failed: " + err);
                    hub.set_status("Skip Launcher failed");
                }
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "Boot straight into the game, past the engine's own launcher screen.\n"
                    "Stored with this install, not the platform defaults.");
            }
        }
    }

    // Disc selection under Play (multi-disc sets only). Writes the install's
    // settings.toml [disc], which is what the runtime boots, so the choice
    // holds whether the game is started from here or run directly.
    if (row.disc_choice_paths.size() > 1) {
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::TextColored(th.text_muted, "Disc");
        const char* preview =
            (row.selected_disc_index >= 0 &&
             row.selected_disc_index < static_cast<int>(row.disc_choice_labels.size()))
                ? row.disc_choice_labels[static_cast<size_t>(row.selected_disc_index)].c_str()
                : "(select)";
        ImGui::SetNextItemWidth(-1);
        ImGui::BeginDisabled(hub.launch_running.load());
        if (ImGui::BeginCombo("##disc_choice", preview)) {
            for (size_t i = 0; i < row.disc_choice_paths.size(); ++i) {
                const bool selected = static_cast<int>(i) == row.selected_disc_index;
                const std::string item =
                    row.disc_choice_labels[i] + "##disc" + std::to_string(i);
                if (ImGui::Selectable(item.c_str(), selected)) {
                    std::string err;
                    if (!hub.set_title_preferred_disc(row.id, row.disc_choice_paths[i], &err))
                        hub.append_log("Disc selection failed: " + err);
                    else
                        hub.set_status("Disc set to " + row.disc_choice_labels[i]);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", row.disc_choice_paths[i].c_str());
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!row.installed) {
            ImGui::TextColored(th.text_muted,
                               "Applies to the install once this title is installed.");
        }
    }

    // Slot selection under Play; install lifecycle in Manage Game Data.
    if (row.installed) {
        ImGui::Dummy(ImVec2(0, 8));
        draw_detail_save_controls(hub, row, th, block_title_mutate, window);
    }

    ImGui::Dummy(ImVec2(0, 12));
    ImGui::BeginDisabled(install_op);
    if (ImGui::Button("Manage Game Data", ImVec2(-1, 0)))
        ImGui::OpenPopup("Manage Game Data###detail_manage_game");
    ImGui::EndDisabled();

    draw_detail_manage_game_popup(hub, row, th, block_title_mutate);

    // HD texture packs: per-title, so it lives here beside Manage Game Data
    // rather than in the global PlayStation settings page.
    if (row.installed && retcomm::is_psx_platform(row.platform)) {
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::BeginDisabled(install_op);
        if (ImGui::Button("Texture Packs", ImVec2(-1, 0))) {
            hub.refresh_texture_packs(row.id);
            hub.texpack_status.clear();
            ImGui::OpenPopup("Texture Packs###detail_texture_packs");
        }
        ImGui::EndDisabled();
        if (!row.active_texture_pack.empty()) {
            ImGui::TextColored(th.text_muted, "Active: %s", row.active_texture_pack.c_str());
        }
        draw_detail_texture_packs_popup(hub, row, th, block_title_mutate, window);
    }

    ImGui::Dummy(ImVec2(0, 6));
    if (ImGui::Button("Mods", ImVec2(-1, 0))) hub.pending_open_mods = true;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip(
            "Mod packages installed for this title, read from their manifests under "
            "the game's mods/ folder.");
    }

    if (!row.github_url.empty()) {
        ImGui::Dummy(ImVec2(0, 6));
        if (ImGui::Button("GitHub Source", ImVec2(-1, 0))) {
            std::string err;
            if (!retcomm::open_url_in_browser(row.github_url, &err))
                hub.append_log("Open URL failed: " + err);
        }
    }

    // Seldom-touched: BIOS last.
    if (row.needs_bios || row.supports_openbios) {
        ImGui::Dummy(ImVec2(0, 16));
        ImGui::TextColored(th.text_muted, "BIOS");
        int dump_count = 0;
        bool has_openbios_opt = false;
        for (const auto& id : row.bios_choice_ids) {
            if (id == retcomm::kOpenBiosChoice) has_openbios_opt = true;
            else ++dump_count;
        }
        const bool show_bios_combo =
            static_cast<int>(row.bios_choice_ids.size()) > 1; // conflict / choice
        if (show_bios_combo) {
            const char* preview =
                (row.preferred_bios_index >= 0 &&
                 row.preferred_bios_index < static_cast<int>(row.bios_choice_labels.size()))
                    ? row.bios_choice_labels[static_cast<size_t>(row.preferred_bios_index)].c_str()
                    : "(select)";
            ImGui::SetNextItemWidth(-1);
            if (ImGui::BeginCombo("##bios_choice", preview)) {
                for (size_t i = 0; i < row.bios_choice_ids.size(); ++i) {
                    const bool selected = static_cast<int>(i) == row.preferred_bios_index;
                    const std::string item =
                        row.bios_choice_labels[i] + "##" + row.bios_choice_ids[i];
                    if (ImGui::Selectable(item.c_str(), selected)) {
                        std::string err;
                        if (!hub.set_title_preferred_bios(row.id, row.bios_choice_ids[i], &err))
                            hub.append_log("BIOS preference failed: " + err);
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            if (row.bios_choice == retcomm::kOpenBiosChoice) {
                ImGui::TextColored(th.text_muted,
                                   "OpenBIOS regenerates at Install (no dump needed).");
            } else if (row.built_with_openbios && row.installed) {
                ImGui::TextColored(th.warn,
                                   "Install used OpenBIOS — Play becomes Reinstall w BIOS.");
            }
        } else if (dump_count == 1) {
            const char* label =
                (row.preferred_bios_index >= 0 &&
                 row.preferred_bios_index < static_cast<int>(row.bios_choice_labels.size()))
                    ? row.bios_choice_labels[static_cast<size_t>(row.preferred_bios_index)].c_str()
                    : "matched";
            ImGui::TextColored(th.good, "Using %s", label);
            if (row.built_with_openbios && row.installed &&
                row.bios_choice != retcomm::kOpenBiosChoice) {
                ImGui::TextColored(th.warn,
                                   "Install used OpenBIOS — Play becomes Reinstall w BIOS.");
            }
        } else if (has_openbios_opt) {
            ImGui::TextColored(th.good, "Using OpenBIOS");
            ImGui::TextColored(th.text_muted, "Regenerates at Install (no dump needed).");
        } else if (row.has_bios) {
            ImGui::TextColored(th.good, "BIOS matched");
        } else {
            ImGui::TextColored(th.warn, "Missing — Import BIOS from Library");
            if (row.supports_openbios)
                ImGui::TextColored(th.text_muted, "Or use OpenBIOS after a catalog refresh.");
        }
    }

    ImGui::EndChild();
}

// One title, full window: info on the left, everything pressable on the right.
void draw_detail(HubModel& hub, BoxartCache& boxart, const Theme& th, SDL_Window* window) {
    TitleRow row;
    bool have_row = false;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        have_row = hub.selected >= 0 && hub.selected < static_cast<int>(hub.rows.size());
        if (have_row) row = hub.rows[static_cast<size_t>(hub.selected)];
    }
    if (!have_row) {
        // A rescan dropped the row out from under the page — fall back to the grid.
        go_back_to_titles(hub);
        draw_welcome_panel(boxart, th);
        return;
    }

    ImGui::BeginChild("title_page", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);

    // Same header the grid uses, Configure included: the platform's settings
    // stay one press away whether you are picking a title or looking at one.
    {
        const char* header =
            row.platform.empty() ? "LIBRARY" : platform_display_name(row.platform);
        switch (draw_page_header(th, header, row.platform)) {
            case PageHeaderAction::Configure:
#if defined(RETCOMM_HUB_HAVE_PLAY)
                if (core_settings_platform(row.platform)) {
                    open_core_settings_for_library(hub, row.platform, &row);
                    break;
                }
#endif
                if (retcomm::is_snes_platform(row.platform)) hub.open_snes_settings();
                else hub.open_psx_settings();
                break;
            case PageHeaderAction::None:
                break;
        }
    }

    // Extra width goes to the info column; the actions column is flexible but
    // capped so a maximised window does not stretch a stack of buttons.
    constexpr float kActionsMaxW = 480.f;
    constexpr float kActionsMinW = 300.f;
    constexpr float kInfoMinW = 320.f;
    const float total_w = ImGui::GetContentRegionAvail().x;
    const float gap_x = ImGui::GetStyle().ItemSpacing.x;
    float right_w = std::min(kActionsMaxW, total_w * 0.42f);
    right_w = std::clamp(right_w, kActionsMinW,
                         std::max(kActionsMinW, total_w - kInfoMinW - gap_x));
    const float left_w = std::max(kInfoMinW, total_w - right_w - gap_x);

    ImGui::BeginChild("title_info_host", ImVec2(left_w, 0), ImGuiChildFlags_NavFlattened);
    draw_title_info_panel(hub, row, boxart, th);
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("title_actions_host", ImVec2(right_w, 0), ImGuiChildFlags_NavFlattened);
    draw_title_actions_panel(hub, row, th, window);
    ImGui::EndChild();

    hub.detail_scroll_top = false;
    ImGui::EndChild();

    // B (or Escape) returns to the grid, unless something modal or the drawer
    // is in front and owns that key.
    if (!hub.drawer_open && !hub.log_overlay_open &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        !ImGui::IsAnyItemActive() &&
        (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
         ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        go_back_to_titles(hub);
}

void draw_settings_panel(HubModel& hub, const Theme& th, SDL_Window* window) {
    ImGui::BeginChild("settings", ImVec2(0, 0), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("LIBRARY SETTINGS");
    ImGui::PopStyleColor();
    ImGui::TextWrapped("Paths and platform folder names written to config.json.");
    ImGui::Separator();

    // Where Retro itself lives (toolchain, engines, installs, caches). Read-only
    // here — changing it relocates the tree, so it goes through its own dialog.
    {
        const bool custom = retcomm::using_custom_root(hub.paths);
        // A portable install's folder has no fixed location — the launcher works
        // out where it is on every start — so showing only an absolute path here
        // reads as a hard-coded one. Lead with the path relative to the launcher
        // whenever the folder sits under it, and keep the absolute form as the
        // secondary line so nothing is hidden.
        const fs::path launcher_dir = hub.root_marker_dir();
        std::error_code rel_ec;
        fs::path rel;
        if (!launcher_dir.empty())
            rel = fs::relative(hub.paths.data_dir, launcher_dir, rel_ec);
        const bool under_launcher =
            !rel_ec && !rel.empty() &&
            rel.native().rfind(fs::path("..").native(), 0) != 0 && rel != fs::path(".");

        ImGui::TextColored(th.text_muted, "Retro data folder");
        if (under_launcher) {
            // "./RetComM-Data" — built through fs::path so the separator is the
            // platform's own.
            ImGui::TextWrapped("%s", (fs::path(".") / rel).string().c_str());
        } else {
            ImGui::TextWrapped("%s", hub.paths.data_dir.string().c_str());
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        if (under_launcher) {
            ImGui::TextWrapped("Relative to %s — the folder moves with it.",
                               launcher_dir.filename().empty()
                                   ? launcher_dir.string().c_str()
                                   : (launcher_dir.filename().string() + "/").c_str());
            ImGui::TextWrapped("%s", hub.paths.data_dir.string().c_str());
        }
        ImGui::TextWrapped("Source: %s%s",
                           retcomm::data_root_source_label(hub.paths.root_source),
                           custom ? "" : " (toolchain, engines, installs and caches)");
        ImGui::PopStyleColor();
        if (ImGui::Button("Open folder##data_root")) {
            std::string err;
            if (!retcomm::open_path_in_file_manager(hub.paths.data_dir, &err))
                hub.append_log("open data folder failed: " + err);
        }
        ImGui::SameLine();
        // A user-set RETCOMM_HOME and --root are re-read on every launch, so a
        // pointer we wrote here would be silently ignored. Say why instead of
        // misleading. The portable stub's RETCOMM_HOME is not one of those: it
        // derives from retcomm-root.json beside the .exe, which is exactly what
        // changing the folder writes, so that change does take effect.
        const bool env_pinned = hub.paths.root_source == retcomm::DataRootSource::Env ||
                                hub.paths.root_source == retcomm::DataRootSource::Explicit;
        ImGui::BeginDisabled(env_pinned || hub.job_running.load());
        if (ImGui::Button("Change…##data_root")) {
            hub.seed_data_root_input();
            hub.data_root_mode = retcomm::RootMigrationMode::Move;
            hub.show_data_root_dialog = true;
        }
        ImGui::EndDisabled();
        if (env_pinned && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Pinned by %s for this launch — clear it to change the folder here.",
                              retcomm::data_root_source_label(hub.paths.root_source));
        ImGui::Dummy(ImVec2(0, 10));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 6));
    }

    if (path_field_with_browse("ROM library root", "##library_root", hub.settings.library_root,
                               sizeof(hub.settings.library_root), hub, window,
                               FolderPickTarget::LibraryRoot, th))
        hub.settings.dirty = true;

    ImGui::Dummy(ImVec2(0, 6));
    if (path_field_with_browse("BIOS root", "##bios_root", hub.settings.bios_root,
                               sizeof(hub.settings.bios_root), hub, window,
                               FolderPickTarget::BiosRoot, th))
        hub.settings.dirty = true;

    ImGui::Dummy(ImVec2(0, 6));
    if (path_field_with_browse("Game saves root", "##saves_root", hub.settings.saves_root,
                               sizeof(hub.settings.saves_root), hub, window,
                               FolderPickTarget::SavesRoot, th))
        hub.settings.dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Native SRAM / memcard files (RomM sync + launch). Each game gets "
        "…/<platform>/<title_id>/ under this root (e.g. …/saves/ps/masters-of-teras-kasi-psx). "
        "Leave empty to keep saves inside each install.");
    ImGui::PopStyleColor();

    // Relative roots are the answer to "my whole library lives on a share and I
    // have to re-point every path when I move it". Shown here because nothing
    // else would tell a user the option exists.
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    if (!retcomm::config_launcher_dir(hub.paths.config_path).empty())
        ImGui::TextWrapped(
            "Portable: these roots and the install locations below may be typed relative "
            "-- \"roms\", \"./installed\", \"../shared/saves\" -- and resolve against the "
            "launcher's folder, %s. Every path inside that folder is saved relative to it, so "
            "the whole folder can move to another drive, machine or network share without "
            "re-pointing anything.",
            retcomm::config_launcher_dir(hub.paths.config_path).string().c_str());
    else
        ImGui::TextWrapped(
            "These roots, and the install locations below, may be typed relative -- "
            "\"roms\", \"./bios\", \"../shared/saves\" -- and resolve against %s. Written "
            "that way in config.json they move with the folder, so a setup copied to another "
            "drive or machine needs no re-pointing; a path saved from here is stored "
            "absolute, the rest keep the form they were written in.",
            retcomm::config_relative_base(hub.paths.config_path).string().c_str());
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::TextColored(th.text_muted, "Exclude dirs (comma-separated basenames)");
    if (hub_input_text("##exclude_dirs", hub.settings.exclude_dirs,
                       sizeof(hub.settings.exclude_dirs)))
        hub.settings.dirty = true;

    ImGui::Dummy(ImVec2(0, 10));
    if (accent_button("Save##library_paths", th, ImVec2(160, 0))) {
        std::string err;
        if (!hub.save_settings(&err)) {
            hub.append_log("settings save failed: " + err);
            hub.set_status("Save failed");
        } else {
            hub.show_toast("Saved!");
        }
    }

    ImGui::Dummy(ImVec2(0, 12));
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("GAME INSTALL LOCATIONS");
    ImGui::PopStyleColor();
    ImGui::TextWrapped(
        "Folders that hold installed titles (each contains <game>/releases/…). "
        "Default is Retro's apps/ folder. Add another root (e.g. an external drive) when "
        "you want Install to ask where to put a new game. Existing installs stay where they are.");
    if (ImGui::BeginTable("install_roots", 4,
                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("##def", ImGuiTableColumnFlags_WidthFixed, 56.f);
        ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed, 180.f);
        ImGui::TableSetupColumn("path", ImGuiTableColumnFlags_WidthStretch, 1.f);
        ImGui::TableSetupColumn("##rm", ImGuiTableColumnFlags_WidthFixed, 36.f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < static_cast<int>(hub.settings.install_roots.size()); ++i) {
            auto& row = hub.settings.install_roots[static_cast<size_t>(i)];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::RadioButton("##default_root", &hub.settings.default_install_root_index, i))
                hub.settings.dirty = true;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Default for new installs");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.f);
            if (hub_input_text("##label", row.label, sizeof(row.label)))
                hub.settings.dirty = true;
            ImGui::TableNextColumn();
            {
                const float browse_w = 72.f;
                const float gap = ImGui::GetStyle().ItemSpacing.x;
                const float input_w = ImGui::GetContentRegionAvail().x - browse_w - gap;
                if (input_w > 40.f) ImGui::SetNextItemWidth(input_w);
                if (hub_input_text("##path", row.path, sizeof(row.path)))
                    hub.settings.dirty = true;
                ImGui::SameLine();
                bool busy = false;
                {
                    std::lock_guard<std::mutex> lock(hub.folder_pick_mu);
                    busy = hub.folder_pick_busy;
                }
                ImGui::BeginDisabled(busy);
                if (ImGui::Button("…", ImVec2(browse_w, 0))) {
                    hub.folder_pick_install_index = i;
                    begin_folder_pick(hub, window, FolderPickTarget::InstallRoot, row.path);
                }
                ImGui::EndDisabled();
            }
            ImGui::TableNextColumn();
            if (ImGui::Button("X")) {
                hub.settings.install_roots.erase(hub.settings.install_roots.begin() + i);
                if (hub.settings.default_install_root_index >=
                    static_cast<int>(hub.settings.install_roots.size())) {
                    hub.settings.default_install_root_index =
                        std::max(0, static_cast<int>(hub.settings.install_roots.size()) - 1);
                } else if (hub.settings.default_install_root_index > i) {
                    --hub.settings.default_install_root_index;
                }
                hub.settings.dirty = true;
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (accent_button("Save##install_roots", th, ImVec2(120, 0))) {
        std::string err;
        if (!hub.save_settings(&err)) {
            hub.append_log("settings save failed: " + err);
            hub.set_status("Save failed");
        } else {
            hub.show_toast("Saved!");
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Add Install Location", ImVec2(200, 0)))
        hub.add_install_root_row();

    ImGui::Dummy(ImVec2(0, 12));
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Add ROMs / BIOS / saves, refresh folders, or clean missing files from the Library "
        "button in the top bar.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 10));
    ImGui::Separator();
    if (ImGui::Checkbox("Hide Unowned Catalog Items", &hub.settings.filter_unsupported_titles))
        hub.settings.dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Hide catalog titles that do not have a ROM available — neither on your local ROM "
        "library path nor (when scanned) on RomM. Installed titles stay visible. Save, then "
        "use Install / RomM sync so remote-only matches appear.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 8));
    if (ImGui::Checkbox("Always Check For Updates On Startup",
                        &hub.settings.check_updates_on_startup))
        hub.settings.dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
#if defined(__ANDROID__)
    ImGui::TextWrapped(
        "When enabled, Retro checks for catalog, launcher, and game updates after the hub "
        "starts. Turn off to skip the startup prompt (Check Updates in the menu still works). "
        "Save to apply.");
#else
    ImGui::TextWrapped(
        "When enabled, Retro checks for launcher, toolchain, and game updates after the hub "
        "starts. Turn off to skip the startup prompt (Check Updates in the menu still works). "
        "Save to apply.");
#endif
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 8));
    if (ImGui::Checkbox("Scan For New Games After A Catalog Update",
                        &hub.settings.auto_scan_after_catalog_update))
        hub.settings.dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "When the catalog adds titles, Retro binds them to ROMs you already have using "
        "cached hashes, then scans only the affected platforms for anything still unmatched. "
        "New games show up without pressing Add/Scan Files. Save to apply.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 8));
    if (ImGui::Checkbox("Always Check For Updates Before Game Launch",
                        &hub.settings.check_updates_before_launch))
        hub.settings.dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "When enabled, Play queries GitHub for that title and asks before launching if a newer "
        "release is available. Save to apply.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 10));
    ImGui::TextColored(th.text_muted, "Interface scale");
    {
        struct ScaleChoice {
            const char* label;
            float value;
        };
        static const ScaleChoice kChoices[] = {
            {"Auto (follow display)", 0.f}, {"100%", 1.f},   {"125%", 1.25f}, {"150%", 1.5f},
            {"175%", 1.75f},                {"200%", 2.f},   {"250%", 2.5f},  {"300%", 3.f},
        };
        int cur = -1;
        for (int i = 0; i < IM_ARRAYSIZE(kChoices); ++i) {
            if (std::fabs(hub.settings.ui_scale - kChoices[i].value) < 0.005f) {
                cur = i;
                break;
            }
        }
        // A hand-edited config.json may hold a value the presets do not cover.
        char custom[32];
        std::snprintf(custom, sizeof(custom), "%d%%",
                      static_cast<int>(hub.settings.ui_scale * 100.f + 0.5f));
        ImGui::SetNextItemWidth(240.f);
        if (ImGui::BeginCombo("##ui_scale", cur >= 0 ? kChoices[cur].label : custom)) {
            for (int i = 0; i < IM_ARRAYSIZE(kChoices); ++i) {
                if (ImGui::Selectable(kChoices[i].label, i == cur)) {
                    hub.settings.ui_scale = kChoices[i].value;
                    hub.settings.dirty = true;
                }
            }
            ImGui::EndCombo();
        }
    }
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Size of hub text and controls. Auto follows the desktop's own scaling (Windows "
        "\"Scale and layout\", GNOME/KDE fractional scaling). Applies as soon as you pick it; "
        "Save to keep it.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 10));
    ImGui::TextColored(th.text_muted, "GitHub token (optional)");
    ImGui::SetNextItemWidth(-1);
    if (hub_input_text("##github_token", hub.settings.github_token,
                       sizeof(hub.settings.github_token), ImGuiInputTextFlags_Password))
        hub.settings.dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Optional PAT for api.github.com when downloading release assets (Install / Apply "
        "Update). Catalog, launcher, toolchain, and game *version checks* use github.com and "
        "do not need a token. Use a classic public_repo token or fine-grained Contents read "
        "if you hit API rate limits during downloads. GITHUB_TOKEN / GH_TOKEN in the "
        "environment still overrides this. Save to apply.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 8));
    {
        const bool busy = hub.job_running.load();
        ImGui::BeginDisabled(busy);
        if (ImGui::Button("Find Missing Boxart", ImVec2(200, 0)))
            hub.start_job(HubJob::FetchBoxart, {}, false);
        ImGui::SameLine();
        if (ImGui::Button("Resync All Boxart", ImVec2(200, 0)))
            hub.start_job(HubJob::FetchBoxart, {}, true);
        ImGui::EndDisabled();
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Find Missing downloads covers only for titles with no cached art. "
            "Resync All clears the cover cache and re-downloads every catalog title "
            "(Libretro thumbnails, or RomM when Sync Boxart is enabled).");
        ImGui::PopStyleColor();
    }

    ImGui::Dummy(ImVec2(0, 8));
    {
        const bool busy = hub.job_running.load();
        constexpr float kGap = 8.f;
        const float btn_w = (ImGui::GetContentRegionAvail().x - kGap) * 0.5f;
        ImGui::BeginDisabled(busy);
        if (ImGui::Button("Clean Unlisted Installs…", ImVec2(btn_w, 0))) {
            const size_t n = hub.refresh_orphan_installs();
            if (n == 0) {
                hub.set_status("No installs outside the catalog");
                hub.append_log("Orphan scan: none");
            } else {
                hub.orphan_prompt_pending.store(true);
            }
        }
        ImGui::SameLine(0, kGap);
        if (ImGui::Button("Clean Old Update Files", ImVec2(btn_w, 0)))
            hub.start_job(HubJob::CleanupOldReleases);
        ImGui::EndDisabled();
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Unlisted: remove apps/ installs no longer in the catalog. Old update files: "
            "promote saves/config into the current release, then delete leftover "
            "releases/<old-tag>/ folders.");
        ImGui::PopStyleColor();
    }

    ImGui::Dummy(ImVec2(0, 10));
    if (ImGui::CollapsingHeader("Advanced")) {
#if !defined(__ANDROID__)  // local builds and their caches: nothing builds on the device
        if (ImGui::Checkbox("Auto-clean cmake build directories after install",
                            &hub.settings.auto_clean_build_dirs))
            hub.settings.dirty = true;
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "When enabled, Retro deletes each title's src/current/build/ after a successful "
            "local build to free disk space. Leave off for faster package updates (incremental "
            "Ninja). Save to apply.");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::Checkbox("Auto-prune shared caches after builds", &hub.settings.auto_gc_caches))
            hub.settings.dirty = true;
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Keeps a few recent toolchain/SDK versions, drops unreferenced engine pins, old "
            "release zip downloads, and cmake build/ trees idle longer than the day limit. "
            "Shared ccache lives under the Retro data dir with a size cap.");
        ImGui::PopStyleColor();
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("Keep toolchain versions", &hub.settings.keep_toolchain_versions)) {
            if (hub.settings.keep_toolchain_versions < 1) hub.settings.keep_toolchain_versions = 1;
            hub.settings.dirty = true;
        }
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("Keep SDK versions", &hub.settings.keep_sdk_versions)) {
            if (hub.settings.keep_sdk_versions < 1) hub.settings.keep_sdk_versions = 1;
            hub.settings.dirty = true;
        }
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("Keep orphan engine pins", &hub.settings.keep_orphan_engine_pins)) {
            if (hub.settings.keep_orphan_engine_pins < 0) hub.settings.keep_orphan_engine_pins = 0;
            hub.settings.dirty = true;
        }
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("Idle build keep days", &hub.settings.idle_build_keep_days)) {
            if (hub.settings.idle_build_keep_days < 0) hub.settings.idle_build_keep_days = 0;
            hub.settings.dirty = true;
        }
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("ccache max GiB", &hub.settings.ccache_max_gb)) {
            if (hub.settings.ccache_max_gb < 0) hub.settings.ccache_max_gb = 0;
            hub.settings.dirty = true;
        }
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt("Build jobs (0 = auto)", &hub.settings.build_jobs)) {
            if (hub.settings.build_jobs < 0) hub.settings.build_jobs = 0;
            hub.settings.dirty = true;
        }

        ImGui::Dummy(ImVec2(0, 6));
        {
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (ImGui::Button("Prune shared caches now", ImVec2(-1, 0)))
                hub.start_job(HubJob::CleanupSharedCaches);
            ImGui::EndDisabled();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Runs the same GC as post-build pruning (toolchains, SDKs, engines, release zips, "
            "idle builds). Safe: never deletes Play binaries or generated game C.");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 6));
        {
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (ImGui::Button("Clean all cmake build dirs", ImVec2(-1, 0)))
                hub.start_job(HubJob::CleanupCmakeBuildDirs);
            ImGui::EndDisabled();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Immediately delete cmake build/ trees under every game install's src/ "
            "(Play binary, saves, and generated C are kept). The next Update or Generate & "
            "Rebuild will reconfigure from scratch.");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 10));
        ImGui::Separator();
#endif
        // Use U+26A0 only (no U+FE0F) — variation selectors render as "?" without emoji fonts.
        {
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (danger_button("\xE2\x9A\xA0 Delete All Apps & Save Data \xE2\x9A\xA0", th,
                              ImVec2(-1, 0)))
                ImGui::OpenPopup("Delete everything?###delete_all_apps");
            ImGui::EndDisabled();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Permanently removes every installed game under your install locations, managed "
            "saves under the Game saves root, in-install saves/config, and global platform "
            "Configure prefs. Library ROMs and BIOS dumps are kept.");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 8));
        {
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (danger_button("\xE2\x9A\xA0 Hard Reset Library Settings \xE2\x9A\xA0", th,
                              ImVec2(-1, 0)))
                ImGui::OpenPopup("Hard reset?###hard_reset_library");
            ImGui::EndDisabled();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Wipes library paths, scan databases, and RomM sync settings from config, then "
            "restarts Retro into the first-time setup wizard. Installed games, ROM files, "
            "and BIOS dumps are not deleted.");
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 8));
        {
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (danger_button("\xE2\x9A\xA0 Uninstall All Retro Data \xE2\x9A\xA0", th,
                              ImVec2(-1, 0))) {
                hub.refresh_uninstall_plan();
                hub.uninstall_confirm[0] = '\0';
                ImGui::OpenPopup("Uninstall Retro?###uninstall_retcomm");
            }
            ImGui::EndDisabled();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Removes Retro entirely: the whole Retro data folder (AppData / .local/share "
            "or your custom folder) with every installed game, save, toolchain and cache, plus "
            "the launcher itself. Your ROM library and BIOS folders are the only things kept. "
            "This cannot be undone.");
        ImGui::PopStyleColor();

        if (ImGui::BeginPopupModal("Delete everything?###delete_all_apps", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
            ImGui::TextColored(th.warn, "This cannot be undone.");
            ImGui::TextWrapped(
                "Delete all app installations and clean up save/config data?\n\n"
                "• Every title under configured install locations\n"
                "• Managed files under your Game saves root\n"
                "• Preserved install saves/config and platform Configure prefs\n\n"
                "ROM library and BIOS folders are not deleted.");
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (danger_button("Yes, delete everything", th, ImVec2(220, 0))) {
                hub.start_job(HubJob::DeleteAllAppsAndSaves);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        if (ImGui::BeginPopupModal("Hard reset?###hard_reset_library", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
            ImGui::TextColored(th.warn, "Retro will restart into first-time setup.");
            ImGui::TextWrapped(
                "Hard reset library settings?\n\n"
                "• Deletes config.json (library / BIOS / saves roots, RomM sync)\n"
                "• Clears library-index, bios-index, and RomM ROM index databases\n"
                "• Clears the setup-completed marker\n\n"
                "Installed apps, ROM library files, and BIOS dumps stay on disk.");
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (danger_button("Yes, hard reset & restart", th, ImVec2(240, 0))) {
                hub.start_job(HubJob::HardResetLibrarySettings);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        if (ImGui::BeginPopupModal("Uninstall Retro?###uninstall_retcomm", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 460.f);
            ImGui::TextColored(th.warn,
                               "\xE2\x9A\xA0 This deletes Retro and everything it stores. "
                               "There is no undo. \xE2\x9A\xA0");
            ImGui::TextWrapped(
                "Deleted for good:\n"
                "\xE2\x80\xA2 Every installed game, managed save, toolchain, engine and cache\n"
                "\xE2\x80\xA2 Library / BIOS / RomM settings and every scan database\n"
                "\xE2\x80\xA2 The launcher itself\n\n"
                "Kept: your ROM library folder and BIOS folder, and any install location "
                "outside the Retro data folder.");
            ImGui::Dummy(ImVec2(0, 6));
            ImGui::TextColored(th.text_muted, "Folders that will be deleted:");
            for (const auto& p : hub.uninstall_plan.data_paths)
                ImGui::BulletText("%s", p.string().c_str());
            if (!hub.uninstall_plan.app_note.empty()) {
                ImGui::Dummy(ImVec2(0, 4));
                ImGui::TextColored(th.text_muted, "The app: %s",
                                   hub.uninstall_plan.app_note.c_str());
            }
            ImGui::PopTextWrapPos();

            ImGui::Dummy(ImVec2(0, 10));
            ImGui::TextColored(th.text_muted, "Type UNINSTALL to confirm:");
            ImGui::SetNextItemWidth(240.f);
            hub_input_text("##uninstall_confirm", hub.uninstall_confirm,
                           sizeof(hub.uninstall_confirm));

            ImGui::Dummy(ImVec2(0, 10));
            const bool busy = hub.job_running.load();
            const bool confirmed = std::string(hub.uninstall_confirm) == "UNINSTALL";
            ImGui::BeginDisabled(busy || !confirmed);
            if (danger_button("Yes, uninstall Retro", th, ImVec2(240, 0))) {
                hub.start_job(HubJob::UninstallEverything);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0))) {
                hub.uninstall_confirm[0] = '\0';
                ImGui::CloseCurrentPopup();
            }
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }
    }

    ImGui::Dummy(ImVec2(0, 10));
    if (ImGui::CollapsingHeader("Advanced folder mapping")) {
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Catalog platform slug → folder name(s) under the library / BIOS / saves roots "
            "(e.g. psx → ps, ps1). Most setups can leave the defaults.");
        ImGui::PopStyleColor();
        ImGui::Separator();

        if (ImGui::BeginTable("platform_folders", 3,
                              ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("platform", ImGuiTableColumnFlags_WidthFixed, 120.f);
            ImGui::TableSetupColumn("folders", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("##rm", ImGuiTableColumnFlags_WidthFixed, 36.f);
            ImGui::TableHeadersRow();
            for (int i = 0; i < static_cast<int>(hub.settings.platform_folders.size()); ++i) {
                auto& row = hub.settings.platform_folders[static_cast<size_t>(i)];
                ImGui::PushID(i);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                if (hub_input_text("##plat", row.platform, sizeof(row.platform)))
                    hub.settings.dirty = true;
                ImGui::TableNextColumn();
                if (hub_input_text("##folders", row.folders, sizeof(row.folders)))
                    hub.settings.dirty = true;
                ImGui::TableNextColumn();
                if (ImGui::Button("X")) {
                    hub.settings.platform_folders.erase(hub.settings.platform_folders.begin() + i);
                    hub.settings.dirty = true;
                    ImGui::PopID();
                    break;
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Add platform row")) hub.add_platform_folder_row();
    }

    ImGui::Dummy(ImVec2(0, 12));
    if (accent_button("Save", th, ImVec2(160, 0))) {
        std::string err;
        if (!hub.save_settings(&err)) {
            hub.append_log("settings save failed: " + err);
            hub.set_status("Save failed");
        } else {
            hub.show_toast("Saved!");
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0))) {
        hub.show_settings = false;
        hub.settings.dirty = false;
    }
    if (hub.settings.dirty) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.warn, "unsaved changes");
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(th.text_muted, "%s", hub.paths.config_path.string().c_str());
    ImGui::EndChild();
}

bool draw_setup_path_card(BoxartCache& boxart, const Theme& th, const char* id,
                          const char* title, const char* asset_file, float card_w,
                          float card_h) {
    ImGui::PushID(id);
    // Single layout item so SameLine keeps both cards on one row.
    const ImVec2 card_min = ImGui::GetCursorScreenPos();
    const ImVec2 card_max(card_min.x + card_w, card_min.y + card_h);
    const bool clicked = ImGui::InvisibleButton("##card", ImVec2(card_w, card_h));
    const bool hovered = ImGui::IsItemHovered();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 fill = ImGui::ColorConvertFloat4ToU32(hovered ? th.panel_hovered : th.panel);
    const ImU32 border =
        ImGui::ColorConvertFloat4ToU32(hovered ? th.accent_dim : th.border);
    dl->AddRectFilled(card_min, card_max, fill, th.radius_lg);
    dl->AddRect(card_min, card_max, border, th.radius_lg, 0, hovered ? 2.f : 1.f);
    dl->PushClipRect(ImVec2(card_min.x + 1.f, card_min.y + 1.f),
                     ImVec2(card_max.x - 1.f, card_max.y - 1.f), true);

    const fs::path icon = find_hub_asset_file("setup", asset_file);
    const BoxartTexture* tex =
        icon.empty() ? nullptr : boxart.get(std::string("setup:") + id, icon);
    // Icon over title, centred as one block: the card says which path, the
    // steps after it say what that path does.
    const float pad = 20.f;
    const float gap = 12.f;
    const ImVec2 title_sz = ImGui::CalcTextSize(title);
    const float icon_max = std::min(card_w - pad * 2.f, card_h * 0.5f);
    const float icon_y = card_min.y + (card_h - (icon_max + gap + title_sz.y)) * 0.5f;
    if (tex && tex->gl_id && tex->width > 0 && tex->height > 0) {
        const ImVec2 fit = contain_size(static_cast<float>(tex->width),
                                        static_cast<float>(tex->height), icon_max, icon_max);
        const float ix = card_min.x + (card_w - fit.x) * 0.5f;
        const float iy = icon_y + (icon_max - fit.y) * 0.5f;
        dl->AddImage((ImTextureID)(intptr_t)tex->gl_id, ImVec2(ix, iy),
                     ImVec2(ix + fit.x, iy + fit.y));
    }

    dl->AddText(ImVec2(card_min.x + (card_w - title_sz.x) * 0.5f, icon_y + icon_max + gap),
                ImGui::ColorConvertFloat4ToU32(th.text), title);
    dl->PopClipRect();

    ImGui::PopID();
    return clicked;
}

void draw_setup_wizard(HubModel& hub, BoxartCache& boxart, const Theme& th, SDL_Window* window) {
    if (!hub.show_setup) return;

    ImGui::OpenPopup("Welcome to Retro###setup_wizard");
    constexpr float kWizW = 820.f; // a bit wider so the two path cards can breathe
    constexpr float kWizH = 628.f;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    float target_w = kWizW;
    float target_h = kWizH;
    if (hub.setup_path == SetupPath::Easy && hub.setup_step != 0) {
        // Sparse content — ~30% smaller than the shared wizard size. The
        // Installation Directory step (step 0) is as dense as the Advanced one,
        // so it keeps the full size rather than cramming radios and two paths
        // into the compact window.
        target_w = 780.f * 0.70f;
        target_h = 628.f * 0.70f;
    }
    const float wiz_w = std::min(target_w, vp->WorkSize.x * 0.96f);
    const float wiz_h = std::min(target_h, vp->WorkSize.y * 0.92f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(wiz_w, wiz_h), ImVec2(wiz_w, wiz_h));
    ImGui::SetNextWindowSize(ImVec2(wiz_w, wiz_h), ImGuiCond_Always);
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Welcome to Retro###setup_wizard", nullptr,
                                ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar))
        return;

    // Each step's Back button also answers B / Escape (Android's Back key
    // arrives as Escape), like every other page. Only one step draws per frame.
    auto back_button = [](ImVec2 size) {
        const bool clicked = ImGui::Button("Back", size);
        return clicked || (!ImGui::GetIO().WantTextInput &&
                           (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)));
    };
    auto push_wrap = [&] {
        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + ImGui::GetContentRegionAvail().x);
    };

    // Reserve footer space, then pin action buttons to the bottom-left with padding.
    auto footer_reserve = [&](float warn_h = 0.f) {
        const float gap_above = 24.f;
        const float pad_below = 18.f;
        return gap_above + ImGui::GetFrameHeight() + warn_h + pad_below;
    };
    auto pin_footer_row = [&](float warn_h = 0.f) {
        const float pad_below = 18.f;
        const float pad_left = 6.f; // on top of window padding
        const float row_h = ImGui::GetFrameHeight() + warn_h;
        ImGui::SetCursorPosY(ImGui::GetWindowContentRegionMax().y - pad_below - row_h);
        ImGui::SetCursorPosX(ImGui::GetStyle().WindowPadding.x + pad_left);
    };

    auto advance_to_platform_step = [&]() {
        hub.seed_setup_platform_folders();
        hub.setup_step = 2;
        hub.setup_confirm_create_roots = false;
    };

    if (hub.setup_confirm_create_roots && hub.setup_path == SetupPath::Advanced) {
        const float footer_h = footer_reserve();
        ImGui::BeginChild("##setup_create_roots_body", ImVec2(0.f, -footer_h),
                          ImGuiChildFlags_None);
        push_wrap();
        ImGui::TextWrapped("These folders do not exist yet. Create them now?");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 8));
        for (const auto& p : hub.setup_missing_roots) {
            push_wrap();
            ImGui::BulletText("%s", p.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::EndChild();
        pin_footer_row();
        if (accent_button("Create folders", th, ImVec2(160, 0))) {
            std::string err;
            if (!hub.create_missing_setup_roots(&err)) {
                hub.append_log("setup create roots failed: " + err);
                hub.set_status("Could not create folders");
            } else {
                hub.set_status("Folders created");
                advance_to_platform_step();
            }
        }
        ImGui::SameLine();
        if (back_button(ImVec2(120, 0))) {
            hub.setup_confirm_create_roots = false;
            hub.setup_missing_roots.clear();
        }
        ImGui::EndPopup();
        return;
    }

    if (hub.setup_path == SetupPath::Chooser) {
        // No footer here any more — first-run setup is not skippable, and the
        // two cards are the only way forward. Give them the reclaimed height.
        ImGui::BeginChild("##setup_chooser_body", ImVec2(0.f, -18.f), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar);
        push_wrap();
        ImGui::TextWrapped("How do you want to set up your library?");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 16));

        const float gap = 20.f;
        const float side_pad = 4.f;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + side_pad);
        const float row_w = ImGui::GetContentRegionAvail().x - side_pad;
        const float card_w = (row_w - gap) * 0.5f;
        const float card_h = std::max(240.f, ImGui::GetContentRegionAvail().y - 4.f);
        if (draw_setup_path_card(boxart, th, "easy", "Easy Setup", "setup_easy_rocket.png",
                                 card_w, card_h)) {
            hub.setup_path = SetupPath::Easy;
            hub.setup_step = 0; // Installation Directory, then the game folder.
            hub.seed_data_root_input();
            hub.pending_data_root.clear();
            hub.pending_data_root_change = false;
            hub.apply_suggested_emulation_root(/*overwrite_nonempty=*/false);
            hub.apply_roots_from_emulation_parent();
        }
        ImGui::SameLine(0.f, gap);
        if (draw_setup_path_card(boxart, th, "advanced", "Advanced Setup",
                                 "setup_advanced_wrench.png", card_w, card_h)) {
            hub.setup_path = SetupPath::Advanced;
            hub.setup_step = 0;
            hub.seed_data_root_input();
            hub.apply_suggested_library_roots(/*overwrite_nonempty=*/false);
        }
        ImGui::EndChild();

    } else if (hub.setup_path == SetupPath::Easy && hub.setup_step == 0) {
        // Step 1 of 2 — the install location. Deliberately plainer language than
        // the Advanced wording: "Installation Directory" is what people expect
        // to be asked for, and it has to come first because everything the next
        // step creates lands under it.
        hub.refresh_data_root_plan();
        const bool custom = hub.setup_use_custom_data_root;
        const bool root_ok = !custom || hub.data_root_plan.blocker.empty();
        const float warn_h = root_ok ? 0.f : ImGui::GetTextLineHeightWithSpacing();
        const float footer_h = footer_reserve(warn_h);
        ImGui::BeginChild("##setup_easy_root_body", ImVec2(0.f, -footer_h), ImGuiChildFlags_None);
        push_wrap();
        ImGui::TextWrapped(
            "Step 1 of 2 — Installation Directory. This is where Retro installs itself: "
            "the games it builds, the build tools it downloads, and its caches. It can grow "
            "to tens of GB, so pick a drive with room. Your game files are chosen next and "
            "can live anywhere.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 12));

        bool changed = false;
        if (ImGui::RadioButton("Install to the default location", !custom)) {
            hub.setup_use_custom_data_root = false;
            changed = true;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        push_wrap();
        ImGui::TextWrapped("  %s", retcomm::default_os_data_dir().string().c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::RadioButton("Install to a folder I choose", custom)) {
            hub.setup_use_custom_data_root = true;
            if (hub.data_root_input[0] == '\0' && !hub.exe_dir.empty()) {
                copy_buf(hub.data_root_input, sizeof(hub.data_root_input),
                         (hub.exe_dir / "Retro").string());
            }
            changed = true;
        }
        if (changed) hub.data_root_plan_dirty = true;

        ImGui::Dummy(ImVec2(0, 8));
        ImGui::BeginDisabled(!custom);
        if (path_field_with_browse("Installation Directory", "##setup_easy_data_root",
                                   hub.data_root_input, sizeof(hub.data_root_input), hub, window,
                                   FolderPickTarget::DataRoot, th))
            hub.data_root_plan_dirty = true;
        ImGui::EndDisabled();

        if (custom) {
            const auto& plan = hub.data_root_plan;
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            push_wrap();
            if (plan.blocker.empty()) {
                ImGui::TextWrapped("Retro will be installed in:\n  %s",
                                   plan.to_root.string().c_str());
                if (!plan.note.empty()) {
                    ImGui::Dummy(ImVec2(0, 4));
                    ImGui::TextWrapped("%s", plan.note.c_str());
                }
                if (plan.existing_bytes > 0) {
                    ImGui::Dummy(ImVec2(0, 4));
                    ImGui::TextWrapped("Existing Retro files (%s) move here when you finish.",
                                       human_bytes(plan.existing_bytes).c_str());
                }
            } else {
                ImGui::TextWrapped("Pick a folder Retro can create and write to.");
            }
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            if (!plan.warning.empty()) {
                push_wrap();
                ImGui::TextColored(th.warn, "%s", plan.warning.c_str());
                ImGui::PopTextWrapPos();
            }
        }
        ImGui::EndChild();

        pin_footer_row(warn_h);
        if (back_button(ImVec2(100, 0))) {
            hub.setup_path = SetupPath::Chooser;
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!root_ok);
        if (accent_button("Next", th, ImVec2(120, 0))) {
            const fs::path chosen =
                custom ? hub.data_root_input_path() : fs::path();
            hub.pending_data_root = chosen;
            hub.pending_data_root_change =
                custom ? !(retcomm::using_custom_root(hub.paths) && hub.paths.root == chosen)
                       : retcomm::using_custom_root(hub.paths);
            hub.setup_step = 1;
        }
        ImGui::EndDisabled();
        if (!root_ok) {
            ImGui::TextColored(th.warn, "%s", hub.data_root_plan.blocker.c_str());
        }
    } else if (hub.setup_path == SetupPath::Easy) {
        const bool emu_ok = hub.setup_emulation_root[0] != '\0';
        const float warn_h = emu_ok ? 0.f : ImGui::GetTextLineHeightWithSpacing();
        const float footer_h = footer_reserve(warn_h);
        ImGui::BeginChild("##setup_easy_body", ImVec2(0.f, -footer_h), ImGuiChildFlags_None);
        push_wrap();
        ImGui::TextWrapped(
            "Step 2 of 2 — Choose your Emulation folder. This is where your game files "
            "live, separate from the installation directory. Retro will use …/roms, "
            "…/bios, and …/saves under it, create any that are missing, and seed default "
            "platform folders.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 10));
        if (ImGui::Button("Use ~/Emulation")) {
            hub.apply_suggested_emulation_root(/*overwrite_nonempty=*/true);
            hub.apply_roots_from_emulation_parent();
            hub.set_status("Suggested Emulation folder applied");
        }
        ImGui::Dummy(ImVec2(0, 10));
        if (path_field_with_browse("Emulation folder", "##setup_emulation_root",
                                   hub.setup_emulation_root, sizeof(hub.setup_emulation_root),
                                   hub, window, FolderPickTarget::EmulationRoot, th)) {
            hub.apply_roots_from_emulation_parent();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        push_wrap();
        if (hub.setup_emulation_root[0] != '\0') {
            const fs::path emu(hub.setup_emulation_root);
            const std::string roms = (emu / "roms").string();
            const std::string bios = (emu / "bios").string();
            const std::string saves = (emu / "saves").string();
            ImGui::TextWrapped("Will use:\n  %s\n  %s\n  %s", roms.c_str(), bios.c_str(),
                               saves.c_str());
        } else {
            ImGui::TextWrapped("Pick a parent folder (for example ~/Emulation).");
        }
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::EndChild();

        pin_footer_row(warn_h);
        if (back_button(ImVec2(100, 0))) {
            hub.setup_step = 0; // back to the Installation Directory
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!emu_ok);
        if (accent_button("Finish", th, ImVec2(120, 0))) {
            std::string err;
            if (!hub.finish_easy_setup(&err)) {
                hub.append_log("easy setup failed: " + err);
                hub.set_status("Easy setup failed");
            } else if (hub.pending_data_root_change) {
                // Same as the Advanced path: config, indexes and the setup
                // marker are written under the current root, so they travel
                // with the move. The job relaunches; the scan prompt comes back
                // on the next run.
                hub.append_log("First-time easy setup saved");
                hub.pending_data_root_change = false;
                hub.show_setup_scan_prompt = false;
                hub.start_job(HubJob::MigrateDataRoot);
            } else {
                hub.set_status("Setup complete");
                hub.append_log("First-time easy setup saved");
            }
        }
        ImGui::EndDisabled();
        if (!emu_ok) {
            ImGui::TextColored(th.warn, "Choose an Emulation folder to continue.");
        }
    } else if (hub.setup_step == 0) {
        // Step 1 of 3 — where Retro keeps its own files. This has to come
        // first: everything the later steps create lands under it.
        hub.refresh_data_root_plan();
        const bool custom = hub.setup_use_custom_data_root;
        const bool root_ok = !custom || hub.data_root_plan.blocker.empty();
        const float warn_h = root_ok ? 0.f : ImGui::GetTextLineHeightWithSpacing();
        const float footer_h = footer_reserve(warn_h);
        ImGui::BeginChild("##setup_dataroot_body", ImVec2(0.f, -footer_h), ImGuiChildFlags_None);
        push_wrap();
        ImGui::TextWrapped(
            "Step 1 of 3 — Choose where Retro stores its own files: the build toolchain, "
            "engine sources, installed games, and caches. This can grow to tens of GB, so "
            "put it on a drive with room. Your ROM, BIOS, and saves folders are set next "
            "and can live anywhere.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 12));

        bool changed = false;
        if (ImGui::RadioButton("Use the default location", !custom)) {
            hub.setup_use_custom_data_root = false;
            changed = true;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        push_wrap();
        ImGui::TextWrapped("  %s", retcomm::default_os_data_dir().string().c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::RadioButton("Use a custom folder (portable / another drive)", custom)) {
            hub.setup_use_custom_data_root = true;
            if (hub.data_root_input[0] == '\0' && !hub.exe_dir.empty()) {
                // Sensible portable default: a folder beside the launcher.
                copy_buf(hub.data_root_input, sizeof(hub.data_root_input),
                         (hub.exe_dir / "RetComM-Data").string());
            }
            changed = true;
        }
        if (changed) hub.data_root_plan_dirty = true;

        ImGui::Dummy(ImVec2(0, 8));
        ImGui::BeginDisabled(!custom);
        if (path_field_with_browse("Retro folder", "##setup_data_root", hub.data_root_input,
                                   sizeof(hub.data_root_input), hub, window,
                                   FolderPickTarget::DataRoot, th))
            hub.data_root_plan_dirty = true;
        ImGui::EndDisabled();

        if (custom) {
            const auto& plan = hub.data_root_plan;
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            push_wrap();
            if (plan.blocker.empty()) {
                ImGui::TextWrapped("Will use:\n  %s\n  %s", plan.to_config.string().c_str(),
                                   plan.to_data.string().c_str());
                if (!plan.note.empty()) {
                    ImGui::Dummy(ImVec2(0, 4));
                    ImGui::TextWrapped("%s", plan.note.c_str());
                }
                if (plan.existing_bytes > 0) {
                    ImGui::Dummy(ImVec2(0, 4));
                    ImGui::TextWrapped(
                        "Existing Retro data (%s) will be moved here when you finish.",
                        human_bytes(plan.existing_bytes).c_str());
                }
            } else {
                ImGui::TextWrapped("Pick a folder Retro can create and write to.");
            }
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            if (!plan.warning.empty()) {
                push_wrap();
                ImGui::TextColored(th.warn, "%s", plan.warning.c_str());
                ImGui::PopTextWrapPos();
            }
        }
        ImGui::EndChild();

        pin_footer_row(warn_h);
        if (back_button(ImVec2(100, 0))) {
            hub.setup_path = SetupPath::Chooser;
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!root_ok);
        if (accent_button("Next", th, ImVec2(120, 0))) {
            const fs::path chosen =
                custom ? hub.data_root_input_path() : fs::path();
            hub.pending_data_root = chosen;
            hub.pending_data_root_change =
                custom ? !(retcomm::using_custom_root(hub.paths) && hub.paths.root == chosen)
                       : retcomm::using_custom_root(hub.paths);
            hub.setup_step = 1;
        }
        ImGui::EndDisabled();
        if (!root_ok) {
            ImGui::TextColored(th.warn, "%s", hub.data_root_plan.blocker.c_str());
        }
    } else if (hub.setup_step == 1) {
        const bool library_ok = hub.settings.library_root[0] != '\0';
        const float warn_h = library_ok ? 0.f : ImGui::GetTextLineHeightWithSpacing();
        const float footer_h = footer_reserve(warn_h);
        ImGui::BeginChild("##setup_adv0_body", ImVec2(0.f, -footer_h), ImGuiChildFlags_None);
        push_wrap();
        ImGui::TextWrapped(
            "Step 2 of 3 — Set your ROM library, BIOS, and game-saves folders. Suggested "
            "paths use ~/Emulation/{roms,bios,saves}. Optionally connect RomM for library "
            "sync later.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 8));
        if (ImGui::Button("Use suggested paths")) {
            hub.apply_suggested_library_roots(/*overwrite_nonempty=*/true);
            hub.set_status("Suggested Emulation paths applied");
        }
        ImGui::Dummy(ImVec2(0, 10));

        if (path_field_with_browse("ROM library root", "##setup_library_root",
                                   hub.settings.library_root, sizeof(hub.settings.library_root),
                                   hub, window, FolderPickTarget::LibraryRoot, th))
            hub.settings.dirty = true;
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        push_wrap();
        ImGui::TextWrapped("Required — EmulationStation / RomM-style root (e.g. …/roms).");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 10));
        if (path_field_with_browse("BIOS root", "##setup_bios_root", hub.settings.bios_root,
                                   sizeof(hub.settings.bios_root), hub, window,
                                   FolderPickTarget::BiosRoot, th))
            hub.settings.dirty = true;
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        push_wrap();
        ImGui::TextWrapped("Optional — system BIOS / firmware dumps (e.g. …/bios).");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 10));
        if (path_field_with_browse("Game saves root", "##setup_saves_root",
                                   hub.settings.saves_root, sizeof(hub.settings.saves_root), hub,
                                   window, FolderPickTarget::SavesRoot, th))
            hub.settings.dirty = true;
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        push_wrap();
        ImGui::TextWrapped(
            "Recommended — SRAM / memcard library (e.g. …/saves). RomM sync and launches "
            "quarantine each game under …/<platform>/<title_id>/.");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();

        ImGui::Dummy(ImVec2(0, 14));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::TextColored(th.text_muted, "RomM (optional)");
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        push_wrap();
        ImGui::TextWrapped(
            "Leave blank for local-only. Use a Client API Token from RomM → Administration → "
            "Client API Tokens (Bearer rmm_…).");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::TextColored(th.text_muted, "RomM Instance URL");
        if (hub_input_text("##setup_romm_base_url", hub.romm_settings.base_url,
                           sizeof(hub.romm_settings.base_url)))
            hub.romm_settings.dirty = true;
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::TextColored(th.text_muted, "RomM Client API Key");
        if (hub_input_text("##setup_romm_api_token", hub.romm_settings.api_token,
                           sizeof(hub.romm_settings.api_token), ImGuiInputTextFlags_Password))
            hub.romm_settings.dirty = true;
        ImGui::EndChild();

        pin_footer_row(warn_h);
        if (back_button(ImVec2(100, 0))) {
            hub.setup_step = 0;
            hub.setup_confirm_create_roots = false;
            hub.setup_missing_roots.clear();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!library_ok);
        if (accent_button("Next", th, ImVec2(120, 0))) {
            hub.collect_missing_setup_roots();
            if (!hub.setup_missing_roots.empty()) {
                hub.setup_confirm_create_roots = true;
            } else {
                advance_to_platform_step();
            }
        }
        ImGui::EndDisabled();
        if (!library_ok) {
            ImGui::TextColored(th.warn, "Choose a ROM library folder to continue.");
        }
    } else {
        const float footer_h = footer_reserve();
        // Outer body never scrolls — only the mappings table does.
        ImGui::BeginChild("##setup_adv1_body", ImVec2(0.f, -footer_h), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2(ImGui::GetStyle().ItemSpacing.x, 4.f));
        push_wrap();
        ImGui::PushStyleColor(ImGuiCol_Text, th.text);
        ImGui::TextWrapped(
            "Step 3 of 3 - Assign platform folder mappings.  Platform name is on the left, "
            "and on the right is a list of folder names to search.  Retro will create empty "
            "folders for any platforms that are missing from your library, to import new files "
            "you provide.");
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::Checkbox("Create missing platform folders under roms / bios / saves",
                        &hub.setup_create_platform_folders);

        const float add_row_h = ImGui::GetFrameHeightWithSpacing();
        const float table_h = std::max(120.f, ImGui::GetContentRegionAvail().y - add_row_h);
        ImGui::BeginChild("##setup_platform_table", ImVec2(0, table_h), ImGuiChildFlags_Borders);
        if (ImGui::BeginTable("setup_platform_folders", 3,
                              ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp |
                                  ImGuiTableFlags_ScrollY)) {
            ImGui::TableSetupColumn("platform", ImGuiTableColumnFlags_WidthFixed, 100.f);
            ImGui::TableSetupColumn("folders", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("##rm", ImGuiTableColumnFlags_WidthFixed, 36.f);
            ImGui::TableHeadersRow();
            for (int i = 0; i < static_cast<int>(hub.settings.platform_folders.size()); ++i) {
                auto& row = hub.settings.platform_folders[static_cast<size_t>(i)];
                ImGui::PushID(i);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                if (hub_input_text("##plat", row.platform, sizeof(row.platform)))
                    hub.settings.dirty = true;
                ImGui::TableNextColumn();
                if (hub_input_text("##folders", row.folders, sizeof(row.folders)))
                    hub.settings.dirty = true;
                ImGui::TableNextColumn();
                if (ImGui::Button("X")) {
                    hub.settings.platform_folders.erase(hub.settings.platform_folders.begin() +
                                                        i);
                    hub.settings.dirty = true;
                    ImGui::PopID();
                    break;
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
        if (ImGui::Button("Add platform row")) hub.add_platform_folder_row();
        ImGui::PopStyleVar();
        ImGui::EndChild();

        pin_footer_row();
        if (back_button(ImVec2(100, 0))) {
            hub.setup_step = 1;
        }
        ImGui::SameLine();
        if (accent_button("Finish", th, ImVec2(120, 0))) {
            std::string err;
            if (!hub.save_settings(&err)) {
                hub.append_log("setup save failed: " + err);
                hub.set_status("Setup save failed");
            } else if (hub.setup_create_platform_folders &&
                       !hub.create_setup_platform_folders(&err)) {
                hub.append_log("setup platform folders failed: " + err);
                hub.set_status("Could not create platform folders");
            } else if (!hub.save_romm_settings(&err, /*refresh_boxart=*/false)) {
                hub.append_log("setup RomM save failed: " + err);
                hub.set_status("Setup RomM save failed");
            } else if (!hub.complete_setup(&err)) {
                hub.append_log("setup marker failed: " + err);
                hub.set_status("Setup marker failed");
            } else if (hub.pending_data_root_change) {
                // Config, indexes and the setup marker are all written under the
                // current root by now, so they travel with the move. The job
                // relaunches; the scan prompt comes back on the next run.
                hub.append_log("First-time setup saved");
                hub.pending_data_root_change = false;
                hub.start_job(HubJob::MigrateDataRoot);
            } else {
                hub.set_status("Setup complete");
                hub.append_log("First-time setup saved");
                hub.show_setup_scan_prompt = true;
            }
        }
    }

    ImGui::EndPopup();
}

// Change where Retro keeps config + data. The move itself runs on the job
// thread (HubJob::MigrateDataRoot) and ends in a relaunch.
void draw_data_root_dialog(HubModel& hub, const Theme& th, SDL_Window* window) {
    if (!hub.show_data_root_dialog) return;
    ImGui::OpenPopup("Retro data folder###data_root_dialog");
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(660.f, vp->WorkSize.x * 0.94f), 0),
                             ImGuiCond_Always);
    if (!ImGui::BeginPopupModal("Retro data folder###data_root_dialog", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize))
        return;

    hub.refresh_data_root_plan();
    const auto& plan = hub.data_root_plan;
    const bool to_default = hub.data_root_input[0] == '\0';

    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 620.f);
    ImGui::TextWrapped(
        "Moves the toolchain, engine sources, installed games, and caches. Your ROM, BIOS, "
        "and saves folders are not affected.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 8));
    ImGui::TextColored(th.text_muted, "Current");
    ImGui::TextWrapped("%s", hub.paths.data_dir.string().c_str());

    ImGui::Dummy(ImVec2(0, 8));
    if (path_field_with_browse("New folder", "##data_root_new", hub.data_root_input,
                               sizeof(hub.data_root_input), hub, window,
                               FolderPickTarget::DataRoot, th))
        hub.data_root_plan_dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    if (retcomm::using_custom_root(hub.paths))
        ImGui::TextWrapped("Leave empty to go back to the default (%s).",
                           retcomm::default_os_data_dir().string().c_str());
    else
        ImGui::TextWrapped("Pick a folder on a drive with room — Retro creates "
                           "config/ and data/ inside it.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 10));
    if (!plan.blocker.empty()) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 620.f);
        ImGui::TextColored(th.warn, "%s", plan.blocker.c_str());
        ImGui::PopTextWrapPos();
    } else if (plan.same_as_current) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 620.f);
        ImGui::TextColored(th.text_muted, "%s", plan.note.c_str());
        ImGui::PopTextWrapPos();
    } else {
        ImGui::TextColored(th.text_muted, "New location");
        ImGui::TextWrapped("%s", plan.to_data.string().c_str());
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::TextColored(th.text_muted, "Existing data: %s",
                           human_bytes(plan.existing_bytes).c_str());
        ImGui::Dummy(ImVec2(0, 4));
        int mode = static_cast<int>(hub.data_root_mode);
        ImGui::RadioButton("Move existing data to the new folder", &mode, 0);
        ImGui::RadioButton("Use data already at the new folder", &mode, 1);
        ImGui::RadioButton("Start fresh (old folder left on disk)", &mode, 2);
        hub.data_root_mode = static_cast<retcomm::RootMigrationMode>(mode);
        if (!plan.warning.empty()) {
            ImGui::Dummy(ImVec2(0, 6));
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 620.f);
            ImGui::TextColored(th.warn, "%s", plan.warning.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::TextColored(th.warn, "Retro will restart.");
    }

    ImGui::Dummy(ImVec2(0, 12));
    const bool busy = hub.job_running.load();
    ImGui::BeginDisabled(!plan.blocker.empty() || plan.same_as_current || busy);
    if (accent_button("Continue", th, ImVec2(160, 0))) {
        hub.pending_data_root = to_default ? fs::path()
                                           : hub.data_root_input_path();
        hub.show_data_root_dialog = false;
        hub.start_job(HubJob::MigrateDataRoot);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0))) {
        hub.show_data_root_dialog = false;
        ImGui::CloseCurrentPopup();
    }
    close_modal_on_outside_click();
    ImGui::EndPopup();
}

void draw_setup_scan_prompt(HubModel& hub, const Theme& th) {
    if (!hub.show_setup_scan_prompt) return;
    ImGui::OpenPopup("Scan library?###setup_scan_prompt");
    center_modal_next();
    if (!ImGui::BeginPopupModal("Scan library?###setup_scan_prompt", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize))
        return;

    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
    ImGui::TextWrapped(
        "Folder layout is ready. Scan your library now? This indexes ROMs, BIOS, and save "
        "files (and refreshes the catalog first).");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14));
    if (accent_button("Scan now", th, ImVec2(140, 0))) {
        hub.show_setup_scan_prompt = false;
        hub.job_prefetch_catalog = true;
        hub.start_job(HubJob::ScanRoms);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Not now", ImVec2(120, 0))) {
        hub.show_setup_scan_prompt = false;
        hub.set_status("Setup complete — refresh later from Library");
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void draw_romm_settings_panel(HubModel& hub, const Theme& th) {
    ImGui::BeginChild("romm_settings", ImVec2(0, 0), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("ROMM SYNC SETTINGS");
    ImGui::PopStyleColor();
    ImGui::TextWrapped(
        "Connect to a RomM instance for future sync. Use a Client API Token from "
        "RomM → Administration → Client API Tokens (Bearer rmm_…). No username/password "
        "needed in Retro.");
    ImGui::Separator();

    ImGui::TextColored(th.text_muted, "RomM Instance URL");
    if (hub_input_text("##romm_base_url", hub.romm_settings.base_url,
                       sizeof(hub.romm_settings.base_url)))
        hub.romm_settings.dirty = true;

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::TextColored(th.text_muted, "RomM Client API Key");
    if (hub_input_text("##romm_api_token", hub.romm_settings.api_token,
                       sizeof(hub.romm_settings.api_token), ImGuiInputTextFlags_Password))
        hub.romm_settings.dirty = true;

    ImGui::Dummy(ImVec2(0, 10));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 6));
    if (ImGui::Checkbox("Sync Boxart", &hub.romm_settings.sync_boxart))
        hub.romm_settings.dirty = true;
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    if (hub.romm_settings.sync_boxart)
        ImGui::TextWrapped("On: all covers use RomM (requires URL + API key).");
    else
        ImGui::TextWrapped("Off (default): all covers use Libretro Named_Boxarts.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    if (hub.cfg.romm.enabled())
        ImGui::TextWrapped("Configured: %s", hub.cfg.romm.base_url.c_str());
    else
        ImGui::TextWrapped("Not configured — set a URL and save to enable RomM.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 12));
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "RomM matching is on-demand during Install. Enable Sync Boxart here, then "
        "use Find Missing Boxart in Library Settings to refresh covers.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 12));
    if (accent_button("Save", th, ImVec2(160, 0))) {
        std::string err;
        if (!hub.save_romm_settings(&err)) {
            hub.append_log("RomM settings save failed: " + err);
            hub.set_status("Save failed");
        } else {
            hub.show_toast("Saved!");
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0))) {
        hub.show_romm_settings = false;
        hub.romm_settings.dirty = false;
    }
    if (hub.romm_settings.dirty) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.warn, "unsaved changes");
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(th.text_muted, "%s", hub.paths.config_path.string().c_str());
    ImGui::EndChild();
}

// ---- Settings rows ---------------------------------------------------------
// One row of a platform settings card: the label is pinned to the panel's left
// edge, the control to its right edge. Reading down a card you get a column of
// names and a column of controls, instead of a ragged middle that moves with
// whatever the longest label happens to be.
//
// The caller submits its control immediately after; `ctrl_w` is that control's
// width, and the item width is pre-set so a combo fills it exactly.
// Returns the width the control actually got: a long label on a narrow card
// squeezes it rather than pushing it off the right edge.
float settings_row(const char* label, const Theme& th, float ctrl_w) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(th.text_muted, "%s", label);
    const float right = ImGui::GetWindowContentRegionMax().x;
    ImGui::SameLine();
    const float after = ImGui::GetCursorPosX() + 8.f;
    float w = ctrl_w;
    if (right - after < w) w = (std::max)(56.f, right - after);
    ImGui::SetCursorPosX((std::max)(after, right - w));
    ImGui::SetNextItemWidth(w);
    return w;
}

// Width every dropdown in a settings card shares, so the right edge is a line
// rather than a staircase.
constexpr float kSettingsCtrlW = 190.f;

// Right-aligned checkbox row. The label is the row's, not the checkbox's, so
// `id` must be a "##"-prefixed identifier.
bool settings_checkbox(const char* label, const char* id, const Theme& th, bool* value) {
    settings_row(label, th, ImGui::GetFrameHeight());
    return ImGui::Checkbox(id, value);
}

// Right-aligned dropdown over `count` labels; *value is the chosen index.
bool settings_combo(const char* label, const char* id, const Theme& th,
                    const char* const* items, int count, int* value,
                    float w = kSettingsCtrlW) {
    const int cur = std::clamp(*value, 0, count - 1);
    settings_row(label, th, w);
    bool changed = false;
    if (ImGui::BeginCombo(id, items[cur])) {
        for (int i = 0; i < count; ++i) {
            const bool sel = (i == cur);
            if (ImGui::Selectable(items[i], sel) && i != *value) {
                *value = i;
                changed = true;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

// Right-aligned dropdown over a fixed set of values (window widths, sample
// rates, rewind depths). An off-list *value previews as the first entry but is
// left alone until the user picks something.
bool settings_combo_values(const char* label, const char* id, const Theme& th,
                           const char* const* items, const int* values, int count, int* value,
                           float w = kSettingsCtrlW) {
    int cur = 0;
    for (int i = 0; i < count; ++i)
        if (values[i] == *value) {
            cur = i;
            break;
        }
    settings_row(label, th, w);
    bool changed = false;
    if (ImGui::BeginCombo(id, items[cur])) {
        for (int i = 0; i < count; ++i) {
            const bool sel = (i == cur);
            if (ImGui::Selectable(items[i], sel) && values[i] != *value) {
                *value = values[i];
                changed = true;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

// Two-way dropdown for a setting that is a bool but reads as a choice
// ("Nearest" / "Bilinear"), not as an on/off.
bool settings_combo_bool(const char* label, const char* id, const Theme& th, const char* off_label,
                         const char* on_label, bool* value, float w = kSettingsCtrlW) {
    const char* items[2] = {off_label, on_label};
    int idx = *value ? 1 : 0;
    if (settings_combo(label, id, th, items, 2, &idx, w)) {
        *value = idx != 0;
        return true;
    }
    return false;
}

// Right-aligned binding button (hotkey / pad chord rows).
bool settings_bind_button(const char* label, const Theme& th, const char* text, bool capturing,
                          float w = kSettingsCtrlW) {
    const float got = settings_row(label, th, w);
    if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, th.accent);
    const bool hit = ImGui::Button(text, ImVec2(got, 0));
    if (capturing) ImGui::PopStyleColor();
    return hit;
}

SDL_Gamepad* gamepad_handle_for_id(SDL_JoystickID id);   /* defined below */

// Controller-hotkey capture. Unlike the keyboard path, this commits on RELEASE:
// a chord is several buttons held at once, so sampling the first button-down
// would record "select" every time. Accumulate everything held while the player
// holds it, then commit the union once they let go.
void poll_psx_pad_hotkey_capture(HubModel& hub) {
    auto& draft = hub.psx_settings;
    if (draft.capturing_pad_hotkey < 0) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        draft.capturing_pad_hotkey = -1;
        draft.pad_hotkey_mask = 0;
        return;
    }

    unsigned held = 0;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; ++i) {
            SDL_Gamepad* pad = gamepad_handle_for_id(ids[i]);
            if (!pad) continue;
            // Union across pads: which controller the player grabbed is not
            // something they should have to tell us first.
            for (int b = 0; b < 21; ++b) {
                if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(b)))
                    held |= (1u << b);
            }
        }
        SDL_free(ids);
    }

    if (held) {
        draft.pad_hotkey_mask |= held;
        return;                     // still holding — keep accumulating
    }
    if (!draft.pad_hotkey_mask) return;   // nothing pressed yet

    const unsigned mask = draft.pad_hotkey_mask;
    int value;
    if (mask & (mask - 1)) {              // more than one bit -> a chord
        value = retcomm::PsxPlatformSettings::kPadBindCombo + static_cast<int>(mask);
    } else {                              // single button: 1 + code
        int code = 0;
        while (((mask >> code) & 1u) == 0) ++code;
        value = code + 1;
    }
    switch (draft.capturing_pad_hotkey) {
        case 0: draft.settings.hotkey_pad_rewind = value; break;
        case 1: draft.settings.hotkey_pad_save_state_menu = value; break;
        case 2: draft.settings.hotkey_pad_fast_forward = value; break;
        default: draft.settings.hotkey_pad_fast_forward_toggle = value; break;
    }
    draft.dirty = true;
    draft.capturing_pad_hotkey = -1;
    draft.pad_hotkey_mask = 0;
}

// One frame of keyboard hotkey capture, in the recomp-ui / host_keymap name
// vocabulary ("Ctrl+Alt+Shift+Key"). Returns 1 with `out` filled when a key was
// pressed, -1 when Escape cancelled, 0 while still waiting.
int poll_hotkey_capture_key(std::string& out) {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) return -1;
    for (ImGuiKey key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END;
         key = (ImGuiKey)(key + 1)) {
        if (key == ImGuiKey_LeftCtrl || key == ImGuiKey_RightCtrl || key == ImGuiKey_LeftShift ||
            key == ImGuiKey_RightShift || key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt ||
            key == ImGuiKey_LeftSuper || key == ImGuiKey_RightSuper || key == ImGuiKey_Escape)
            continue;
        if (!ImGui::IsKeyPressed(key, false)) continue;
        std::string name;
        if (ImGui::GetIO().KeyCtrl) name += "Ctrl+";
        if (ImGui::GetIO().KeyAlt) name += "Alt+";
        if (ImGui::GetIO().KeyShift) name += "Shift+";
        const char* kn = ImGui::GetKeyName(key);
        if (!kn || !kn[0]) continue;
        // Match recomp-ui / host_keymap vocabulary for common keys.
        if (std::strcmp(kn, "Enter") == 0) name += "Return";
        else if (std::strcmp(kn, "KeypadEnter") == 0) name += "Keypad Enter";
        else if (std::strncmp(kn, "Keypad", 6) == 0) {
            name += "Keypad ";
            name += (kn + 6);
        } else {
            name += kn;
        }
        out = name;
        return 1;
    }
    return 0;
}

void poll_psx_hotkey_capture(HubModel& hub) {
    auto& draft = hub.psx_settings;
    if (draft.capturing_hotkey < 0 ||
        draft.capturing_hotkey >= retcomm::PsxPlatformSettings::kHotkeyCount)
        return;
    std::string name;
    const int r = poll_hotkey_capture_key(name);
    if (r < 0) {
        draft.capturing_hotkey = -1;
        return;
    }
    if (r > 0) {
        draft.settings.hotkeys[static_cast<size_t>(draft.capturing_hotkey)] = name;
        draft.dirty = true;
        draft.capturing_hotkey = -1;
    }
}

struct HubGamepadOpt {
    char guid[40]{};
    char name[64]{};
    bool live = false;
    SDL_JoystickID id = 0;
};

// SDL3 only emits GAMEPAD_* events for pads that stay open. Keep a small table
// of open handles (same idea as recomp-ui launcher_input_poll).
constexpr int kMaxOpenHubPads = 16;
struct OpenHubPad {
    SDL_JoystickID id = 0;
    SDL_Gamepad* handle = nullptr;
    char guid[64]{};
};
OpenHubPad g_open_pads[kMaxOpenHubPads]{};

bool guid_eq_ci(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        const unsigned char ca = static_cast<unsigned char>(*a++);
        const unsigned char cb = static_cast<unsigned char>(*b++);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return *a == *b;
}

void hub_close_all_gamepads() {
    for (int i = 0; i < kMaxOpenHubPads; ++i) {
        if (g_open_pads[i].handle) SDL_CloseGamepad(g_open_pads[i].handle);
        g_open_pads[i] = {};
    }
}

// Open newly connected pads; close disconnected ones. Call once per frame.
void hub_sync_open_gamepads() {
    bool keep[kMaxOpenHubPads]{};
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (ids) {
        for (int i = 0; i < count; ++i) {
            const SDL_JoystickID id = ids[i];
            int slot = -1;
            for (int j = 0; j < kMaxOpenHubPads; ++j) {
                if (g_open_pads[j].handle && g_open_pads[j].id == id) {
                    slot = j;
                    break;
                }
            }
            if (slot < 0) {
                for (int j = 0; j < kMaxOpenHubPads; ++j) {
                    if (g_open_pads[j].handle) continue;
                    SDL_Gamepad* gp = SDL_OpenGamepad(id);
                    if (!gp) break;
                    g_open_pads[j].handle = gp;
                    g_open_pads[j].id = id;
                    SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), g_open_pads[j].guid,
                                     static_cast<int>(sizeof(g_open_pads[j].guid)));
                    slot = j;
                    break;
                }
            }
            if (slot >= 0) keep[slot] = true;
        }
        SDL_free(ids);
    }
    for (int j = 0; j < kMaxOpenHubPads; ++j) {
        if (!g_open_pads[j].handle || keep[j]) continue;
        SDL_CloseGamepad(g_open_pads[j].handle);
        g_open_pads[j] = {};
    }
}

// Snapshot of pad state when bind capture starts — poll path commits the first
// button/axis that rises above this baseline (covers missed GAMEPAD_* events).
struct CapturePadBaseline {
    bool valid = false;
    SDL_JoystickID id = 0;
    bool buttons[static_cast<int>(SDL_GAMEPAD_BUTTON_COUNT)]{};
    Sint16 axes[static_cast<int>(SDL_GAMEPAD_AXIS_COUNT)]{};
    // Ignore commits until this SDL tick (avoids click/press bleed into capture).
    Uint64 arm_until_ms = 0;
    // Poll debounce: require the same candidate for N frames before committing.
    int debounce_kind = 0; // 1 button, 2 axis
    int debounce_code = -1;
    int debounce_dir = 0;
    int debounce_frames = 0;
};
CapturePadBaseline g_capture_baseline{};
constexpr int kCaptureArmMs = 180;
constexpr int kCapturePollDebounceFrames = 3;
constexpr int kCaptureAxisCommit = 20000;

SDL_Gamepad* gamepad_handle_for_id(SDL_JoystickID id) {
    if (!id) return nullptr;
    SDL_Gamepad* pad = SDL_GetGamepadFromID(id);
    if (pad) return pad;
    for (int i = 0; i < kMaxOpenHubPads; ++i) {
        if (g_open_pads[i].id == id && g_open_pads[i].handle) return g_open_pads[i].handle;
    }
    return nullptr;
}

void snapshot_capture_baseline(SDL_JoystickID id) {
    const Uint64 arm = g_capture_baseline.arm_until_ms;
    g_capture_baseline = {};
    g_capture_baseline.id = id;
    g_capture_baseline.arm_until_ms = arm;
    SDL_Gamepad* pad = gamepad_handle_for_id(id);
    if (!pad) return;
    for (int b = 0; b < static_cast<int>(SDL_GAMEPAD_BUTTON_COUNT); ++b)
        g_capture_baseline.buttons[b] =
            SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(b)) != 0;
    for (int a = 0; a < static_cast<int>(SDL_GAMEPAD_AXIS_COUNT); ++a)
        g_capture_baseline.axes[a] = SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(a));
    g_capture_baseline.valid = true;
}

void clear_capture_baseline() { g_capture_baseline = {}; }

bool capture_armed() {
    return SDL_GetTicks() >= g_capture_baseline.arm_until_ms;
}

void reset_capture_debounce() {
    g_capture_baseline.debounce_kind = 0;
    g_capture_baseline.debounce_code = -1;
    g_capture_baseline.debounce_dir = 0;
    g_capture_baseline.debounce_frames = 0;
}

// PSX slot layout: 0-3 d-pad, 9/11 L2/R2, 16-23 stick directions.
bool slot_is_dpad(int slot) { return slot >= 0 && slot <= 3; }
bool slot_is_stick_dir(int slot) { return slot >= 16 && slot < 24; }
bool slot_is_l2(int slot) { return slot == 9; }
bool slot_is_r2(int slot) { return slot == 11; }

bool is_dpad_button(int button) {
    return button == static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_UP) ||
           button == static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_DOWN) ||
           button == static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_LEFT) ||
           button == static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
}

bool is_stick_axis(int axis) {
    return axis == static_cast<int>(SDL_GAMEPAD_AXIS_LEFTX) ||
           axis == static_cast<int>(SDL_GAMEPAD_AXIS_LEFTY) ||
           axis == static_cast<int>(SDL_GAMEPAD_AXIS_RIGHTX) ||
           axis == static_cast<int>(SDL_GAMEPAD_AXIS_RIGHTY);
}

bool is_trigger_axis(int axis) {
    return axis == static_cast<int>(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) ||
           axis == static_cast<int>(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
}

// Slot 0-3 = Up/Down/Left/Right — require that exact SDL D-pad button so a
// Windows Xbox mis-report of Left as Up cannot store dpup on the Left chip.
int expected_dpad_button(int slot) {
    switch (slot) {
    case 0: return static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_UP);
    case 1: return static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    case 2: return static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    case 3: return static_cast<int>(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    default: return -1;
    }
}

// Slot-aware accept filters — stops triggers/face noise from stealing D-pad binds.
bool capture_accepts_button(int slot, int button) {
    if (button < 0 || button >= static_cast<int>(SDL_GAMEPAD_BUTTON_COUNT)) return false;
    if (slot_is_dpad(slot)) return button == expected_dpad_button(slot);
    if (slot_is_stick_dir(slot)) return is_dpad_button(button); // digital fold remaps
    if (slot_is_l2(slot) || slot_is_r2(slot)) return false; // triggers: axes only
    return !is_dpad_button(button); // face/shoulders — reject stray D-pad edges
}

bool capture_accepts_axis(int slot, int axis) {
    if (axis < 0 || axis >= static_cast<int>(SDL_GAMEPAD_AXIS_COUNT)) return false;
    if (slot_is_dpad(slot)) return false;
    if (slot_is_stick_dir(slot)) return is_stick_axis(axis);
    if (slot_is_l2(slot)) return axis == static_cast<int>(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
    if (slot_is_r2(slot)) return axis == static_cast<int>(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
    // Other digital slots: never bind stick or trigger axes by accident.
    if (is_stick_axis(axis) || is_trigger_axis(axis)) return false;
    return true;
}

// When several D-pad buttons edge at once (diagonal), wait for a single cardinal.
int sole_new_dpad_button(SDL_Gamepad* pad) {
    int hit = -1;
    int n = 0;
    static const SDL_GamepadButton kDpad[] = {
        SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN,
        SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
    };
    for (SDL_GamepadButton b : kDpad) {
        const int bi = static_cast<int>(b);
        const bool now = SDL_GetGamepadButton(pad, b) != 0;
        if (now && !g_capture_baseline.buttons[bi]) {
            ++n;
            hit = bi;
        }
    }
    return n == 1 ? hit : -1;
}

SDL_JoystickID find_live_pad_id(const char* guid); // defined below

// Resolve SDL button/axis name the same way the runtime input.ini parser expects.
void fill_bind_source_string(int kind, int code, int axis_dir, char* out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    if (kind == 1) {
        const char* n = SDL_GetGamepadStringForButton(static_cast<SDL_GamepadButton>(code));
        if (!n || !n[0]) return;
        if (std::strcmp(n, "south") == 0) n = "a";
        else if (std::strcmp(n, "east") == 0) n = "b";
        else if (std::strcmp(n, "west") == 0) n = "x";
        else if (std::strcmp(n, "north") == 0) n = "y";
        std::snprintf(out, cap, "%s", n);
    } else if (kind == 2) {
        const char* n = SDL_GetGamepadStringForAxis(static_cast<SDL_GamepadAxis>(code));
        if (!n || !n[0]) n = "axis";
        std::snprintf(out, cap, "%s%c", n, axis_dir < 0 ? '-' : '+');
    }
}

void append_live_sdl_dpad_hint(SDL_Gamepad* pad, char* out, size_t cap) {
    if (!pad || !out || cap < 8) return;
    char bits[64]{};
    auto add = [&](SDL_GamepadButton b, const char* name) {
        if (!SDL_GetGamepadButton(pad, b)) return;
        if (bits[0]) std::strncat(bits, "+", sizeof(bits) - std::strlen(bits) - 1);
        std::strncat(bits, name, sizeof(bits) - std::strlen(bits) - 1);
    };
    add(SDL_GAMEPAD_BUTTON_DPAD_UP, "up");
    add(SDL_GAMEPAD_BUTTON_DPAD_DOWN, "down");
    add(SDL_GAMEPAD_BUTTON_DPAD_LEFT, "left");
    add(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, "right");
    if (!bits[0]) return;
    const size_t used = std::strlen(out);
    if (used + 16 >= cap) return;
    std::snprintf(out + used, cap - used, "\nSDL D-pad: %s", bits);
}

// True when the bound input.ini source string is currently pressed on `pad`.
bool gamepad_bound_source_pressed(SDL_Gamepad* pad, const char* raw, int deadzone_raw) {
    if (!pad || !raw || !raw[0]) return false;
    char s[48]{};
    std::snprintf(s, sizeof(s), "%s", raw);
    for (char* p = s; *p; ++p) *p = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    if (char* comma = std::strchr(s, ',')) *comma = '\0';

    int dir = 0;
    const size_t n = std::strlen(s);
    if (n >= 2) {
        const char last = s[n - 1];
        const char prev = s[n - 2];
        if ((last == '+' || last == '-') &&
            (std::isalnum(static_cast<unsigned char>(prev)) || prev == '_')) {
            dir = (last == '+') ? +1 : -1;
            s[n - 1] = '\0';
        }
    }

    auto as_btn = [&](SDL_GamepadButton b) {
        return SDL_GetGamepadButton(pad, b) != 0;
    };
    auto as_axis = [&](SDL_GamepadAxis a, int want_dir) {
        const int v = static_cast<int>(SDL_GetGamepadAxis(pad, a));
        const int dz = deadzone_raw > 0 ? deadzone_raw : 8000;
        if (want_dir < 0) return v < -dz;
        return v > dz;
    };

    // Face / legacy aliases first (match runtime parse_controller_source).
    if (std::strcmp(s, "a") == 0 || std::strcmp(s, "south") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_SOUTH);
    if (std::strcmp(s, "b") == 0 || std::strcmp(s, "east") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_EAST);
    if (std::strcmp(s, "x") == 0 || std::strcmp(s, "west") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_WEST);
    if (std::strcmp(s, "y") == 0 || std::strcmp(s, "north") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_NORTH);
    if (std::strcmp(s, "back") == 0 || std::strcmp(s, "view") == 0 || std::strcmp(s, "select") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_BACK);
    if (std::strcmp(s, "start") == 0 || std::strcmp(s, "menu") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_START);
    if (std::strcmp(s, "guide") == 0) return as_btn(SDL_GAMEPAD_BUTTON_GUIDE);
    if (std::strcmp(s, "leftstick") == 0) return as_btn(SDL_GAMEPAD_BUTTON_LEFT_STICK);
    if (std::strcmp(s, "rightstick") == 0) return as_btn(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    if (std::strcmp(s, "leftshoulder") == 0 || std::strcmp(s, "lb") == 0 || std::strcmp(s, "l1") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    if (std::strcmp(s, "rightshoulder") == 0 || std::strcmp(s, "rb") == 0 ||
        std::strcmp(s, "r1") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    if (std::strcmp(s, "dpup") == 0 || std::strcmp(s, "dpadup") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_DPAD_UP);
    if (std::strcmp(s, "dpdown") == 0 || std::strcmp(s, "dpaddown") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    if (std::strcmp(s, "dpleft") == 0 || std::strcmp(s, "dpadleft") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    if (std::strcmp(s, "dpright") == 0 || std::strcmp(s, "dpadright") == 0)
        return as_btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    if (std::strcmp(s, "lefttrigger") == 0 || std::strcmp(s, "lt") == 0 || std::strcmp(s, "l2") == 0)
        return as_axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, dir == 0 ? +1 : dir);
    if (std::strcmp(s, "righttrigger") == 0 || std::strcmp(s, "rt") == 0 ||
        std::strcmp(s, "r2") == 0)
        return as_axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, dir == 0 ? +1 : dir);
    if (std::strcmp(s, "leftx") == 0 && dir != 0) return as_axis(SDL_GAMEPAD_AXIS_LEFTX, dir);
    if (std::strcmp(s, "lefty") == 0 && dir != 0) return as_axis(SDL_GAMEPAD_AXIS_LEFTY, dir);
    if (std::strcmp(s, "rightx") == 0 && dir != 0) return as_axis(SDL_GAMEPAD_AXIS_RIGHTX, dir);
    if (std::strcmp(s, "righty") == 0 && dir != 0) return as_axis(SDL_GAMEPAD_AXIS_RIGHTY, dir);

    const SDL_GamepadButton btn = SDL_GetGamepadButtonFromString(s);
    if (btn != SDL_GAMEPAD_BUTTON_INVALID) return as_btn(btn);
    const SDL_GamepadAxis axis = SDL_GetGamepadAxisFromString(s);
    if (axis != SDL_GAMEPAD_AXIS_INVALID) return as_axis(axis, dir == 0 ? +1 : dir);
    return false;
}

void cancel_psx_bind_capture(HubModel& hub) {
    hub.psx_settings.capturing_bind = -1;
    hub.psx_settings.map_all_active = false;
    hub.psx_settings.map_all_wait_release = false;
    hub.psx_settings.map_all_step = 0;
    clear_capture_baseline();
}

void begin_psx_bind_capture(HubModel& hub, int button, bool is_pad) {
    hub.psx_settings.capturing_bind = button;
    hub.psx_settings.capture_is_pad = is_pad;
    if (!hub.psx_settings.map_all_active) hub.psx_settings.map_all_wait_release = false;
    clear_capture_baseline();
    if (!is_pad) return;
    g_capture_baseline.arm_until_ms = SDL_GetTicks() + static_cast<Uint64>(kCaptureArmMs);
    reset_capture_debounce();
    const int p = hub.psx_settings.configuring_player;
    if (p < 0) return;
    const std::string& guid =
        hub.psx_settings.settings.player_guid[static_cast<size_t>(p)];
    SDL_JoystickID id = find_live_pad_id(guid.c_str());
    if (!id) {
        int live_n = 0;
        SDL_JoystickID only = 0;
        for (int i = 0; i < kMaxOpenHubPads; ++i) {
            if (!g_open_pads[i].handle) continue;
            ++live_n;
            only = g_open_pads[i].id;
        }
        if (live_n == 1) id = only;
    }
    if (id) snapshot_capture_baseline(id);
}

void begin_psx_map_all(HubModel& hub, bool is_pad) {
    hub.psx_settings.map_all_active = true;
    hub.psx_settings.map_all_wait_release = false;
    hub.psx_settings.map_all_step = 0;
    begin_psx_bind_capture(hub, retcomm::psx_pad_map_all_order()[0], is_pad);
}

void advance_psx_map_all(HubModel& hub) {
    auto& d = hub.psx_settings;
    if (!d.map_all_active) return;
    d.map_all_step++;
    if (d.map_all_step >= retcomm::kPsxPadButtonCount) {
        cancel_psx_bind_capture(hub);
        return;
    }
    // Gamepads need a release/rest gate so one press doesn't fill every slot.
    d.map_all_wait_release = d.capture_is_pad;
    begin_psx_bind_capture(hub, retcomm::psx_pad_map_all_order()[d.map_all_step], d.capture_is_pad);
}

SDL_JoystickID find_live_pad_id(const char* guid) {
    if (!guid || !guid[0]) return 0;
    for (int i = 0; i < kMaxOpenHubPads; ++i) {
        if (g_open_pads[i].handle && guid_eq_ci(g_open_pads[i].guid, guid))
            return g_open_pads[i].id;
    }
    // Fallback if sync hasn't run yet this frame.
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (!ids) return 0;
    SDL_JoystickID hit = 0;
    for (int i = 0; i < n; ++i) {
        char g[64]{};
        SDL_GUIDToString(SDL_GetGamepadGUIDForID(ids[i]), g, static_cast<int>(sizeof(g)));
        if (guid_eq_ci(g, guid)) {
            hit = ids[i];
            break;
        }
    }
    SDL_free(ids);
    return hit;
}

bool gamepad_at_rest(SDL_JoystickID id) {
    SDL_Gamepad* pad = gamepad_handle_for_id(id);
    if (!pad) return true;
    for (int b = 0; b < static_cast<int>(SDL_GAMEPAD_BUTTON_COUNT); ++b) {
        if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(b))) return false;
    }
    for (int a = 0; a < static_cast<int>(SDL_GAMEPAD_AXIS_COUNT); ++a) {
        const Sint16 v = SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(a));
        if (v > 8000 || v < -8000) return false;
    }
    return true;
}

// Live pads + remembered GUID profiles (input.ini) + currently assigned slots.
void collect_hub_gamepads(HubModel& hub, std::vector<HubGamepadOpt>& out) {
    out.clear();
    const auto& s = hub.psx_settings.settings;
    auto already = [&](const char* guid) {
        if (!guid || !guid[0]) return true;
        for (const auto& o : out)
            if (guid_eq_ci(o.guid, guid)) return true;
        return false;
    };
    auto push = [&](const char* guid, const char* name, bool live, SDL_JoystickID id) {
        if (!guid || !guid[0] || already(guid)) return;
        HubGamepadOpt o;
        std::snprintf(o.guid, sizeof(o.guid), "%s", guid);
        const char* nm = (name && name[0] && std::strcmp(name, "Gamepad") != 0) ? name : "Controller";
        std::snprintf(o.name, sizeof(o.name), "%s", nm);
        o.live = live;
        o.id = id;
        out.push_back(o);
    };

    const int known = retcomm::psx_pad_binds_known_count(hub.paths);
    for (int i = 0; i < known; ++i) {
        char guid[40]{}, name[64]{};
        if (!retcomm::psx_pad_binds_known_at(hub.paths, i, guid, sizeof(guid), name, sizeof(name)))
            continue;
        push(guid, name, false, 0);
    }

    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (ids) {
        for (int i = 0; i < n; ++i) {
            const SDL_JoystickID id = ids[i];
            char guid_str[64]{};
            SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), guid_str, static_cast<int>(sizeof(guid_str)));
            const char* name = SDL_GetGamepadNameForID(id);
            // Refresh live entry / prefer custom registry name.
            bool found = false;
            for (auto& o : out) {
                if (!guid_eq_ci(o.guid, guid_str)) continue;
                o.live = true;
                o.id = id;
                if (!retcomm::psx_pad_binds_name_is_custom(hub.paths, guid_str) && name && name[0] &&
                    std::strcmp(name, "Gamepad") != 0)
                    std::snprintf(o.name, sizeof(o.name), "%s", name);
                found = true;
                break;
            }
            if (!found) push(guid_str, name, true, id);
        }
        SDL_free(ids);
    }
    for (int p = 0; p < retcomm::PsxPlatformSettings::kMaxPlayers; ++p) {
        if (s.player_src[static_cast<size_t>(p)] != 2) continue;
        const std::string& g = s.player_guid[static_cast<size_t>(p)];
        if (g.empty()) continue;
        char nm[64]{};
        retcomm::psx_pad_binds_name(hub.paths, g, nm, sizeof(nm));
        push(g.c_str(), nm[0] ? nm : "Controller", false, 0);
    }
}

const char* psx_player_src_preview(const retcomm::PsxPlatformSettings& s, int p,
                                   const std::vector<HubGamepadOpt>& pads) {
    const int src = std::clamp(s.player_src[static_cast<size_t>(p)], 0, 2);
    if (src == 0) return "None";
    if (src == 1) return "Keyboard";
    const std::string& guid = s.player_guid[static_cast<size_t>(p)];
    if (guid.empty()) return "Gamepad";
    for (const auto& pad : pads) {
        if (guid == pad.guid) return pad.name;
    }
    return guid.c_str();
}

void assign_psx_player_source(HubModel& hub, int p, int src, const char* guid, const char* name,
                              bool* dirty) {
    auto& s = hub.psx_settings.settings;
    s.player_src[static_cast<size_t>(p)] = src;
    if (src == 1) {
        s.player_guid[static_cast<size_t>(p)].clear();
        s.player_mode[static_cast<size_t>(p)] = 2; // digital default for keyboard
    } else if (src == 2 && guid && guid[0]) {
        s.player_guid[static_cast<size_t>(p)] = guid;
        retcomm::psx_pad_binds_remember(hub.paths, guid, name ? name : "Controller", -1);
        const int dz = retcomm::psx_pad_binds_deadzone(hub.paths, guid);
        s.player_deadzone[static_cast<size_t>(p)] =
            std::clamp((dz * 32767 + 50) / 100, 0, 32767);
        // Default DualShock/analog only when unset — do not clobber an explicit
        // digital/analog choice (re-selecting the same pad used to wipe digital).
        if (s.player_mode[static_cast<size_t>(p)] != 1 &&
            s.player_mode[static_cast<size_t>(p)] != 2)
            s.player_mode[static_cast<size_t>(p)] = 1;
    } else {
        s.player_guid[static_cast<size_t>(p)].clear();
    }
    *dirty = true;
}

void draw_psx_player_source_combo(HubModel& hub, int p, const std::vector<HubGamepadOpt>& pads,
                                  bool* dirty) {
    auto& s = hub.psx_settings.settings;
    const char* preview = psx_player_src_preview(s, p, pads);
    ImGui::SetNextItemWidth(-1.f);
    if (!ImGui::BeginCombo("##src", preview)) return;

    if (ImGui::Selectable("None", s.player_src[static_cast<size_t>(p)] == 0))
        assign_psx_player_source(hub, p, 0, nullptr, nullptr, dirty);
    if (ImGui::Selectable("Keyboard", s.player_src[static_cast<size_t>(p)] == 1))
        assign_psx_player_source(hub, p, 1, nullptr, nullptr, dirty);

    if (pads.empty()) {
        ImGui::BeginDisabled();
        ImGui::Selectable("(no gamepad connected)");
        ImGui::EndDisabled();
    } else {
        for (const auto& pad : pads) {
            bool claimed = false;
            for (int o = 0; o < retcomm::PsxPlatformSettings::kMaxPlayers; ++o) {
                if (o == p) continue;
                if (s.player_src[static_cast<size_t>(o)] == 2 &&
                    s.player_guid[static_cast<size_t>(o)] == pad.guid) {
                    claimed = true;
                    break;
                }
            }
            char label[96];
            if (pad.live)
                std::snprintf(label, sizeof(label), "%s", pad.name);
            else
                std::snprintf(label, sizeof(label), "%s (disconnected)", pad.name);
            const bool sel = s.player_src[static_cast<size_t>(p)] == 2 &&
                             s.player_guid[static_cast<size_t>(p)] == pad.guid;
            if (claimed) ImGui::BeginDisabled();
            if (ImGui::Selectable(label, sel) && !claimed)
                assign_psx_player_source(hub, p, 2, pad.guid, pad.name, dirty);
            if (claimed) ImGui::EndDisabled();
        }
    }
    ImGui::EndCombo();
}

// Overlay chips — normalized centers on the stylized PS1 pad art
// (assets/controllers/pad_analog.png / pad_digital.png).
struct PsxPadHit {
    int button;
    float nx, ny;
};

// Short labels drawn on chips (binding string goes in the tooltip).
const char* psx_pad_chip_label(int b) {
    static const char* k[] = {
        "U",    "D",    "L",    "R",     // d-pad
        "Tri",  "Cir",  "Cro",  "Sq",    // face
        "L1",   "L2",   "R1",   "R2",    // shoulders
        "L3",   "R3",   "Start", "Select",
        "LS^",  "LSv",  "LS<",  "LS>",   // left stick
        "RS^",  "RSv",  "RS<",  "RS>",   // right stick
    };
    if (b < 0 || b >= retcomm::kPsxPadButtonCount) return "?";
    return k[b];
}

const PsxPadHit* psx_pad_hits(int* count) {
    // Exact centers from the procedural flat-retro pad art (720x400).
    // D-pad / stick dirs are pushed out from the art centers so chips don't overlap
    // after the UV crop zoom (chips are wider than the physical buttons).
    static const PsxPadHit kHits[] = {
        {9, 0.274f, 0.257f},  // L2
        {8, 0.268f, 0.302f},  // L1
        {11, 0.726f, 0.257f}, // R2
        {10, 0.733f, 0.302f}, // R1
        {0, 0.311f, 0.438f},  // Up
        {1, 0.311f, 0.572f},  // Down
        {2, 0.2665f, 0.505f},  // Left
        {3, 0.355f, 0.505f},  // Right
        {4, 0.689f, 0.421f},  // Triangle
        {5, 0.736f, 0.505f},  // Circle
        {6, 0.689f, 0.589f},  // Cross
        {7, 0.642f, 0.505f},  // Square
        {15, 0.447f, 0.520f}, // Select
        {14, 0.553f, 0.520f}, // Start
        {16, 0.409f, 0.610f}, // LS Up
        {17, 0.409f, 0.740f}, // LS Down
        {18, 0.350f, 0.675f}, // LS Left
        {19, 0.468f, 0.675f}, // LS Right
        {12, 0.409f, 0.675f}, // L3
        {20, 0.591f, 0.610f}, // RS Up
        {21, 0.591f, 0.740f}, // RS Down
        {22, 0.532f, 0.675f}, // RS Left
        {23, 0.650f, 0.675f}, // RS Right
        {13, 0.591f, 0.675f}, // R3
    };
    *count = static_cast<int>(sizeof(kHits) / sizeof(kHits[0]));
    return kHits;
}

bool poll_psx_bind_capture(HubModel& hub, const SDL_Event& e) {
    auto& d = hub.psx_settings;
    if (d.configuring_player < 0) return false;
    if (d.capturing_bind < 0 && !d.map_all_active) return false;

    if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) {
        cancel_psx_bind_capture(hub);
        return true;
    }

    const int p = d.configuring_player;
    const auto& s = d.settings;
    const bool is_pad = d.capture_is_pad;

    if (!is_pad) {
        if (e.type != SDL_EVENT_KEY_DOWN || e.key.repeat) return true;
        if (d.capturing_bind < 0) return true;
        retcomm::psx_keybinds_set_scancode(hub.paths, p, d.capturing_bind,
                                           static_cast<int>(e.key.scancode));
        d.dirty = true;
        if (d.map_all_active) advance_psx_map_all(hub);
        else cancel_psx_bind_capture(hub);
        return true;
    }

    const std::string& guid = s.player_guid[static_cast<size_t>(p)];
    SDL_JoystickID want = find_live_pad_id(guid.c_str());
    // If GUID lookup failed but exactly one pad is open, accept that device so
    // mapping still works across GUID string quirks.
    if (!want) {
        int live_n = 0;
        SDL_JoystickID only = 0;
        for (int i = 0; i < kMaxOpenHubPads; ++i) {
            if (!g_open_pads[i].handle) continue;
            ++live_n;
            only = g_open_pads[i].id;
        }
        if (live_n == 1) want = only;
    }
    auto from_selected = [&](SDL_JoystickID which) {
        if (!want) return false;
        return which == want;
    };

    auto try_clear_release = [&](SDL_JoystickID which) {
        if (!d.map_all_wait_release) return;
        if (!from_selected(which)) return;
        if (gamepad_at_rest(which)) {
            d.map_all_wait_release = false;
            snapshot_capture_baseline(which);
            reset_capture_debounce();
        }
    };

    auto commit = [&](int kind, int code, int axis_dir) {
        char src[48]{};
        fill_bind_source_string(kind, code, axis_dir, src, sizeof(src));
        if (src[0])
            retcomm::psx_pad_binds_set_source(hub.paths, guid, d.capturing_bind, src);
        else
            retcomm::psx_pad_binds_set(hub.paths, guid, d.capturing_bind, kind, code, axis_dir);
        retcomm::psx_pad_binds_remember(hub.paths, guid, "", -1);
        d.dirty = true;
        reset_capture_debounce();
        if (d.map_all_active) advance_psx_map_all(hub);
        else cancel_psx_bind_capture(hub);
    };

    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        if (d.map_all_wait_release) {
            try_clear_release(e.gbutton.which);
            return true;
        }
        if (!capture_armed()) return true;
        if (d.capturing_bind >= 0 && from_selected(e.gbutton.which)) {
            const int btn = static_cast<int>(e.gbutton.button);
            if (capture_accepts_button(d.capturing_bind, btn)) commit(1, btn, 0);
        }
        return true;
    }
    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        try_clear_release(e.gbutton.which);
        return true;
    }
    if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        if (!from_selected(e.gaxis.which)) return true;
        if (d.map_all_wait_release) {
            try_clear_release(e.gaxis.which);
            return true;
        }
        if (!capture_armed()) return true;
        if (d.capturing_bind < 0) return true;
        const int val = static_cast<int>(e.gaxis.value);
        if (val < kCaptureAxisCommit && val > -kCaptureAxisCommit) return true;
        const int axis = static_cast<int>(e.gaxis.axis);
        if (!capture_accepts_axis(d.capturing_bind, axis)) return true;
        commit(2, axis, val > 0 ? 1 : -1);
        return true;
    }
    return true; // swallow while capturing
}

// Poll-based capture fallback: commit after debounce when a filtered candidate
// rises above the baseline (covers missed GAMEPAD_* events).
void tick_psx_bind_capture_poll(HubModel& hub) {
    auto& d = hub.psx_settings;
    if (d.configuring_player < 0) return;
    if (!d.capture_is_pad) return;
    if (d.capturing_bind < 0 && !d.map_all_active) return;

    const int p = d.configuring_player;
    const std::string& guid = d.settings.player_guid[static_cast<size_t>(p)];
    SDL_JoystickID want = find_live_pad_id(guid.c_str());
    if (!want) {
        int live_n = 0;
        SDL_JoystickID only = 0;
        for (int i = 0; i < kMaxOpenHubPads; ++i) {
            if (!g_open_pads[i].handle) continue;
            ++live_n;
            only = g_open_pads[i].id;
        }
        if (live_n == 1) want = only;
    }
    if (!want) return;

    if (d.map_all_wait_release) {
        if (gamepad_at_rest(want)) {
            d.map_all_wait_release = false;
            snapshot_capture_baseline(want);
            reset_capture_debounce();
        }
        return;
    }
    if (d.capturing_bind < 0) return;
    if (!capture_armed()) return;

    SDL_Gamepad* pad = gamepad_handle_for_id(want);
    if (!pad) return;
    if (!g_capture_baseline.valid || g_capture_baseline.id != want)
        snapshot_capture_baseline(want);

    const int slot = d.capturing_bind;

    auto commit = [&](int kind, int code, int axis_dir) {
        char src[48]{};
        fill_bind_source_string(kind, code, axis_dir, src, sizeof(src));
        if (src[0])
            retcomm::psx_pad_binds_set_source(hub.paths, guid, d.capturing_bind, src);
        else
            retcomm::psx_pad_binds_set(hub.paths, guid, d.capturing_bind, kind, code, axis_dir);
        retcomm::psx_pad_binds_remember(hub.paths, guid, "", -1);
        d.dirty = true;
        reset_capture_debounce();
        if (d.map_all_active) advance_psx_map_all(hub);
        else cancel_psx_bind_capture(hub);
    };

    auto note_candidate = [&](int kind, int code, int axis_dir) {
        if (g_capture_baseline.debounce_kind == kind && g_capture_baseline.debounce_code == code &&
            g_capture_baseline.debounce_dir == axis_dir) {
            g_capture_baseline.debounce_frames++;
        } else {
            g_capture_baseline.debounce_kind = kind;
            g_capture_baseline.debounce_code = code;
            g_capture_baseline.debounce_dir = axis_dir;
            g_capture_baseline.debounce_frames = 1;
        }
        if (g_capture_baseline.debounce_frames >= kCapturePollDebounceFrames)
            commit(kind, code, axis_dir);
    };

    // D-pad slots: only the expected cardinal (reject diagonals / Up-as-Left).
    if (slot_is_dpad(slot)) {
        const int expect = expected_dpad_button(slot);
        const int sole = sole_new_dpad_button(pad);
        if (sole >= 0 && sole == expect) note_candidate(1, sole, 0);
        else reset_capture_debounce();
        return;
    }

    int cand_kind = 0, cand_code = -1, cand_dir = 0;
    int cand_n = 0;

    for (int b = 0; b < static_cast<int>(SDL_GAMEPAD_BUTTON_COUNT); ++b) {
        if (!capture_accepts_button(slot, b)) continue;
        const bool now = SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(b)) != 0;
        if (now && !g_capture_baseline.buttons[b]) {
            ++cand_n;
            cand_kind = 1;
            cand_code = b;
            cand_dir = 0;
        }
    }
    for (int a = 0; a < static_cast<int>(SDL_GAMEPAD_AXIS_COUNT); ++a) {
        if (!capture_accepts_axis(slot, a)) continue;
        const int val = static_cast<int>(SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(a)));
        if (val < kCaptureAxisCommit && val > -kCaptureAxisCommit) continue;
        const int base = static_cast<int>(g_capture_baseline.axes[a]);
        if (std::abs(base) >= kCaptureAxisCommit) continue;
        ++cand_n;
        cand_kind = 2;
        cand_code = a;
        cand_dir = val > 0 ? 1 : -1;
    }

    if (cand_n == 1) note_candidate(cand_kind, cand_code, cand_dir);
    else reset_capture_debounce();
}

void draw_psx_mapping_panel(HubModel& hub, const Theme& th, int p, bool is_pad,
                            const std::string& guid, BoxartCache& boxart) {
    auto& d = hub.psx_settings;
    const bool digital = hub.psx_settings.settings.player_mode[static_cast<size_t>(p)] == 2;
    fs::path art = find_hub_asset_file("controllers", digital ? "pad_digital.png" : "pad_analog.png");
    if (art.empty())
        art = find_hub_asset_file("controllers", digital ? "pad_digital.tga" : "pad_analog.tga");
    const BoxartTexture* tex =
        art.empty() ? nullptr
                    : boxart.get(digital ? "psx:pad_digital" : "psx:pad_analog", art);

    ImGui::BeginChild("psx_map_panel", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::TextColored(th.text_muted, is_pad ? "GAMEPAD BINDINGS" : "KEYBOARD BINDINGS");
    if (is_pad && !digital) {
        ImGui::TextColored(th.text_muted,
                           "Analog mode: D-pad folds onto the left stick. Chips light when the "
                           "bound control is pressed.");
    } else if (is_pad) {
        ImGui::TextColored(th.text_muted,
                           "Chips light when the bound control is pressed — verify each bind.");
    }
    ImGui::Separator();

    // Footer inside the panel: status only — action buttons live on the modal bar.
    const float status_reserve = (d.capturing_bind >= 0) ? 28.f : 8.f;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float avail_h = std::max(260.f, ImGui::GetContentRegionAvail().y - status_reserve);

    // pad_*.png is 720x400 with large empty margins around the silhouette. Zoom the
    // UV rect to the controller content so the panel isn't mostly letterbox.
    // Hit coords (psx_pad_hits) are normalized in the full 720x400 canvas.
    constexpr float kCropU0 = 0.105f;
    constexpr float kCropV0 = 0.175f;
    constexpr float kCropU1 = 0.895f;
    constexpr float kCropV1 = 0.865f;
    const float crop_w = kCropU1 - kCropU0;
    const float crop_h = kCropV1 - kCropV0;
    const float full_aspect = (tex && tex->width > 0 && tex->height > 0)
                                  ? (static_cast<float>(tex->width) / static_cast<float>(tex->height))
                                  : (720.f / 400.f);
    const float aspect = full_aspect * (crop_w / std::max(0.01f, crop_h));

    // Fill the panel — thin edge pad, then center any leftover on the short axis.
    constexpr float kEdgePad = 4.f;
    float img_w = std::max(1.f, avail_w - kEdgePad * 2.f);
    float img_h = img_w / aspect;
    if (img_h > avail_h - kEdgePad * 2.f) {
        img_h = std::max(1.f, avail_h - kEdgePad * 2.f);
        img_w = img_h * aspect;
    }
    const float ox = (avail_w - img_w) * 0.5f;
    const float oy = (avail_h - img_h) * 0.5f;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float img_x = origin.x + ox;
    const float img_y = origin.y + oy;

    // Reserve the full available area so the child layout matches the painted art.
    ImGui::Dummy(ImVec2(avail_w, avail_h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (tex && tex->gl_id) {
        dl->AddImage((ImTextureID)(intptr_t)tex->gl_id, ImVec2(img_x, img_y),
                     ImVec2(img_x + img_w, img_y + img_h), ImVec2(kCropU0, kCropV0),
                     ImVec2(kCropU1, kCropV1));
    } else {
        dl->AddRectFilled(ImVec2(img_x, img_y), ImVec2(img_x + img_w, img_y + img_h),
                          ImGui::ColorConvertFloat4ToU32(th.control));
        dl->AddText(ImVec2(img_x + 12.f, img_y + 12.f),
                    ImGui::ColorConvertFloat4ToU32(th.warn),
                    art.empty() ? "pad art missing (assets/controllers)" : "pad art failed to load");
    }

    int hit_n = 0;
    const PsxPadHit* hits = psx_pad_hits(&hit_n);
    // Scale chips with the on-screen pad (cropped reference width ~570px at 720 source).
    const float ui_scale = std::clamp(img_w / 570.f, 0.95f, 2.1f);
    const float chip_w = 44.f * ui_scale;
    const float chip_h = 16.f * ui_scale;

    SDL_Gamepad* live_pad = nullptr;
    int live_dz = 8000;
    if (is_pad && !guid.empty()) {
        const SDL_JoystickID id = find_live_pad_id(guid.c_str());
        live_pad = gamepad_handle_for_id(id);
        live_dz = (retcomm::psx_pad_binds_deadzone(hub.paths, guid) * 32767 + 50) / 100;
        if (live_dz < 1) live_dz = 8000;
    }
    int kb_nkeys = 0;
    const bool* kb_keys = is_pad ? nullptr : SDL_GetKeyboardState(&kb_nkeys);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.f * ui_scale, 0.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.f * ui_scale);
    ImGui::SetWindowFontScale(0.78f * ui_scale);
    for (int i = 0; i < hit_n; ++i) {
        const int b = hits[i].button;
        if (digital && b >= 16) continue;
        char bound[48]{};
        if (is_pad)
            retcomm::psx_pad_binds_label(hub.paths, guid, b, bound, sizeof(bound));
        else
            retcomm::psx_keybinds_label(hub.paths, p, b, bound, sizeof(bound));

        bool live_pressed = false;
        if (is_pad && live_pad && bound[0] && std::strcmp(bound, "(unbound)") != 0) {
            live_pressed = gamepad_bound_source_pressed(live_pad, bound, live_dz);
        } else if (!is_pad && kb_keys) {
            const int sc = retcomm::psx_keybinds_get_scancode(hub.paths, p, b);
            if (sc > 0 && sc < kb_nkeys) live_pressed = kb_keys[sc] != 0;
        }

        const float cx = img_x + ((hits[i].nx - kCropU0) / crop_w) * img_w;
        const float cy = img_y + ((hits[i].ny - kCropV0) / crop_h) * img_h;
        ImGui::SetCursorScreenPos(ImVec2(cx - chip_w * 0.5f, cy - chip_h * 0.5f));
        ImGui::PushID(b);
        const bool capturing = d.capturing_bind == b;
        char btn[64];
        if (capturing && d.map_all_wait_release)
            std::snprintf(btn, sizeof(btn), "…");
        else if (capturing)
            std::snprintf(btn, sizeof(btn), "[%s]", psx_pad_chip_label(b));
        else
            std::snprintf(btn, sizeof(btn), "%s", psx_pad_chip_label(b));

        if (capturing)
            ImGui::PushStyleColor(ImGuiCol_Button, th.accent);
        else if (live_pressed)
            ImGui::PushStyleColor(ImGuiCol_Button, th.good_button);
        else
            ImGui::PushStyleColor(ImGuiCol_Button,
                                 ImVec4(th.control.x, th.control.y, th.control.z, 0.88f));
        if (ImGui::Button(btn, ImVec2(chip_w, chip_h))) {
            d.map_all_active = false;
            d.map_all_wait_release = false;
            begin_psx_bind_capture(hub, b, is_pad);
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            char tip[160]{};
            std::snprintf(tip, sizeof(tip), "%s\nBound: %s%s", retcomm::psx_pad_button_label(b),
                          bound[0] ? bound : "(unbound)", live_pressed ? "\n(pressed)" : "");
            if (live_pad) append_live_sdl_dpad_hint(live_pad, tip, sizeof(tip));
            ImGui::SetTooltip("%s", tip);
        }
        ImGui::PopID();
    }
    ImGui::SetWindowFontScale(1.f);
    ImGui::PopStyleVar(2);

    ImGui::SetCursorScreenPos(ImVec2(origin.x, img_y + img_h + 6.f));
    ImGui::Dummy(ImVec2(avail_w, 0));
    if (d.capturing_bind >= 0) {
        if (d.map_all_wait_release)
            ImGui::TextColored(th.warn, "Release controls… (Esc cancels%s)",
                               d.map_all_active ? " — Auto Map" : "");
        else
            ImGui::TextColored(th.warn, "Map an input to %s (Esc cancels%s)",
                               retcomm::psx_pad_button_label(d.capturing_bind),
                               d.map_all_active ? " — Auto Map" : "");
    }
    ImGui::EndChild();
}

void draw_psx_configure_modal(HubModel& hub, const Theme& th, const std::vector<HubGamepadOpt>& pads,
                              BoxartCache& boxart) {
    auto& draft = hub.psx_settings;
    if (draft.configuring_player < 0 ||
        draft.configuring_player >= retcomm::PsxPlatformSettings::kMaxPlayers)
        return;
    const int p = draft.configuring_player;
    auto& s = draft.settings;
    bool dirty = false;

    char title[48];
    std::snprintf(title, sizeof(title), "CONTROLLER - PLAYER %d", p + 1);
    ImGui::OpenPopup("##psx_pad_cfg");
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(1100.f, vp->WorkSize.x * 0.96f),
                                    std::min(860.f, vp->WorkSize.y * 0.94f)),
                             ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##psx_pad_cfg", nullptr, ImGuiWindowFlags_None)) {
        ImGui::TextColored(th.accent, "%s", title);
        ImGui::SameLine();
        {
            const float close_w = 80.f;
            ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - close_w);
            if (ImGui::Button("Close", ImVec2(close_w, 0))) {
                cancel_psx_bind_capture(hub);
                draft.configuring_player = -1;
                draft.rename_open = false;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::Separator();
        ImGui::PushID(p);

        const bool is_pad =
            s.player_src[static_cast<size_t>(p)] == 2 && !s.player_guid[static_cast<size_t>(p)].empty();
        const bool is_kb = s.player_src[static_cast<size_t>(p)] == 1;
        if (is_kb) s.player_mode[static_cast<size_t>(p)] = 2;

        // Two-row table keeps labels and controls on the same baselines across columns.
        if (ImGui::BeginTable("psx_cfg_top", 3,
                              ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings)) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextColored(th.text_muted, "Input source");
            ImGui::TableNextColumn();
            ImGui::TextColored(th.text_muted, "Pad mode");
            ImGui::TableNextColumn();
            ImGui::TextColored(th.text_muted, "Deadzone");

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            draw_psx_player_source_combo(hub, p, pads, &dirty);

            ImGui::TableNextColumn();
            {
                static const char* kModes[] = {"Analog (DualShock)", "Digital (D-Pad)"};
                int mode_idx = s.player_mode[static_cast<size_t>(p)] == 2 ? 1 : 0;
                if (is_kb) ImGui::BeginDisabled();
                ImGui::SetNextItemWidth(-1.f);
                if (ImGui::BeginCombo("##pmode", kModes[mode_idx])) {
                    for (int m = 0; m < 2; ++m) {
                        const bool sel = m == mode_idx;
                        if (ImGui::Selectable(kModes[m], sel) && m != mode_idx) {
                            s.player_mode[static_cast<size_t>(p)] = m == 1 ? 2 : 1;
                            dirty = true;
                        }
                        if (sel) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                if (is_kb) {
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        ImGui::SetTooltip("Keyboard seats use digital mode.");
                    ImGui::EndDisabled();
                }
            }

            ImGui::TableNextColumn();
            {
                int pct = 0;
                if (is_pad)
                    pct = retcomm::psx_pad_binds_deadzone(hub.paths,
                                                         s.player_guid[static_cast<size_t>(p)]);
                else
                    pct = (s.player_deadzone[static_cast<size_t>(p)] * 100 + 32767 / 2) / 32767;
                pct = std::clamp(pct, 0, 100);
                ImGui::SetNextItemWidth(-1.f);
                if (ImGui::SliderInt("##dz", &pct, 0, 50, "%d%%")) {
                    s.player_deadzone[static_cast<size_t>(p)] =
                        std::clamp((pct * 32767 + 50) / 100, 0, 32767);
                    if (is_pad)
                        retcomm::psx_pad_binds_set_deadzone(
                            hub.paths, s.player_guid[static_cast<size_t>(p)], pct);
                    dirty = true;
                }
            }
            ImGui::EndTable();
        }
        ImGui::Dummy(ImVec2(0, 6));

        if (draft.rename_open) ImGui::OpenPopup("Rename Profile");
        if (ImGui::BeginPopupModal("Rename Profile", &draft.rename_open,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Display name for this gamepad profile:");
            ImGui::SetNextItemWidth(320.f);
            const bool enter = hub_input_text("##rename_pad", draft.rename_buf,
                                              sizeof(draft.rename_buf),
                                              ImGuiInputTextFlags_EnterReturnsTrue);
            if (ImGui::Button("Cancel", ImVec2(120, 0))) {
                draft.rename_open = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            const bool ok = draft.rename_buf[0] != '\0';
            ImGui::BeginDisabled(!ok);
            if ((ImGui::Button("OK", ImVec2(120, 0)) || enter) && ok) {
                retcomm::psx_pad_binds_rename(hub.paths, s.player_guid[static_cast<size_t>(p)],
                                             draft.rename_buf);
                draft.rename_open = false;
                dirty = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::EndPopup();
        }

        // Bindings fill remaining height above the bottom action bar.
        const float footer_h = ImGui::GetFrameHeightWithSpacing() + 8.f;
        const float body_h = std::max(200.f, ImGui::GetContentRegionAvail().y - footer_h);
        ImGui::BeginChild("psx_cfg_body", ImVec2(0, body_h), ImGuiChildFlags_None);
        if (s.player_src[static_cast<size_t>(p)] == 0) {
            ImGui::BeginChild("psx_map_empty", ImVec2(0, 0), ImGuiChildFlags_Borders);
            ImGui::TextColored(th.text_muted, "Assign an input source to edit mappings.");
            ImGui::EndChild();
        } else {
            draw_psx_mapping_panel(hub, th, p, is_pad, s.player_guid[static_cast<size_t>(p)],
                                   boxart);
        }
        ImGui::EndChild();

        // Bottom bar: profile + map actions + Save (saves platform prefs and closes).
        // Shared width so Rename/Delete/Auto Map/Reset read as one even strip.
        const char* kFooterBtns[] = {"Rename", "Delete", "Auto Map", "Reset"};
        float footer_btn_w = 0.f;
        for (const char* lab : kFooterBtns)
            footer_btn_w = std::max(footer_btn_w, ImGui::CalcTextSize(lab).x);
        footer_btn_w += ImGui::GetStyle().FramePadding.x * 2.f + 16.f;
        const ImVec2 footer_btn_sz(footer_btn_w, 0);

        if (!is_pad) ImGui::BeginDisabled();
        if (ImGui::Button("Rename", footer_btn_sz)) {
            char nm[64]{};
            retcomm::psx_pad_binds_name(hub.paths, s.player_guid[static_cast<size_t>(p)], nm,
                                        sizeof(nm));
            if (!nm[0]) {
                for (const auto& pad : pads)
                    if (pad.guid == s.player_guid[static_cast<size_t>(p)]) {
                        std::snprintf(nm, sizeof(nm), "%s", pad.name);
                        break;
                    }
            }
            std::snprintf(draft.rename_buf, sizeof(draft.rename_buf), "%s", nm);
            draft.rename_open = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Delete", footer_btn_sz)) {
            const std::string g = s.player_guid[static_cast<size_t>(p)];
            retcomm::psx_pad_binds_delete(hub.paths, g);
            for (int o = 0; o < retcomm::PsxPlatformSettings::kMaxPlayers; ++o) {
                if (s.player_src[static_cast<size_t>(o)] == 2 &&
                    s.player_guid[static_cast<size_t>(o)] == g)
                    assign_psx_player_source(hub, o, 1, nullptr, nullptr, &dirty);
            }
            cancel_psx_bind_capture(hub);
        }
        if (!is_pad) ImGui::EndDisabled();

        ImGui::SameLine();
        if (accent_button("Auto Map", th, footer_btn_sz)) {
            if (s.player_src[static_cast<size_t>(p)] != 0) begin_psx_map_all(hub, is_pad);
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset", footer_btn_sz)) {
            if (is_pad && !s.player_guid[static_cast<size_t>(p)].empty())
                retcomm::psx_pad_binds_reset(hub.paths, s.player_guid[static_cast<size_t>(p)]);
            else if (is_kb)
                retcomm::psx_keybinds_reset_player(hub.paths, p);
            cancel_psx_bind_capture(hub);
            dirty = true;
        }

        {
            const float save_w = 120.f;
            ImGui::SameLine();
            ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX() + 8.f,
                                          ImGui::GetWindowContentRegionMax().x - save_w));
            if (accent_button("Save", th, ImVec2(save_w, 0))) {
                if (dirty) draft.dirty = true;
                // Persist profile name/deadzone/maps already written live; also
                // flush settings.toml player seats + close the modal.
                if (is_pad && !s.player_guid[static_cast<size_t>(p)].empty()) {
                    char nm[64]{};
                    retcomm::psx_pad_binds_name(hub.paths, s.player_guid[static_cast<size_t>(p)], nm,
                                                sizeof(nm));
                    const int dz = retcomm::psx_pad_binds_deadzone(
                        hub.paths, s.player_guid[static_cast<size_t>(p)]);
                    retcomm::psx_pad_binds_save_profile(
                        hub.paths, s.player_guid[static_cast<size_t>(p)], nm[0] ? nm : "Controller",
                        retcomm::psx_pad_binds_name_is_custom(hub.paths,
                                                              s.player_guid[static_cast<size_t>(p)]),
                        dz);
                }
                std::string err;
                if (!hub.save_psx_settings(&err)) {
                    hub.append_log("PlayStation settings save failed: " + err);
                } else {
                    hub.show_toast("Saved!");
                }
                cancel_psx_bind_capture(hub);
                draft.configuring_player = -1;
                draft.rename_open = false;
                ImGui::CloseCurrentPopup();
            }
        }

        ImGui::PopID();
        ImGui::EndPopup();
    }
    if (dirty) draft.dirty = true;
}

void draw_psx_gamepads_panel(HubModel& hub, const Theme& th, float panel_h, BoxartCache& boxart) {
    auto& s = hub.psx_settings.settings;
    bool dirty = false;
    std::vector<HubGamepadOpt> pads;
    collect_hub_gamepads(hub, pads);

    ImGui::BeginChild("psx_gamepads", ImVec2(0, panel_h), ImGuiChildFlags_Borders);
    ImGui::TextColored(th.text_muted, "CONTROLLERS");
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Slots 1–8 for titles that support multitap / high player counts. Assignments "
        "write pN_device / pN_mode / pN_deadzone into the global PlayStation settings.toml "
        "and are applied to games on install, update, and launch.");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 8));

    constexpr int kN = retcomm::PsxPlatformSettings::kMaxPlayers;
    const float gap = th.spacing_md;
    const float availw = ImGui::GetContentRegionAvail().x;
    const float pref = 280.f;
    int cols = static_cast<int>((availw + gap) / (pref + gap));
    if (cols < 1) cols = 1;
    if (cols > 4) cols = 4;
    float cardw = (availw - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    if (cardw < 1.f) cardw = availw;

    for (int p = 0; p < kN; ++p) {
        if (p % cols) ImGui::SameLine(0, gap);
        else if (p) ImGui::Dummy(ImVec2(0, gap));

        ImGui::PushID(p);
        ImGui::BeginChild("pcard", ImVec2(cardw, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        {
            char eb[24];
            std::snprintf(eb, sizeof(eb), "PLAYER %d", p + 1);
            ImGui::TextColored(th.text_muted, "%s", eb);
            ImGui::Dummy(ImVec2(0, 4));
            draw_psx_player_source_combo(hub, p, pads, &dirty);
            ImGui::Dummy(ImVec2(0, 4));
            const float cw = ImGui::GetContentRegionAvail().x;
            const float half = (cw - th.spacing_sm) * 0.5f;
            const float btnh = 32.f;
            if (ImGui::Button("Configure", ImVec2(half, btnh))) {
                cancel_psx_bind_capture(hub);
                hub.psx_settings.configuring_player = p;
                if (s.player_src[static_cast<size_t>(p)] == 1)
                    s.player_mode[static_cast<size_t>(p)] = 2;
                else if (s.player_src[static_cast<size_t>(p)] == 2 &&
                         !s.player_guid[static_cast<size_t>(p)].empty()) {
                    const char* nm = "Controller";
                    for (const auto& pad : pads)
                        if (pad.guid == s.player_guid[static_cast<size_t>(p)]) {
                            nm = pad.name;
                            break;
                        }
                    retcomm::psx_pad_binds_remember(hub.paths, s.player_guid[static_cast<size_t>(p)],
                                                   nm, -1);
                }
            }
            ImGui::SameLine(0, th.spacing_sm);
            const bool on = s.player_src[static_cast<size_t>(p)] != 0;
            const char* st = on ? "connected" : "not assigned";
            const float sw = 10.f + 8.f + ImGui::CalcTextSize(st).x;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (half - sw) * 0.5f));
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                                 (btnh - ImGui::GetTextLineHeight()) * 0.5f);
            const ImVec2 dot_c = ImGui::GetCursorScreenPos();
            const float r = 4.f;
            ImGui::GetWindowDrawList()->AddCircleFilled(
                ImVec2(dot_c.x + r, dot_c.y + ImGui::GetTextLineHeight() * 0.5f), r,
                ImGui::ColorConvertFloat4ToU32(on ? th.good : th.text_muted));
            ImGui::Dummy(ImVec2(r * 2.f + 6.f, 0));
            ImGui::SameLine(0, 0);
            ImGui::TextColored(on ? th.good : th.text_muted, "%s", st);
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
    ImGui::EndChild();

    if (dirty) hub.psx_settings.dirty = true;
    draw_psx_configure_modal(hub, th, pads, boxart);
}

void draw_psx_settings_panel(HubModel& hub, const Theme& th, BoxartCache& boxart) {
    poll_psx_hotkey_capture(hub);
    poll_psx_pad_hotkey_capture(hub);
    auto& s = hub.psx_settings.settings;
    auto mark = [&] { hub.psx_settings.dirty = true; };
    const bool gamepads = hub.psx_settings.gamepads_tab;

    ImGui::BeginChild("psx_settings", ImVec2(0, 0), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("PLAYSTATION SETTINGS");
    ImGui::PopStyleColor();

    constexpr float kTabW = 110.f;
    const float right = ImGui::GetWindowContentRegionMax().x;
    const float wrap_x = ImGui::GetCursorPosX() + (right - ImGui::GetCursorPosX()) - kTabW - 12.f;
    const float desc_y = ImGui::GetCursorPosY();
    ImGui::PushTextWrapPos(wrap_x);
    ImGui::TextWrapped(
        "%s",
        gamepads
            ? "Global controller slots for PlayStation titles. Saved prefs are written into "
              "each game's settings.toml on install, update, and launch (unless excluded in "
              "Manage Game Data)."
            : "Global Display, Audio, Input, and Hotkeys for PlayStation titles. Saved prefs "
              "are written into each game's settings.toml / config.ini on install, update, and "
              "launch (unless excluded in Manage Game Data).");
    ImGui::PopTextWrapPos();
    ImGui::SameLine();
    ImGui::SetCursorPosY(desc_y);
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - kTabW));
    if (gamepads) {
        if (good_button("System", th, ImVec2(kTabW, 0))) {
            hub.psx_settings.gamepads_tab = false;
            cancel_psx_bind_capture(hub);
            hub.psx_settings.configuring_player = -1;
        }
    } else {
        if (good_button("Gamepads", th, ImVec2(kTabW, 0)))
            hub.psx_settings.gamepads_tab = true;
    }
    ImGui::Separator();

    // Reserve gap + Save/Cancel row so panes don't crowd the footer.
    const float footer_h = ImGui::GetFrameHeight() + 24.f;
    const float gap = 12.f;
    const float avail_x = ImGui::GetContentRegionAvail().x;
    const float col_w = std::max(240.f, (avail_x - gap) * 0.5f);
    const float panel_h = std::max(120.f, ImGui::GetContentRegionAvail().y - footer_h);

    if (gamepads) {
        draw_psx_gamepads_panel(hub, th, panel_h, boxart);
    } else {
    ImGui::BeginChild("psx_display_audio", ImVec2(col_w, panel_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "DISPLAY");
    ImGui::Separator();
    {
        static const char* kWidthLabels[] = {"960 px", "1280 px", "1600 px", "1920 px"};
        static const int kWidths[] = {960, 1280, 1600, 1920};
        if (settings_combo_values("Window size", "##ww", th, kWidthLabels, kWidths, 4,
                                  &s.window_width))
            mark();

        static const char* kRenderer[] = {"Software", "OpenGL", "Vulkan"};
        if (settings_combo("Renderer", "##ren", th, kRenderer, 3, &s.renderer)) mark();

        static const char* kSsLabels[] = {"1x", "2x", "3x", "4x"};
        static const int kSs[] = {1, 2, 3, 4};
        if (settings_combo_values("Supersampling", "##ss", th, kSsLabels, kSs, 4,
                                  &s.supersampling))
            mark();

        static const char* kFs[] = {"Off", "Borderless", "Exclusive"};
        if (settings_combo("Fullscreen", "##fs", th, kFs, 3, &s.fullscreen)) mark();

        static const char* kView[] = {"4:3 (Native)", "16:9 (Widescreen)", "21:9 (Ultrawide)",
                                      "Adaptive"};
        if (settings_combo("View mode", "##view", th, kView, 4, &s.view_mode)) mark();
        if (s.view_mode != 0) {
            // Its own line: the control column owns the right edge now, so a
            // note cannot ride along beside the dropdown.
            ImGui::TextColored(th.warn, "\xe2\x9a\xa0\xef\xb8\x8f Experimental \xe2\x9a\xa0\xef\xb8\x8f");
        }

        if (settings_combo_bool("Texture filtering", "##tf", th, "Nearest", "Bilinear",
                                &s.texture_filter_bilinear))
            mark();

        if (settings_checkbox("Antialiasing", "##aa", th, &s.antialiasing)) mark();

        // How a decoded FMV is scaled up. Separate from Texture filtering
        // above; with antialiasing off the runtime presents video with hard
        // pixels regardless, so the row previews Nearest and is disabled —
        // what it would do, not what is stored.
        {
            static const char* kFmv[] = {"Nearest", "Bilinear", "Sharp", "Bicubic"};
            if (s.antialiasing) {
                if (settings_combo("FMV filtering", "##fmv", th, kFmv, 4, &s.fmv_filter)) mark();
            } else {
                ImGui::BeginDisabled();
                int shown = 0;
                settings_combo("FMV filtering", "##fmv", th, kFmv, 4, &shown);
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip(
                        "Antialiasing is off, so video is presented with hard pixels "
                        "regardless.");
                }
            }
        }

        if (settings_checkbox("Perspective textures", "##persp", th, &s.perspective_texturing))
            mark();

        static const char* kScreen[] = {"Raw", "CRT", "Composite", "Trinitron"};
        if (settings_combo("Screen model", "##scr", th, kScreen, 4, &s.screen_kind)) mark();

        if (settings_checkbox("Scanlines", "##sl", th, &s.scanlines)) mark();
        if (s.scanlines) {
            int pct = std::clamp(static_cast<int>(s.scanline_strength * 100.f + 0.5f), 0, 100);
            settings_row("Scanline strength", th, kSettingsCtrlW);
            if (ImGui::SliderInt("##slstr", &pct, 0, 100, "%d%%")) {
                s.scanline_strength = static_cast<float>(pct) / 100.f;
                mark();
            }
        }

        if (settings_checkbox("Geometry correction", "##geo", th, &s.geometry_correction)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "[video] geometry_correction \xe2\x80\x94 correct the PS1's integer vertex "
                "snapping, the source of the wobble on flat surfaces.");
        }

        if (s.renderer != 0) {
            if (settings_checkbox("Frame interpolation", "##fi", th, &s.frame_interpolation))
                mark();
            if (s.frame_interpolation) {
                static const char* kFpsLabels[] = {"Display", "120 fps", "144 fps", "165 fps",
                                                  "240 fps"};
                static const int kFps[] = {0, 120, 144, 165, 240};
                if (settings_combo_values("Presentation target", "##fifps", th, kFpsLabels, kFps,
                                          5, &s.frame_interpolation_fps))
                    mark();
            }
        }

        {
            static const char* kVsyncLabels[] = {"On", "Off", "Adaptive"};
            static const int kVsync[] = {1, 0, -1};
            if (settings_combo_values("VSync", "##vs", th, kVsyncLabels, kVsync, 3, &s.vsync))
                mark();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "On: the swap waits for the panel \xe2\x80\x94 no tearing.\n"
                    "Off: swap immediately \xe2\x80\x94 lowest display "
                    "latency, may tear.\n"
                    "Adaptive: vsync while the game keeps up, immediate when it "
                    "drops below the refresh rate.\n\n"
                    "The runtime still paces frames to the console's own rate "
                    "either way, so Off does not run the game fast.");
            }
        }

        // What the machine does, as opposed to how it is drawn. Rewind's
        // depth/interval live here with the switch that gates them.
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::Separator();
        ImGui::TextColored(th.text_muted, "EMULATION");
        if (settings_checkbox("Fast boot", "##fboot", th, &s.fast_boot)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("[video] fast_boot \xe2\x80\x94 skip the BIOS boot animation.");

        if (settings_checkbox("Skip FMVs", "##skipfmv", th, &s.auto_skip_fmv)) mark();

        if (settings_checkbox("Low-latency input", "##lli", th, &s.low_latency_input)) mark();

        // Rewind's master switch. psxrecomp defaults [video] rewind to false,
        // so the depth/interval rows below only mean anything once this is on.
        if (settings_checkbox("Rewind", "##rewind", th, &s.rewind_enabled)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "Keep a ring of whole-machine snapshots so the Rewind hotkey can step "
                "back through them.\n"
                "Costs memory while a game runs (depth x ~3.5 MB). Applied when a title "
                "launches.");
        }

        ImGui::BeginDisabled(!s.rewind_enabled);
        {
            static const char* kDepthLabels[] = {"50", "100", "150", "200"};
            static const int kDepth[] = {50, 100, 150, 200};
            if (settings_combo_values("Rewind buffer", "##rwbuf", th, kDepthLabels, kDepth, 4,
                                      &s.rewind_depth))
                mark();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "How many local rewind snapshots to keep (50 / 100 / 150 / 200).\n"
                    "Applied when a title launches.");
            }

            static const char* kIvLabels[] = {"1", "4", "8", "12", "15"};
            static const int kIv[] = {1, 4, 8, 12, 15};
            if (settings_combo_values("Rewind interval", "##rwint", th, kIvLabels, kIv, 5,
                                      &s.rewind_interval))
                mark();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "Frames between rewind snapshots (1 / 4 / 8 / 12 / 15).\n"
                    "FMV still densifies toward 4 when this is sparser.\n"
                    "Applied when a title launches.");
            }
        }
        ImGui::EndDisabled();

        ImGui::Dummy(ImVec2(0, 8));
        ImGui::Separator();
        ImGui::TextColored(th.text_muted, "AUDIO");
        if (settings_checkbox("High-quality SPU", "##spuhq", th, &s.spu_hq)) mark();

        // Output sample rate ([audio] frequency). Same four recomp-ui offers;
        // 32040 Hz is the SPU's own rate, so it resamples least.
        {
            static const char* kFreqLabels[] = {"32040 Hz", "32000 Hz", "44100 Hz", "48000 Hz"};
            static const int kFreq[] = {32040, 32000, 44100, 48000};
            if (settings_combo_values("Sample rate", "##freq", th, kFreqLabels, kFreq, 4,
                                      &s.audio_freq))
                mark();
        }
    }
    ImGui::EndChild();

    ImGui::SameLine(0.f, gap);
    ImGui::BeginChild("psx_input_hotkeys", ImVec2(0, panel_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "INPUT & HOTKEYS");
    ImGui::Separator();
    {
        if (settings_checkbox("Multitap", "##multitap", th, &s.multitap_enabled)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "Enable SCPH-1070 multitap for 3+ player seats. Off limits local play "
                "to two native controller ports.");
        }
        if (settings_checkbox("Multitap analog (hack)", "##multitap_analog", th,
                              &s.multitap_analog))
            mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "Allow DualShock sticks on multitap tap seats (not faithful). Not applied "
                "to titles with digital pad locked in game.toml.");
        }

        ImGui::Dummy(ImVec2(0, 10));
        ImGui::Separator();
        ImGui::TextColored(th.text_muted, "CONTROLLER SHORTCUTS");
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Click a binding, then hold the buttons together and release "
            "(Esc cancels). Lets a player reach these from the couch.");
        ImGui::PopStyleColor();
        {
            static const char* kPadHkLabel[4] = {"Rewind", "Save-state menu", "Fast-forward",
                                                "Fast-forward (toggle)"};
            for (int i = 0; i < 4; ++i) {
                ImGui::PushID(1000 + i);
                const bool cap = hub.psx_settings.capturing_pad_hotkey == i;
                const int cur = (i == 0)   ? s.hotkey_pad_rewind
                                : (i == 1) ? s.hotkey_pad_save_state_menu
                                : (i == 2) ? s.hotkey_pad_fast_forward
                                           : s.hotkey_pad_fast_forward_toggle;
                const std::string lbl =
                    cap ? "[ hold buttons... ]"
                        : retcomm::PsxPlatformSettings::pad_bind_label(cur);
                if (settings_bind_button(kPadHkLabel[i], th, lbl.c_str(), cap)) {
                    hub.psx_settings.capturing_pad_hotkey = i;
                    hub.psx_settings.pad_hotkey_mask = 0;
                }
                ImGui::PopID();
            }
        }

        ImGui::Dummy(ImVec2(0, 10));
        ImGui::Separator();
        ImGui::TextColored(th.text_muted, "HOTKEYS");
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped("Click a binding, then press a key (Esc cancels).");
        ImGui::PopStyleColor();

        for (int i = 0; i < retcomm::PsxPlatformSettings::kHotkeyCount; ++i) {
            ImGui::PushID(i);
            const bool cap = hub.psx_settings.capturing_hotkey == i;
            const std::string& cur = s.hotkeys[static_cast<size_t>(i)];
            const char* bl = cap ? "[ press... ]"
                                 : (cur.empty()
                                        ? retcomm::PsxPlatformSettings::hotkey_default(i)
                                        : cur.c_str());
            if (settings_bind_button(retcomm::PsxPlatformSettings::hotkey_label(i), th, bl, cap))
                hub.psx_settings.capturing_hotkey = i;
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    } // system tab

    // Footer, as on every settings page: Reset to Default on the left, Cancel
    // then Save on the right.
    ImGui::Dummy(ImVec2(0, 12));
    const float footer_y = ImGui::GetCursorPosY();
    const float kResetW = padded_button_width("Reset to Default");
    constexpr float kCancelW = 120.f, kSaveW = 160.f;
    // System tab only: restore Display / Audio / Multitap / Hotkeys defaults.
    if (!gamepads) {
        if (ImGui::Button("Reset to Default", ImVec2(kResetW, 0))) {
            hub.psx_settings.capturing_hotkey = -1;
            s.reset_system_to_defaults();
            mark();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "Restore Display, Audio, Multitap, and Hotkeys to defaults.\n"
                "Gamepad seat assignments are left unchanged.");
        }
        if (hub.psx_settings.dirty) ImGui::SameLine();
    }
    if (hub.psx_settings.dirty) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.warn, "unsaved changes");
    }
    const float footer_gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetCursorPos(ImVec2(
        ImGui::GetWindowContentRegionMax().x - kSaveW - footer_gap - kCancelW, footer_y));
    if (ImGui::Button("Cancel", ImVec2(kCancelW, 0))) {
        hub.show_psx_settings = false;
        hub.psx_settings.dirty = false;
        hub.psx_settings.capturing_hotkey = -1;
        cancel_psx_bind_capture(hub);
        hub.psx_settings.configuring_player = -1;
        hub.psx_settings.gamepads_tab = false;
    }
    ImGui::SameLine(0.f, footer_gap);
    if (accent_button("Save", th, ImVec2(kSaveW, 0))) {
        std::string err;
        if (!hub.save_psx_settings(&err)) {
            hub.append_log("PlayStation settings save failed: " + err);
            hub.set_status("Save failed");
        } else {
            hub.show_toast("Saved!");
        }
    }
    ImGui::EndChild();
}

// ---------------------------------------------------------------------------
// Super Nintendo Configure page (global snesrecomp prefs). Mirrors the
// PlayStation page above, but the runner keeps everything in config.ini +
// keybinds.ini and has no per-device gamepad identity yet, so seats, gamepad
// button maps, and keyboard binds are all per player on one page.
// ---------------------------------------------------------------------------

void poll_snes_hotkey_capture(HubModel& hub) {
    auto& d = hub.snes_settings;
    if (d.capturing_hotkey < 0 ||
        d.capturing_hotkey >= retcomm::SnesPlatformSettings::kHotkeyCount)
        return;
    std::string name;
    const int r = poll_hotkey_capture_key(name);
    if (r < 0) {
        d.capturing_hotkey = -1;
        return;
    }
    if (r > 0) {
        d.settings.hotkeys[static_cast<size_t>(d.capturing_hotkey)] = name;
        d.dirty = true;
        d.capturing_hotkey = -1;
    }
}

void cancel_snes_bind_capture(HubModel& hub) {
    hub.snes_settings.capturing_player = -1;
    hub.snes_settings.capturing_bind = -1;
}

// Keyboard bind capture for the SNES page: one SDL scancode per button.
// Returns true when the event was consumed by the capture.
bool poll_snes_bind_capture(HubModel& hub, const SDL_Event& e) {
    auto& d = hub.snes_settings;
    if (!hub.show_snes_settings || d.capturing_player < 0 || d.capturing_bind < 0) return false;
    if (e.type != SDL_EVENT_KEY_DOWN) return false;
    if (e.key.repeat) return true;
    if (e.key.key == SDLK_ESCAPE) {
        cancel_snes_bind_capture(hub);
        return true;
    }
    const auto p = static_cast<size_t>(d.capturing_player);
    const auto b = static_cast<size_t>(d.capturing_bind);
    if (p < retcomm::SnesPlatformSettings::kMaxPlayers &&
        b < retcomm::SnesPlatformSettings::kButtonCount) {
        d.settings.kb_scancode[p][b] = static_cast<int>(e.key.scancode);
        d.dirty = true;
    }
    cancel_snes_bind_capture(hub);
    return true;
}

// Live pads plus any GUID a seat still points at (shown as disconnected).
void collect_snes_gamepads(HubModel& hub, std::vector<HubGamepadOpt>& out) {
    out.clear();
    auto push = [&](const char* guid, const char* name, bool live, SDL_JoystickID id) {
        if (!guid || !guid[0]) return;
        for (const auto& o : out)
            if (guid_eq_ci(o.guid, guid)) return;
        HubGamepadOpt o;
        std::snprintf(o.guid, sizeof(o.guid), "%s", guid);
        const char* nm = (name && name[0] && std::strcmp(name, "Gamepad") != 0) ? name : "Controller";
        std::snprintf(o.name, sizeof(o.name), "%s", nm);
        o.live = live;
        o.id = id;
        out.push_back(o);
    };
    int n = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
        for (int i = 0; i < n; ++i) {
            char guid_str[64]{};
            SDL_GUIDToString(SDL_GetGamepadGUIDForID(ids[i]), guid_str,
                             static_cast<int>(sizeof(guid_str)));
            push(guid_str, SDL_GetGamepadNameForID(ids[i]), true, ids[i]);
        }
        SDL_free(ids);
    }
    const auto& s = hub.snes_settings.settings;
    for (int p = 0; p < retcomm::SnesPlatformSettings::kMaxPlayers; ++p) {
        if (s.player_src[static_cast<size_t>(p)] != 2) continue;
        push(s.player_guid[static_cast<size_t>(p)].c_str(), "Controller", false, 0);
    }
}

void draw_snes_player_source_combo(HubModel& hub, int p, const std::vector<HubGamepadOpt>& pads) {
    auto& s = hub.snes_settings.settings;
    const auto pi = static_cast<size_t>(p);
    const int src = std::clamp(s.player_src[pi], 0, 2);
    const char* preview = src == 0 ? "None" : (src == 1 ? "Keyboard" : "Gamepad");
    if (src == 2) {
        for (const auto& pad : pads)
            if (s.player_guid[pi] == pad.guid) preview = pad.name;
    }
    ImGui::SetNextItemWidth(-1.f);
    if (!ImGui::BeginCombo("##src", preview)) return;
    auto assign = [&](int new_src, const char* guid) {
        s.player_src[pi] = new_src;
        s.player_guid[pi] = (new_src == 2 && guid) ? guid : "";
        hub.snes_settings.dirty = true;
    };
    if (ImGui::Selectable("None", src == 0)) assign(0, nullptr);
    if (ImGui::Selectable("Keyboard", src == 1)) assign(1, nullptr);
    if (pads.empty()) {
        ImGui::BeginDisabled();
        ImGui::Selectable("(no gamepad connected)");
        ImGui::EndDisabled();
    }
    for (const auto& pad : pads) {
        bool claimed = false;
        for (int o = 0; o < retcomm::SnesPlatformSettings::kMaxPlayers; ++o) {
            if (o == p) continue;
            if (s.player_src[static_cast<size_t>(o)] == 2 &&
                s.player_guid[static_cast<size_t>(o)] == pad.guid)
                claimed = true;
        }
        char label[96];
        std::snprintf(label, sizeof(label), pad.live ? "%s" : "%s (disconnected)", pad.name);
        const bool sel = src == 2 && s.player_guid[pi] == pad.guid;
        if (claimed) ImGui::BeginDisabled();
        if (ImGui::Selectable(label, sel) && !claimed) assign(2, pad.guid);
        if (claimed) ImGui::EndDisabled();
    }
    ImGui::EndCombo();
}

// The renderer vocabulary snesrecomp offers, built by its own rules
// (snesrecomp runner/src/desktop/host_main.c, RendererEnumerate +
// RendererPretty): "auto" first, then the framework's native GL presenter,
// then every SDL render driver this build actually has — minus SDL's own
// opengl/opengles drivers, which are the native presenter's twins and would
// otherwise list OpenGL twice.
//
// Enumerated from the launcher's own SDL, which is the same SDL family the
// game links, so on this host the list is what the game will really find.
// A build that lacks a listed driver falls back to Auto with a warning on
// stderr rather than failing, so the setting is safe to carry between hosts.
struct SnesRendererOpt {
    std::string id;
    std::string label;
};

const std::vector<SnesRendererOpt>& snes_renderer_options() {
    static const std::vector<SnesRendererOpt> list = [] {
        auto pretty = [](const std::string& id) -> std::string {
            if (id == "direct3d") return "Direct3D 9";
            if (id == "direct3d11") return "Direct3D 11";
            if (id == "direct3d12") return "Direct3D 12";
            if (id == "vulkan") return "Vulkan";
            if (id == "metal") return "Metal";
            if (id == "gpu") return "SDL3_GPU";
            if (id == "software") return "Software";
            return id;
        };
        std::vector<SnesRendererOpt> v;
        v.push_back({"auto", "Auto"});
        v.push_back({"opengl", "OpenGL"});
        const int n = SDL_GetNumRenderDrivers();
        for (int i = 0; i < n; ++i) {
            const char* id = SDL_GetRenderDriver(i);
            if (!id || !id[0]) continue;
            const std::string sid = id;
            if (sid == "opengl" || sid == "opengles2" || sid == "opengles") continue;
            v.push_back({sid, pretty(sid)});
        }
        return v;
    }();
    return list;
}

// Empty Renderer follows the older OutputMethod key, the same fallback
// snesrecomp's RendererChoice() applies.
int snes_renderer_index(const retcomm::SnesPlatformSettings& s) {
    std::string want = s.renderer;
    if (want.empty()) {
        want = s.output_method == 2 ? "opengl" : (s.output_method == 1 ? "software" : "auto");
    }
    const auto& opts = snes_renderer_options();
    for (size_t i = 0; i < opts.size(); ++i)
        if (opts[i].id == want) return static_cast<int>(i);
    return 0;  // Auto
}

// Where each SNES button sits on assets/controllers/pad_snes.png, normalised
// in that art's full 720x400 canvas (the same convention psx_pad_hits uses, so
// the crop maths below is shared). Index order is the runner's Controls= order:
// Up Down Left Right Select Start A B X Y L R.
struct SnesPadHit {
    int button;
    float nx;
    float ny;
};

const SnesPadHit* snes_pad_hits(int* count) {
    static const SnesPadHit kHits[] = {
        {0, 0.296f, 0.438f},   // Up
        {1, 0.296f, 0.637f},   // Down
        {2, 0.240f, 0.538f},   // Left
        {3, 0.352f, 0.538f},   // Right
        {4, 0.458f, 0.540f},   // Select
        {5, 0.542f, 0.540f},   // Start
        {6, 0.757f, 0.538f},   // A   (blue, right)
        {7, 0.704f, 0.632f},   // B   (yellow, bottom)
        {8, 0.704f, 0.443f},   // X   (green, top)
        {9, 0.651f, 0.538f},   // Y   (red, left)
        {10, 0.275f, 0.268f},  // L   (left shoulder tab)
        {11, 0.725f, 0.268f},  // R   (right shoulder tab)
    };
    *count = static_cast<int>(sizeof(kHits) / sizeof(kHits[0]));
    return kHits;
}

// The pad silhouette sits inside large empty margins; zoom the UV rect to the
// controller so the panel is not mostly letterbox. Same treatment, and the same
// reason, as draw_psx_mapping_panel.
constexpr float kSnesCropU0 = 0.105f;
constexpr float kSnesCropV0 = 0.150f;
constexpr float kSnesCropU1 = 0.895f;
constexpr float kSnesCropV1 = 0.850f;

// The pad picture with a chip on every button. Clicking a chip starts a capture
// for that button, exactly as the list rows did — a seat's map is a physical
// thing, so it reads better on the shape of the pad than as twelve rows.
void draw_snes_pad_map(HubModel& hub, const Theme& th, int player, bool is_pad,
                       BoxartCache& boxart) {
    using retcomm::SnesPlatformSettings;
    auto& d = hub.snes_settings;
    auto& s = d.settings;
    const size_t pi = static_cast<size_t>(player);

    fs::path art = find_hub_asset_file("controllers", "pad_snes.png");
    const BoxartTexture* tex = art.empty() ? nullptr : boxart.get("snes:pad", art);

    ImGui::BeginChild("snes_map_panel", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::TextColored(th.text_muted, is_pad ? "GAMEPAD BINDINGS" : "KEYBOARD BINDINGS");
    ImGui::TextColored(th.text_muted,
                       is_pad ? "Click a button to pick which gamepad control drives it."
                              : "Click a button, then press the key to bind (Esc cancels). "
                                "Chips light while a bound key is held.");
    ImGui::Separator();

    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float avail_h = std::max(140.f, ImGui::GetContentRegionAvail().y - 4.f);
    const float crop_w = kSnesCropU1 - kSnesCropU0;
    const float crop_h = kSnesCropV1 - kSnesCropV0;
    const float full_aspect = (tex && tex->width > 0 && tex->height > 0)
                                  ? (static_cast<float>(tex->width) /
                                     static_cast<float>(tex->height))
                                  : (720.f / 400.f);
    const float aspect = full_aspect * (crop_w / std::max(0.01f, crop_h));

    constexpr float kEdgePad = 4.f;
    float img_w = std::max(1.f, avail_w - kEdgePad * 2.f);
    float img_h = img_w / aspect;
    if (img_h > avail_h - kEdgePad * 2.f) {
        img_h = std::max(1.f, avail_h - kEdgePad * 2.f);
        img_w = img_h * aspect;
    }
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float img_x = origin.x + (avail_w - img_w) * 0.5f;
    const float img_y = origin.y + (avail_h - img_h) * 0.5f;

    ImGui::Dummy(ImVec2(avail_w, avail_h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (tex && tex->gl_id) {
        dl->AddImage(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)),
                     ImVec2(img_x, img_y), ImVec2(img_x + img_w, img_y + img_h),
                     ImVec2(kSnesCropU0, kSnesCropV0), ImVec2(kSnesCropU1, kSnesCropV1));
    } else {
        dl->AddRectFilled(ImVec2(img_x, img_y), ImVec2(img_x + img_w, img_y + img_h),
                          ImGui::ColorConvertFloat4ToU32(th.control));
        dl->AddText(ImVec2(img_x + 12.f, img_y + 12.f),
                    ImGui::ColorConvertFloat4ToU32(th.warn),
                    art.empty() ? "pad art missing (assets/controllers/pad_snes.png)"
                                : "pad art failed to load");
    }

    int hit_n = 0;
    const SnesPadHit* hits = snes_pad_hits(&hit_n);
    const float ui_scale = std::clamp(img_w / 570.f, 0.95f, 2.1f);
    const float chip_w = 60.f * ui_scale;
    const float chip_h = 18.f * ui_scale;

    int kb_nkeys = 0;
    const bool* kb_keys = is_pad ? nullptr : SDL_GetKeyboardState(&kb_nkeys);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.f * ui_scale, 0.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.f * ui_scale);
    ImGui::SetWindowFontScale(0.74f * ui_scale);
    for (int i = 0; i < hit_n; ++i) {
        const int b = hits[i].button;
        std::string bound;
        if (is_pad) {
            const std::string& tok = s.pad_controls[pi][static_cast<size_t>(b)];
            bound = tok.empty() ? SnesPlatformSettings::button_default_pad_token(b) : tok;
        } else {
            bound = retcomm::sdl_scancode_name(s.kb_scancode[pi][static_cast<size_t>(b)]);
        }

        bool live_pressed = false;
        if (!is_pad && kb_keys) {
            const int sc = s.kb_scancode[pi][static_cast<size_t>(b)];
            if (sc > 0 && sc < kb_nkeys) live_pressed = kb_keys[sc] != 0;
        }

        const float cx = img_x + ((hits[i].nx - kSnesCropU0) / crop_w) * img_w;
        const float cy = img_y + ((hits[i].ny - kSnesCropV0) / crop_h) * img_h;
        ImGui::SetCursorScreenPos(ImVec2(cx - chip_w * 0.5f, cy - chip_h * 0.5f));
        ImGui::PushID(b);
        const bool capturing =
            !is_pad && d.capturing_player == player && d.capturing_bind == b;
        const std::string chip =
            capturing ? "[ ... ]" : (bound.empty() ? SnesPlatformSettings::button_label(b) : bound);

        if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, th.accent);
        else if (live_pressed) ImGui::PushStyleColor(ImGuiCol_Button, th.good_button);
        else
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImVec4(th.control.x, th.control.y, th.control.z, 0.9f));
        if (ImGui::Button(chip.c_str(), ImVec2(chip_w, chip_h))) {
            if (is_pad) {
                ImGui::OpenPopup("##snes_tok");
            } else {
                d.capturing_hotkey = -1;
                d.capturing_player = player;
                d.capturing_bind = b;
            }
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip("%s\nBound: %s%s", SnesPlatformSettings::button_label(b),
                              bound.empty() ? "(unbound)" : bound.c_str(),
                              live_pressed ? "\n(pressed)" : "");
        }
        // A pad bind is a token from a fixed vocabulary, not a key to press, so
        // it picks from a list rather than capturing input.
        if (is_pad && ImGui::BeginPopup("##snes_tok")) {
            ImGui::TextColored(th.text_muted, "%s", SnesPlatformSettings::button_label(b));
            ImGui::Separator();
            auto& tok = s.pad_controls[pi][static_cast<size_t>(b)];
            for (int t = 0; t < SnesPlatformSettings::pad_token_count(); ++t) {
                const char* name = SnesPlatformSettings::pad_token(t);
                if (ImGui::Selectable(name, tok == name)) {
                    tok = name;
                    d.dirty = true;
                }
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    ImGui::SetWindowFontScale(1.f);
    ImGui::PopStyleVar(2);
    ImGui::EndChild();
}

// One seat's controller page, as a modal over the seat list — the same shape
// the PlayStation page uses, and for the same reasons: a three-up header row so
// the labels sit above their controls instead of stretching across the window,
// the pad picture inside a sized child so the chips cannot push anything below
// them, and a fixed footer bar for the profile actions.
void draw_snes_configure_modal(HubModel& hub, const Theme& th, BoxartCache& boxart) {
    using retcomm::SnesPlatformSettings;
    auto& d = hub.snes_settings;
    if (d.configuring_player < 0 || d.configuring_player >= SnesPlatformSettings::kMaxPlayers)
        return;
    const int player = d.configuring_player;
    const size_t pi = static_cast<size_t>(player);
    auto& s = d.settings;
    auto mark = [&] { d.dirty = true; };

    static char name_buf[64]{};
    static std::string selected;
    static std::string status;

    ImGui::OpenPopup("##snes_pad_cfg");
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(1100.f, vp->WorkSize.x * 0.96f),
                                    std::min(860.f, vp->WorkSize.y * 0.94f)),
                             ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("##snes_pad_cfg", nullptr, ImGuiWindowFlags_None)) return;

    char title[64];
    std::snprintf(title, sizeof(title), "CONTROLLER - PLAYER %d%s", player + 1,
                  player < 2 ? "" : "  (multitap seat)");
    ImGui::TextColored(th.accent, "%s", title);
    ImGui::SameLine();
    {
        constexpr float kCloseW = 80.f;
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - kCloseW);
        if (ImGui::Button("Close", ImVec2(kCloseW, 0))) {
            cancel_snes_bind_capture(hub);
            d.configuring_player = -1;
            status.clear();
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
    }
    ImGui::Separator();
    ImGui::PushID(player);

    // The map is the seat's device, always: a seat drives one device, so a
    // control offering to show the other one only invites binding a map the
    // seat will never read.
    const bool is_pad = s.player_src[pi] != 1;

    // Labels above their controls, on shared baselines across the columns.
    if (ImGui::BeginTable("snes_cfg_top", 2,
                          ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextColored(th.text_muted, "Input source");
        ImGui::TableNextColumn();
        ImGui::TextColored(th.text_muted, "Deadzone (all seats)");

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        {
            std::vector<HubGamepadOpt> pads;
            collect_snes_gamepads(hub, pads);
            ImGui::SetNextItemWidth(-1.f);
            draw_snes_player_source_combo(hub, player, pads);
        }
        ImGui::TableNextColumn();
        {
            int pct = std::clamp((s.gamepad_deadzone * 100 + 16383) / 32767, 1, 100);
            ImGui::SetNextItemWidth(-1.f);
            if (ImGui::SliderInt("##seat_dz", &pct, 1, 100, "%d%%")) {
                s.gamepad_deadzone = std::clamp((pct * 32767) / 100, 1, 32767);
                mark();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "[GamepadMap] GamepadDeadzone \xe2\x80\x94 snesrecomp keeps one value for "
                    "every seat, so this is shared.");
            }
        }
        ImGui::EndTable();
    }

    // Body in its own sized child: the chips are placed with SetCursorScreenPos
    // and leave the cursor wherever the last one landed, so anything drawn after
    // them in the same window lands on top of the pad. The child contains that.
    const float footer_h = ImGui::GetFrameHeightWithSpacing() * 2.f + 14.f;
    const float body_h = std::max(220.f, ImGui::GetContentRegionAvail().y - footer_h);
    ImGui::BeginChild("snes_cfg_body", ImVec2(0, body_h), ImGuiChildFlags_None);
    draw_snes_pad_map(hub, th, player, is_pad, boxart);
    ImGui::EndChild();

    // Footer: profile actions, fixed widths so nothing is clipped at the edge.
    const auto profiles = retcomm::load_snes_pad_profiles(hub.paths);
    constexpr float kBtnW = 92.f;
    constexpr float kGap = 8.f;
    ImGui::SetNextItemWidth(200.f);
    const char* preview = selected.empty() ? "Profile\xe2\x80\xa6" : selected.c_str();
    if (ImGui::BeginCombo("##snes_profile", preview)) {
        if (profiles.empty()) ImGui::TextColored(th.text_muted, "(none saved yet)");
        for (const auto& pr : profiles) {
            if (ImGui::Selectable(pr.name.c_str(), pr.name == selected)) {
                selected = pr.name;
                std::snprintf(name_buf, sizeof(name_buf), "%s", pr.name.c_str());
                s.pad_controls[pi] = pr.pad_controls;
                for (int b = 0; b < SnesPlatformSettings::kButtonCount; ++b)
                    if (pr.kb_scancode[static_cast<size_t>(b)] > 0)
                        s.kb_scancode[pi][static_cast<size_t>(b)] =
                            pr.kb_scancode[static_cast<size_t>(b)];
                mark();
                status = "Applied " + pr.name;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0, kGap);
    ImGui::SetNextItemWidth(180.f);
    hub_input_text_hint("##snes_pname", "profile name", name_buf, sizeof(name_buf));

    auto current = [&]() -> retcomm::SnesPadProfile {
        retcomm::SnesPadProfile pr;
        pr.name = name_buf;
        pr.pad_controls = s.pad_controls[pi];
        pr.kb_scancode = s.kb_scancode[pi];
        return pr;
    };

    ImGui::SameLine(0, kGap);
    ImGui::BeginDisabled(name_buf[0] == '\0');
    if (accent_button("Save", th, ImVec2(kBtnW, 0))) {
        std::string err;
        if (retcomm::save_snes_pad_profile(hub.paths, current(), &err)) {
            selected = name_buf;
            status = "Saved " + selected;
        } else {
            status = "Save failed: " + err;
        }
    }
    ImGui::EndDisabled();

    ImGui::SameLine(0, kGap);
    ImGui::BeginDisabled(selected.empty() || name_buf[0] == '\0' || selected == name_buf);
    if (ImGui::Button("Rename", ImVec2(kBtnW, 0))) {
        std::string err;
        if (retcomm::rename_snes_pad_profile(hub.paths, selected, name_buf, &err)) {
            status = "Renamed " + selected + " to " + name_buf;
            selected = name_buf;
        } else {
            status = "Rename failed: " + err;
        }
    }
    ImGui::EndDisabled();

    ImGui::SameLine(0, kGap);
    ImGui::BeginDisabled(selected.empty());
    if (danger_button("Delete", th, ImVec2(kBtnW, 0))) {
        std::string err;
        if (retcomm::delete_snes_pad_profile(hub.paths, selected, &err)) {
            status = "Deleted " + selected;
            selected.clear();
            name_buf[0] = '\0';
        } else {
            status = "Delete failed: " + err;
        }
    }
    ImGui::EndDisabled();

    ImGui::SameLine(0, kGap);
    if (ImGui::Button("Reset", ImVec2(kBtnW, 0))) {
        const SnesPlatformSettings def;
        s.pad_controls[pi] = def.pad_controls[pi];
        s.kb_scancode[pi] = def.kb_scancode[pi];
        s.apply_defaults_if_unset();
        mark();
        status = "Reset player " + std::to_string(player + 1) + " to defaults";
    }

    if (!status.empty()) ImGui::TextColored(th.text_muted, "%s", status.c_str());

    ImGui::PopID();
    ImGui::EndPopup();
}

// The Gamepads tab: five seats across the whole window, each opening its own
// controller page. Mirrors draw_psx_gamepads_panel — the two platform pages
// should not want different gestures for the same job.
void draw_snes_gamepads_panel(HubModel& hub, const Theme& th, float panel_h,
                              BoxartCache& boxart) {
    using retcomm::SnesPlatformSettings;
    auto& d = hub.snes_settings;
    auto& s = d.settings;
    auto mark = [&] { d.dirty = true; };

    ImGui::BeginChild("snes_gamepads", ImVec2(0, panel_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));

    ImGui::TextColored(th.text_muted, "CONTROLLERS");
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Seats 1-5: the two native controller ports plus a Super Multitap. Each seat "
        "carries its own device, keyboard binds and pad map \xe2\x80\x94 open it with "
        "Configure.");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 8));

    std::vector<HubGamepadOpt> pads;
    collect_snes_gamepads(hub, pads);

    const float gap = th.spacing_md;
    const float availw = ImGui::GetContentRegionAvail().x;
    const float pref = 280.f;
    int cols = static_cast<int>((availw + gap) / (pref + gap));
    cols = std::clamp(cols, 1, 3);
    float cardw = (availw - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    if (cardw < 1.f) cardw = availw;

    for (int p = 0; p < SnesPlatformSettings::kMaxPlayers; ++p) {
        if (p % cols) ImGui::SameLine(0, gap);
        else if (p) ImGui::Dummy(ImVec2(0, gap));

        ImGui::PushID(p);
        ImGui::BeginChild("scard", ImVec2(cardw, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::TextColored(th.text_muted, "PLAYER %d%s", p + 1, p < 2 ? "" : "  (multitap)");
        ImGui::Dummy(ImVec2(0, 4));
        draw_snes_player_source_combo(hub, p, pads);
        ImGui::Dummy(ImVec2(0, 4));

        // Configure beside a status light, the way the PlayStation seat cards
        // read. Whether the runner opens a pad for this seat follows the seat's
        // device — there is nothing a separate toggle could usefully disagree
        // with — so [GamepadMap] EnableGamepad<n> is derived on write.
        const float cw = ImGui::GetContentRegionAvail().x;
        const float half = (cw - th.spacing_sm) * 0.5f;
        constexpr float btnh = 32.f;
        if (ImGui::Button("Configure", ImVec2(half, btnh))) {
            cancel_snes_bind_capture(hub);
            d.capturing_hotkey = -1;
            d.configuring_player = p;
        }
        ImGui::SameLine(0, th.spacing_sm);
        {
            const int src = s.player_src[static_cast<size_t>(p)];
            const bool live =
                src == 2 && !s.player_guid[static_cast<size_t>(p)].empty() &&
                std::any_of(pads.begin(), pads.end(), [&](const HubGamepadOpt& g) {
                    return g.live && g.guid == s.player_guid[static_cast<size_t>(p)];
                });
            const char* st = live ? "connected" : (src == 1 ? "keyboard" : "not assigned");
            const bool on = live || src == 1;
            const float sw = 10.f + 8.f + ImGui::CalcTextSize(st).x;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (half - sw) * 0.5f));
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                                 (btnh - ImGui::GetTextLineHeight()) * 0.5f);
            const ImVec2 dot_c = ImGui::GetCursorScreenPos();
            constexpr float r = 4.f;
            ImGui::GetWindowDrawList()->AddCircleFilled(
                ImVec2(dot_c.x + r, dot_c.y + ImGui::GetTextLineHeight() * 0.5f), r,
                ImGui::ColorConvertFloat4ToU32(on ? th.good : th.text_muted));
            ImGui::Dummy(ImVec2(r * 2.f + 6.f, 0));
            ImGui::SameLine(0, 0);
            ImGui::TextColored(on ? th.good : th.text_muted, "%s", st);
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
    ImGui::EndChild();
    // Begun at this scope, outside the seat-list child — same placement the
    // PlayStation page uses, and the OpenPopup that pairs with it lives in the
    // same function, so the popup id resolves.
    draw_snes_configure_modal(hub, th, boxart);
}

// Rewind's pad gesture (config.ini [Controller] RewindGesture). snesrecomp
// parses a '+'-joined spec of its own token names, so a capture has to emit
// those names rather than a bitmask the way the PlayStation chords do.
//
// The face-button mapping follows the runner's own shipped Controls= line,
// whose comment says it plainly: SNES A is the pad's B and vice versa. l3 / r3
// / back are pad-only controls the SNES pad never had, and snesrecomp accepts
// them by those names.
const char* snes_gesture_token(int sdl_button) {
    switch (sdl_button) {
        case SDL_GAMEPAD_BUTTON_EAST: return "a";
        case SDL_GAMEPAD_BUTTON_SOUTH: return "b";
        case SDL_GAMEPAD_BUTTON_NORTH: return "x";
        case SDL_GAMEPAD_BUTTON_WEST: return "y";
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return "l";
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return "r";
        case SDL_GAMEPAD_BUTTON_BACK: return "select";
        case SDL_GAMEPAD_BUTTON_START: return "start";
        case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "l3";
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "r3";
        case SDL_GAMEPAD_BUTTON_DPAD_UP: return "up";
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "down";
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "left";
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "right";
        default: return nullptr;
    }
}

void cancel_snes_gesture_capture(HubModel& hub) {
    hub.snes_settings.capturing_gesture = -1;
    hub.snes_settings.rewind_gesture_mask = 0;
}

// Commits on RELEASE, like the PlayStation chords: a gesture is several buttons
// held at once, so sampling the first button-down would record "select" every
// time.
void poll_snes_gesture_capture(HubModel& hub) {
    auto& d = hub.snes_settings;
    if (d.capturing_gesture < 0) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        cancel_snes_gesture_capture(hub);
        return;
    }

    unsigned held = 0;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; ++i) {
            SDL_Gamepad* pad = gamepad_handle_for_id(ids[i]);
            if (!pad) continue;
            // Union across pads: which controller the player grabbed is not
            // something they should have to tell us first.
            for (int b = 0; b < 21; ++b) {
                if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(b)))
                    held |= (1u << b);
            }
        }
        SDL_free(ids);
    }

    if (held) {
        d.rewind_gesture_mask |= held;
        return;                       // still holding — keep accumulating
    }
    if (!d.rewind_gesture_mask) return;   // nothing pressed yet

    std::string spec;
    for (int b = 0; b < 21; ++b) {
        if (!((d.rewind_gesture_mask >> b) & 1u)) continue;
        const char* tok = snes_gesture_token(b);
        if (!tok) continue;           // a button snesrecomp cannot name
        if (!spec.empty()) spec += "+";
        spec += tok;
    }
    if (!spec.empty()) {
        if (d.capturing_gesture == 0) d.settings.rewind_gesture = spec;
        else d.settings.savestate_menu_gesture = spec;
        d.dirty = true;
    }
    cancel_snes_gesture_capture(hub);
}

void draw_snes_settings_panel(HubModel& hub, const Theme& th, BoxartCache& boxart) {
    using retcomm::SnesPlatformSettings;
    poll_snes_hotkey_capture(hub);
    poll_snes_gesture_capture(hub);
    auto& d = hub.snes_settings;
    auto& s = d.settings;
    auto mark = [&] { d.dirty = true; };

    ImGui::BeginChild("snes_settings", ImVec2(0, 0), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("SUPER NINTENDO SETTINGS");
    ImGui::PopStyleColor();
    // Same tab control the PlayStation page carries: the seats are a page of
    // their own, not a column squeezed beside Display.
    const bool gamepads = d.gamepads_tab;
    constexpr float kTabW = 110.f;
    {
        const float right = ImGui::GetWindowContentRegionMax().x;
        const float wrap_x =
            ImGui::GetCursorPosX() + (right - ImGui::GetCursorPosX()) - kTabW - 12.f;
        const float desc_y = ImGui::GetCursorPosY();
        ImGui::PushTextWrapPos(wrap_x);
        ImGui::TextWrapped(
            "%s",
            gamepads
                ? "Controller seats for Super Nintendo titles. Assignments write "
                  "[Controller] SourceP<n> / GuidP<n> and [GamepadMap] EnableGamepad<n> "
                  "into the global config.ini, applied on install, update, and launch."
                : "Global Display, Audio, Input, and Hotkeys for Super Nintendo titles. "
                  "Saved prefs are merged into each game's config.ini / keybinds.ini on "
                  "install, update, and launch (unless excluded in Manage Game Data). "
                  "Per-game keys such as Widescreen and Shader are left untouched.");
        ImGui::PopTextWrapPos();
        ImGui::SameLine();
        ImGui::SetCursorPosY(desc_y);
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - kTabW));
        if (gamepads) {
            if (good_button("System", th, ImVec2(kTabW, 0))) {
                d.gamepads_tab = false;
                d.configuring_player = -1;
                cancel_snes_bind_capture(hub);
            }
        } else {
            if (good_button("Gamepads", th, ImVec2(kTabW, 0))) d.gamepads_tab = true;
        }
    }
    ImGui::Separator();

    const float footer_h = ImGui::GetFrameHeight() + 24.f;
    const float gap = 12.f;
    const float avail_x = ImGui::GetContentRegionAvail().x;
    const float col_w = std::max(240.f, (avail_x - gap) * 0.42f);
    const float panel_h = std::max(120.f, ImGui::GetContentRegionAvail().y - footer_h);

    if (gamepads) {
        draw_snes_gamepads_panel(hub, th, panel_h, boxart);
    } else {
    ImGui::BeginChild("snes_display_audio", ImVec2(col_w, panel_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "DISPLAY");
    ImGui::Separator();
    {
        static const char* kScaleLabels[] = {"1x", "2x", "3x", "4x", "5x", "6x"};
        static const int kScales[] = {1, 2, 3, 4, 5, 6};
        if (settings_combo_values("Window scale", "##ws", th, kScaleLabels, kScales, 6,
                                  &s.window_scale))
            mark();

        static const char* kSnesFs[] = {"Windowed", "Borderless", "Exclusive"};
        if (settings_combo("Fullscreen", "##fs", th, kSnesFs, 3, &s.fullscreen)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "[Graphics] Fullscreen. Borderless is a desktop-sized window; Exclusive "
                "takes the display.\nAn SDL3 build maps both to the same window flag, so "
                "they behave alike there.");
        }

        static const char* kAspect[] = {"4:3 (CRT)", "8:7 (Square pixels)", "1:1 (Square frame)"};
        if (settings_combo("Aspect", "##asp", th, kAspect, 3, &s.display_aspect)) mark();

        {
            const auto& opts = snes_renderer_options();
            std::vector<const char*> labels;
            labels.reserve(opts.size());
            for (const auto& o : opts) labels.push_back(o.label.c_str());
            int idx = snes_renderer_index(s);
            if (settings_combo("Renderer", "##renderer", th, labels.data(),
                               static_cast<int>(labels.size()), &idx)) {
                s.renderer = opts[static_cast<size_t>(idx)].id;
                mark();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "Auto lets SDL pick. OpenGL is snesrecomp's own presenter (its "
                    "shader presets and vsync switch).\n"
                    "The rest are SDL render drivers this machine has; a build without "
                    "one falls back to Auto.");
            }
        }

        if (settings_checkbox("Stretch to window", "##iar", th, &s.ignore_aspect_ratio)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("[Graphics] IgnoreAspectRatio — fill the window instead of "
                              "keeping the aspect above.");

        if (settings_checkbox("Linear filtering", "##lf", th, &s.linear_filtering)) mark();
        if (settings_checkbox("New PPU renderer", "##nr", th, &s.new_renderer)) mark();
        if (settings_checkbox("No sprite limits", "##nsl", th, &s.no_sprite_limits)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("Lift the per-scanline sprite limit (removes flicker; not faithful).");

        if (settings_checkbox("Frame blending", "##fb", th, &s.frame_blend)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "[Graphics] FrameBlend — average each presented frame with the previous "
                "one, so alternate-frame flicker reads as translucency the way it did on "
                "a CRT.");
        }

        if (settings_checkbox("VSync", "##vs", th, &s.vsync)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("[Graphics] VSync — driver vsync at present time. On by default.");

        {
            static const char* kRaLabels[] = {"Off", "1 frame", "2 frames", "3 frames"};
            static const int kRa[] = {0, 1, 2, 3};
            if (settings_combo_values("Run ahead", "##ra", th, kRaLabels, kRa, 4, &s.run_ahead))
                mark();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip(
                    "[General] RunAhead — hide local input latency by re-simulating ahead.\n"
                    "Each frame costs a whole extra emulated frame every presented frame.");
            }
        }

        if (settings_checkbox("Show perf in title bar", "##perf", th, &s.display_perf_title))
            mark();
        if (settings_checkbox("Autosave", "##as", th, &s.autosave)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("[General] Autosave — let the runner write SRAM back on its own.");

        // Local rewind. snesrecomp reads no config key for this — the runner
        // takes it from SNESRECOMP_REWIND — so Retro keeps the preference and
        // sets that variable when it launches a title.
        if (settings_checkbox("Rewind", "##rewind", th, &s.rewind_enabled)) mark();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ImGui::SetTooltip(
                "Keep a ring of whole-machine snapshots so the Rewind hotkey can step "
                "back through them (on by default, ~16 MB).\n"
                "snesrecomp takes this from the environment, not config.ini, so it "
                "applies to titles launched from Retro \xe2\x80\x94 not to the game's exe "
                "started by hand.");
        }

        ImGui::Dummy(ImVec2(0, 8));
        ImGui::Separator();
        ImGui::TextColored(th.text_muted, "AUDIO");
        if (settings_checkbox("Enable audio", "##ea", th, &s.enable_audio)) mark();
        {
            int vol = std::clamp(s.volume, 0, 100);
            settings_row("Volume", th, kSettingsCtrlW);
            if (ImGui::SliderInt("##vol", &vol, 0, 100, "%d%%")) {
                s.volume = vol;
                mark();
            }
        }
        {
            static const char* kFreqLabels[] = {"32040 Hz", "32000 Hz", "44100 Hz", "48000 Hz"};
            static const int kFreq[] = {32040, 32000, 44100, 48000};
            if (settings_combo_values("Sample rate", "##freq", th, kFreqLabels, kFreq, 4,
                                      &s.audio_freq))
                mark();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                ImGui::SetTooltip("32040 Hz is the SPC's native rate (no resampling).");
        }

    }
    ImGui::EndChild();

    ImGui::SameLine(0.f, gap);
    ImGui::BeginChild("snes_hotkeys", ImVec2(0, panel_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "HOTKEYS");
    ImGui::Separator();
    {
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Click a binding, then press a key (Esc cancels). These are the keyboard "
            "shortcuts the runner listens for while a game is running.");
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 6));
        for (int i = 0; i < SnesPlatformSettings::kHotkeyCount; ++i) {
            ImGui::PushID(200 + i);
            const bool cap = d.capturing_hotkey == i;
            const std::string& cur = s.hotkeys[static_cast<size_t>(i)];
            const char* bl = cap ? "[ press... ]"
                                 : (cur.empty() ? SnesPlatformSettings::hotkey_default(i)
                                                : cur.c_str());
            if (settings_bind_button(SnesPlatformSettings::hotkey_label(i), th, bl, cap))
                d.capturing_hotkey = i;
            ImGui::PopID();
        }

        // Controller shortcuts, the same shape the PlayStation page uses: hold
        // the buttons together and release. snesrecomp has exactly one such
        // gesture — [Controller] RewindGesture — and reaches its save-state
        // menu from the keyboard only, so this is the whole section rather
        // than a list with rows that would write keys nothing reads.
        ImGui::Dummy(ImVec2(0, 10));
        ImGui::Separator();
        ImGui::TextColored(th.text_muted, "CONTROLLER SHORTCUTS");
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped(
            "Click a binding, then hold the buttons together and release (Esc cancels). "
            "Lets a player reach these from the couch.");
        ImGui::PopStyleColor();
        {
            struct GestureRow {
                const char* label;
                const char* def;
                std::string* value;
            };
            const GestureRow rows[2] = {
                {"Rewind", "Select+R3", &s.rewind_gesture},
                {"Save-state menu", "Select+R", &s.savestate_menu_gesture},
            };
            for (int g = 0; g < 2; ++g) {
                ImGui::PushID(g);
                const bool cap = d.capturing_gesture == g;
                const std::string shown = cap ? "[ hold buttons... ]"
                                              : (rows[g].value->empty() ? rows[g].def
                                                                        : *rows[g].value);
                if (settings_bind_button(rows[g].label, th, shown.c_str(), cap)) {
                    d.capturing_hotkey = -1;
                    cancel_snes_bind_capture(hub);
                    d.capturing_gesture = g;
                    d.rewind_gesture_mask = 0;
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                    ImGui::SetTooltip(
                        "Empty means the %s default; Clear writes \"none\" to unbind it.\n"
                        "A gesture needs at least two buttons \xe2\x80\x94 the runner refuses "
                        "one, so an ordinary press mid-fight cannot open it.",
                        rows[g].def);
                }
                ImGui::Dummy(ImVec2(0, 2));
                constexpr float kSmallW = 110.f;
                ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
                                              ImGui::GetWindowContentRegionMax().x -
                                                  kSmallW * 2.f - 8.f));
                if (ImGui::Button("Default", ImVec2(kSmallW, 0))) {
                    rows[g].value->clear();
                    cancel_snes_gesture_capture(hub);
                    mark();
                }
                ImGui::SameLine(0, 8);
                if (ImGui::Button("Clear", ImVec2(kSmallW, 0))) {
                    *rows[g].value = "none";
                    cancel_snes_gesture_capture(hub);
                    mark();
                }
                ImGui::Dummy(ImVec2(0, 6));
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    }

    // Footer, as on every settings page: Reset to Default on the left, Cancel
    // then Save on the right.
    ImGui::Dummy(ImVec2(0, 12));
    const float footer_y = ImGui::GetCursorPosY();
    const float kResetW = padded_button_width("Reset to Default");
    constexpr float kCancelW = 120.f, kSaveW = 160.f;
    if (ImGui::Button("Reset to Default", ImVec2(kResetW, 0))) {
        d.capturing_hotkey = -1;
        d.configuring_player = -1;
        cancel_snes_bind_capture(hub);
        s.reset_system_to_defaults();
        mark();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip("Restore Display, Audio, Hotkeys, keyboard binds, and gamepad maps to\n"
                          "the snesrecomp defaults. Seat assignments are left unchanged.");
    }
    if (d.dirty) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.warn, "unsaved changes");
    }
    const float footer_gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetCursorPos(ImVec2(
        ImGui::GetWindowContentRegionMax().x - kSaveW - footer_gap - kCancelW, footer_y));
    if (ImGui::Button("Cancel", ImVec2(kCancelW, 0))) {
        hub.show_snes_settings = false;
        d.dirty = false;
        d.capturing_hotkey = -1;
        d.configuring_player = -1;
        cancel_snes_bind_capture(hub);
    }
    ImGui::SameLine(0.f, footer_gap);
    if (accent_button("Save", th, ImVec2(kSaveW, 0))) {
        std::string err;
        if (!hub.save_snes_settings(&err)) {
            hub.append_log("Super Nintendo settings save failed: " + err);
            hub.set_status("Save failed");
        } else {
            hub.show_toast("Saved!");
        }
    }
    ImGui::EndChild();
}

// Activity console.
//
// Replaces the old docked ACTIVITY strip at the bottom of the window: it cost
// vertical space on every frame to show what is, almost always, nothing the
// player needs. Now it is summoned with ` (grave/tilde) as a translucent
// overlay over the top half of the window, the way a game console drops down.
//
// Lines are one per row rather than wrapped, so a range of them can be selected
// (click, shift-click, ctrl-click, ctrl+A) and copied with ctrl+C or the Copy
// button. Long lines scroll horizontally instead of reflowing, which keeps the
// selection rectangle aligned with what is on screen.
void draw_log_overlay(HubModel& hub, const Theme& th, SDL_Window* window) {
    static ImGuiSelectionBasicStorage selection;
    static bool auto_scroll = true;
    static int cached_count = -1;
    static float cached_width = 0.f;

    auto close_overlay = [&]() {
        hub.log_overlay_open = false;
        hub.hub_refocus_pending = true;
        request_page_focus(hub);
    };

    const ImGuiIO& io = ImGui::GetIO();
    // ` toggles. Never while a text field owns the keyboard, or the key would
    // be swallowed instead of typed.
    if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_GraveAccent, false)) {
        if (hub.log_overlay_open) {
            close_overlay();
        } else {
            hub.log_overlay_open = true;
            hub.log_overlay_focus_pending = true;
        }
    }
    // Escape closes, except while a selection is up: ClearOnEscape uses that
    // press to clear it, and one key should not do both at once.
    if (hub.log_overlay_open && selection.Size == 0 &&
        ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        close_overlay();

    constexpr float kSlideSeconds = 0.14f;
    const float target = hub.log_overlay_open ? 1.f : 0.f;
    const float step = io.DeltaTime > 0.f ? io.DeltaTime / kSlideSeconds : 1.f;
    if (hub.log_overlay_t < target) hub.log_overlay_t = std::min(target, hub.log_overlay_t + step);
    else if (hub.log_overlay_t > target) hub.log_overlay_t = std::max(target, hub.log_overlay_t - step);
    if (hub.log_overlay_t <= 0.f) return;
    const float inv = 1.f - hub.log_overlay_t;
    const float t = 1.f - inv * inv * inv; // ease-out cubic

    std::vector<retcomm::hub::LogLine> lines;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        lines = hub.log_lines;
    }
    const int count = static_cast<int>(lines.size());

    auto level_color = [&](retcomm::hub::LogLevel lv) -> ImVec4 {
        switch (lv) {
        case retcomm::hub::LogLevel::Accent: return th.accent;
        case retcomm::hub::LogLevel::Good: return th.good;
        case retcomm::hub::LogLevel::Warn: return th.warn;
        case retcomm::hub::LogLevel::Error: return ImVec4(0.95f, 0.35f, 0.40f, 1.f);
        case retcomm::hub::LogLevel::Info: break;
        }
        return th.text_muted; // no Theme::error token; Info stays muted
    };

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float h = std::max(160.f, vp->WorkSize.y * 0.5f);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x, vp->WorkPos.y - h * (1.f - t)));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, h));
    if (hub.log_overlay_focus_pending) ImGui::SetNextWindowFocus();
    ImVec4 bg = th.background;
    bg.w = 0.88f * t; // translucent: the page stays readable underneath
    ImGui::PushStyleColor(ImGuiCol_WindowBg, bg);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.f, 10.f));
    ImGui::Begin("##activity_overlay", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);

    // Bottom edge: the same neon rule the header uses, so the overlay reads as
    // part of the shell rather than a floating window.
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        dl->AddRectFilledMultiColor(ImVec2(wp.x, wp.y + ws.y - 3.f), ImVec2(wp.x + ws.x, wp.y + ws.y),
                                    ImGui::ColorConvertFloat4ToU32(th.accent),
                                    ImGui::ColorConvertFloat4ToU32(th.good),
                                    ImGui::ColorConvertFloat4ToU32(th.good),
                                    ImGui::ColorConvertFloat4ToU32(th.accent));
    }

    auto copy_lines = [&](bool selected_only) {
        std::string clip;
        if (selected_only && selection.Size > 0) {
            std::vector<int> idx;
            idx.reserve(static_cast<size_t>(selection.Size));
            void* it = nullptr;
            ImGuiID id = 0;
            while (selection.GetNextSelectedItem(&it, &id)) idx.push_back(static_cast<int>(id));
            std::sort(idx.begin(), idx.end());
            for (int i : idx) {
                if (i < 0 || i >= count) continue;
                if (!clip.empty()) clip.push_back('\n');
                clip += lines[static_cast<size_t>(i)].text;
            }
        } else {
            // Everything, oldest first. The whole buffer is capped upstream.
            for (const auto& l : lines) {
                if (!clip.empty()) clip.push_back('\n');
                clip += l.text;
            }
        }
        ImGui::SetClipboardText(clip.empty() ? "(no activity yet)" : clip.c_str());
    };

    // Header row.
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextUnformatted("ACTIVITY");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (selection.Size > 0)
        ImGui::TextColored(th.focus, "%d of %d line%s selected", selection.Size, count,
                           count == 1 ? "" : "s");
    else
        ImGui::TextColored(th.text_muted, "%d line%s  ·  ` closes  ·  click / shift-click to select",
                           count, count == 1 ? "" : "s");
    {
        const float pad = ImGui::GetStyle().FramePadding.x * 2.f;
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const char* copy_label = selection.Size > 0 ? "Copy selected" : "Copy all";
        const float copy_w = ImGui::CalcTextSize(copy_label).x + pad;
        const float export_w = ImGui::CalcTextSize("Export").x + pad;
        const float close_w = ImGui::CalcTextSize("Close").x + pad;
        ImGui::SameLine();
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
                                      ImGui::GetWindowContentRegionMax().x - copy_w - gap -
                                          export_w - gap - close_w));
        if (ImGui::SmallButton(copy_label)) copy_lines(true);
        ImGui::SameLine();
        bool file_busy = false;
        {
            std::lock_guard<std::mutex> lock(hub.file_pick_mu);
            file_busy = hub.file_pick_busy;
        }
        ImGui::BeginDisabled(file_busy || window == nullptr);
        if (ImGui::SmallButton("Export")) begin_export_activity_log(hub, window);
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::SmallButton("Close")) close_overlay();
    }
    ImGui::Separator();

    // Widest line decides the horizontal scroll extent. Recomputed when the
    // buffer grows (and once on open), not every frame.
    if (cached_count != count) {
        cached_count = count;
        cached_width = 0.f;
        for (const auto& l : lines)
            cached_width = std::max(cached_width, ImGui::CalcTextSize(l.text.c_str()).x);
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0.25f * t));
    ImGui::BeginChild("activity_scroll", ImVec2(0, 0), ImGuiChildFlags_None,
                      ImGuiWindowFlags_HorizontalScrollbar);
    if (hub.log_overlay_focus_pending) {
        hub.log_overlay_focus_pending = false;
        ImGui::SetNavCursorVisible(true);
    }

    // Stick to the newest line until the reader scrolls up.
    const float prev_max = ImGui::GetScrollMaxY();
    if (prev_max > 1.f && ImGui::GetScrollY() < prev_max - 16.f) auto_scroll = false;

    if (count == 0) {
        ImGui::TextColored(th.text_muted, "(no activity yet)");
    } else {
        const float row_w = std::max(cached_width, ImGui::GetContentRegionAvail().x);
        ImGuiMultiSelectIO* ms_io = ImGui::BeginMultiSelect(
            ImGuiMultiSelectFlags_ClearOnEscape | ImGuiMultiSelectFlags_BoxSelect1d,
            selection.Size, count);
        selection.ApplyRequests(ms_io);

        ImGuiListClipper clipper;
        clipper.Begin(count);
        if (ms_io->RangeSrcItem != -1)
            clipper.IncludeItemByIndex(static_cast<int>(ms_io->RangeSrcItem));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const auto& line = lines[static_cast<size_t>(i)];
                ImGui::SetNextItemSelectionUserData(i);
                ImGui::PushID(i);
                ImGui::PushStyleColor(ImGuiCol_Text, level_color(line.level));
                ImGui::Selectable(line.text.c_str(), selection.Contains(static_cast<ImGuiID>(i)),
                                  ImGuiSelectableFlags_None, ImVec2(row_w, 0.f));
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
        }
        ms_io = ImGui::EndMultiSelect();
        selection.ApplyRequests(ms_io);

        // Ctrl+C copies the selection while the console has the keyboard.
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_C, ImGuiInputFlags_RouteGlobal))
            copy_lines(true);
    }

    // SetScrollHereY needs an item; with a clipper there may be none, so drive
    // the scroll value directly.
    if (auto_scroll) ImGui::SetScrollY(ImGui::GetScrollMaxY());
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 16.f) auto_scroll = true;

    ImGui::EndChild();
    ImGui::PopStyleColor(); // ChildBg
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(); // WindowBg
}


// ---- the overlay shell ---------------------------------------------------------
//
// With the overlay UI on (hub_overlay.hpp, docs/OVERLAY_UI.md) the header and
// the drawer give way to one shell: a top bar of tabs, a body, and a legend of
// button hints along the bottom. Home, Library, Netplay, Updates, Cores and
// Settings are the six tabs; the pages under them are the ones the hub already had.

// 0 Home, 1 Library, 3 Updates, 4 Cores, 5 Settings. Netplay (2) is hub.show_netplay.
int g_shell_tab = 0;

// The tab on screen: a page the hub opened decides it, else the last one chosen.
int shell_tab_now(const HubModel& hub) {
    if (hub.show_netplay) return 2;
    // A platform's settings are its core's: the Cores tab. The rest are the launcher's.
    if ((hub.show_core_settings && !core_settings_is_global()) || hub.show_psx_settings || hub.show_snes_settings) return 4;
    if (any_settings_page_open(hub) || hub.show_library_panel) return 5;
    if (hub.show_mods_page || hub.library_nav != retcomm::hub::LibraryNav::Platforms) return 1;
    return g_shell_tab;
}

void shell_select_tab(HubModel& hub, int tab) {
    close_settings_pages(hub); // also the netplay page, Add / scan files, Mods
    switch (tab) {
    case 0:
    case 1:
    case 3:
    case 4:
    case 5:
        g_shell_tab = tab;
        go_home(hub);
        break;
    case 2:
        hub.show_netplay = true;
        break;
    default:
        break;
    }
}

void shell_home(HubModel& hub) {
    if (any_settings_page_open(hub) && active_settings_dirty(hub)) return; // unsaved edits
    shell_select_tab(hub, 0);
}

// B (or Back) when no page handled it: step out of what is open, then to Home.
bool title_options_step_back();
void shell_back_fallback(HubModel& hub) {
#if defined(RETCOMM_HUB_HAVE_PLAY)
    if (core_settings_step_back(hub)) return; // out of a scene, or a section, first
#endif
    if (any_settings_page_open(hub) || hub.show_library_panel) {
        close_settings_pages(hub);
        return;
    }
    if (hub.show_mods_page) {
        if (mods_page_state().detail) { // out of a feature first
            mods_page_state().detail = false;
            return;
        }
        hub.show_mods_page = false;
        return;
    }
    if (hub.show_netplay) {
        if (retcomm::hub::netplay_step_back()) return;
        shell_select_tab(hub, 0);
        return;
    }
    if (hub.library_nav == retcomm::hub::LibraryNav::Detail) {
        if (title_options_step_back()) return;
        go_back_to_titles(hub);
        return;
    }
    if (hub.library_nav == retcomm::hub::LibraryNav::Titles) {
        go_home(hub);
        return;
    }
    if (shell_tab_now(hub) != 0) shell_select_tab(hub, 0);
}

// What sits at the root of a tab when no page is open.
void draw_shell_home(HubModel& hub, BoxartCache& boxart, const Theme& th,
                     const retcomm::hub::overlay::Metrics& m);
void draw_shell_updates(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m);
void draw_shell_cores(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m);
void draw_shell_settings(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m);
void draw_shell_mods(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m);
void draw_shell_library_settings(HubModel& hub, const Theme& th, SDL_Window* window,
                                 const retcomm::hub::overlay::Metrics& m);
void draw_shell_romm_settings(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m);
void draw_shell_add_files(HubModel& hub, const Theme& th, SDL_Window* window,
                          const retcomm::hub::overlay::Metrics& m);
#if defined(RETCOMM_HUB_HAVE_PLAY)
constexpr bool kOverlayPages = true;
#else
constexpr bool kOverlayPages = false;
// Without the play layer the older pages stay (the overlay's pages share its helpers).
void draw_shell_library_settings(HubModel&, const Theme&, SDL_Window*, const retcomm::hub::overlay::Metrics&) {}
void draw_shell_romm_settings(HubModel&, const Theme&, const retcomm::hub::overlay::Metrics&) {}
void draw_shell_add_files(HubModel&, const Theme&, SDL_Window*, const retcomm::hub::overlay::Metrics&) {}
#endif

void draw_shell_library(HubModel& hub, BoxartCache& boxart, const Theme& th,
                        const retcomm::hub::overlay::Metrics& m);
void draw_shell_detail(HubModel& hub, BoxartCache& boxart, const Theme& th, SDL_Window* window,
                       const retcomm::hub::overlay::Metrics& m);

void draw_hub_root(HubModel& hub, const Theme& th, BoxartCache& boxart) {
    if (!retcomm::hub::overlay::enabled()) {
        draw_library(hub, boxart, th);
        return;
    }
    const retcomm::hub::overlay::Metrics m =
        retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size);
    // A platform's covers are the Library whichever tab got there.
    if (hub.library_nav != retcomm::hub::LibraryNav::Platforms) {
        draw_shell_library(hub, boxart, th, m);
        return;
    }
    switch (g_shell_tab) {
    case 0: draw_shell_home(hub, boxart, th, m); break;
    case 3: draw_shell_updates(hub, th, m); break;
    case 4: draw_shell_cores(hub, th, m); break;
    case 5: draw_shell_settings(hub, th, m); break;
    default: draw_shell_library(hub, boxart, th, m); break;
    }
}

// The page in front: whichever settings page or title page is open, else the
// root of the tab (or, with the overlay off, Home's platform cards).
void draw_hub_pages(HubModel& hub, const Theme& th, BoxartCache& boxart, SDL_Window* window) {
    if (hub.show_mods_page) {
        ImGui::BeginChild("mods_page_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        if (retcomm::hub::overlay::enabled())
            draw_shell_mods(hub, th, retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size));
        else
            draw_mods_page(hub, th);
        ImGui::EndChild();
    } else if (hub.show_netplay) {
        ImGui::BeginChild("netplay_page_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        retcomm::hub::draw_netplay_page(hub, th, window);
        ImGui::EndChild();
    } else if (hub.show_library_panel) {
        ImGui::BeginChild("library_panel_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        if (kOverlayPages && retcomm::hub::overlay::enabled())
            draw_shell_add_files(hub, th, window, retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size));
        else
            draw_library_panel(hub, th, window);
        ImGui::EndChild();
    } else if (hub.show_settings) {
        ImGui::BeginChild("settings_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        if (kOverlayPages && retcomm::hub::overlay::enabled())
            draw_shell_library_settings(hub, th, window,
                                        retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size));
        else
            draw_settings_panel(hub, th, window);
        ImGui::EndChild();
    } else if (hub.show_romm_settings) {
        ImGui::BeginChild("romm_settings_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        if (kOverlayPages && retcomm::hub::overlay::enabled())
            draw_shell_romm_settings(hub, th, retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size));
        else
            draw_romm_settings_panel(hub, th);
        ImGui::EndChild();
    } else if (hub.show_psx_settings) {
        ImGui::BeginChild("psx_settings_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        draw_psx_settings_panel(hub, th, boxart);
        ImGui::EndChild();
    } else if (hub.show_snes_settings) {
        ImGui::BeginChild("snes_settings_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        draw_snes_settings_panel(hub, th, boxart);
        ImGui::EndChild();
#if defined(RETCOMM_HUB_HAVE_PLAY)
    } else if (hub.show_core_settings) {
        ImGui::BeginChild("core_settings_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        draw_core_settings_panel(hub, th, boxart);
        ImGui::EndChild();
#endif
    } else if (hub.library_nav == retcomm::hub::LibraryNav::Detail) {
        // One title, full window: the page splits itself into info + actions.
        ImGui::BeginChild("title_page_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        if (retcomm::hub::overlay::enabled())
            draw_shell_detail(hub, boxart, th, window,
                              retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size));
        else
            draw_detail(hub, boxart, th, window);
        ImGui::EndChild();
    } else {
        // Home (platform cards) and the title grid each own the whole body.
        // Nothing is parked beside them; picking a card opens the next page.
        ImGui::BeginChild("home", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        draw_hub_root(hub, th, boxart);
        ImGui::EndChild();
    }
}

namespace {
const TitleRow* find_row(const std::vector<TitleRow>& rows, const std::string& id, int* index) {
    for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i].id == id) {
            if (index) *index = static_cast<int>(i);
            return &rows[i];
        }
    return nullptr;
}

} // namespace

void draw_shell_home(HubModel& hub, BoxartCache& boxart, const Theme& th,
                     const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    const std::vector<std::string> recent = hub.recent_titles();
    std::string play_id;      // started after the rows' lock is released
    int open_index = -1;      // a tile tapped
    bool go_library = false, go_updates = false, go_netplay = false;

    ImGui::BeginChild("##shome", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    const float gap = 14.f;
    const float avail = ImGui::GetContentRegionAvail().x;
    const bool two_cols = avail >= 640.f;
    const float left_w = two_cols ? std::floor(avail * 0.56f) : avail;
    const float right_w = two_cols ? avail - left_w - gap : avail;

    std::string launcher_latest;
    bool launcher_upd = false;
    int game_updates = 0;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        launcher_latest = hub.launcher_latest_tag;
        launcher_upd = hub.launcher_update_available;
        game_updates = hub.game_updates_prompt_count;
    }

    {
        std::lock_guard<std::mutex> lock(hub.mu);
        // Continue playing: the newest title still in the library.
        int hero_index = -1;
        const TitleRow* hero = nullptr;
        for (const std::string& id : recent)
            if ((hero = find_row(hub.rows, id, &hero_index))) break;

        ov::begin_card("##shome_hero", "Continue playing", left_w);
        if (hero) {
            ImGui::SetWindowFontScale(1.45f);
            ImGui::TextUnformatted(hero->name.c_str());
            ImGui::SetWindowFontScale(1.f);
            ov::muted((std::string(platform_display_name(hero->platform)) +
                       (hero->installed ? "" : "  -  not installed")).c_str());
            ImGui::Dummy(ImVec2(0.f, 8.f));
            const bool can_play = hero->installed && !hub.launch_running.load();
            ImGui::BeginDisabled(!can_play);
            if (ov::action_button("Play", true)) play_id = hero->id;
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ov::action_button("Details", false)) {
                hub.library_platform = hero->platform;
                open_index = hero_index;
            }
        } else {
            ov::muted("Nothing played yet. Pick a game from the Library.");
            ImGui::Dummy(ImVec2(0.f, 8.f));
            if (ov::action_button("Open library", true)) go_library = true;
        }
        ov::end_card();

        // Recently played.
        ImGui::Dummy(ImVec2(0.f, gap));
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextUnformatted("RECENTLY PLAYED");
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0.f, 4.f));
        const float tile_w = m.compact ? 120.f : 150.f;
        const float avail_w = left_w;
        const int per_row = std::max(1, static_cast<int>((avail_w + gap) / (tile_w + gap)));
        int shown = 0;
        float row_h = 0.f;
        const ImVec2 origin = ImGui::GetCursorPos();
        float y = origin.y;
        for (const std::string& id : recent) {
            int idx = -1;
            const TitleRow* r = find_row(hub.rows, id, &idx);
            if (!r) continue;
            if (shown >= 8) break;
            const int col = shown % per_row;
            if (col == 0 && shown > 0) {
                y += row_h + gap;
                row_h = 0.f;
            }
            ImGui::PushID(r->id.c_str());
            ImGui::SetCursorPos(ImVec2(origin.x + static_cast<float>(col) * (tile_w + gap), y));
            const ImVec2 tile_min = ImGui::GetCursorScreenPos();
            const BoxartTexture* tex =
                r->boxart_path.empty() ? nullptr : boxart.get(r->id, r->boxart_path);
            ImVec4 badge = chip_color(*r, th);
            const float tile_h = draw_grid_tile(
                tile_min, tile_w, false, th, tex, platform_boxart_aspect(r->platform),
                r->name.c_str(), nullptr, &badge, false, !r->installed, r->update_available,
                tile_status_icon(*r), false, false, 1.f);
            ImGui::SetCursorScreenPos(tile_min);
            if (retcomm::hub::overlay::nav_button("##tile", ImVec2(tile_w, tile_h), ImGuiButtonFlags_EnableNav)) {
                hub.library_platform = r->platform;
                open_index = idx;
            }
            if (ImGui::IsItemFocused())
                ImGui::GetWindowDrawList()->AddRect(
                    tile_min, ImVec2(tile_min.x + tile_w, tile_min.y + tile_h),
                    ImGui::ColorConvertFloat4ToU32(th.focus), th.radius_sm, 0, 3.f);
            row_h = std::max(row_h, tile_h);
            ++shown;
            ImGui::PopID();
        }
        if (shown > 0) {
            ImGui::SetCursorPos(ImVec2(origin.x, y + row_h + gap));
            ImGui::Dummy(ImVec2(0.f, 0.f));
        }
    }

    // The summaries: beside the hero on a wide screen, below it on a narrow one.
    if (two_cols) {
        ImGui::SetCursorPos(ImVec2(left_w + gap, 0.f));
    } else {
        ImGui::Dummy(ImVec2(0.f, gap));
    }
    ImGui::BeginChild("##shome_right", ImVec2(right_w, 0.f),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ov::begin_card("##shome_updates", "Updates", right_w);
    {
        ov::kv("Retro Launcher", launcher_upd ? launcher_latest : "up to date", launcher_upd);
        ov::kv("Game updates", game_updates > 0 ? std::to_string(game_updates) : "none",
               game_updates > 0);
        ImGui::Dummy(ImVec2(0.f, 6.f));
        if (ov::action_button("Open updates", false)) go_updates = true;
    }
    ov::end_card();
    ImGui::Dummy(ImVec2(0.f, 10.f));
    ov::begin_card("##shome_net", "Netplay", right_w);
    ov::muted("Rooms, seats and invite codes.");
    ImGui::Dummy(ImVec2(0.f, 6.f));
    if (ov::action_button("Open netplay", false)) go_netplay = true;
    ov::end_card();
    ImGui::EndChild(); // ##shome_right
    ImGui::EndChild(); // ##shome

    if (!play_id.empty()) hub.start_job(HubJob::Launch, play_id);
    if (open_index >= 0) {
        g_shell_tab = 1;
        open_title_page(hub, open_index);
    }
    if (go_library) shell_select_tab(hub, 1);
    if (go_updates) shell_select_tab(hub, 3);
    if (go_netplay) shell_select_tab(hub, 2);
}

void draw_shell_updates(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    (void)th;
    (void)m;
    std::string launcher_latest, status;
    bool launcher_upd = false;
    int game_updates = 0;
    std::vector<std::pair<std::string, std::string>> pending; // name, latest tag
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        launcher_upd = hub.launcher_update_available;
        launcher_latest = hub.launcher_latest_tag;
        game_updates = hub.game_updates_prompt_count;
        status = hub.status;
        for (const TitleRow& r : hub.rows)
            if (r.installed && r.update_available) pending.emplace_back(r.name, r.latest_tag);
    }
    const bool busy = hub.job_running.load();
    const retcomm::RetcommInstallInfo install = retcomm::retcomm_install_info();
    ImGui::BeginChild("##supdates", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    const float w = ImGui::GetContentRegionAvail().x;

    ov::begin_card("##su_launcher", "Retro Launcher", w);
    ov::kv("Installed", retcomm::retcomm_app_version());
    ov::kv("Latest release", launcher_latest.empty() ? "not checked" : launcher_latest, launcher_upd);
    if (!launcher_latest.empty() && !launcher_upd)
        ov::kv("Status", "up to date for this device");
    ov::kv("Channel", install.channel_id.empty() ? "dev" : install.channel_id);
    ImGui::Dummy(ImVec2(0.f, 6.f));
    ImGui::BeginDisabled(busy);
    if (ov::action_button("Check for updates", !launcher_upd)) hub.start_job(HubJob::CheckUpdates);
    ImGui::EndDisabled();
    if (launcher_upd && install.self_update_supported) {
        ImGui::SameLine();
        ImGui::BeginDisabled(busy);
        if (ov::action_button("Update Retro", true)) hub.start_job(HubJob::SelfUpdate);
        ImGui::EndDisabled();
    } else if (launcher_upd) {
        ov::muted(install.hint.empty() ? "This build is not updated in place." : install.hint.c_str());
    }
    ov::end_card();

    ImGui::Dummy(ImVec2(0.f, 10.f));
    ov::begin_card("##su_catalog", "Catalog", w);
    ov::kv("Release", hub.catalog.release_tag.empty() ? "none" : hub.catalog.release_tag);
    ov::kv("Games on this device", std::to_string(hub.catalog.titles.size()));
    ImGui::Dummy(ImVec2(0.f, 6.f));
    ImGui::BeginDisabled(busy);
    if (ov::action_button("Refresh catalog", false)) hub.start_job(HubJob::RefreshCatalog);
    ImGui::EndDisabled();
    ov::end_card();

    ImGui::Dummy(ImVec2(0.f, 10.f));
    ov::begin_card("##su_games", "Games and cores", w);
    if (pending.empty()) {
        ov::muted(game_updates > 0 ? "Updates were found; open the library to apply them."
                                   : "Everything installed is up to date.");
    } else {
        for (const auto& [name, tag] : pending) ov::kv(name.c_str(), tag, true);
        ImGui::Dummy(ImVec2(0.f, 6.f));
        ImGui::BeginDisabled(busy);
        if (ov::action_button("Update all", true)) hub.queue_all_updates();
        ImGui::EndDisabled();
    }
    ov::end_card();

    if (!status.empty()) {
        ImGui::Dummy(ImVec2(0.f, 10.f));
        ov::muted(status.c_str());
    }
    ImGui::EndChild();
}

void draw_shell_settings(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    (void)th;
    ImGui::BeginChild("##ssettings", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    const std::string rom_root = hub.cfg.library_root.string();
    if (ov::list_row(m, "lib", "Library settings", rom_root.empty() ? "not set" : rom_root))
        hub.open_settings();
    if (ov::list_row(m, "romm", "RomM sync")) hub.open_romm_settings();
    if (ov::list_row(m, "scan", "Add / scan files")) hub.pending_open_library = true;
#if defined(RETCOMM_HUB_HAVE_PLAY)
    if (ov::list_row(m, "hotkeys", "Hotkeys", "same for every core")) open_global_settings(hub, "Hotkeys");
    if (ov::list_row(m, "overlay", "In-game overlay", "FPS, volume")) open_global_settings(hub, "In-game overlay");
#endif
    if (ov::list_row(m, "log", "Activity log", "also the ` key")) hub.log_overlay_open = true;
    ImGui::EndChild();
}


// ---- the overlay shell: Library and the game page ---------------------------------

int g_lib_filter = 0;       // 0 all, 1 installed, 2 with an update
bool g_detail_all = false;  // the game page's "All options" rows
int g_opt_sub = 0;          // 0 main, 1 saves, 2 game data, 3 texture packs
int g_opt_slot = 0;         // which save slot the saves page shows
bool g_opt_steam_remove = false;
std::string g_opt_pack;
std::string g_opt_rename;

bool title_options_step_back() {
    if (!g_detail_all) return false;
    if (g_opt_sub != 0) g_opt_sub = 0;
    else g_detail_all = false;
    retcomm::hub::overlay::row_info_reset();
    return true;
}
int g_detail_last = -2;

void shell_platform_settings(HubModel& hub, const std::string& platform, const TitleRow* row) {
#if defined(RETCOMM_HUB_HAVE_PLAY)
    if (core_settings_platform(platform)) {
        open_core_settings_for_library(hub, platform, row);
        return;
    }
#endif
    if (retcomm::is_snes_platform(platform)) hub.open_snes_settings();
    else hub.open_psx_settings();
}

// The Cores tab: one card per core. A core's settings (its options, its
// controls) are reached from here, not from a page named after the platform.
void draw_shell_cores(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    (void)th;
    std::map<std::string, int> games;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        for (const TitleRow& r : hub.rows)
            if (!r.platform.empty()) ++games[r.platform];
    }
    std::string open_platform;
    ImGui::BeginChild("##scores", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    ImGui::SetWindowFontScale(1.25f);
    ImGui::TextUnformatted("Cores");
    ImGui::SetWindowFontScale(1.f);
    ov::muted("Each core has its own settings and controls.");
    ImGui::Dummy(ImVec2(0, 8));
    if (games.empty()) ov::muted("No games yet: add games in the Library and their cores appear here.");
    const float gap = 14.f;
    const float avail = ImGui::GetContentRegionAvail().x;
    const int cols = std::max(1, static_cast<int>((avail + gap) / (m.compact ? 250.f : 300.f + gap)));
    const float cw = (avail - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float ch = m.compact ? 116.f : 168.f;
    static const ImU32 kArt[][2] = {{IM_COL32(109, 63, 224, 255), IM_COL32(34, 166, 201, 255)},
                                    {IM_COL32(138, 63, 154, 255), IM_COL32(233, 116, 138, 255)},
                                    {IM_COL32(13, 110, 134, 255), IM_COL32(127, 214, 194, 255)}};
    int idx = 0;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (const auto& [plat, count] : games) {
        if (idx % cols) ImGui::SameLine(0, gap);
        ImGui::PushID(plat.c_str());
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const bool pressed = retcomm::hub::overlay::nav_button("##core", ImVec2(cw, ch), ImGuiButtonFlags_EnableNav);
        const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
        const ImVec2 p1(p0.x + cw, p0.y + ch);
        ov::card_frame(p0, p1, hot, ImGui::IsItemFocused() && ImGui::GetIO().NavVisible, 14.f);
        // The art: the platform's short name on a gradient.
        const float art_h = ch * 0.46f;
        const ImU32* c = kArt[idx % 3];
        dl->AddRectFilledMultiColor(ImVec2(p0.x + 12.f, p0.y + 12.f), ImVec2(p1.x - 12.f, p0.y + 12.f + art_h),
                                    c[0], c[1], c[1], c[0]);
        std::string tag = plat;
        for (char& ch2 : tag) ch2 = static_cast<char>(std::toupper(static_cast<unsigned char>(ch2)));
        ImGui::SetWindowFontScale(1.6f);
        const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
        dl->AddText(ImVec2(p0.x + (cw - ts.x) * 0.5f, p0.y + 12.f + (art_h - ts.y) * 0.5f),
                    IM_COL32(255, 255, 255, 255), tag.c_str());
        ImGui::SetWindowFontScale(1.f);
        std::string name = platform_display_name(plat);
        std::string sub = std::to_string(count) + (count == 1 ? " game" : " games");
#if defined(RETCOMM_HUB_HAVE_PLAY)
        if (core_settings_platform(plat)) {
            const retcomm::hub::CoreDescription d =
                retcomm::hub::load_description_cache(hub.paths.data_dir, plat);
            if (d.ok) {
                name = d.core_id;
                sub = std::string(platform_display_name(plat)) + "  \xC2\xB7  " + d.core_version +
                      "  \xC2\xB7  " + sub;
            }
        }
#endif
        dl->AddText(ImVec2(p0.x + 16.f, p0.y + 12.f + art_h + 8.f), IM_COL32(233, 237, 248, 255), name.c_str());
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 0.88f,
                    ImVec2(p0.x + 16.f, p0.y + 12.f + art_h + 10.f + ImGui::GetTextLineHeight()),
                    IM_COL32(153, 163, 188, 255), sub.c_str());
        if (pressed) open_platform = plat;
        ImGui::PopID();
        ++idx;
    }
    ImGui::EndChild();
    if (!open_platform.empty()) shell_platform_settings(hub, open_platform, nullptr);
}

// The platform cards, then one platform's covers.
void draw_shell_library(HubModel& hub, BoxartCache& boxart, const Theme& th,
                        const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    std::string enter_platform;
    int open_index = -1;
    bool platform_settings = false;
    const bool platforms_level = hub.library_nav == retcomm::hub::LibraryNav::Platforms;
    if (platforms_level) g_detail_all = false;

    ImGui::BeginChild("##slib", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    draw_library_search(hub);
    ImGui::Dummy(ImVec2(0.f, 6.f));
    const bool searching = library_search_active(hub);
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        const float gap = 14.f;
        const float avail = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (platforms_level) {
            std::map<std::string, std::pair<int, int>> counts; // total, installed
            for (const TitleRow& r : hub.rows) {
                if (r.platform.empty() || !title_passes_library_filter(r, hub)) continue;
                ++counts[r.platform].first;
                if (r.installed) ++counts[r.platform].second;
            }
            if (counts.empty() && searching) {
                draw_search_no_matches(hub, th);
            } else if (counts.empty()) {
                ov::muted("No games for this device yet. Games run here through a core: install a "
                          "title bundle from Settings, Add / scan files, Install title (.zip).");
            }
            const float target = m.compact ? 250.f : 300.f;
            const int cols = std::max(1, static_cast<int>((avail + gap) / (target + gap)));
            const float w = (avail - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
            const float h = m.compact ? 124.f : 150.f;
            const ImVec2 origin = ImGui::GetCursorPos();
            int i = 0;
            for (const auto& [plat, count] : counts) {
                const int col = i % cols, row = i / cols;
                ImGui::SetCursorPos(ImVec2(origin.x + static_cast<float>(col) * (w + gap),
                                           origin.y + static_cast<float>(row) * (h + gap)));
                const ImVec2 p0 = ImGui::GetCursorScreenPos();
                ImGui::PushID(plat.c_str());
                // Choosing the Library tab leaves the ring on the tab, like every other tab.
                hub.home_focus_pending = false;
                if (retcomm::hub::overlay::nav_button("##plat", ImVec2(w, h), ImGuiButtonFlags_EnableNav))
                    enter_platform = plat;
                const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
                const ImVec2 p1(p0.x + w, p0.y + h);
                ov::card_frame(p0, p1, hot, ImGui::IsItemFocused());
                float text_x = p0.x + 18.f;
                const fs::path icon = platform_icon_path(plat);
                if (const BoxartTexture* tex =
                        icon.empty() ? nullptr : boxart.get(std::string("platform:") + plat, icon);
                    tex && tex->width > 0) {
                    const float iw = std::min(84.f, w * 0.34f);
                    const float ih = iw * static_cast<float>(tex->height) / static_cast<float>(tex->width);
                    dl->AddImage(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)),
                                 ImVec2(p0.x + 16.f, p0.y + (h - ih) * 0.5f),
                                 ImVec2(p0.x + 16.f + iw, p0.y + (h + ih) * 0.5f));
                    text_x = p0.x + 16.f + iw + 16.f;
                }
                ImGui::SetWindowFontScale(1.25f);
                dl->AddText(ImVec2(text_x, p0.y + h * 0.5f - (count.second > 0 ? 44.f : 30.f)),
                            ImGui::ColorConvertFloat4ToU32(th.text), platform_display_name(plat));
                ImGui::SetWindowFontScale(1.f);
                char games[48], inst[48];
                std::snprintf(games, sizeof games, "%d %s", count.first, count.first == 1 ? "game" : "games");
                std::snprintf(inst, sizeof inst, "%d installed", count.second);
                dl->PushClipRect(p0, p1, true); // never past the card's edge
                const float line = ImGui::GetTextLineHeight() + 4.f;
                float ty = p0.y + h * 0.5f - (count.second > 0 ? 8.f : -2.f);
                dl->AddText(ImVec2(text_x, ty), ImGui::ColorConvertFloat4ToU32(th.text_muted), games);
                if (count.second > 0)
                    dl->AddText(ImVec2(text_x, ty + line), ImGui::ColorConvertFloat4ToU32(th.good), inst);
                dl->PopClipRect();
                ImGui::PopID();
                ++i;
            }
            const int rows = (i + cols - 1) / cols;
            ImGui::SetCursorPos(ImVec2(origin.x, origin.y + static_cast<float>(rows) * (h + gap)));
            ImGui::Dummy(ImVec2(0.f, 0.f));
        } else {
            const std::string plat = hub.library_platform;
            // Header: the platform, how many, the filter chips, its settings.
            int total = 0;
            for (const TitleRow& r : hub.rows)
                if (r.platform == plat && title_passes_library_filter(r, hub)) ++total;
            ImGui::SetWindowFontScale(1.3f);
            ImGui::TextUnformatted(platform_display_name(plat));
            ImGui::SetWindowFontScale(1.f);
            ImGui::SameLine();
            ImGui::TextColored(th.text_muted, "%d %s", total, total == 1 ? "game" : "games");
            static const char* kChips[] = {"All", "Installed", "Updates"};
            const float chips_w = 3 * 110.f + 2 * 8.f + 190.f;
            if (avail > chips_w + 200.f) {
                ImGui::SameLine(avail - chips_w);
            } else {
                ImGui::Dummy(ImVec2(0.f, 4.f));
            }
            for (int c = 0; c < 3; ++c) {
                if (c) ImGui::SameLine();
                ImGui::PushID(c);
                if (ov::action_button(kChips[c], g_lib_filter == c, 110.f)) g_lib_filter = c;
                ImGui::PopID();
            }
            ImGui::SameLine();
            if (ov::action_button("Platform settings", false)) platform_settings = true;
            ImGui::Dummy(ImVec2(0.f, 10.f));

            std::unordered_set<std::string> queued;
            for (const auto& q : hub.job_queue)
                if (!q.title_id.empty() && retcomm::hub::hub_job_is_queueable(q.job))
                    queued.insert(q.title_id);
            const bool install_busy = hub.job_running.load() && retcomm::hub::hub_job_is_install(hub.job);
            const std::string busy_id = install_busy ? hub.job_title_id : std::string();

            auto shown = [&](const TitleRow& r) {
                if (r.platform != plat || !title_passes_library_filter(r, hub)) return false;
                if (g_lib_filter == 1) return r.installed;
                if (g_lib_filter == 2) return r.update_available;
                return true;
            };
            // The ring goes to the selected card; pin the selection to one drawn.
            {
                bool sel_drawn = false;
                int first = -1;
                for (int i = 0; i < static_cast<int>(hub.rows.size()); ++i) {
                    if (!shown(hub.rows[static_cast<size_t>(i)])) continue;
                    if (first < 0) first = i;
                    if (i == hub.selected) sel_drawn = true;
                }
                if (!sel_drawn && first >= 0) hub.selected = first;
            }
            const float aspect = platform_boxart_aspect(plat);
            const float prefer = m.compact ? 124.f : (aspect >= 0.95f ? 176.f : 150.f);
            const int cols = std::max(1, static_cast<int>((avail + gap) / (prefer + gap)));
            const float tile_w = (avail - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
            const ImVec2 origin = ImGui::GetCursorPos();
            float y = origin.y, row_h = 0.f;
            int n = 0;
            for (int i = 0; i < static_cast<int>(hub.rows.size()); ++i) {
                const TitleRow& r = hub.rows[static_cast<size_t>(i)];
                if (!shown(r)) continue;
                const int col = n % cols;
                if (n > 0 && col == 0) {
                    y += row_h + gap;
                    row_h = 0.f;
                }
                ImGui::PushID(r.id.c_str());
                ImGui::SetCursorPos(ImVec2(origin.x + static_cast<float>(col) * (tile_w + gap), y));
                const ImVec2 tile_min = ImGui::GetCursorScreenPos();
                const bool busy = r.id == busy_id;
                const bool is_queued = !busy && queued.count(r.id) > 0;
                const BoxartTexture* tex =
                    r.boxart_path.empty() ? nullptr : boxart.get(r.id, r.boxart_path);
                ImVec4 badge = is_queued ? th.focus : chip_color(r, th);
                const TileStatusIcon status = is_queued ? TileStatusIcon::Queued : tile_status_icon(r);
                const bool rom_ready = r.has_rom && !r.installed && !r.install_dir_present &&
                                       !r.update_available;
                const float tile_h = draw_grid_tile(
                    tile_min, tile_w, hub.selected == i, th, tex, aspect, r.name.c_str(), nullptr,
                    &badge, busy, !r.installed || r.update_available || is_queued,
                    r.update_available && !is_queued, status, is_queued, rom_ready && !is_queued, 1.f);
                ImGui::SetCursorScreenPos(tile_min);
                if (hub.grid_focus_pending && hub.selected == i &&
                    ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                    hub.grid_focus_pending = false;
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                if (retcomm::hub::overlay::nav_button("##tile", ImVec2(tile_w, tile_h), ImGuiButtonFlags_EnableNav))
                    open_index = i;
                if (ImGui::IsItemFocused()) {
                    dl->AddRect(tile_min, ImVec2(tile_min.x + tile_w, tile_min.y + tile_h),
                                ImGui::ColorConvertFloat4ToU32(th.focus), th.radius_sm, 0, 3.f);
                    if (hub.selected != i) {
                        hub.selected = i;
                        hub.detail_scroll_top = true;
                    }
                }
                row_h = std::max(row_h, tile_h);
                ++n;
                ImGui::PopID();
            }
            if (n == 0 && searching) draw_search_no_matches(hub, th);
            else if (n == 0) ov::muted(g_lib_filter == 0 ? "No games here yet." : "Nothing matches this filter.");
            ImGui::SetCursorPos(ImVec2(origin.x, y + row_h + gap));
            ImGui::Dummy(ImVec2(0.f, 0.f));
        }
    }
    ImGui::EndChild();

    if (!enter_platform.empty()) {
        g_shell_tab = 1;
        enter_platform_titles(hub, enter_platform.c_str());
    }
    if (open_index >= 0) {
        g_detail_all = false;
        open_title_page(hub, open_index);
    }
    if (platform_settings) shell_platform_settings(hub, hub.library_platform, nullptr);
}

void draw_shell_title_options(HubModel& hub, const Theme& th, SDL_Window* window,
                              const retcomm::hub::overlay::Metrics& m);

// One game: its cover, name and state, the one thing to do next, and rows for
// the rest. "All options" opens the full page the hub has always had.
void draw_shell_detail(HubModel& hub, BoxartCache& boxart, const Theme& th, SDL_Window* window,
                       const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    if (g_detail_all) {
        if (hub.selected != g_detail_last) g_detail_last = hub.selected;
        draw_shell_title_options(hub, th, window, m);
        return;
    }
    if (hub.selected != g_detail_last) g_detail_last = hub.selected;

    TitleRow row;
    bool have = false;
    bool busy_here = false;
    std::string status_line;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        have = hub.selected >= 0 && hub.selected < static_cast<int>(hub.rows.size());
        if (have) row = hub.rows[static_cast<size_t>(hub.selected)];
        busy_here = hub.job_running.load() && hub.job_title_id == row.id;
        status_line = hub.status;
    }
    if (!have) {
        go_back_to_titles(hub);
        return;
    }

    bool play = false, mods = false, settings = false, all = false;
    ImGui::BeginChild("##sdetail", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    const float avail = ImGui::GetContentRegionAvail().x;
    const bool wide = avail >= 600.f;
    const float cover_w = wide ? std::min(260.f, avail * 0.30f) : std::min(200.f, avail);
    const float gap = 20.f;

    // Cover.
    const float aspect = platform_boxart_aspect(row.platform);
    const float cover_h = cover_w / std::max(0.4f, aspect);
    {
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(cover_w, cover_h));
        const BoxartTexture* tex = row.boxart_path.empty() ? nullptr : boxart.get(row.id, row.boxart_path);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (tex && tex->width > 0) {
            const float s = std::min(cover_w / static_cast<float>(tex->width),
                                     cover_h / static_cast<float>(tex->height));
            const float iw = static_cast<float>(tex->width) * s, ih = static_cast<float>(tex->height) * s;
            dl->AddImageRounded(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)),
                                ImVec2(p0.x, p0.y), ImVec2(p0.x + iw, p0.y + ih), ImVec2(0, 0),
                                ImVec2(1, 1), IM_COL32_WHITE, 12.f);
        } else {
            ov::card_frame(p0, ImVec2(p0.x + cover_w, p0.y + cover_h), false, false);
        }
    }
    if (wide) ImGui::SameLine(0.f, gap);
    else ImGui::Dummy(ImVec2(0.f, 12.f));

    ImGui::BeginChild("##sdetail_info", ImVec2(0.f, 0.f),
                      wide ? ImGuiChildFlags_NavFlattened : (ImGuiChildFlags_NavFlattened | ImGuiChildFlags_AutoResizeY));
    ImGui::SetWindowFontScale(1.5f);
    ImGui::TextWrapped("%s", row.name.c_str());
    ImGui::SetWindowFontScale(1.f);
    std::string sub = platform_display_name(row.platform);
    if (!row.installed_tag.empty()) sub += "  -  " + row.installed_tag;
    ImGui::TextColored(th.text_muted, "%s", sub.c_str());
    ImGui::TextColored(chip_color(row, th), "%s", chip_label(row));
    if (!row.description.empty()) {
        ImGui::Dummy(ImVec2(0.f, 6.f));
        ov::muted(row.description.c_str());
    }
    ImGui::Dummy(ImVec2(0.f, 12.f));

    if (busy_here) {
        ov::muted(status_line.empty() ? "Working..." : status_line.c_str());
    } else if (row.installed) {
        ImGui::BeginDisabled(hub.launch_running.load());
        if (ov::action_button("Play", true, 180.f)) play = true;
        ImGui::EndDisabled();
        if (row.update_available) {
            ImGui::SameLine();
            if (ov::action_button("Update available...", false)) all = true;
        }
    } else {
        std::string why = !row.install_issue.empty() ? row.install_issue
                          : row.has_rom             ? "Ready to install."
                                                    : "Not installed yet.";
        ov::muted(why.c_str());
        ImGui::Dummy(ImVec2(0.f, 4.f));
        if (ov::action_button("Install...", true, 180.f)) all = true;
    }
    ImGui::Dummy(ImVec2(0.f, 14.f));

    if (ov::list_row(m, "set", (std::string(platform_display_name(row.platform)) + " settings").c_str()))
        settings = true;
    if (row.installed && ov::list_row(m, "mods", "Mods")) mods = true;
    if (ov::list_row(m, "all", "All options", "ROM, BIOS, saves, texture packs, manage")) all = true;
    ImGui::EndChild();
    ImGui::EndChild();

    if (play) {
        if (hub.cfg.check_updates_before_launch) {
            const auto* t = hub.catalog.find(row.id);
            hub.start_job(t && !t->release.github.empty() ? HubJob::CheckLaunchUpdate : HubJob::Launch,
                          row.id);
        } else {
            hub.start_job(HubJob::Launch, row.id);
        }
    }
    if (mods) hub.pending_open_mods = true;
    if (settings) shell_platform_settings(hub, row.platform, &row);
    if (all) g_detail_all = true;
}

// The shell: tabs on top, the page in the body, hints (or Save / Cancel while a
// settings page holds edits) along the bottom.
// The launcher's mark in the top bar's corner (assets/retcomm.png).
void set_overlay_mark(BoxartCache& boxart) {
    static const fs::path logo = find_hub_logo_path();
    const BoxartTexture* tex = logo.empty() ? nullptr : boxart.get("hub:logo", logo);
    retcomm::hub::overlay::set_mark_texture(tex && tex->gl_id ? static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id))
                                                               : 0);
}

void draw_overlay_shell(HubModel& hub, const Theme& th, BoxartCache& boxart, SDL_Window* window) {
    namespace ov = retcomm::hub::overlay;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ov::Metrics m = ov::metrics(vp->Size);
    if (hub.hub_refocus_pending) {
        ImGui::SetNextWindowFocus();
        hub.hub_refocus_pending = false;
    }
    ov::begin("##hub", 1.f, /*solid=*/true, /*keep_back=*/true);
    set_overlay_mark(boxart);

    const int tab_now = shell_tab_now(hub);
    const bool settings_open = hub.show_settings || hub.show_romm_settings ||
                               hub.show_psx_settings || hub.show_snes_settings;
    const bool dirty = any_settings_page_open(hub) && active_settings_dirty(hub);
    std::string job_line;
    if (hub.job_running.load()) {
        std::lock_guard<std::mutex> lock(hub.mu);
        job_line = hub.status;
    }
    const int clicked = ov::tab_bar(m, {"Home", "Library", "Netplay", "Updates", "Cores", "Settings"},
                                    tab_now, !dirty, job_line);
    if (clicked >= 0 && clicked != tab_now) shell_select_tab(hub, clicked);
    // A title page, a title grid or the Mods page: a Back a finger can reach
    // (B does the same). The clock is to its right.
    if (hub.show_mods_page || hub.library_nav != retcomm::hub::LibraryNav::Platforms) {
        const ImVec2 wp = ImGui::GetWindowPos();
        const float back_w = ImGui::CalcTextSize("Back").x + 44.f;
        const float clock_w = ImGui::CalcTextSize(ov::clock_text().c_str()).x;
        ImGui::SetCursorScreenPos(ImVec2(wp.x + ImGui::GetWindowWidth() - m.pad - clock_w - 16.f - back_w,
                                         wp.y + (m.top - ImGui::GetFrameHeight() - 8.f) * 0.5f));
        if (ov::action_button("Back", false, back_w)) shell_back_fallback(hub);
    }

    const bool keys_free =
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        !ImGui::IsAnyItemActive() && !hub.log_overlay_open && !hub.show_setup;
    // LB / RB step through the tabs.
    if (keys_free && !dirty) {
        static const int order[] = {0, 1, 2, 3, 4, 5};
        int at = 0;
        for (int i = 0; i < 6; ++i)
            if (order[i] == tab_now) at = i;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) && at > 0)
            shell_select_tab(hub, order[at - 1]);
        else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) && at < 5)
            shell_select_tab(hub, order[at + 1]);
    }

    const bool had_b = keys_free && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                     ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
    const auto nav_before = hub.library_nav;
    const bool open_before[] = {hub.show_mods_page,      hub.show_netplay,      hub.show_library_panel,
                                hub.show_settings,       hub.show_romm_settings, hub.show_psx_settings,
                                hub.show_snes_settings,  hub.show_core_settings};

    ov::begin_body(m, "##shell_body");
    draw_hub_pages(hub, th, boxart, window);
    ov::end_body();

    if (had_b) {
        const bool open_after[] = {hub.show_mods_page,      hub.show_netplay,      hub.show_library_panel,
                                   hub.show_settings,       hub.show_romm_settings, hub.show_psx_settings,
                                   hub.show_snes_settings,  hub.show_core_settings};
        bool same = nav_before == hub.library_nav;
        for (size_t i = 0; i < sizeof(open_before) / sizeof(open_before[0]); ++i)
            same = same && open_before[i] == open_after[i];
        if (same) shell_back_fallback(hub);
    }

    // The legend; Save and Cancel take its right side while a settings page holds edits.
    if (settings_open) {
        ov::legend(m, {{"A", "Select"}, {"B", "Cancel"}}, {});
        const float h = ImGui::GetWindowHeight();
        const float w = ImGui::GetWindowWidth();
        const ImVec2 wp = ImGui::GetWindowPos();
        const float bh = ImGui::GetFrameHeight() + 8.f;
        const float y = wp.y + h - m.legend * 0.5f - bh * 0.5f;
        const float save_w = ImGui::CalcTextSize("Save").x + 56.f;
        const float cancel_w = ImGui::CalcTextSize("Cancel").x + 56.f;
        float x = wp.x + w - m.pad - save_w;
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        if (ov::action_button("Save", true, save_w) && save_active_settings(hub))
            close_settings_pages(hub);
        x -= 10.f + cancel_w;
        ImGui::SetCursorScreenPos(ImVec2(x, y));
        if (ov::action_button("Cancel", false, cancel_w)) close_settings_pages(hub);
        if (dirty) {
            const char* t = "unsaved changes";
            const ImVec2 ts = ImGui::CalcTextSize(t);
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(x - 18.f - ts.x, wp.y + h - m.legend * 0.5f - ts.y * 0.5f),
                ImGui::ColorConvertFloat4ToU32(th.warn), t);
        }
    } else if (tab_now == 4 && hub.show_core_settings) {
        ov::legend(m, {{"A", "Select"}, {"B", "Back"}}, {});
    } else {
        ov::legend(m, {{"A", "Select"}, {"B", "Back"}}, {{"LB / RB", "Switch tab"}});
    }
    // The window stays open: the wizard, prompts and toasts after it draw inside
    // "##hub", and the main loop ends it (overlay::end) where it always did.
}

} // namespace

#if defined(RETCOMM_HUB_HAVE_PLAY)
// Direct mode (Retro-Runtime docs/HOST_LIFECYCLE.md §3): `--run-core` runs one core's
// title in this window. No library pages, no setup wizard -- the same host a
// standalone release is. It opens on the title's home page (run_direct_home);
// `--boot` plays at once and exits when the player closes the game.
struct DirectPlay {
    bool active = false; // --run-core / --core and no title found: Direct mode
    // --boot: play at once and exit with the game (the pre-revision-3 Direct
    // mode). Without it Direct mode opens the title's home page first.
    bool boot = false;
    retcomm::hub::PlayArgs args;

    // Title-app mode (src/hub/hub_title.hpp, docs/RELEASES.md): this hub is
    // one title's app. Every path below is absolute.
    bool title_mode = false;
    fs::path title_arg;       // --title (title.json or its directory)
    fs::path runner;          // --runner
    fs::path hub;             // --hub
    // `hub` was not given: it is a newer hub the Update page installed
    // (hub_update.hpp), which this app now runs on.
    bool hub_auto = false;
    bool check_title = false; // --check-title
    std::string cli_rom;      // --rom as given (absolute); args.rom is the resolved one
    bool core_given = false, package_given = false, title_dir_given = false;
    // The config's developer paths are in use (Update page, Browse): the core
    // in args.core, and `hub` is the dev hub this one hands over to.
    bool core_dev = false, hub_dev = false;
    // Set when a hand-chosen core did not match the game package's module ABI
    // (setup_title_app): what was started instead, or why it will not load.
    std::string core_abi_note;
    retcomm::hub::TitleInfo title;
    std::string title_error;  // title.json could not be used
    retcomm::hub::AppAnchor anchor;
    retcomm::hub::TitleDataDir data;
    retcomm::hub::RomChoice rom;
    // Sessions, saves and option values: the title's id in title-app mode;
    // empty = the package's stem, else the core's (Direct mode).
    std::string title_key;
};

// Every flag that takes a path: absolutized against the launch directory
// before anything else (SHIPPING.md §5), and again when --hub hands the
// command line on.
bool is_path_flag(const std::string& a) {
    return a == "--run-core" || a == "--core" || a == "--package" || a == "--rom" ||
           a == "--title-dir" || a == "--tpak1-rom" || a == "--tpak1-save" || a == "--title" ||
           a == "--runner" || a == "--hub";
}

DirectPlay parse_direct_play(const std::vector<std::string>& argv, const fs::path& cwd) {
    DirectPlay d;
    auto abs = [&](const std::string& v) {
        return retcomm::hub::absolute_from(retro::corelink::utf8_path(v), cwd);
    };
    auto abs_s = [&](const std::string& v) { return retro::corelink::path_utf8(abs(v)); };
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        const bool has_val = i + 1 < argv.size();
        if ((a == "--run-core" || a == "--core") && has_val) {
            d.core_given = true;
            d.args.core = abs(argv[++i]);
        } else if (a == "--package" && has_val) {
            d.package_given = true;
            d.args.package = abs(argv[++i]);
        } else if (a == "--rom" && has_val) {
            d.args.rom = abs_s(argv[++i]);
            d.cli_rom = d.args.rom;
        }
        else if (a == "--title-dir" && has_val) {
            d.title_dir_given = true;
            d.args.title_dir = abs(argv[++i]);
        } else if (a == "--tpak1-rom" && has_val) d.args.tpak_rom[0] = abs_s(argv[++i]);
        else if (a == "--tpak1-save" && has_val) d.args.tpak_save[0] = abs(argv[++i]);
        else if (a == "--title" && has_val) d.title_arg = abs(argv[++i]);
        else if (a == "--runner" && has_val) d.runner = abs(argv[++i]);
        else if (a == "--hub" && has_val) d.hub = abs(argv[++i]);
        else if (a == "--check-title") d.check_title = true;
        else if (a == "--no-gl") d.args.gl = false;
        else if (a == "--boot") d.boot = true;
        else if (a == "--opt" && has_val) {
            const std::string kv = argv[++i];
            const auto eq = kv.find('=');
            if (eq != std::string::npos) d.args.options[kv.substr(0, eq)] = kv.substr(eq + 1);
        }
    }
    return d;
}

// Title-app mode: the title, what the command line overrides in it, the app
// and its data dir, and the ROM. `create` makes the data dir (the window's
// launch); --check-title only reports where it would be.
void setup_title_app(DirectPlay& d, const fs::path& title_json, bool create) {
    using namespace retcomm::hub;
    d.title_mode = true;
    if (!load_title(title_json, d.title, &d.title_error)) return;
    const TitleInfo& t = d.title;
    if (!d.core_given) d.args.core = t.core;
    if (!d.package_given) d.args.package = t.package;
    if (!d.title_dir_given) d.args.title_dir = t.title_dir;
    d.args.default_options = t.defaults;
    // The title's opts under the command line's --opt.
    std::map<std::string, std::string> opts;
    for (const auto& [k, v] : t.opts) opts[k] = v;
    for (const auto& [k, v] : d.args.options) opts[k] = v;
    d.args.options = opts;
    d.title_key = t.id;

    d.anchor = locate_app(current_exe_path());
    d.data = resolve_title_data_dir(d.anchor, t.id);
    if (create) {
        std::string err;
        if (!ensure_title_data_dir(d.data, t.id, &err))
            std::fprintf(stderr, "retro-hub: %s\n", err.c_str());
    }
    if (!d.data.beside_app)
        std::fprintf(stderr, "retro-hub: data dir %s (%s)\n", d.data.dir.string().c_str(),
                     d.data.note.c_str());
    if (!d.core_given) {
        // The title's core, unless the Update page installed a newer build of
        // it for this game's module ABI (hub_update.hpp).
        const ResolvedCore rc = resolve_title_core(title_paths(d.data.dir), t.core, d.args.package);
        d.args.core = rc.path;
        std::fprintf(stderr, "retro-hub: core: %s: %s (%s)\n", rc.source.c_str(),
                     retro::corelink::path_utf8(rc.path).c_str(), rc.note.c_str());
        // A developer's core, set on the Update page, wins over both.
        const std::string dev =
            retcomm::load_app_config(title_paths(d.data.dir).config_path).dev_core_path;
        std::error_code ec;
        if (!dev.empty() && fs::is_regular_file(retro::corelink::utf8_path(dev), ec)) {
            d.args.core = retro::corelink::utf8_path(dev);
            d.core_dev = true;
            std::fprintf(stderr, "retro-hub: core: dev: %s (config dev_core_path)\n", dev.c_str());
        } else if (!dev.empty()) {
            std::fprintf(stderr, "retro-hub: core: dev_core_path %s does not exist; ignored\n",
                         dev.c_str());
        }
    }
    // A core chosen by hand (--core, or dev_core_path) built for another module
    // ABI than the game package: the core would refuse the package at load and
    // the player would see "The game stopped". Start the title's own core when
    // that one matches, and say why; otherwise say the game needs rebuilding.
    if ((d.core_given || d.core_dev) && !d.args.package.empty()) {
        const int pabi = package_module_abi(d.args.package);
        const fs::path self = current_exe_path();
        const int cabi = pabi < 0 ? -1 : core_module_abi(self, d.args.core);
        if (pabi >= 0 && cabi >= 0 && cabi != pabi) {
            const ResolvedCore rc =
                resolve_title_core(title_paths(d.data.dir), t.core, d.args.package);
            const int fabi = rc.source == "updated" ? pabi : core_module_abi(self, rc.path);
            const CoreAbiPick pk =
                pick_core_for_package(d.args.core, cabi, rc.path, fabi, pabi);
            std::fprintf(stderr, "retro-hub: core: %s\n", pk.note.c_str());
            if (pk.switched) {
                d.args.core = pk.path;
                d.core_dev = false;
            }
            d.core_abi_note = pk.note;
        }
    }
    d.args.env = {"RETRO_TITLE_STATE_DIR=" + retro::corelink::path_utf8(d.data.dir)};

    d.rom = resolve_rom(t, retro::corelink::utf8_path(d.cli_rom), d.anchor.dir, d.data.dir);
    for (const std::string& n : d.rom.notes) std::fprintf(stderr, "retro-hub: rom: skipped %s\n", n.c_str());
    d.args.rom = d.rom.path.empty() ? std::string() : retro::corelink::path_utf8(d.rom.path);
    if (create && d.rom.source == "--rom") {
        std::string err;
        if (!remember_rom(d.data.dir, d.rom.path, &err))
            std::fprintf(stderr, "retro-hub: cannot remember the ROM: %s\n", err.c_str());
    }
}

void set_process_env(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

// The runner this hub starts cores with: --runner, else resolve_runner
// (RETRO_CORE_RUNNER, then the bundled and updated ones).
retcomm::ResolvedRunner resolve_title_runner(const DirectPlay& d, const retcomm::Paths& paths,
                                             const fs::path& exe_dir) {
    if (d.runner.empty()) return retcomm::resolve_runner(paths, exe_dir);
    retcomm::ResolvedRunner rr;
    rr.path = d.runner;
    rr.source = "--runner";
    retro::corelink::RunnerVersion v;
    std::string err;
    if (retro::corelink::probe_runner(d.runner, v, &err)) {
        rr.version = v.version;
        rr.game_package = v.game_package;
        rr.transfer_pak_seats = v.transfer_pak_seats;
#if defined(RETCOMM_LINK_ACCESSORY_DATA)
        rr.accessory_data = v.accessory_data;
#endif
        rr.note = "--runner names it";
    } else {
        rr.note = "--runner names it (" + err + ")";
    }
    return rr;
}

// `retro-hub --check-title`: resolve everything a launch would and print it,
// `key value` per line, no window. Exit 0 when title, core, package and runner
// resolve; a ROM that is merely absent prints `rom none` and is not a failure,
// an explicit --rom that does not match is.
int run_check_title(const DirectPlay& d, const fs::path& exe_dir) {
    using retro::corelink::path_utf8;
    auto line = [](const char* k, const std::string& v) { std::printf("%s %s\n", k, v.c_str()); };
    auto bad = [](const std::string& m) { std::fprintf(stderr, "retro-hub: check-title: %s\n", m.c_str()); };
    bool ok = true;
    if (!d.title_error.empty()) {
        line("title", path_utf8(d.title.json.empty() ? d.title_arg : d.title.json));
        bad(d.title_error);
        return 1;
    }
    std::error_code ec;
    line("title", path_utf8(d.title.json));
    line("id", d.title.id);
    line("core", path_utf8(d.args.core));
    if (!fs::is_regular_file(d.args.core, ec)) {
        bad("core " + path_utf8(d.args.core) + " does not exist");
        ok = false;
    }
    line("package", d.args.package.empty() ? std::string("none") : path_utf8(d.args.package));
    if (!d.args.package.empty() && !fs::is_regular_file(d.args.package, ec)) {
        bad("package " + path_utf8(d.args.package) + " does not exist");
        ok = false;
    }
    line("title_dir", path_utf8(d.args.title_dir));
    if (!fs::is_directory(d.args.title_dir, ec)) {
        bad("title_dir " + path_utf8(d.args.title_dir) + " is not a directory");
        ok = false;
    }
    const retcomm::ResolvedRunner rr =
        resolve_title_runner(d, retcomm::hub::title_paths(d.data.dir), exe_dir);
    line("runner", rr.path.empty() ? std::string("none") : path_utf8(rr.path));
    line("runner_version", rr.version.empty() ? std::string("none") : rr.version);
    if (rr.path.empty() || rr.version.empty()) {
        bad("no usable retro-core-runner (" + rr.note + ")");
        ok = false;
    } else if (!d.args.package.empty() && rr.game_package == 0) {
        bad("the runner " + path_utf8(rr.path) + " cannot load a game package (no 'game_package 1')");
        ok = false;
    }
    if (d.rom.refused) {
        line("rom", "refused");
        bad("--rom refused: " + d.rom.error);
        ok = false;
    } else {
        line("rom", d.rom.path.empty() ? std::string("none") : path_utf8(d.rom.path));
        if (!d.rom.path.empty()) std::fprintf(stderr, "retro-hub: check-title: rom from %s\n", d.rom.source.c_str());
    }
    line("data_dir", path_utf8(d.data.dir));
    if (!d.data.beside_app) std::fprintf(stderr, "retro-hub: check-title: %s\n", d.data.note.c_str());
    return ok ? 0 : 1;
}

// ---- --hub: hand the title to another hub ------------------------------------
//
// `--hub <p>` runs THAT hub with this command line (minus --hub), plus
// `--title <this title.json>` and `--runner <the runner this hub would use>`
// unless --runner was given: a dev hub then runs the bundled title with the
// bundled runner, and its state stays beside the app (RETRO_HUB_APP).
//
// Loops: nothing happens when <p> is this executable, and a hub started by
// another's --hub (RETRO_HUB_REEXEC set) never re-executes again.
//
// A hub from before title-app mode (no `title_app` in its --version) ignores
// --title and would open its library. When it has Direct mode with --package
// (direct_mode >= 2) it is given the title as a Direct-mode command line
// instead -- --run-core, --package, --title-dir, --rom, with the runner in
// RETRO_CORE_RUNNER -- which needs a ROM that already resolves (it cannot show
// the picker). Anything older is refused.
#if defined(_WIN32)
std::wstring quote_windows_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    for (size_t i = 0;; ++i) {
        size_t backslashes = 0;
        while (i < a.size() && a[i] == L'\\') {
            ++i;
            ++backslashes;
        }
        if (i == a.size()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (a[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(a[i]);
        }
    }
    out.push_back(L'"');
    return out;
}
#endif

int exec_hub(const fs::path& target, const std::vector<std::string>& args) {
    std::fprintf(stderr, "retro-hub: --hub: running %s", target.string().c_str());
    for (size_t i = 1; i < args.size(); ++i) std::fprintf(stderr, " %s", args[i].c_str());
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
    std::fflush(stdout);
#if defined(_WIN32)
    std::wstring cmd = quote_windows_arg(target.wstring());
    for (size_t i = 1; i < args.size(); ++i)
        cmd += L" " + quote_windows_arg(retro::corelink::utf8_path(args[i]).wstring());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> line(cmd.begin(), cmd.end());
    line.push_back(L'\0');
    if (!CreateProcessW(target.wstring().c_str(), line.data(), nullptr, nullptr, TRUE, 0, nullptr,
                        nullptr, &si, &pi)) {
        std::fprintf(stderr, "retro-hub: --hub: cannot start %s (error %lu)\n",
                     target.string().c_str(), static_cast<unsigned long>(GetLastError()));
        return 127;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
#else
    std::vector<std::string> owned = args;
    owned[0] = target.string();
    std::vector<char*> cargv;
    for (auto& a : owned) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    ::execv(target.c_str(), cargv.data());
    std::fprintf(stderr, "retro-hub: --hub: cannot run %s: %s\n", target.string().c_str(),
                 std::strerror(errno));
    return 127;
#endif
}

void unset_process_env(const char* name) {
#if defined(_WIN32)
    _putenv_s(name, "");
#else
    ::unsetenv(name);
#endif
}

// What sanitize_env_for_external_child() takes away before a hub outside the
// AppImage runs, so a restart can go back into the AppImage's hub as it was
// started: `KEY=value` records separated by \x1e; a key not listed was unset.
constexpr const char* kEntryEnvKeys[] = {"LD_LIBRARY_PATH", "LD_PRELOAD", "XDG_DATA_DIRS",
                                         "PATH",            "APPDIR",     "APPIMAGE",
                                         "ARGV0",           "OWNDIR"};

std::string save_entry_env() {
    std::string out;
    for (const char* k : kEntryEnvKeys) {
        const char* v = std::getenv(k);
        if (!v) continue;
        if (!out.empty()) out.push_back('\x1e');
        out += std::string(k) + "=" + v;
    }
    return out;
}

// The Update page's "Restart": start this app again, from the hub it was
// started as (RETRO_HUB_ENTRY, when that hub handed over to an updated one)
// with the arguments this process was given. That hub picks the newest
// installed hub, core and runner again. The window is already closed.
int restart_hub(const std::vector<std::string>& argv, const fs::path& self) {
    fs::path target = self;
    if (const char* entry = std::getenv("RETRO_HUB_ENTRY"); entry && *entry) {
        target = retro::corelink::utf8_path(entry);
        const char* saved = std::getenv("RETRO_HUB_ENTRY_ENV");
        const std::string env = saved ? saved : "";
        for (const char* k : kEntryEnvKeys) unset_process_env(k);
        size_t at = 0;
        while (at < env.size()) {
            const size_t end = std::min(env.find('\x1e', at), env.size());
            const std::string kv = env.substr(at, end - at);
            const auto eq = kv.find('=');
            if (eq != std::string::npos) set_process_env(kv.substr(0, eq).c_str(), kv.substr(eq + 1));
            at = end + 1;
        }
    }
    for (const char* k : {"RETRO_HUB_REEXEC", "RETRO_HUB_ENTRY", "RETRO_HUB_ENTRY_ENV",
                          "RETRO_HUB_BUNDLED_RUNNER", "RETRO_HUB_DEV_RUNNER"})
        unset_process_env(k);
    std::fprintf(stderr, "retro-hub: restarting\n");
    std::vector<std::string> args = argv;
    if (args.empty()) args.push_back(retro::corelink::path_utf8(target));
    return exec_hub(target, args);
}

// -1: carry on in this process. Otherwise the exit status to return.
int maybe_reexec_hub(const DirectPlay& d, const std::vector<std::string>& argv,
                     const fs::path& self, const fs::path& exe_dir) {
    if (d.hub.empty()) return -1;
    std::error_code ec;
    if (const char* from = std::getenv("RETRO_HUB_REEXEC"); from && *from) {
        std::fprintf(stderr,
                     "retro-hub: --hub %s ignored: this hub was itself started by --hub from %s\n",
                     d.hub.string().c_str(), from);
        return -1;
    }
    if (!fs::is_regular_file(d.hub, ec)) {
        std::fprintf(stderr, "retro-hub: --hub %s: no such file\n", d.hub.string().c_str());
        return d.hub_auto ? -1 : 2;
    }
    if (!self.empty() && fs::equivalent(d.hub, self, ec)) {
        std::fprintf(stderr, "retro-hub: --hub %s is this hub; carrying on\n", d.hub.string().c_str());
        return -1;
    }
    const std::string tag = retro::corelink::path_utf8(self.empty() ? exe_dir : self);

    // The runner this hub would have used (--runner wins). An updated hub
    // resolves its own, counting this hub's bundled one (below), so an
    // updated runner still wins over it.
    fs::path runner = d.runner;
    if (runner.empty() && d.title_mode && d.title_error.empty() && !d.hub_auto) {
        runner = resolve_title_runner(d, retcomm::hub::title_paths(d.data.dir), exe_dir).path;
    }

    std::string perr;
    const auto ver = retcomm::hub::probe_version(d.hub, &perr);
    auto num = [&](const char* k) {
        const auto it = ver.find(k);
        if (it == ver.end()) return 0;
        try {
            return std::stoi(it->second);
        } catch (...) {
            return 0;
        }
    };
    if (ver.empty()) {
        std::fprintf(stderr, "retro-hub: --hub %s: cannot read its --version (%s)%s\n",
                     d.hub.string().c_str(), perr.c_str(),
                     d.hub_auto ? "; carrying on with this hub" : "");
        return d.hub_auto ? -1 : 2;
    }

    set_process_env("RETRO_HUB_REEXEC", tag);
    if (d.hub_auto) {
        // What a restart from the Update page comes back to: this hub, in
        // the environment it was started with (restart_hub).
        set_process_env("RETRO_HUB_ENTRY", tag);
        set_process_env("RETRO_HUB_ENTRY_ENV", save_entry_env());
        const fs::path bundled = exe_dir / retro::corelink::runner_file_name();
        if (fs::is_regular_file(bundled, ec))
            set_process_env("RETRO_HUB_BUNDLED_RUNNER", retro::corelink::path_utf8(bundled));
    }
    if (d.title_mode && d.title_error.empty()) {
        // State stays with the app this hub was started as; the other hub is
        // not inside an AppImage mount, so its environment is cleaned of it.
        set_process_env("RETRO_HUB_APP", retro::corelink::path_utf8(d.anchor.app));
    }
    retcomm::sanitize_env_for_external_child();

    std::vector<std::string> out = {argv.empty() ? std::string() : argv[0]};
    if (num("title_app") >= 1 || !d.title_mode) {
        // The same arguments minus --hub, paths absolute, plus --title/--runner.
        for (size_t i = 1; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            const bool has_val = i + 1 < argv.size();
            if (a == "--hub" && has_val) {
                ++i;
                continue;
            }
            if (a == "--title" && has_val && d.title_mode) {
                ++i;
                continue; // re-added below, as the resolved title.json
            }
            if (is_path_flag(a) && has_val) {
                out.push_back(a);
                out.push_back(retro::corelink::path_utf8(retcomm::hub::absolute_from(
                    retro::corelink::utf8_path(argv[++i]), fs::current_path(ec))));
                continue;
            }
            out.push_back(a);
        }
        if (d.title_mode) {
            out.push_back("--title");
            out.push_back(retro::corelink::path_utf8(
                d.title_error.empty() ? d.title.json : d.title_arg));
        }
        if (d.title_mode && d.runner.empty() && !runner.empty()) {
            out.push_back("--runner");
            out.push_back(retro::corelink::path_utf8(runner));
        }
        const int rc = exec_hub(d.hub, out);
        if (d.hub_auto && rc == 127) {
            std::fprintf(stderr, "retro-hub: carrying on with this hub\n");
            return -1;
        }
        return rc;
    }

    // An older hub: title-app mode as a Direct-mode command line, or refuse.
    const int direct = num("direct_mode");
    const std::string why = "--hub " + d.hub.string() + " predates title-app mode (no 'title_app' "
                            "in its --version";
    if (direct < 2 || !d.title_error.empty() || d.check_title) {
        std::fprintf(stderr, "retro-hub: %s, direct_mode %d); it cannot run this title\n",
                     why.c_str(), direct);
        return d.hub_auto ? -1 : 2;
    }
    if (d.rom.refused) {
        std::fprintf(stderr, "retro-hub: --rom refused: %s\n", d.rom.error.c_str());
        return d.hub_auto ? -1 : 2;
    }
    if (d.args.rom.empty()) {
        std::fprintf(stderr,
                     "retro-hub: %s), and no ROM resolves: it cannot show the ROM picker. Pass "
                     "--rom <image>.\n",
                     why.c_str());
        return d.hub_auto ? -1 : 2;
    }
    std::fprintf(stderr, "retro-hub: %s); giving it the title as Direct mode (direct_mode %d)\n",
                 why.c_str(), direct);
    auto add = [&](const char* k, const std::string& v) {
        out.push_back(k);
        out.push_back(v);
    };
    add("--run-core", retro::corelink::path_utf8(d.args.core));
    if (!d.args.package.empty()) add("--package", retro::corelink::path_utf8(d.args.package));
    add("--title-dir", retro::corelink::path_utf8(d.args.title_dir));
    add("--rom", d.args.rom);
    if (!d.args.tpak_rom[0].empty()) add("--tpak1-rom", d.args.tpak_rom[0]);
    if (!d.args.tpak_save[0].empty())
        add("--tpak1-save", retro::corelink::path_utf8(d.args.tpak_save[0]));
    for (const auto& [k, v] : d.args.options) add("--opt", k + "=" + v);
    if (!d.args.gl) out.push_back("--no-gl");
    if (d.boot && direct >= 3) out.push_back("--boot");
    if (!runner.empty()) set_process_env("RETRO_CORE_RUNNER", retro::corelink::path_utf8(runner));
    set_process_env("RETRO_TITLE_STATE_DIR", retro::corelink::path_utf8(d.data.dir));
    return exec_hub(d.hub, out);
}

// The runtime updater, run once in the background while Direct mode plays:
// a newer runner installs beside the one in use and is picked up from the
// next launch (runtime_update.hpp), so the session never swaps runners.
class DirectRuntimeUpdate {
public:
    void start(const HubModel& hub) {
        if (!hub.cfg.check_updates_on_startup) return;
        auto st = state_;
        worker_ = std::thread([st, paths = hub.paths, exe_dir = hub.exe_dir] {
            const retcomm::RuntimeUpdateResult r = retcomm::update_runtime(paths, exe_dir);
            std::fprintf(stderr, "retro-hub: %s\n", r.message.c_str());
            const retcomm::NetplayModuleUpdateResult nm = retcomm::update_netplay_module(paths, exe_dir);
            std::fprintf(stderr, "retro-hub: %s\n", nm.message.c_str());
            std::lock_guard<std::mutex> lock(st->mu);
            st->message = r.message;
            st->updated = r.updated;
            st->done = true;
        });
    }
    // "" while it runs (or when it never ran).
    std::string message() const {
        std::lock_guard<std::mutex> lock(state_->mu);
        return state_->done ? state_->message : std::string();
    }
    bool running() const {
        std::lock_guard<std::mutex> lock(state_->mu);
        return worker_.joinable() && !state_->done;
    }
    // Never holds up the exit on a slow network: an unfinished update is
    // abandoned (it only ever writes into a staging directory it clears first,
    // then renames into place).
    ~DirectRuntimeUpdate() {
        if (!worker_.joinable()) return;
        bool done;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            done = state_->done;
        }
        if (done) worker_.join();
        else worker_.detach();
    }

private:
    struct State {
        std::mutex mu;
        bool done = false;
        bool updated = false;
        std::string message;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();
    std::thread worker_;
};

// Direct mode could not start the session: say why in the window (the player
// launched a game and would otherwise see nothing, or a hang) and wait for
// them to close it. Returns 1, Direct mode's exit status for "did not run".
std::string corelink_version_label(const retcomm::ResolvedRunner& rr) {
    return rr.version.empty() ? "(version unknown)" : rr.version;
}

int run_direct_error(SDL_Window* window, UiScale& ui, const std::string& what,
                     const std::vector<std::string>& lines, const DirectRuntimeUpdate* update) {
    std::fprintf(stderr, "retro-hub: %s\n", what.c_str());
    for (const auto& l : lines) std::fprintf(stderr, "retro-hub:   %s\n", l.c_str());
    bool running = true;
    while (running) {
        hub_sync_open_gamepads();
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            scale_mouse_event(e, ui.coords);
            if (retcomm::hub::touch_translate_event(e, true)) continue;
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) running = false;
            if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                e.window.windowID == SDL_GetWindowID(window))
                running = false;
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_ESCAPE)
                running = false;
        }
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        retcomm::hub::overlay::pad_nav_frame(pad_capture_active());
        apply_ui_scale_frame(window, ui);
        retcomm::hub::touch_prepare_frame(window, ui.coords);
        ImGui::NewFrame();
        retcomm::hub::overlay::nav_frame_begin();
        retcomm::hub::touch_frame();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.7f, 0.f), ImGuiCond_Always);
        ImGui::Begin("##direct_error", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings);
        ImGui::TextColored(ImVec4(1.f, 0.45f, 0.4f, 1.f), "%s", what.c_str());
        ImGui::Separator();
        for (const auto& l : lines) ImGui::TextWrapped("%s", l.c_str());
        if (update) {
            const std::string m = update->message();
            if (update->running()) ImGui::TextDisabled("Checking for a newer runner...");
            else if (!m.empty()) ImGui::TextWrapped("%s", m.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Close")) running = false;
        ImGui::SetItemDefaultFocus();
        ImGui::End();
        ImGui::Render();
        int fb_w = 0, fb_h = 0;
        SDL_GetWindowSizeInPixels(window, &fb_w, &fb_h);
        glViewport(0, 0, fb_w, fb_h);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        retcomm::hub::touch_before_render(ImGui::GetDrawData());
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);
    }
    return 1;
}

// ---- Direct home ------------------------------------------------------------
//
// Direct mode's own page (direct_mode 3): what a port's run script lands on.
// One title -- the one on the command line -- with Play, and everything a
// player sets up before pressing it: controls, the core's settings, mods.
// Leaving the game comes back here; Quit leaves the app. `--boot` skips the
// page and plays at once (run_direct_play), for scripts.
//
// Nothing here is a second copy of the library's settings. Controls are the
// platform's bindings and options the title's values (hub_core_settings.hpp),
// the same files the library's play path reads; the Mods page is the
// library's, pointed at the title dir.

// The title dir a session will use: PlaySession::start's rule.
fs::path direct_title_dir(const retcomm::hub::PlayArgs& a) {
    if (!a.title_dir.empty()) return a.title_dir;
    return (a.package.empty() ? a.core : a.package).parent_path();
}

// Sessions, saves and option values belong to the title: the shim's stem for a
// package (the generic core is shared by every packaged title), else the core's.
std::string direct_title_key(const retcomm::hub::PlayArgs& a) {
    return (a.package.empty() ? a.core : a.package).stem().string();
}

std::string toml_string_value(const std::string& raw) {
    std::string v = raw;
    const auto hash = v.find(" #");
    if (v.empty() || v[0] != '"') v = v.substr(0, hash);
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.erase(0, 1);
    if (v.size() >= 2 && v.front() == '"') {
        const auto close = v.find('"', 1);
        if (close != std::string::npos) return v.substr(1, close - 1);
    }
    return v;
}

// `key = value` lines of one [section] of a small TOML file, as written: what
// the page shows, never what the core resolves (it reads these files itself).
std::map<std::string, std::string> read_toml_section(const fs::path& p,
                                                     const std::string& want) {
    std::map<std::string, std::string> out;
    std::ifstream in(p);
    std::string line, section;
    while (std::getline(in, line)) {
        const auto b = line.find_first_not_of(" \t");
        if (b == std::string::npos || line[b] == '#') continue;
        if (line[b] == '[') {
            const auto e = line.find(']', b);
            section = e == std::string::npos ? "" : line.substr(b + 1, e - b - 1);
            continue;
        }
        const auto eq = line.find('=');
        if (section != want || eq == std::string::npos) continue;
        std::string k = line.substr(b, eq - b);
        while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back()))) k.pop_back();
        out[k] = toml_string_value(line.substr(eq + 1));
    }
    return out;
}

// The core's platform, from the sidecar the runner already insists on
// (<core>.rcore.toml, [core] platforms = ["n64"]): known before --describe
// answers, and when it cannot.
std::string rcore_manifest_platform(const fs::path& core) {
    fs::path m = core;
    m.replace_extension(".rcore.toml");
    const auto core_sec = read_toml_section(m, "core");
    const auto it = core_sec.find("platforms");
    if (it == core_sec.end()) return {};
    std::string v = it->second; // ["n64"] after toml_string_value's trim
    const auto q = v.find('"');
    if (q == std::string::npos) return {};
    const auto q2 = v.find('"', q + 1);
    return q2 == std::string::npos ? std::string() : v.substr(q + 1, q2 - q - 1);
}

// Loads the player's seats and option values into a session's arguments:
// bundled defaults, the platform's options, the title's over them, and the
// command line's --opt over them (the most specific request). Also the play overlay's
// settings (play.ini), which the in-game hotkeys write back, and how the hub
// scales the picture (display.ini, the title's over the platform's).
void apply_player_settings(retcomm::hub::PlayArgs& args, const fs::path& data_dir,
                           const fs::path& exe_dir, const std::string& platform,
                           const std::string& title_key) {
    // The overlay's settings are every core's: loaded whatever the platform.
    args.prefs = retcomm::hub::load_play_prefs(data_dir);
    args.record_gameplay_diagnostics = platform == "n64" && !title_key.empty() &&
        retcomm::hub::load_gameplay_diagnostics(data_dir, title_key);
    args.data_dir = data_dir;
    args.exe_dir = exe_dir;
    if (platform.empty()) {
        args.options = retcomm::hub::layer_core_options({}, {}, args.options, args.default_options);
        return;
    }
    std::vector<std::string> warnings;
    args.input = retcomm::hub::load_platform_input(data_dir, platform, &warnings);
    for (const std::string& w : warnings) std::fprintf(stderr, "retro-hub: %s\n", w.c_str());
    // Each seat's Transfer Pak, set on the Gamepads tab; --tpak1-rom wins
    // over port 1's.
    for (std::size_t seat = 0; seat < args.tpak_rom.size(); ++seat) {
        const retcomm::hub::SeatPak& pak = args.input.paks[seat];
        if (!args.tpak_rom[seat].empty() || pak.kind != retcomm::hub::SeatPak::TransferPak ||
            pak.gb_rom.empty())
            continue;
        args.tpak_rom[seat] = pak.gb_rom;
        args.tpak_save[seat] = retro::corelink::utf8_path(pak.gb_save);
        std::fprintf(stderr, "retro-hub: transfer pak, seat %zu: %s, save %s\n", seat + 1,
                     pak.gb_rom.c_str(), pak.gb_save.empty() ? "none" : pak.gb_save.c_str());
    }
    // The hub's scaling of the picture: the title's display file over the
    // platform's (hub_core_settings.hpp, "display"). Never the core's.
    {
        std::vector<std::string> display_warnings;
        args.picture = retcomm::hub::resolve_picture_style(
            retcomm::hub::load_display_settings(data_dir, platform, ""),
            retcomm::hub::load_display_settings(data_dir, platform, title_key), &display_warnings);
        for (const std::string& w : display_warnings)
            std::fprintf(stderr, "retro-hub: %s\n", w.c_str());
    }
    // Each seat's VRU Microphone: the seat reads no pad (the runner masks it
    // too), and its recording device is the session's.
    for (std::size_t seat = 0; seat < args.vru_seat.size(); ++seat) {
        const retcomm::hub::SeatPak& pak = args.input.paks[seat];
        if (pak.kind != retcomm::hub::SeatPak::Vru) continue;
        args.vru_seat[seat] = true;
        args.vru_device[seat] = pak.vru_device;
        std::fprintf(stderr, "retro-hub: VRU microphone, seat %zu: %s\n", seat + 1,
                     pak.vru_device.empty() ? "default recording device" : pak.vru_device.c_str());
    }
    auto plat = retcomm::hub::load_core_options(data_dir, platform, "");
    auto title = retcomm::hub::load_core_options(data_dir, platform, title_key);
    // A stored value the core no longer takes -- an option it does not declare,
    // or an enum value it no longer lists (n64lle, 2026-09-28: the renderer's
    // lle-software, HLE graphics' title) -- would make the runner refuse the
    // session: left out, and said, when the core's last description is at
    // hand. The command line's and title.json's --opt are not touched.
    const retcomm::hub::CoreDescription desc = retcomm::hub::load_description_cache(data_dir, platform);
    if (desc.ok) {
        auto drop = [&](std::map<std::string, std::string>& layer, const char* where) {
            for (auto it = layer.begin(); it != layer.end();) {
                const auto decl =
                    std::find_if(desc.options.begin(), desc.options.end(),
                                 [&](const retcomm::hub::CoreOptionDecl& o) { return o.key == it->first; });
                const bool declared = decl != desc.options.end();
                const bool listed =
                    !declared || decl->type != "enum" || decl->values.empty() ||
                    std::find(decl->values.begin(), decl->values.end(), it->second) != decl->values.end();
                if (declared && listed) {
                    ++it;
                    continue;
                }
                std::fprintf(stderr,
                             "retro-hub: option %s=%s (%s settings) left out: %s %s %s; change it "
                             "on the settings page\n",
                             it->first.c_str(), it->second.c_str(), where, desc.core_id.c_str(),
                             desc.core_version.c_str(),
                             declared ? "does not list that value" : "does not declare it");
                it = layer.erase(it);
            }
        };
        drop(plat, "every title's");
        drop(title, "this title's");
    }
    args.options = retcomm::hub::layer_core_options(plat, title, args.options, args.default_options);
}

// A runner from before seats 2-4 took a Transfer Pak (no transfer_pak_seats
// in its --version) refuses --tpak2-rom: those paks are left out of the
// session, and the log says so, rather than the game failing to start.
void limit_transfer_paks(retcomm::hub::PlayArgs& args, const retcomm::ResolvedRunner& rr) {
    for (std::size_t seat = rr.transfer_pak_seats; seat < args.tpak_rom.size(); ++seat) {
        if (args.tpak_rom[seat].empty()) continue;
        std::fprintf(stderr,
                     "retro-hub: transfer pak, seat %zu: left out -- the %s runner %s takes a "
                     "Transfer Pak on %u seat(s); a newer Retro-Runtime runner takes all four\n",
                     seat + 1, rr.source.c_str(), rr.version.c_str(), rr.transfer_pak_seats);
        args.tpak_rom[seat].clear();
        args.tpak_save[seat].clear();
    }
    // Likewise a runner from before accessory data (no accessory_data in its
    // --version) does not take --vruN: the seat plays as an empty port, and
    // the log says why nobody is listening.
    if (rr.accessory_data == 0) {
        for (std::size_t seat = 0; seat < args.vru_seat.size(); ++seat) {
            if (!args.vru_seat[seat]) continue;
            std::fprintf(stderr,
                         "retro-hub: VRU microphone, seat %zu: left out -- the %s runner %s carries "
                         "no accessory data; a Retro-Runtime runner with link 2.1 is needed\n",
                         seat + 1, rr.source.c_str(), rr.version.c_str());
            args.vru_seat[seat] = false;
        }
    }
}

namespace {

// ---- Core settings page -------------------------------------------------------
//
// "n64lle Settings": one page for a platform whose titles run through an rcore
// core, laid out the way the Super Nintendo page is -- a System tab of cards
// (the core's options) and a Gamepads tab of seat cards, each opening a
// controller page over a picture of the pad. The library opens it from the
// platform header's Configure button; Direct mode from the title's home page.
//
// What is on it comes from two places and no third: the core's own
// declarations (retro-core-runner --describe, cached per platform for when no
// core is at hand), and the files hub_core_settings.hpp names. Edits are a
// draft until Save, as on every other settings page.

struct CoreSettingsPage {
    std::string platform;
    // A title the page was opened for. With one, the System tab can edit that
    // title's layer instead of every title's.
    std::string title_key, title_name;
    bool title_scope = false;
    // Opened by Direct mode for its one title: the page edits that title's
    // values only, and there is no all-titles layer to choose.
    bool direct = false;

    std::future<retcomm::hub::CoreDescription> describing;
    retcomm::hub::CoreDescription desc;
    bool desc_ready = false;
    std::string described_from; // which core, for the page's footnote

    retcomm::hub::PlatformInput input, input_saved;
    std::map<std::string, std::string> plat_opts, plat_saved, title_opts, title_saved;
    std::map<std::string, std::string> default_opts;
    // The play overlay's settings (play.ini): every core's, shown here too.
    retcomm::hub::PlayPrefs prefs, prefs_saved;
    // The hub's scaling of the picture (display.ini): layered like the
    // options, and edited in the same scope (title_scope).
    std::map<std::string, std::string> disp_plat, disp_plat_saved, disp_title, disp_title_saved;

    // The overlay's core page: the section open ("Video", "Controls", ...); empty is
    // the list of sections.
    std::string section;
    // Opened from the Settings tab for the launcher's own play settings (Hotkeys,
    // In-game overlay): no core, only play.ini.
    bool global_only = false;
    // Bind all: the controller's buttons one after another on a screen of their own.
    bool bind_all = false;
    int bind_index = 0;
    // The Accessories section: the player whose accessory is open (-1 = the list of
    // players), and the file chooser over it (1 = Game Boy ROM, 2 = save).
    int acc_seat = -1;
    int file_pick = 0;
    bool gamepads_tab = false;
    int seat_tab = 0;         // the Gamepads tab's selected player
    // Direct mode, local builds: the core's developer options on a page of
    // their own (the green Developer button), not beside the player's.
    bool developer_page = false;
    bool show_developer = false;
    bool allow_developer = true;
    int configuring = -1;     // seat whose controller page is open
    retcomm::hub::PlatformInput cfg_backup; // the inputs when that page opened (Cancel restores)
    int cfg_backup_seat = -1;
    bool map_keyboard = false; // that page shows the keyboard map (Auto seats)
    int cap_target = -1;
    bool cap_pad = false;
    std::uint64_t cap_armed_ns = 0;
    std::string status;

    // Transfer Pak (Gamepads tab): the Game Boy ROMs and .srm saves in the
    // library's gb / gbc folders, found once per page opening.
    struct GbFiles {
        std::vector<fs::path> roms, saves;
        std::vector<fs::path> folders; // what was searched
    };
    std::future<GbFiles> gb_scan;
    GbFiles gb;
    bool gb_scanned = false;
    int pak_seat = 0;          // the seat a picker below was opened for
    // Direct mode has no library to list Game Boy files from: the Transfer
    // Pak buttons open the OS file picker instead, answering here.
    std::shared_ptr<struct GbFilePick> gb_pick;
    // The Hotkeys panel's capture: the action being bound, from the keyboard
    // or as Function + a pad button.
    int hk_cap = -1;
    bool hk_cap_pad = false;
    std::uint64_t hk_armed_ns = 0;
    char gb_filter[128] = {};
    char new_save_name[128] = {};
    std::string pak_note;      // the last picker's result or refusal
    bool pak_note_bad = false;

    // The title the page was opened for, when one is known (Direct mode):
    // where the VRU vocabulary is looked for.
    fs::path title_dir;
    // VRU Microphone (Gamepads tab): the microphone runs while a VRU panel
    // is on screen, for its level meter; Test runs the recognizer against
    // the title's vocabulary (or any English without one) for a few seconds.
    struct VruPanel {
        retcomm::hub::vru::Microphone mic;
        std::string mic_device;         // the device the mic was started with
        bool mic_started = false;
        std::string mic_error;
        std::uint64_t mic_retry_ns = 0;  // a failed open is tried again then
        std::uint64_t test_until_ns = 0; // a Test in progress, until
        std::string test_text;           // what it heard
        retcomm::hub::vru::ModelDownload download;
        bool download_was_running = false;
        std::string download_note;
        retcomm::hub::vru::Vocabulary vocabulary;
        std::string vocabulary_note;
        bool vocabulary_checked = false;
        std::vector<retcomm::hub::vru::RecordingDevice> devices;
        std::uint64_t devices_at_ns = 0;
    };
    VruPanel vru;

    bool dirty() const {
        return input != input_saved || plat_opts != plat_saved || title_opts != title_saved ||
               prefs != prefs_saved || disp_plat != disp_plat_saved ||
               disp_title != disp_title_saved;
    }
};

CoreSettingsPage& core_settings_page() {
    static CoreSettingsPage p;
    return p;
}

// Platforms whose settings are the core's rather than an installed app's
// files (retcomm::platform_has_config_section is the latter).
bool core_settings_platform(const std::string& platform) { return platform == "n64"; }

const char* core_settings_button_label(const std::string& platform) {
    return platform == "n64" ? "n64llr Config" : "Core Config";
}

// A core the library knows for this platform: the title's own when it has
// one, else the first registered core title of the platform.
fs::path library_core_for(const HubModel& hub, const std::string& platform,
                          const std::string& title_id) {
    fs::path found;
    for (const retcomm::Title& t : hub.catalog.titles) {
        if (t.platform != platform || t.core_manifest.empty()) continue;
        retcomm::CoreTitle ct;
        if (!retcomm::read_core_title(t.core_manifest, ct, nullptr)) continue;
        if (t.id == title_id) return ct.library;
        if (found.empty()) found = ct.library;
    }
    return found;
}

void cancel_core_capture(CoreSettingsPage& p) { p.cap_target = -1; }

// Opens the page. `core`/`package` name what to describe; `known` is a
// description the caller already has (Direct mode asked at startup).
void open_core_settings(HubModel& hub, const std::string& platform, const std::string& title_key,
                        const std::string& title_name, const fs::path& core,
                        const fs::path& package,
                        const retcomm::hub::CoreDescription* known = nullptr,
                        bool direct = false, const fs::path& title_dir = {},
                        const std::map<std::string, std::string>& defaults = {},
                        bool title_app = false) {
    CoreSettingsPage& p = core_settings_page();
    const fs::path& data = hub.paths.data_dir;
    p.platform = platform;
    p.title_dir = title_dir;
    p.default_opts = defaults;
    p.vru.vocabulary_checked = false;
    p.vru.test_until_ns = 0;
    p.vru.test_text.clear();
    p.title_key = title_key;
    p.title_name = title_name;
    p.direct = direct && !title_key.empty();
    p.title_scope = p.direct;
    p.input = p.input_saved = retcomm::hub::load_platform_input(data, platform);
    p.plat_opts = p.plat_saved = retcomm::hub::load_core_options(data, platform, "");
    p.prefs = p.prefs_saved = retcomm::hub::load_play_prefs(data);
    p.title_opts = p.title_saved =
        title_key.empty() ? std::map<std::string, std::string>{}
                          : retcomm::hub::load_core_options(data, platform, title_key);
    p.disp_plat = p.disp_plat_saved = retcomm::hub::load_display_settings(data, platform, "");
    p.disp_title = p.disp_title_saved =
        title_key.empty() ? std::map<std::string, std::string>{}
                          : retcomm::hub::load_display_settings(data, platform, title_key);
    p.gamepads_tab = false;
    p.developer_page = false;
    p.section.clear();
    p.global_only = false;
    p.bind_all = false;
    p.acc_seat = -1;
    p.file_pick = 0;
    p.cfg_backup_seat = -1;
    p.gb_scanned = false;
    p.pak_note.clear();
    p.allow_developer = platform != "n64" || (kLocalBuild && !title_app);
    p.show_developer = p.allow_developer && hub.cfg.show_developer_options;
    p.configuring = -1;
    p.status.clear();
    cancel_core_capture(p);

    const fs::path lib = core.empty() ? library_core_for(hub, platform, title_key) : core;
    if (known && known->ok) {
        p.desc = *known;
        p.desc_ready = true;
        p.described_from = core.string();
    } else if (!lib.empty()) {
        const retcomm::ResolvedRunner rr = retcomm::resolve_runner(hub.paths, hub.exe_dir);
        p.desc_ready = false;
        p.described_from = lib.string();
        if (rr.path.empty()) {
            std::promise<retcomm::hub::CoreDescription> pr;
            retcomm::hub::CoreDescription none;
            none.error = "No usable retro-core-runner was found (" + rr.note + ").";
            pr.set_value(none);
            p.describing = pr.get_future();
        } else {
            p.describing = std::async(std::launch::async, [runner = rr.path, lib, package] {
                return retcomm::hub::describe_core(runner, lib, package);
            });
        }
    } else {
        p.desc = retcomm::hub::load_description_cache(data, platform);
        p.desc_ready = true;
        p.described_from.clear();
    }

    hub.show_settings = false;
    hub.show_romm_settings = false;
    hub.show_psx_settings = false;
    hub.show_snes_settings = false;
    hub.show_mods_page = false;
    hub.show_core_settings = true;
}

// Once per frame while the page is open: pick up the description when it
// lands, keep the cache current, and fall back to the cache on failure.
void tick_core_settings(HubModel& hub) {
    CoreSettingsPage& p = core_settings_page();
    if (p.desc_ready || !p.describing.valid() ||
        p.describing.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    p.desc = p.describing.get();
    p.desc_ready = true;
    if (p.desc.ok) {
        std::string err;
        if (!retcomm::hub::save_description_cache(hub.paths.data_dir, p.platform, p.desc, &err))
            hub.append_log("Core description cache not written: " + err);
    } else {
        const std::string why = p.desc.error;
        retcomm::hub::CoreDescription cached =
            retcomm::hub::load_description_cache(hub.paths.data_dir, p.platform);
        if (cached.ok) {
            p.desc = cached;
            p.status = "Showing the last description this platform's core gave: " + why;
        }
    }
}

bool save_core_settings(HubModel& hub, std::string* err) {
    CoreSettingsPage& p = core_settings_page();
    const fs::path& data = hub.paths.data_dir;
    if (p.global_only) {
        // Opened from Settings for the play preferences: nothing of a core's.
        if (p.prefs != p.prefs_saved && !retcomm::hub::save_play_prefs(data, p.prefs, err)) return false;
        if (p.input != p.input_saved && !retcomm::hub::save_platform_input(data, p.platform, p.input, err)) return false;
        p.prefs_saved = p.prefs;
        p.input_saved = p.input;
        return true;
    }
    if (!retcomm::hub::save_platform_input(data, p.platform, p.input, err)) return false;
    if (!retcomm::hub::save_core_options(data, p.platform, "", p.plat_opts, err)) return false;
    if (!p.title_key.empty() &&
        !retcomm::hub::save_core_options(data, p.platform, p.title_key, p.title_opts, err))
        return false;
    if (p.prefs != p.prefs_saved && !retcomm::hub::save_play_prefs(data, p.prefs, err))
        return false;
    // Written only when changed: a player who never touches them gets no file.
    if (p.disp_plat != p.disp_plat_saved &&
        !retcomm::hub::save_display_settings(data, p.platform, "", p.disp_plat, err))
        return false;
    if (!p.title_key.empty() && p.disp_title != p.disp_title_saved &&
        !retcomm::hub::save_display_settings(data, p.platform, p.title_key, p.disp_title, err))
        return false;
    p.prefs_saved = p.prefs;
    p.disp_plat_saved = p.disp_plat;
    p.disp_title_saved = p.disp_title;
    p.input_saved = p.input;
    p.plat_saved = p.plat_opts;
    p.title_saved = p.title_opts;
    hub.append_log("Wrote " + p.platform + " settings to " +
                   retcomm::hub::platform_settings_dir(data, p.platform).string());
    return true;
}

void stop_vru_panel(CoreSettingsPage& p) {
    if (p.vru.mic_started) p.vru.mic.stop();
    p.vru.mic_started = false;
    p.vru.test_until_ns = 0;
}

void close_core_settings(HubModel& hub) {
    CoreSettingsPage& p = core_settings_page();
    stop_vru_panel(p);
    p.input = p.input_saved;
    p.plat_opts = p.plat_saved;
    p.title_opts = p.title_saved;
    p.prefs = p.prefs_saved;
    p.disp_plat = p.disp_plat_saved;
    p.disp_title = p.disp_title_saved;
    p.configuring = -1;
    cancel_core_capture(p);
    hub.show_core_settings = false;
}

// ---- binding capture --------------------------------------------------------

constexpr std::uint64_t kCaptureSettleNs = 300'000'000ull; // the press that armed it
constexpr std::uint64_t kCaptureTimeoutNs = 6'000'000'000ull;
constexpr int kCaptureAxis = 24000;

void begin_core_capture(CoreSettingsPage& p, int target, bool pad) {
    p.cap_target = target;
    p.cap_pad = pad;
    p.cap_armed_ns = SDL_GetTicksNS();
}

struct CorePadHit;
const CorePadHit* n64_pad_hits(int* count);
int pad_hit_target(const CorePadHit* hits, int i);
// Bind all: the next button in the list is armed as soon as one is bound.
void bind_all_advance(CoreSettingsPage& p) {
    if (!p.bind_all) return;
    int n = 0;
    const CorePadHit* hits = n64_pad_hits(&n);
    if (++p.bind_index >= n) {
        p.bind_all = false;
        return;
    }
    begin_core_capture(p, pad_hit_target(hits, p.bind_index), p.cap_pad);
}

// Every SDL event while a capture is armed, before ImGui. True = consumed.
// A pad capture takes every pad event (so the button being bound does not also
// press something on the page) and gives up after a few idle seconds; a key
// capture leaves the pad free to drive the dialog.
// A hotkey capture (the System tab's Hotkeys panel): any key, Escape
// included (it is the menu's default), or any pad button or trigger but
// Guide (Steam and the OS keep it). The prompt's Cancel, or a few idle
// seconds, gives up.
bool hotkey_capture_event(CoreSettingsPage& p, const SDL_Event& e) {
    using retcomm::hub::PadSource;
    const bool settled = SDL_GetTicksNS() - p.hk_armed_ns > kCaptureSettleNs;
    const auto a = static_cast<size_t>(p.hk_cap);
    // A slot past the actions is a player's Function button (the one held with a hotkey).
    const bool function_slot = p.hk_cap >= retcomm::hub::kHostActionCount;
    if (!p.hk_cap_pad) {
        if (e.type != SDL_EVENT_KEY_DOWN) return false;
        if (settled && !e.key.repeat) {
            p.prefs.hotkeys.key[a] = e.key.scancode;
            p.hk_cap = -1;
        }
        return true;
    }
    const bool pad_event = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
                           e.type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
                           e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION;
    if (!pad_event) return false;
    if (!settled) return true;
    PadSource got;
    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button != SDL_GAMEPAD_BUTTON_GUIDE)
        got = {PadSource::Button, e.gbutton.button};
    else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.value > kCaptureAxis)
        got = {PadSource::AxisPlus, e.gaxis.axis};
    else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.value < -kCaptureAxis &&
             e.gaxis.axis != SDL_GAMEPAD_AXIS_LEFT_TRIGGER &&
             e.gaxis.axis != SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)
        got = {PadSource::AxisMinus, e.gaxis.axis};
    if (got.kind != PadSource::None) {
        if (function_slot)
            p.input.maps[static_cast<size_t>(p.hk_cap - retcomm::hub::kHostActionCount)]
                .pad[static_cast<size_t>(retcomm::hub::PadTarget::Function)] = got;
        else
            p.prefs.hotkeys.combo[a] = got;
        p.hk_cap = -1;
    }
    return true;
}

bool core_settings_capture_event(HubModel& hub, const SDL_Event& e) {
    CoreSettingsPage& p = core_settings_page();
    if (hub.show_core_settings && p.hk_cap >= 0) return hotkey_capture_event(p, e);
    if (!hub.show_core_settings || p.configuring < 0 || p.cap_target < 0) return false;
    retcomm::hub::InputBindings& map = p.input.maps[static_cast<size_t>(p.configuring)];
    const bool settled = SDL_GetTicksNS() - p.cap_armed_ns > kCaptureSettleNs;
    using retcomm::hub::PadSource;
    if (p.cap_pad) {
        const bool pad_event = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
                               e.type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
                               e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION;
        if (!pad_event) {
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) {
                cancel_core_capture(p);
                return true;
            }
            return false;
        }
        if (!settled) return true;
        PadSource got;
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
            e.gbutton.button != SDL_GAMEPAD_BUTTON_GUIDE) // Steam's / the OS's, never bound
            got = {PadSource::Button, e.gbutton.button};
        else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.value > kCaptureAxis)
            got = {PadSource::AxisPlus, e.gaxis.axis};
        else if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.value < -kCaptureAxis &&
                 e.gaxis.axis != SDL_GAMEPAD_AXIS_LEFT_TRIGGER &&
                 e.gaxis.axis != SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)
            got = {PadSource::AxisMinus, e.gaxis.axis};
        if (got.kind != PadSource::None) {
            map.pad[static_cast<size_t>(p.cap_target)] = got;
            cancel_core_capture(p);
            bind_all_advance(p);
        }
        return true;
    }
    if (e.type != SDL_EVENT_KEY_DOWN || e.key.repeat) return false;
    if (e.key.key == SDLK_ESCAPE) {
        cancel_core_capture(p);
        p.bind_all = false;
        return true;
    }
    if (!settled) return true;
    map.key[static_cast<size_t>(p.cap_target)] = e.key.scancode;
    cancel_core_capture(p);
    bind_all_advance(p);
    return true;
}

// ---- System tab ----------------------------------------------------------------

// How a bool option spells true and false. The rcore ABI does not say
// (rcore.h: RCORE_OPT_BOOL has no stated encoding), so only a core whose own
// default shows the spelling gets a checkbox; any other is a text field.
bool bool_spelling(const retcomm::hub::CoreOptionDecl& o, std::string& t, std::string& f) {
    if (o.default_value == "true" || o.default_value == "false") { t = "true"; f = "false"; return true; }
    if (o.default_value == "1" || o.default_value == "0") { t = "1"; f = "0"; return true; }
    return false;
}

// A section heading from a key's prefix: video.renderer -> VIDEO.
std::string option_group(const std::string& key) {
    std::string g = key.substr(0, key.find('.'));
    for (char& c : g) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return g == key ? std::string("OTHER") : g;
}

// One option as a settings row. In platform scope an unset value is the
// core's default, shown as such and offered as the first choice. In title
// scope the row shows the value the title plays with -- its own file's, else
// the one it inherits -- as a plain value, with only the core's choices, less
// the value named "title": n64lle's "what this title's game.toml declares",
// which is what an unset value already means when one title is being edited.
// Such a value shows as "Default"; the hub cannot name what game.toml
// resolves it to without re-implementing the core, so it does not guess.
// Reset to Default clears the title's file.
constexpr const char* kTitleDeclaredValue = "title";
std::string core_settings_default(const CoreSettingsPage& p,
                                  const retcomm::hub::CoreOptionDecl& o) {
    const auto it = p.default_opts.find(o.key);
    return it == p.default_opts.end() ? (o.has_default ? o.default_value : std::string())
                                      : it->second;
}
// The core ABI carries stored enum values. Friendly text is presentation-only.
const std::string& core_option_value_label(const retcomm::hub::CoreOptionDecl& option,
                                           const std::string& value) {
    static const std::string fit = "Fit to screen";
    static const std::string original = "Original (4:3)";
    if (option.key == "video.aspect") {
        if (value == "fit") return fit;
        if (value == "original") return original;
    }
    return value;
}

void draw_core_option_row(CoreSettingsPage& p, const retcomm::hub::CoreOptionDecl& o,
                          const Theme& th) {
    std::map<std::string, std::string>& layer = p.title_scope ? p.title_opts : p.plat_opts;
    const auto own = layer.find(o.key);
    const bool set = own != layer.end();
    std::string inherited = core_settings_default(p, o);
    if (p.title_scope)
        if (const auto it = p.plat_opts.find(o.key); it != p.plat_opts.end()) inherited = it->second;
    const std::string cur = set ? own->second : inherited;
    const std::string label = o.label.empty() ? o.key : o.label;
    const char* inherit_word = p.title_scope ? "All titles" : "Default";

    ImGui::PushID(o.key.c_str());
    std::string t, f;
    if (o.type == "enum" && !o.values.empty()) {
        settings_row(label.c_str(), th, kSettingsCtrlW);
        const std::string& display = core_option_value_label(o, cur);
        const std::string preview =
            !p.title_scope ? (set ? display : std::string(inherit_word) + ": " + display)
                           : (cur == kTitleDeclaredValue ? std::string("Default") : display);
        if (ImGui::BeginCombo("##v", preview.c_str())) {
            if (!p.title_scope &&
                ImGui::Selectable((std::string(inherit_word) + " (" + core_option_value_label(o, inherited) + ")").c_str(),
                                  !set))
                layer.erase(o.key);
            for (const std::string& v : o.values) {
                if (p.title_scope && v == kTitleDeclaredValue) continue;
                const bool chosen = (set || p.title_scope) && v == cur;
                if (ImGui::Selectable(core_option_value_label(o, v).c_str(), chosen)) layer[o.key] = v;
                if (chosen) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    } else if (o.type == "bool" && bool_spelling(o, t, f)) {
        bool on = cur == t;
        if (settings_checkbox(label.c_str(), "##v", th, &on)) layer[o.key] = on ? t : f;
    } else if (o.type == "int") {
        settings_row(label.c_str(), th, kSettingsCtrlW);
        long long v = 0;
        try { v = std::stoll(cur); } catch (...) { v = o.int_min; }
        // Committed on every edit: v is rebuilt from the draft each frame, so
        // waiting for the field to lose focus would read back the old value.
        if (ImGui::InputScalar("##v", ImGuiDataType_S64, &v)) {
            if (o.int_min < o.int_max) v = std::clamp<long long>(v, o.int_min, o.int_max);
            layer[o.key] = std::to_string(v);
        }
    } else {
        settings_row(label.c_str(), th, kSettingsCtrlW * 1.4f);
        char buf[512];
        copy_buf(buf, sizeof buf, set ? cur : std::string());
        const std::string hint = inherited.empty() ? std::string("unset") : inherited;
        if (ImGui::InputTextWithHint("##v", hint.c_str(), buf, sizeof buf)) {
            if (buf[0]) layer[o.key] = buf;
            else layer.erase(o.key);
        }
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        const bool has_default = o.has_default || p.default_opts.count(o.key);
        const std::string default_value = core_settings_default(p, o);
        ImGui::SetTooltip("%s\n\n%s%s%s%s", o.description.c_str(), o.key.c_str(),
                          has_default ? "  \xC2\xB7  default " : "",
                          has_default ? core_option_value_label(o, default_value).c_str() : "",
                          o.restart ? "\nApplies the next time a game starts." : "");
    }
    ImGui::PopID();
}

void draw_core_option_group(CoreSettingsPage& p, const Theme& th, bool developer) {
    std::string group;
    for (const retcomm::hub::CoreOptionDecl& o : p.desc.options) {
        if (o.developer != developer) continue;
        const std::string g = option_group(o.key);
        if (g != group) {
            if (!group.empty()) ImGui::Dummy(ImVec2(0, 8));
            group = g;
            ImGui::TextColored(th.text_muted, "%s", g.c_str());
            ImGui::Separator();
        }
        draw_core_option_row(p, o, th);
    }
}

// Values stored for keys the core no longer declares: the runner refuses an
// --opt it does not know, so they are shown to be removed, not hidden. On the
// System tab, so a release build (no Developer page) still shows them.
void draw_core_stale_options(CoreSettingsPage& p, const Theme& th) {
    std::map<std::string, std::string>& layer = p.title_scope ? p.title_opts : p.plat_opts;
    std::vector<std::string> stale;
    if (p.desc.ok)
        for (const auto& [k, v] : layer)
            if (std::none_of(p.desc.options.begin(), p.desc.options.end(),
                             [&](const retcomm::hub::CoreOptionDecl& o) { return o.key == k; }))
                stale.push_back(k);
    if (!stale.empty()) {
        ImGui::Dummy(ImVec2(0, 10));
        ImGui::TextColored(th.warn, "NOT DECLARED BY THIS CORE");
        ImGui::Separator();
        for (const std::string& k : stale) {
            ImGui::PushID(k.c_str());
            const std::string row = k + " = " + layer[k];
            settings_row(row.c_str(), th, 110.f);
            if (ImGui::Button("Remove", ImVec2(110.f, 0))) layer.erase(k);
            ImGui::PopID();
        }
    }
}

// The System tab's right panel: the host's shortcuts in game, the same for
// every core (play.ini; PlayPrefs::hotkeys). Saved with the page.
void draw_core_hotkeys_panel(HubModel& hub, CoreSettingsPage& p, const Theme& th, float panel_h,
                             bool borderless = false) {
    using retcomm::hub::HostAction;
    using retcomm::hub::kHostActionCount;
    retcomm::hub::HostHotkeys& hk = p.prefs.hotkeys;
    ImGui::BeginChild("core_hotkeys", ImVec2(0, panel_h),
                      borderless ? ImGuiChildFlags_NavFlattened : ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    auto heading = [&](const char* t) {
        ImGui::TextColored(th.text_muted, "%s", t);
        ImGui::Separator();
    };
    constexpr float kChipW = 150.f;
    auto chip = [&](int a, bool pad, const std::string& text) {
        const bool capturing = p.hk_cap == a && p.hk_cap_pad == pad;
        if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, th.accent);
        const std::string label = (capturing ? std::string("[ ... ]") : (text.empty() ? "-" : text)) +
                                  (pad ? "##pad" : "##key") + std::to_string(a);
        if (ImGui::Button(label.c_str(), ImVec2(kChipW, 0))) {
            p.hk_cap = a;
            p.hk_cap_pad = pad;
            p.hk_armed_ns = SDL_GetTicksNS();
        }
        if (capturing) ImGui::PopStyleColor();
    };

    heading("HOTKEYS: KEYBOARD");
    for (int a = 0; a < kHostActionCount; ++a) {
        const SDL_Scancode k = hk.key[static_cast<size_t>(a)];
        settings_row(retcomm::hub::host_action_label(static_cast<HostAction>(a)), th, kChipW);
        chip(a, false, k == SDL_SCANCODE_UNKNOWN ? std::string() : SDL_GetScancodeName(k));
    }
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped("F1 also opens the pause menu, and keypad + / - change the volume.");
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, 8));
    heading("HOTKEYS: CONTROLLER");
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped("Hold Function and press the button. Function is set per controller: "
                       "Gamepads, Configure (by default the Select / Back button). While it is "
                       "held the game gets no buttons from that controller. Turbo's combo "
                       "turns it on and off; its key works while held.");
    ImGui::PopStyleColor();
    for (int a = 0; a < kHostActionCount; ++a) {
        settings_row(retcomm::hub::host_action_label(static_cast<HostAction>(a)), th, kChipW);
        const std::string b = retcomm::hub::pad_source_label(hk.combo[static_cast<size_t>(a)]);
        chip(a, true, b.empty() ? std::string() : "Function + " + b);
    }
    settings_row("Pause menu, also", th, kChipW);
    ImGui::BeginDisabled();
    ImGui::Button("L3 + R3", ImVec2(kChipW, 0));
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Both sticks pressed in, on any controller. The Guide button is left "
                          "alone: Steam and the OS usually keep it.");

    ImGui::Dummy(ImVec2(0, 8));
    if (ImGui::Button("Default hotkeys")) {
        hk = retcomm::hub::default_host_hotkeys();
        p.hk_cap = -1;
    }

    // The capture prompt.
    if (p.hk_cap >= 0 && !ImGui::IsPopupOpen("Hotkey###hk_bind")) ImGui::OpenPopup("Hotkey###hk_bind");
    center_modal_next();
    if (ImGui::BeginPopupModal("Hotkey###hk_bind", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        if (p.hk_cap < 0) {
            ImGui::CloseCurrentPopup();
        } else {
            const char* what = retcomm::hub::host_action_label(static_cast<HostAction>(p.hk_cap));
            const std::uint64_t left =
                kCaptureTimeoutNs - std::min(kCaptureTimeoutNs, SDL_GetTicksNS() - p.hk_armed_ns);
            if (p.hk_cap_pad)
                ImGui::Text("Press the button to hold with Function for %s.", what);
            else
                ImGui::Text("Press the key for %s.", what);
            ImGui::TextColored(th.text_muted, "Cancels by itself in %d s.",
                               static_cast<int>(left / 1'000'000'000ull) + 1);
            if (left == 0) p.hk_cap = -1;
            ImGui::Dummy(ImVec2(0, 6));
            if (ImGui::Button("Unbind") && p.hk_cap >= 0) {
                const auto a = static_cast<size_t>(p.hk_cap);
                if (p.hk_cap_pad) hk.combo[a] = {};
                else hk.key[a] = SDL_SCANCODE_UNKNOWN;
                p.hk_cap = -1;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) p.hk_cap = -1;
        }
        ImGui::EndPopup();
    }
    ImGui::EndChild();
}

// The hub's own display rows, beside the core's video options: how the picture
// is scaled to the window (hub_picture.hpp). Not the core's -- they change
// nothing a game computes -- so they show whatever the core declares, and are
// kept in display.ini, never handed to the runner. Scoped like the options:
// in platform scope an unset value shows as the default; in title scope the
// value the title plays with (its own, else every title's) shows plainly, and
// Reset to Default clears the title's file.
void draw_core_display_rows(CoreSettingsPage& p, const Theme& th) {
    using retcomm::hub::OutputFilter;
    std::map<std::string, std::string>& layer = p.title_scope ? p.disp_title : p.disp_plat;
    // What an unset value in this layer means: every title's, else the default.
    const retcomm::hub::PictureStyle inherited = retcomm::hub::resolve_picture_style(
        p.title_scope ? p.disp_plat : std::map<std::string, std::string>{}, {});
    const retcomm::hub::PictureStyle cur = retcomm::hub::resolve_picture_style(
        p.disp_plat, p.title_scope ? p.disp_title : std::map<std::string, std::string>{});
    const char* inherit_word = p.title_scope ? "All titles" : "Default";

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::TextColored(th.text_muted, "DISPLAY");
    ImGui::Separator();
    ImGui::PushID("display");
    settings_row("Output filter", th, kSettingsCtrlW);
    const bool set = layer.count(retcomm::hub::kDisplayOutputFilter) != 0;
    const std::string preview =
        !p.title_scope && !set
            ? std::string(inherit_word) + ": " + retcomm::hub::output_filter_label(inherited.filter)
            : std::string(retcomm::hub::output_filter_label(cur.filter));
    if (ImGui::BeginCombo("##filter", preview.c_str())) {
        if (!p.title_scope &&
            ImGui::Selectable((std::string(inherit_word) + " (" +
                               retcomm::hub::output_filter_label(inherited.filter) + ")")
                                  .c_str(),
                              !set))
            layer.erase(retcomm::hub::kDisplayOutputFilter);
        for (int i = 0; i < retcomm::hub::kOutputFilterCount; ++i) {
            const auto f = static_cast<OutputFilter>(i);
            const bool chosen = (set || p.title_scope) && f == cur.filter;
            if (ImGui::Selectable(retcomm::hub::output_filter_label(f), chosen))
                layer[retcomm::hub::kDisplayOutputFilter] = retcomm::hub::output_filter_key(f);
            if (chosen) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip(
            "How the picture is scaled to the window. The hub's, not the core's: it changes\n"
            "nothing the game computes, and applies the next time a game starts.\n\n"
            "Bilinear: smooth (the default, as the hub always drew it).\n"
            "Nearest: hard pixel edges; uneven rows and columns when the window\n"
            "is not a whole multiple of the picture.\n"
            "Sharp bilinear: crisp, even pixels; only their edges are blended.\n\n"
            "A picture larger than the window (a raised internal resolution) is\n"
            "always scaled down smoothly.");
    bool integer = cur.integer_scale;
    if (settings_checkbox("Integer scale", "##integer", th, &integer))
        layer[retcomm::hub::kDisplayIntegerScale] = integer ? "1" : "0";
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Only whole multiples of the picture's height, with black borders\n"
                          "around it. A picture taller than the window is fitted as usual.");
    ImGui::PopID();
}

void draw_core_system_tab(HubModel& hub, CoreSettingsPage& p, const Theme& th, float panel_h) {
    const float gap = 12.f;
    const float col_w = std::max(300.f, (ImGui::GetContentRegionAvail().x - gap) * 0.5f);
    ImGui::BeginChild("core_player_opts", ImVec2(col_w, panel_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    if (!p.desc_ready) {
        ImGui::TextDisabled("Asking the core what it declares...");
    } else if (!p.desc.ok) {
        ImGui::TextColored(th.warn, "The core's settings are unavailable.");
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped("%s", p.desc.error.c_str());
        ImGui::TextWrapped("Open a %s title once (Direct mode, or Play from the library) with "
                           "a runner that reports 'describe 1', and this page remembers what "
                           "its core declared.",
                           platform_display_name(p.platform));
        ImGui::PopStyleColor();
    } else {
        draw_core_option_group(p, th, false);
    }
    draw_core_display_rows(p, th);
    // Not the core's: Retro-Runtime's play overlay, the same for every core
    // (play.ini). The hotkeys change the same values in game.
    ImGui::Dummy(ImVec2(0, 8));
    ImGui::TextColored(th.text_muted, "OVERLAY & AUDIO (EVERY SYSTEM)");
    ImGui::Separator();
    settings_checkbox("Show FPS", "##showfps", th, &p.prefs.show_fps);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Frames per second in the top left while playing.");
    settings_checkbox("Sound during turbo", "##turbosound", th, &p.prefs.turbo_sound);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Keep the game's sound while turbo runs, at its own pitch: stretches of\n"
                          "it play and the rest is skipped, as other emulators fast-forward.\n"
                          "Off mutes it during turbo.");
    settings_row("Volume", th, kSettingsCtrlW);
    ImGui::SliderInt("##volume", &p.prefs.volume, 0, 100, "%d%%");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("In game, the volume hotkeys change it (a meter shows on the right).");
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped("The in-game shortcuts are on the right.");
    ImGui::PopStyleColor();
    draw_core_stale_options(p, th);
    ImGui::EndChild();
    ImGui::SameLine(0.f, gap);
    draw_core_hotkeys_panel(hub, p, th, panel_h);
}

// The Developer page: the options the core marks developer-only.
void draw_core_developer_page(HubModel& hub, CoreSettingsPage& p, const Theme& th, float panel_h) {
    ImGui::BeginChild("core_dev_opts", ImVec2(0, panel_h), ImGuiChildFlags_Borders,
                      page_wheel_flags(hub));
    size_t dev = 0;
    for (const auto& o : p.desc.options) dev += o.developer ? 1 : 0;
    ImGui::TextColored(th.text_muted, "DEVELOPER");
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped(
        "Options the core marks as developer-only: diagnostics, and the engine's policy knobs. "
        "Leave them alone to play; an unset knob is the engine's own default.");
    ImGui::PopStyleColor();
    const std::string lbl = "Show developer options (" + std::to_string(dev) + ")";
    // Never disabled: it also shows the Update page's Browse buttons, which
    // matter most when the core declares nothing (a runner without --describe).
    // A view preference, not a core setting: saved at once, no Save needed.
    if (settings_checkbox(lbl.c_str(), "##showdev", th, &p.show_developer)) {
        hub.cfg.show_developer_options = p.show_developer;
        std::string err;
        if (!retcomm::save_app_config(hub.paths.config_path, hub.cfg, &err))
            hub.append_log("config not saved: " + err);
    }
    if (p.show_developer && p.desc.ok) {
        ImGui::Dummy(ImVec2(0, 6));
        draw_core_option_group(p, th, true);
    }
    ImGui::EndChild();
}

// ---- Gamepads tab -------------------------------------------------------------

struct CorePadHit {
    retcomm::hub::PadTarget target;
    float nx, ny; // on n64_controller.png (800x760): the button centres of
                  // assets/src/n64_controller.py, which draws it
};

const CorePadHit* n64_pad_hits(int* count) {
    using retcomm::hub::PadTarget;
    constexpr float W = 800.f, H = 760.f;
    static const CorePadHit kHits[] = {
        // L and R sit on the top edge (they are on its back), Z on the centre
        // prong (it is under it).
        {PadTarget::L1, 205.f / W, 128.f / H},         {PadTarget::R1, 595.f / W, 128.f / H},
        {PadTarget::DpadUp, 193.f / W, 183.f / H},     {PadTarget::DpadDown, 193.f / W, 298.f / H},
        {PadTarget::DpadLeft, 133.f / W, 240.f / H},   {PadTarget::DpadRight, 253.f / W, 240.f / H},
        {PadTarget::Start, 400.f / W, 262.f / H},
        {PadTarget::LyPlus, 400.f / W, 329.f / H},     {PadTarget::LyMinus, 400.f / W, 455.f / H},
        {PadTarget::LxMinus, 322.f / W, 392.f / H},    {PadTarget::LxPlus, 478.f / W, 392.f / H},
        {PadTarget::L2, 400.f / W, 600.f / H},
        {PadTarget::West, 511.f / W, 260.f / H},       {PadTarget::South, 556.f / W, 309.f / H},
        {PadTarget::RyPlus, 611.f / W, 189.f / H},     {PadTarget::RyMinus, 611.f / W, 262.f / H},
        // C-Left / C-Right chips sit a little outside their buttons, so the
        // two do not touch across the diamond.
        {PadTarget::RxMinus, 560.f / W, 225.f / H},    {PadTarget::RxPlus, 663.f / W, 225.f / H},
    };
    *count = static_cast<int>(sizeof(kHits) / sizeof(kHits[0]));
    return kHits;
}
int pad_hit_target(const CorePadHit* hits, int i) { return static_cast<int>(hits[i].target); }

// The controller's bounds in the picture (its outline spans x 77-723, y 61-687).
constexpr float kN64CropU0 = 60.f / 800.f;
constexpr float kN64CropV0 = 44.f / 760.f;
constexpr float kN64CropU1 = 740.f / 800.f;
constexpr float kN64CropV1 = 704.f / 760.f;

// A chip's worth of text for a pad input.
std::string pad_source_short(const retcomm::hub::PadSource& s) {
    using retcomm::hub::PadSource;
    if (s.kind == PadSource::None) return "-";
    if (s.kind == PadSource::Button) {
        switch (static_cast<SDL_GamepadButton>(s.code)) {
            case SDL_GAMEPAD_BUTTON_SOUTH: return "A";
            case SDL_GAMEPAD_BUTTON_EAST: return "B";
            case SDL_GAMEPAD_BUTTON_WEST: return "X";
            case SDL_GAMEPAD_BUTTON_NORTH: return "Y";
            case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return "LB";
            case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return "RB";
            case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "LS click";
            case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "RS click";
            case SDL_GAMEPAD_BUTTON_START: return "Start";
            case SDL_GAMEPAD_BUTTON_BACK: return "Back";
            case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-Up";
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-Down";
            case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-Left";
            case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-Right";
            default: return retcomm::hub::pad_source_to_string(s);
        }
    }
    const bool plus = s.kind == PadSource::AxisPlus;
    switch (static_cast<SDL_GamepadAxis>(s.code)) {
        case SDL_GAMEPAD_AXIS_LEFTX: return plus ? "LS Right" : "LS Left";
        case SDL_GAMEPAD_AXIS_LEFTY: return plus ? "LS Down" : "LS Up";
        case SDL_GAMEPAD_AXIS_RIGHTX: return plus ? "RS Right" : "RS Left";
        case SDL_GAMEPAD_AXIS_RIGHTY: return plus ? "RS Down" : "RS Up";
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return "LT";
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return "RT";
        default: return retcomm::hub::pad_source_to_string(s);
    }
}

struct ConnectedPad {
    std::string guid, name;
};

std::vector<ConnectedPad> connected_pads() {
    std::vector<ConnectedPad> out;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && i < count; ++i) {
        const char* n = SDL_GetGamepadNameForID(ids[i]);
        out.push_back({retcomm::hub::gamepad_guid_string(ids[i]), n ? n : "Gamepad"});
    }
    SDL_free(ids);
    return out;
}

void draw_core_seat_source_combo(CoreSettingsPage& p, int seat,
                                 const std::vector<ConnectedPad>& pads) {
    using retcomm::hub::SeatAssign;
    SeatAssign& s = p.input.seats[static_cast<size_t>(seat)];
    std::string preview;
    switch (s.source) {
        case SeatAssign::Auto: preview = "Auto"; break;
        case SeatAssign::Keyboard: preview = "Keyboard"; break;
        case SeatAssign::None: preview = "None (unplugged)"; break;
        case SeatAssign::Gamepad: preview = s.name.empty() ? s.guid : s.name; break;
    }
    if (!ImGui::BeginCombo("##src", preview.c_str())) return;
    if (ImGui::Selectable("Auto (next free gamepad)", s.source == SeatAssign::Auto))
        s = {SeatAssign::Auto, "", ""};
    if (ImGui::Selectable("Keyboard", s.source == SeatAssign::Keyboard))
        s = {SeatAssign::Keyboard, "", ""};
    bool listed = false;
    for (size_t i = 0; i < pads.size(); ++i) {
        const bool sel = s.source == SeatAssign::Gamepad && s.guid == pads[i].guid;
        listed |= sel;
        const std::string item = pads[i].name + "##pad" + std::to_string(i);
        if (ImGui::Selectable(item.c_str(), sel)) s = {SeatAssign::Gamepad, pads[i].guid, pads[i].name};
    }
    if (s.source == SeatAssign::Gamepad && !listed)
        ImGui::Selectable((preview + " (not connected)").c_str(), true);
    if (ImGui::Selectable("None (unplugged)", s.source == SeatAssign::None))
        s = {SeatAssign::None, "", ""};
    ImGui::EndCombo();
}

// The pad picture with a chip on every input the core has, the SNES page's
// shape. Clicking a chip starts a capture for it.
void draw_core_pad_map(CoreSettingsPage& p, const Theme& th, bool keyboard, BoxartCache& boxart) {
    using namespace retcomm::hub;
    const InputBindings& map = p.input.maps[static_cast<size_t>(p.configuring)];
    if (retcomm::hub::overlay::enabled()) {
        // The overlay lists the inputs as rows, two across: a chip on a picture
        // is too small to hit on a phone.
        namespace ov = retcomm::hub::overlay;
        const ov::Metrics m = ov::metrics(ImGui::GetMainViewport()->Size);
        ImGui::BeginChild("core_map_panel", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        int n = 0;
        const CorePadHit* hits = n64_pad_hits(&n);
        if (ImGui::BeginTable("##binds", ImGui::GetContentRegionAvail().x > 700.f ? 2 : 1,
                              ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings)) {
            for (int i = 0; i < n; ++i) {
                const int t = static_cast<int>(hits[i].target);
                std::string bound;
                if (keyboard) {
                    const SDL_Scancode sc = map.key[static_cast<size_t>(t)];
                    bound = sc == SDL_SCANCODE_UNKNOWN ? "-" : SDL_GetScancodeName(sc);
                } else {
                    bound = pad_source_short(map.pad[static_cast<size_t>(t)]);
                }
                if (p.cap_target == t && p.cap_pad == !keyboard) bound = "press...";
                ImGui::TableNextColumn();
                const PadTarget pt = static_cast<PadTarget>(t);
                if (ov::setting_row(m, std::to_string(t).c_str(), pad_target_label(pt, p.desc).c_str(),
                                    bound))
                    begin_core_capture(p, t, !keyboard);
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
        return;
    }
    // The same picture as the seat cards (the chips sit on its buttons).
    fs::path art = find_hub_asset_file("controllers", "n64_controller.png");
    const BoxartTexture* tex = art.empty() ? nullptr : boxart.get("pad:n64:card", art);

    ImGui::BeginChild("core_map_panel", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::TextColored(th.text_muted, keyboard ? "KEYBOARD BINDINGS" : "GAMEPAD BINDINGS");
    ImGui::TextColored(th.text_muted,
                       keyboard ? "Click a button, then press the key to bind (Esc cancels). "
                                  "Chips light while a bound key is held."
                                : "Click a button, then press the gamepad button or push the "
                                  "stick or trigger that should drive it.");
    ImGui::Separator();

    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float avail_h = std::max(140.f, ImGui::GetContentRegionAvail().y - 4.f);
    const float crop_w = kN64CropU1 - kN64CropU0;
    const float crop_h = kN64CropV1 - kN64CropV0;
    const float art_aspect = tex && tex->height > 0
                                 ? static_cast<float>(tex->width) / static_cast<float>(tex->height)
                                 : 800.f / 760.f;
    const float aspect = art_aspect * (crop_w / crop_h);
    constexpr float kEdgePad = 4.f;
    float img_w = std::max(1.f, avail_w - kEdgePad * 2.f);
    float img_h = img_w / aspect;
    if (img_h > avail_h - kEdgePad * 2.f) {
        img_h = std::max(1.f, avail_h - kEdgePad * 2.f);
        img_w = img_h * aspect;
    }
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float img_x = origin.x + (avail_w - img_w) * 0.5f;
    const float img_y = origin.y + (avail_h - img_h) * 0.5f;
    ImGui::Dummy(ImVec2(avail_w, avail_h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (tex && tex->gl_id) {
        dl->AddImage(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)),
                     ImVec2(img_x, img_y), ImVec2(img_x + img_w, img_y + img_h),
                     ImVec2(kN64CropU0, kN64CropV0), ImVec2(kN64CropU1, kN64CropV1));
    } else {
        dl->AddRectFilled(ImVec2(img_x, img_y), ImVec2(img_x + img_w, img_y + img_h),
                          ImGui::ColorConvertFloat4ToU32(th.control));
        dl->AddText(ImVec2(img_x + 12.f, img_y + 12.f), ImGui::ColorConvertFloat4ToU32(th.warn),
                    art.empty() ? "pad art missing (assets/controllers/n64_controller.png)"
                                : "pad art failed to load");
    }

    int n = 0;
    const CorePadHit* hits = n64_pad_hits(&n);
    const float ui_scale = std::clamp(img_w / 570.f, 0.95f, 2.1f);
    const float chip_w = 64.f * ui_scale;
    const float chip_h = 18.f * ui_scale;
    int nkeys = 0;
    const bool* keys = keyboard ? SDL_GetKeyboardState(&nkeys) : nullptr;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.f * ui_scale, 0.f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.f * ui_scale);
    ImGui::SetWindowFontScale(0.74f * ui_scale);
    for (int i = 0; i < n; ++i) {
        const int t = static_cast<int>(hits[i].target);
        std::string bound;
        bool live = false;
        if (keyboard) {
            const SDL_Scancode sc = map.key[static_cast<size_t>(t)];
            bound = sc == SDL_SCANCODE_UNKNOWN ? "-" : SDL_GetScancodeName(sc);
            live = sc > 0 && sc < nkeys && keys[sc];
        } else {
            bound = pad_source_short(map.pad[static_cast<size_t>(t)]);
        }
        const bool capturing = p.cap_target == t && p.cap_pad == !keyboard;
        const float cx = img_x + ((hits[i].nx - kN64CropU0) / crop_w) * img_w;
        const float cy = img_y + ((hits[i].ny - kN64CropV0) / crop_h) * img_h;
        ImGui::SetCursorScreenPos(ImVec2(cx - chip_w * 0.5f, cy - chip_h * 0.5f));
        ImGui::PushID(t);
        if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, th.accent);
        else if (live) ImGui::PushStyleColor(ImGuiCol_Button, th.good_button);
        else ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(th.control.x, th.control.y, th.control.z, 0.9f));
        if (ImGui::Button(capturing ? "[ ... ]" : bound.c_str(), ImVec2(chip_w, chip_h)))
            begin_core_capture(p, t, !keyboard);
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            const PadTarget pt = static_cast<PadTarget>(t);
            ImGui::SetTooltip("%s  (%s)\nBound: %s", pad_target_label(pt, p.desc).c_str(),
                              pad_target_generic_name(pt),
                              keyboard ? bound.c_str()
                                       : pad_source_display(map.pad[static_cast<size_t>(t)]).c_str());
        }
        ImGui::PopID();
    }
    ImGui::SetWindowFontScale(1.f);
    ImGui::PopStyleVar(2);
    ImGui::EndChild();
}

// One seat's controller page, as a modal over the seat cards: the Super
// Nintendo page's shape (header row, the pad inside a sized child, a footer).
void overlay_group_label(const char* text);

// The overlay's page for one player's buttons. Everything on it is saved the moment it
// changes (core_autosave_input), so it has no Save or Cancel; B leaves. Top: where the
// input comes from, which map is shown, the stick deadzone and Reset to default. Below:
// every button as a row; pressing one asks for its binding on a screen of its own.
void draw_core_configure_overlay(CoreSettingsPage& p, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    using namespace retcomm::hub;
    namespace ov = retcomm::hub::overlay;
    const int seat = p.configuring;
    SeatAssign& sa = p.input.seats[static_cast<size_t>(seat)];
    ImGui::PushID(seat);
    ImGui::BeginChild("##cfgpage", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    // Waiting for a binding: the page asks for it.
    if (p.cap_target >= 0) {
        const PadTarget pt = static_cast<PadTarget>(p.cap_target);
        const std::string label = pad_target_label(pt, p.desc);
        const std::uint64_t left = kCaptureTimeoutNs - std::min(kCaptureTimeoutNs, SDL_GetTicksNS() - p.cap_armed_ns);
        if (left == 0) {
            cancel_core_capture(p);
        } else {
            const float w = ImGui::GetContentRegionAvail().x;
            ImGui::Dummy(ImVec2(0, std::max(10.f, ImGui::GetContentRegionAvail().y * 0.16f)));
            auto centred = [&](const std::string& text, float scale, bool muted) {
                ImGui::SetWindowFontScale(scale);
                ImGui::SetCursorPosX(std::max(0.f, (w - ImGui::CalcTextSize(text.c_str()).x) * 0.5f));
                if (muted) ImGui::TextColored(th.text_muted, "%s", text.c_str());
                else ImGui::TextUnformatted(text.c_str());
                ImGui::SetWindowFontScale(1.f);
            };
            centred(label, 1.6f, false);
            centred(p.cap_pad ? "Press a gamepad button, or push a stick or trigger" : "Press the key", 1.1f, true);
            centred("Gives up in " + std::to_string(static_cast<int>(left / 1'000'000'000ull) + 1) + " s", 0.95f, true);
            ImGui::Dummy(ImVec2(0, 24));
            ImGui::SetCursorPosX(std::max(0.f, (w - (150.f * 2 + 12.f)) * 0.5f));
            if (ov::action_button("Unbind", false, 150.f)) {
                InputBindings& map = p.input.maps[static_cast<size_t>(seat)];
                if (p.cap_pad) map.pad[static_cast<size_t>(p.cap_target)] = {};
                else map.key[static_cast<size_t>(p.cap_target)] = SDL_SCANCODE_UNKNOWN;
                cancel_core_capture(p);
            }
            ImGui::SameLine(0, 12.f);
            if (ov::action_button("Cancel", false, 150.f)) cancel_core_capture(p);
            ImGui::EndChild();
            ImGui::PopID();
            return;
        }
    }

    ImGui::SetWindowFontScale(1.1f);
    ImGui::Text("Player %d  >  buttons", seat + 1);
    ImGui::SetWindowFontScale(1.f);
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::BeginChild("##cfgrows", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    const std::vector<ConnectedPad> pads = connected_pads();

    // Where the input comes from.
    {
        std::string src;
        switch (sa.source) {
            case SeatAssign::Auto: src = "Auto"; break;
            case SeatAssign::Keyboard: src = "Keyboard"; break;
            case SeatAssign::None: src = "None"; break;
            case SeatAssign::Gamepad: src = sa.name.empty() ? sa.guid : sa.name; break;
        }
        if (ov::setting_row(m, "src", "Input source", src,
                            "What drives this player: the next free gamepad, the keyboard, one gamepad by name, or nothing."))
            ov::open_picker("##src");
        std::vector<ov::PickerChoice> choices{{"Auto", "The next free gamepad"}, {"Keyboard", ""}};
        std::vector<SeatAssign> assigns{{SeatAssign::Auto, "", ""}, {SeatAssign::Keyboard, "", ""}};
        int current = sa.source == SeatAssign::Auto ? 0 : sa.source == SeatAssign::Keyboard ? 1 : -1;
        for (const ConnectedPad& c : pads) {
            if (sa.source == SeatAssign::Gamepad && sa.guid == c.guid) current = static_cast<int>(choices.size());
            choices.push_back({c.name, ""});
            assigns.push_back({SeatAssign::Gamepad, c.guid, c.name});
        }
        if (sa.source == SeatAssign::Gamepad && current < 0) {
            current = static_cast<int>(choices.size());
            choices.push_back({src, "not connected"});
            assigns.push_back(sa);
        }
        if (sa.source == SeatAssign::None) current = static_cast<int>(choices.size());
        choices.push_back({"None", "Unplugged"});
        assigns.push_back({SeatAssign::None, "", ""});
        const int pick = ov::picker(m, "##src", "Input source", choices, current);
        if (pick >= 0) sa = assigns[static_cast<size_t>(pick)];
    }
    // The map is the seat's device. An Auto seat can end up on either (port 1 falls back to
    // the keyboard), so it is the one seat that picks.
    const bool is_auto = sa.source == SeatAssign::Auto;
    if (!is_auto) p.map_keyboard = sa.source == SeatAssign::Keyboard;
    if (is_auto) {
        if (ov::setting_row(m, "map", "Map shown", p.map_keyboard ? "Keyboard" : "Gamepad",
                            "An Auto player can end up on either, so choose which map the rows below show."))
            ov::open_picker("##map");
        const int pick = ov::picker(m, "##map", "Map shown", {{"Gamepad", ""}, {"Keyboard", ""}}, p.map_keyboard ? 1 : 0);
        if (pick >= 0) {
            p.map_keyboard = pick == 1;
            cancel_core_capture(p);
        }
    }
    {
        int dz = p.input.deadzone_pct;
        if (ov::stepper_row(m, "dz", "Stick deadzone (every player)", &dz, 0, 50, 1, "%",
                            "Stick travel ignored around the centre, then rescaled so a full push is still full. 0 sends the "
                            "stick as the pad reports it; most N64 games have a deadzone of their own."))
            p.input.deadzone_pct = dz;
    }
    if (ov::setting_row(m, "reset", "Reset to default", "This player's buttons",
                        "Puts this player's buttons back to the defaults."))
        p.input.maps[static_cast<size_t>(seat)] = default_input_bindings();

    // The buttons.
    overlay_group_label(p.map_keyboard ? "Keyboard keys" : "Gamepad buttons");
    const InputBindings& map = p.input.maps[static_cast<size_t>(seat)];
    int n = 0;
    const CorePadHit* hits = n64_pad_hits(&n);
    if (ImGui::BeginTable("##binds", ImGui::GetContentRegionAvail().x > 760.f ? 2 : 1,
                          ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings)) {
        for (int i = 0; i < n; ++i) {
            const int t = pad_hit_target(hits, i);
            if (t == static_cast<int>(PadTarget::Function)) continue; // set under Settings > Hotkeys
            std::string bound;
            if (p.map_keyboard) {
                const SDL_Scancode sc = map.key[static_cast<size_t>(t)];
                bound = sc == SDL_SCANCODE_UNKNOWN ? "-" : SDL_GetScancodeName(sc);
            } else {
                bound = pad_source_short(map.pad[static_cast<size_t>(t)]);
            }
            ImGui::TableNextColumn();
            if (ov::setting_row(m, std::to_string(t).c_str(), pad_target_label(static_cast<PadTarget>(t), p.desc).c_str(), bound))
                begin_core_capture(p, t, !p.map_keyboard);
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
    ImGui::EndChild();
    ImGui::PopID();
}

void draw_core_configure_modal(CoreSettingsPage& p, const Theme& th, BoxartCache& boxart) {
    using namespace retcomm::hub;
    if (p.configuring < 0 || p.configuring >= kInputSeats) return;
    const int seat = p.configuring;
    SeatAssign& sa = p.input.seats[static_cast<size_t>(seat)];

    // The overlay shows this as a page of its own (a scene change), not a window
    // over the settings: the caller gives it the whole body.
    const bool page = retcomm::hub::overlay::enabled();
    if (page) {
        draw_core_configure_overlay(p, th, retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size));
        return;
    }
    if (page && p.cfg_backup_seat != seat) {
        p.cfg_backup = p.input; // Cancel puts this back
        p.cfg_backup_seat = seat;
    }
    if (!page) ImGui::OpenPopup("##core_pad_cfg");
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(1100.f, vp->WorkSize.x * 0.96f),
                                    std::min(860.f, vp->WorkSize.y * 0.94f)),
                             ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    const bool ov_on = page;
    if (ov_on && !page) {
        ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
        ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 150));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f, 14.f));
    }
    const bool cfg_open =
        page ? ImGui::BeginChild("##core_pad_cfg_page", ImVec2(0, 0), ImGuiChildFlags_NavFlattened,
                                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)
             : ImGui::BeginPopupModal("##core_pad_cfg", nullptr, ImGuiWindowFlags_None);
    if (ov_on && !page) {
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
    }
    if (!cfg_open) {
        if (page) ImGui::EndChild();
        return;
    }

    if (ov_on) {
        ImGui::SetWindowFontScale(1.2f);
        ImGui::Text("Player %d buttons", seat + 1);
        ImGui::SetWindowFontScale(1.f);
    } else {
        ImGui::TextColored(th.accent, "CONTROLLER - PLAYER %d", seat + 1);
    }
    if (!page) {
        ImGui::SameLine();
        constexpr float kCloseW = 80.f;
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - kCloseW - (ov_on ? 20.f : 0.f));
        if (ov_on) ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 8.f);
        if (ov_on ? retcomm::hub::overlay::action_button("Close", false, kCloseW + 20.f)
                  : ImGui::Button("Close", ImVec2(kCloseW, 0))) {
            cancel_core_capture(p);
            p.configuring = -1;
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
    }
    ImGui::Separator();
    ImGui::PushID(seat);

    // The map is the seat's device. An Auto seat can end up on either (port 1
    // falls back to the keyboard), so it is the one seat that picks.
    const bool is_auto = sa.source == SeatAssign::Auto;
    if (!is_auto) p.map_keyboard = sa.source == SeatAssign::Keyboard;
    if (ImGui::BeginTable("core_cfg_top", is_auto ? 3 : 2,
                          ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextColored(th.text_muted, "Input source");
        if (is_auto) {
            ImGui::TableNextColumn();
            ImGui::TextColored(th.text_muted, "Map shown");
        }
        ImGui::TableNextColumn();
        ImGui::TextColored(th.text_muted, "Stick deadzone (all seats)");

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-1.f);
        draw_core_seat_source_combo(p, seat, connected_pads());
        if (is_auto) {
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.f);
            int which = p.map_keyboard ? 1 : 0;
            static const char* kMaps[] = {"Gamepad", "Keyboard"};
            if (ImGui::Combo("##map", &which, kMaps, 2)) {
                p.map_keyboard = which == 1;
                cancel_core_capture(p);
            }
        }
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-1.f);
        int dz = p.input.deadzone_pct;
        if (ImGui::SliderInt("##dz", &dz, 0, 50, dz == 0 ? "Off" : "%d%%")) p.input.deadzone_pct = dz;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("Stick travel ignored around the centre, then rescaled so a full "
                              "push is still full. Off sends the stick as the pad reports it; "
                              "most N64 games have a deadzone of their own.");
        ImGui::EndTable();
    }

    const float footer_h = page ? ImGui::GetFrameHeightWithSpacing() + 24.f
                                : ImGui::GetFrameHeightWithSpacing() * 2.f + 14.f;
    const float body_h = std::max(page ? 90.f : 220.f, ImGui::GetContentRegionAvail().y - footer_h);
    ImGui::BeginChild("core_cfg_body", ImVec2(0, body_h), ImGuiChildFlags_None);
    draw_core_pad_map(p, th, p.map_keyboard, boxart);
    ImGui::EndChild();

    // Function: the host's shortcut modifier (the System tab's Hotkeys), not
    // a game button, so it is not on the picture.
    if (!p.map_keyboard) {
        const int ft = static_cast<int>(PadTarget::Function);
        const std::string now = pad_source_short(p.input.maps[static_cast<size_t>(seat)].pad[static_cast<size_t>(ft)]);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.text_muted, "Function (hotkeys)");
        ImGui::SameLine();
        const bool capturing = p.cap_target == ft && p.cap_pad;
        if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, th.accent);
        if (ImGui::Button(((capturing ? std::string("[ ... ]") : now) + "##function").c_str(), ImVec2(110, 0)))
            begin_core_capture(p, ft, true);
        if (capturing) ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("Hold it with another button for a host shortcut (System tab, "
                              "Hotkeys). Pick a button the game does not need; while it is "
                              "held this controller sends the game no buttons.");
        ImGui::SameLine();
    }
    constexpr float kBtnW = 150.f;
    if (ov_on ? retcomm::hub::overlay::action_button("Reset this seat", false, kBtnW)
              : ImGui::Button("Reset this seat", ImVec2(kBtnW, 0))) {
        p.input.maps[static_cast<size_t>(seat)] = default_input_bindings();
        p.status = "Player " + std::to_string(seat + 1) + "'s maps back to the defaults";
    }
    ImGui::SameLine(0, 8);
    if (ov_on ? retcomm::hub::overlay::action_button("Copy to all seats", false, kBtnW)
              : ImGui::Button("Copy to all seats", ImVec2(kBtnW, 0))) {
        for (int i = 0; i < kInputSeats; ++i)
            p.input.maps[static_cast<size_t>(i)] = p.input.maps[static_cast<size_t>(seat)];
        p.status = "Copied player " + std::to_string(seat + 1) + "'s maps to every seat";
    }
    if (!page && !p.status.empty()) ImGui::TextColored(th.text_muted, "%s", p.status.c_str());

    // The capture prompt, over the pad.
    if (p.cap_target >= 0 && !ImGui::IsPopupOpen("Bind###core_bind"))
        ImGui::OpenPopup("Bind###core_bind");
    center_modal_next();
    if (ImGui::BeginPopupModal("Bind###core_bind", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        if (p.cap_target < 0) {
            ImGui::CloseCurrentPopup();
        } else {
            const PadTarget pt = static_cast<PadTarget>(p.cap_target);
            const std::string label = pad_target_label(pt, p.desc);
            if (p.cap_pad) {
                const std::uint64_t left =
                    kCaptureTimeoutNs -
                    std::min(kCaptureTimeoutNs, SDL_GetTicksNS() - p.cap_armed_ns);
                ImGui::Text("Press a gamepad button, or push a stick or trigger, for %s.",
                            label.c_str());
                ImGui::TextColored(th.text_muted, "Cancels by itself in %d s, or with Esc.",
                                   static_cast<int>(left / 1'000'000'000ull) + 1);
                if (left == 0) cancel_core_capture(p);
            } else {
                ImGui::Text("Press a key for %s.", label.c_str());
                ImGui::TextColored(th.text_muted, "Esc cancels.");
            }
            ImGui::Dummy(ImVec2(0, 6));
            if (ImGui::Button("Unbind") && p.cap_target >= 0) {
                InputBindings& m = p.input.maps[static_cast<size_t>(seat)];
                if (p.cap_pad) m.pad[static_cast<size_t>(p.cap_target)] = {};
                else m.key[static_cast<size_t>(p.cap_target)] = SDL_SCANCODE_UNKNOWN;
                cancel_core_capture(p);
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) cancel_core_capture(p);
        }
        ImGui::EndPopup();
    }

    if (page) {
        // Pinned at the bottom: Cancel puts the seat back as it was on entering, Save
        // keeps the edits (they are written with the settings' own Save).
        namespace ov = retcomm::hub::overlay;
        constexpr float kCancelW = 140.f, kSaveW = 180.f;
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - kCancelW - kSaveW - 10.f);
        if (ov::action_button("Cancel", false, kCancelW)) {
            cancel_core_capture(p);
            p.input = p.cfg_backup;
            p.cfg_backup_seat = -1;
            p.configuring = -1;
        }
        ImGui::SameLine(0, 10.f);
        if (ov::action_button("Save", true, kSaveW)) {
            cancel_core_capture(p);
            p.cfg_backup_seat = -1;
            p.configuring = -1;
        }
        if (!p.status.empty()) ImGui::TextColored(th.text_muted, "%s", p.status.c_str());
    }
    ImGui::PopID();
    if (page) ImGui::EndChild();
    else ImGui::EndPopup();
}

// ---- Transfer Pak ------------------------------------------------------------------
//
// A seat's expansion slot can hold a Transfer Pak: a Game Boy cartridge (a
// .gb / .gbc file) and its battery save (.srm) that the N64 game reads
// through it. The pickers list any such file in the library's gb and gbc
// folders (library_root / platform_folders), not the library index: a Game
// Boy game need not be a title the launcher knows.

// The OS file picker's answer for a Transfer Pak button (Direct mode).
struct GbFilePick {
    std::mutex mu;
    bool busy = false, answered = false;
    int seat = 0;
    bool save = false; // the save picker, else the ROM picker
    std::string path, error;
    SDL_DialogFileFilter filters[2]{};
};

void SDLCALL on_gb_file_dialog(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* ref = static_cast<std::shared_ptr<GbFilePick>*>(userdata);
    {
        GbFilePick& p = **ref;
        std::lock_guard<std::mutex> lock(p.mu);
        p.busy = false;
        p.answered = true;
        p.path.clear();
        p.error.clear();
        if (!filelist) p.error = SDL_GetError();
        else if (filelist[0]) p.path = filelist[0];
    }
    delete ref;
}

void begin_gb_file_pick(CoreSettingsPage& p, int seat, bool save) {
    if (!p.gb_pick) p.gb_pick = std::make_shared<GbFilePick>();
    GbFilePick& g = *p.gb_pick;
    {
        std::lock_guard<std::mutex> lock(g.mu);
        if (g.busy) return;
        g.busy = true;
        g.answered = false;
        g.seat = seat;
        g.save = save;
    }
    g.filters[0] = save ? SDL_DialogFileFilter{"Game Boy save", "srm;sav"}
                        : SDL_DialogFileFilter{"Game Boy ROM", "gb;gbc"};
    g.filters[1] = SDL_DialogFileFilter{"All files", "*"};
    // Start where this seat's current file is.
    const retcomm::hub::SeatPak& pak = p.input.paks[static_cast<size_t>(seat)];
    const std::string& cur = save && !pak.gb_save.empty() ? pak.gb_save : pak.gb_rom;
    const std::string start =
        cur.empty() ? std::string()
                    : retro::corelink::path_utf8(retro::corelink::utf8_path(cur).parent_path());
    SDL_ShowOpenFileDialog(on_gb_file_dialog, new std::shared_ptr<GbFilePick>(p.gb_pick),
                           SDL_GL_GetCurrentWindow(), g.filters, 2,
                           start.empty() ? nullptr : start.c_str(), false);
}

// Applies an answered pick to its seat, checking a ROM's header as the list
// picker does.
bool take_gb_file_pick(CoreSettingsPage& p, const fs::path* import_dir = nullptr) {
    if (!p.gb_pick) return false;
    std::string path, error;
    int seat = 0;
    bool save = false;
    {
        std::lock_guard<std::mutex> lock(p.gb_pick->mu);
        if (!p.gb_pick->answered) return false;
        p.gb_pick->answered = false;
        path = p.gb_pick->path;
        error = p.gb_pick->error;
        seat = p.gb_pick->seat;
        save = p.gb_pick->save;
    }
    p.pak_seat = seat;
    if (!error.empty()) {
        p.pak_note = "The file dialog failed: " + error;
        p.pak_note_bad = true;
        return false;
    }
    if (path.empty()) return false; // cancelled
    // Android hands back a content:// URI the runner cannot open: copy the file
    // into the launcher's own folder and use that.
    if (import_dir && path.rfind("content://", 0) == 0) {
        std::string name = retcomm::hub::picked_name(path);
        for (char& c : name)
            if (c == '/' || c == '\\' || c == ':') c = '_';
        if (name.empty()) name = save ? "save.srm" : "rom.gb";
        std::error_code ec;
        fs::create_directories(*import_dir, ec);
        const fs::path dest = *import_dir / retro::corelink::utf8_path(name);
        std::string cerr;
        if (!retcomm::hub::copy_picked(path, dest, &cerr)) {
            p.pak_note = "Could not copy the file: " + cerr;
            p.pak_note_bad = true;
            return false;
        }
        path = retro::corelink::path_utf8(dest);
    }
    retcomm::hub::SeatPak& pak = p.input.paks[static_cast<size_t>(seat)];
    if (save) {
        pak.gb_save = path;
        p.pak_note.clear();
        return true;
    }
    pak.gb_rom = path;
    std::string err;
    if (retcomm::hub::gb_cart_ram_bytes(retro::corelink::utf8_path(path), &err) == 0 && !err.empty()) {
        p.pak_note = err;
        p.pak_note_bad = true;
    } else {
        p.pak_note.clear();
    }
    return true;
}

bool gb_file_pick_busy(const CoreSettingsPage& p) {
    if (!p.gb_pick) return false;
    std::lock_guard<std::mutex> lock(p.gb_pick->mu);
    return p.gb_pick->busy;
}

CoreSettingsPage::GbFiles scan_gb_library(const retcomm::AppConfig& cfg, const fs::path& imported) {
    CoreSettingsPage::GbFiles out;
    std::set<std::string> seen;
    // Files picked with the OS file picker on Android are copied here.
    {
        std::error_code ec;
        if (!imported.empty() && fs::is_directory(imported, ec)) {
            out.folders.push_back(imported);
            seen.insert(imported.lexically_normal().string());
        }
    }
    if (cfg.library_root.empty() && out.folders.empty()) return out;
    for (const char* plat : {"gb", "gbc"}) {
        if (cfg.library_root.empty()) break;
        const auto it = cfg.platform_folders.find(plat);
        const std::vector<std::string> names =
            it == cfg.platform_folders.end() ? std::vector<std::string>{plat} : it->second;
        for (const std::string& n : names) {
            const fs::path d = cfg.library_root / n;
            std::error_code ec;
            if (!fs::is_directory(d, ec) || !seen.insert(d.lexically_normal().string()).second) continue;
            out.folders.push_back(d);
        }
    }
    constexpr std::size_t kMaxFiles = 20000; // a mis-mapped folder must not hang the page
    for (const fs::path& d : out.folders) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(d, fs::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end && out.roms.size() + out.saves.size() < kMaxFiles; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            std::string ext = it->path().extension().string();
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".gb" || ext == ".gbc") out.roms.push_back(it->path());
            else if (ext == ".srm") out.saves.push_back(it->path());
        }
    }
    auto by_name = [](const fs::path& a, const fs::path& b) {
        return a.filename().string() < b.filename().string();
    };
    std::sort(out.roms.begin(), out.roms.end(), by_name);
    std::sort(out.saves.begin(), out.saves.end(), by_name);
    return out;
}

void start_gb_scan(HubModel& hub, CoreSettingsPage& p) {
    p.gb_scanned = true;
    // Replacing a running std::async future would wait for it: let it land.
    if (p.gb_scan.valid()) return;
    p.gb_scan = std::async(std::launch::async, [cfg = hub.cfg, imported = hub.paths.data_dir / "transfer_pak"] {
        return scan_gb_library(cfg, imported);
    });
}

// A list of files to pick one from, filtered as typed. True when one was picked.
bool draw_gb_file_list(CoreSettingsPage& p, const Theme& th, const std::vector<fs::path>& files,
                       const fs::path& library_root, fs::path* picked) {
    hub_input_text_hint("##gbfilter", "Filter", p.gb_filter, sizeof p.gb_filter);
    std::string want = p.gb_filter;
    for (char& c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    bool chose = false;
    ImGui::BeginChild("gbfiles", ImVec2(560.f, 320.f), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
    int shown = 0;
    for (const fs::path& f : files) {
        std::error_code ec;
        const fs::path rel = f.lexically_relative(library_root);
        std::string label = rel.empty() ? f.string() : rel.generic_string();
        std::string low = label;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!want.empty() && low.find(want) == std::string::npos) continue;
        ++shown;
        if (ImGui::Selectable((label + "##" + f.string()).c_str())) {
            *picked = f;
            chose = true;
        }
    }
    if (shown == 0) ImGui::TextColored(th.text_muted, "Nothing matches.");
    ImGui::EndChild();
    return chose;
}

void draw_transfer_pak_section(HubModel& hub, CoreSettingsPage& p, const Theme& th,
                               BoxartCache& boxart, int seat) {
    using retcomm::hub::SeatPak;
    // A native picker's answer goes to the seat it was opened for (pak_seat),
    // shown or not: the player may have switched tabs while it was open.
    take_gb_file_pick(p);
    if (p.input.paks[static_cast<size_t>(seat)].kind != SeatPak::TransferPak) return;
    // Direct mode: no library, so the OS file picker (native) instead of lists.
    const bool native = p.direct;
    if (!native && !p.gb_scanned) start_gb_scan(hub, p);
    if (p.gb_scan.valid() && p.gb_scan.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        p.gb = p.gb_scan.get();
    const bool scanning = !native && p.gb_scan.valid();
    const bool picking = gb_file_pick_busy(p);

    ImGui::TextColored(th.text_muted, "TRANSFER PAK");
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    if (native) {
        ImGui::TextWrapped("Choose the Game Boy ROM (.gb, .gbc) and its save (.srm) with the file "
                           "picker. Create... makes a blank save beside the ROM.");
    } else if (scanning) {
        ImGui::TextWrapped("Looking for Game Boy ROMs and saves in the library...");
    } else if (p.gb.folders.empty()) {
        ImGui::TextWrapped("No gb or gbc folder under the library root (%s). Map one in Library "
                           "Settings; the pickers list the .gb, .gbc and .srm files in them.",
                           hub.cfg.library_root.empty() ? "not set"
                                                        : hub.cfg.library_root.string().c_str());
    } else {
        std::string where;
        for (const fs::path& f : p.gb.folders) where += (where.empty() ? "" : ", ") + f.string();
        ImGui::TextWrapped("%zu Game Boy ROM%s and %zu save%s in %s.", p.gb.roms.size(),
                           p.gb.roms.size() == 1 ? "" : "s", p.gb.saves.size(),
                           p.gb.saves.size() == 1 ? "" : "s", where.c_str());
    }
    ImGui::PopStyleColor();
    if (!native) {
        ImGui::SameLine();
        ImGui::BeginDisabled(scanning);
        if (ImGui::SmallButton("Rescan")) start_gb_scan(hub, p);
        ImGui::EndDisabled();
    }

    constexpr const char* kRomPicker = "Choose a Game Boy ROM";
    constexpr const char* kSavePicker = "Choose a save";
    constexpr const char* kNewSave = "Create New Save";
    // The selected player's pak, in the Gamepads tab's accessory panel.
    static const fs::path pak_art = find_hub_asset_file("controllers", "n64_transfer_pak.png");
    {
        const int s = seat;
        SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
        ImGui::PushID(s);
        ImGui::BeginChild("tpak", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY |
                                                    ImGuiChildFlags_NavFlattened);
        // The pak itself (assets/src/n64_transfer_pak.svg).
        if (const BoxartTexture* tex = pak_art.empty() ? nullptr : boxart.get("pad:n64:tpak", pak_art);
            tex && tex->width > 0) {
            const float w = std::min(ImGui::GetContentRegionAvail().x, 120.f);
            const float h = w * static_cast<float>(tex->height) / static_cast<float>(tex->width);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (ImGui::GetContentRegionAvail().x - w) * 0.5f);
            ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), ImVec2(w, h));
        }
        // A label over its value: the panels are too narrow for both on a line.
        auto row = [&](const char* what, const std::string& path, const char* none) {
            ImGui::TextColored(th.text_muted, "%s", what);
            if (path.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
                ImGui::TextWrapped("%s", none);
                ImGui::PopStyleColor();
            } else {
                ImGui::TextWrapped("%s", retro::corelink::utf8_path(path).filename().string().c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", path.c_str());
            }
        };
        row("Game Boy ROM", pak.gb_rom, "none chosen: the pak is empty");
        ImGui::BeginDisabled(native ? picking : (scanning || p.gb.roms.empty()));
        if (ImGui::Button("Choose ROM\xE2\x80\xA6")) {
            p.pak_seat = s;
            if (native) {
                begin_gb_file_pick(p, s, false);
            } else {
                p.gb_filter[0] = '\0';
                ImGui::OpenPopup(kRomPicker);
            }
        }
        ImGui::EndDisabled();
        if (!pak.gb_rom.empty()) {
            ImGui::SameLine();
            if (ImGui::Button("Clear##rom")) pak.gb_rom.clear();
        }
        ImGui::Dummy(ImVec2(0, 4));
        row("Save", pak.gb_save, "none: the cartridge starts blank");
        ImGui::BeginDisabled(native ? picking : (scanning || p.gb.saves.empty()));
        if (ImGui::Button("Choose save\xE2\x80\xA6")) {
            p.pak_seat = s;
            if (native) {
                begin_gb_file_pick(p, s, true);
            } else {
                p.gb_filter[0] = '\0';
                ImGui::OpenPopup(kSavePicker);
            }
        }
        ImGui::EndDisabled();
        // Create and Clear on their own line: three buttons overflow a slim panel.
        ImGui::BeginDisabled(pak.gb_rom.empty());
        if (ImGui::Button("Create\xE2\x80\xA6")) {
            p.pak_seat = s;
            copy_buf(p.new_save_name, sizeof p.new_save_name,
                     retro::corelink::utf8_path(pak.gb_rom).stem().string());
            p.pak_note.clear();
            ImGui::OpenPopup(kNewSave);
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip(pak.gb_rom.empty()
                                  ? "Choose the Game Boy ROM first: a new save is sized for its cartridge."
                                  : "Create a new, blank save beside the ROM.");
        if (!pak.gb_save.empty()) {
            ImGui::SameLine();
            if (ImGui::Button("Clear##save")) pak.gb_save.clear();
        }
        if (!p.pak_note.empty() && p.pak_seat == s) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.pak_note_bad ? th.warn : th.text_muted);
            ImGui::TextWrapped("%s", p.pak_note.c_str());
            ImGui::PopStyleColor();
        }

        // The pickers, modal over the page.
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal(kRomPicker, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            fs::path picked;
            if (draw_gb_file_list(p, th, p.gb.roms, hub.cfg.library_root, &picked)) {
                SeatPak& target = p.input.paks[static_cast<size_t>(p.pak_seat)];
                target.gb_rom = retro::corelink::path_utf8(picked);
                std::string err;
                if (retcomm::hub::gb_cart_ram_bytes(picked, &err) == 0 && !err.empty()) {
                    p.pak_note = err;
                    p.pak_note_bad = true;
                } else {
                    p.pak_note.clear();
                }
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal(kSavePicker, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            fs::path picked;
            if (draw_gb_file_list(p, th, p.gb.saves, hub.cfg.library_root, &picked)) {
                p.input.paks[static_cast<size_t>(p.pak_seat)].gb_save = retro::corelink::path_utf8(picked);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal(kNewSave, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            SeatPak& target = p.input.paks[static_cast<size_t>(p.pak_seat)];
            const fs::path rom = retro::corelink::utf8_path(target.gb_rom);
            ImGui::TextUnformatted("A blank save for");
            ImGui::TextColored(th.accent, "%s", rom.filename().string().c_str());
            ImGui::TextColored(th.text_muted, "Saved as <name>.srm beside the ROM.");
            ImGui::SetNextItemWidth(420.f);
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            hub_input_text("##savename", p.new_save_name, sizeof p.new_save_name);
            std::string name = p.new_save_name;
            const bool bad_name = name.empty() || name.find_first_of("/\\:*?\"<>|") != std::string::npos;
            if (!p.pak_note.empty() && p.pak_note_bad) ImGui::TextColored(th.warn, "%s", p.pak_note.c_str());
            ImGui::BeginDisabled(bad_name);
            if (accent_button("Create", th, ImVec2(120, 0))) {
                if (name.size() < 4 || name.compare(name.size() - 4, 4, ".srm") != 0) name += ".srm";
                const fs::path dest = rom.parent_path() / retro::corelink::utf8_path(name);
                std::string err;
                if (retcomm::hub::create_gb_save(rom, dest, &err)) {
                    target.gb_save = retro::corelink::path_utf8(dest);
                    p.gb.saves.push_back(dest);
                    p.pak_note = "Created " + dest.string() + ".";
                    p.pak_note_bad = false;
                    hub.append_log("Transfer Pak: created " + dest.string());
                    ImGui::CloseCurrentPopup();
                } else {
                    p.pak_note = err;
                    p.pak_note_bad = true;
                }
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                p.pak_note.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
}

// The VRU Microphone panels, under the seat cards like the Transfer Pak's:
// the recording device, its level, a Test of the recognizer, the recognizer
// and model, and the title's vocabulary. The microphone runs while a panel is
// on screen (meter only); Test puts the recognizer on it for a few seconds.
// What the VRU Microphone needs kept running while a page shows it: the device
// list, the recognizer's files, the microphone, a Test in progress.
struct VruState {
    bool active = false;
    int first = -1, last = -1;
    bool lib_ok = false, model_ok = false;
    std::uint64_t now = 0;
};

VruState vru_update(HubModel& hub, CoreSettingsPage& p, int seat) {
    VruState st;
    using retcomm::hub::SeatPak;
    namespace vru = retcomm::hub::vru;
    CoreSettingsPage::VruPanel& v = p.vru;
    // The selected seat's microphone only.
    if (p.input.paks[static_cast<size_t>(seat)].kind != SeatPak::Vru) {
        stop_vru_panel(p);
        return st;
    }
    st.active = true;
    const std::uint64_t now = SDL_GetTicksNS();
    const fs::path& data = hub.paths.data_dir;
    // The devices, once a second: a USB microphone plugged in shows up.
    if (v.devices.empty() || now - v.devices_at_ns > 1000000000ull) {
        v.devices = vru::recording_devices();
        v.devices_at_ns = now;
    }
    // The recognizer and the model, as they stand on disk.
    vru::VoskLibrary& lib = vru::VoskLibrary::get();
    const bool lib_ok = lib.load(hub.exe_dir, data);
    const bool model_ok = vru::vosk_model_present(data);
    if (v.download_was_running && !v.download.running()) {
        v.download_was_running = false;
        v.download_note = v.download.finished_ok()
                              ? "Model downloaded to " + vru::vosk_model_dir(data).string() + "."
                              : "Download failed: " + v.download.error();
        hub.append_log("VRU: " + v.download_note);
    }
    // The vocabulary, once per page opening.
    if (!v.vocabulary_checked) {
        v.vocabulary_checked = true;
        v.vocabulary = vru::Vocabulary{};
        if (p.title_dir.empty()) {
            v.vocabulary_note = "checked when a title is played (none is open here)";
        } else {
            const fs::path path = vru::vocabulary_path(p.title_dir);
            std::string err;
            if (vru::load_vocabulary(path, v.vocabulary, &err))
                v.vocabulary_note = std::to_string(v.vocabulary.entries.size()) + " entries, " +
                                    std::to_string(v.vocabulary.all_names().size()) +
                                    " phrases, from " + path.string();
            else
                v.vocabulary_note = err + " at " + path.string();
        }
    }
    // One VRU seat drives the one microphone: the first seat set to it.
    int first = -1;
    for (int s = 0; s < retcomm::hub::kInputSeats && first < 0; ++s)
        if (p.input.paks[static_cast<size_t>(s)].kind == SeatPak::Vru) first = s;
    const std::string& device = p.input.paks[static_cast<size_t>(first)].vru_device;
    if (v.mic_started && v.mic_device == device && !v.mic.running()) {
        // The worker ended on its own (the device would not open, or went
        // away): its last word is the reason; another try in a moment.
        v.mic_error = v.mic.recognizer_status();
        v.mic_started = false;
        v.mic_retry_ns = now + 2000000000ull;
    }
    if (!v.mic_started && (v.mic_device != device || now >= v.mic_retry_ns)) {
        vru::Microphone::Config c;
        c.device = device;
        c.model_dir = vru::vosk_model_dir(data);
        c.exe_dir = hub.exe_dir;
        c.data_dir = data;
        v.mic_started = v.mic.start(c, &v.mic_error);
        v.mic_device = device;
        v.mic_retry_ns = now + 2000000000ull;
        v.test_until_ns = 0;
    }
    // A Test ends: the recognizer comes off (meter only).
    if (v.test_until_ns && now >= v.test_until_ns) {
        v.test_until_ns = 0;
        v.mic.set_grammar({}, false);
    }
    if (v.test_until_ns) {
        for (const vru::SpeechEvent& e : v.mic.take_events()) {
            if (e.kind == vru::SpeechEvent::Final)
                v.test_text = e.text.empty() ? "nothing recognized" : "heard: " + e.text;
        }
        const std::string partial = v.mic.partial();
        if (!partial.empty() && v.test_text.rfind("heard: ", 0) != 0) v.test_text = partial + "\xE2\x80\xA6";
    }

    st.first = first;
    st.lib_ok = lib_ok;
    st.model_ok = model_ok;
    st.now = now;
    return st;
}

void draw_vru_section(HubModel& hub, CoreSettingsPage& p, const Theme& th, int seat) {
    using retcomm::hub::SeatPak;
    namespace vru = retcomm::hub::vru;
    const VruState vst = vru_update(hub, p, seat);
    if (!vst.active) return;
    CoreSettingsPage::VruPanel& v = p.vru;
    const std::uint64_t now = vst.now;
    const fs::path& data = hub.paths.data_dir;
    vru::VoskLibrary& lib = vru::VoskLibrary::get();
    const bool lib_ok = vst.lib_ok, model_ok = vst.model_ok;
    const int first = vst.first;
    ImGui::TextColored(th.text_muted, "VRU MICROPHONE");
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped("The port is the voice unit: it reads no controller. In the game, hold Z on "
                       "controller 1 and speak; the recognizer hears the phrases the game is "
                       "listening for and answers through the VRU. Recognition is Vosk, on this "
                       "machine; the English model is downloaded once.");
    ImGui::PopStyleColor();

    {
        const int s = seat;
        SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
        ImGui::PushID(s);
        ImGui::BeginChild("vru", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY |
                                                   ImGuiChildFlags_NavFlattened);
        ImGui::TextColored(th.text_muted, "Microphone");
        ImGui::SetNextItemWidth(-1.f);
        {
            std::string preview = pak.vru_device.empty() ? "System default" : pak.vru_device;
            bool listed = pak.vru_device.empty();
            for (const vru::RecordingDevice& d : v.devices) listed = listed || d.name == pak.vru_device;
            if (!listed) preview += " (not connected)";
            if (ImGui::BeginCombo("##vrudev", preview.c_str())) {
                if (ImGui::Selectable("System default", pak.vru_device.empty())) pak.vru_device.clear();
                for (size_t i = 0; i < v.devices.size(); ++i) {
                    const std::string item = v.devices[i].name + "##dev" + std::to_string(i);
                    if (ImGui::Selectable(item.c_str(), pak.vru_device == v.devices[i].name))
                        pak.vru_device = v.devices[i].name;
                }
                if (v.devices.empty()) ImGui::TextColored(th.text_muted, "No recording device found.");
                ImGui::EndCombo();
            }
        }
        if (s != first) {
            ImGui::TextColored(th.text_muted, "One microphone serves every VRU seat; player %d's is the "
                                              "one that runs.", first + 1);
        }
        // The level, live.
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::TextColored(th.text_muted, "Level");
        {
            const int level = v.mic_started ? v.mic.level() : 0;
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, level >= 12 ? th.good : th.accent_dim);
            ImGui::ProgressBar(static_cast<float>(level) / 100.f, ImVec2(-1.f, 10.f), "");
            ImGui::PopStyleColor();
            if (!v.mic_started && !v.mic_error.empty()) ImGui::TextColored(th.warn, "%s", v.mic_error.c_str());
            else if (v.mic_started && v.mic.device_fell_back())
                ImGui::TextColored(th.warn, "Not connected: the system default is used.");
        }
        ImGui::Dummy(ImVec2(0, 4));
        // Test: the recognizer on the microphone for a few seconds.
        const bool can_test = v.mic_started && lib_ok && model_ok && s == first;
        ImGui::BeginDisabled(!can_test || v.test_until_ns != 0);
        if (ImGui::Button(v.test_until_ns ? "Listening\xE2\x80\xA6" : "Test", ImVec2(110.f, 0))) {
            v.test_until_ns = now + 6ull * 1000000000ull;
            v.test_text.clear();
            if (v.vocabulary.loaded()) v.mic.set_grammar(v.vocabulary.all_names(), false);
            else v.mic.set_grammar({}, true);
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip(!v.mic_started ? "The microphone is not open."
                              : !lib_ok      ? "libvosk is not loaded."
                              : !model_ok    ? "Download the model first."
                              : s != first   ? "Test runs on player %zu's panel."
                              : v.vocabulary.loaded()
                                  ? "Say one of the title's %zu phrases; the recognizer shows what it heard."
                                  : "No vocabulary: say anything in English; the recognizer shows what it heard.",
                              s != first ? static_cast<size_t>(first + 1) : v.vocabulary.all_names().size());
        if (s == first && v.test_until_ns) {
            ImGui::SameLine();
            const std::string st = v.mic.recognizer_status();
            ImGui::TextColored(st == "ready" ? th.text_muted : th.warn, "%s",
                               st == "ready" ? "speak now" : st.c_str());
        }
        if (s == first && !v.test_text.empty()) ImGui::TextWrapped("%s", v.test_text.c_str());
        ImGui::Dummy(ImVec2(0, 4));
        // The recognizer, and its model.
        ImGui::TextColored(th.text_muted, "Recognizer");
        if (!lib_ok) {
            ImGui::PushStyleColor(ImGuiCol_Text, th.warn);
            ImGui::TextWrapped("%s", lib.error().c_str());
            ImGui::PopStyleColor();
        } else if (!model_ok) {
            ImGui::TextWrapped("libvosk %s; model %s not downloaded.",
                               retro::corelink::utf8_path(lib.path()).filename().string().c_str(),
                               vru::kVoskModelName);
        } else {
            ImGui::TextWrapped("ready: libvosk %s, model %s.",
                               retro::corelink::utf8_path(lib.path()).filename().string().c_str(),
                               vru::kVoskModelName);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && lib_ok)
            ImGui::SetTooltip("%s\n%s", lib.path().c_str(), vru::vosk_model_dir(data).string().c_str());
        if (!model_ok && s == first) {
            if (v.download.running()) {
                const std::uint64_t got = v.download.downloaded(), total = v.download.total();
                char buf[64];
                if (v.download.unpacking()) std::snprintf(buf, sizeof buf, "unpacking\xE2\x80\xA6");
                else if (total) std::snprintf(buf, sizeof buf, "%.1f / %.1f MB", got / 1048576.0, total / 1048576.0);
                else std::snprintf(buf, sizeof buf, "%.1f MB", got / 1048576.0);
                ImGui::ProgressBar(total ? static_cast<float>(got) / static_cast<float>(total) : 0.f,
                                   ImVec2(-1.f, 0.f), buf);
            } else if (accent_button("Download model", th, ImVec2(160.f, 0))) {
                std::string err;
                if (v.download.start(data, &err)) {
                    v.download_was_running = true;
                    v.download_note.clear();
                    hub.append_log(std::string("VRU: downloading ") + vru::kVoskModelUrl);
                } else {
                    v.download_note = err;
                }
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                ImGui::SetTooltip("%s (about 40 MB, Apache-2.0) into %s", vru::kVoskModelUrl,
                                  vru::vosk_models_dir(data).string().c_str());
        }
        if (!v.download_note.empty() && s == first) {
            ImGui::PushStyleColor(ImGuiCol_Text, v.download.finished_ok() ? th.text_muted : th.warn);
            ImGui::TextWrapped("%s", v.download_note.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::TextColored(th.text_muted, "Vocabulary");
        ImGui::PushStyleColor(ImGuiCol_Text, v.vocabulary.loaded() ? th.text : th.warn);
        ImGui::TextWrapped("%s%s", v.vocabulary.loaded() ? "" : "not found: ", v.vocabulary_note.c_str());
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("The title's phoneme-to-text table, generated locally from its ROM "
                              "(vru_vocabulary.json beside game.toml, or game.toml's [vru] vocabulary). "
                              "Without it the game's words cannot be named, so nothing is recognized.");
        ImGui::EndChild();
        ImGui::PopID();
    }
}

void draw_core_gamepads_tab(HubModel& hub, CoreSettingsPage& p, const Theme& th, float panel_h,
                            BoxartCache& boxart) {
    using namespace retcomm::hub;
    // The tabs stay put; each panel below scrolls on its own, so a short
    // screen (a phone in landscape) keeps the player row and both panels in
    // view instead of scrolling them all away together.
    ImGui::BeginChild("core_gamepads", ImVec2(0, panel_h), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped("The console's four controller ports. Pick a player (L1 / R1 on a gamepad).");
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Each player's controller is on the left (Configure opens its maps) and what "
                          "is plugged into it on the right. Auto seats take the gamepads that are not "
                          "claimed, in the order they connected; with none, port 1 is the keyboard.");
    ImGui::Dummy(ImVec2(0, 4));

    const std::vector<ConnectedPad> pads = connected_pads();
    std::vector<std::string> guids;
    for (const auto& c : pads) guids.push_back(c.guid);
    const auto plan = plan_seats(p.input, guids);

    // The player tabs, one row: the selected one in the accent colour, each
    // with its device's dot. L1 / R1 step through them while nothing modal is
    // open (the controller page and the pickers have the pads then).
    const float gap = th.spacing_md;
    int& sel = p.seat_tab;
    sel = std::clamp(sel, 0, kInputSeats - 1);
    if (p.configuring < 0 && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) sel = (sel + kInputSeats - 1) % kInputSeats;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) sel = (sel + 1) % kInputSeats;
    }
    {
        const float tabw = (ImGui::GetContentRegionAvail().x - gap * (kInputSeats - 1)) / kInputSeats;
        constexpr float tabh = 36.f;
        for (int t = 0; t < kInputSeats; ++t) {
            if (t) ImGui::SameLine(0, gap);
            ImGui::PushID(t);
            const std::string label = "Player " + std::to_string(t + 1);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const bool pressed = t == sel ? accent_button(label.c_str(), th, ImVec2(tabw, tabh))
                                          : ImGui::Button(label.c_str(), ImVec2(tabw, tabh));
            if (pressed && t != sel) {
                sel = t;
                p.configuring = -1;
                cancel_core_capture(p);
            }
            const SeatPlan& tp = plan[static_cast<size_t>(t)];
            const bool on = tp.connected() || tp.vru;
            constexpr float r = 4.f;
            ImGui::GetWindowDrawList()->AddCircleFilled(
                ImVec2(at.x + 12.f, at.y + tabh * 0.5f), r,
                ImGui::ColorConvertFloat4ToU32(on ? th.good : th.text_muted));
            ImGui::PopID();
        }
    }
    ImGui::Dummy(ImVec2(0, th.spacing_sm));

    // The selected player: the controller on the left, its accessory on the right.
    const int s = sel;
    const float colw = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
    const float colh = std::max(80.f, ImGui::GetContentRegionAvail().y);
    ImGui::PushID(s);
    ImGui::BeginChild("seatcard", ImVec2(colw, colh), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "CONTROLLER");
    ImGui::Dummy(ImVec2(0, 4));
    // The controller this port takes (assets/src/n64_controller.svg).
    if (p.platform == "n64") {
        static const fs::path art = find_hub_asset_file("controllers", "n64_controller.png");
        if (const BoxartTexture* tex = art.empty() ? nullptr : boxart.get("pad:n64:card", art);
            tex && tex->width > 0) {
            // As large as fits with the device and Configure still in view
            // below it (about 130 px), so a short panel shows the controls.
            const float aspect = static_cast<float>(tex->height) / static_cast<float>(tex->width);
            const float maxh = std::max(60.f, ImGui::GetContentRegionAvail().y - 130.f);
            const float w = std::min({ImGui::GetContentRegionAvail().x, 320.f, maxh / aspect});
            const float h = w * aspect;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (ImGui::GetContentRegionAvail().x - w) * 0.5f);
            ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), ImVec2(w, h));
            ImGui::Dummy(ImVec2(0, 2));
        }
    }
    const bool vru_seat = p.input.paks[static_cast<size_t>(s)].kind == SeatPak::Vru;
    ImGui::SetNextItemWidth(-1.f);
    if (vru_seat) {
        // The port is the voice unit's: no controller reads here, as on
        // the console (the pad, if any, goes to the next Auto seat).
        ImGui::BeginDisabled();
        if (ImGui::BeginCombo("##src", "VRU Microphone (no controller)")) ImGui::EndCombo();
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("This port holds the VRU Microphone, so it reads no controller. "
                              "Set Pak to None to give it a controller again.");
    } else {
        draw_core_seat_source_combo(p, s, pads);
    }
    ImGui::Dummy(ImVec2(0, 4));
    {
        const float cw = ImGui::GetContentRegionAvail().x;
        const float half = (cw - th.spacing_sm) * 0.5f;
        constexpr float btnh = 32.f;
        ImGui::BeginDisabled(vru_seat);
        if (ImGui::Button("Configure", ImVec2(half, btnh))) {
            cancel_core_capture(p);
            p.status.clear();
            p.configuring = s;
            p.map_keyboard = p.input.seats[static_cast<size_t>(s)].source == SeatAssign::Keyboard ||
                             (plan[static_cast<size_t>(s)].keyboard);
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0, th.spacing_sm);
        const SeatPlan& sp = plan[static_cast<size_t>(s)];
        std::string st = "no device";
        if (sp.vru) st = "voice unit";
        else if (sp.pad >= 0) st = pads[static_cast<size_t>(sp.pad)].name;
        else if (sp.keyboard) st = "keyboard";
        const bool on = sp.connected() || sp.vru;
        const float sw = 18.f + ImGui::CalcTextSize(st.c_str()).x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (half - sw) * 0.5f));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (btnh - ImGui::GetTextLineHeight()) * 0.5f);
        const ImVec2 c = ImGui::GetCursorScreenPos();
        constexpr float r = 4.f;
        ImGui::GetWindowDrawList()->AddCircleFilled(
            ImVec2(c.x + r, c.y + ImGui::GetTextLineHeight() * 0.5f), r,
            ImGui::ColorConvertFloat4ToU32(on ? th.good : th.text_muted));
        ImGui::Dummy(ImVec2(r * 2.f + 6.f, 0));
        ImGui::SameLine(0, 0);
        ImGui::PushClipRect(ImGui::GetCursorScreenPos(),
                            ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x,
                                   ImGui::GetCursorScreenPos().y + btnh),
                            true);
        ImGui::TextColored(on ? th.good : th.text_muted, "%s", st.c_str());
        ImGui::PopClipRect();
    }
    ImGui::EndChild();

    ImGui::SameLine(0, gap);
    ImGui::BeginChild("accessory", ImVec2(0, colh), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened,
                      page_wheel_flags(hub));
    ImGui::TextColored(th.text_muted, "ACCESSORY");
    ImGui::Dummy(ImVec2(0, 4));
    if (p.platform == "n64") {
        // The controller's expansion slot.
        SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
        ImGui::SetNextItemWidth(-1.f);
        const char* now = pak.kind == SeatPak::TransferPak ? "Transfer Pak"
                          : pak.kind == SeatPak::Vru       ? "VRU Microphone"
                                                           : "None";
        // The VRU is offered only when the described core declares the
        // n64.vru accessory for this seat (an older core: the entry stays,
        // disabled, and says why), the way Transfer Pak support is read
        // from what the title declares.
        const CoreAccessoryDecl* vru_decl = p.desc.ok ? p.desc.accessory(kVruAccessoryId) : nullptr;
        const bool vru_here = vru_decl && (vru_decl->seat_mask & (1u << s));
        if (ImGui::BeginCombo("##pak", (std::string("Pak: ") + now).c_str())) {
            if (ImGui::Selectable("None", pak.kind == SeatPak::None)) pak.kind = SeatPak::None;
            if (ImGui::Selectable("Transfer Pak", pak.kind == SeatPak::TransferPak))
                pak.kind = SeatPak::TransferPak;
            ImGui::BeginDisabled(!vru_here && pak.kind != SeatPak::Vru);
            if (ImGui::Selectable("VRU Microphone", pak.kind == SeatPak::Vru)) pak.kind = SeatPak::Vru;
            ImGui::EndDisabled();
            if (!vru_here && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip(
                    !p.desc_ready ? "Waiting for the core to describe itself."
                    : !p.desc.ok  ? "No core description: the VRU is offered once a core "
                                    "that declares it has described itself."
                    : !vru_decl   ? "%s %s does not declare the VRU Microphone (n64.vru). "
                                    "A newer core is needed."
                                  : "%s %s does not take the VRU on this port.",
                    p.desc.core_id.c_str(), p.desc.core_version.c_str());
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("What is plugged into this controller: a Transfer Pak, or the "
                              "VRU Microphone (the port becomes the voice unit; Hey You, "
                              "Pikachu! has it on port 4). The Controller Pak and Rumble Pak "
                              "are not implemented yet.");
        ImGui::Dummy(ImVec2(0, th.spacing_sm));
        if (pak.kind == SeatPak::None) {
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            ImGui::TextWrapped("Nothing is plugged into player %d's controller.", s + 1);
            ImGui::PopStyleColor();
        }
        draw_transfer_pak_section(hub, p, th, boxart, s);
        draw_vru_section(hub, p, th, s);
    } else {
        stop_vru_panel(p);
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped("This console's controllers take no accessories here.");
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopID();

    ImGui::EndChild();
    draw_core_configure_modal(p, th, boxart);
}

// ---- The overlay's System and Gamepads pages ---------------------------------------
// The same settings as the desktop tabs above, as finger-sized rows: a list of
// sections, each opening a page of rows (a choice opens a picker, a flag is a
// switch, a number steps, a text opens an editor).

// A text value edited in a modal (the on-screen keyboard raises with the field).
// Returns 1 on OK, 2 on Clear, 0 otherwise.
int overlay_text_editor(const char* id, const char* title, std::string& value, const char* hint) {
    static char buf[512];
    if (ImGui::IsPopupOpen(id) == false) return 0;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->Size.y * 0.3f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowSize(ImVec2(std::min(620.f, vp->Size.x * 0.92f), 0.f));
    int result = 0;
    if (ImGui::BeginPopupModal(id, nullptr,
                               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        if (ImGui::IsWindowAppearing()) copy_buf(buf, sizeof buf, value);
        ImGui::TextUnformatted(title);
        ImGui::SetNextItemWidth(-1.f);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool enter = ImGui::InputTextWithHint("##text", hint, buf, sizeof buf,
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::Dummy(ImVec2(0, 6));
        if (retcomm::hub::overlay::action_button("OK", true, 120.f) || enter) {
            value = buf;
            result = 1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (retcomm::hub::overlay::action_button("Clear", false, 120.f)) {
            result = 2;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (retcomm::hub::overlay::action_button("Cancel", false, 120.f) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    return result;
}

void overlay_option_row(CoreSettingsPage& p, const retcomm::hub::CoreOptionDecl& o,
                        const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    std::map<std::string, std::string>& layer = p.title_scope ? p.title_opts : p.plat_opts;
    const auto own = layer.find(o.key);
    const bool set = own != layer.end();
    std::string inherited = core_settings_default(p, o);
    if (p.title_scope)
        if (const auto it = p.plat_opts.find(o.key); it != p.plat_opts.end()) inherited = it->second;
    const std::string cur = set ? own->second : inherited;
    const std::string label = o.label.empty() ? o.key : o.label;
    const char* inherit_word = p.title_scope ? "All titles" : "Default";
    const char* desc = o.description.empty() ? nullptr : o.description.c_str();

    ImGui::PushID(o.key.c_str());
    std::string t, f;
    if (o.type == "enum" && !o.values.empty()) {
        const std::string& display = core_option_value_label(o, cur);
        const std::string shown =
            !p.title_scope ? (set ? display : std::string(inherit_word) + ": " + display)
                           : (cur == kTitleDeclaredValue ? std::string("Default") : display);
        if (ov::setting_row(m, "row", label.c_str(), shown, desc, true, p.title_scope && set))
            ov::open_picker("##pick");
        std::vector<ov::PickerChoice> choices;
        std::vector<std::string> vals; // "" = inherit
        int current = -1;
        if (!p.title_scope) {
            choices.push_back({std::string(inherit_word) + " (" + core_option_value_label(o, inherited) + ")", ""});
            vals.push_back("");
            if (!set) current = 0;
        }
        for (const std::string& v : o.values) {
            if (p.title_scope && v == kTitleDeclaredValue) continue;
            if ((set || p.title_scope) && v == cur) current = static_cast<int>(choices.size());
            choices.push_back({core_option_value_label(o, v), ""});
            vals.push_back(v);
        }
        const int pick = ov::picker(m, "##pick", label.c_str(), choices, current);
        if (pick >= 0) {
            if (vals[static_cast<size_t>(pick)].empty()) layer.erase(o.key);
            else layer[o.key] = vals[static_cast<size_t>(pick)];
        }
    } else if (o.type == "bool" && bool_spelling(o, t, f)) {
        bool on = cur == t;
        if (ov::toggle_row(m, "row", label.c_str(), &on, desc, p.title_scope && set))
            layer[o.key] = on ? t : f;
    } else if (o.type == "int") {
        long long v0 = 0;
        try { v0 = std::stoll(cur); } catch (...) { v0 = o.int_min; }
        const bool ranged = o.int_min < o.int_max;
        const long long lo = ranged ? o.int_min : -1000000, hi = ranged ? o.int_max : 1000000;
        const long long span = hi - lo;
        const int step = span > 5000 ? 100 : span > 500 ? 10 : 1;
        int v = static_cast<int>(std::clamp(v0, lo, hi));
        if (ov::stepper_row(m, "row", label.c_str(), &v, static_cast<int>(lo), static_cast<int>(hi),
                            step, "", desc, p.title_scope && set))
            layer[o.key] = std::to_string(v);
    } else {
        const std::string hint = inherited.empty() ? std::string("unset") : inherited;
        if (ov::setting_row(m, "row", label.c_str(), set ? cur : hint, desc, true, p.title_scope && set))
            ImGui::OpenPopup("##edit");
        std::string v = set ? cur : std::string();
        const int r = overlay_text_editor("##edit", label.c_str(), v, hint.c_str());
        if (r == 1 && !v.empty()) layer[o.key] = v;
        else if (r != 0) layer.erase(o.key);
    }
    ImGui::PopID();
}

// ---- The overlay's core page ---------------------------------------------------------
//
// Cores tab > one core > a short list of sections (docs/OVERLAY_UI.md). A section
// is a page of finger-sized rows with a rail of its siblings beside it; the row
// in focus explains itself in a strip underneath, and Reset / Cancel / Save
// appear at the bottom once something is edited. Controls is the one section that
// is not rows: a column of players and the selected player's controller.

// ImGui's directional nav only reaches a candidate lying in the pressed direction,
// so from a rail item low on the page it cannot reach rows near the top of the
// column beside it (and back). The panels hand the ring to each other themselves,
// the way the mods page does.
struct CoreNavHandoff {
    bool to_content = false; // rail -> the page beside it
    bool to_rail = false;    // the page -> the rail (the open section's button)
    bool to_pane = false;    // Controls: players -> the selected player's rows
    bool to_ports = false;   // Controls: the rows -> the selected player
};
CoreNavHandoff g_core_nav;

std::string accessory_name(const retcomm::hub::SeatPak& pak);
void accessory_kind_row(CoreSettingsPage& p, int s, const retcomm::hub::overlay::Metrics& m);

std::string title_case(std::string g) {
    for (size_t i = 0; i < g.size(); ++i)
        g[i] = static_cast<char>(i == 0 ? std::toupper(static_cast<unsigned char>(g[i]))
                                        : std::tolower(static_cast<unsigned char>(g[i])));
    return g;
}

bool option_in_section(const retcomm::hub::CoreOptionDecl& o, const std::string& section) {
    if (o.developer) return section == "Developer";
    return title_case(option_group(o.key)) == section;
}

// What an option holds now, for a section's summary line.
std::string option_summary_text(const CoreSettingsPage& p, const retcomm::hub::CoreOptionDecl& o) {
    const std::map<std::string, std::string>& layer = p.title_scope ? p.title_opts : p.plat_opts;
    const auto own = layer.find(o.key);
    std::string cur = core_settings_default(p, o);
    if (p.title_scope)
        if (const auto it = p.plat_opts.find(o.key); it != p.plat_opts.end()) cur = it->second;
    if (own != layer.end()) cur = own->second;
    std::string t, f;
    if (o.type == "bool" && bool_spelling(o, t, f))
        return (o.label.empty() ? o.key : o.label) + (cur == t ? " on" : " off");
    return cur.empty() ? std::string("default") : core_option_value_label(o, cur);
}

struct CoreSection {
    std::string name;
    std::string summary;
    int overrides = 0;
};

std::vector<CoreSection> core_sections(const CoreSettingsPage& p, bool show_developer) {
    using retcomm::hub::SeatAssign;
    std::vector<CoreSection> out;
    out.push_back({"Video", "", 0});
    if (p.desc_ready && p.desc.ok)
        for (const auto& o : p.desc.options) {
            if (o.developer) continue;
            const std::string g = title_case(option_group(o.key));
            if (std::none_of(out.begin(), out.end(), [&](const CoreSection& c) { return c.name == g; }))
                out.push_back({g, "", 0});
        }
    out.push_back({"Controls", "", 0});
    if (p.platform == "n64") out.push_back({"Accessories", "", 0});
    if (show_developer) out.push_back({"Developer", "", 0});
    out.push_back({"About", "", 0});

    for (CoreSection& c : out) {
        std::vector<std::string> parts;
        if (c.name == "Video") {
            using retcomm::hub::OutputFilter;
            const auto cur = retcomm::hub::resolve_picture_style(
                p.disp_plat, p.title_scope ? p.disp_title : std::map<std::string, std::string>{});
            parts.push_back(retcomm::hub::output_filter_label(cur.filter));
            if (p.title_scope) c.overrides += static_cast<int>(p.disp_title.size());
        }
        if (c.name == "Controls") {
            int players = 0;
            for (const auto& s : p.input.seats) players += s.source == SeatAssign::None ? 0 : 1;
            parts.push_back(std::to_string(players) + (players == 1 ? " player" : " players"));
            const SeatAssign& s0 = p.input.seats[0];
            parts.push_back(s0.source == SeatAssign::Keyboard ? "Keyboard"
                            : s0.source == SeatAssign::Gamepad ? (s0.name.empty() ? "Gamepad" : s0.name)
                                                               : "Auto");
        } else if (c.name == "Accessories") {
            for (int i = 0; i < retcomm::hub::kInputSeats; ++i) {
                const auto& pak = p.input.paks[static_cast<size_t>(i)];
                if (pak.kind == retcomm::hub::SeatPak::None) continue;
                parts.push_back("Player " + std::to_string(i + 1) + ": " + accessory_name(pak));
            }
            if (parts.empty()) parts.push_back("none attached");
        } else if (c.name == "About") {
            parts.push_back(p.desc.ok ? p.desc.core_id + " " + p.desc.core_version : std::string("not described yet"));
        } else if (p.desc.ok) {
            size_t shown = 0, count = 0;
            for (const auto& o : p.desc.options) {
                if (!option_in_section(o, c.name == "Video" ? std::string("Video") : c.name)) continue;
                ++count;
                if (p.title_scope && p.title_opts.count(o.key)) ++c.overrides;
                if (shown < 3) {
                    parts.push_back(option_summary_text(p, o));
                    ++shown;
                }
            }
            if (c.name == "Developer") {
                parts.clear();
                parts.push_back(std::to_string(count) + " developer options");
            }
        }
        for (size_t i = 0; i < parts.size(); ++i) c.summary += (i ? "  \xC2\xB7  " : "") + parts[i];
        if (c.overrides) c.summary += "  \xC2\xB7  " + std::to_string(c.overrides) + " override" + (c.overrides == 1 ? "" : "s");
    }
    return out;
}

// One game's layer, or every game's. Only while nothing is edited: switching
// would lose the edits.
void core_set_scope(HubModel& hub, CoreSettingsPage& p, const std::string& key, const std::string& name) {
    const fs::path& data = hub.paths.data_dir;
    p.title_key = key;
    p.title_name = name;
    p.title_scope = !key.empty();
    p.title_opts = p.title_saved =
        key.empty() ? std::map<std::string, std::string>{} : retcomm::hub::load_core_options(data, p.platform, key);
    p.disp_title = p.disp_title_saved =
        key.empty() ? std::map<std::string, std::string>{} : retcomm::hub::load_display_settings(data, p.platform, key);
}

void revert_core_edits(CoreSettingsPage& p) {
    p.input = p.input_saved;
    p.plat_opts = p.plat_saved;
    p.title_opts = p.title_saved;
    p.prefs = p.prefs_saved;
    p.disp_plat = p.disp_plat_saved;
    p.disp_title = p.disp_title_saved;
}

void reset_core_section(CoreSettingsPage& p) {
    if (p.global_only) {
        if (p.section == "Hotkeys") p.prefs.hotkeys = retcomm::hub::default_host_hotkeys();
        else {
            p.prefs.show_fps = false;
            p.prefs.volume = 100;
            p.prefs.turbo_sound = true;
        }
        return;
    }
    if (p.section == "Accessories") {
        p.input.paks = {};
        return;
    }
    if (p.section == "Controls") {
        const auto seats = p.input.seats;
        p.input = retcomm::hub::PlatformInput{};
        p.input.seats = seats;
        return;
    }
    std::map<std::string, std::string>& layer = p.title_scope ? p.title_opts : p.plat_opts;
    if (p.section == "Video") (p.title_scope ? p.disp_title : p.disp_plat).clear();
    for (auto it = layer.begin(); it != layer.end();) {
        const auto decl = std::find_if(p.desc.options.begin(), p.desc.options.end(),
                                       [&](const retcomm::hub::CoreOptionDecl& o) { return o.key == it->first; });
        if (decl != p.desc.options.end() && option_in_section(*decl, p.section)) it = layer.erase(it);
        else ++it;
    }
}

// A small heading over a group of rows.
void overlay_group_label(const char* text) {
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.60f, 0.64f, 0.74f, 1.f));
    ImGui::SetWindowFontScale(0.82f);
    std::string up = text;
    for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    ImGui::TextUnformatted(up.c_str());
    ImGui::SetWindowFontScale(1.f);
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 2));
}

// The hub's picture rows (display.ini): how the picture is scaled to the window.
void overlay_picture_rows(CoreSettingsPage& p, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    using retcomm::hub::OutputFilter;
    std::map<std::string, std::string>& layer = p.title_scope ? p.disp_title : p.disp_plat;
    const auto inherited = retcomm::hub::resolve_picture_style(
        p.title_scope ? p.disp_plat : std::map<std::string, std::string>{}, {});
    const auto cur = retcomm::hub::resolve_picture_style(
        p.disp_plat, p.title_scope ? p.disp_title : std::map<std::string, std::string>{});
    const char* inherit_word = p.title_scope ? "All games" : "Default";
    const bool set = layer.count(retcomm::hub::kDisplayOutputFilter) != 0;
    const std::string shown =
        !p.title_scope && !set
            ? std::string(inherit_word) + ": " + retcomm::hub::output_filter_label(inherited.filter)
            : std::string(retcomm::hub::output_filter_label(cur.filter));
    if (ov::setting_row(m, "filter", "Output filter", shown,
                        "How the picture is scaled to the window. The launcher's, not the core's: it changes "
                        "nothing the game computes, and applies the next time a game starts.",
                        true, p.title_scope && set))
        ov::open_picker("##filter");
    std::vector<ov::PickerChoice> choices;
    int current = -1, base = 0;
    if (!p.title_scope) {
        choices.push_back({std::string(inherit_word) + " (" + retcomm::hub::output_filter_label(inherited.filter) + ")", ""});
        base = 1;
        if (!set) current = 0;
    }
    for (int i = 0; i < retcomm::hub::kOutputFilterCount; ++i) {
        choices.push_back({retcomm::hub::output_filter_label(static_cast<OutputFilter>(i)), ""});
        if ((set || p.title_scope) && static_cast<OutputFilter>(i) == cur.filter) current = base + i;
    }
    const int pick = ov::picker(m, "##filter", "Output filter", choices, current);
    if (pick >= 0) {
        if (!p.title_scope && pick == 0) layer.erase(retcomm::hub::kDisplayOutputFilter);
        else
            layer[retcomm::hub::kDisplayOutputFilter] =
                retcomm::hub::output_filter_key(static_cast<OutputFilter>(pick - base));
    }
    bool integer = cur.integer_scale;
    const bool int_set = layer.count(retcomm::hub::kDisplayIntegerScale) != 0;
    if (ov::toggle_row(m, "integer", "Integer scale", &integer,
                       "Only whole multiples of the picture's height, with black borders around it. A "
                       "picture taller than the window is fitted as usual.",
                       p.title_scope && int_set))
        layer[retcomm::hub::kDisplayIntegerScale] = integer ? "1" : "0";
}

// Not declared by this core: values stored for keys it no longer has. The runner
// refuses an --opt it does not know, so they are shown to be removed.
void overlay_stale_rows(CoreSettingsPage& p, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    std::map<std::string, std::string>& layer = p.title_scope ? p.title_opts : p.plat_opts;
    std::vector<std::string> stale;
    if (p.desc.ok)
        for (const auto& [k, v] : layer)
            if (std::none_of(p.desc.options.begin(), p.desc.options.end(),
                             [&](const retcomm::hub::CoreOptionDecl& o) { return o.key == k; }))
                stale.push_back(k);
    if (stale.empty()) return;
    overlay_group_label("Not declared by this core");
    for (const std::string& k : stale)
        if (ov::setting_row(m, k.c_str(), k.c_str(), layer[k], "Tap to remove this stored value.")) layer.erase(k);
}

// The hotkeys: the same for every core, so they live under the launcher's own Settings.
// Two lists, the controller's (hold Function, press a button) and the keyboard's; a row
// is an action and what it is bound to, and pressing it asks for the new binding on a
// screen of its own.
void draw_hotkeys_overlay(CoreSettingsPage& p, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    using retcomm::hub::HostAction;
    using retcomm::hub::kHostActionCount;
    retcomm::hub::HostHotkeys& hk = p.prefs.hotkeys;
    static int tab = 0; // 0 controller, 1 keyboard
    static const char* kWhat[] = {
        "Opens the pause menu. F1, or both sticks pressed in (L3 + R3) on any controller, opens it too.",
        "Opens the save states page.",
        "Shows or hides the frame counter in the top left.",
        "Fast-forwards while held. On a controller the combo turns it on and off; its key works while held.",
        "Raises the volume.",
        "Lowers the volume.",
    };

    // Waiting for a binding: the whole page asks for it.
    if (p.hk_cap >= 0) {
        const int a = p.hk_cap;
        const bool pad = p.hk_cap_pad;
        const bool function_slot = a >= kHostActionCount;
        const std::string what_s = function_slot ? "Player " + std::to_string(a - kHostActionCount + 1) + " Function button"
                                                  : std::string(retcomm::hub::host_action_label(static_cast<HostAction>(a)));
        const char* what = what_s.c_str();
        const std::uint64_t left = kCaptureTimeoutNs - std::min(kCaptureTimeoutNs, SDL_GetTicksNS() - p.hk_armed_ns);
        if (left == 0) {
            p.hk_cap = -1;
            return;
        }
        const float w = ImGui::GetContentRegionAvail().x;
        ImGui::Dummy(ImVec2(0, std::max(10.f, ImGui::GetContentRegionAvail().y * 0.16f)));
        auto centred = [&](const char* text, float scale, bool muted) {
            ImGui::SetWindowFontScale(scale);
            const float tw = ImGui::CalcTextSize(text).x;
            ImGui::SetCursorPosX(std::max(0.f, (w - tw) * 0.5f));
            if (muted) ImGui::TextColored(th.text_muted, "%s", text);
            else ImGui::TextUnformatted(text);
            ImGui::SetWindowFontScale(1.f);
        };
        centred(what, 1.6f, false);
        centred(function_slot ? "Press the button that should be held with a hotkey (not one the game needs)"
                : pad          ? "Hold the Function button and press the one that should do this"
                               : "Press the key that should do this",
                1.1f, true);
        char sub[64];
        std::snprintf(sub, sizeof sub, "Gives up in %d s", static_cast<int>(left / 1'000'000'000ull) + 1);
        centred(sub, 0.95f, true);
        ImGui::Dummy(ImVec2(0, 24));
        const float bw = 150.f * 2 + 12.f;
        ImGui::SetCursorPosX(std::max(0.f, (w - bw) * 0.5f));
        if (ov::action_button("Not set", false, 150.f)) {
            const auto ai = static_cast<size_t>(a);
            if (function_slot) p.input.maps[static_cast<size_t>(a - kHostActionCount)]
                                   .pad[static_cast<size_t>(retcomm::hub::PadTarget::Function)] = {};
            else if (pad) hk.combo[ai] = {};
            else hk.key[ai] = SDL_SCANCODE_UNKNOWN;
            p.hk_cap = -1;
        }
        ImGui::SameLine(0, 12.f);
        if (ov::action_button("Cancel", false, 150.f)) p.hk_cap = -1;
        return;
    }

    // The two lists.
    {
        const float bw = std::min(260.f, ImGui::GetContentRegionAvail().x * 0.3f);
        if (ov::action_button("Controller", tab == 0, bw)) {
            tab = 0;
            ov::row_info_reset();
        }
        ImGui::SameLine(0, 10.f);
        if (ov::action_button("Keyboard", tab == 1, bw)) {
            tab = 1;
            ov::row_info_reset();
        }
    }
    ImGui::Dummy(ImVec2(0, 6));
    if (tab == 0)
        ov::muted("Hold the Function button and press the one bound here. The Function button is set per player at the bottom.");
    for (int a = 0; a < kHostActionCount; ++a) {
        const auto ai = static_cast<size_t>(a);
        std::string value;
        if (tab == 0) {
            const std::string b = retcomm::hub::pad_source_label(hk.combo[ai]);
            value = b.empty() ? "Not set" : "Function + " + b;
        } else {
            const SDL_Scancode k = hk.key[ai];
            value = k == SDL_SCANCODE_UNKNOWN ? "Not set" : SDL_GetScancodeName(k);
        }
        const std::string label = retcomm::hub::host_action_label(static_cast<HostAction>(a));
        if (ov::setting_row(m, (label + std::to_string(tab)).c_str(), label.c_str(), value,
                            a < static_cast<int>(sizeof(kWhat) / sizeof(kWhat[0])) ? kWhat[a] : nullptr)) {
            p.hk_cap = a;
            p.hk_cap_pad = tab == 0;
            p.hk_armed_ns = SDL_GetTicksNS();
        }
    }
    if (tab == 0) {
        overlay_group_label("Function button, per player");
        ov::muted("The button held with the ones above. While it is held that controller sends the game no buttons, "
                  "so pick one the game does not need. By default the Select / Back button.");
        for (int seat = 0; seat < retcomm::hub::kInputSeats; ++seat) {
            const std::string label = "Player " + std::to_string(seat + 1);
            const std::string now = pad_source_short(
                p.input.maps[static_cast<size_t>(seat)].pad[static_cast<size_t>(retcomm::hub::PadTarget::Function)]);
            if (ov::setting_row(m, ("fn" + std::to_string(seat)).c_str(), label.c_str(), now.empty() ? "Not set" : now,
                                "The Function button of this player's controller.")) {
                p.hk_cap = kHostActionCount + seat;
                p.hk_cap_pad = true;
                p.hk_armed_ns = SDL_GetTicksNS();
            }
        }
    }
    if (ov::setting_row(m, "defaults", "Default hotkeys", "Reset", "Puts every hotkey, keyboard and controller, back to the defaults."))
        hk = retcomm::hub::default_host_hotkeys();
}

// Controls: the players in a column, the selected one's controller beside it.
void draw_core_controls_overlay(HubModel& hub, CoreSettingsPage& p, const Theme& th,
                                const retcomm::hub::overlay::Metrics& m, BoxartCache& boxart) {
    using namespace retcomm::hub;
    namespace ov = retcomm::hub::overlay;
    const std::vector<ConnectedPad> pads = connected_pads();
    std::vector<std::string> guids;
    for (const auto& c : pads) guids.push_back(c.guid);
    const auto plan = plan_seats(p.input, guids);
    p.seat_tab = std::clamp(p.seat_tab, 0, kInputSeats - 1);

    auto source_text = [&](int s) {
        const SeatAssign& a = p.input.seats[static_cast<size_t>(s)];
        const SeatPlan& sp = plan[static_cast<size_t>(s)];
        if (p.input.paks[static_cast<size_t>(s)].kind == SeatPak::Vru) return std::string("VRU Microphone");
        if (sp.pad >= 0) return pads[static_cast<size_t>(sp.pad)].name;
        if (sp.keyboard) return std::string("Keyboard");
        if (a.source == SeatAssign::None) return std::string("None");
        if (a.source == SeatAssign::Gamepad) return (a.name.empty() ? a.guid : a.name) + " (not connected)";
        return std::string("Auto: waiting for a pad");
    };

    // The players. Scrolls on its own past four.
    const float col_w = m.compact ? 220.f : 272.f;
    ImGui::BeginChild("##ports", ImVec2(col_w, 0), ImGuiChildFlags_NavFlattened);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int s = 0; s < kInputSeats; ++s) {
        ImGui::PushID(s);
        const float cw = ImGui::GetContentRegionAvail().x;
        const float ch = m.compact ? 72.f : 84.f;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        if (g_core_nav.to_content && s == p.seat_tab) {
            ImGui::SetKeyboardFocusHere();
            g_core_nav.to_content = false;
        }
        const bool pressed = retcomm::hub::overlay::nav_button("##port", ImVec2(cw, ch), ImGuiButtonFlags_EnableNav);
        if (g_core_nav.to_ports && s == p.seat_tab) {
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
            ImGui::SetNavCursorVisible(true);
            g_core_nav.to_ports = false;
        }
        const bool sel = s == p.seat_tab;
        ov::card_frame(p0, ImVec2(p0.x + cw, p0.y + ch), sel || ImGui::IsItemHovered() || ImGui::IsItemFocused(),
                       ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
        char title[24];
        std::snprintf(title, sizeof title, "Player %d", s + 1);
        dl->AddText(ImVec2(p0.x + 16.f, p0.y + 10.f), IM_COL32(233, 237, 248, 255), title);
        const SeatPlan& sp = plan[static_cast<size_t>(s)];
        const bool on = sp.connected() || sp.vru;
        dl->AddCircleFilled(ImVec2(p0.x + 22.f, p0.y + ch - 24.f), 4.f,
                            on ? IM_COL32(52, 211, 153, 255) : IM_COL32(153, 163, 188, 255));
        dl->PushClipRect(ImVec2(p0.x + 34.f, p0.y), ImVec2(p0.x + cw - 8.f, p0.y + ch), true);
        dl->AddText(ImVec2(p0.x + 34.f, p0.y + ch - 24.f - ImGui::GetTextLineHeight() * 0.5f),
                    IM_COL32(153, 163, 188, 255), source_text(s).c_str());
        dl->PopClipRect();
        if (pressed && s != p.seat_tab) {
            p.seat_tab = s;
            p.configuring = -1;
            cancel_core_capture(p);
            ov::row_info_reset();
        }
        ImGui::PopID();
        ImGui::Dummy(ImVec2(0, 6));
    }
    g_core_nav.to_content = g_core_nav.to_ports = false;
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows)) {
        if (nav_left_pressed()) g_core_nav.to_rail = true;
        else if (nav_right_pressed()) g_core_nav.to_pane = true;
    }
    ImGui::EndChild();
    ImGui::SameLine(0, 16.f);

    // The selected player.
    const int s = p.seat_tab;
    ImGui::BeginChild("##pane", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
    if (g_core_nav.to_pane) {
        ImGui::SetKeyboardFocusHere();
        g_core_nav.to_pane = false;
    }
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && nav_left_pressed()) g_core_nav.to_ports = true;
    ImGui::PushID(s);
    SeatAssign& a = p.input.seats[static_cast<size_t>(s)];
    SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
    const bool vru_seat = pak.kind == SeatPak::Vru;
    const float pane_w = ImGui::GetContentRegionAvail().x;
    const bool pic_side = pane_w >= 640.f && p.platform == "n64";
    if (p.platform == "n64" && (pic_side || !m.compact)) {
        static const fs::path art = find_hub_asset_file("controllers", "n64_controller.png");
        if (const BoxartTexture* tex = art.empty() ? nullptr : boxart.get("pad:n64:card", art);
            tex && tex->width > 0) {
            const float w = pic_side ? 230.f : std::min(pane_w, 180.f);
            const float h = w * static_cast<float>(tex->height) / static_cast<float>(tex->width);
            if (!pic_side) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (pane_w - w) * 0.5f);
            ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), ImVec2(w, h));
            if (pic_side) ImGui::SameLine(0, 18.f);
        }
    }
    if (pic_side) ImGui::BeginGroup();

    std::string src;
    switch (a.source) {
        case SeatAssign::Auto: src = "Auto"; break;
        case SeatAssign::Keyboard: src = "Keyboard"; break;
        case SeatAssign::None: src = "None"; break;
        case SeatAssign::Gamepad: src = a.name.empty() ? a.guid : a.name; break;
    }
    if (vru_seat) src = "VRU Microphone";
    if (ov::setting_row(m, "source", "Controller", src,
                        "What drives this player: the next free gamepad, the keyboard, one gamepad by name, or nothing.",
                        !vru_seat))
        ov::open_picker("##src");
    {
        std::vector<ov::PickerChoice> choices{{"Auto", "The next free gamepad"}, {"Keyboard", ""}};
        std::vector<SeatAssign> assigns{{SeatAssign::Auto, "", ""}, {SeatAssign::Keyboard, "", ""}};
        int current = a.source == SeatAssign::Auto ? 0 : a.source == SeatAssign::Keyboard ? 1 : -1;
        for (const ConnectedPad& c : pads) {
            if (a.source == SeatAssign::Gamepad && a.guid == c.guid) current = static_cast<int>(choices.size());
            choices.push_back({c.name, ""});
            assigns.push_back({SeatAssign::Gamepad, c.guid, c.name});
        }
        if (a.source == SeatAssign::Gamepad && current < 0) {
            current = static_cast<int>(choices.size());
            choices.push_back({src, "not connected"});
            assigns.push_back(a);
        }
        if (a.source == SeatAssign::None) current = static_cast<int>(choices.size());
        choices.push_back({"None", "Unplugged"});
        assigns.push_back({SeatAssign::None, "", ""});
        const int pick = ov::picker(m, "##src", "Controller", choices, current);
        if (pick >= 0) a = assigns[static_cast<size_t>(pick)];
    }
    const SeatPlan& sp = plan[static_cast<size_t>(s)];
    auto open_map = [&](bool all) {
        cancel_core_capture(p);
        p.status.clear();
        p.configuring = s;
        p.map_keyboard = a.source == SeatAssign::Keyboard || sp.keyboard;
        p.cfg_backup = p.input; // Cancel puts these back
        p.cfg_backup_seat = s;
        p.bind_all = all;
        p.bind_index = 0;
        if (all) {
            int nh = 0;
            const CorePadHit* h = n64_pad_hits(&nh);
            if (nh > 0) begin_core_capture(p, pad_hit_target(h, 0), !p.map_keyboard);
        }
        ov::row_info_reset();
    };
    if (ov::setting_row(m, "bindall", "Bind all buttons", "",
                        "Walk through every button in turn and press the one that should drive it.", !vru_seat))
        open_map(true);
    if (ov::setting_row(m, "edit", "Edit buttons", "",
                        "Pick one button and rebind just that, or set the Function button that holds hotkeys.",
                        !vru_seat))
        open_map(false);
    if (p.platform == "n64") {
        accessory_kind_row(p, s, m);
        if (pak.kind != SeatPak::None &&
            ov::setting_row(m, "accset", "Accessory settings", accessory_name(pak),
                            "Files for a Transfer Pak, or the microphone for the VRU.")) {
            p.section = "Accessories";
            p.acc_seat = s;
            p.file_pick = 0;
            ov::row_info_reset();
        }
    }
    int dz = p.input.deadzone_pct;
    if (ov::stepper_row(m, "deadzone", "Stick deadzone", &dz, 0, 50, 1, "%",
                        "Stick travel ignored around the centre, then rescaled so a full push is still full. "
                        "Applies to every player."))
        p.input.deadzone_pct = dz;
    if (pic_side) ImGui::EndGroup();

    ImGui::PopID();
    ImGui::EndChild();
}

// ---- Accessories -------------------------------------------------------------------
//
// A player's controller can hold an accessory: a Transfer Pak (a Game Boy cartridge
// and its save) or the VRU Microphone. This section lists the players; one opens to
// its accessory's own page. Choosing a Game Boy file is a screen of its own: the
// library's files, filtered as typed, or the OS file picker for one anywhere.

std::string accessory_name(const retcomm::hub::SeatPak& pak) {
    using retcomm::hub::SeatPak;
    return pak.kind == SeatPak::TransferPak ? "Transfer Pak" : pak.kind == SeatPak::Vru ? "VRU Microphone" : "None";
}

std::string file_leaf(const std::string& path) {
    return retro::corelink::utf8_path(path).filename().string();
}

// The accessory in a player's controller: a row and its picker.
void accessory_kind_row(CoreSettingsPage& p, int s, const retcomm::hub::overlay::Metrics& m) {
    using namespace retcomm::hub;
    namespace ov = retcomm::hub::overlay;
    SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
    const CoreAccessoryDecl* vru_decl = p.desc.ok ? p.desc.accessory(kVruAccessoryId) : nullptr;
    const bool vru_here = vru_decl && (vru_decl->seat_mask & (1u << s));
    if (ov::setting_row(m, "pak", "Accessory", accessory_name(pak),
                        "What is plugged into this controller: a Transfer Pak, or the VRU Microphone (the "
                        "port becomes the voice unit). The Controller Pak and Rumble Pak are not "
                        "implemented yet."))
        ov::open_picker("##pak");
    std::vector<ov::PickerChoice> choices{
        {"None", ""},
        {"Transfer Pak", "A Game Boy cartridge and its save in the controller"},
        {"VRU Microphone", vru_here ? "The voice unit on this port" : "This core does not offer it on this port"}};
    const int cur = pak.kind == SeatPak::TransferPak ? 1 : pak.kind == SeatPak::Vru ? 2 : 0;
    const int pick = ov::picker(m, "##pak", "Accessory", choices, cur);
    if (pick == 0) pak.kind = SeatPak::None;
    else if (pick == 1) pak.kind = SeatPak::TransferPak;
    else if (pick == 2 && (vru_here || pak.kind == SeatPak::Vru)) pak.kind = SeatPak::Vru;
}

// Choose the Game Boy ROM or save for a Transfer Pak.
void draw_gb_chooser_scene(HubModel& hub, CoreSettingsPage& p, const Theme& th,
                           const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    using retcomm::hub::SeatPak;
    const int s = p.acc_seat;
    SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
    const bool save = p.file_pick == 2;
    const fs::path import_dir = hub.paths.data_dir / "transfer_pak";
    if (take_gb_file_pick(p, &import_dir)) p.file_pick = 0; // the OS picker answered
    if (p.file_pick == 0) return;
    if (!p.gb_scanned) start_gb_scan(hub, p);
    if (p.gb_scan.valid() && p.gb_scan.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        p.gb = p.gb_scan.get();
    const bool scanning = p.gb_scan.valid();
    const bool picking = gb_file_pick_busy(p);
    const std::vector<fs::path>& files = save ? p.gb.saves : p.gb.roms;
    const std::string& current = save ? pak.gb_save : pak.gb_rom;

    ImGui::SetWindowFontScale(1.1f);
    ImGui::Text("Player %d  \xC2\xB7  %s", s + 1, save ? "Game Boy save" : "Game Boy ROM");
    ImGui::SetWindowFontScale(1.f);
    // What to do instead of picking from the list.
    if (ov::action_button(picking ? "Waiting for the file picker..." : "Browse files...", true, 0.f) && !picking)
        begin_gb_file_pick(p, s, save);
    ImGui::SameLine();
    if (save) {
        ImGui::BeginDisabled(pak.gb_rom.empty());
        if (ov::action_button("New blank save", false, 0.f)) {
            copy_buf(p.new_save_name, sizeof p.new_save_name, retro::corelink::utf8_path(pak.gb_rom).stem().string());
            p.pak_note.clear();
            ImGui::OpenPopup("##newsave");
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    if (ov::action_button(save ? "No save" : "Empty pak", false, 0.f)) {
        (save ? pak.gb_save : pak.gb_rom).clear();
        p.file_pick = 0;
    }
    ImGui::SameLine();
    if (ov::action_button("Cancel", false, 0.f)) p.file_pick = 0;
    {
        std::string name = p.new_save_name;
        const int r = overlay_text_editor("##newsave", "Name the new save (saved as <name>.srm beside the ROM)", name,
                                          "name");
        if (r == 1) {
            const bool bad = name.empty() || name.find_first_of("/\\:*?\"<>|") != std::string::npos;
            if (bad) {
                p.pak_note = "That name cannot be used for a file.";
                p.pak_note_bad = true;
            } else {
                if (name.size() < 4 || name.compare(name.size() - 4, 4, ".srm") != 0) name += ".srm";
                const fs::path rom = retro::corelink::utf8_path(pak.gb_rom);
                const fs::path dest = rom.parent_path() / retro::corelink::utf8_path(name);
                std::string err;
                if (retcomm::hub::create_gb_save(rom, dest, &err)) {
                    pak.gb_save = retro::corelink::path_utf8(dest);
                    p.gb.saves.push_back(dest);
                    p.pak_note = "Created " + dest.string() + ".";
                    p.pak_note_bad = false;
                    hub.append_log("Transfer Pak: created " + dest.string());
                    p.file_pick = 0;
                } else {
                    p.pak_note = err;
                    p.pak_note_bad = true;
                }
            }
        }
    }
    ImGui::Dummy(ImVec2(0, 4));
    hub_input_text_hint("##gbfilter", "Filter the library's files", p.gb_filter, sizeof p.gb_filter);
    std::string want = p.gb_filter;
    for (char& c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // What the list holds, and where it came from.
    if (scanning) {
        ov::muted("Looking for Game Boy files in the library...");
    } else if (p.gb.folders.empty()) {
        ov::muted("No gb or gbc folder under the library root. Map one in Library settings, or use Browse files.");
    } else {
        const std::string line = std::to_string(files.size()) + (save ? " save" : " ROM") + (files.size() == 1 ? "" : "s") +
                                 " in the library's gb and gbc folders and the files you added";
        ov::muted(line.c_str());
    }
    if (!p.pak_note.empty()) ov::muted(p.pak_note.c_str());

    std::vector<size_t> shown;
    for (size_t i = 0; i < files.size(); ++i) {
        if (want.empty()) {
            shown.push_back(i);
            continue;
        }
        const fs::path rel = files[i].lexically_relative(hub.cfg.library_root);
        std::string low = (rel.empty() ? files[i].string() : rel.generic_string());
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low.find(want) != std::string::npos) shown.push_back(i);
    }
    ImGui::BeginChild("##gbfiles", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
    if (shown.empty() && !scanning) ov::muted("Nothing matches.");
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(shown.size()), static_cast<float>(m.item_h + 14.f));
    int chosen = -1;
    while (clip.Step())
        for (int k = clip.DisplayStart; k < clip.DisplayEnd; ++k) {
            const fs::path& f = files[shown[static_cast<size_t>(k)]];
            const std::string leaf = f.filename().string();
            std::string where = f.parent_path().lexically_relative(hub.cfg.library_root).generic_string();
            if (where.empty() || where.rfind("..", 0) == 0) where = f.parent_path().string();
            const bool in_use = retro::corelink::path_utf8(f) == current;
            if (ov::setting_row(m, std::to_string(k).c_str(), leaf.c_str(), in_use ? "in use  \xC2\xB7  " + where : where))
                chosen = k;
        }
    ImGui::EndChild();
    (void)th;
    if (chosen >= 0) {
        const fs::path& f = files[shown[static_cast<size_t>(chosen)]];
        if (save) {
            pak.gb_save = retro::corelink::path_utf8(f);
            p.pak_note.clear();
        } else {
            pak.gb_rom = retro::corelink::path_utf8(f);
            std::string err;
            if (retcomm::hub::gb_cart_ram_bytes(f, &err) == 0 && !err.empty()) {
                p.pak_note = err;
                p.pak_note_bad = true;
            } else {
                p.pak_note.clear();
            }
        }
        p.file_pick = 0;
    }
}

void draw_acc_tpak_page(HubModel& hub, CoreSettingsPage& p, const Theme& th,
                        const retcomm::hub::overlay::Metrics& m, BoxartCache& boxart) {
    namespace ov = retcomm::hub::overlay;
    (void)hub;
    (void)th;
    const int s = p.acc_seat;
    retcomm::hub::SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
    const float w = ImGui::GetContentRegionAvail().x;
    const bool pic_side = w >= 560.f && !m.compact;
    if (pic_side) {
        static const fs::path art = find_hub_asset_file("controllers", "n64_transfer_pak.png");
        if (const BoxartTexture* tex = art.empty() ? nullptr : boxart.get("pad:n64:tpak", art); tex && tex->width > 0) {
            const float iw = 130.f;
            const float ih = iw * static_cast<float>(tex->height) / static_cast<float>(tex->width);
            ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), ImVec2(iw, ih));
            ImGui::SameLine(0, 18.f);
        }
        ImGui::BeginGroup();
    }
    accessory_kind_row(p, s, m);
    if (pak.kind == retcomm::hub::SeatPak::TransferPak) {
        if (ov::setting_row(m, "rom", "Game Boy ROM", pak.gb_rom.empty() ? std::string("none: the pak is empty") : file_leaf(pak.gb_rom),
                            "The Game Boy cartridge in the pak (.gb, .gbc): pick one from the library's gb and gbc "
                            "folders, or browse for a file anywhere."))
            p.file_pick = 1, p.gb_filter[0] = '\0', p.gb_scanned = false, ov::row_info_reset();
        if (ov::setting_row(m, "save", "Save file", pak.gb_save.empty() ? std::string("none: the cartridge starts blank") : file_leaf(pak.gb_save),
                            "The cartridge's battery save (.srm). Pick an existing one, browse for one, or make a "
                            "new blank save beside the ROM."))
            p.file_pick = 2, p.gb_filter[0] = '\0', p.gb_scanned = false, ov::row_info_reset();
        if (!p.pak_note.empty()) ov::muted(p.pak_note.c_str());
    } else {
        ov::muted("Nothing is plugged in. Choose Transfer Pak or VRU Microphone above.");
    }
    if (pic_side) ImGui::EndGroup();
}

void draw_acc_vru_page(HubModel& hub, CoreSettingsPage& p, const Theme& th,
                       const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    namespace vru = retcomm::hub::vru;
    (void)th;
    const int s = p.acc_seat;
    retcomm::hub::SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
    accessory_kind_row(p, s, m);
    const VruState st = vru_update(hub, p, s);
    if (!st.active) return;
    CoreSettingsPage::VruPanel& v = p.vru;
    vru::VoskLibrary& lib = vru::VoskLibrary::get();
    const fs::path& data = hub.paths.data_dir;
    if (s != st.first)
        ov::muted(("One microphone serves every VRU player; Player " + std::to_string(st.first + 1) + "'s is the one that runs.").c_str());

    // The microphone.
    {
        std::string preview = pak.vru_device.empty() ? "System default" : pak.vru_device;
        bool listed = pak.vru_device.empty();
        for (const vru::RecordingDevice& d : v.devices) listed = listed || d.name == pak.vru_device;
        if (!listed) preview += " (not connected)";
        if (ov::setting_row(m, "mic", "Microphone", preview, "The recording device the voice unit listens to.")) ov::open_picker("##mic");
        std::vector<ov::PickerChoice> choices{{"System default", ""}};
        int cur = pak.vru_device.empty() ? 0 : -1;
        for (const vru::RecordingDevice& d : v.devices) {
            if (d.name == pak.vru_device) cur = static_cast<int>(choices.size());
            choices.push_back({d.name, ""});
        }
        const int pick = ov::picker(m, "##mic", "Microphone", choices, cur);
        if (pick == 0) pak.vru_device.clear();
        else if (pick > 0) pak.vru_device = v.devices[static_cast<size_t>(pick - 1)].name;
    }
    const int level = v.mic_started ? v.mic.level() : 0;
    ov::meter_row(m, "level", "Input level", static_cast<float>(level) / 100.f, level >= 12,
                  !v.mic_started && !v.mic_error.empty() ? v.mic_error
                  : v.mic_started && v.mic.device_fell_back() ? std::string("not connected: using the default")
                                                              : std::string());

    // Test: the recognizer on the microphone for a few seconds.
    const bool can_test = v.mic_started && st.lib_ok && st.model_ok && s == st.first;
    const std::string test_value = v.test_until_ns ? (v.mic.recognizer_status() == "ready" ? std::string("speak now") : v.mic.recognizer_status())
                                                   : (can_test ? std::string("Start") : std::string(""));
    if (ov::setting_row(m, "test", "Test", test_value.empty() ? std::string("unavailable") : test_value,
                        !v.mic_started ? "The microphone is not open."
                        : !st.lib_ok   ? "libvosk is not loaded."
                        : !st.model_ok ? "Download the speech model first."
                        : v.vocabulary.loaded() ? "Say one of the title's phrases; the recognizer shows what it heard."
                                                : "No vocabulary: say anything in English; the recognizer shows what it heard.",
                        can_test && v.test_until_ns == 0)) {
        v.test_until_ns = st.now + 6ull * 1000000000ull;
        v.test_text.clear();
        if (v.vocabulary.loaded()) v.mic.set_grammar(v.vocabulary.all_names(), false);
        else v.mic.set_grammar({}, true);
    }
    if (!v.test_text.empty()) ov::value_row(m, "heard", "Heard", v.test_text);

    // The recognizer and its model.
    if (!st.lib_ok) {
        ov::value_row(m, "lib", "Recognizer", "libvosk is not loaded");
        ov::muted(lib.error().c_str());
    } else if (!st.model_ok) {
        if (v.download.running()) {
            const std::uint64_t got = v.download.downloaded(), total = v.download.total();
            char buf[64];
            if (v.download.unpacking()) std::snprintf(buf, sizeof buf, "unpacking...");
            else if (total) std::snprintf(buf, sizeof buf, "%.1f / %.1f MB", got / 1048576.0, total / 1048576.0);
            else std::snprintf(buf, sizeof buf, "%.1f MB", got / 1048576.0);
            ov::meter_row(m, "dl", "Speech model", total ? static_cast<float>(got) / static_cast<float>(total) : 0.f, false, buf);
        } else if (s == st.first &&
                   ov::setting_row(m, "dlstart", "Speech model", "Download (about 40 MB)",
                                   "The English model for Vosk, Apache-2.0, downloaded once into the launcher's folder.")) {
            std::string err;
            if (v.download.start(data, &err)) {
                v.download_was_running = true;
                v.download_note.clear();
                hub.append_log(std::string("VRU: downloading ") + vru::kVoskModelUrl);
            } else {
                v.download_note = err;
            }
        }
    } else {
        ov::value_row(m, "model", "Speech model", std::string("ready  \xC2\xB7  ") + vru::kVoskModelName);
    }
    if (!v.download_note.empty() && s == st.first) ov::muted(v.download_note.c_str());
    ov::value_row(m, "vocab", "Vocabulary", v.vocabulary.loaded() ? v.vocabulary_note : "not found: " + v.vocabulary_note);
}

void draw_accessories_overlay(HubModel& hub, CoreSettingsPage& p, const Theme& th,
                              const retcomm::hub::overlay::Metrics& m, BoxartCache& boxart) {
    namespace ov = retcomm::hub::overlay;
    using retcomm::hub::SeatPak;
    // The Game Boy file chooser takes the whole section.
    if (p.acc_seat >= 0 && p.file_pick != 0) {
        draw_gb_chooser_scene(hub, p, th, m);
        return;
    }
    if (p.acc_seat < 0) {
        stop_vru_panel(p);
        for (int s = 0; s < retcomm::hub::kInputSeats; ++s) {
            const SeatPak& pak = p.input.paks[static_cast<size_t>(s)];
            std::string value = accessory_name(pak);
            if (pak.kind == SeatPak::TransferPak && !pak.gb_rom.empty()) value += "  \xC2\xB7  " + file_leaf(pak.gb_rom);
            const std::string label = "Player " + std::to_string(s + 1);
            if (ov::setting_row(m, label.c_str(), label.c_str(), value,
                                "The accessory in this player's controller, and its files or microphone.")) {
                p.acc_seat = s;
                ov::row_info_reset();
            }
        }
        return;
    }
    // One player's accessory.
    const int s = p.acc_seat;
    if (ov::action_button("< Players", false, 150.f)) {
        p.acc_seat = -1;
        return;
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::SetWindowFontScale(1.1f);
    ImGui::Text("Player %d  \xC2\xB7  %s", s + 1, accessory_name(p.input.paks[static_cast<size_t>(s)]).c_str());
    ImGui::SetWindowFontScale(1.f);
    ImGui::Dummy(ImVec2(0, 4));
    if (p.input.paks[static_cast<size_t>(s)].kind == SeatPak::Vru) draw_acc_vru_page(hub, p, th, m);
    else {
        stop_vru_panel(p);
        draw_acc_tpak_page(hub, p, th, m, boxart);
    }
}

// The core page. `body_h` is what is left under the header.
void draw_core_page_overlay(HubModel& hub, CoreSettingsPage& p, const Theme& th,
                            const retcomm::hub::overlay::Metrics& m, BoxartCache& boxart) {
    namespace ov = retcomm::hub::overlay;
    const ImVec4 muted(0.60f, 0.64f, 0.74f, 1.f);
    const bool dirty = p.dirty();
    const std::string core_name = p.desc.ok ? p.desc.core_id : std::string(platform_display_name(p.platform));

    // Header: where this is, and which games it edits.
    ImGui::SetWindowFontScale(1.1f);
    if (p.global_only) {
        ImGui::TextColored(muted, "Settings  > ");
        ImGui::SameLine(0, 0);
        ImGui::TextUnformatted(p.section.c_str());
    } else if (p.direct) {
        ImGui::TextColored(muted, "Settings  >  ");
        ImGui::SameLine(0, 0);
        ImGui::TextUnformatted(p.section.empty() ? core_name.c_str() : p.section.c_str());
    } else {
        ImGui::TextColored(muted, "Cores  >  ");
        ImGui::SameLine(0, 0);
        if (p.section.empty()) {
            ImGui::TextUnformatted(core_name.c_str());
        } else {
            ImGui::TextColored(muted, "%s  >  ", core_name.c_str());
            ImGui::SameLine(0, 0);
            ImGui::TextUnformatted(p.section.c_str());
        }
    }
    ImGui::SetWindowFontScale(1.f);
    const bool scoped = !p.global_only && p.section != "Controls" && p.section != "About" && p.section != "Accessories";
    if (p.direct) {
        // One title: its own values, nothing to choose.
        const std::string t = (p.title_name.empty() ? p.title_key : p.title_name) + " only";
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 20.f, ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(t.c_str()).x - 8.f));
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(muted, "%s", t.c_str());
    } else if (!p.global_only) {
        const std::string chip = (p.title_scope ? (p.title_name.empty() ? p.title_key : p.title_name) + " only"
                                                : std::string("All ") + platform_display_name(p.platform) + " games");
        const float cw = ImGui::CalcTextSize(chip.c_str()).x + 64.f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 20.f, ImGui::GetWindowContentRegionMax().x - cw));
        if (scoped) {
            ImGui::BeginDisabled(dirty);
            if (ov::action_button((chip + "  v").c_str(), p.title_scope, cw)) ov::open_picker("##scope");
            ImGui::EndDisabled();
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(muted, "Every %s game", platform_display_name(p.platform));
        }
    }
    {
        std::vector<ov::PickerChoice> choices{{std::string("All ") + platform_display_name(p.platform) + " games",
                                               "The values every game starts from"}};
        std::vector<std::pair<std::string, std::string>> games{{"", ""}};
        {
            std::lock_guard<std::mutex> lock(hub.mu);
            for (const TitleRow& r : hub.rows)
                if (r.platform == p.platform) games.emplace_back(r.id, r.name.empty() ? r.id : r.name);
        }
        int current = 0;
        for (size_t i = 1; i < games.size(); ++i) {
            choices.push_back({games[i].second, "Only this game's own values"});
            if (p.title_scope && p.title_key == games[i].first) current = static_cast<int>(i);
        }
        const int pick = ov::picker(m, "##scope", "Edit settings for", choices, current);
        if (pick >= 0 && !dirty) core_set_scope(hub, p, games[static_cast<size_t>(pick)].first, games[static_cast<size_t>(pick)].second);
    }
    ImGui::Dummy(ImVec2(0, 6));

    const bool rows_page = p.global_only || (!p.section.empty() && p.section != "Controls" && p.section != "About");
    const float info_h = rows_page ? 64.f : 0.f;
    const float bar_h = dirty ? 70.f : 0.f;
    const float body_h = std::max(100.f, ImGui::GetContentRegionAvail().y - info_h - bar_h);
    const std::vector<CoreSection> sections =
        p.global_only ? std::vector<CoreSection>{}
                      : core_sections(p, p.allow_developer && (kLocalBuild || p.show_developer));
    if (!p.global_only && !p.section.empty() &&
        std::none_of(sections.begin(), sections.end(), [&](const CoreSection& c) { return c.name == p.section; }))
        p.section.clear();

    ImGui::BeginChild("##corebody", ImVec2(0, body_h), ImGuiChildFlags_NavFlattened);
    if (!p.desc_ready) {
        ov::muted("Asking the core what it declares...");
    } else if (!p.desc.ok && !p.global_only) {
        ov::banner("The core's settings are unavailable.");
        ov::muted(p.desc.error.c_str());
    }
    if (!p.global_only && p.section.empty()) {
        // The list of sections.
        for (const CoreSection& c : sections)
            if (ov::list_row(m, c.name.c_str(), c.name.c_str(), c.summary)) {
                p.section = c.name;
                ov::row_info_reset();
            }
    } else {
        // A rail of the sections, then the one open.
        float rail_w = 0.f;
        if (!p.global_only) {
            rail_w = m.compact ? 190.f : 236.f;
            ImGui::BeginChild("##secrail", ImVec2(rail_w, 0), ImGuiChildFlags_NavFlattened);
            for (const CoreSection& c : sections) {
                const bool hit = ov::action_button(c.name.c_str(), c.name == p.section, rail_w - 4.f);
                if (g_core_nav.to_rail && c.name == p.section) {
                    // Set outright: a request (SetKeyboardFocusHere) is cleared by the
                    // control that has the ring now, which is drawn after this one.
                    ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                    ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
                    ImGui::SetNavCursorVisible(true);
                    g_core_nav.to_rail = false;
                }
                if (hit && c.name != p.section) {
                    p.section = c.name;
                    p.configuring = -1;
                    p.acc_seat = -1;
                    p.file_pick = 0;
                    ov::row_info_reset();
                }
                ImGui::Dummy(ImVec2(0, 2));
            }
            g_core_nav.to_rail = false;
            if (ImGui::IsWindowFocused() && nav_right_pressed()) g_core_nav.to_content = true;
            ImGui::EndChild();
            ImGui::SameLine(0, 16.f);
        }
        if (p.section == "Controls") {
            draw_core_controls_overlay(hub, p, th, m, boxart);
        } else if (p.section == "Accessories") {
            ImGui::BeginChild("##acc", ImVec2(0, 0), ImGuiChildFlags_NavFlattened,
                              p.file_pick ? (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)
                                          : page_wheel_flags(hub));
            if (g_core_nav.to_content) {
                ImGui::SetKeyboardFocusHere();
                g_core_nav.to_content = false;
            }
            if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && nav_left_pressed()) g_core_nav.to_rail = true;
            draw_accessories_overlay(hub, p, th, m, boxart);
            ImGui::EndChild();
        } else if (p.section == "About") {
            ImGui::BeginChild("##about", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
            ov::value_row(m, "core", "Core", p.desc.ok ? p.desc.core_id : std::string("unknown"));
            ov::value_row(m, "ver", "Version", p.desc.ok ? p.desc.core_version : std::string("unknown"));
            ov::value_row(m, "plat", "System", platform_display_name(p.platform));
            ov::value_row(m, "from", "Described by",
                          p.desc.cached ? std::string("remembered from an earlier run")
                          : p.described_from.empty() ? std::string("the last cached description")
                                                     : p.described_from);
            ov::value_row(m, "dir", "Settings folder",
                          retcomm::hub::platform_settings_dir(hub.paths.data_dir, p.platform).string());
            ov::muted("Updating or removing the core is on the Updates tab.");
            ImGui::EndChild();
        } else {
            ImGui::BeginChild("##rows", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
            if (g_core_nav.to_content) {
                ImGui::SetKeyboardFocusHere();
                g_core_nav.to_content = false;
            }
            if (!p.global_only && ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && nav_left_pressed())
                g_core_nav.to_rail = true;
            if (p.global_only && p.section == "Hotkeys") {
                draw_hotkeys_overlay(p, th, m);
            } else if (p.global_only) {
                ov::toggle_row(m, "fps", "Show FPS", &p.prefs.show_fps, "Frames per second in the top left while playing.");
                ov::toggle_row(m, "turbo", "Sound during turbo", &p.prefs.turbo_sound,
                               "Keep the game's sound while turbo runs, at its own pitch: stretches of it play and "
                               "the rest is skipped. Off mutes it during turbo.");
                ov::stepper_row(m, "vol", "Volume", &p.prefs.volume, 0, 100, 5, "%",
                                "In game, the volume hotkeys change it (a meter shows on the right).");
            } else if (p.section == "Developer") {
                bool show = p.show_developer;
                if (ov::toggle_row(m, "showdev", "Show developer options", &show,
                                   "Options the core marks developer-only: diagnostics and the engine's policy "
                                   "knobs. Leave them alone to play; an unset knob is the engine's own default.")) {
                    p.show_developer = show;
                    hub.cfg.show_developer_options = show;
                    std::string err;
                    if (!retcomm::save_app_config(hub.paths.config_path, hub.cfg, &err))
                        hub.append_log("config not saved: " + err);
                }
                if (p.show_developer && p.desc.ok) {
                    overlay_group_label("Developer options");
                    for (const auto& o : p.desc.options)
                        if (o.developer) overlay_option_row(p, o, m);
                }
                overlay_stale_rows(p, m);
            } else {
                if (p.section == "Video") overlay_group_label("Picture");
                if (p.section == "Video") overlay_picture_rows(p, m);
                bool any = false;
                for (const auto& o : p.desc.options)
                    if (!o.developer && option_in_section(o, p.section)) {
                        if (!any) {
                            overlay_group_label(p.section == "Video" ? "Core" : p.section.c_str());
                            any = true;
                        }
                        overlay_option_row(p, o, m);
                    }
            }
            ImGui::EndChild();
        }
    }
    ImGui::EndChild();

    if (rows_page) {
        // What the row in focus does.
        const std::string& info = ov::row_info();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + info_h - 6.f), IM_COL32(0, 0, 0, 100), 12.f);
        dl->PushClipRect(p0, ImVec2(p0.x + w, p0.y + info_h - 6.f), true);
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 0.92f, ImVec2(p0.x + 18.f, p0.y + 8.f),
                    info.empty() ? IM_COL32(153, 163, 188, 255) : IM_COL32(201, 209, 228, 255),
                    info.empty() ? "Select a setting to see what it does." : info.c_str(), nullptr, w - 36.f);
        dl->PopClipRect();
        ImGui::Dummy(ImVec2(w, info_h));
    }
    if (dirty) {
        ImGui::Dummy(ImVec2(0, 4));
        const float y = ImGui::GetCursorPosY();
        const bool can_reset = p.global_only || !p.section.empty();
        if (can_reset && ov::action_button("Reset section", false, 190.f)) reset_core_section(p);
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.warn, "unsaved changes");
        constexpr float kCancelW = 140.f, kSaveW = 180.f;
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - kCancelW - kSaveW - 10.f, y));
        if (ov::action_button("Cancel", false, kCancelW)) revert_core_edits(p);
        ImGui::SameLine(0, 10.f);
        if (ov::action_button("Save", true, kSaveW)) {
            std::string err;
            if (!save_core_settings(hub, &err)) {
                hub.append_log(p.platform + " settings save failed: " + err);
                p.status = "Save failed: " + err;
            } else {
                hub.show_toast("Saved!");
            }
        }
    }
}

// Bind all: one screen, the controller, and the button being asked for lit on it.
// The pad is captured the whole time (nothing here is pressable from it); a
// button left unanswered for a few seconds is skipped, and Cancel, Undo and Skip
// are there for touch and mouse. Escape cancels from a keyboard.
void draw_bind_all_scene(CoreSettingsPage& p, const Theme& th, const retcomm::hub::overlay::Metrics& m,
                         BoxartCache& boxart) {
    using namespace retcomm::hub;
    namespace ov = retcomm::hub::overlay;
    int n = 0;
    const CorePadHit* hits = n64_pad_hits(&n);
    const int seat = p.configuring;
    const bool keyboard = p.map_keyboard;
    p.bind_index = std::clamp(p.bind_index, 0, n - 1);
    if (p.cap_target < 0) begin_core_capture(p, pad_hit_target(hits, p.bind_index), !keyboard);
    // Left unanswered: on to the next.
    const std::uint64_t waited = SDL_GetTicksNS() - p.cap_armed_ns;
    if (waited > kCaptureTimeoutNs) {
        cancel_core_capture(p);
        bind_all_advance(p);
    }
    const InputBindings& map = p.input.maps[static_cast<size_t>(seat)];
    const PadTarget now_t = static_cast<PadTarget>(hits[p.bind_index].target);

    ImGui::SetWindowFontScale(1.1f);
    ImGui::Text("Player %d  \xC2\xB7  bind all", seat + 1);
    ImGui::SetWindowFontScale(1.f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    // Progress.
    {
        const float d = 12.f, gap = 7.f;
        const float tw = static_cast<float>(n) * d + static_cast<float>(n - 1) * gap;
        ImVec2 c = ImGui::GetCursorScreenPos();
        c.x += (avail_w - tw) * 0.5f;
        for (int i = 0; i < n; ++i) {
            const ImU32 col = i < p.bind_index ? IM_COL32(52, 211, 153, 255)
                              : i == p.bind_index ? IM_COL32(139, 92, 246, 255)
                                                  : IM_COL32(255, 255, 255, 46);
            const ImVec2 mid(c.x + d * 0.5f + static_cast<float>(i) * (d + gap), c.y + d * 0.5f + 6.f);
            dl->AddCircleFilled(mid, d * 0.5f, col);
            if (i == p.bind_index) dl->AddCircle(mid, d * 0.5f + 3.f, IM_COL32(34, 229, 240, 255), 0, 2.f);
        }
        ImGui::Dummy(ImVec2(avail_w, d + 14.f));
    }
    const float side_w = m.compact ? 0.f : 250.f;
    const float centre_w = avail_w - 2.f * (side_w ? side_w + 16.f : 0.f);
    const float btn_h = ImGui::GetFrameHeight() + 24.f;
    const float body_h = std::max(120.f, ImGui::GetContentRegionAvail().y - btn_h);
    auto row_text = [&](int i) {
        const PadTarget t = static_cast<PadTarget>(hits[i].target);
        std::string bound;
        if (keyboard) {
            const SDL_Scancode sc = map.key[static_cast<size_t>(hits[i].target)];
            bound = sc == SDL_SCANCODE_UNKNOWN ? "-" : SDL_GetScancodeName(sc);
        } else {
            bound = pad_source_short(map.pad[static_cast<size_t>(hits[i].target)]);
        }
        return std::make_pair(pad_target_label(t, p.desc), bound);
    };
    if (side_w > 0.f) {
        ImGui::BeginChild("##bound", ImVec2(side_w, body_h), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
        ov::muted("Bound");
        for (int i = std::max(0, p.bind_index - 3); i < p.bind_index; ++i) {
            const auto [l, b] = row_text(i);
            ov::value_row(m, std::to_string(i).c_str(), l.c_str(), b);
        }
        ImGui::EndChild();
        ImGui::SameLine(0, 16.f);
    }
    ImGui::BeginChild("##bindmid", ImVec2(centre_w, body_h), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
    {
        fs::path art = find_hub_asset_file("controllers", "n64_controller.png");
        const BoxartTexture* tex = art.empty() ? nullptr : boxart.get("pad:n64:card", art);
        const float crop_w = kN64CropU1 - kN64CropU0, crop_h = kN64CropV1 - kN64CropV0;
        const float art_aspect = tex && tex->height > 0 ? static_cast<float>(tex->width) / static_cast<float>(tex->height) : 800.f / 760.f;
        const float aspect = art_aspect * (crop_w / crop_h);
        const float text_h = 110.f;
        const float cw = ImGui::GetContentRegionAvail().x;
        float img_h = std::max(60.f, ImGui::GetContentRegionAvail().y - text_h);
        float img_w = img_h * aspect;
        if (img_w > cw) { img_w = cw; img_h = img_w / aspect; }
        const ImVec2 o = ImGui::GetCursorScreenPos();
        const float ix = o.x + (cw - img_w) * 0.5f;
        if (tex && tex->gl_id)
            dl->AddImage(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), ImVec2(ix, o.y),
                         ImVec2(ix + img_w, o.y + img_h), ImVec2(kN64CropU0, kN64CropV0), ImVec2(kN64CropU1, kN64CropV1));
        const float cx = ix + ((hits[p.bind_index].nx - kN64CropU0) / crop_w) * img_w;
        const float cy = o.y + ((hits[p.bind_index].ny - kN64CropV0) / crop_h) * img_h;
        const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(SDL_GetTicks()) * 0.008f);
        dl->AddCircle(ImVec2(cx, cy), 16.f + 4.f * pulse, IM_COL32(34, 229, 240, static_cast<int>(120 + 135 * pulse)), 0, 3.f);
        dl->AddCircleFilled(ImVec2(cx, cy), 5.f, IM_COL32(34, 229, 240, 255));
        ImGui::Dummy(ImVec2(cw, img_h + 8.f));
        const std::string what = pad_target_label(now_t, p.desc);
        const std::string line = std::string(keyboard ? "Press the key for " : "Press the button for ") + what;
        ImGui::SetWindowFontScale(1.5f);
        const float lw = ImGui::CalcTextSize(line.c_str()).x;
        ImGui::SetCursorPosX(std::max(0.f, (cw - lw) * 0.5f));
        ImGui::TextUnformatted(line.c_str());
        ImGui::SetWindowFontScale(1.f);
        const int left = static_cast<int>((kCaptureTimeoutNs - std::min(kCaptureTimeoutNs, waited)) / 1'000'000'000ull) + 1;
        char sub[96];
        std::snprintf(sub, sizeof sub, "%d of %d  \xC2\xB7  skips by itself in %d s", p.bind_index + 1, n, left);
        const float sw = ImGui::CalcTextSize(sub).x;
        ImGui::SetCursorPosX(std::max(0.f, (cw - sw) * 0.5f));
        ImGui::TextColored(th.text_muted, "%s", sub);
    }
    ImGui::EndChild();
    if (side_w > 0.f) {
        ImGui::SameLine(0, 16.f);
        ImGui::BeginChild("##next", ImVec2(side_w, body_h), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
        ov::muted("Next");
        for (int i = p.bind_index + 1; i < std::min(n, p.bind_index + 5); ++i) {
            const auto [l, b] = row_text(i);
            ov::value_row(m, std::to_string(i).c_str(), l.c_str(), "-");
        }
        ImGui::EndChild();
    }
    ImGui::Dummy(ImVec2(0, 4));
    if (ov::action_button("Undo", false, 130.f) && p.bind_index > 0) {
        --p.bind_index;
        begin_core_capture(p, pad_hit_target(hits, p.bind_index), !keyboard);
    }
    ImGui::SameLine();
    if (ov::action_button("Skip", false, 130.f)) {
        cancel_core_capture(p);
        bind_all_advance(p);
    }
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 150.f);
    if (ov::action_button("Cancel", false, 150.f)) {
        cancel_core_capture(p);
        p.input = p.cfg_backup;
        p.cfg_backup_seat = -1;
        p.configuring = -1;
        p.bind_all = false;
    }
}

// ---- Library settings, RomM sync, Add / scan files: the overlay's pages -----------------
//
// The same settings as the older pages (draw_settings_panel, draw_romm_settings_panel,
// draw_library_panel), as finger-sized rows: a rail of sections beside the rows, the
// focused row's description in a strip below, a path or a text opening an editor over
// the page, and the shell's own Save / Cancel along the bottom. The shell closes the
// page on B.

// A text value in a modal; the on-screen keyboard raises with the field. 1 = OK,
// 2 = Clear, 0 = nothing. (The older overlay_text_editor, with a password switch.)
int overlay_text_dialog(const char* id, const char* title, std::string& value, const char* hint,
                        bool password = false) {
    namespace ov = retcomm::hub::overlay;
    static char buf[512];
    if (!ImGui::IsPopupOpen(id)) return 0;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->Size.y * 0.28f), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowSize(ImVec2(std::min(680.f, vp->Size.x * 0.94f), 0.f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 150));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f, 14.f));
    const bool open = ImGui::BeginPopupModal(id, nullptr,
                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    int result = 0;
    if (open) {
        if (ImGui::IsWindowAppearing()) copy_buf(buf, sizeof buf, value);
        ImGui::TextUnformatted(title);
        ImGui::SetNextItemWidth(-1.f);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool enter = hub_input_text_hint("##text", hint, buf, sizeof buf,
                                               ImGuiInputTextFlags_EnterReturnsTrue |
                                                   (password ? ImGuiInputTextFlags_Password : 0));
        ImGui::Dummy(ImVec2(0, 6));
        if (ov::action_button("OK", true, 120.f) || enter) {
            value = buf;
            result = 1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ov::action_button("Clear", false, 120.f)) {
            result = 2;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ov::action_button("Cancel", false, 120.f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    return result;
}

// A folder: the field, Browse (the OS folder picker; its answer lands in `buf` through
// HubModel::apply_pending_folder_pick), Clear and Done.
void overlay_path_dialog(HubModel& hub, SDL_Window* window, const char* id, const char* title, char* buf, size_t n,
                         FolderPickTarget target, bool* dirty, int install_index = -1) {
    namespace ov = retcomm::hub::overlay;
    if (!ImGui::IsPopupOpen(id)) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->Size.y * 0.28f), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowSize(ImVec2(std::min(720.f, vp->Size.x * 0.94f), 0.f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 150));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f, 14.f));
    const bool open = ImGui::BeginPopupModal(id, nullptr,
                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    if (!open) return;
    ImGui::TextUnformatted(title);
    ImGui::SetNextItemWidth(-1.f);
    if (hub_input_text("##path", buf, n)) *dirty = true;
    ImGui::Dummy(ImVec2(0, 6));
    bool busy = false;
    {
        std::lock_guard<std::mutex> lock(hub.folder_pick_mu);
        busy = hub.folder_pick_busy;
    }
    ImGui::BeginDisabled(busy);
    if (ov::action_button(busy ? "Waiting for the folder picker..." : "Browse...", true, 0.f)) {
        hub.folder_pick_install_index = install_index;
        begin_folder_pick(hub, window, target, buf);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ov::action_button("Clear", false, 0.f)) {
        buf[0] = '\0';
        *dirty = true;
    }
    ImGui::SameLine();
    if (ov::action_button("Done", false, 0.f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// A folder as a row: its path is the value; pressing opens the dialog.
void overlay_path_row(HubModel& hub, SDL_Window* window, const retcomm::hub::overlay::Metrics& m, const char* id,
                      const char* label, char* buf, size_t n, FolderPickTarget target, const char* description) {
    namespace ov = retcomm::hub::overlay;
    ImGui::PushID(id);
    if (ov::setting_row(m, "row", label, buf[0] ? std::string(buf) : std::string("not set"), description))
        ImGui::OpenPopup("##pd");
    overlay_path_dialog(hub, window, "##pd", label, buf, n, target, &hub.settings.dirty);
    ImGui::PopID();
}

// Library settings → Folders: each system's own game and BIOS folders, one row
// per folder with Add and Remove, as Install locations has. A row opens a
// dialog: the system, the folder, Browse, Remove, Done. The picker answers the
// row by id (HubModel::folder_pick_system_row).
void draw_system_folder_rows(HubModel& hub, SDL_Window* window, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    using retcomm::hub::SystemFolderRow;
    auto& st = hub.settings;
    auto& sf = st.system_folders;
    static char path_buf[2048];
    static bool path_active = false;
    int remove_id = 0;
    for (size_t i = 0; i < sf.rows.size(); ++i) {
        SystemFolderRow& row = sf.rows[i];
        ImGui::PushID(row.id);
        const std::string label = (row.platform.empty() ? std::string("(system)") : row.platform) +
                                  (row.bios ? "  BIOS" : "  games");
        if (ov::setting_row(m, "row", label.c_str(), row.path.empty() ? std::string("not set") : row.path,
                            "Tap to change the system or the folder, or remove it."))
            ImGui::OpenPopup("##sf");
        if (ImGui::IsPopupOpen("##sf")) {
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->Size.y * 0.2f), ImGuiCond_Always, ImVec2(0.5f, 0.f));
            ImGui::SetNextWindowSize(ImVec2(std::min(720.f, vp->Size.x * 0.94f), 0.f));
            ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
            ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 150));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f, 14.f));
            const bool open = ImGui::BeginPopupModal("##sf", nullptr,
                                                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
            if (open) {
                if (ImGui::IsWindowAppearing()) path_active = false;
                // A picker answer lands in the row; show it unless the field is being typed in.
                if (!path_active) copy_buf(path_buf, sizeof path_buf, row.path);
                ImGui::TextUnformatted("System");
                ImGui::SetNextItemWidth(-1.f);
                // The systems the launcher supports; a value set before (by hand or in
                // the config file) stays listed so opening the dialog never loses it.
                std::vector<std::string> plats = catalog_platforms(hub);
                if (!row.platform.empty() && std::find(plats.begin(), plats.end(), row.platform) == plats.end())
                    plats.insert(plats.begin(), row.platform);
                auto shown = [](const std::string& p) {
                    const std::string name = platform_display_name(p);
                    return name == p ? p : name + "  (" + p + ")";
                };
                const std::string preview = row.platform.empty() ? std::string("Choose a system") : shown(row.platform);
                if (ImGui::BeginCombo("##plat", preview.c_str())) {
                    for (const auto& p : plats) {
                        const bool sel = row.platform == p;
                        const std::string item = shown(p);
                        if (ImGui::Selectable(item.c_str(), sel) && !sel) {
                            row.platform = p;
                            sf.edited = true;
                            st.dirty = true;
                        }
                        if (sel) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
                ImGui::TextUnformatted(row.bios ? "BIOS folder" : "Game folder");
                ImGui::SetNextItemWidth(-1.f);
                if (hub_input_text("##path", path_buf, sizeof path_buf)) {
                    retcomm::hub::set_system_folder_path(sf, row.id, path_buf);
                    st.dirty = true;
                }
                path_active = ImGui::IsItemActive();
                ImGui::Dummy(ImVec2(0, 6));
                bool pick_busy = false;
                {
                    std::lock_guard<std::mutex> lock(hub.folder_pick_mu);
                    pick_busy = hub.folder_pick_busy;
                }
                ImGui::BeginDisabled(pick_busy);
                if (ov::action_button(pick_busy ? "Waiting for the folder picker..." : "Browse...", true, 0.f)) {
                    hub.folder_pick_system_row = row.id;
                    begin_folder_pick(hub, window, FolderPickTarget::SystemFolder, path_buf);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ov::action_button("Remove", false, 0.f)) {
                    remove_id = row.id;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ov::action_button("Done", false, 0.f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
        }
        ImGui::PopID();
    }
    if (remove_id && retcomm::hub::remove_system_folder_row(sf, remove_id)) st.dirty = true;
    if (ov::setting_row(m, "addgame", "Add a game folder", "Add",
                        "A folder of one system's games, anywhere on disk (for example psx: E:\\PS1).")) {
        retcomm::hub::add_system_folder_row(sf, "", false);
        st.dirty = true;
    }
    if (ov::setting_row(m, "addbios", "Add a BIOS folder", "Add", "A folder of one system's BIOS files.")) {
        retcomm::hub::add_system_folder_row(sf, "", true);
        st.dirty = true;
    }
}

// A short text kept in a fixed buffer, as a row and its dialog.
bool overlay_text_row(const retcomm::hub::overlay::Metrics& m, const char* id, const char* label, char* buf, size_t n,
                      const char* hint, const char* description, bool secret = false) {
    namespace ov = retcomm::hub::overlay;
    bool changed = false;
    ImGui::PushID(id);
    const std::string shown = buf[0] ? (secret ? std::string("set") : std::string(buf)) : std::string("not set");
    if (ov::setting_row(m, "row", label, shown, description)) ImGui::OpenPopup("##td");
    std::string v = buf;
    const int r = overlay_text_dialog("##td", label, v, hint, secret);
    if (r == 1) {
        copy_buf(buf, n, v);
        changed = true;
    } else if (r == 2) {
        buf[0] = '\0';
        changed = true;
    }
    ImGui::PopID();
    return changed;
}

// A question with a way out: true the frame the answer is yes. `extra` draws between
// the text and the buttons (the Uninstall confirmation types a word there).
bool overlay_confirm(const char* id, const char* title, const char* body, const char* yes_label, bool yes_enabled,
                     const std::function<void()>& extra = {}) {
    namespace ov = retcomm::hub::overlay;
    if (!ImGui::IsPopupOpen(id)) return false;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(700.f, vp->Size.x * 0.94f), 0.f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, vp->Size.y * 0.9f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 170));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.f, 16.f));
    const bool open = ImGui::BeginPopupModal(id, nullptr,
                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    bool yes = false;
    if (open) {
        ImGui::SetWindowFontScale(1.2f);
        ImGui::TextUnformatted(title);
        ImGui::SetWindowFontScale(1.f);
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextUnformatted(body);
        ImGui::PopTextWrapPos();
        if (extra) extra();
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::BeginDisabled(!yes_enabled);
        if (ov::action_button(yes_label, true, 0.f)) {
            yes = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ov::action_button("Cancel", false, 140.f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    return yes;
}

// The description of the row in focus.
void overlay_info_strip(float h) {
    namespace ov = retcomm::hub::overlay;
    const std::string& info = ov::row_info();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + h - 6.f), IM_COL32(0, 0, 0, 100), 12.f);
    dl->PushClipRect(p0, ImVec2(p0.x + w, p0.y + h - 6.f), true);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 0.92f, ImVec2(p0.x + 18.f, p0.y + 8.f),
                info.empty() ? IM_COL32(153, 163, 188, 255) : IM_COL32(201, 209, 228, 255),
                info.empty() ? "Select a setting to see what it does." : info.c_str(), nullptr, w - 36.f);
    dl->PopClipRect();
    ImGui::Dummy(ImVec2(w, h));
}

// A page of sections: a title, a rail of the sections, the open one beside it, and the
// strip. Left / Right cross between the rail and the rows (CoreNavHandoff).
void overlay_sections_page(HubModel& hub, const retcomm::hub::overlay::Metrics& m, const char* title,
                           const std::vector<std::string>& names, std::string& current,
                           const std::function<void(const std::string&)>& body) {
    namespace ov = retcomm::hub::overlay;
    ImGui::SetWindowFontScale(1.1f);
    ImGui::TextUnformatted(title);
    ImGui::SetWindowFontScale(1.f);
    ImGui::Dummy(ImVec2(0, 6));
    if (std::find(names.begin(), names.end(), current) == names.end()) current = names.empty() ? std::string() : names.front();
    const float info_h = 64.f;
    ImGui::BeginChild("##sp", ImVec2(0, std::max(100.f, ImGui::GetContentRegionAvail().y - info_h)), ImGuiChildFlags_NavFlattened);
    const float rail_w = m.compact ? 190.f : 236.f;
    ImGui::BeginChild("##sprail", ImVec2(rail_w, 0), ImGuiChildFlags_NavFlattened);
    for (const std::string& n : names) {
        const bool hit = ov::action_button(n.c_str(), n == current, rail_w - 4.f);
        if (g_core_nav.to_rail && n == current) {
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
            ImGui::SetNavCursorVisible(true);
            g_core_nav.to_rail = false;
        }
        if (hit && n != current) {
            current = n;
            ov::row_info_reset();
        }
        ImGui::Dummy(ImVec2(0, 2));
    }
    g_core_nav.to_rail = false;
    if (ImGui::IsWindowFocused() && nav_right_pressed()) g_core_nav.to_content = true;
    ImGui::EndChild();
    ImGui::SameLine(0, 16.f);
    ImGui::BeginChild("##sprows", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
    if (g_core_nav.to_content) {
        ImGui::SetKeyboardFocusHere();
        g_core_nav.to_content = false;
    }
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) && nav_left_pressed()) g_core_nav.to_rail = true;
    body(current);
    ImGui::EndChild();
    ImGui::EndChild();
    overlay_info_strip(info_h);
}

// A row that runs something; greyed while another job holds the worker.
bool overlay_action_row(const retcomm::hub::overlay::Metrics& m, const char* id, const char* label, const char* what,
                        const char* description, bool enabled = true) {
    return retcomm::hub::overlay::setting_row(m, id, label, what, description, enabled);
}

void draw_shell_library_settings(HubModel& hub, const Theme& th, SDL_Window* window,
                                 const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    (void)th;
    auto& st = hub.settings;
    static std::string section;
    std::vector<std::string> names{"Folders", "Install locations", "Folder names", "Behaviour", "Maintenance"};
#if !defined(__ANDROID__)
    names.push_back("Builds and caches");
#endif
    names.push_back("Danger zone");
    ImGui::BeginChild("##libset", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    if (ImGui::IsWindowAppearing()) ov::row_info_reset();
    overlay_sections_page(hub, m, "Library settings", names, section, [&](const std::string& sec) {
        const bool busy = hub.job_running.load();
        if (sec == "Folders") {
            overlay_path_row(hub, window, m, "rom", "ROM library", st.library_root, sizeof st.library_root,
                             FolderPickTarget::LibraryRoot,
                             "Where your ROMs live. Each platform has a folder of its own inside it.");
            overlay_path_row(hub, window, m, "bios", "BIOS", st.bios_root, sizeof st.bios_root,
                             FolderPickTarget::BiosRoot, "Where your BIOS dumps live.");
            overlay_path_row(hub, window, m, "saves", "Game saves", st.saves_root, sizeof st.saves_root,
                             FolderPickTarget::SavesRoot,
                             "Native SRAM / memory-card files (RomM sync and launch): each game gets "
                             "<platform>/<title id>/ here. Empty keeps saves inside each install.");
            if (overlay_text_row(m, "excl", "Excluded folders", st.exclude_dirs, sizeof st.exclude_dirs,
                                 "comma-separated folder names",
                                 "Folder names the scan skips, separated by commas."))
                st.dirty = true;
#if !defined(__ANDROID__)
            // Android's picker maps only some document trees (LauncherActivity), so
            // these rows wait for a later version there.
            overlay_group_label("Each system's own folders");
            ov::muted("Game and BIOS folders anywhere on disk, one system each. A scan walks them beside "
                      "the folders above; taking one out drops what was found only there.");
            draw_system_folder_rows(hub, window, m);
#endif
            overlay_group_label("Retro's own folder");
            ov::value_row(m, "root", "Retro data folder", hub.paths.data_dir.string());
            if (overlay_action_row(m, "openroot", "Open the data folder", "Open",
                                   "Toolchains, engines, installs and caches live here.")) {
                std::string err;
                if (!retcomm::open_path_in_file_manager(hub.paths.data_dir, &err))
                    hub.append_log("open data folder failed: " + err);
            }
            const bool env_pinned = hub.paths.root_source == retcomm::DataRootSource::Env ||
                                    hub.paths.root_source == retcomm::DataRootSource::Explicit;
            if (overlay_action_row(m, "chroot", "Change the data folder", "Change...",
                                   env_pinned ? "Pinned by an environment variable or --root for this launch; "
                                                "clear it to change the folder here."
                                              : "Moves or re-points Retro's whole data folder.",
                                   !env_pinned && !busy)) {
                hub.seed_data_root_input();
                hub.data_root_mode = retcomm::RootMigrationMode::Move;
                hub.show_data_root_dialog = true;
            }
            ov::muted("A relative path is read against the launcher's folder, so a setup copied to "
                      "another drive or machine needs no re-pointing.");
        } else if (sec == "Install locations") {
            ov::muted("Folders that hold installed games. The default is where Install puts a new game; "
                      "existing installs stay where they are.");
            for (int i = 0; i < static_cast<int>(st.install_roots.size()); ++i) {
                auto& row = st.install_roots[static_cast<size_t>(i)];
                ImGui::PushID(i);
                const std::string label = row.label[0] ? std::string(row.label) : "Location " + std::to_string(i + 1);
                const std::string value = (i == st.default_install_root_index ? std::string("default  \xC2\xB7  ") : std::string()) +
                                          (row.path[0] ? std::string(row.path) : std::string("not set"));
                if (ov::setting_row(m, "row", label.c_str(), value, "Tap to rename, re-point, make default or remove."))
                    ImGui::OpenPopup("##ir");
                if (ImGui::IsPopupOpen("##ir")) {
                    const ImGuiViewport* vp = ImGui::GetMainViewport();
                    ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->Size.y * 0.2f), ImGuiCond_Always, ImVec2(0.5f, 0.f));
                    ImGui::SetNextWindowSize(ImVec2(std::min(720.f, vp->Size.x * 0.94f), 0.f));
                    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
                    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 150));
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f, 14.f));
                    const bool open = ImGui::BeginPopupModal("##ir", nullptr,
                                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
                    ImGui::PopStyleVar(2);
                    ImGui::PopStyleColor(2);
                    if (open) {
                        ImGui::TextUnformatted("Name");
                        ImGui::SetNextItemWidth(-1.f);
                        if (hub_input_text("##label", row.label, sizeof row.label)) st.dirty = true;
                        ImGui::TextUnformatted("Folder");
                        ImGui::SetNextItemWidth(-1.f);
                        if (hub_input_text("##path", row.path, sizeof row.path)) st.dirty = true;
                        ImGui::Dummy(ImVec2(0, 6));
                        bool pick_busy = false;
                        {
                            std::lock_guard<std::mutex> lock(hub.folder_pick_mu);
                            pick_busy = hub.folder_pick_busy;
                        }
                        ImGui::BeginDisabled(pick_busy);
                        if (ov::action_button("Browse...", true, 0.f)) {
                            hub.folder_pick_install_index = i;
                            begin_folder_pick(hub, window, FolderPickTarget::InstallRoot, row.path);
                        }
                        ImGui::EndDisabled();
                        ImGui::SameLine();
                        if (ov::action_button("Make default", i == st.default_install_root_index, 0.f)) {
                            st.default_install_root_index = i;
                            st.dirty = true;
                        }
                        ImGui::SameLine();
                        bool removed = false;
                        if (ov::action_button("Remove", false, 0.f)) {
                            st.install_roots.erase(st.install_roots.begin() + i);
                            if (st.default_install_root_index >= static_cast<int>(st.install_roots.size()))
                                st.default_install_root_index = std::max(0, static_cast<int>(st.install_roots.size()) - 1);
                            else if (st.default_install_root_index > i)
                                --st.default_install_root_index;
                            st.dirty = true;
                            removed = true;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        if (ov::action_button("Done", false, 0.f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                        if (removed) {
                            ImGui::PopID();
                            break;
                        }
                    }
                }
                ImGui::PopID();
            }
            if (ov::setting_row(m, "addroot", "Add an install location", "Add", "For example an external drive.")) {
                hub.add_install_root_row();
                st.dirty = true;
            }
        } else if (sec == "Folder names") {
            ov::muted("Which folder under the library, BIOS and saves roots holds each platform "
                      "(for example psx -> ps, ps1). Most setups can leave the defaults.");
            for (int i = 0; i < static_cast<int>(st.platform_folders.size()); ++i) {
                auto& row = st.platform_folders[static_cast<size_t>(i)];
                ImGui::PushID(i);
                const std::string label = row.platform[0] ? std::string(row.platform) : "(new platform)";
                if (ov::setting_row(m, "row", label.c_str(), row.folders[0] ? std::string(row.folders) : std::string("not set"),
                                    "Tap to edit the platform and its folder names, or remove it."))
                    ImGui::OpenPopup("##pf");
                if (ImGui::IsPopupOpen("##pf")) {
                    const ImGuiViewport* vp = ImGui::GetMainViewport();
                    ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->Size.y * 0.25f), ImGuiCond_Always, ImVec2(0.5f, 0.f));
                    ImGui::SetNextWindowSize(ImVec2(std::min(680.f, vp->Size.x * 0.94f), 0.f));
                    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
                    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 150));
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f, 14.f));
                    const bool open = ImGui::BeginPopupModal("##pf", nullptr,
                                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
                    ImGui::PopStyleVar(2);
                    ImGui::PopStyleColor(2);
                    if (open) {
                        ImGui::TextUnformatted("Platform");
                        ImGui::SetNextItemWidth(-1.f);
                        if (hub_input_text("##plat", row.platform, sizeof row.platform)) st.dirty = true;
                        ImGui::TextUnformatted("Folder names, separated by commas");
                        ImGui::SetNextItemWidth(-1.f);
                        if (hub_input_text("##folders", row.folders, sizeof row.folders)) st.dirty = true;
                        ImGui::Dummy(ImVec2(0, 6));
                        bool removed = false;
                        if (ov::action_button("Remove", false, 0.f)) {
                            st.platform_folders.erase(st.platform_folders.begin() + i);
                            st.dirty = true;
                            removed = true;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        if (ov::action_button("Done", true, 0.f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                        if (removed) {
                            ImGui::PopID();
                            break;
                        }
                    }
                }
                ImGui::PopID();
            }
            if (ov::setting_row(m, "addplat", "Add a platform", "Add", "A catalog platform and the folder name(s) it uses.")) {
                hub.add_platform_folder_row();
                st.dirty = true;
            }
        } else if (sec == "Behaviour") {
            if (ov::toggle_row(m, "unowned", "Hide unowned catalog items", &st.filter_unsupported_titles,
                               "Hide catalog titles that have no ROM available, locally or (when scanned) on RomM. "
                               "Installed titles stay visible."))
                st.dirty = true;
            if (ov::toggle_row(m, "startup", "Check for updates on startup", &st.check_updates_on_startup,
                               "Check for catalog, launcher and game updates after the launcher starts. Off skips the "
                               "startup prompt; Updates still works."))
                st.dirty = true;
            if (ov::toggle_row(m, "autoscan", "Scan after a catalog update", &st.auto_scan_after_catalog_update,
                               "When the catalog adds titles, bind them to ROMs you already have and scan only the "
                               "affected platforms for anything still unmatched."))
                st.dirty = true;
            if (ov::toggle_row(m, "prelaunch", "Check for updates before a game starts", &st.check_updates_before_launch,
                               "Play asks GitHub for that title and asks before launching if a newer release exists."))
                st.dirty = true;
            struct ScaleChoice {
                const char* label;
                float value;
            };
            static const ScaleChoice kScales[] = {{"Auto (follow the display)", 0.f}, {"100%", 1.f}, {"125%", 1.25f},
                                                  {"150%", 1.5f}, {"175%", 1.75f}, {"200%", 2.f}, {"250%", 2.5f}, {"300%", 3.f}};
            int cur = -1;
            for (int i = 0; i < IM_ARRAYSIZE(kScales); ++i)
                if (std::fabs(st.ui_scale - kScales[i].value) < 0.005f) cur = i;
            char custom[32];
            std::snprintf(custom, sizeof custom, "%d%%", static_cast<int>(st.ui_scale * 100.f + 0.5f));
            if (ov::setting_row(m, "scale", "Interface scale", cur >= 0 ? kScales[cur].label : custom,
                                "Size of the launcher's text and controls. Applies as soon as you pick it; Save keeps it."))
                ov::open_picker("##scale");
            std::vector<ov::PickerChoice> choices;
            for (const ScaleChoice& c : kScales) choices.push_back({c.label, ""});
            const int pick = ov::picker(m, "##scale", "Interface scale", choices, cur);
            if (pick >= 0) {
                st.ui_scale = kScales[pick].value;
                st.dirty = true;
            }
            if (overlay_text_row(m, "token", "GitHub token", st.github_token, sizeof st.github_token, "ghp_...",
                                 "Optional. A personal access token for api.github.com when downloading release assets; "
                                 "version checks need none. GITHUB_TOKEN or GH_TOKEN in the environment overrides it.",
                                 /*secret=*/true))
                st.dirty = true;
        } else if (sec == "Maintenance") {
            if (overlay_action_row(m, "boxmiss", "Find missing boxart", "Run",
                                   "Download covers only for titles with no cached art.", !busy))
                hub.start_job(HubJob::FetchBoxart, {}, false);
            if (overlay_action_row(m, "boxall", "Resync all boxart", "Run",
                                   "Clear the cover cache and download every catalog title again (Libretro thumbnails, "
                                   "or RomM when Sync Boxart is on).",
                                   !busy))
                hub.start_job(HubJob::FetchBoxart, {}, true);
            if (overlay_action_row(m, "orphans", "Clean unlisted installs", "Review...",
                                   "Remove installs in apps/ that are no longer in the catalog.", !busy)) {
                const size_t n = hub.refresh_orphan_installs();
                if (n == 0) {
                    hub.set_status("No installs outside the catalog");
                    hub.append_log("Orphan scan: none");
                } else {
                    hub.orphan_prompt_pending.store(true);
                }
            }
            if (overlay_action_row(m, "oldrel", "Clean old update files", "Run",
                                   "Promote saves and config into the current release, then delete leftover "
                                   "releases/<old tag>/ folders.",
                                   !busy))
                hub.start_job(HubJob::CleanupOldReleases);
#if !defined(__ANDROID__)
        } else if (sec == "Builds and caches") {
            if (ov::toggle_row(m, "cleanbuild", "Clean build folders after an install", &st.auto_clean_build_dirs,
                               "Delete each title's src/current/build/ after a successful local build to free disk "
                               "space. Off keeps incremental builds fast."))
                st.dirty = true;
            if (ov::toggle_row(m, "autogc", "Prune shared caches after builds", &st.auto_gc_caches,
                               "Keep a few recent toolchain and SDK versions, drop unreferenced engine pins, old release "
                               "downloads and idle build folders. ccache has a size cap."))
                st.dirty = true;
            auto stepper = [&](const char* id, const char* label, int* v, int lo, int hi, const char* desc) {
                int x = *v;
                if (ov::stepper_row(m, id, label, &x, lo, hi, 1, "", desc)) {
                    *v = x;
                    st.dirty = true;
                }
            };
            stepper("kt", "Toolchain versions to keep", &st.keep_toolchain_versions, 1, 20, "Older ones are pruned.");
            stepper("ks", "SDK versions to keep", &st.keep_sdk_versions, 1, 20, "Older ones are pruned.");
            stepper("ke", "Orphan engine pins to keep", &st.keep_orphan_engine_pins, 0, 50, "Pins no title references.");
            stepper("kd", "Days to keep idle build folders", &st.idle_build_keep_days, 0, 365, "Idle longer is pruned.");
            stepper("kc", "ccache size limit (GiB)", &st.ccache_max_gb, 0, 200, "0 turns the cap off.");
            {
                const std::string jobs_desc =
                    "Compilers run at once during a local build. 0 = automatic (" +
                    std::to_string(retcomm::effective_build_jobs(0)) + " on this PC, half its CPU threads).";
                stepper("kj", "Build jobs", &st.build_jobs, 0, 256, jobs_desc.c_str());
            }
            if (overlay_action_row(m, "prune", "Prune shared caches now", "Run",
                                   "The same pruning as after a build. Never deletes Play binaries or generated game C.", !busy))
                hub.start_job(HubJob::CleanupSharedCaches);
            if (overlay_action_row(m, "cmake", "Clean all build folders", "Run",
                                   "Delete cmake build/ trees under every install's src/. The next update reconfigures from scratch.",
                                   !busy))
                hub.start_job(HubJob::CleanupCmakeBuildDirs);
#endif
        } else if (sec == "Danger zone") {
            ov::banner("These cannot be undone.");
            if (overlay_action_row(m, "delall", "Delete all apps and save data", "Delete...",
                                   "Removes every installed game, managed saves, in-install saves and config, and platform "
                                   "settings. Library ROMs and BIOS dumps are kept.",
                                   !busy))
                ImGui::OpenPopup("##delall");
            if (overlay_action_row(m, "reset", "Hard reset library settings", "Reset...",
                                   "Wipes library paths, scan databases and RomM sync settings, then restarts into the "
                                   "first-time setup. Installed games, ROMs and BIOS dumps are not deleted.",
                                   !busy))
                ImGui::OpenPopup("##hardreset");
            if (overlay_action_row(m, "uninstall", "Uninstall Retro", "Uninstall...",
                                   "Removes Retro entirely: the data folder with every game, save, toolchain and cache, and "
                                   "the launcher. Your ROM and BIOS folders are kept.",
                                   !busy)) {
                hub.refresh_uninstall_plan();
                hub.uninstall_confirm[0] = '\0';
                ImGui::OpenPopup("##uninstall");
            }
            if (overlay_confirm("##delall", "Delete everything?",
                                "Delete all app installations and clean up save and config data?\n\n"
                                "- Every title under the install locations\n"
                                "- Managed files under the game saves folder\n"
                                "- Preserved install saves and config, and platform settings\n\n"
                                "ROM library and BIOS folders are not deleted.",
                                "Yes, delete everything", !busy))
                hub.start_job(HubJob::DeleteAllAppsAndSaves);
            if (overlay_confirm("##hardreset", "Retro will restart into first-time setup",
                                "- Deletes config.json (library, BIOS and saves folders, RomM sync)\n"
                                "- Clears the library, BIOS and RomM indexes\n"
                                "- Clears the setup-completed marker\n\n"
                                "Installed apps, ROM files and BIOS dumps stay on disk.",
                                "Yes, reset and restart", !busy))
                hub.start_job(HubJob::HardResetLibrarySettings);
            const bool typed = std::string(hub.uninstall_confirm) == "UNINSTALL";
            if (overlay_confirm(
                    "##uninstall", "This deletes Retro and everything it stores",
                    "Deleted for good:\n- Every installed game, managed save, toolchain, engine and cache\n"
                    "- Library, BIOS and RomM settings and every scan database\n- The launcher itself\n\n"
                    "Kept: your ROM library folder and BIOS folder, and any install location outside the Retro data folder.",
                    "Yes, uninstall Retro", !busy && typed, [&] {
                        ImGui::Dummy(ImVec2(0, 4));
                        ImGui::TextUnformatted("Folders that will be deleted:");
                        for (const auto& p : hub.uninstall_plan.data_paths) ImGui::BulletText("%s", p.string().c_str());
                        if (!hub.uninstall_plan.app_note.empty())
                            ImGui::Text("The app: %s", hub.uninstall_plan.app_note.c_str());
                        ImGui::Dummy(ImVec2(0, 6));
                        ImGui::TextUnformatted("Type UNINSTALL to confirm:");
                        ImGui::SetNextItemWidth(260.f);
                        hub_input_text("##uninstall_confirm", hub.uninstall_confirm, sizeof hub.uninstall_confirm);
                    }))
                hub.start_job(HubJob::UninstallEverything);
        }
    });
    ImGui::EndChild();
}

void draw_shell_romm_settings(HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    (void)th;
    auto& rs = hub.romm_settings;
    ImGui::BeginChild("##rommset", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    if (ImGui::IsWindowAppearing()) ov::row_info_reset();
    ImGui::SetWindowFontScale(1.1f);
    ImGui::TextUnformatted("RomM sync");
    ImGui::SetWindowFontScale(1.f);
    ov::muted("Connect to a RomM instance. Use a Client API Token from RomM > Administration > Client API Tokens; "
              "no username or password is needed here.");
    ImGui::Dummy(ImVec2(0, 6));
    const float info_h = 64.f;
    ImGui::BeginChild("##rommrows", ImVec2(0, std::max(100.f, ImGui::GetContentRegionAvail().y - info_h)),
                      ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));
    if (overlay_text_row(m, "url", "Instance URL", rs.base_url, sizeof rs.base_url, "https://romm.example.com",
                         "The address of your RomM server."))
        rs.dirty = true;
    if (overlay_text_row(m, "key", "Client API key", rs.api_token, sizeof rs.api_token, "rmm_...",
                         "A Client API Token (Bearer rmm_...). Stored in the launcher's config.", /*secret=*/true))
        rs.dirty = true;
    if (ov::toggle_row(m, "boxart", "Sync boxart", &rs.sync_boxart,
                       "On: every cover comes from RomM (needs the URL and key). Off: covers come from Libretro's "
                       "Named_Boxarts."))
        rs.dirty = true;
    ov::value_row(m, "status", "Status",
                  hub.cfg.romm.enabled() ? "Configured: " + hub.cfg.romm.base_url : std::string("Not configured"));
    ov::muted("Matching happens on demand during Install. Turn on Sync boxart, then use Find missing boxart in Library "
              "settings to refresh covers.");
    ImGui::EndChild();
    overlay_info_strip(info_h);
    ImGui::EndChild();
}

// "Install ready games" (Library → Add Files → Install): every game with a
// matched ROM file and no install, a checkbox each, one install location, then
// one queued Install per ticked game. The running and finished batches show
// below with Cancel / Dismiss. No modal is raised while a batch runs.
void draw_ready_games_modal(HubModel& hub) {
    namespace hb = retcomm::hub;
    if (!ImGui::IsPopupOpen("##readygames")) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->GetCenter().x, vp->Size.y * 0.08f), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowSize(ImVec2(std::min(760.f, vp->Size.x * 0.94f), vp->Size.y * 0.84f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, IM_COL32(8, 10, 14, 250));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 150));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f, 14.f));
    const bool open = ImGui::BeginPopupModal("##readygames", nullptr,
                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    if (!open) return;

    auto& rg = hub.ready_games;
    ImGui::TextUnformatted("Install ready games");
    ImGui::TextDisabled("Games with a matched ROM and no install yet. Ticked games install one after another.");
    ImGui::Dummy(ImVec2(0, 4));

    int ticked = 0;
    for (char c : hub.ready_selected) ticked += c ? 1 : 0;
    if (ImGui::Button("Select all"))
        std::fill(hub.ready_selected.begin(), hub.ready_selected.end(), 1);
    ImGui::SameLine();
    if (ImGui::Button("Select none"))
        std::fill(hub.ready_selected.begin(), hub.ready_selected.end(), 0);
    ImGui::SameLine();
    ImGui::Text("%d of %d ticked", ticked, static_cast<int>(rg.games.size()));

    const auto roots = retcomm::effective_install_roots(hub.cfg, hub.paths);
    if (hub.ready_root_index < 0 || hub.ready_root_index >= static_cast<int>(roots.size()))
        hub.ready_root_index = 0;
    if (roots.size() > 1) {
        std::vector<std::string> labels;
        for (const auto& r : roots) labels.push_back((r.label.empty() ? r.path.filename().string() : r.label) +
                                                     "  (" + r.path.string() + ")");
        ImGui::SetNextItemWidth(-1.f);
        if (ImGui::BeginCombo("##readyroot", labels[static_cast<size_t>(hub.ready_root_index)].c_str())) {
            for (int i = 0; i < static_cast<int>(labels.size()); ++i)
                if (ImGui::Selectable(labels[static_cast<size_t>(i)].c_str(), i == hub.ready_root_index))
                    hub.ready_root_index = i;
            ImGui::EndCombo();
        }
    } else if (!roots.empty()) {
        ImGui::TextDisabled("Install location: %s", roots.front().path.string().c_str());
    }

    const auto batches = hub.install_batches_snapshot();
    const float batches_h = batches.empty() ? 0.f : std::min(220.f, 70.f + 60.f * static_cast<float>(batches.size()));
    const float list_h = ImGui::GetContentRegionAvail().y - batches_h - ImGui::GetFrameHeightWithSpacing() * 2.f;
    ImGui::BeginChild("##readylist", ImVec2(0, std::max(80.f, list_h)), ImGuiChildFlags_Borders);
    if (rg.games.empty()) ImGui::TextDisabled("No game is ready: scan your library, or every matched game is installed.");
    for (size_t i = 0; i < rg.games.size(); ++i) {
        bool on = hub.ready_selected[i] != 0;
        const std::string label = rg.games[i].name + "  [" + platform_display_name(rg.games[i].platform) + "]##" + rg.games[i].id;
        if (ImGui::Checkbox(label.c_str(), &on)) hub.ready_selected[i] = on ? 1 : 0;
    }
    if (!rg.left_out.empty()) {
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::TextDisabled("Left out (%d):", static_cast<int>(rg.left_out.size()));
        for (const auto& [name, why] : rg.left_out) ImGui::TextDisabled("  %s: %s", name.c_str(), why.c_str());
    }
    ImGui::EndChild();

    if (!batches.empty()) {
        ImGui::BeginChild("##readybatches", ImVec2(0, batches_h), ImGuiChildFlags_Borders);
        for (const auto& b : batches) {
            ImGui::PushID(b.id);
            const size_t done = b.members.size() - b.count(hb::BatchState::Waiting) - b.count(hb::BatchState::Running);
            ImGui::Text("Batch %d: %zu of %zu done", b.id, done, b.members.size());
            ImGui::SameLine();
            if (!b.finished()) {
                if (ImGui::SmallButton("Cancel waiting")) hub.cancel_install_batch(b.id);
            } else if (ImGui::SmallButton("Dismiss")) {
                hub.dismiss_install_batch(b.id);
            }
            ImGui::TextWrapped("%s", b.summary().c_str());
            ImGui::PopID();
        }
        ImGui::EndChild();
    }

    ImGui::BeginDisabled(ticked == 0 || roots.empty());
    if (ImGui::Button(("Install " + std::to_string(ticked) + " game" + (ticked == 1 ? "" : "s")).c_str())) {
        std::vector<std::string> ids;
        for (size_t i = 0; i < rg.games.size(); ++i)
            if (hub.ready_selected[i]) ids.push_back(rg.games[i].id);
        hub.queue_install_batch(ids, roots[static_cast<size_t>(hub.ready_root_index)].path);
        hub.refresh_ready_games(); // queued titles stay listed until installed; a second click adds nothing
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void draw_shell_add_files(HubModel& hub, const Theme& th, SDL_Window* window, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    (void)th;
    const bool busy = hub.job_running.load();
    bool file_busy = false;
    {
        std::lock_guard<std::mutex> lock(hub.file_pick_mu);
        file_busy = hub.file_pick_busy;
    }
    const std::vector<std::string> plats = catalog_platforms(hub);
    if (!hub.library_import_platform.empty() &&
        std::find(plats.begin(), plats.end(), hub.library_import_platform) == plats.end())
        hub.library_import_platform.clear();
    if (!hub.scans_platform_filter.empty() &&
        std::find(plats.begin(), plats.end(), hub.scans_platform_filter) == plats.end())
        hub.scans_platform_filter.clear();

    ImGui::BeginChild("##addfiles", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    if (ImGui::IsWindowAppearing()) ov::row_info_reset();
    ImGui::SetWindowFontScale(1.1f);
    ImGui::TextUnformatted("Add / scan files");
    ImGui::SetWindowFontScale(1.f);
    ImGui::Dummy(ImVec2(0, 6));
    const float info_h = 64.f;
    ImGui::BeginChild("##afrows", ImVec2(0, std::max(100.f, ImGui::GetContentRegionAvail().y - info_h)),
                      ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));

    overlay_group_label("Add files");
    {
        const std::string shown = hub.library_import_platform.empty() ? std::string("choose a platform")
                                                                       : std::string(platform_display_name(hub.library_import_platform));
        if (ov::setting_row(m, "plat", "Platform", shown,
                            "The platform the next import is for. Imports are copied into the library folders set "
                            "in Library settings, then new files are scanned.",
                            !(file_busy || busy)))
            ov::open_picker("##implat");
        std::vector<ov::PickerChoice> choices;
        int cur = -1;
        for (size_t i = 0; i < plats.size(); ++i) {
            choices.push_back({platform_display_name(plats[i]), ""});
            if (plats[i] == hub.library_import_platform) cur = static_cast<int>(i);
        }
        const int pick = ov::picker(m, "##implat", "Platform", choices, cur);
        if (pick >= 0) hub.library_import_platform = plats[static_cast<size_t>(pick)];
    }
    const bool plat_ok = !hub.library_import_platform.empty();
    if (ov::setting_row(m, "rom", "Import ROMs", "Choose files...",
                        "Copies ROMs into your library. For multi-track discs, select the .cue and .bin tracks "
                        "together.",
                        plat_ok && !file_busy && !busy)) {
        const auto exts = rom_exts_for_platform(hub.catalog, hub.library_import_platform);
        begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportRom, hub.library_import_platform, "ROM files", exts,
                        /*allow_many=*/true);
    }
    if (ov::setting_row(m, "save", "Import a save file", "Choose a file...",
                        "Copies a save into the saves folder for this platform.", plat_ok && !file_busy && !busy)) {
        const auto exts = save_exts_for_platform(hub.catalog, hub.library_import_platform);
        begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportSave, hub.library_import_platform, "Save files", exts,
                        /*allow_many=*/false);
    }
    if (ov::setting_row(m, "bios", "Import a BIOS", "Choose a file...", "Copies a BIOS dump into the BIOS folder.",
                        plat_ok && !file_busy && !busy)) {
        const auto exts = bios_exts_for_platform(hub.library_import_platform);
        begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportBios, hub.library_import_platform, "BIOS files", exts,
                        /*allow_many=*/false);
    }
    if (ov::setting_row(m, "title", "Install a title (.zip)", "Choose a file...",
                        "A title bundle (title.json with its core and game package) installs a game that runs through a core. "
                        "It does not depend on the platform above.",
                        !file_busy && !busy))
        begin_file_pick(hub, window, retcomm::hub::FilePickKind::InstallTitle, std::string(), "Title bundles", {"zip"},
                        /*allow_many=*/false);

    overlay_group_label("Scan");
    {
        const std::string& filt = hub.scans_platform_filter;
        const std::string shown = filt.empty() ? std::string("All platforms") : std::string(platform_display_name(filt));
        if (ov::setting_row(m, "scope", "Scan scope", shown,
                            "For files you already placed in your folders, or to drop entries whose files are gone.",
                            !file_busy))
            ov::open_picker("##scanscope");
        std::vector<ov::PickerChoice> choices{{"All platforms", ""}};
        int cur = filt.empty() ? 0 : -1;
        for (size_t i = 0; i < plats.size(); ++i) {
            choices.push_back({platform_display_name(plats[i]), ""});
            if (plats[i] == filt) cur = static_cast<int>(i) + 1;
        }
        const int pick = ov::picker(m, "##scanscope", "Scan scope", choices, cur);
        if (pick == 0) hub.scans_platform_filter.clear();
        else if (pick > 0) hub.scans_platform_filter = plats[static_cast<size_t>(pick - 1)];
    }
    const std::string& filt = hub.scans_platform_filter;
    const bool any_queued = hub.has_queued_scan();
    auto active = [&](HubJob j) { return busy && hub.job == j && hub.job_platform_filter == filt; };
    auto label_of = [&](HubJob j, const char* idle) -> std::string {
        if (active(j)) return "Working...";
        if (hub.is_job_queued(j, {}, filt)) return "Queued";
        return busy ? std::string("Queue") : std::string(idle);
    };
    if (ov::setting_row(m, "scan", "Scan new files", label_of(HubJob::ScanRoms, "Run"),
                        "Hashes files you added and binds them to catalog titles.",
                        !(file_busy || active(HubJob::ScanRoms) || any_queued))) {
        hub.pending_scan_missing_rom_id.clear();
        hub.start_job(HubJob::ScanRoms);
    }
    if (ov::setting_row(m, "purge", "Clean missing files", label_of(HubJob::PurgeMissingFiles, "Run"),
                        "Drops library entries whose files no longer exist.",
                        !(file_busy || active(HubJob::PurgeMissingFiles) || any_queued)))
        hub.start_job(HubJob::PurgeMissingFiles);
    if (ov::setting_row(m, "full", "Full rebuild of the index", label_of(HubJob::FullScanRoms, "Rebuild..."),
                        "Re-hash every ROM and BIOS candidate and rebuild the index from scratch. On a large collection "
                        "this takes many minutes.",
                        !(file_busy || active(HubJob::FullScanRoms) || any_queued)))
        ImGui::OpenPopup("##fullrebuild");
    if (overlay_confirm("##fullrebuild", "Rebuild the index?",
                        filt.empty()
                            ? "Re-hash every ROM and BIOS candidate and rebuild the indexes from scratch. On a large "
                              "collection this often takes many minutes and keeps the worker busy until it finishes."
                            : "Re-hash every ROM and BIOS candidate for this platform and rebuild its index from scratch. "
                              "Other platforms are left alone.",
                        "Rebuild", !(active(HubJob::FullScanRoms) || any_queued))) {
        hub.pending_scan_missing_rom_id.clear();
        hub.start_job(HubJob::FullScanRoms);
    }
    overlay_group_label("Install");
    if (ov::setting_row(m, "ready", "Install ready games", "Choose...",
                        "Every game with a matched ROM and no install yet. Tick the ones you want and they install one "
                        "after another into one install location.",
                        !file_busy)) {
        hub.refresh_ready_games();
        ImGui::OpenPopup("##readygames");
    }
    draw_ready_games_modal(hub);
    ImGui::EndChild();
    overlay_info_strip(info_h);
    ImGui::EndChild();
}

// B (or Back) on the core page: out of the open scene, then out of the section,
// then the page itself closes (the caller). True when this stepped back.
bool core_settings_step_back(HubModel& hub) {
    CoreSettingsPage& p = core_settings_page();
    if (!hub.show_core_settings || !retcomm::hub::overlay::enabled()) return false;
    if (p.hk_cap >= 0) {
        p.hk_cap = -1; // waiting for a hotkey: B gives up on that, not on the page
        return true;
    }
    if (p.cap_target >= 0 && !p.bind_all) {
        cancel_core_capture(p); // waiting for a button: B gives up on that, not on the page
        return true;
    }
    if (p.configuring >= 0 && !p.bind_all) {
        p.cfg_backup_seat = -1; // the buttons were saved as they changed
        p.configuring = -1;
        return true;
    }
    if (p.configuring >= 0) {
        cancel_core_capture(p);
        p.input = p.cfg_backup;
        p.cfg_backup_seat = -1;
        p.configuring = -1;
        p.bind_all = false;
        return true;
    }
    if (p.file_pick != 0) {
        p.file_pick = 0;
        return true;
    }
    if (p.section == "Accessories" && p.acc_seat >= 0) {
        p.acc_seat = -1;
        retcomm::hub::overlay::row_info_reset();
        return true;
    }
    if (!p.global_only && !p.section.empty()) {
        p.section.clear();
        retcomm::hub::overlay::row_info_reset();
        return true;
    }
    return false;
}


// Controls and Accessories are saved the moment they change: no Save, no Cancel.
void core_autosave_input(HubModel& hub, CoreSettingsPage& p) {
    if (p.global_only) return;
    if (!(p.configuring >= 0 || p.section == "Controls" || p.section == "Accessories")) return;
    if (p.input == p.input_saved) return;
    if (p.cap_target >= 0 || p.bind_all) return; // mid-capture: after it lands
    std::string err;
    if (retcomm::hub::save_platform_input(hub.paths.data_dir, p.platform, p.input, &err)) {
        p.input_saved = p.input;
    } else {
        hub.append_log(p.platform + " controls not saved: " + err);
        p.status = "Save failed: " + err;
    }
}

// The page. `standalone` is Direct mode, where nothing else carries the
// header's Save / Cancel, so the footer is the only place they live.
void draw_core_settings_panel(HubModel& hub, const Theme& th, BoxartCache& boxart) {
    CoreSettingsPage& p = core_settings_page();
    tick_core_settings(hub);

    // In the overlay shell the body is already the panel, so no border of its own.
    const bool in_shell = retcomm::hub::overlay::enabled();
    ImGui::BeginChild("core_settings", ImVec2(0, 0),
                      in_shell ? ImGuiChildFlags_NavFlattened : ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (in_shell) {
        // The Controls scene (one controller's buttons) takes the whole page; else
        // the core page with its sections.
        if (p.configuring >= 0 && p.bind_all)
            draw_bind_all_scene(p, th, retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size), boxart);
        else if (p.configuring >= 0) draw_core_configure_modal(p, th, boxart);
        else draw_core_page_overlay(hub, p, th, retcomm::hub::overlay::metrics(ImGui::GetMainViewport()->Size), boxart);
        core_autosave_input(hub, p);
        ImGui::EndChild();
        return;
    }
    // Direct mode has no header above the page, so it keeps its own title and
    // description; in the library the header carries the title and the switch.
    if (p.direct) {
    std::string title = p.desc.ok ? p.desc.core_id : std::string(platform_display_name(p.platform));
        for (char& c : title) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::Text("%s %s", title.c_str(), p.developer_page ? "DEVELOPER" : "SETTINGS");
        ImGui::PopStyleColor();
    
        constexpr float kTabW = 110.f;
        {
            const float right = ImGui::GetWindowContentRegionMax().x;
            // Direct mode has no tab switch (its home page opens either tab); a
            // local build has the Developer page there instead.
            const bool dev_button = p.direct && kLocalBuild && p.allow_developer;
            const bool top_button = !p.direct || dev_button;
            const float wrap_x = top_button ? right - kTabW - 12.f : right;
            const float desc_y = ImGui::GetCursorPosY();
            ImGui::PushTextWrapPos(wrap_x);
            if (p.developer_page) {
                ImGui::TextWrapped(
                    "Options the core marks as developer-only: diagnostics, and the engine's policy "
                    "knobs. Leave them alone to play; an unset knob is the engine's own default. "
                    "Saved with the rest of %s's settings.",
                    (p.title_name.empty() ? p.title_key : p.title_name).c_str());
            } else if (p.gamepads_tab) {
                ImGui::TextWrapped(
                    "Controller seats for every %s title, here and in the library. Saved to "
                    "input.ini; the next game started reads them.",
                    platform_display_name(p.platform));
            } else {
                std::string from;
                if (p.desc_ready && p.desc.ok)
                    from = " Declared by " + p.desc.core_id + " " + p.desc.core_version +
                           (p.desc.cached ? " (remembered from an earlier run)." : ".");
                if (p.direct)
                    ImGui::TextWrapped(
                        "What the core says it can be told when %s starts, as this title's "
                        "settings file holds them. A --opt on the command line wins over it.%s",
                        (p.title_name.empty() ? p.title_key : p.title_name).c_str(), from.c_str());
                else
                    ImGui::TextWrapped(
                        "What the core says it can be told when a game starts. Every %s title reads "
                        "these; a title can override them, and a --opt on the command line wins over "
                        "both.%s",
                        platform_display_name(p.platform), from.c_str());
            }
            ImGui::PopTextWrapPos();
            if (dev_button) {
                ImGui::SameLine();
                ImGui::SetCursorPosY(desc_y);
                ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - kTabW));
                if (good_button(p.developer_page ? "Back" : "Developer", th, ImVec2(kTabW, 0))) {
                    p.developer_page = !p.developer_page;
                    p.configuring = -1;
                    cancel_core_capture(p);
                }
            }
        }
        ImGui::Separator();
    }

    // Which layer the System tab edits, when the page was opened for a title.
    if ((p.developer_page || !p.gamepads_tab) && !p.title_key.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.text_muted, "Applies to");
        ImGui::SameLine();
        const std::string all = std::string("All ") + platform_display_name(p.platform) + " titles";
        const std::string one = (p.title_name.empty() ? p.title_key : p.title_name) + " only";
        if (in_shell) {
            namespace ov = retcomm::hub::overlay;
            if (ov::action_button(all.c_str(), !p.title_scope)) p.title_scope = false;
            ImGui::SameLine();
            if (ov::action_button(one.c_str(), p.title_scope)) p.title_scope = true;
        } else {
        if (!p.direct) {
            if (p.title_scope ? ImGui::Button(all.c_str()) : accent_button(all.c_str(), th))
                p.title_scope = false;
            ImGui::SameLine();
        }
        if (p.title_scope ? accent_button(one.c_str(), th) : ImGui::Button(one.c_str()))
            p.title_scope = true;
        }
        if (p.title_scope) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(th.text_muted, "%zu overridden",
                               p.title_opts.size() + p.disp_title.size());
        }
    }

    const float footer_h = ImGui::GetFrameHeight() + (in_shell ? 48.f : 24.f);
    const float panel_h = std::max(120.f, ImGui::GetContentRegionAvail().y - footer_h);
    if (p.developer_page) draw_core_developer_page(hub, p, th, panel_h);
    else if (p.gamepads_tab) draw_core_gamepads_tab(hub, p, th, panel_h, boxart);
    else draw_core_system_tab(hub, p, th, panel_h);

    // Footer: Reset to Default on the left, Cancel then Save on the right.
    ImGui::Dummy(ImVec2(0, 12));
    const float footer_y = ImGui::GetCursorPosY();
    const float kResetW = padded_button_width("Reset to Default");
    constexpr float kCancelW = 120.f, kSaveW = 160.f;
    if (in_shell ? retcomm::hub::overlay::action_button("Reset to Default", false, kResetW + 24.f)
                 : ImGui::Button("Reset to Default", ImVec2(kResetW, 0))) {
        cancel_core_capture(p);
        if (p.gamepads_tab && !p.developer_page) {
            const auto seats = p.input.seats;
            p.input = retcomm::hub::PlatformInput{};
            p.input.seats = seats;
        } else {
            // This page's options only: the System tab's player options (and
            // keys no longer declared) and the hub's display rows, or the
            // Developer page's.
            if (!p.developer_page) (p.title_scope ? p.disp_title : p.disp_plat).clear();
            std::map<std::string, std::string>& layer = p.title_scope ? p.title_opts : p.plat_opts;
            for (auto it = layer.begin(); it != layer.end();) {
                const auto decl = std::find_if(
                    p.desc.options.begin(), p.desc.options.end(),
                    [&](const retcomm::hub::CoreOptionDecl& o) { return o.key == it->first; });
                const bool developer = decl != p.desc.options.end() && decl->developer;
                if (developer == p.developer_page) it = layer.erase(it);
                else ++it;
            }
        }
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip(p.gamepads_tab && !p.developer_page
                              ? "Every seat's maps and the deadzone back to the defaults.\n"
                                "Seat assignments are left unchanged."
                              : (p.developer_page ? "Every developer option back to its default."
                                                  : "Every option on this page back to its default."));
    }
    if (p.dirty()) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(th.warn, "unsaved changes");
    }
    const float footer_gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetCursorPos(ImVec2(
        ImGui::GetWindowContentRegionMax().x - kSaveW - footer_gap - kCancelW, footer_y));
    if (in_shell ? retcomm::hub::overlay::action_button("Cancel", false, kCancelW)
                 : ImGui::Button("Cancel", ImVec2(kCancelW, 0)))
        close_core_settings(hub);
    ImGui::SameLine(0.f, footer_gap);
    if (in_shell ? retcomm::hub::overlay::action_button("Save", true, kSaveW)
                 : accent_button("Save", th, ImVec2(kSaveW, 0))) {
        std::string err;
        if (!save_core_settings(hub, &err)) {
            hub.append_log(p.platform + " settings save failed: " + err);
            p.status = "Save failed: " + err;
        } else {
            hub.show_toast("Saved!");
            close_core_settings(hub);
        }
    }
    ImGui::EndChild();
}

bool core_settings_dirty() { return core_settings_page().dirty(); }

// A binding is waiting for a press: the pad is the capture's, not the UI's.
// Opened from the Settings tab for the launcher's own play settings (no core).
bool core_settings_is_global() { return core_settings_page().global_only; }

bool pad_capture_active() {
    const CoreSettingsPage& p = core_settings_page();
    return p.cap_target >= 0 || p.hk_cap >= 0;
}

std::string core_settings_header_title() {
    const CoreSettingsPage& p = core_settings_page();
    const std::string name = p.desc.ok ? p.desc.core_id : std::string(platform_display_name(p.platform));
    return name + (p.developer_page ? " Developer" : " Settings");
}

const char* core_settings_switch_label() {
    const CoreSettingsPage& p = core_settings_page();
    if (p.direct || p.developer_page) return nullptr;
    if (p.configuring >= 0 && retcomm::hub::overlay::enabled()) return nullptr;
    return p.gamepads_tab ? "System" : "Gamepads";
}

void core_settings_switch() {
    CoreSettingsPage& p = core_settings_page();
    if (p.gamepads_tab) {
        p.gamepads_tab = false;
        p.configuring = -1;
        cancel_core_capture(p);
    } else {
        p.gamepads_tab = true;
    }
}

// The library's way in: the platform header's Configure, with the title when
// it was pressed on a title's page.
void open_core_settings_for_library(HubModel& hub, const std::string& platform,
                                    const TitleRow* row) {
    open_core_settings(hub, platform, row ? row->id : std::string(),
                       row ? row->name : std::string(), {}, {});
}

// The launcher's own play settings (hotkeys, FPS, volume) on the core page's
// machinery: no core is asked for anything, and only play.ini is written.
void open_global_settings(HubModel& hub, const char* section) {
    open_core_settings(hub, "n64", {}, {}, {}, {});
    CoreSettingsPage& p = core_settings_page();
    p.global_only = true;
    p.section = section;
    p.desc_ready = true;
    p.describing = {};
}

// ---- a game's "All options", in rows ----------------------------------------------

// Everything the old title page put in its actions column, as the shell's rows: the
// main page holds the day-to-day choices, and three pages go deeper (saves, game
// data, texture packs). B steps out of those, then back to the game page.
void draw_shell_title_options(HubModel& hub, const Theme& th, SDL_Window* window,
                              const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    TitleRow row;
    bool have = false;
    {
        std::lock_guard<std::mutex> lock(hub.mu);
        have = hub.selected >= 0 && hub.selected < static_cast<int>(hub.rows.size());
        if (have) row = hub.rows[static_cast<size_t>(hub.selected)];
    }
    if (!have) {
        g_detail_all = false;
        go_back_to_titles(hub);
        return;
    }
    static std::string last_id;
    if (last_id != row.id) {
        last_id = row.id;
        g_opt_sub = 0;
        ov::row_info_reset();
    }
    const bool job_busy = hub.job_running.load();
    const bool install_op = job_busy && retcomm::hub::hub_job_is_install(hub.job);
    const bool this_busy = job_busy && hub.job_title_id == row.id;
    constexpr float info_h = 64.f;

    ImGui::BeginChild("##topts", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    if (ImGui::IsWindowAppearing()) ov::row_info_reset();
    {
        static const char* kSubs[] = {"", "Saves", "Game data", "Texture packs"};
        ImGui::SetWindowFontScale(1.1f);
        ImGui::TextColored(ImVec4(0.60f, 0.64f, 0.74f, 1.f), "%s  >  ", row.name.c_str());
        ImGui::SameLine(0, 0);
        ImGui::TextUnformatted(g_opt_sub == 0 ? "All options" : kSubs[g_opt_sub]);
        ImGui::SetWindowFontScale(1.f);
        ImGui::Dummy(ImVec2(0, 4));
    }
    ImGui::BeginChild("##toptsrows", ImVec2(0, -info_h), ImGuiChildFlags_NavFlattened, page_wheel_flags(hub));

    auto slot_label = [&](int index, bool card2) -> std::string {
        if (card2 && index < 0) return "Empty card slot";
        if (index >= 0 && index < static_cast<int>(row.save_labels.size()))
            return row.save_labels[static_cast<size_t>(index)];
        if (!row.save_labels.empty() && !card2) return row.save_labels.front();
        return "None";
    };

    if (g_opt_sub == 0) {
        // ---- the main page ----
        ov::value_row(m, "status", "Status", this_busy && !hub.status.empty() ? hub.status : chip_label(row));
        if (row.installed) {
            const bool reinstall_w_bios = row.built_with_openbios && row.supports_local_build &&
                                          row.bios_choice != retcomm::kOpenBiosChoice && !row.bios_choice.empty();
            if (reinstall_w_bios) {
                const bool act = job_busy && hub.job == HubJob::GenerateRebuild && hub.job_title_id == row.id;
                const bool queued = hub.is_job_queued(HubJob::GenerateRebuild, row.id);
                if (ov::setting_row(m, "rebuild", "Reinstall with BIOS",
                                    act ? "Reinstalling..." : queued ? "Queued" : job_busy ? "Queue" : "Reinstall",
                                    "This install was built with OpenBIOS only. Rebuild it with your selected "
                                    "retail BIOS and OpenBIOS. Can be queued behind another job.",
                                    !(act || queued)))
                    hub.start_job(HubJob::GenerateRebuild, row.id);
            } else if (ov::setting_row(m, "play", "Play", row.update_available ? "Update available" : "",
                                       "Start the game.", !hub.launch_running.load())) {
                if (hub.cfg.check_updates_before_launch) {
                    const auto* t = hub.catalog.find(row.id);
                    hub.start_job(t && !t->release.github.empty() ? HubJob::CheckLaunchUpdate : HubJob::Launch,
                                  row.id);
                } else {
                    hub.start_job(HubJob::Launch, row.id);
                }
            }
            const bool upd_act = job_busy && hub.job == HubJob::Update && hub.job_title_id == row.id;
            const bool upd_queued = hub.is_job_queued(HubJob::Update, row.id);
            if (ov::setting_row(m, "update", "Update",
                                upd_act ? "Updating..." : upd_queued ? "Queued" : job_busy ? "Queue" : "Check",
                                "Fetch and install the newest release of this game.", !(upd_act || upd_queued)))
                hub.start_job(HubJob::Update, row.id);
        } else {
            if (row.supports_local_build && !row.has_rom)
                ov::banner(("No verified ROM or disc in your library yet. Install will offer to rescan " +
                            std::string(platform_display_name(row.platform)) + ", import files or download from RomM.")
                               .c_str());
            const bool act = job_busy && retcomm::hub::hub_job_is_install(hub.job) && hub.job_title_id == row.id &&
                             hub.job != HubJob::Update;
            const bool queued = hub.is_job_queued(HubJob::Install, row.id);
            const char* verb = row.install_dir_present ? "Reinstall" : "Install";
            if (ov::setting_row(m, "install", verb,
                                act ? "Working..." : queued ? "Queued" : job_busy ? "Queue" : "Start",
                                "Install this game from the catalog.", !(act || queued)))
                hub.begin_install(row.id);
        }

        if (row.installed) {
            const fs::path game_dir = title_game_dir(hub, row);
            if (!game_dir.empty()) {
                bool skip = retcomm::title_skip_launcher(game_dir, row.platform);
                if (ov::toggle_row(m, "skip", "Skip launcher", &skip,
                                   "Boot straight into the game, past the engine's own launcher screen. "
                                   "Stored with this install, not the platform defaults.")) {
                    std::string err;
                    if (!retcomm::set_title_skip_launcher(game_dir, row.platform, skip, &err)) {
                        hub.append_log("Skip Launcher failed: " + err);
                        hub.set_status("Skip Launcher failed");
                    }
                }
            }
        }

        if (row.disc_choice_paths.size() > 1) {
            const char* cur = (row.selected_disc_index >= 0 &&
                               row.selected_disc_index < static_cast<int>(row.disc_choice_labels.size()))
                                  ? row.disc_choice_labels[static_cast<size_t>(row.selected_disc_index)].c_str()
                                  : "(select)";
            if (ov::setting_row(m, "disc", "Disc", cur,
                                row.installed ? "Which disc the game boots." : "Applies once this title is installed.",
                                !hub.launch_running.load()))
                ov::open_picker("##disc");
            std::vector<ov::PickerChoice> ch;
            for (size_t i = 0; i < row.disc_choice_paths.size(); ++i)
                ch.push_back({row.disc_choice_labels[i], row.disc_choice_paths[i]});
            const int pick = ov::picker(m, "##disc", "Disc", ch, row.selected_disc_index);
            if (pick >= 0 && pick < static_cast<int>(row.disc_choice_paths.size())) {
                std::string err;
                if (!hub.set_title_preferred_disc(row.id, row.disc_choice_paths[static_cast<size_t>(pick)], &err))
                    hub.append_log("Disc selection failed: " + err);
                else
                    hub.set_status("Disc set to " + row.disc_choice_labels[static_cast<size_t>(pick)]);
            }
        }

        if (row.installed) {
            if (row.dual_memcard) {
                if (ov::setting_row(m, "mc1", "Memory card 1", slot_label(row.preferred_save_index, false),
                                    "Pick, create, rename or import the card in slot 1.")) {
                    g_opt_slot = 1;
                    g_opt_sub = 1;
                    ov::row_info_reset();
                }
                if (ov::setting_row(m, "mc2", "Memory card 2", slot_label(row.preferred_save_card2_index, true),
                                    "Pick, create, rename or import the card in slot 2.")) {
                    g_opt_slot = 2;
                    g_opt_sub = 1;
                    ov::row_info_reset();
                }
            } else if (ov::setting_row(m, "save", "Save file", slot_label(row.preferred_save_index, false),
                                       "Pick, create, rename or import this game's save file.")) {
                g_opt_slot = 0;
                g_opt_sub = 1;
                ov::row_info_reset();
            }
        }

        if (ov::setting_row(m, "manage", "Manage game data", "Open",
                            "Open the install folder, move or uninstall it, Steam, RomM downloads.",
                            !install_op)) {
            g_opt_sub = 2;
            ov::row_info_reset();
        }
        if (row.installed && retcomm::is_psx_platform(row.platform)) {
            if (ov::setting_row(m, "texpk", "Texture packs",
                                row.active_texture_pack.empty() ? "Native" : row.active_texture_pack,
                                "HD texture packs for this game. One is active at a time.", !install_op)) {
                hub.refresh_texture_packs(row.id);
                hub.texpack_status.clear();
                g_opt_sub = 3;
                ov::row_info_reset();
            }
        }
        if (ov::setting_row(m, "mods", "Mods", "Open",
                            "Mod packages installed for this game, read from the mods/ folder."))
            hub.pending_open_mods = true;
        if (!row.github_url.empty() &&
            ov::setting_row(m, "gh", "GitHub source", "Open in browser", row.github_url.c_str())) {
            std::string err;
            if (!retcomm::open_url_in_browser(row.github_url, &err)) hub.append_log("Open URL failed: " + err);
        }

        if (row.needs_bios || row.supports_openbios) {
            overlay_group_label("BIOS");
            int dump_count = 0;
            bool has_openbios_opt = false;
            for (const auto& id : row.bios_choice_ids) {
                if (id == retcomm::kOpenBiosChoice) has_openbios_opt = true;
                else ++dump_count;
            }
            const auto pref_label = [&](const char* fallback) -> std::string {
                return (row.preferred_bios_index >= 0 &&
                        row.preferred_bios_index < static_cast<int>(row.bios_choice_labels.size()))
                           ? row.bios_choice_labels[static_cast<size_t>(row.preferred_bios_index)]
                           : std::string(fallback);
            };
            const char* openbios_note = "";
            if (row.bios_choice == retcomm::kOpenBiosChoice)
                openbios_note = "OpenBIOS regenerates at install (no dump needed).";
            else if (row.built_with_openbios && row.installed)
                openbios_note = "This install used OpenBIOS: Play becomes Reinstall with BIOS.";
            if (row.bios_choice_ids.size() > 1) {
                if (ov::setting_row(m, "bios", "BIOS", pref_label("(select)"), openbios_note))
                    ov::open_picker("##bios");
                std::vector<ov::PickerChoice> ch;
                for (const std::string& l : row.bios_choice_labels) ch.push_back({l, ""});
                const int pick = ov::picker(m, "##bios", "BIOS", ch, row.preferred_bios_index);
                if (pick >= 0 && pick < static_cast<int>(row.bios_choice_ids.size())) {
                    std::string err;
                    if (!hub.set_title_preferred_bios(row.id, row.bios_choice_ids[static_cast<size_t>(pick)], &err))
                        hub.append_log("BIOS preference failed: " + err);
                }
            } else if (dump_count == 1) {
                ov::value_row(m, "bios", "BIOS", "Using " + pref_label("matched"));
            } else if (has_openbios_opt) {
                ov::value_row(m, "bios", "BIOS", "OpenBIOS (regenerates at install)");
            } else if (row.has_bios) {
                ov::value_row(m, "bios", "BIOS", "Matched");
            } else {
                ov::value_row(m, "bios", "BIOS",
                              row.supports_openbios ? "Missing: import one, or use OpenBIOS after a catalog refresh"
                                                    : "Missing: import one from Add / scan files");
            }
        }
    } else if (g_opt_sub == 1) {
        // ---- saves for one slot ----
        const bool card2 = g_opt_slot == 2;
        const int cur = card2 ? row.preferred_save_card2_index : row.preferred_save_index;
        const char* what = g_opt_slot == 0 ? "save file" : g_opt_slot == 1 ? "card 1" : "card 2";
        auto apply = [&](int sel) {
            std::string err;
            bool ok = false;
            if (card2) {
                if (sel < 0) ok = hub.set_title_preferred_save_card2(row.id, retcomm::kBlankMemcardId, &err);
                else if (sel < static_cast<int>(row.save_ids.size()))
                    ok = hub.set_title_preferred_save_card2(row.id, row.save_ids[static_cast<size_t>(sel)], &err);
            } else if (sel >= 0 && sel < static_cast<int>(row.save_ids.size())) {
                ok = hub.set_title_preferred_save(row.id, row.save_ids[static_cast<size_t>(sel)], &err);
            }
            if (!ok && !err.empty()) hub.append_log("Could not save preference: " + err);
        };
        overlay_group_label("In use");
        if (card2 && ov::item_row(m, "empty", "Empty card slot", "", cur < 0 ? "In use" : "", ov::kColGood))
            apply(-1);
        for (size_t i = 0; i < row.save_labels.size(); ++i) {
            const bool on = static_cast<int>(i) == cur;
            if (ov::item_row(m, ("s" + std::to_string(i)).c_str(), row.save_labels[i], "", on ? "In use" : "",
                             ov::kColGood))
                apply(static_cast<int>(i));
        }
        if (row.save_labels.empty() && !card2) ov::muted("No save files yet.");
        const bool has_file = cur >= 0 && cur < static_cast<int>(row.save_ids.size());
        overlay_group_label("Manage");
        if (ov::setting_row(m, "create", std::string(std::string("Create a new ") + what).c_str(), "Create",
                            "Make a fresh, empty one and use it.", !job_busy)) {
            std::string err;
            if (!hub.create_title_save(row.id, &err, card2)) hub.append_log("Create failed: " + err);
        }
        if (ov::setting_row(m, "rename", "Rename the one in use", "Rename...", "Give it a new name.", has_file)) {
            g_opt_rename = row.save_labels[static_cast<size_t>(cur)];
            ImGui::OpenPopup("##rename_save");
        }
        {
            const int r = ov::text_dialog("##rename_save", "Rename", g_opt_rename, "new name");
            if (r == 1 && has_file) {
                std::string err;
                if (!hub.rename_title_save(row.id, row.save_ids[static_cast<size_t>(cur)], g_opt_rename, &err))
                    hub.append_log("Rename failed: " + err);
            }
        }
        bool file_busy = false;
        {
            std::lock_guard<std::mutex> lock(hub.file_pick_mu);
            file_busy = hub.file_pick_busy;
        }
        if (ov::setting_row(m, "import", "Import a save file", "Choose...",
                            "Copy a save from elsewhere into this game's saves.",
                            !(job_busy || file_busy || window == nullptr))) {
            const auto exts = save_exts_for_platform(hub.catalog, row.platform);
            begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportSave, row.platform, "Save files", exts,
                            false, row.id);
        }
        if (ov::setting_row(m, "romm", "Sync with RomM", "Sync", "Upload and fetch this game's saves on RomM.",
                            !job_busy && row.romm_ready && row.installed))
            hub.start_job(HubJob::SyncRommSaves, row.id);
        if (ov::setting_row(m, "delete", "Delete the one in use", "Delete...", "Permanently remove it.", has_file))
            ImGui::OpenPopup("##del_save");
        if (overlay_confirm("##del_save", "Delete this save?",
                            has_file ? row.save_labels[static_cast<size_t>(cur)].c_str() : "", "Delete", has_file)) {
            std::string err;
            if (!hub.delete_title_save(row.id, row.save_ids[static_cast<size_t>(cur)], &err))
                hub.append_log("Delete failed: " + err);
        }
    } else if (g_opt_sub == 2) {
        // ---- game data ----
        const bool can_open = row.installed || row.install_dir_present || row.has_preserved_state;
        overlay_group_label("Installation");
        if (can_open && ov::setting_row(m, "open", "Open the install folder", "Open", "", !job_busy)) {
            fs::path open_dir;
            if (!row.install_root.empty()) open_dir = retcomm::resolve_current_release_dir(row.install_root);
            if (open_dir.empty() && !row.binary_path.empty()) {
                fs::path walk = fs::path(row.binary_path).parent_path();
                while (!walk.empty() && walk.has_parent_path()) {
                    if (walk.parent_path().filename() == "releases") {
                        open_dir = walk;
                        break;
                    }
                    const fs::path parent = walk.parent_path();
                    if (parent == walk) break;
                    walk = parent;
                }
                if (open_dir.empty()) open_dir = fs::path(row.binary_path).parent_path();
            }
            if (open_dir.empty()) open_dir = row.install_root;
            std::string err;
            if (!retcomm::open_path_in_file_manager(open_dir, &err)) hub.append_log("Open Folder failed: " + err);
        }
        if (can_open && row.core_manifest.empty()) {
            const bool can_move = retcomm::effective_install_roots(hub.cfg, hub.paths).size() > 1;
            if (ov::setting_row(m, "move", "Move the installation", "Move...",
                                can_move ? "Move releases, build data and preserved saves to another install location."
                                         : "Add another install location in Library settings to enable this.",
                                can_move && !job_busy))
                hub.begin_move_install(row.id);
        }
        if (retcomm::platform_has_config_section(row.platform)) {
            bool exclude = retcomm::title_excludes_platform_config(hub.app_state, row.id);
            if (ov::toggle_row(m, "excl", "Exclude from platform config", &exclude,
                               "Retro will not overwrite this game's settings from the platform's global settings "
                               "on install, update or launch. Existing files are left as they are.")) {
                std::string err;
                if (!hub.set_title_exclude_platform_config(row.id, exclude, &err))
                    hub.append_log("Exclude toggle failed: " + err);
                else
                    hub.app_state = retcomm::load_app_state(hub.paths.state_path);
            }
        }

        if (row.installed) {
            overlay_group_label("Steam");
            if (!hub.steam_state_valid.load()) hub.refresh_steam_state();
            if (!hub.steam_found) {
                ov::muted(hub.steam_hint.c_str());
            } else {
                const bool in_steam = hub.steam_shortcut_ids.count(row.id) > 0;
                const bool sb = hub.steam_busy.load();
                if (ov::setting_row(m, "steam", in_steam ? "Update the Steam entry" : "Add to Steam",
                                    sb ? "Working..." : "Go",
                                    "A non-Steam shortcut that starts this game through Retro Launcher, with "
                                    "Steam's grid, hero and icon filled from the cover art.",
                                    !sb)) {
                    g_opt_steam_remove = false;
                    if (retcomm::steam_is_running()) ImGui::OpenPopup("##steam_running");
                    else hub.begin_steam_shortcut(row.id, false);
                }
                if (in_steam &&
                    ov::setting_row(m, "steamrm", "Remove from Steam", "Remove", "", !sb)) {
                    g_opt_steam_remove = true;
                    if (retcomm::steam_is_running()) ImGui::OpenPopup("##steam_running");
                    else hub.begin_steam_shortcut(row.id, true);
                }
                if (overlay_confirm("##steam_running", "Steam is running",
                                    "Steam holds its shortcut list in memory and writes it back when it exits, so "
                                    "anything written now is discarded when you close Steam. Close Steam and try "
                                    "again to be sure, or continue and restart Steam straight afterwards.",
                                    "Continue anyway", true))
                    hub.begin_steam_shortcut(row.id, g_opt_steam_remove);
                if (row.boxart_path.empty())
                    ov::muted("No cover art for this game yet, so the Steam entry would have none either.");
            }
        }

        overlay_group_label("Files");
        ov::value_row(m, "rom", "ROM / disc",
                      row.has_rom      ? row.rom_path
                      : row.has_romm   ? "Available on RomM" + (row.romm_file_name.empty() ? std::string{} : ": " + row.romm_file_name)
                                       : "No library match" + (row.suggested_rom.empty() ? std::string{} : ": looking for " + row.suggested_rom));
        if (!row.romm_ready) {
            ov::value_row(m, "rommoff", "RomM", "Not configured (Settings > RomM sync)");
        } else {
            if (row.has_rom_identity &&
                ov::setting_row(m, "rommrom", row.has_rom ? "Re-download the ROM" : "Download the ROM", "RomM", "",
                                !job_busy))
                hub.start_job(HubJob::FetchRommRom, row.id);
            if (row.needs_bios &&
                ov::setting_row(m, "rommbios", row.has_bios ? "Re-download the BIOS" : "Download the BIOS", "RomM",
                                "", !job_busy))
                hub.start_job(HubJob::FetchRommBios, row.id);
            if (!row.has_rom_identity && !row.needs_bios)
                ov::muted("No RomM downloads for this game.");
        }

        const bool can_uninstall = can_open;
        const bool preserved_only = row.has_preserved_state && !row.installed && !row.install_dir_present;
        overlay_group_label("Remove");
        if (!can_uninstall) {
            ov::muted("No install folder or preserved data yet.");
        } else if (preserved_only) {
            ov::muted("Game files are already removed. Preserved saves and settings remain for the next install.");
            if (ov::setting_row(m, "purge", "Remove saves and config", "Remove...",
                                "Deletes the preserved saves, settings and keybinds from the last uninstall. "
                                "Library ROMs and managed saves are not deleted.",
                                !job_busy))
                ImGui::OpenPopup("##purge");
            if (overlay_confirm("##purge", "Remove saves and config?", "This cannot be undone.", "Remove", true))
                hub.start_job(HubJob::UninstallPurge, row.id);
        } else {
            if (row.supports_local_build &&
                (row.installed || row.install_dir_present || row.install_method == "build") &&
                ov::setting_row(m, "build", "Delete build data", "Delete",
                                row.has_cmake_build_data
                                    ? "Frees disk space. The next update needs a full rebuild. The game, saves and "
                                      "ROMs are untouched."
                                    : "No build data on disk.",
                                row.has_cmake_build_data && !job_busy))
                hub.start_job(HubJob::DeleteBuildData, row.id);
            const bool core_reg = !row.core_manifest.empty();
            static bool keep_saves = true;
            static std::string keep_for;
            if (keep_for != row.id) {
                keep_for = row.id;
                keep_saves = true;
            }
            if (!core_reg)
                ov::toggle_row(m, "keep", "Keep save data when uninstalling", &keep_saves,
                               "Saves and settings are stashed for the next install.");
            if (ov::setting_row(m, "uninst", "Uninstall", "Uninstall...",
                                core_reg ? "Removes it from the library. Its files are not Retro's and stay where "
                                           "they are."
                                         : "Removes the game from this device.",
                                !job_busy))
                ImGui::OpenPopup("##uninstall");
            if (overlay_confirm("##uninstall", "Uninstall?",
                                (row.name + (core_reg || keep_saves ? "" : "\n\nIts save data will be deleted too."))
                                    .c_str(),
                                "Uninstall", true)) {
                hub.start_job(core_reg || keep_saves ? HubJob::Uninstall : HubJob::UninstallPurge, row.id);
                g_opt_sub = 0;
            }
        }
    } else {
        // ---- texture packs ----
        const auto& packs = hub.texpack_list;
        ov::muted("Beetle PSX HW format packs. One pack is active at a time.");
        if (packs.empty()) ov::muted("No texture packs installed for this game.");
        for (const auto& p : packs) {
            const bool active = row.active_texture_pack == p.id;
            std::string sub = p.author;
            if (!p.version.empty()) sub += (sub.empty() ? "" : "  -  ") + p.version;
            sub += std::string(sub.empty() ? "" : "  -  ") + std::to_string(p.texture_count) + " textures";
            if (p.has_coverage && p.coverage_entries > 0)
                sub += "  -  " + std::to_string(static_cast<int>((100.0 * p.coverage_matched) / p.coverage_entries + 0.5)) +
                       "% seen";
            if (ov::item_row(m, ("p" + p.id).c_str(), p.name, sub, active ? "Active" : "", ov::kColGood,
                             !job_busy)) {
                g_opt_pack = p.id;
                ImGui::OpenPopup("##pack");
            }
        }
        {
            std::string pname;
            bool active = false;
            for (const auto& p : packs)
                if (p.id == g_opt_pack) {
                    pname = p.name;
                    active = row.active_texture_pack == p.id;
                }
            const int pick = ov::picker(m, "##pack", pname.c_str(),
                                        {{active ? "Use native textures" : "Use this pack", ""}, {"Remove it...", ""}},
                                        -1);
            if (pick == 0) hub.set_texture_pack(row.id, active ? std::string{} : g_opt_pack);
            if (pick == 1) ImGui::OpenPopup("##pack_rm");
            if (overlay_confirm("##pack_rm", "Remove this texture pack?",
                                "It is deleted from disk. The game's own textures are untouched.", "Remove", true))
                hub.remove_texture_pack_now(row.id, g_opt_pack);
        }
        overlay_group_label("Add");
        if (ov::setting_row(m, "install", "Install a pack", "Choose...",
                            "A .zip of <hash>-<hash>.png files, as dumped by Beetle PSX HW or this game's texture "
                            "dumper. A wrapping folder inside the zip is handled for you.",
                            !job_busy && window != nullptr))
            begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportTexturePack, row.platform,
                            "Texture pack (.zip)", {"zip"}, false, row.id);
        if (ov::setting_row(m, "folder", "Open the packs folder", "Open", "")) {
            const fs::path dir = retcomm::texture_packs_dir(hub.paths, row.id);
            std::error_code ec;
            fs::create_directories(dir, ec);
            std::string err;
            if (!retcomm::open_path_in_file_manager(dir, &err)) hub.append_log("Open Folder failed: " + err);
        }
        if (!hub.texpack_status.empty()) ov::muted(hub.texpack_status.c_str());
    }
    (void)th;
    ImGui::EndChild();
    overlay_info_strip(info_h);
    ImGui::EndChild();
}

} // namespace

// ---- Direct home ------------------------------------------------------------

enum class DirectPage { Home, Mods, Update, Netplay, TransferPak, Details };

// run_direct_home's answer when the player pressed Restart on the Update page:
// main closes the window and starts the app again (restart_hub).
constexpr int kDirectRestart = -100;

struct TitleRomPick;
struct DevPick;

// The Update page's checks and installs (hub_update.hpp), on a worker so the
// page keeps drawing. Like DirectRuntimeUpdate, an unfinished one never holds
// up the exit: installs only write into staging directories they clear first.
class DirectUpdates {
public:
    using Items = std::array<retcomm::hub::UpdateItem, 4>;
    static constexpr const char* kNames[4] = {"Game", "Core", "Runner", "Hub"};

    // `install`: install what the last check found available, and keep the
    // other rows as they were; otherwise check every row.
    void start(const retcomm::hub::UpdateTarget& t, bool install) {
        Items prev;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            if (state_->running) return;
            state_->running = true;
            state_->installing = install;
            prev = state_->items;
        }
        if (worker_.joinable()) worker_.join();
        worker_ = std::thread([st = state_, t, install, prev] {
            Items r = prev;
            if (!install) r[0] = retcomm::hub::check_game(t);
            if (!install || prev[1].available) r[1] = retcomm::hub::update_core(t, install);
            if (!t.core_note.empty()) r[1].message = t.core_note + " " + r[1].message;
            if (!install || prev[2].available) r[2] = retcomm::hub::update_runner(t, install);
            if (!install || prev[3].available) r[3] = retcomm::hub::update_hub(t, install);
            for (int i = 0; i < 4; ++i)
                std::fprintf(stderr, "retro-hub: update: %s: %s\n", kNames[i], r[i].message.c_str());
            std::lock_guard<std::mutex> lock(st->mu);
            st->items = r;
            st->have = true;
            st->running = false;
            ++st->generation;
        });
    }
    // Goes up each time a check or install finishes.
    int generation() const {
        std::lock_guard<std::mutex> lock(state_->mu);
        return state_->generation;
    }
    bool running() const { return get(&State::running); }
    bool installing() const { return get(&State::installing); }
    bool have() const { return get(&State::have); }
    Items items() const {
        std::lock_guard<std::mutex> lock(state_->mu);
        return state_->items;
    }
    // Rows that want the player: something to install, a game to rebuild, or
    // something installed that the next start picks up.
    int attention() const {
        std::lock_guard<std::mutex> lock(state_->mu);
        int n = 0;
        for (const auto& it : state_->items) n += it.available || it.manual || it.installed;
        return n;
    }
    ~DirectUpdates() {
        if (!worker_.joinable()) return;
        if (running()) worker_.detach();
        else worker_.join();
    }

private:
    struct State {
        std::mutex mu;
        bool running = false, installing = false, have = false;
        int generation = 0;
        Items items;
    };
    bool get(bool State::*f) const {
        std::lock_guard<std::mutex> lock(state_->mu);
        return (*state_).*f;
    }
    std::shared_ptr<State> state_ = std::make_shared<State>();
    std::thread worker_;
};

// Direct mode logs to stderr; the ` console (draw_log_overlay) shows the
// hub's log. While the home page runs, stderr goes through a pipe whose reader
// writes each chunk on to the real stderr and each line into the log, so the
// console shows what the terminal does. POSIX only: a Windows hub is a GUI
// program without a stderr, and its console shows the log alone.
class StderrTee {
public:
    explicit StderrTee(HubModel& hub) {
#if !defined(_WIN32)
        int fds[2];
        if (::pipe(fds) != 0) return;
        std::fflush(stderr);
        saved_ = ::dup(2);
        if (saved_ < 0 || ::dup2(fds[1], 2) < 0) {
            ::close(fds[0]);
            ::close(fds[1]);
            if (saved_ >= 0) ::close(saved_);
            saved_ = -1;
            return;
        }
        ::close(fds[1]);
        read_ = fds[0];
        // A child (the runner) inherits fd 2, the pipe, so its stderr shows in
        // the console too; it never gets the read end or the saved stderr.
        ::fcntl(read_, F_SETFD, FD_CLOEXEC);
        ::fcntl(saved_, F_SETFD, FD_CLOEXEC);
        thread_ = std::thread([this, &hub] {
            std::string pending;
            char buf[4096];
            for (;;) {
                pollfd pfd{read_, POLLIN, 0};
                const int r = ::poll(&pfd, 1, 100);
                if (r == 0) {
                    if (stop_) break;
                    continue;
                }
                if (r < 0 && errno == EINTR) continue;
                const ssize_t n = r > 0 ? ::read(read_, buf, sizeof buf) : -1;
                if (n <= 0) break;
                if (::write(saved_, buf, static_cast<size_t>(n)) < 0) {}
                pending.append(buf, static_cast<size_t>(n));
                for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
                    hub.append_log(pending.substr(0, nl));
                    pending.erase(0, nl + 1);
                }
            }
            if (!pending.empty()) hub.append_log(pending);
        });
#else
        (void)hub;
#endif
    }
    ~StderrTee() {
#if !defined(_WIN32)
        if (saved_ < 0) return;
        std::fflush(stderr);
        ::dup2(saved_, 2); // the pipe's last writer in this process goes away
        // A child still holding the pipe keeps it open: the reader stops at
        // its next idle poll instead of waiting for end-of-file.
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        ::close(read_);
        ::close(saved_);
#endif
    }
    StderrTee(const StderrTee&) = delete;
    StderrTee& operator=(const StderrTee&) = delete;

private:
    int saved_ = -1, read_ = -1;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct DirectHome {
    DirectPlay d;
    fs::path title_dir;
    std::string title_key;
    std::string platform;
    std::string name, cartid, region;

    std::future<retcomm::hub::CoreDescription> describing;
    retcomm::hub::CoreDescription desc;
    bool desc_ready = false;

    DirectPage page = DirectPage::Home;
    bool focus_pending = true;

    retcomm::ModScanResult mods;
    // Legacy/developer romhack selections still need their save and mod
    // compatibility metadata; ordinary titles are installed independently.
    std::vector<retcomm::InstalledRomhack> romhacks;
    std::string status;                     // the last thing that happened
    bool status_bad = false;
    std::vector<std::string> session_notes; // the last session's "mods:" lines

    // Title-app mode: mods.toml lives in the data dir, and the ROM may still
    // have to be chosen (Play stays disabled until one checks out).
    fs::path mods_state_dir;
    SDL_Window* window = nullptr;
    std::shared_ptr<TitleRomPick> pick;
    // The cover on the left: the title's own (hub_title.hpp `boxart`), else
    // libretro's, fetched once into <data>/boxart/libretro/<title key>.png.
    fs::path boxart;
    std::future<fs::path> boxart_job;

    DirectUpdates updates;
    int updates_seen = 0;          // DirectUpdates::generation() handled
    bool startup_check = false;    // the launch's check: prompt when it lands
    bool prompt_pending = false;   // open the "Updates available" prompt
    bool install_then_restart = false; // the prompt's Install & Restart
    bool restart_needed = false;   // something installed or a dev path dropped
    // Set by the Update page: close the window and start this app again.
    bool restart = false;
    // The developer paths being edited on the Update page (core, runner, hub;
    // config dev_*_path), what each one is, and the file picker's answer.
    std::array<std::string, 3> dev_draft;
    std::array<std::string, 3> dev_note;
    std::array<bool, 3> dev_bad{};
    std::shared_ptr<DevPick> dev_pick;
    std::string rom_note; // the last pick's result, or why none resolved
    bool rom_note_bad = false;
    // Transfer Pak Support (a title whose game.toml supports the Transfer Pak):
    // the three Game Boy cartridges netplay Transfer Pak lobbies need, each
    // checked by sha256 before it is kept (hub_core_settings.hpp).
    bool tpak_supported = false;
    bool tpak_open = false;
    retcomm::hub::TransferPakLibrary tpak_lib;
    std::array<std::string, retcomm::hub::kSupportedGbRoms> tpak_note;
    std::array<bool, retcomm::hub::kSupportedGbRoms> tpak_bad{};
    int tpak_picking = -1;
    std::shared_ptr<TitleRomPick> tpak_pick;
    // Netplay (docs/NETPLAY_DIRECT.md): this title's lobby, and a match the
    // lobby launched, waiting for the loop to start it.
    retcomm::hub::NetplayScope net_scope;
    bool net_scope_ready = false;
    std::optional<retcomm::hub::NetplayLaunch> net_launch;
    bool net_playing = false; // a match's PlaySession is running
};

// SDL_ShowOpenFileDialog answers on whichever thread the platform's dialog
// uses; the callback only stores the answer and the frame loop takes it.
struct TitleRomPick {
    std::mutex mu;
    bool busy = false;
    bool answered = false;
    std::string path;  // empty: cancelled or failed
    std::string error; // the dialog failed
    // SDL keeps pointers to these until the callback runs.
    std::string filter_name, filter_pattern;
    SDL_DialogFileFilter filters[2]{};
};

void SDLCALL on_title_rom_dialog(void* userdata, const char* const* filelist, int /*filter*/) {
    // The callback owns one reference, so the state outlives a home page that
    // closes while the dialog is still up.
    auto* ref = static_cast<std::shared_ptr<TitleRomPick>*>(userdata);
    {
        TitleRomPick& p = **ref;
        std::lock_guard<std::mutex> lock(p.mu);
        p.busy = false;
        p.answered = true;
        p.path.clear();
        p.error.clear();
        if (!filelist) p.error = SDL_GetError();
        else if (filelist[0]) p.path = filelist[0];
    }
    delete ref;
}

void begin_title_rom_pick(DirectHome& h) {
    if (!h.pick) h.pick = std::make_shared<TitleRomPick>();
    TitleRomPick& p = *h.pick;
    {
        std::lock_guard<std::mutex> lock(p.mu);
        if (p.busy) return;
        p.busy = true;
        p.answered = false;
    }
    // The extensions the title names its ROM with, else the platform's.
    std::set<std::string> exts;
    for (const std::string& n : h.d.title.rom.file_names) {
        const auto dot = n.find_last_of('.');
        if (dot != std::string::npos && dot + 1 < n.size()) exts.insert(strip_dot_ext(n.substr(dot)));
    }
    if (exts.empty() && h.platform == "n64") exts = {"z64", "n64", "v64"};
    p.filter_name = h.d.title.rom.label.empty() ? std::string("ROM image") : h.d.title.rom.label;
    p.filter_pattern = exts.empty() ? std::string("*") : join_ext_pattern(exts);
    p.filters[0].name = p.filter_name.c_str();
    p.filters[0].pattern = p.filter_pattern.c_str();
    p.filters[1].name = "All files";
    p.filters[1].pattern = "*";
    const std::string start = h.d.anchor.dir.string();
    SDL_ShowOpenFileDialog(on_title_rom_dialog, new std::shared_ptr<TitleRomPick>(h.pick), h.window,
                           p.filters, 2, start.empty() ? nullptr : start.c_str(), false);
}

// The frame loop's half: a chosen file is checked against title.json and,
// when it is the image the title was built from, used and remembered.
void take_title_rom_pick(DirectHome& h) {
    if (!h.pick) return;
    std::string path, error;
    {
        std::lock_guard<std::mutex> lock(h.pick->mu);
        if (!h.pick->answered) return;
        h.pick->answered = false;
        path = h.pick->path;
        error = h.pick->error;
    }
    if (!error.empty()) {
        h.rom_note = "The file dialog failed: " + error +
                     ". Place the ROM beside the app, or start it with --rom <image>.";
        h.rom_note_bad = true;
        return;
    }
    if (path.empty()) return; // cancelled
    const fs::path chosen = retro::corelink::utf8_path(path);
    const retcomm::hub::RomCheck c = retcomm::hub::check_rom(chosen, h.d.title.rom);
    if (!c.ok) {
        // A static recompilation of one image does not run another.
        h.rom_note = "Refused " + chosen.filename().string() + ": " + c.error;
        h.rom_note_bad = true;
        std::fprintf(stderr, "retro-hub: rom refused: %s: %s\n", path.c_str(), c.error.c_str());
        return;
    }
    h.d.args.rom = retro::corelink::path_utf8(chosen);
    std::string err;
    if (!retcomm::hub::remember_rom(h.d.data.dir, chosen, &err))
        std::fprintf(stderr, "retro-hub: cannot remember the ROM: %s\n", err.c_str());
    h.rom_note = "ROM checked" + std::string(h.d.title.rom.sha256.empty() ? "" : " (sha256 matches)") +
                 " and remembered.";
    h.rom_note_bad = false;
    std::fprintf(stderr, "retro-hub: rom: %s (chosen, remembered)\n", path.c_str());
}

// game.toml `[transfer_pak] supported = true`: the title reads a Game Boy
// cartridge through a Transfer Pak (n64lle setup_project --transfer-pak).
bool title_supports_transfer_pak(const fs::path& title_dir) {
    std::ifstream in(title_dir / "game.toml");
    std::string line;
    bool in_section = false;
    while (std::getline(in, line)) {
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        line = line.substr(first);
        if (line[0] == '[') {
            in_section = line.rfind("[transfer_pak]", 0) == 0;
            continue;
        }
        if (!in_section || line.rfind("supported", 0) != 0) continue;
        const auto eq = line.find('=');
        return eq != std::string::npos && line.find("true", eq) != std::string::npos;
    }
    return false;
}

void begin_tpak_pick(DirectHome& h, int which) {
    if (!h.tpak_pick) h.tpak_pick = std::make_shared<TitleRomPick>();
    TitleRomPick& p = *h.tpak_pick;
    {
        std::lock_guard<std::mutex> lock(p.mu);
        if (p.busy) return;
        p.busy = true;
        p.answered = false;
    }
    h.tpak_picking = which;
    p.filter_name = std::string(retcomm::hub::supported_gb_rom(which).label) + " (.gb)";
    p.filter_pattern = "gb;gbc";
    p.filters[0].name = p.filter_name.c_str();
    p.filters[0].pattern = p.filter_pattern.c_str();
    p.filters[1].name = "All files";
    p.filters[1].pattern = "*";
    const std::string& have = h.tpak_lib.path[static_cast<size_t>(which)];
    const std::string start = have.empty() ? std::string() : fs::path(have).parent_path().string();
    SDL_ShowOpenFileDialog(on_title_rom_dialog, new std::shared_ptr<TitleRomPick>(h.tpak_pick),
                           h.window, p.filters, 2, start.empty() ? nullptr : start.c_str(), false);
}

// The dialog's answer: kept only when it is the supported dump, then saved.
void take_tpak_pick(DirectHome& h, HubModel& hub) {
    if (!h.tpak_pick || h.tpak_picking < 0) return;
    std::string path, error;
    {
        std::lock_guard<std::mutex> lock(h.tpak_pick->mu);
        if (!h.tpak_pick->answered) return;
        h.tpak_pick->answered = false;
        path = h.tpak_pick->path;
        error = h.tpak_pick->error;
    }
    const int i = h.tpak_picking;
    h.tpak_picking = -1;
    const size_t k = static_cast<size_t>(i);
    if (path.empty()) {
        if (!error.empty()) {
            h.tpak_note[k] = "The file dialog failed: " + error;
            h.tpak_bad[k] = true;
        }
        return;
    }
    std::string sha, err;
    if (!retcomm::hub::verify_supported_gb_rom(i, path, &sha, &err)) {
        h.tpak_note[k] = err;
        h.tpak_bad[k] = true;
        return;
    }
    retcomm::hub::TransferPakLibrary lib = h.tpak_lib;
    lib.path[k] = path;
    lib.sha256[k] = sha;
    if (!retcomm::hub::save_tpak_library(hub.paths.data_dir, h.platform, lib, &err)) {
        h.tpak_note[k] = "Not saved: " + err;
        h.tpak_bad[k] = true;
        return;
    }
    h.tpak_lib = lib;
    h.tpak_note[k] = "Verified: sha256 " + sha.substr(0, 16) + "\xE2\x80\xA6";
    h.tpak_bad[k] = false;
}

void draw_tpak_support(DirectHome& h, HubModel& hub, const Theme& th) {
    using retcomm::hub::kSupportedGbRoms;
    using retcomm::hub::supported_gb_rom;
    constexpr const char* kId = "Transfer Pak Support###tpak_support";
    take_tpak_pick(h, hub);
    if (h.tpak_open) {
        h.tpak_open = false;
        h.tpak_lib = retcomm::hub::load_tpak_library(hub.paths.data_dir, h.platform);
        // Say up front whether what was saved still checks out.
        for (int i = 0; i < kSupportedGbRoms; ++i) {
            const size_t k = static_cast<size_t>(i);
            h.tpak_note[k].clear();
            h.tpak_bad[k] = false;
            const std::string& p = h.tpak_lib.path[k];
            if (p.empty()) continue;
            std::string sha, err;
            if (!retcomm::hub::verify_supported_gb_rom(i, p, &sha, &err)) {
                h.tpak_note[k] = err;
                h.tpak_bad[k] = true;
            } else if (sha != h.tpak_lib.sha256[k]) {
                h.tpak_note[k] = "Changed since it was saved; choose it again.";
                h.tpak_bad[k] = true;
            } else {
                h.tpak_note[k] = "Verified";
            }
        }
        ImGui::OpenPopup(kId);
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(720.f, vp->WorkSize.x - 40.f), 0.f));
    if (!ImGui::BeginPopupModal(kId, nullptr,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::PushTextWrapPos(0.f);
    ImGui::TextColored(th.text_muted,
                       "Transfer Pak lobbies need all three cartridges on every player's machine: "
                       "each player's pak is simulated by everyone. Only these dumps are accepted; "
                       "each file is checked when you choose it and again before a Transfer Pak "
                       "lobby.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 6));
    bool picking = false;
    if (h.tpak_pick) {
        std::lock_guard<std::mutex> lock(h.tpak_pick->mu);
        picking = h.tpak_pick->busy;
    }
    for (int i = 0; i < kSupportedGbRoms; ++i) {
        const size_t k = static_cast<size_t>(i);
        const auto& rom = supported_gb_rom(i);
        ImGui::PushID(i);
        ImGui::Separator();
        ImGui::TextColored(th.accent, "%s", rom.label);
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextColored(th.text_muted, "%s", rom.dump);
        const std::string& p = h.tpak_lib.path[k];
        ImGui::TextUnformatted(p.empty() ? "Not set" : p.c_str());
        ImGui::PopTextWrapPos();
        if (!h.tpak_note[k].empty()) {
            ImGui::PushTextWrapPos(0.f);
            ImGui::TextColored(h.tpak_bad[k] ? th.warn : th.good, "%s", h.tpak_note[k].c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::BeginDisabled(picking);
        if (ImGui::Button(h.tpak_picking == i ? "Choosing..." : "Choose\xE2\x80\xA6", ImVec2(140, 0)))
            begin_tpak_pick(h, i);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(p.empty());
        if (ImGui::Button("Clear", ImVec2(100, 0))) {
            retcomm::hub::TransferPakLibrary lib = h.tpak_lib;
            lib.path[k].clear();
            lib.sha256[k].clear();
            std::string err;
            if (retcomm::hub::save_tpak_library(hub.paths.data_dir, h.platform, lib, &err)) {
                h.tpak_lib = lib;
                h.tpak_note[k].clear();
            } else {
                h.tpak_note[k] = "Not saved: " + err;
                h.tpak_bad[k] = true;
            }
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));
    if (h.tpak_lib.complete())
        ImGui::TextColored(th.good, "All three are set: you can host and join Transfer Pak lobbies.");
    else
        ImGui::TextColored(th.text_muted, "Set all three to host or join a Transfer Pak lobby.");
    if (ImGui::Button("Close", ImVec2(140, 0)) ||
        (!picking && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

std::string platform_label(const std::string& platform) {
    return platform.empty() ? std::string("this platform") : platform_display_name(platform);
}

void set_direct_status(DirectHome& h, const std::string& s, bool bad) {
    h.status = s;
    h.status_bad = bad;
    std::fprintf(stderr, "retro-hub: %s\n", s.c_str());
}

void refresh_direct_mods(DirectHome& h) {
    h.mods = retcomm::scan_game_mods(h.title_dir, {}, h.mods_state_dir);
    h.romhacks = retcomm::scan_romhacks(h.title_dir);
}

// The base this title is set to play (its system.romhack option, platform layer
// then title layer, as a session is given them), and that base's save dir.
std::string direct_base_id(const DirectHome& h, const HubModel& hub) {
    const auto opts = retcomm::hub::layer_core_options(
        retcomm::hub::load_core_options(hub.paths.data_dir, h.platform, {}),
        retcomm::hub::load_core_options(hub.paths.data_dir, h.platform, h.title_key), {},
        h.d.args.default_options);
    const auto it = opts.find(retcomm::kRomhackOption);
    return it == opts.end() ? std::string() : it->second;
}

fs::path session_save_dir(const fs::path& data_dir, const std::string& title_key,
                          const fs::path& title_dir, const retcomm::hub::PlayArgs& args) {
    const auto it = args.options.find(retcomm::kRomhackOption);
    const std::string base = it == args.options.end() ? std::string() : it->second;
    if (base.empty()) return data_dir / "saves" / title_key;
    const auto list = retcomm::scan_romhacks(title_dir);
    const retcomm::InstalledRomhack* r = retcomm::find_romhack(list, base);
    return retcomm::base_save_dir(data_dir, title_key, base, r && r->saves_shared);
}

// What the game said about mods during the session just ended. The core logs
// its mod plan (applied, refused, or none) at load through rcore log(), which
// the runner writes to core.log as `<level>\t<text>`; a line the core indents
// continues the one before it.
std::vector<std::string> session_mod_lines(const fs::path& core_log) {
    std::vector<std::string> out;
    std::ifstream in(core_log);
    bool in_mods = false;
    for (std::string l; std::getline(in, l);) {
        const auto tab = l.find('\t');
        const std::string text = tab == std::string::npos ? l : l.substr(tab + 1);
        // The base the session ran on, a romhack refusal, and a state taken on
        // another base (n64lle romhack.rs, api_unserialize) belong here too.
        if (text.rfind("mods:", 0) == 0 || text.rfind("base:", 0) == 0 ||
            text.rfind("romhack ", 0) == 0 ||
            text.rfind("unserialize: this state was taken on", 0) == 0) {
            out.push_back(text);
            in_mods = true;
        } else if (in_mods && !text.empty() && text[0] == ' ') {
            out.push_back(text);
        } else {
            in_mods = false;
        }
        if (out.size() > 8) out.erase(out.begin());
    }
    return out;
}

void take_direct_focus(DirectHome& h) {
    if (!h.focus_pending) return;
    h.focus_pending = false;
    ImGui::SetKeyboardFocusHere();
    ImGui::SetNavCursorVisible(true);
}

// What this hub runs, for the Update page.
retcomm::hub::UpdateTarget direct_update_target(const DirectHome& h, const HubModel& hub) {
    retcomm::hub::UpdateTarget t;
    t.paths = hub.paths;
    t.exe_dir = hub.exe_dir;
    t.title_mode = h.d.title_mode;
    if (h.d.title_mode) {
        t.title_version = h.d.title.version;
        t.game_github = h.d.title.update_github;
        t.bundled_core = h.d.title.core;
    }
    t.core = h.d.args.core;
    t.package = h.d.args.package;
    // Direct mode's core is always the command line's.
    t.core_pinned = h.d.core_given || !h.d.title_mode;
    t.hub_version = retcomm::retcomm_app_version();
    t.hub_commit = RETCOMM_COMMIT[0] ? RETCOMM_COMMIT : "unknown";
    t.hub_local = kLocalBuild;
    t.core_dev = h.d.core_dev;
    t.core_note = h.d.core_abi_note;
    // This hub is the config's dev hub when an older one handed over to it.
    std::error_code ec;
    const fs::path self = retcomm::hub::current_exe_path();
    t.hub_dev = !hub.cfg.dev_hub_path.empty() && !self.empty() &&
                fs::equivalent(self, retro::corelink::utf8_path(hub.cfg.dev_hub_path), ec);
    return t;
}

// ---- developer paths (Update page, dev options on) -----------------------------
//
// Browse picks a core, runner or hub binary; Save & Restart writes the picks
// to config.json (dev_core_path, dev_runner_path, dev_hub_path) and starts the
// app again, which then uses them in place of the bundled ones; Reset to
// Defaults empties the picks. Nothing is copied: the paths are used where
// they are.

enum DevSlot { kDevCore = 0, kDevRunner = 1, kDevHub = 2 };

struct DevPick {
    std::mutex mu;
    bool busy = false, answered = false;
    int slot = 0;
    std::string path, error;
};

void SDLCALL on_dev_pick_dialog(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* ref = static_cast<std::shared_ptr<DevPick>*>(userdata);
    {
        DevPick& p = **ref;
        std::lock_guard<std::mutex> lock(p.mu);
        p.busy = false;
        p.answered = true;
        p.path.clear();
        p.error.clear();
        if (!filelist) p.error = SDL_GetError();
        else if (filelist[0]) p.path = filelist[0];
    }
    delete ref;
}

std::string& dev_config_path(retcomm::AppConfig& cfg, int slot) {
    return slot == kDevCore ? cfg.dev_core_path
                            : (slot == kDevRunner ? cfg.dev_runner_path : cfg.dev_hub_path);
}

// What a dev path is, or why it cannot be used: the same checks a start
// makes, so a bad pick is refused here rather than ignored later.
bool describe_dev_path(const DirectHome& h, int slot, const std::string& path, std::string* note) {
    if (path.empty()) {
        *note = slot == kDevCore ? "the title's core" : "bundled";
        return true;
    }
    const fs::path p = retro::corelink::utf8_path(path);
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) {
        *note = "no such file";
        return false;
    }
    std::string err;
    if (slot == kDevCore) {
        retcomm::hub::CoreSidecar sc;
        if (!retcomm::hub::read_core_sidecar(p, sc, &err)) {
            *note = "not a core: " + err;
            return false;
        }
        retcomm::hub::CoreSidecar title;
        if (!h.d.title.core.empty() && retcomm::hub::read_core_sidecar(h.d.title.core, title, nullptr) &&
            title.id != sc.id) {
            *note = "a " + sc.id + " core; this title runs " + title.id;
            return false;
        }
        // The game package pins a module ABI; a core built for another one
        // refuses it at load, so the pick is refused here instead.
        if (!h.d.args.package.empty()) {
            const int pabi = retcomm::hub::package_module_abi(h.d.args.package);
            const int cabi = pabi < 0 ? -1
                                      : retcomm::hub::core_module_abi(
                                            retcomm::hub::current_exe_path(), p);
            if (pabi >= 0 && cabi >= 0 && cabi != pabi) {
                *note = sc.id + " " + sc.version + " is module ABI " + std::to_string(cabi) +
                        "; this game is built for " + std::to_string(pabi) +
                        " (rebuild the game to use it)";
                return false;
            }
        }
        *note = sc.id + " " + sc.version;
        return true;
    }
    if (slot == kDevRunner) {
        retro::corelink::RunnerVersion v;
        if (!retro::corelink::probe_runner(p, v, &err)) {
            *note = "not a runner: " + err;
            return false;
        }
        if (!v.compatible()) {
            *note = "runner " + v.version + " speaks another link or ABI major";
            return false;
        }
        *note = "runner " + v.version;
        return true;
    }
    const auto ver = retcomm::hub::probe_version(p, &err);
    if (ver.empty()) {
        *note = "not a hub: " + err;
        return false;
    }
    auto num = [&](const char* k) {
        const auto it = ver.find(k);
        try {
            return it == ver.end() ? 0 : std::stoi(it->second);
        } catch (...) {
            return 0;
        }
    };
    if (num("direct_mode") < 4 || (h.d.title_mode && num("title_app") < 1)) {
        *note = "hub " + (ver.count("version") ? ver.at("version") : std::string("?")) +
                " cannot run this " + (h.d.title_mode ? "title app" : "Direct mode");
        return false;
    }
    *note = "hub " + (ver.count("version") ? ver.at("version") : std::string("?")) +
            (num("updates") < 1 ? " (no Update page)" : "");
    return true;
}

void load_dev_draft(DirectHome& h, HubModel& hub) {
    for (int i = 0; i < 3; ++i) {
        h.dev_draft[static_cast<size_t>(i)] = dev_config_path(hub.cfg, i);
        h.dev_bad[static_cast<size_t>(i)] =
            !describe_dev_path(h, i, h.dev_draft[static_cast<size_t>(i)], &h.dev_note[static_cast<size_t>(i)]);
    }
}

void begin_dev_pick(DirectHome& h, int slot) {
    if (!h.dev_pick) h.dev_pick = std::make_shared<DevPick>();
    {
        std::lock_guard<std::mutex> lock(h.dev_pick->mu);
        if (h.dev_pick->busy) return;
        h.dev_pick->busy = true;
        h.dev_pick->answered = false;
        h.dev_pick->slot = slot;
    }
    const std::string& cur = h.dev_draft[static_cast<size_t>(slot)];
    const std::string start =
        cur.empty() ? std::string() : retro::corelink::path_utf8(retro::corelink::utf8_path(cur).parent_path());
    SDL_ShowOpenFileDialog(on_dev_pick_dialog, new std::shared_ptr<DevPick>(h.dev_pick), h.window,
                           nullptr, 0, start.empty() ? nullptr : start.c_str(), false);
}

void take_dev_pick(DirectHome& h) {
    if (!h.dev_pick) return;
    std::string path, error;
    int slot = 0;
    {
        std::lock_guard<std::mutex> lock(h.dev_pick->mu);
        if (!h.dev_pick->answered) return;
        h.dev_pick->answered = false;
        path = h.dev_pick->path;
        error = h.dev_pick->error;
        slot = h.dev_pick->slot;
    }
    const auto i = static_cast<size_t>(slot);
    if (!error.empty()) {
        h.dev_note[i] = "the file dialog failed: " + error;
        h.dev_bad[i] = true;
        return;
    }
    if (path.empty()) return; // cancelled
    std::string note;
    if (!describe_dev_path(h, slot, path, &note)) {
        // Refused: the draft keeps what it had, the row says why.
        h.dev_note[i] = "refused " + retro::corelink::utf8_path(path).filename().string() + ": " + note;
        h.dev_bad[i] = true;
        return;
    }
    h.dev_draft[i] = path;
    h.dev_note[i] = note;
    h.dev_bad[i] = false;
}

void load_tpak_state(DirectHome& h, HubModel& hub);

void open_direct_page(DirectHome& h, HubModel& hub, DirectPage p) {
    h.page = p;
    h.focus_pending = true;
    if (p == DirectPage::Update) {
        load_dev_draft(h, hub);
        if (!h.updates.running()) h.updates.start(direct_update_target(h, hub), false);
    }
    if (p == DirectPage::Mods) {
        hub.show_mods_page = true;
        hub.mods_focus_pending = true;
        mods_page_state().title_id.clear(); // rescan on entry
    }
    if (p == DirectPage::TransferPak) load_tpak_state(h, hub);
    if (p == DirectPage::Home) refresh_direct_mods(h);
}

enum class DirectAction { None, Play, Quit };

// The title's own cover, when its payload or title dir carries one: title.json
// `boxart`, else boxart.png / .jpg / .jpeg beside title.json or in the title
// dir (n64lle stages a port's assets/boxart.png there; docs/TITLE-APP.md).
fs::path direct_custom_boxart(const DirectHome& h) {
    std::error_code ec;
    if (!h.d.title.boxart.empty() && fs::is_regular_file(h.d.title.boxart, ec)) return h.d.title.boxart;
    std::vector<fs::path> dirs;
    if (h.d.title_mode) dirs.push_back(h.d.title.root);
    dirs.push_back(h.title_dir);
    for (const fs::path& d : dirs)
        for (const char* name : {"boxart.png", "boxart.jpg", "boxart.jpeg"})
            if (!d.empty() && fs::is_regular_file(d / name, ec)) return d / name;
    return {};
}

// At launch: the custom cover, or libretro's (the library's fetcher, by the
// title's name and ROM file names, with RomM and local art out of it). A
// cached cover is used without asking the network again.
void start_direct_boxart(DirectHome& h, const HubModel& hub) {
    if (const fs::path custom = direct_custom_boxart(h); !custom.empty()) {
        h.boxart = custom;
        std::fprintf(stderr, "retro-hub: boxart: %s (the title's own)\n",
                     retro::corelink::path_utf8(custom).c_str());
        return;
    }
    if (h.platform.empty()) return;
    retcomm::Title t;
    t.id = h.title_key;
    t.name = h.name;
    t.platform = h.platform;
    if (h.d.title_mode) t.rom_identity.filenames = h.d.title.rom.file_names;
    retcomm::AppConfig cfg = hub.cfg;
    cfg.romm.sync_boxart = false;
    cfg.prefer_local_boxart = false;
    const fs::path rom = retro::corelink::utf8_path(h.d.args.rom);
    h.boxart_job = std::async(std::launch::async, [paths = hub.paths, cfg, t, rom] {
        const retcomm::hub::BoxartFetchResult r =
            retcomm::hub::ensure_remote_boxart(paths, cfg, t, rom, "");
        std::fprintf(stderr, "retro-hub: boxart: %s%s%s\n",
                     r.ok ? retro::corelink::path_utf8(r.path).c_str() : "none",
                     r.message.empty() ? "" : " -- ", r.message.c_str());
        return r.ok ? r.path : fs::path();
    });
}

void take_direct_boxart(DirectHome& h) {
    if (h.boxart_job.valid() &&
        h.boxart_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        h.boxart = h.boxart_job.get();
}

void draw_direct_info(DirectHome& h, const HubModel& hub, const Theme& th,
                      retcomm::hub::BoxartCache& boxart) {
    ImGui::BeginChild("direct_info", ImVec2(0, 0), ImGuiChildFlags_Borders);
    if (const retcomm::hub::BoxartTexture* tex =
            h.boxart.empty() ? nullptr : boxart.get("direct:" + h.title_key, h.boxart);
        tex && tex->width > 0 && tex->height > 0) {
        const float avail = ImGui::GetContentRegionAvail().x;
        const float max_h = std::max(120.f, ImGui::GetWindowHeight() * 0.45f);
        float w = std::min(avail, 360.f);
        float hgt = w * static_cast<float>(tex->height) / static_cast<float>(tex->width);
        if (hgt > max_h) {
            w *= max_h / hgt;
            hgt = max_h;
        }
        ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), ImVec2(w, hgt));
        ImGui::Dummy(ImVec2(0, 8));
    }
    ImGui::SetWindowFontScale(1.6f);
    ImGui::TextWrapped("%s", h.name.c_str());
    ImGui::SetWindowFontScale(1.f);
    std::string sub = platform_label(h.platform);
    if (!h.cartid.empty()) sub += " \xC2\xB7 " + h.cartid;
    if (!h.region.empty()) sub += " \xC2\xB7 region " + h.region;
    ImGui::TextColored(th.text_muted, "%s", sub.c_str());

    ImGui::Dummy(ImVec2(0, 14));
    ImGui::TextColored(th.text_muted, "Core");
    if (!h.desc_ready) {
        ImGui::TextDisabled("Asking the core what it declares...");
    } else if (h.desc.ok) {
        ImGui::Text("%s %s", h.desc.core_id.c_str(), h.desc.core_version.c_str());
    } else {
        ImGui::TextColored(th.warn, "Its declarations are unavailable");
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped("%s", h.desc.error.c_str());
        ImGui::PopStyleColor();
    }

    ImGui::Dummy(ImVec2(0, 14));
    ImGui::TextColored(th.text_muted, "Files");
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    auto row = [](const char* k, const std::string& v) {
        if (v.empty()) return;
        ImGui::TextWrapped("%s  %s", k, v.c_str());
    };
    row("Game  ", h.d.args.package.empty() ? h.d.args.core.string() : h.d.args.package.string());
    row("Core  ", h.d.args.core.string());
    row("ROM   ", h.d.args.rom);
    row("Title ", h.title_dir.string());
    {
        const std::string base = direct_base_id(h, hub);
        const retcomm::InstalledRomhack* r = retcomm::find_romhack(h.romhacks, base);
        row("Saves ", retcomm::base_save_dir(hub.paths.data_dir, h.title_key, base,
                                             r && r->saves_shared)
                          .string());
    }
    if (h.d.title_mode) row("Data  ", h.d.data.dir.string());
    ImGui::PopStyleColor();
    ImGui::EndChild();
}

DirectAction draw_direct_actions(DirectHome& h, HubModel& hub, const Theme& th) {
    DirectAction act = DirectAction::None;
    ImGui::BeginChild("direct_actions", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
    const float w = ImGui::GetContentRegionAvail().x;
    const float big = ImGui::GetTextLineHeight() * 2.4f;
    const bool have_rom = !h.d.args.rom.empty();
    if (h.d.title_mode && !have_rom) {
        // No ROM yet: choosing one is the only thing to do first.
        bool picking = false;
        if (h.pick) {
            std::lock_guard<std::mutex> lock(h.pick->mu);
            picking = h.pick->busy;
        }
        take_direct_focus(h);
        ImGui::BeginDisabled(picking);
        if (good_button(picking ? "Choosing..." : "Choose ROM\xE2\x80\xA6", th, ImVec2(w, big)))
            begin_title_rom_pick(h);
        ImGui::EndDisabled();
        const std::string& label = h.d.title.rom.label;
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        ImGui::TextWrapped("%s needs %s. It is checked, then remembered.", h.name.c_str(),
                           label.empty() ? "its ROM image" : label.c_str());
        ImGui::PopStyleColor();
    }
    if (!h.rom_note.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, h.rom_note_bad ? th.warn : th.text_muted);
        ImGui::TextWrapped("%s", h.rom_note.c_str());
        ImGui::PopStyleColor();
    }
    {
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float upd_w = std::max(120.f, w * 0.32f);
        ImGui::BeginDisabled(!have_rom);
        if (have_rom) take_direct_focus(h);
        if (good_button("Play", th, ImVec2(w - upd_w - gap, big))) act = DirectAction::Play;
        ImGui::EndDisabled();
        ImGui::SameLine(0.f, gap);
        // The game, its core, the runner and this hub (hub_update.hpp).
        const int n = h.updates.attention();
        const std::string label =
            h.updates.running() ? std::string("Update...")
                                : (n ? "Update (" + std::to_string(n) + ")" : std::string("Update"));
        if (ImGui::Button((label + "###update").c_str(), ImVec2(upd_w, big)))
            open_direct_page(h, hub, DirectPage::Update);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("Check for a newer game, core, runner and hub, and install them.");
    }
    if (h.d.title_mode && have_rom) {
        if (ImGui::Button("Choose another ROM\xE2\x80\xA6", ImVec2(w, 0))) begin_title_rom_pick(h);
    }
    if (!h.status.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, h.status_bad ? th.warn : th.text_muted);
        ImGui::TextWrapped("%s", h.status.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0, 10));

    // The core's settings page, straight to either of its tabs.
    {
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float half = (w - gap) * 0.5f;
        auto open_tab = [&](bool gamepads) {
            open_core_settings(hub, h.platform, h.title_key, h.name, h.d.args.core,
                               h.d.args.package, h.desc_ready ? &h.desc : nullptr,
                               /*direct=*/true, h.title_dir, h.d.args.default_options, h.d.title_mode);
            core_settings_page().gamepads_tab = gamepads;
        };
        if (ImGui::Button("System", ImVec2(half, 0))) open_tab(false);
        ImGui::SameLine(0.f, gap);
        if (ImGui::Button("Gamepads", ImVec2(half, 0))) open_tab(true);
    }
    ImGui::Dummy(ImVec2(0, 6));

    if (ImGui::Button("Mods", ImVec2(w, 0))) open_direct_page(h, hub, DirectPage::Mods);
    ImGui::BeginDisabled(!have_rom);
    if (ImGui::Button("Netplay", ImVec2(w, 0))) open_direct_page(h, hub, DirectPage::Netplay);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(have_rom ? "Play this game online or on your network."
                                   : "Choose the ROM first: a match runs it.");
    if (h.tpak_supported) {
        if (ImGui::Button("Transfer Pak Support\xE2\x80\xA6", ImVec2(w, 0))) h.tpak_open = true;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("Pokemon Red, Blue and Yellow for Transfer Pak netplay lobbies.");
    }
    if (!h.session_notes.empty()) {
        ImGui::Dummy(ImVec2(0, 4));
        ImGui::TextColored(th.text_muted, "Last session");
        ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
        for (const std::string& l : h.session_notes) ImGui::TextWrapped("%s", l.c_str());
        ImGui::PopStyleColor();
    }

    ImGui::Dummy(ImVec2(0, 18));
    if (ImGui::Button("Quit", ImVec2(w, 0))) act = DirectAction::Quit;
    ImGui::EndChild();
    return act;
}

// Header band of a page under Home: Back, and what the page is.
bool draw_direct_subpage_header(const Theme& th, const char* title) {
    const bool back = ImGui::Button("Back");
    ImGui::SameLine();
    ImGui::SetWindowFontScale(1.3f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(th.text_muted, "%s", title);
    ImGui::SetWindowFontScale(1.f);
    ImGui::Separator();
    return back;
}

// The Update page: one row per piece, what runs and what is published, and
// what can be done about it. Installs land in the data dir; the hub and core
// are picked up by the next start (Restart), the runner by the next Play.
// With developer options on (Core Settings), the core, runner and hub rows
// also take a binary from disk (Browse), applied by Save & Restart.
void draw_direct_updates(DirectHome& h, HubModel& hub, const Theme& th) {
    const bool running = h.updates.running();
    const DirectUpdates::Items items = h.updates.items();
    const bool dev = kLocalBuild && hub.cfg.show_developer_options;
    int installable = 0;
    bool restart = h.restart_needed;
    for (int i = 0; i < 4; ++i) {
        installable += items[static_cast<size_t>(i)].available;
        // The runner needs no restart: every Play looks for the newest.
        restart = restart || (i != 2 && items[static_cast<size_t>(i)].installed);
    }
    bool picking = false;
    if (h.dev_pick) {
        std::lock_guard<std::mutex> lock(h.dev_pick->mu);
        picking = h.dev_pick->busy;
    }

    const float footer_h = ImGui::GetFrameHeightWithSpacing() + 8.f;
    ImGui::BeginChild("direct_updates", ImVec2(0, -footer_h), ImGuiChildFlags_NavFlattened);
    // Actions first, so the focus ring lands on the one that matters.
    if (restart) {
        take_direct_focus(h);
        ImGui::BeginDisabled(running);
        if (accent_button("Restart now", th, ImVec2(180, 0))) h.restart = true;
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    ImGui::BeginDisabled(running || installable == 0);
    if (installable) take_direct_focus(h);
    const std::string inst = "Install " + std::to_string(installable) + " update" +
                             (installable == 1 ? "" : "s");
    if (good_button(installable ? inst.c_str() : "Install updates", th, ImVec2(200, 0)))
        h.updates.start(direct_update_target(h, hub), true);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(running);
    take_direct_focus(h);
    if (ImGui::Button("Check again", ImVec2(150, 0)))
        h.updates.start(direct_update_target(h, hub), false);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    if (running)
        ImGui::TextColored(th.text_muted, "%s", h.updates.installing() ? "Installing..." : "Checking...");
    else if (restart)
        ImGui::TextColored(th.warn, "Restart to use what was installed.");
    ImGui::Dummy(ImVec2(0, 8));

    for (int i = 0; i < 4; ++i) {
        const retcomm::hub::UpdateItem& it = items[static_cast<size_t>(i)];
        ImGui::PushID(i);
        ImGui::BeginChild("row", ImVec2(0, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY |
                              ImGuiChildFlags_NavFlattened);
        ImGui::SetWindowFontScale(1.25f);
        ImGui::TextUnformatted(DirectUpdates::kNames[i]);
        ImGui::SetWindowFontScale(1.f);
        ImGui::SameLine(160.f);
        const std::string cur = it.current.empty() ? std::string("-") : it.current;
        if (!it.latest.empty() && it.latest != it.current)
            ImGui::Text("%s  \xE2\x86\x92  %s", cur.c_str(), it.latest.c_str());
        else
            ImGui::TextUnformatted(cur.c_str());
        if (!h.updates.have()) {
            ImGui::TextDisabled("Not checked yet.");
        } else {
            const ImVec4 col = !it.ok ? th.warn
                               : (it.available || it.manual || it.installed) ? th.accent
                                                                             : th.text_muted;
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextWrapped("%s", it.message.c_str());
            ImGui::PopStyleColor();
        }
        if (!it.link.empty() && ImGui::Button("Open release page"))
            SDL_OpenURL(it.link.c_str());
        if (dev && i >= 1) {
            const int slot = i - 1; // core, runner, hub
            const auto si = static_cast<size_t>(slot);
            // Direct mode's core is its command line's: a dev core cannot win.
            const bool core_locked = slot == kDevCore && (h.d.core_given || !h.d.title_mode);
            ImGui::BeginDisabled(picking || core_locked);
            if (ImGui::Button("Browse\xE2\x80\xA6")) begin_dev_pick(h, slot);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            const std::string& path = h.dev_draft[si];
            const bool changed = path != dev_config_path(hub.cfg, slot);
            std::string line = core_locked ? std::string("Direct mode runs the core its command line names.")
                                           : (path.empty() ? std::string("Default") : path);
            if (!core_locked && !h.dev_note[si].empty()) line += "  (" + h.dev_note[si] + ")";
            if (changed) line += "  -- Save & Restart to use";
            ImGui::PushStyleColor(ImGuiCol_Text, h.dev_bad[si] ? th.warn
                                                 : changed      ? th.accent
                                                                : th.text_muted);
            ImGui::TextWrapped("%s", line.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
    ImGui::TextWrapped("Updates install into %s, never into the app itself.",
                       hub.paths.data_dir.string().c_str());
    ImGui::PopStyleColor();
    ImGui::EndChild();

    // Footer: the startup check (saved as it is toggled) on the left; with
    // developer options, the dev paths' Reset and Save & Restart on the right.
    ImGui::Separator();
    bool on_start = hub.cfg.check_updates_on_startup;
    if (ImGui::Checkbox("Check for updates on startup", &on_start)) {
        hub.cfg.check_updates_on_startup = on_start;
        std::string err;
        if (!retcomm::save_app_config(hub.paths.config_path, hub.cfg, &err))
            set_direct_status(h, "The setting was not saved: " + err, true);
    }
    if (dev) {
        constexpr float kSaveW = 170.f, kResetW = 160.f;
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - kSaveW - kResetW - gap);
        ImGui::BeginDisabled(running);
        if (ImGui::Button("Reset to Defaults", ImVec2(kResetW, 0))) {
            for (int i = 0; i < 3; ++i) {
                h.dev_draft[static_cast<size_t>(i)].clear();
                h.dev_bad[static_cast<size_t>(i)] = false;
                describe_dev_path(h, i, "", &h.dev_note[static_cast<size_t>(i)]);
            }
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
            ImGui::SetTooltip("Back to the bundled core, runner and hub (and any installed\n"
                              "updates). Save & Restart applies it.");
        ImGui::SameLine(0.f, gap);
        if (accent_button("Save & Restart", th, ImVec2(kSaveW, 0))) {
            for (int i = 0; i < 3; ++i)
                dev_config_path(hub.cfg, i) = h.dev_draft[static_cast<size_t>(i)];
            std::string err;
            if (retcomm::save_app_config(hub.paths.config_path, hub.cfg, &err)) {
                std::fprintf(stderr, "retro-hub: dev paths saved: core '%s', runner '%s', hub '%s'\n",
                             hub.cfg.dev_core_path.c_str(), hub.cfg.dev_runner_path.c_str(),
                             hub.cfg.dev_hub_path.c_str());
                h.restart = true;
            } else {
                set_direct_status(h, "The dev paths were not saved: " + err, true);
            }
        }
        ImGui::EndDisabled();
    }
}

// A check or install finished (DirectUpdates::generation moved). After an
// install, a component whose release went in drops its dev path (a release
// always replaces a dev build), and the prompt's Install & Restart restarts
// when everything installed. After the launch's check, the prompt opens if
// anything wants the player.
void on_direct_updates_done(DirectHome& h, HubModel& hub) {
    const DirectUpdates::Items items = h.updates.items();
    if (h.updates.installing()) {
        bool failed = false, cleared = false;
        for (int i = 1; i < 4; ++i) {
            const retcomm::hub::UpdateItem& it = items[static_cast<size_t>(i)];
            failed = failed || !it.ok;
            if (!it.installed) continue;
            if (i != 2) h.restart_needed = true;
            std::string& path = dev_config_path(hub.cfg, i - 1);
            if (!path.empty()) {
                path.clear();
                h.dev_draft[static_cast<size_t>(i - 1)].clear();
                cleared = true;
            }
        }
        if (cleared) {
            h.restart_needed = true;
            std::string err;
            if (!retcomm::save_app_config(hub.paths.config_path, hub.cfg, &err))
                set_direct_status(h, "The dev paths were not cleared: " + err, true);
        }
        if (h.install_then_restart) {
            h.install_then_restart = false;
            if (failed) {
                set_direct_status(h, "Some updates did not install; see Update.", true);
                open_direct_page(h, hub, DirectPage::Update);
            } else if (h.restart_needed) {
                h.restart = true;
            } else {
                set_direct_status(h, "Updates installed; the next Play uses them.", false);
            }
        }
        return;
    }
    if (h.startup_check) {
        h.startup_check = false;
        const bool wanted = std::any_of(items.begin(), items.end(), [](const auto& it) {
            return it.available || it.manual;
        });
        // Not over a page the player went to, where the rows already say it.
        if (wanted && h.page == DirectPage::Home && !hub.show_core_settings) h.prompt_pending = true;
    }
}

// "Updates available", after the launch's check: install everything that can
// be installed in one go and restart, or look at the details, or not now.
void draw_direct_update_prompt(DirectHome& h, HubModel& hub, const Theme& th) {
    constexpr const char* kPrompt = "Updates available";
    if (h.prompt_pending) {
        ImGui::OpenPopup(kPrompt);
        h.prompt_pending = false;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(620.f, vp->WorkSize.x - 40.f), 0.f));
    if (!ImGui::BeginPopupModal(kPrompt, nullptr,
                                ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize))
        return;
    const DirectUpdates::Items items = h.updates.items();
    int installable = 0;
    for (int i = 0; i < 4; ++i) {
        const retcomm::hub::UpdateItem& it = items[static_cast<size_t>(i)];
        if (!it.available && !it.manual) continue;
        installable += it.available;
        ImGui::Text("%-7s %s  \xE2\x86\x92  %s", DirectUpdates::kNames[i],
                    it.current.empty() ? "-" : it.current.c_str(), it.latest.c_str());
        if (it.manual) {
            ImGui::PushStyleColor(ImGuiCol_Text, th.text_muted);
            ImGui::TextWrapped("%s", it.message.c_str());
            ImGui::PopStyleColor();
        }
    }
    ImGui::Dummy(ImVec2(0, 6));
    if (installable) {
        if (accent_button("Install & Restart", th, ImVec2(190, 0))) {
            h.install_then_restart = true;
            h.updates.start(direct_update_target(h, hub), true);
            set_direct_status(h, "Installing updates...", false);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
    }
    if (ImGui::Button("Details", ImVec2(120, 0))) {
        ImGui::CloseCurrentPopup();
        open_direct_page(h, hub, DirectPage::Update);
    }
    ImGui::SameLine();
    if (ImGui::Button("Not now", ImVec2(120, 0)) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Starts the session. False with *why set when it cannot, and the page says so.
bool start_direct_session(retcomm::hub::PlaySession& play, const DirectHome& h,
                          const HubModel& hub, std::string* why) {
    const retcomm::ResolvedRunner rr = retcomm::resolve_runner(hub.paths, hub.exe_dir);
    std::fprintf(stderr, "retro-hub: runner: %s: %s (%s)\n",
                 rr.source.empty() ? "none" : rr.source.c_str(),
                 rr.path.empty() ? "-" : rr.path.string().c_str(), rr.note.c_str());
    if (rr.path.empty()) {
        *why = "No usable retro-core-runner was found (" + rr.note +
               "). Place retro-core-runner beside retro-hub, or set RETRO_CORE_RUNNER.";
        return false;
    }
    if (!h.d.args.package.empty() && rr.game_package == 0) {
        *why = "The " + rr.source + " runner " + corelink_version_label(rr) + " at " +
               rr.path.string() + " cannot load a game package (no 'game_package 1' in --version).";
        return false;
    }
    retcomm::hub::PlayArgs args = h.d.args;
    apply_player_settings(args, hub.paths.data_dir, hub.exe_dir, h.platform, h.title_key);
    const fs::path session = hub.paths.data_dir / "sessions" / h.title_key;
    // Per base: a romhack's saves are its own (romhacks.hpp base_save_dir).
    const fs::path saves = session_save_dir(hub.paths.data_dir, h.title_key, h.title_dir, args);
    std::string err;
    limit_transfer_paks(args, rr);
    if (!play.start(args, rr.path, session, saves, &err)) {
        *why = "Cannot start " + args.core.string() + ": " + err;
        return false;
    }
    std::fprintf(stderr, "retro-hub: running %s (session %s, %zu option(s))\n",
                 h.name.c_str(), session.string().c_str(), args.options.size());
    return true;
}

void set_mod_profile(std::vector<std::string>& env, const fs::path& profile) {
    constexpr char prefix[] = "RETRO_TITLE_STATE_DIR=";
    env.erase(std::remove_if(env.begin(), env.end(), [&](const auto& item) {
        return item.rfind(prefix, 0) == 0;
    }), env.end());
    env.push_back(prefix + retro::corelink::path_utf8(profile));
}

retcomm::hub::NetplayModPlan resolve_direct_mod_plan(const fs::path& runner,
                                                    const retcomm::hub::PlayArgs& args,
                                                    const fs::path& title_dir,
                                                    const fs::path& state_dir,
                                                    const fs::path& reports) {
    using retro::corelink::path_utf8;
    if (runner.empty()) return {{}, "No usable runner was found to check gameplay mods."};
    if (args.rom.empty()) return {{}, "Choose the game's ROM before hosting a match."};
    const fs::path work = reports / std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    if (!fs::create_directories(work, ec)) {
        return {{}, "Could not create the gameplay mod check directory."};
    }
    const auto saved_choices = (state_dir.empty() ? title_dir : state_dir) / "mods.toml";
    const auto choices = work / "mods.toml";
    if (fs::exists(saved_choices, ec)) fs::copy_file(saved_choices, choices, ec);
    if (ec) return {{}, "Could not read the saved gameplay mod choices. " + ec.message()};
    const auto match_setting = read_toml_section(title_dir / "game.toml", "netplay.mod_options");
    if (!match_setting.empty()) {
        const auto package = match_setting.find("package");
        const auto setting = match_setting.find("setting");
        if (package == match_setting.end() || package->second.empty() || setting == match_setting.end()) {
            return {{}, "The title's match mod setting needs a package and an option value."};
        }
        const std::map<std::string, std::string> overrides = {{package->second, setting->second}};
        std::string error;
        if (!retcomm::hub::stage_room_mod_options(retcomm::scan_game_mods(title_dir, {}, work), overrides, &error)) {
            return {{}, std::move(error)};
        }
    }
    retro::corelink::SpawnSpec spec;
    spec.args = {path_utf8(runner), "--resolve-mod-plan", "--core", path_utf8(args.core),
                 "--rom", args.rom, "--title-dir", path_utf8(title_dir), "--out", path_utf8(work)};
    if (!args.package.empty()) {
        spec.args.insert(spec.args.end(), {"--package", path_utf8(args.package)});
    }
    if (const auto base = args.options.find(retcomm::kRomhackOption); base != args.options.end()) {
        spec.args.insert(spec.args.end(), {"--opt", base->first + "=" + base->second});
    }
    spec.env = args.env;
    set_mod_profile(spec.env, work);
    spec.log = work / "runner.log";
    std::string why;
    const auto code = retro::corelink::run_to_completion(spec, -1, &why);
    if (!code) return {{}, "Could not check gameplay mods. " + why};
    if (*code == 0) {
        std::ifstream log(spec.log);
        std::string line;
        const std::string prefix = "mod-plan\t1\t";
        while (std::getline(log, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind(prefix, 0) != 0) continue;
            const std::string plan = line.substr(prefix.size());
            if (retcomm::hub::valid_room_mod_plan(plan)) {
                auto mods = retcomm::selected_n64_match_mods(retcomm::scan_game_mods(title_dir, {}, work));
                if (mods.empty() != plan.empty()) {
                    return {{}, "The verified gameplay plan differs from the saved mod choices."};
                }
                log.close();
                fs::remove(spec.log, ec);
                fs::remove(choices, ec);
                fs::remove(work, ec);
                return {plan, {}, std::move(mods)};
            }
            break;
        }
    }
    return {{}, "Could not verify gameplay mods. See " + path_utf8(spec.log)};
}

// The lobby identity of this exact build: the title's version plus the core's
// and the package's sha256, so only players who can simulate identically see
// each other (recomp-ai-rules NETPLAY.md §4). Worked out once per run.
void prepare_net_scope(DirectHome& h, HubModel& hub) {
    if (h.net_scope_ready) return;
    h.net_scope_ready = true;
    retcomm::hub::NetplayScope& sc = h.net_scope;
    sc.title = h.name;
    sc.game_name = h.name;
    const std::string version =
        h.d.title_mode && !h.d.title.version.empty() ? h.d.title.version : "dev";
    const std::string core_sha = retcomm::file_sha256_hex(h.d.args.core);
    const std::string pkg_sha =
        h.d.args.package.empty() ? std::string() : retcomm::file_sha256_hex(h.d.args.package);
    sc.pin = version + "+c" + core_sha.substr(0, 10) +
             (pkg_sha.empty() ? std::string() : ".p" + pkg_sha.substr(0, 10));
    sc.max_slots = 4;
    const auto netplay = read_toml_section(h.title_dir / "game.toml", "netplay");
    const auto recover_connection = netplay.find("recover_connection");
    sc.recover_connection = recover_connection != netplay.end() && recover_connection->second == "true";
    const auto match_mods = netplay.find("gameplay_mods");
    if (match_mods != netplay.end() && match_mods->second == "true") {
        sc.resolve_mod_plan = [&h, &hub] {
            retcomm::hub::PlayArgs args = h.d.args;
            apply_player_settings(args, hub.paths.data_dir, hub.exe_dir, h.platform, h.title_key);
            return std::async(std::launch::async,
                [paths = hub.paths, exe_dir = hub.exe_dir, title_dir = h.title_dir, state_dir = h.mods_state_dir,
                 key = h.title_key, args = std::move(args)] {
                    const auto runner = retcomm::resolve_runner(paths, exe_dir);
                    return resolve_direct_mod_plan(runner.path, args, title_dir, state_dir,
                                                   paths.data_dir / "netplay" / key / "mod-plan");
                });
        };
    }
    const auto max_players = netplay.find("max_players");
    if (max_players != netplay.end() && max_players->second.size() == 1 &&
        max_players->second[0] >= '2' && max_players->second[0] <= '8') {
        sc.max_slots = max_players->second[0] - '0';
    }
    const auto eeprom = netplay.find("eeprom_bytes");
    if (eeprom != netplay.end() && (eeprom->second == "512" || eeprom->second == "2048")) {
        sc.eeprom_bytes = eeprom->second == "512" ? 512 : 2048;
        const auto writeback = netplay.find("eeprom_writeback");
        sc.eeprom_writeback = writeback != netplay.end() && writeback->second == "true";
        sc.read_eeprom = [&h, &hub, size = sc.eeprom_bytes](std::string* data, std::string* error) {
            retcomm::hub::PlayArgs args = h.d.args;
            apply_player_settings(args, hub.paths.data_dir, hub.exe_dir, h.platform, h.title_key);
            const fs::path file = session_save_dir(hub.paths.data_dir, h.title_key, h.title_dir, args) / "eeprom.sav";
            std::error_code ec;
            data->assign(size, '\xff');
            if (!fs::exists(file, ec) && !ec) return true;
            std::ifstream stream(file, std::ios::binary);
            if (ec || !stream.read(data->data(), static_cast<std::streamsize>(size)) ||
                stream.peek() != std::char_traits<char>::eof() || stream.bad()) {
                *error = "The campaign save could not be read as a complete cartridge save.";
                return false;
            }
            return true;
        };
    }
    sc.tpak_supported = h.tpak_supported;
    sc.room_choices = [&h, &hub] {
        retcomm::hub::PlayArgs args = h.d.args;
        apply_player_settings(args, hub.paths.data_dir, hub.exe_dir, h.platform, h.title_key);
        std::vector<retcomm::hub::NetplayChoice> choices;
        for (const auto& o : h.desc.options) {
            if (!retcomm::hub::room_option(o)) continue;
            const auto selected = args.options.find(o.key);
            choices.push_back({o.key, o.label,
                selected == args.options.end() ? o.default_value : selected->second, o.values});
        }
        return choices;
    };
    const fs::path data = hub.paths.data_dir;
    const std::string platform = h.platform;
    sc.tpak_problem = [data, platform]() -> std::string {
        const auto lib = retcomm::hub::load_tpak_library(data, platform);
        std::string err;
        if (!lib.complete())
            return "Set Pokemon Red, Blue and Yellow in Transfer Pak Support first.";
        if (!retcomm::hub::recheck_tpak_library(lib, &err)) return err;
        return {};
    };
    sc.match_running = [&h] { return h.net_playing || h.net_launch.has_value(); };
    // A VRU seat (a NETPLAY data accessory) cannot join a match yet: its
    // bytes are not replicated to the peers, and the runner refuses it too.
    // Asked every frame by the room: input.ini is re-read once a second.
    struct VruCheck {
        std::uint64_t at_ns = 0;
        std::string answer;
    };
    sc.match_problem = [data, platform, check = std::make_shared<VruCheck>()]() -> std::string {
        const std::uint64_t now = SDL_GetTicksNS();
        if (check->at_ns && now - check->at_ns < 1000000000ull) return check->answer;
        check->at_ns = now;
        check->answer.clear();
        const retcomm::hub::PlatformInput in = retcomm::hub::load_platform_input(data, platform);
        for (int s = 0; s < retcomm::hub::kInputSeats; ++s) {
            if (in.paks[static_cast<size_t>(s)].kind != retcomm::hub::SeatPak::Vru) continue;
            check->answer = "VRU Microphone is not available in netplay yet (player " +
                            std::to_string(s + 1) +
                            " holds it: set that seat's Pak to None on the Gamepads tab).";
            break;
        }
        return check->answer;
    };
    // A Transfer Pak lobby: this player's pak is their first seat's (Gamepads).
    sc.local_pak = [data, platform]() {
        retcomm::hub::NetplayPak pak;
        const retcomm::hub::PlatformInput in = retcomm::hub::load_platform_input(data, platform);
        const retcomm::hub::SeatPak& sp = in.paks[0];
        if (sp.kind != retcomm::hub::SeatPak::TransferPak || sp.gb_rom.empty()) {
            pak.note = "no Transfer Pak on your first seat (Gamepads): you play without one.";
            return pak;
        }
        const int cart = retcomm::hub::supported_gb_rom_by_sha256(retcomm::file_sha256_hex(sp.gb_rom));
        if (cart < 0) {
            pak.note = fs::path(sp.gb_rom).filename().string() +
                       " is not Pokemon Red, Blue or Yellow (the supported dumps): you play without a pak.";
            return pak;
        }
        std::error_code ec;
        if (!sp.gb_save.empty() && fs::is_regular_file(sp.gb_save, ec)) {
            std::ifstream in_save(sp.gb_save, std::ios::binary);
            pak.save.assign(std::istreambuf_iterator<char>(in_save), {});
        } else {
            std::string err;
            pak.save.assign(retcomm::hub::gb_cart_ram_bytes(sp.gb_rom, &err), '\xFF');
        }
        pak.cart = cart;
        return pak;
    };
    sc.cart_rom = [data, platform](int i) {
        const auto lib = retcomm::hub::load_tpak_library(data, platform);
        return i >= 0 && i < retcomm::hub::kSupportedGbRoms ? lib.path[static_cast<std::size_t>(i)]
                                                          : std::string();
    };
    sc.pak_dir = (data / "netplay" / h.title_key / "paks").string();
    sc.launch = [&h](const retcomm::hub::NetplayLaunch& l) -> std::string {
        std::string err;
        if (retcomm::hub::netplay_runner_args(l, &err).empty()) return err;
        h.net_launch = l;
        return {};
    };
    std::fprintf(stderr, "retro-hub: netplay identity %s \"%s\"\n", sc.pin.c_str(),
                 sc.game_name.c_str());
}

// ---- Direct mode as the overlay ----------------------------------------------------------------
//
// A title's own window, in the shell's look: the top bar with the title, a body, and the legend.
// Home is the cover and details on the left and what can be done on the right; every page under
// it (Updates, Transfer Pak Support, Details, Mods, Netplay, the core's settings) is a page of rows
// with Back in the top right. The same state and the same actions as the pages above.

void load_tpak_state(DirectHome& h, HubModel& hub) {
    using retcomm::hub::kSupportedGbRoms;
    h.tpak_lib = retcomm::hub::load_tpak_library(hub.paths.data_dir, h.platform);
    // Say up front whether what was saved still checks out.
    for (int i = 0; i < kSupportedGbRoms; ++i) {
        const size_t k = static_cast<size_t>(i);
        h.tpak_note[k].clear();
        h.tpak_bad[k] = false;
        const std::string& p = h.tpak_lib.path[k];
        if (p.empty()) continue;
        std::string sha, err;
        if (!retcomm::hub::verify_supported_gb_rom(i, p, &sha, &err)) {
            h.tpak_note[k] = err;
            h.tpak_bad[k] = true;
        } else if (sha != h.tpak_lib.sha256[k]) {
            h.tpak_note[k] = "Changed since it was saved; choose it again.";
            h.tpak_bad[k] = true;
        } else {
            h.tpak_note[k] = "Verified";
        }
    }
}

// One step back out of whatever is open. False at Home.
bool direct_step_back(DirectHome& h, HubModel& hub) {
    if (hub.show_core_settings) {
        if (core_settings_step_back(hub)) return true;
        CoreSettingsPage& p = core_settings_page();
        if (!p.dirty() && p.cap_target < 0 && p.hk_cap < 0) {
            close_core_settings(hub);
            h.focus_pending = true;
        }
        return true; // edits held: Save or Cancel decide
    }
    if (h.page == DirectPage::Mods && mods_page_state().detail) {
        mods_page_state().detail = false;
        return true;
    }
    if (h.page == DirectPage::Netplay && retcomm::hub::netplay_step_back()) return true;
    if (h.page != DirectPage::Home) {
        open_direct_page(h, hub, DirectPage::Home);
        return true;
    }
    return false;
}

void open_direct_core_settings(DirectHome& h, HubModel& hub, const char* section) {
    open_core_settings(hub, h.platform, h.title_key, h.name, h.d.args.core, h.d.args.package,
                       h.desc_ready ? &h.desc : nullptr, /*direct=*/true, h.title_dir,
                       h.d.args.default_options, h.d.title_mode);
    core_settings_page().section = section;
}

DirectAction draw_direct_home_overlay(DirectHome& h, HubModel& hub, const Theme& th,
                                      retcomm::hub::BoxartCache& boxart,
                                      const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    DirectAction act = DirectAction::None;
    ImGui::BeginChild("##dhome", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoScrollbar);
    const float total = ImGui::GetContentRegionAvail().x;
    const float left_w = std::clamp(total * 0.34f, 260.f, 440.f);
    const bool have_rom = !h.d.args.rom.empty();

    // The cover and what the title is.
    ov::begin_card("##dhero", "", left_w);
    if (const retcomm::hub::BoxartTexture* tex = h.boxart.empty() ? nullptr : boxart.get("direct:" + h.title_key, h.boxart);
        tex && tex->width > 0 && tex->height > 0) {
        const float avail = ImGui::GetContentRegionAvail().x;
        const float max_h = std::max(100.f, ImGui::GetMainViewport()->Size.y * (m.compact ? 0.34f : 0.42f));
        float w = std::min(avail, 300.f);
        float hgt = w * static_cast<float>(tex->height) / static_cast<float>(tex->width);
        if (hgt > max_h) {
            w *= max_h / hgt;
            hgt = max_h;
        }
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.f, (avail - w) * 0.5f));
        ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(tex->gl_id)), ImVec2(w, hgt));
        ImGui::Dummy(ImVec2(0, 6));
    }
    ImGui::SetWindowFontScale(1.3f);
    ImGui::TextWrapped("%s", h.name.c_str());
    ImGui::SetWindowFontScale(1.f);
    std::string sub = platform_label(h.platform);
    if (!h.cartid.empty()) sub += "  \xC2\xB7  " + h.cartid;
    if (!h.region.empty()) sub += "  \xC2\xB7  region " + h.region;
    ImGui::TextColored(th.text_muted, "%s", sub.c_str());
    if (!h.desc_ready) ImGui::TextColored(th.text_muted, "Asking the core what it declares...");
    else if (h.desc.ok) ImGui::TextColored(th.text_muted, "%s %s", h.desc.core_id.c_str(), h.desc.core_version.c_str());
    else ImGui::TextColored(th.warn, "The core's declarations are unavailable");
    ov::end_card();
    ImGui::SameLine(0, 16.f);

    // What can be done.
    ImGui::BeginChild("##dact", ImVec2(0, 0), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_None);
    const float w = ImGui::GetContentRegionAvail().x;
    if (h.d.title_mode && !have_rom) {
        bool picking = false;
        if (h.pick) {
            std::lock_guard<std::mutex> lock(h.pick->mu);
            picking = h.pick->busy;
        }
        take_direct_focus(h);
        ImGui::BeginDisabled(picking);
        if (ov::action_button(picking ? "Choosing..." : "Choose ROM...", true, w)) begin_title_rom_pick(h);
        ImGui::EndDisabled();
        const std::string& label = h.d.title.rom.label;
        ov::muted((h.name + " needs " + (label.empty() ? std::string("its ROM image") : label) +
                   ". It is checked, then remembered.")
                      .c_str());
        ImGui::Dummy(ImVec2(0, 4));
    }
    if (!h.rom_note.empty()) {
        if (h.rom_note_bad) ov::banner(h.rom_note.c_str());
        else ov::muted(h.rom_note.c_str());
    }
    ImGui::BeginDisabled(!have_rom);
    if (have_rom) take_direct_focus(h);
    if (ov::action_button("Play", true, w)) act = DirectAction::Play;
    ImGui::EndDisabled();
    if (!h.status.empty()) {
        if (h.status_bad) ov::banner(h.status.c_str());
        else ov::muted(h.status.c_str());
    }
    ImGui::Dummy(ImVec2(0, 6));
    if (h.d.title_mode && have_rom && ov::setting_row(m, "rom", "ROM", "Choose another...", nullptr))
        begin_title_rom_pick(h);

    if (ov::setting_row(m, "settings", "Settings", "Core options, video, accessories")) open_direct_core_settings(h, hub, "");
    if (ov::setting_row(m, "controls", "Controls", "Players, buttons")) open_direct_core_settings(h, hub, "Controls");
    if (ov::setting_row(m, "mods", "Mods", "")) open_direct_page(h, hub, DirectPage::Mods);
    if (ov::setting_row(m, "netplay", "Netplay", have_rom ? "Online and LAN" : "choose the ROM first", nullptr, have_rom))
        open_direct_page(h, hub, DirectPage::Netplay);
    {
        const int n = h.updates.attention();
        const std::string v = h.updates.running() ? std::string("checking...") : (n ? std::to_string(n) + " available" : std::string());
        if (ov::setting_row(m, "update", "Updates", v, "Check for a newer game, core, runner and hub, and install them."))
            open_direct_page(h, hub, DirectPage::Update);
    }
    if (h.tpak_supported &&
        ov::setting_row(m, "tpak", "Transfer Pak Support", h.tpak_lib.complete() ? "all three set" : "",
                        "Pokemon Red, Blue and Yellow for Transfer Pak netplay lobbies."))
        open_direct_page(h, hub, DirectPage::TransferPak);
    if (ov::setting_row(m, "details", "Details", "Files and the last session")) open_direct_page(h, hub, DirectPage::Details);
    if (ov::setting_row(m, "quit", "Quit", "")) act = DirectAction::Quit;
    ImGui::EndChild();
    ImGui::EndChild();
    return act;
}

void draw_direct_details_overlay(DirectHome& h, HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    (void)th;
    ImGui::BeginChild("##ddetails", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    ImGui::SetWindowFontScale(1.1f);
    ImGui::TextUnformatted("Details");
    ImGui::SetWindowFontScale(1.f);
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::BeginChild("##drows", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    if (!h.desc_ready) ov::value_row(m, "core", "Core", "asking the core what it declares...");
    else if (h.desc.ok) ov::value_row(m, "core", "Core", h.desc.core_id + " " + h.desc.core_version);
    else ov::value_row(m, "core", "Core", h.desc.error);
    auto row = [&](const char* id, const char* k, const std::string& v) {
        if (!v.empty()) ov::value_row(m, id, k, v);
    };
    row("game", "Game", h.d.args.package.empty() ? h.d.args.core.string() : h.d.args.package.string());
    row("corep", "Core file", h.d.args.core.string());
    row("rom", "ROM", h.d.args.rom);
    row("title", "Title folder", h.title_dir.string());
    {
        const std::string base = direct_base_id(h, hub);
        const retcomm::InstalledRomhack* r = retcomm::find_romhack(h.romhacks, base);
        row("saves", "Saves", retcomm::base_save_dir(hub.paths.data_dir, h.title_key, base, r && r->saves_shared).string());
    }
    if (h.d.title_mode) row("data", "Data", h.d.data.dir.string());
    if (!h.session_notes.empty()) {
        overlay_group_label("Last session");
        for (const std::string& l : h.session_notes) ov::muted(l.c_str());
    }
    ImGui::EndChild();
    ImGui::EndChild();
}

void draw_direct_tpak_overlay(DirectHome& h, HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    using retcomm::hub::kSupportedGbRoms;
    using retcomm::hub::supported_gb_rom;
    (void)th;
    take_tpak_pick(h, hub);
    ImGui::BeginChild("##dtpak", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    ImGui::SetWindowFontScale(1.1f);
    ImGui::TextUnformatted("Transfer Pak Support");
    ImGui::SetWindowFontScale(1.f);
    ov::muted("Transfer Pak lobbies need all three cartridges on every player's machine: each player's pak is simulated by "
              "everyone. Only these dumps are accepted; each file is checked when you choose it and again before a "
              "Transfer Pak lobby.");
    bool picking = false;
    if (h.tpak_pick) {
        std::lock_guard<std::mutex> lock(h.tpak_pick->mu);
        picking = h.tpak_pick->busy;
    }
    ImGui::BeginChild("##dtrows", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    for (int i = 0; i < kSupportedGbRoms; ++i) {
        const size_t k = static_cast<size_t>(i);
        const auto& rom = supported_gb_rom(i);
        ImGui::PushID(i);
        const std::string& p = h.tpak_lib.path[k];
        std::string sub = p.empty() ? std::string("Not set") : retro::corelink::utf8_path(p).filename().string();
        if (!h.tpak_note[k].empty()) sub += "  \xC2\xB7  " + h.tpak_note[k];
        if (ov::item_row(m, "row", rom.label, sub, picking && h.tpak_picking == i ? "choosing..." : p.empty() ? "Choose" : "Change",
                         h.tpak_bad[k] ? ov::kColWarn : ov::kColMuted, !picking))
            ov::open_picker("##tpick");
        const int pick = ov::picker(m, "##tpick", rom.label, {{"Choose a file...", rom.dump}, {"Clear", "Forget this cartridge"}}, -1);
        if (pick == 0) begin_tpak_pick(h, i);
        else if (pick == 1) {
            retcomm::hub::TransferPakLibrary lib = h.tpak_lib;
            lib.path[k].clear();
            lib.sha256[k].clear();
            std::string err;
            if (retcomm::hub::save_tpak_library(hub.paths.data_dir, h.platform, lib, &err)) {
                h.tpak_lib = lib;
                h.tpak_note[k].clear();
            } else {
                h.tpak_note[k] = "Not saved: " + err;
                h.tpak_bad[k] = true;
            }
        }
        ImGui::PopID();
    }
    if (h.tpak_lib.complete()) ov::muted("All three are set: you can host and join Transfer Pak lobbies.");
    else ov::muted("Set all three to host or join a Transfer Pak lobby.");
    ImGui::EndChild();
    ImGui::EndChild();
}

void draw_direct_updates_overlay(DirectHome& h, HubModel& hub, const Theme& th, const retcomm::hub::overlay::Metrics& m) {
    namespace ov = retcomm::hub::overlay;
    const bool running = h.updates.running();
    const DirectUpdates::Items items = h.updates.items();
    const bool dev = kLocalBuild && hub.cfg.show_developer_options;
    int installable = 0;
    bool restart = h.restart_needed;
    for (int i = 0; i < 4; ++i) {
        installable += items[static_cast<size_t>(i)].available;
        restart = restart || (i != 2 && items[static_cast<size_t>(i)].installed);
    }
    bool picking = false;
    if (h.dev_pick) {
        std::lock_guard<std::mutex> lock(h.dev_pick->mu);
        picking = h.dev_pick->busy;
    }
    ImGui::BeginChild("##dupd", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    ImGui::SetWindowFontScale(1.1f);
    ImGui::TextUnformatted("Updates");
    ImGui::SetWindowFontScale(1.f);
    ImGui::Dummy(ImVec2(0, 4));
    // The actions first, so the ring lands on the one that matters.
    if (restart) {
        take_direct_focus(h);
        ImGui::BeginDisabled(running);
        if (ov::action_button("Restart now", true, 0.f)) h.restart = true;
        ImGui::EndDisabled();
        ImGui::SameLine(0, 8.f);
    }
    ImGui::BeginDisabled(running || installable == 0);
    if (installable) take_direct_focus(h);
    const std::string inst = "Install " + std::to_string(installable) + " update" + (installable == 1 ? "" : "s");
    if (ov::action_button(installable ? inst.c_str() : "Install updates", installable > 0 && !restart, 0.f))
        h.updates.start(direct_update_target(h, hub), true);
    ImGui::EndDisabled();
    ImGui::SameLine(0, 8.f);
    ImGui::BeginDisabled(running);
    take_direct_focus(h);
    if (ov::action_button("Check again", false, 0.f)) h.updates.start(direct_update_target(h, hub), false);
    ImGui::EndDisabled();
    if (running) ov::muted(h.updates.installing() ? "Installing..." : "Checking...");
    else if (restart) ov::banner("Restart to use what was installed.");
    ImGui::Dummy(ImVec2(0, 4));

    ImGui::BeginChild("##duitems", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
    for (int i = 0; i < 4; ++i) {
        const retcomm::hub::UpdateItem& it = items[static_cast<size_t>(i)];
        ImGui::PushID(i);
        const std::string cur = it.current.empty() ? std::string("-") : it.current;
        const std::string right = !it.latest.empty() && it.latest != it.current ? cur + "  >  " + it.latest : cur;
        const std::string msg = h.updates.have() ? it.message : std::string("Not checked yet.");
        const ImU32 col = !h.updates.have() ? ov::kColMuted
                          : !it.ok          ? ov::kColWarn
                          : (it.available || it.manual || it.installed) ? ov::kColAccent
                                                                          : ov::kColMuted;
        if (ov::item_row(m, "row", DirectUpdates::kNames[i], msg, right, col) && !it.link.empty())
            SDL_OpenURL(it.link.c_str());
        if (dev && i >= 1) {
            const int slot = i - 1; // core, runner, hub
            const auto si = static_cast<size_t>(slot);
            const bool core_locked = slot == kDevCore && (h.d.core_given || !h.d.title_mode);
            const std::string& path = h.dev_draft[si];
            const bool changed = path != dev_config_path(hub.cfg, slot);
            std::string line = core_locked ? std::string("Direct mode runs the core its command line names.")
                                           : (path.empty() ? std::string("Default") : path);
            if (!core_locked && !h.dev_note[si].empty()) line += "  (" + h.dev_note[si] + ")";
            if (changed) line += "  -- Save & Restart to use";
            if (ov::setting_row(m, "dev", (std::string(DirectUpdates::kNames[i]) + " from a file").c_str(), line, nullptr,
                                !(picking || core_locked)))
                begin_dev_pick(h, slot);
        }
        ImGui::PopID();
    }
    {
        bool on_start = hub.cfg.check_updates_on_startup;
        if (ov::toggle_row(m, "startup", "Check for updates on startup", &on_start,
                           "Checks the game, core, runner and hub when this window opens, and asks before installing.")) {
            hub.cfg.check_updates_on_startup = on_start;
            std::string err;
            if (!retcomm::save_app_config(hub.paths.config_path, hub.cfg, &err))
                set_direct_status(h, "The setting was not saved: " + err, true);
        }
    }
    if (dev) {
        if (ov::setting_row(m, "reset", "Reset the developer paths", "Defaults",
                            "Back to the bundled core, runner and hub (and any installed updates). Save & Restart applies it.",
                            !running)) {
            for (int i = 0; i < 3; ++i) {
                h.dev_draft[static_cast<size_t>(i)].clear();
                h.dev_bad[static_cast<size_t>(i)] = false;
                describe_dev_path(h, i, "", &h.dev_note[static_cast<size_t>(i)]);
            }
        }
        if (ov::setting_row(m, "saverestart", "Save the developer paths and restart", "Save & Restart", nullptr, !running)) {
            for (int i = 0; i < 3; ++i) dev_config_path(hub.cfg, i) = h.dev_draft[static_cast<size_t>(i)];
            std::string err;
            if (retcomm::save_app_config(hub.paths.config_path, hub.cfg, &err)) h.restart = true;
            else set_direct_status(h, "The dev paths were not saved: " + err, true);
        }
    }
    ov::muted(("Updates install into " + hub.paths.data_dir.string() + ", never into the app itself.").c_str());
    ImGui::EndChild();
    ImGui::EndChild();
    (void)th;
}

// "Updates available", after the launch's check.
void draw_direct_update_prompt_overlay(DirectHome& h, HubModel& hub, const Theme& th) {
    namespace ov = retcomm::hub::overlay;
    if (h.prompt_pending) {
        ImGui::OpenPopup("##updprompt");
        h.prompt_pending = false;
    }
    const DirectUpdates::Items items = h.updates.items();
    int installable = 0;
    for (const auto& it : items) installable += it.available;
    bool details = false;
    const bool yes = ov::confirm_dialog(
        "##updprompt", "Updates available", "Install what was found and restart, or look at the details.",
        installable ? "Install & Restart" : "Details", true, [&] {
            ImGui::Dummy(ImVec2(0, 4));
            for (int i = 0; i < 4; ++i) {
                const retcomm::hub::UpdateItem& it = items[static_cast<size_t>(i)];
                if (!it.available && !it.manual) continue;
                ImGui::Text("%s   %s  >  %s", DirectUpdates::kNames[i], it.current.empty() ? "-" : it.current.c_str(),
                            it.latest.c_str());
                if (it.manual) ImGui::TextColored(th.text_muted, "%s", it.message.c_str());
            }
            ImGui::Dummy(ImVec2(0, 4));
            if (installable && ov::action_button("Details", false, 140.f)) {
                details = true;
                ImGui::CloseCurrentPopup();
            }
        });
    if (yes && installable) {
        h.install_then_restart = true;
        h.updates.start(direct_update_target(h, hub), true);
        set_direct_status(h, "Installing updates...", false);
    } else if (yes || details) {
        open_direct_page(h, hub, DirectPage::Update);
    }
}

// The whole frame: top bar, the page, the legend. Returns the action Home asked for.
DirectAction draw_direct_overlay(DirectHome& h, HubModel& hub, const Theme& th, retcomm::hub::BoxartCache& boxart,
                                 SDL_Window* window) {
    namespace ov = retcomm::hub::overlay;
    const ov::Metrics m = ov::metrics(ImGui::GetMainViewport()->Size);
    DirectAction act = DirectAction::None;
    set_overlay_mark(boxart);
    ov::top_bar(m, h.name, platform_label(h.platform),
                h.updates.running() ? (h.updates.installing() ? "Installing updates" : "Checking updates") : std::string());
    const bool sub_open = hub.show_core_settings || h.page != DirectPage::Home;
    if (sub_open) {
        const ImVec2 wp = ImGui::GetWindowPos();
        const float back_w = ImGui::CalcTextSize("Back").x + 44.f;
        const float clock_w = ImGui::CalcTextSize(ov::clock_text().c_str()).x;
        // Left of the clock and of the status pill (when there is one).
        const float pill_w = h.updates.running() ? ImGui::CalcTextSize(h.updates.installing() ? "Installing updates" : "Checking updates").x + 26.f + 16.f : 0.f;
        ImGui::SetCursorScreenPos(ImVec2(wp.x + ImGui::GetWindowWidth() - m.pad - clock_w - 16.f - pill_w - back_w,
                                         wp.y + (m.top - ImGui::GetFrameHeight() - 8.f) * 0.5f));
        if (ov::action_button("Back", false, back_w)) direct_step_back(h, hub);
    }
    ov::begin_body(m, "##direct_body");
    if (hub.show_core_settings) {
        draw_core_settings_panel(hub, th, boxart);
        if (!hub.show_core_settings) h.focus_pending = true;
    } else {
        switch (h.page) {
        case DirectPage::Mods: {
            const auto* b = retcomm::find_romhack(h.romhacks, direct_base_id(h, hub));
            g_mods_page_base = b ? std::optional<retcomm::InstalledRomhack>(*b) : std::nullopt;
            draw_shell_mods(hub, th, m);
            g_mods_page_base.reset();
            break;
        }
        case DirectPage::Update: draw_direct_updates_overlay(h, hub, th, m); break;
        case DirectPage::TransferPak: draw_direct_tpak_overlay(h, hub, th, m); break;
        case DirectPage::Details: draw_direct_details_overlay(h, hub, th, m); break;
        case DirectPage::Netplay:
            prepare_net_scope(h, hub);
            ImGui::BeginChild("netplay_page_host", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
            retcomm::hub::draw_netplay_page(hub, th, window, &h.net_scope);
            ImGui::EndChild();
            break;
        case DirectPage::Home:
            act = draw_direct_home_overlay(h, hub, th, boxart, m);
            draw_direct_update_prompt_overlay(h, hub, th);
            break;
        }
    }
    ov::end_body();
    ov::legend(m, {{"A", "Select"}, {"B", "Back"}}, {});
    return act;
}

// A match runs in its own save and mod profile. The room supplies negotiated
// gameplay settings and any initial cartridge or Transfer Pak bytes.
bool start_net_session(retcomm::hub::PlaySession& play, const DirectHome& h, const HubModel& hub,
                       const retcomm::hub::NetplayLaunch& l, std::string* why) {
    const retcomm::ResolvedRunner rr = retcomm::resolve_runner(hub.paths, hub.exe_dir);
    if (rr.path.empty()) {
        *why = "No usable retro-core-runner was found (" + rr.note + ").";
        return false;
    }
    if (rr.netplay == 0) {
        *why = "The " + rr.source + " runner at " + rr.path.string() +
               " was built without netplay ('netplay 1' in --version).";
        return false;
    }
    if (l.slots > h.net_scope.max_slots) {
        *why = "This game cannot use that many player seats.";
        return false;
    }
    std::string err;
    retcomm::hub::PlayArgs args = h.d.args;
    apply_player_settings(args, hub.paths.data_dir, hub.exe_dir, h.platform, h.title_key);
    // NETPLAY-flagged options join the match key. Every peer adopts the room's
    // validated host choices; other shared options take the core's defaults.
    // Except the BASE (system.romhack): the stock game in a romhack player's
    // place would be a silent substitution. It stays, so the match key admits
    // peers on the same base and refuses peers on another.
    if (!l.core_options.empty() && (!h.desc_ready || !h.desc.ok)) {
        *why = "The core description is unavailable; the room settings cannot be validated.";
        return false;
    }
    if (h.desc_ready && h.desc.ok) {
        if (!retcomm::hub::apply_room_options(h.desc.options, l.core_options, &args.options, why)) return false;
    }
    args.tpak_rom = {};
    args.tpak_save = {};
    for (std::size_t seat = 0; seat < args.vru_seat.size(); ++seat) {
        if (!args.vru_seat[seat]) continue;
        *why = "VRU Microphone is not available in netplay yet (player " + std::to_string(seat + 1) +
               " holds it: set that seat's Pak to None on the Gamepads tab).";
        return false;
    }
    // A runner built for the loadable netplay module reads its path from
    // RETRO_NETPLAY_MODULE (a runner with netplay linked in ignores it).
    // Unresolved is not fatal here: a module runner then refuses the match
    // itself, naming the missing module.
    // Only a runner that loads a module (rr.netplay_module_abi != 0) needs one.
    if (rr.netplay_module_abi != 0 && !std::getenv("RETRO_NETPLAY_MODULE")) {
        const retcomm::ResolvedNetplayModule nm =
            retcomm::resolve_netplay_module(hub.paths, hub.exe_dir, rr.netplay_module_abi);
        if (!nm.path.empty()) {
            set_process_env("RETRO_NETPLAY_MODULE", retro::corelink::path_utf8(nm.path));
            std::fprintf(stderr, "retro-hub: netplay module %s (%s, wire %u)\n",
                         retro::corelink::path_utf8(nm.path).c_str(), nm.source.c_str(),
                         nm.info.wire_version);
        } else {
            std::fprintf(stderr, "retro-hub: %s\n", nm.note.c_str());
        }
    }
    args.net_args = retcomm::hub::netplay_runner_args(l, &err);
    if (args.net_args.empty()) {
        *why = err;
        return false;
    }
    if (h.net_scope.recover_connection)
        args.net_args.push_back("--net-recover-connection");
    std::string argv;
    for (const auto& a : args.net_args) argv += " " + a;
    const fs::path base = hub.paths.data_dir / "netplay" / h.title_key /
                          ("session-" + std::to_string(l.session_id));
    std::error_code ec;
    fs::remove_all(base / "saves", ec);
    fs::create_directories(base / "saves", ec);
    if (ec) {
        *why = "Could not create the match save directory. " + ec.message();
        return false;
    }
    if (h.net_scope.resolve_mod_plan) {
        std::string selection;
        const auto installed = retcomm::scan_game_mods(h.title_dir, {}, h.mods_state_dir);
        if (!retcomm::n64_match_mods_toml(installed, l.gameplay_mods, &selection, why)) return false;
        std::ofstream out(base / "mods.toml", std::ios::binary | std::ios::trunc);
        out << selection;
        out.close();
        if (!out) {
            *why = "Could not write the match's gameplay mod profile.";
            return false;
        }
        set_mod_profile(args.env, base);
    }
    if (h.net_scope.eeprom_bytes) {
        if (l.eeprom.size() != h.net_scope.eeprom_bytes) {
            *why = "The host's campaign save is missing or incomplete.";
            return false;
        }
        std::ofstream out(base / "saves" / "eeprom.sav", std::ios::binary | std::ios::trunc);
        out.write(l.eeprom.data(), static_cast<std::streamsize>(l.eeprom.size()));
        out.close();
        if (!out) {
            *why = "Could not stage the host's campaign save for the match.";
            return false;
        }
        if (l.host && h.net_scope.eeprom_writeback) {
            const fs::path campaign = session_save_dir(hub.paths.data_dir, h.title_key, h.title_dir, args) /
                                      "eeprom.sav";
            args.net_args.insert(args.net_args.end(),
                {"--net-confirmed-eeprom", retro::corelink::path_utf8(campaign)});
        }
    }
    // Transfer Pak lobbies: every seat's cartridge and a copy of the save the
    // room exchanged. The copies are the match's; nobody's real save is
    // written (host-authoritative, NETPLAY.md §3).
    if (l.tpak) {
        for (std::size_t seat = 0; seat < l.tpak_rom.size(); ++seat) {
            if (l.tpak_rom[seat].empty() || l.tpak_save[seat].empty()) continue;
            const fs::path copy = base / "saves" / ("tpak" + std::to_string(seat + 1) + ".sav");
            fs::copy_file(l.tpak_save[seat], copy, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                *why = "Cannot stage seat " + std::to_string(seat + 1) + "'s Transfer Pak save: " +
                       ec.message();
                return false;
            }
            args.tpak_rom[seat] = l.tpak_rom[seat];
            args.tpak_save[seat] = copy;
        }
        limit_transfer_paks(args, rr);
    }
    if (!play.start(args, rr.path, base, base / "saves", &err)) {
        *why = "Cannot start the match: " + err;
        return false;
    }
    std::fprintf(stderr, "retro-hub: netplay match %u, seat %d of %d:%s\n", l.session_id,
                 l.seat + 1, l.slots, argv.c_str());
    return true;
}

int run_direct_home(SDL_Window* window, UiScale& ui, const Theme& th, const DirectPlay& d,
                    HubModel& hub) {
    DirectHome h;
    retcomm::hub::overlay::set_forced(true); // a title's window is the overlay too
    StderrTee tee(hub); // the ` console shows what stderr does
    h.d = d;
    h.window = window;
    h.title_dir = direct_title_dir(d.args);
    h.tpak_supported = title_supports_transfer_pak(h.title_dir);
    h.title_key = d.title_key.empty() ? direct_title_key(d.args) : d.title_key;
    h.platform = rcore_manifest_platform(d.args.core);
    if (h.platform.empty() && d.title_mode) h.platform = d.title.platform;
    const auto game = read_toml_section(h.title_dir / "game.toml", "game");
    auto field = [&](const char* k) {
        const auto it = game.find(k);
        return it == game.end() ? std::string() : it->second;
    };
    h.name = d.title_mode ? d.title.name : field("name");
    if (h.name.empty()) h.name = h.title_key;
    h.cartid = field("cartid");
    h.region = field("region");
    if (d.title_mode) {
        // A title app is the game's own window, not the launcher's.
        SDL_SetWindowTitle(window, h.name.c_str());
        h.mods_state_dir = d.data.dir;
        if (d.rom.refused) {
            h.rom_note = "Refused --rom " + d.rom.error;
            h.rom_note_bad = true;
        } else if (!d.rom.path.empty()) {
            h.rom_note = "ROM: " + d.rom.source + ".";
        } else if (!d.rom.notes.empty()) {
            h.rom_note = "Skipped " + d.rom.notes.front();
            h.rom_note_bad = true;
        }
    } else {
        SDL_SetWindowTitle(window, (h.name + " - Retro Launcher").c_str());
    }

    {
        const retcomm::ResolvedRunner rr = retcomm::resolve_runner(hub.paths, hub.exe_dir);
        const fs::path core = d.args.core, pkg = d.args.package;
        if (rr.path.empty()) {
            std::promise<retcomm::hub::CoreDescription> p;
            retcomm::hub::CoreDescription none;
            none.error = "No usable retro-core-runner was found (" + rr.note + ").";
            p.set_value(none);
            h.describing = p.get_future();
        } else {
            h.describing = std::async(std::launch::async, [runner = rr.path, core, pkg] {
                return retcomm::hub::describe_core(runner, core, pkg);
            });
        }
    }
    // The library's Mods page reads the selected row: this title, its mods
    // where the core reads them (the title dir).
    {
        TitleRow row;
        row.id = h.title_key;
        row.name = h.name;
        row.platform = h.platform;
        row.kind = "core";
        row.game_dir_override = h.title_dir.string();
        row.mods_state_dir = h.mods_state_dir.string();
        std::lock_guard<std::mutex> lock(hub.mu);
        hub.rows = {row};
        hub.selected = 0;
    }
    refresh_direct_mods(h);

    start_direct_boxart(h, hub);
    // The game, core, runner and hub, checked at launch; the prompt offers
    // what it finds (on_direct_updates_done). This replaces the runtime
    // updater's silent install: nothing installs without the player.
    if (hub.cfg.check_updates_on_startup) {
        h.startup_check = true;
        h.updates.start(direct_update_target(h, hub), false);
    }
    retcomm::hub::BoxartCache boxart;

    std::unique_ptr<retcomm::hub::PlaySession> play;
    bool running = true;
    while (running) {
        hub_sync_open_gamepads();
        take_title_rom_pick(h);
        take_dev_pick(h);
        take_direct_boxart(h);
        if (const int gen = h.updates.generation(); gen != h.updates_seen) {
            h.updates_seen = gen;
            on_direct_updates_done(h, hub);
        }
        if (!h.desc_ready && h.describing.valid() &&
            h.describing.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            h.desc = h.describing.get();
            h.desc_ready = true;
            if (h.platform.empty() && h.desc.ok) h.platform = h.desc.platforms;
            if (h.desc.ok) {
                std::string err;
                retcomm::hub::save_description_cache(hub.paths.data_dir, h.platform, h.desc, &err);
            }
            std::fprintf(stderr, "retro-hub: describe: %s\n",
                         h.desc.ok ? (h.desc.core_id + " " + h.desc.core_version + ", " +
                                      std::to_string(h.desc.options.size()) + " option(s), " +
                                      std::to_string(h.desc.inputs.size()) + " input(s)").c_str()
                                   : h.desc.error.c_str());
        }

        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            scale_mouse_event(e, ui.coords);
            if (retcomm::hub::touch_translate_event(e, !play)) continue;
            if (e.type == SDL_EVENT_QUIT) running = false;
            if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                e.window.windowID == SDL_GetWindowID(window))
                running = false;
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)) {
                const bool fs_now = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
                SDL_SetWindowFullscreen(window, !fs_now);
                continue;
            }
            if (play) {
                if (!play->handle_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
                continue;
            }
            if (core_settings_capture_event(hub, e)) continue;
            ImGui_ImplSDL3_ProcessEvent(&e);
        }
        if (play) play->tick(window);

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        retcomm::hub::overlay::pad_nav_frame(pad_capture_active());
        apply_ui_scale_frame(window, ui);
        retcomm::hub::touch_prepare_frame(window, ui.coords);
        ImGui::NewFrame();
        retcomm::hub::overlay::nav_frame_begin();

        if (play) {
            play->draw();
            if (play->finished()) {
                play->shutdown();
                play.reset();
                h.net_playing = false;
                h.session_notes = session_mod_lines(hub.paths.data_dir / "sessions" /
                                                    h.title_key / "core.log");
                set_direct_status(h, "Session ended.", false);
                h.focus_pending = true;
            }
        } else {
            retcomm::hub::touch_frame();
            retcomm::hub::overlay::begin("##direct", 1.f, /*solid=*/true, /*keep_back=*/true);
            DirectAction act = draw_direct_overlay(h, hub, th, boxart, window);
            // B / Escape backs out of a page, unless something in front owns it
            // or the settings page holds edits (Save or Cancel decides those).
            const bool back_pressed =
                !hub.log_overlay_open &&
                !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
                !ImGui::IsAnyItemActive() &&
                (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_Escape, false));
            if (back_pressed) direct_step_back(h, hub);
            retcomm::hub::overlay::end();
            // The activity console, as in the library: ` drops it down.
            const bool console_was_open = hub.log_overlay_open;
            draw_log_overlay(hub, th, window);
            if (console_was_open && !hub.log_overlay_open) h.focus_pending = true;

            if (act == DirectAction::Quit || h.restart) running = false;
            if (h.net_launch) {
                const retcomm::hub::NetplayLaunch l = *h.net_launch;
                h.net_launch.reset();
                auto p = std::make_unique<retcomm::hub::PlaySession>();
                std::string why;
                if (start_net_session(*p, h, hub, l, &why)) {
                    play = std::move(p);
                    h.net_playing = true;
                    set_direct_status(h, "Playing online.", false);
                } else {
                    set_direct_status(h, why, true);
                    hub.append_log("netplay: " + why, retcomm::hub::LogLevel::Error);
                }
            }
            if (act == DirectAction::Play) {
                auto p = std::make_unique<retcomm::hub::PlaySession>();
                std::string why;
                if (start_direct_session(*p, h, hub, &why)) {
                    play = std::move(p);
                    h.session_notes.clear();
                    set_direct_status(h, "Playing.", false);
                } else {
                    set_direct_status(h, why, true);
                }
            }
        }

        ImGui::Render();
        int fb_w = 0, fb_h = 0;
        SDL_GetWindowSizeInPixels(window, &fb_w, &fb_h);
        glViewport(0, 0, fb_w, fb_h);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        retcomm::hub::touch_before_render(ImGui::GetDrawData());
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);
    }
    if (play) play->shutdown();
    return h.restart ? kDirectRestart : 0;
}

// Optional tool access to the local Direct game session.
class DirectGameControl {
public:
    bool start(const fs::path& session) {
        const char* value = std::getenv("RETCOMM_GAME_CONTROL_PORT");
        if (!value) return true;
        unsigned requested = 0;
        const char* end = value + std::strlen(value);
        const auto [parsed, error] = std::from_chars(value, end, requested);
        if (error == std::errc{} && parsed == end && requested <= 65535) {
            if (const auto port = socket.listen(static_cast<std::uint16_t>(requested))) {
                std::error_code ec;
                fs::create_directories(session, ec);
                std::ofstream port_file(session / "game-control-port");
                port_file << *port << '\n';
                port_file.close();
                if (!port_file) {
                    std::fprintf(stderr, "retro-hub: cannot record the local game control port\n");
                    return false;
                }
                std::fprintf(stderr, "retro-hub: game control listening on 127.0.0.1:%u\n",
                             static_cast<unsigned>(*port));
                return true;
            }
        }
        std::fprintf(stderr, "retro-hub: cannot start local game control\n");
        return false;
    }

    bool poll(retcomm::hub::PlaySession& play) {
        if (!socket.enabled()) return true;
        if (!started && play.control_ready()) {
            play.control_pause();
            started = true;
        }
        socket.poll();
        if (closing) return socket.reply_pending();
        if (!socket.connected()) {
            step_target = 0;
            return true;
        }
        if (step_target) {
            if (!play.control_ready() || !play.control_paused()) {
                reply(play, false, "game is not paused and ready");
            } else if (play.control_field() >= step_target) {
                reply(play, true);
            } else {
                if (play.control_granted() < step_target) play.control_grant(step_pads);
                return true;
            }
            step_target = 0;
        }
        auto request = socket.request();
        if (!request) return true;
        std::istringstream fields(*request);
        std::string operation, extra;
        fields >> operation;
        if (operation == "close" && !(fields >> extra)) {
            closing = true;
            reply(play, true);
        } else if (operation == "status" && !(fields >> extra)) {
            const char* status = started && play.control_ready() && play.control_granted() == play.control_field() ?
                (play.control_paused() ? "paused" : "playing") : "loading";
            reply(play, true, status);
        } else if (!started || !play.control_ready() || play.control_granted() != play.control_field()) {
            reply(play, false, "game is not ready");
        } else if (operation == "capture" && !(fields >> extra)) {
            const auto image = play.control_picture();
            if (image.empty()) reply(play, false, "no picture");
            else reply(play, true, image);
        } else if (operation == "step" || operation == "step-pads") {
            const bool multiple = operation == "step-pads";
            unsigned count = 0, seats = 1;
            if (!(fields >> count) || (multiple && !(fields >> seats)) ||
                count < 1 || count > 10000 || seats < 1 || seats > RCORE_MAX_SEATS ||
                !read_step_pads(fields, seats) || (fields >> extra)) {
                reply(play, false, multiple ? "usage: step-pads frames seats [buttons lx ly rx ry] per seat"
                                            : "usage: step frames buttons lx ly rx ry");
            } else if (!play.control_paused()) {
                reply(play, false, "pause the game first");
            } else {
                step_target = play.control_field() + count;
            }
        } else {
            reply(play, false, "unknown command");
        }
        return true;
    }

private:
    bool read_step_pads(std::istream& fields, unsigned seats) {
        for (auto& pad : step_pads) {
            pad = {};
            pad.struct_size = sizeof(rcore_pad);
        }
        for (unsigned seat = 0; seat < seats; ++seat) {
            unsigned buttons = 0;
            std::array<int, 4> axes{};
            if (!(fields >> buttons >> axes[0] >> axes[1] >> axes[2] >> axes[3]) ||
                buttons > 0xffff ||
                std::any_of(axes.begin(), axes.end(), [](int v) { return v < -32768 || v > 32767; })) {
                return false;
            }
            auto& pad = step_pads[seat];
            pad.connected = 1;
            pad.buttons = buttons;
            for (std::size_t i = 0; i < axes.size(); ++i)
                pad.axes[i] = static_cast<std::int16_t>(axes[i]);
        }
        return true;
    }

    void reply(const retcomm::hub::PlaySession& play, bool ok, const std::string& payload = {}) {
        socket.reply((ok ? "ok " : "error ") + std::to_string(play.control_field()) + ' ' +
                  std::to_string(payload.size()) + '\n' + payload);
    }

    retcomm::hub::GameControlSocket socket;
    rcore_pad step_pads[RCORE_MAX_SEATS]{};
    std::uint64_t step_target = 0;
    bool started = false;
    bool closing = false;
};

int run_direct_play(SDL_Window* window, UiScale& ui, const DirectPlay& d, const HubModel& hub) {
    retcomm::hub::PlaySession play;
    const bool packaged = !d.args.package.empty();
    // Sessions and saves belong to the title. With a package that is the shim
    // (<slug>_game): the core is the generic one every packaged title shares.
    const std::string stem = !d.title_key.empty()
                                 ? d.title_key
                                 : (packaged ? d.args.package : d.args.core).stem().string();
    // resolve_runner: RETRO_CORE_RUNNER (override), else the newest of the
    // bundled runner and the ones the runtime updater installed.
    const retcomm::ResolvedRunner rr = retcomm::resolve_runner(hub.paths, hub.exe_dir);
    std::fprintf(stderr, "retro-hub: runner: %s: %s (%s)\n",
                 rr.source.empty() ? "none" : rr.source.c_str(),
                 rr.path.empty() ? "-" : rr.path.string().c_str(), rr.note.c_str());
    DirectRuntimeUpdate update;
    update.start(hub);
    if (rr.path.empty()) {
        return run_direct_error(window, ui, "No usable retro-core-runner was found.",
                                {rr.note,
                                 "Place retro-core-runner beside retro-hub, or set "
                                 "RETRO_CORE_RUNNER to its path."},
                                &update);
    }
    if (packaged && rr.game_package == 0) {
        return run_direct_error(
            window, ui, "This runner cannot load a game package.",
            {"--package " + d.args.package.string() + " needs a retro-core-runner that reports "
             "game_package 1 in --version.",
             "The " + rr.source + " runner " + corelink_version_label(rr) + " at " +
                 rr.path.string() + " does not (" + rr.note + ").",
             "Use a newer Retro-Runtime runner (RETRO_CORE_RUNNER=<path>, or beside retro-hub)."},
            &update);
    }
    const fs::path runner = rr.path;
    const fs::path session = hub.paths.data_dir / "sessions" / stem;
    DirectGameControl control;
    if (!control.start(session)) return 1;
    // The same bindings and option values the home page sets up.
    retcomm::hub::PlayArgs args = d.args;
    apply_player_settings(args, hub.paths.data_dir, hub.exe_dir, rcore_manifest_platform(d.args.core), stem);
    // Per base, as the home page's Play (romhacks.hpp base_save_dir).
    const fs::path title_dir = !d.args.title_dir.empty() ? d.args.title_dir
                               : packaged               ? d.args.package.parent_path()
                                                        : d.args.core.parent_path();
    const fs::path saves = session_save_dir(hub.paths.data_dir, stem, title_dir, args);
    std::string err;
    limit_transfer_paks(args, rr);
    if (!play.start(args, runner, session, saves, &err)) {
        return run_direct_error(window, ui, "Cannot start " + d.args.core.string(), {err}, nullptr);
    }
    std::fprintf(stderr, "retro-hub: running %s%s%s (session %s, saves %s)\n",
                 d.args.core.string().c_str(), packaged ? " with package " : "",
                 packaged ? d.args.package.string().c_str() : "", session.string().c_str(),
                 saves.string().c_str());
    bool running = true;
    while (running && !play.finished()) {
        hub_sync_open_gamepads();
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            scale_mouse_event(e, ui.coords);
            retcomm::hub::touch_translate_event(e, false);  // the game owns the pointer
            if (!play.handle_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) running = false;
            if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                e.window.windowID == SDL_GetWindowID(window))
                running = false;
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)) {
                const bool fs_now = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
                SDL_SetWindowFullscreen(window, !fs_now);
            }
        }
        play.tick(window);
        running = control.poll(play) && running;
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        retcomm::hub::overlay::pad_nav_frame(pad_capture_active());
        apply_ui_scale_frame(window, ui);
        retcomm::hub::touch_prepare_frame(window, ui.coords);
        ImGui::NewFrame();
        retcomm::hub::overlay::nav_frame_begin();
        play.draw();
        ImGui::Render();
        int fb_w = 0, fb_h = 0;
        SDL_GetWindowSizeInPixels(window, &fb_w, &fb_h);
        glViewport(0, 0, fb_w, fb_h);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        retcomm::hub::touch_before_render(ImGui::GetDrawData());
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);
    }
    play.shutdown();
    return 0;
}
#endif

#if defined(RETCOMM_HUB_HAVE_PLAY)
// Revision of the Direct-mode command line (the flags parse_direct_play reads).
// It goes up whenever that set of flags changes, so a tool can require the
// revision that introduced the flags it passes; each revision still accepts
// every earlier revision's command line unless docs/RELEASES.md says otherwise.
//   1  --run-core --rom --title-dir --tpak1-rom --tpak1-save --no-gl --opt
//   2  + --package (a GAME_PACKAGE core's game shim)
//   3  + --boot. Without it Direct mode now opens the title's home page
//        (Play, Controls, Core Settings, Mods) instead of playing at once;
//        --boot is the revision-2 behaviour.
//   4  + --title --core --runner --hub --check-title: title-app mode
//        (`title_app 1`), a title.json found by --title or beside the hub.
//        Every path flag is now made absolute against the launch directory.
constexpr int kDirectModeCliRevision = 4;
// Title-app capabilities: revision 2 adds overridable defaults (schema 1).
constexpr int kTitleAppRevision = 2;
// The home page's Update button (hub_update.hpp); `updates` in --version and
// in hub-manifest.json. The Update page installs, and a start hands over to,
// only a hub that has it too, so an app never updates itself out of updates.
// A hub with it counts RETRO_HUB_BUNDLED_RUNNER as bundled (resolve_runner).
constexpr int kUpdatesRevision = 1;
#endif

// `retro-hub --version`: one `key value` per line, exit 0, before SDL starts,
// so a tool (and the release packager) can check an unpacked hub without a
// display. Same shape as `retro-core-runner --version` (Retro-Runtime
// docs/RELEASES.md); the bare-archive contract is in docs/RELEASES.md.
int print_hub_version() {
    const char* commit = RETCOMM_COMMIT;
    std::printf("retro-hub %s\n", RETCOMM_VERSION);
    std::printf("version %s\n", RETCOMM_VERSION);
    std::printf("commit %s\n", commit[0] ? commit : "unknown");
    std::printf("build %s\n", kLocalBuild ? "local" : "release");
#if defined(RETCOMM_HUB_HAVE_PLAY)
    std::printf("link_protocol %u.%u\n", static_cast<unsigned>(retro::corelink::kProtocolMajor),
                static_cast<unsigned>(retro::corelink::kProtocolMinor));
    std::printf("rcore_abi_major %u\n", static_cast<unsigned>(RCORE_ABI_MAJOR));
    std::printf("rcore_draft_revision %u\n", static_cast<unsigned>(RCORE_DRAFT_REVISION));
    std::printf("direct_mode %d\n", kDirectModeCliRevision);
    std::printf("direct_mode_flags --run-core --package --rom --title-dir --tpak1-rom "
                "--tpak1-save --no-gl --opt --boot --title --core --runner --hub --check-title\n");
    std::printf("title_app %d\n", kTitleAppRevision);
    std::printf("updates %d\n", kUpdatesRevision);
    // resolve_runner (src/update/runtime_update.cpp): the override, else the
    // newest of the bundled runner and the ones the runtime updater installed.
    std::printf("runner_lookup RETRO_CORE_RUNNER exe_dir/retro-core-runner "
                "data_dir/runtime/<version>/retro-core-runner\n");
#else
    std::printf("direct_mode 0\n"); // a build without the hub <-> runner link
#endif
    return 0;
}

int main(int argc, char** argv) {
    // A child of this hub reading a core's module ABI (hub_update.hpp
    // core_module_abi): loads the core, prints, exits before anything starts.
    if (argc == 3 && std::string(argv[1]) == "--probe-module-abi")
        return retcomm::hub::probe_module_abi_main(
            retro::corelink::utf8_path(retro::corelink::utf8_args(argc, argv)[2]));
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--version") return print_hub_version();
    }
    // `--play <title-id>`: start normally, press Play on that title, exit when
    // it closes. What `retcomm launch` hands a core title to, so a Steam
    // shortcut waits for the game.
    std::string play_title_id;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--play") play_title_id = argv[i + 1];
    }
#if defined(RETCOMM_HUB_HAVE_PLAY)
    // Before anything else: every path on the command line, absolute against
    // the directory the hub was launched from (SHIPPING.md §5).
    std::error_code cwd_ec;
    const fs::path launch_cwd = fs::current_path(cwd_ec);
    const std::vector<std::string> args_utf8 = retro::corelink::utf8_args(argc, argv);
    DirectPlay direct = parse_direct_play(args_utf8, launch_cwd);
    const fs::path self_exe = retcomm::hub::current_exe_path();
    const fs::path self_dir = self_exe.empty() ? fs::path() : self_exe.parent_path();
    // Title-app mode: --title, else a title beside the hub. --run-core /
    // --core then override the title's core (a title app launched with a dev
    // core is still that title's app); Direct mode is only a hub with no title.
    fs::path title_json;
    if (!direct.title_arg.empty()) title_json = direct.title_arg;
    else title_json = retcomm::hub::find_bundled_title(self_dir);
    if (!title_json.empty()) {
        direct.active = false;
        // --hub and --check-title only look; the window's launch creates the
        // data dir and remembers a --rom.
        setup_title_app(direct, title_json, !direct.check_title && direct.hub.empty());
    } else {
        direct.active = direct.core_given;
    }
    // The Update page's developer paths (config dev_*_path) and the hubs it
    // installed. Not for --check-title (the packaging gate checks the
    // artifact's own hub), not when --hub names one, and not twice.
    const bool direct_ui = direct.title_mode ? direct.title_error.empty() : direct.active;
    if (direct_ui && !direct.check_title) {
        const retcomm::Paths up = direct.title_mode ? retcomm::hub::title_paths(direct.data.dir)
                                                    : retcomm::default_paths(self_dir);
        const retcomm::AppConfig early = retcomm::load_app_config(up.config_path);
        std::error_code ec;
        // The dev runner: resolve_runner reads it, here and in a hub this one
        // hands over to. --runner and RETRO_CORE_RUNNER still win.
        if (!early.dev_runner_path.empty()) {
            if (fs::is_regular_file(retro::corelink::utf8_path(early.dev_runner_path), ec))
                set_process_env("RETRO_HUB_DEV_RUNNER", early.dev_runner_path);
            else
                std::fprintf(stderr, "retro-hub: dev_runner_path %s does not exist; ignored\n",
                             early.dev_runner_path.c_str());
        }
        if (direct.hub.empty() && !std::getenv("RETRO_HUB_REEXEC")) {
            const fs::path dev_hub = retro::corelink::utf8_path(early.dev_hub_path);
            if (!early.dev_hub_path.empty() && fs::is_regular_file(dev_hub, ec)) {
                // Handed over to like an updated hub, from any build: it was
                // chosen by hand.
                std::fprintf(stderr, "retro-hub: dev hub %s (config dev_hub_path)\n",
                             early.dev_hub_path.c_str());
                direct.hub = dev_hub;
                direct.hub_auto = true;
                direct.hub_dev = true;
            } else if (direct.title_mode || (!kLocalBuild && RETCOMM_COMMIT[0] != '\0')) {
                // An installed newer hub runs this app from now on. In Direct
                // mode not from a development build, which shares its data dir
                // with the released launcher (a title app's is its own). A
                // development build is any but the CI release: build-local.sh
                // stamps a commit, and a local build reports the project's
                // version, so any installed release read as newer and took over.
                const retcomm::hub::InstalledHub newer = retcomm::hub::newest_installed_hub(
                    up, retcomm::retcomm_app_version(), direct.title_mode);
                if (!newer.path.empty()) {
                    std::fprintf(stderr,
                                 "retro-hub: updated hub %s installed at %s (this one is %s)\n",
                                 newer.version.c_str(),
                                 retro::corelink::path_utf8(newer.path).c_str(),
                                 retcomm::retcomm_app_version().c_str());
                    direct.hub = newer.path;
                    direct.hub_auto = true;
                }
            }
        }
    }
    if (const int rc = maybe_reexec_hub(direct, args_utf8, self_exe, self_dir); rc >= 0) return rc;
    if (!direct.runner.empty()) {
        // --runner beats RETRO_CORE_RUNNER and the lookup: every
        // resolve_runner() in this process now sees it as the override.
        set_process_env("RETRO_CORE_RUNNER", retro::corelink::path_utf8(direct.runner));
    }
    if (direct.check_title) {
        if (!direct.title_mode) {
            std::fprintf(stderr, "retro-hub: --check-title: no title (pass --title <title.json>, "
                                 "or place title/title.json beside retro-hub)\n");
            return 1;
        }
        return run_check_title(direct, self_dir);
    }
    if (direct.title_mode && !direct.hub.empty() && direct.title_error.empty()) {
        // --hub named this hub (or was ignored): now create what a launch does.
        direct.args.rom = direct.cli_rom;
        setup_title_app(direct, title_json, true);
    }
    if (direct.active && direct.args.rom.empty()) {
        std::fprintf(stderr, "retro-hub: --run-core needs --rom <image>\n");
        return 2;
    }
#endif

    // Steam only reads its screen-keyboard hint at startup.
    retcomm::hub::osk_configure_hints();
    retcomm::hub::touch_configure_hints();
#if defined(__ANDROID__)
    retcomm::hub::android_register_apk_installer();
#endif

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    #if defined(__ANDROID__)
    const char* glsl = "#version 300 es";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    #else
    const char* glsl = "#version 150";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    #endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    // HIGH_PIXEL_DENSITY asks for a native-resolution backbuffer where the
    // platform scales windows for us (macOS retina, Wayland); on Windows and X11
    // it is a no-op. Either way the pixel size is the truth and UiScale turns it
    // back into the logical 1280x800 this UI is written against.
    SDL_WindowFlags window_flags =
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (direct.active && direct.boot && SDL_getenv("RETCOMM_DIRECT_SCENARIO_DIR") &&
        SDL_getenv("RETCOMM_DIRECT_SCENARIO_HIDDEN"))
        window_flags |= SDL_WINDOW_HIDDEN;
    #if defined(RETCOMM_HUB_HAVE_PLAY)
    const char* hide_control_window = std::getenv("RETCOMM_GAME_CONTROL_HIDDEN");
    if (direct.active && direct.boot && !direct.args.rom.empty() &&
        std::getenv("RETCOMM_GAME_CONTROL_PORT") && hide_control_window &&
        std::strcmp(hide_control_window, "1") == 0)
        window_flags |= SDL_WINDOW_HIDDEN;
    #endif
    #if defined(__ANDROID__)
    // Immersive: targetSdk 35+ draws edge-to-edge, so a windowed hub would sit
    // under the status and navigation bars.
    window_flags |= SDL_WINDOW_FULLSCREEN;
    #endif
    SDL_Window* window = SDL_CreateWindow("Retro Launcher", 1280, 800, window_flags);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GLContext gl = SDL_GL_CreateContext(window);
    if (!gl) {
        std::fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_MakeCurrent(window, gl);
    SDL_GL_SetSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // Controller first: the D-pad / left stick move the focus ring, A activates,
    // B backs out. Mouse use hides the ring again (ConfigNavCursorVisibleAuto).
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = nullptr;
    // RETCOMM_HUB_NAV_DEBUG=1 prints ImGui's own focus/nav event log to the
    // terminal — the only honest way to see where a controller's focus went.
    if (const char* nav_dbg = std::getenv("RETCOMM_HUB_NAV_DEBUG"); nav_dbg && nav_dbg[0] == '1') {
        ImGuiContext& g = *ImGui::GetCurrentContext();
        g.DebugLogFlags |= ImGuiDebugLogFlags_EventFocus | ImGuiDebugLogFlags_EventNav |
                           ImGuiDebugLogFlags_OutputToTTY;
    }

    // The atlas has to be built before the first frame, and config.json is not
    // loaded yet (that needs hub.paths below), so start from the display's own
    // scale. A pinned config ui_scale is applied a few lines further down.
    UiScale ui = resolve_ui_scale(window, 0.f);
    load_hub_fonts(ui.px);

    const Theme th = retcomm::hub::crt_theme();
    retcomm::hub::apply_imgui_style(th);
    retcomm::hub::touch_apply_style(ImGui::GetStyle());

    ImGui_ImplSDL3_InitForOpenGL(window, gl);
    // Any connected pad drives the hub, not only the first one SDL enumerated.
    // The hub polls the pads itself (overlay::pad_nav_frame): the left stick navigates
    // like the d-pad and a bound button is held back from the UI until released.
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);
    ImGui_ImplOpenGL3_Init(glsl);

    HubModel hub;
    // exe_dir has to come first: the portable root marker lives beside the
    // binary, and default_paths() can only honour it when told where that is.
    // The CLI already passes it (main.cpp); the hub used to resolve without it
    // and so silently ignored a portable build's own root.
    if (argc > 0 && argv[0] && argv[0][0] != '\0') {
        std::error_code ec;
        hub.exe_dir = fs::weakly_canonical(fs::path(argv[0]).parent_path(), ec);
        if (ec || hub.exe_dir.empty()) hub.exe_dir = fs::path(argv[0]).parent_path();
    }
#if defined(RETCOMM_HUB_HAVE_PLAY)
    // argv[0] is a bare name when the hub was found on PATH; the executable's
    // own path never is.
    if (!self_dir.empty()) hub.exe_dir = self_dir;
    if (direct.title_mode && direct.title_error.empty()) {
        // A title app keeps everything in its own data dir: config.json,
        // sessions, saves, settings, mods.toml, the remembered ROM, and what
        // the home page's Update installs (hub_update.hpp).
        hub.paths = retcomm::hub::title_paths(direct.data.dir);
        hub.cfg = retcomm::load_app_config(hub.paths.config_path);
        std::fprintf(stderr, "retro-hub: title %s (%s), data %s%s\n", direct.title.id.c_str(),
                     direct.title.json.string().c_str(), direct.data.dir.string().c_str(),
                     direct.data.beside_app ? "" : " (user data fallback)");
    } else
#endif
    {
        hub.paths = retcomm::default_paths(hub.exe_dir);
        hub.cfg = retcomm::load_app_config(hub.paths.config_path);
    }
    retcomm::set_github_token(hub.cfg.github_token);

    // Now that config.json is in, honour a pinned ui_scale and give the window
    // the logical 1280x800 it was always meant to be — on a 150% display that
    // is 1920x1200 pixels, which no 1080p monitor can show.
    {
        const UiScale want = resolve_ui_scale(window, hub.cfg.ui_scale);
        if (want.px != ui.px) rebuild_hub_fonts(want.px);
        ui = want;
        fit_window_to_display(window, ui);
        // Borderless fullscreen when the user last left it on; fit first so
        // Restore (Alt+Enter again) lands on a sane windowed size.
        if (hub.cfg.fullscreen) SDL_SetWindowFullscreen(window, true);
        std::fprintf(stderr, "retro-hub: UI scale %.2f (window coords x%.2f, %s)\n",
                     static_cast<double>(ui.px), static_cast<double>(ui.coords),
                     hub.cfg.ui_scale > 0.f ? "pinned in config" : "from display");
    }

#if defined(RETCOMM_HUB_HAVE_PLAY)
    if (direct.active || direct.title_mode) {
        int rc = 0;
        if (!direct.title_error.empty()) {
            rc = run_direct_error(window, ui, "This app's title could not be read.",
                                  {direct.title_error}, nullptr);
        } else {
            // --boot plays at once only when a ROM resolved; else the page asks.
            rc = direct.boot && !direct.args.rom.empty()
                     ? run_direct_play(window, ui, direct, hub)
                     : run_direct_home(window, ui, th, direct, hub);
        }
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        hub_close_all_gamepads();
        SDL_GL_DestroyContext(gl);
        SDL_DestroyWindow(window);
        SDL_Quit();
        if (rc == kDirectRestart) return restart_hub(args_utf8, self_exe);
        return rc;
    }
#endif

    // First run: the wizard has not yet asked the user where Retro should keep
    // its files, so this launch must not create any of them. ensure_dirs() and
    // the catalog cache both land under data_dir — running them here is what
    // left a stray data folder at the default location that then collided with
    // whatever the user picked a moment later. complete_setup() does this work
    // once the location is settled.
    // A game folder of either kind (library_root or a per-system folder)
    // means setup was done, by the wizard or by hand.
    const bool setup_pending = !retcomm::hub_setup_completed(hub.paths, hub.exe_dir) &&
                               !hub.cfg.has_rom_folders();

    bool catalog_updated = false;
    if (!setup_pending) {
      try {
        retcomm::ensure_dirs(hub.paths);
        const auto sync = retcomm::maybe_auto_update_catalog(hub.paths, hub.cfg);
        if (!sync.ok && !sync.skipped)
            hub.append_log(std::string("catalog auto-update: ") + sync.message);
        else if (sync.ok && !sync.skipped) {
            hub.append_log(sync.message);
            catalog_updated = true;
        }
        const fs::path cat = retcomm::resolve_catalog_dir(fs::path(argv[0]).parent_path(), {},
                                                          &hub.paths);
        hub.catalog = retcomm::load_catalog(cat);
        std::string cat_log = "Catalog: " + cat.string() + " (" +
                              std::to_string(hub.catalog.titles.size()) + " titles";
        if (!hub.catalog.release_tag.empty())
            cat_log += ", " + hub.catalog.release_tag;
        if (!hub.catalog.catalog_date.empty())
            cat_log += ", " + hub.catalog.catalog_date;
        cat_log += ")";
        hub.append_log(cat_log);
      } catch (const std::exception& e) {
        hub.append_log(std::string("catalog error: ") + e.what());
      }
      // Registered core titles are local files: they join the library whether
      // or not a catalog could be loaded (a first run with no network has none).
      hub.apply_core_titles();
    }
    hub.launcher_version = retcomm::retcomm_app_version();
    hub.refresh_rows(false);
    // Updates wipe exe-dir markers; if library_root is already set the user has
    // been through setup before, so adopt it and refresh the durable data-dir
    // marker rather than prompting again.
    if (setup_pending) {
        hub.open_setup(); // pre-fills any partial config.json
        hub.set_status("First-time setup — choose where Retro keeps its files");
    } else if (!retcomm::hub_setup_completed(hub.paths, hub.exe_dir)) {
        std::string marker_err;
        if (!retcomm::mark_hub_setup_completed(hub.paths, hub.exe_dir, &marker_err))
            hub.append_log("setup marker migrate failed: " + marker_err);
        hub.set_status("Ready");
    } else {
        hub.set_status("Ready");
    }
    // After a real catalog download, pull covers for titles missing from cache.
    if (catalog_updated) hub.start_job(HubJob::FetchBoxart);
    // …and bind any newly catalogued titles to ROMs the user already owns.
    hub.pending_auto_scan_new_titles =
        catalog_updated && hub.cfg.auto_scan_after_catalog_update;
    // Defer game + toolchain update checks until idle (after catalog boxart job).
    // Never while first-run setup is still open: every job worker opens with
    // ensure_dirs(), which would recreate the tree this launch is deliberately
    // leaving uncreated until the user picks a location.
    hub.pending_startup_update_check = !setup_pending && hub.cfg.check_updates_on_startup;

    retcomm::hub::BoxartCache boxart;
    // --play: requested once the loop is running; `play_seen` notes that it
    // actually started, so its end (or a failure to start) ends the hub.
    bool play_requested = false;
    bool play_seen = false;
    int exit_code = 0;
#if defined(RETCOMM_HUB_HAVE_PLAY)
    // A core title being played in this window (Retro-Runtime docs/HOST_LIFECYCLE.md "Running"):
    // while set, it owns events and drawing, and the library waits behind it.
    std::unique_ptr<retcomm::hub::PlaySession> play;
#endif
    retcomm::hub::overlay::ChordHold overlay_chord;
    bool running = true;
    while (running) {
        // Keep gamepads open so SDL3 delivers GAMEPAD_BUTTON / AXIS events.
        hub_sync_open_gamepads();

        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            scale_mouse_event(e, ui.coords);
#if defined(RETCOMM_HUB_HAVE_PLAY)
            if (retcomm::hub::touch_translate_event(e, !play)) continue;
#else
            if (retcomm::hub::touch_translate_event(e, true)) continue;
#endif
#if defined(RETCOMM_HUB_HAVE_PLAY)
            if (play) {
                // The game has the controls: none of the library's shortcuts
                // (Start opens the drawer) may fire underneath it.
                if (!play->handle_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
                if (e.type == SDL_EVENT_QUIT) running = false;
                if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                    e.window.windowID == SDL_GetWindowID(window))
                    running = false;
                if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)) {
                    hub.cfg.fullscreen = !hub.cfg.fullscreen;
                    SDL_SetWindowFullscreen(window, hub.cfg.fullscreen);
                    retcomm::save_app_config(hub.paths.config_path, hub.cfg);
                }
                continue;
            }
#endif
#if defined(RETCOMM_HUB_HAVE_PLAY)
            if (core_settings_capture_event(hub, e)) continue; // binding a seat's input
#endif
            if (poll_snes_bind_capture(hub, e) || poll_psx_bind_capture(hub, e)) {
                // Still feed ImGui so the modal stays responsive, but skip
                // duplicate key handling for capture commits.
                ImGui_ImplSDL3_ProcessEvent(&e);
            } else {
                ImGui_ImplSDL3_ProcessEvent(&e);
            }
            if (e.type == SDL_EVENT_QUIT) running = false;
            if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                e.window.windowID == SDL_GetWindowID(window))
                running = false;
            // Regaining the OS focus re-initialises ImGui's nav onto the first
            // header item; a controller expects the ring on the content instead.
            if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED && !hub.drawer_open)
                request_page_focus(hub);
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)) {
                hub.cfg.fullscreen = !hub.cfg.fullscreen;
                SDL_SetWindowFullscreen(window, hub.cfg.fullscreen);
                retcomm::save_app_config(hub.paths.config_path, hub.cfg);
            }
#if defined(RETCOMM_HUB_HAVE_PLAY)
            if (!play) overlay_chord.on_event(e);
#else
            overlay_chord.on_event(e);
#endif
            // Start / Menu / Options opens the drawer, the way a console shell's
            // system button does. Not during first-run setup or while a settings
            // page holds unsaved edits.
            if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
                e.gbutton.button == SDL_GAMEPAD_BUTTON_START && !hub.show_setup &&
                !any_settings_page_open(hub)) {
                toggle_nav_drawer(hub);
            }
        }
        tick_psx_bind_capture_poll(hub);
        if (hub.request_exit.load()) running = false;

        // L3 + R3 held opens and closes the menu from anywhere in the library
        // (a running game takes the chord itself, PlaySession).
#if defined(RETCOMM_HUB_HAVE_PLAY)
        const bool chord_ok = !play;
#else
        const bool chord_ok = true;
#endif
        if (chord_ok && overlay_chord.poll() && !hub.show_setup && !any_settings_page_open(hub))
            toggle_nav_drawer(hub);
        // A swipe in from the left edge opens it too (a phone has no L3 + R3).
        if (retcomm::hub::touch_take_edge_swipe() && chord_ok && !hub.drawer_open &&
            !hub.show_setup && !any_settings_page_open(hub))
            open_nav_drawer(hub);

        hub.apply_pending_folder_pick();
        hub.apply_pending_file_pick();
        // An uninstalled core title's row is gone, so its page cannot stay:
        // back to its platform's grid (and from an empty one, Home).
        {
            std::string plat;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                plat.swap(hub.core_title_removed_platform);
            }
            if (!plat.empty() && hub.library_nav == retcomm::hub::LibraryNav::Detail) {
                hub.library_platform = plat;
                go_back_to_titles(hub);
            }
        }

        // First run: the catalog could not be fetched before the wizard picked a
        // data folder, so do it the moment setup finishes.
        if (hub.pending_initial_catalog && !hub.show_setup && !hub.job_running.load()) {
            hub.pending_initial_catalog = false;
            hub.start_job(HubJob::RefreshCatalog);
        }
        // Run before the update check so new games appear as early as possible.
        // Both start jobs, so both wait for the setup wizard to close.
        if (hub.pending_auto_scan_new_titles && !hub.show_setup && !hub.job_running.load()) {
            hub.pending_auto_scan_new_titles = false;
            hub.auto_scan_for_new_titles("Catalog update");
        } else if (hub.pending_startup_update_check && !hub.show_setup &&
                   !hub.job_running.load()) {
            hub.pending_startup_update_check = false;
            if (hub.cfg.check_updates_on_startup) hub.start_job(HubJob::CheckUpdates);
        }
        // Legacy pending_launch (CheckLaunchUpdate now launches on its own worker).
        if (!hub.launch_running.load()) {
            std::string launch_id;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                launch_id = std::move(hub.pending_launch_title_id);
                hub.pending_launch_title_id.clear();
            }
            if (!launch_id.empty()) hub.start_job(HubJob::Launch, launch_id);
        }
        // Drain Install/Update queue when the main worker is free.
        if (!hub.job_running.load() && hub.queued_job_count() > 0)
            hub.start_next_queued_job();
        // After the queue drains, prune shared caches out-of-process (skipped
        // during each build so multi-title updates do not OOM the hub).
        if (!hub.job_running.load() && hub.queued_job_count() == 0)
            hub.maybe_run_deferred_cache_gc();

        // Follow the display: dragging onto a differently scaled monitor, or an
        // edit in Settings, re-rasterizes the atlas. Between frames, so it is
        // safe to drop the old fonts here.
        //
        // The saved config is the preference everywhere except inside the
        // Settings pane, where the combo previews live. Reading the draft
        // unconditionally used to clobber a pinned ui_scale with the draft's
        // zero-initialised "auto" on the first frame — so a config scale was
        // applied at startup and then thrown away before anything was drawn —
        // and left a cancelled preview in effect until the next launch.
        {
            const float pref = hub.show_settings ? hub.settings.ui_scale : hub.cfg.ui_scale;
            const UiScale want = resolve_ui_scale(window, pref);
            if (want.px != ui.px) {
                std::fprintf(stderr, "retro-hub: UI scale %.2f -> %.2f (window coords x%.2f)\n",
                             static_cast<double>(ui.px), static_cast<double>(want.px),
                             static_cast<double>(want.coords));
                rebuild_hub_fonts(want.px);
            }
            ui = want;
        }

#if defined(RETCOMM_HUB_HAVE_PLAY)
        // Start a requested core title, once nothing else is playing.
        if (!play) {
            std::optional<HubModel::PlayRequest> req;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                req.swap(hub.pending_play);
            }
            if (req) {
                retcomm::hub::PlayArgs args;
                args.core = req->core_library;
                args.package = req->package;
                args.rom = req->rom;
                args.title_name = req->name;
                args.title_dir = req->title_dir;
                // The platform's bindings and this title's option values: the
                // files Direct mode's Controls and Core Settings pages write.
                apply_player_settings(args, hub.paths.data_dir, hub.exe_dir,
                                      rcore_manifest_platform(args.core), req->title_id);
                const fs::path session = hub.paths.data_dir / "sessions" / req->title_id;
                const fs::path saves = session_save_dir(hub.paths.data_dir, req->title_id,
                                                        req->title_dir, args);
                auto p = std::make_unique<retcomm::hub::PlaySession>();
                std::string err;
                // The bundled runner, or a newer one the runtime updater installed.
                const retcomm::ResolvedRunner rr = retcomm::resolve_runner(hub.paths, hub.exe_dir);
                hub.append_log("Runner: " + rr.note);
                limit_transfer_paks(args, rr);
                if (!rr.path.empty() && p->start(args, rr.path, session, saves, &err)) {
                    play = std::move(p);
                    hub.append_log("Playing " + req->name + " through its core (session " +
                                   session.string() + ")");
                } else {
                    if (rr.path.empty()) err = rr.note;
                    hub.append_log("Cannot start " + req->name + ": " + err);
                    hub.set_status("Cannot start " + req->name);
                }
            }
        }
        if (play) play->tick(window);
#endif
        if (!play_title_id.empty()) {
            if (!play_requested && !setup_pending) {
                play_requested = hub.start_job(HubJob::Launch, play_title_id);
                if (!play_requested) {
                    std::fprintf(stderr, "retro-hub: --play %s: could not start\n",
                                 play_title_id.c_str());
                    running = false;
                }
            }
#if defined(RETCOMM_HUB_HAVE_PLAY)
            if (play) play_seen = true;
            bool pending = false;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                pending = hub.pending_play.has_value();
            }
            if (play_requested && !play && !pending && !hub.launch_running.load()) {
                // Either the game closed, or it never started: say which.
                if (!play_seen) {
                    // The reason is the worker's last log line ("unknown
                    // title: …", "No matching ROM …"), not the status bar.
                    std::string why;
                    {
                        std::lock_guard<std::mutex> lock(hub.mu);
                        std::string l = hub.log;
                        while (!l.empty() && l.back() == '\n') l.pop_back();
                        const auto nl = l.rfind('\n');
                        why = nl == std::string::npos ? l : l.substr(nl + 1);
                        if (why.empty()) why = hub.status;
                    }
                    std::fprintf(stderr, "retro-hub: --play %s did not start: %s\n",
                                 play_title_id.c_str(), why.c_str());
                    exit_code = 1;
                }
                running = false;
            }
#endif
        }
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        retcomm::hub::overlay::pad_nav_frame(pad_capture_active());
        apply_ui_scale_frame(window, ui);
        retcomm::hub::touch_prepare_frame(window, ui.coords);
        ImGui::NewFrame();
        retcomm::hub::overlay::nav_frame_begin();

#if defined(RETCOMM_HUB_HAVE_PLAY)
        const bool playing = play != nullptr;
        if (playing) {
            play->draw();
            if (play->finished()) {
                play->shutdown();
                play.reset();
                hub.set_status("Ready");
                request_page_focus(hub);
            }
        }
#else
        const bool playing = false;
#endif
        if (!playing) {
        retcomm::hub::touch_frame();
        if (hub.pending_open_mods) {
            hub.pending_open_mods = false;
            close_settings_pages(hub);
            hub.show_mods_page = true;
            hub.mods_focus_pending = true;
        }
        if (hub.pending_open_library) {
            hub.pending_open_library = false;
            // Prefill from the platform the user is browsing.
            if (hub.library_nav != retcomm::hub::LibraryNav::Platforms &&
                !hub.library_platform.empty()) {
                hub.library_import_platform = hub.library_platform;
                hub.scans_platform_filter = hub.library_platform;
            }
            close_settings_pages(hub);
            hub.show_library_panel = true;
        }

        // Slide the drawer before the page is drawn: the page needs the same
        // value to know whether it is behind the panel this frame.
        const float drawer_t = tick_nav_drawer(hub);
        const bool page_inert = hub.drawer_t > 0.f;

        if (retcomm::hub::overlay::enabled()) {
            draw_overlay_shell(hub, th, boxart, window);
        } else {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        if (hub.hub_refocus_pending && hub.drawer_t <= 0.f) {
            ImGui::SetNextWindowFocus();
            hub.hub_refocus_pending = false;
        }
        ImGui::Begin("##hub", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        // Everything under the drawer is inert while it is open — no hover, no
        // clicks, no nav ring wandering into the page behind the panel.
        //
        // This has to be BeginDisabled() rather than the flag it pushes:
        // PushItemFlag(ImGuiItemFlags_Disabled) sets the item flag without
        // raising g.DisabledStackSize, and a tooltip opened anywhere inside a
        // disabled region takes ImGui's BeginDisabledOverrideReenable() path,
        // whose End asserts that counter is still positive. The hub raises
        // tooltips on disabled items in ten places, so that was an abort
        // waiting for the first hover. DisabledAlpha is pinned to 1 for the
        // duration so nothing fades: the shading is the drawer's job, not a
        // wash over each widget.
        const float disabled_alpha_backup = ImGui::GetStyle().DisabledAlpha;
        if (page_inert) {
            ImGui::GetStyle().DisabledAlpha = 1.f;
            ImGui::BeginDisabled(true);
        }

        draw_marquee(hub, th, ImGui::GetContentRegionAvail().x);

        // The body owns the whole area below the header now: activity moved into
        // the ` overlay, so nothing is permanently parked at the bottom.
        ImGui::BeginChild("body", ImVec2(0, 0), ImGuiChildFlags_NavFlattened);
        draw_hub_pages(hub, th, boxart, window);
        ImGui::EndChild(); // body
        if (page_inert) {
            ImGui::EndDisabled();
            ImGui::GetStyle().DisabledAlpha = disabled_alpha_backup;
        }
        } // the header and drawer, with the overlay off

        draw_setup_wizard(hub, boxart, th, window);
        draw_setup_scan_prompt(hub, th);
        draw_data_root_dialog(hub, th, window);
        draw_nav_drawer(hub, th, drawer_t);

        draw_log_overlay(hub, th, window);

        // Import / scan toasts.
        {
            static std::string toast_text;
            static double toast_until = 0.0;
            if (hub.toast_pending.exchange(false)) {
                std::lock_guard<std::mutex> lock(hub.mu);
                toast_text = hub.toast_message;
                toast_until = ImGui::GetTime() + 4.5;
            }
            if (!toast_text.empty() && ImGui::GetTime() < toast_until) {
                const ImGuiViewport* tvp = ImGui::GetMainViewport();
                const ImVec2 ts = ImGui::CalcTextSize(toast_text.c_str(), nullptr, false, 420.f);
                const float pad = 14.f;
                const ImVec2 sz(std::min(440.f, ts.x + pad * 2.f), ts.y + pad * 2.f);
                // Bottom-right, above the collapsed Activity bar.
                const ImVec2 pos(tvp->WorkPos.x + tvp->WorkSize.x - sz.x - 16.f,
                                 tvp->WorkPos.y + tvp->WorkSize.y - sz.y - 48.f);
                ImGui::SetNextWindowPos(pos);
                ImGui::SetNextWindowSize(sz);
                ImGui::PushStyleColor(ImGuiCol_WindowBg, th.background2);
                ImGui::PushStyleColor(ImGuiCol_Border, th.accent);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
                ImGui::Begin("##hub_toast", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                 ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
                                 ImGuiWindowFlags_NoSavedSettings);
                ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + sz.x - pad * 2.f);
                ImGui::TextColored(th.text, "%s", toast_text.c_str());
                ImGui::PopTextWrapPos();
                ImGui::End();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor(2);
            } else if (ImGui::GetTime() >= toast_until) {
                toast_text.clear();
            }
        }

        if (hub.show_install_root_prompt) {
            ImGui::OpenPopup("Install location###install_root_prompt");
            hub.show_install_root_prompt = false;
        }
        if (ImGui::BeginPopupModal("Install location###install_root_prompt", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            const std::string tid = hub.install_root_prompt_id;
            const TitleRow* prow = nullptr;
            for (const auto& r : hub.rows) {
                if (r.id == tid) {
                    prow = &r;
                    break;
                }
            }
            const auto roots = retcomm::effective_install_roots(hub.cfg, hub.paths);
            const bool move_only = hub.install_root_prompt_move;
            const fs::path& from_apps = hub.install_root_prompt_from_apps;
            const int current_idx = retcomm::find_install_root_index(roots, from_apps);
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
            ImGui::TextWrapped("%s", prow ? prow->name.c_str() : tid.c_str());
            ImGui::Dummy(ImVec2(0, 6));
            if (move_only) {
                ImGui::TextWrapped(
                    "Choose where to move this game's install data (releases, build files, "
                    "and preserved saves/config).");
                if (!from_apps.empty()) {
                    ImGui::Dummy(ImVec2(0, 4));
                    ImGui::TextColored(th.text_muted, "Currently installed in:");
                    if (current_idx >= 0) {
                        const auto& cur = roots[static_cast<size_t>(current_idx)];
                        ImGui::TextWrapped("%s — %s",
                                           cur.label.empty() ? "Install" : cur.label.c_str(),
                                           cur.path.string().c_str());
                    } else {
                        ImGui::TextWrapped("%s", from_apps.string().c_str());
                    }
                }
            } else if (prow && (prow->installed || prow->install_dir_present ||
                                prow->has_preserved_state)) {
                ImGui::TextWrapped(
                    "Choose where to install this game. Picking a different location moves "
                    "existing install / preserved data there first.");
            } else {
                ImGui::TextWrapped("Choose where to install this game.");
            }
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 8));
            if (roots.empty()) {
                ImGui::TextColored(th.warn, "No install locations configured.");
            } else {
                for (int i = 0; i < static_cast<int>(roots.size()); ++i) {
                    ImGui::PushID(i);
                    const auto& e = roots[static_cast<size_t>(i)];
                    const bool is_current =
                        current_idx == i ||
                        retcomm::same_install_root_path(e.path, from_apps);
                    char label[1152];
                    std::snprintf(label, sizeof(label), "%s%s\n%s",
                                  e.label.empty() ? "Install" : e.label.c_str(),
                                  is_current ? "  (current)" : "", e.path.string().c_str());
                    if (ImGui::RadioButton(label, &hub.install_root_prompt_index, i)) {
                        // index updated by RadioButton
                    }
                    ImGui::PopID();
                }
            }
            ImGui::Dummy(ImVec2(0, 10));
            const bool can_confirm = !tid.empty() && !roots.empty();
            const bool job_busy = hub.job_running.load();
            const HubJob confirm_job = move_only ? HubJob::MoveInstall : HubJob::Install;
            const bool already_queued = hub.is_job_queued(confirm_job, tid);
            const bool job_active =
                job_busy && hub.job == confirm_job && hub.job_title_id == tid;
            const bool same_as_current =
                move_only && can_confirm && hub.install_root_prompt_index >= 0 &&
                hub.install_root_prompt_index < static_cast<int>(roots.size()) &&
                retcomm::same_install_root_path(
                    roots[static_cast<size_t>(hub.install_root_prompt_index)].path, from_apps);
            const char* confirm_lbl =
                job_active      ? (move_only ? "Moving…" : "Installing…")
                : already_queued ? "Queued"
                : same_as_current ? "Already here"
                : job_busy ? (move_only ? "Queue Move" : "Queue Install")
                           : "Confirm";
            ImGui::BeginDisabled(!can_confirm || job_active || already_queued ||
                                 same_as_current);
            if (good_button(confirm_lbl, th, ImVec2(-1, 0))) {
                hub.confirm_install_root_and_continue();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            if (same_as_current && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled |
                                                        ImGuiHoveredFlags_DelayNormal)) {
                ImGui::SetTooltip("Pick a different location to move this install.");
            }
            if (ImGui::Button("Cancel", ImVec2(-1, 0))) {
                hub.install_root_prompt_id.clear();
                hub.install_root_prompt_move = false;
                hub.install_root_prompt_from_apps.clear();
                hub.job_apps_dir.clear();
                ImGui::CloseCurrentPopup();
            }
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        if (hub.show_missing_rom_prompt) {
            ImGui::OpenPopup("ROM not found###missing_rom_prompt");
            hub.show_missing_rom_prompt = false;
        }
        if (ImGui::BeginPopupModal("ROM not found###missing_rom_prompt", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            const std::string tid = hub.missing_rom_prompt_id;
            const TitleRow* prow = nullptr;
            for (const auto& r : hub.rows) {
                if (r.id == tid) {
                    prow = &r;
                    break;
                }
            }
            const std::string plat = prow ? prow->platform : std::string{};
            const char* plat_label = plat.empty() ? "this platform" : platform_display_name(plat);
            // Always offer the same actions; RomM download is disabled until sync is set up.
            const bool romm_sync_ok = prow && prow->romm_ready;
            const bool romm_download_ok =
                romm_sync_ok && prow->has_rom_identity && !tid.empty();
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
            ImGui::TextWrapped("%s", prow ? prow->name.c_str() : tid.c_str());
            ImGui::Dummy(ImVec2(0, 6));
            ImGui::TextWrapped(
                "No verified ROM is in your library yet. Rescan %s for a matching dump, "
                "import the files, or download from RomM when sync is configured "
                "(multi-track discs need the full .cue + track set).",
                plat_label);
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            const bool job_busy = hub.job_running.load();
            const bool any_scan_queued = hub.has_queued_scan();
            const bool scan_active = job_busy && hub.job == HubJob::ScanRoms &&
                                     hub.job_platform_filter == plat;
            const bool scan_queued = hub.is_job_queued(HubJob::ScanRoms, {}, plat);
            char scan_label[96];
            if (scan_active)
                std::snprintf(scan_label, sizeof(scan_label), "Scanning…");
            else if (scan_queued)
                std::snprintf(scan_label, sizeof(scan_label), "Queued");
            else if (job_busy && !any_scan_queued)
                std::snprintf(scan_label, sizeof(scan_label), "Queue Rescan Library");
            else
                std::snprintf(scan_label, sizeof(scan_label), "Rescan Library");
            ImGui::BeginDisabled(tid.empty() || plat.empty() || scan_active || scan_queued ||
                                 any_scan_queued);
            if (good_button(scan_label, th, ImVec2(-1, 0))) {
                hub.scans_platform_filter = plat;
                hub.pending_scan_missing_rom_id = tid;
                hub.start_job(HubJob::ScanRoms);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            bool file_busy = false;
            {
                std::lock_guard<std::mutex> lock(hub.file_pick_mu);
                file_busy = hub.file_pick_busy;
            }
            ImGui::BeginDisabled(plat.empty() || file_busy || job_busy);
            if (ImGui::Button("Import ROM", ImVec2(-1, 0))) {
                const auto exts = rom_exts_for_platform(hub.catalog, plat);
                begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportRom, plat,
                                "ROM files", exts, /*allow_many=*/true, tid);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            const bool inst_active =
                job_busy && hub.job == HubJob::Install && hub.job_title_id == tid;
            const bool inst_queued = hub.is_job_queued(HubJob::Install, tid);
            const char* romm_lbl = inst_active  ? "Installing…"
                                   : inst_queued ? "Queued"
                                   : job_busy    ? "Queue Download from RomM"
                                                 : "Download from RomM";
            ImGui::BeginDisabled(!romm_download_ok || inst_active || inst_queued);
            if (romm_button(romm_lbl, th, ImVec2(-1, 0))) {
                hub.start_job(HubJob::Install, tid, false, true);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            if (!romm_download_ok &&
                ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled |
                                    ImGuiHoveredFlags_DelayNormal)) {
                if (!romm_sync_ok)
                    ImGui::SetTooltip("Configure RomM Sync Settings to enable download.");
                else
                    ImGui::SetTooltip("This title has no catalog ROM identity for RomM match.");
            }
            if (ImGui::Button("Cancel", ImVec2(-1, 0))) ImGui::CloseCurrentPopup();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        if (hub.open_rom_folder_prompt_pending.exchange(false))
            ImGui::OpenPopup("ROM still missing###open_rom_folder_prompt");
        if (ImGui::BeginPopupModal("ROM still missing###open_rom_folder_prompt", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            std::string tid, plat;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                tid = hub.open_rom_folder_prompt_id;
                plat = hub.open_rom_folder_prompt_platform;
            }
            const TitleRow* prow = nullptr;
            for (const auto& r : hub.rows) {
                if (r.id == tid) {
                    prow = &r;
                    break;
                }
            }
            if (plat.empty() && prow) plat = prow->platform;
            const char* plat_label = plat.empty() ? "this platform" : platform_display_name(plat);
            const bool romm_sync_ok = prow && prow->romm_ready;
            const bool romm_download_ok =
                romm_sync_ok && prow->has_rom_identity && !tid.empty();
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
            ImGui::TextWrapped("%s", prow ? prow->name.c_str() : tid.c_str());
            ImGui::Dummy(ImVec2(0, 6));
            ImGui::TextWrapped(
                "Still no verified dump for this title under %s. Rescan again, import the "
                "files, or download from RomM when sync is configured.",
                plat_label);
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            const bool job_busy = hub.job_running.load();
            const bool any_scan_queued = hub.has_queued_scan();
            const bool scan_active = job_busy && hub.job == HubJob::ScanRoms &&
                                     hub.job_platform_filter == plat;
            const bool scan_queued = hub.is_job_queued(HubJob::ScanRoms, {}, plat);
            char scan_label[96];
            if (scan_active)
                std::snprintf(scan_label, sizeof(scan_label), "Scanning…");
            else if (scan_queued)
                std::snprintf(scan_label, sizeof(scan_label), "Queued");
            else if (job_busy && !any_scan_queued)
                std::snprintf(scan_label, sizeof(scan_label), "Queue Rescan Library");
            else
                std::snprintf(scan_label, sizeof(scan_label), "Rescan Library");
            ImGui::BeginDisabled(tid.empty() || plat.empty() || scan_active || scan_queued ||
                                 any_scan_queued);
            if (good_button(scan_label, th, ImVec2(-1, 0))) {
                hub.scans_platform_filter = plat;
                hub.pending_scan_missing_rom_id = tid;
                hub.start_job(HubJob::ScanRoms);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            bool file_busy = false;
            {
                std::lock_guard<std::mutex> lock(hub.file_pick_mu);
                file_busy = hub.file_pick_busy;
            }
            ImGui::BeginDisabled(plat.empty() || file_busy || job_busy);
            if (ImGui::Button("Import ROM", ImVec2(-1, 0))) {
                const auto exts = rom_exts_for_platform(hub.catalog, plat);
                begin_file_pick(hub, window, retcomm::hub::FilePickKind::ImportRom, plat,
                                "ROM files", exts, /*allow_many=*/true, tid);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            const bool inst_active =
                job_busy && hub.job == HubJob::Install && hub.job_title_id == tid;
            const bool inst_queued = hub.is_job_queued(HubJob::Install, tid);
            const char* romm_lbl = inst_active  ? "Installing…"
                                   : inst_queued ? "Queued"
                                   : job_busy    ? "Queue Download from RomM"
                                                 : "Download from RomM";
            ImGui::BeginDisabled(!romm_download_ok || inst_active || inst_queued);
            if (romm_button(romm_lbl, th, ImVec2(-1, 0))) {
                hub.start_job(HubJob::Install, tid, false, true);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            if (!romm_download_ok &&
                ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled |
                                    ImGuiHoveredFlags_DelayNormal)) {
                if (!romm_sync_ok)
                    ImGui::SetTooltip("Configure RomM Sync Settings to enable download.");
                else
                    ImGui::SetTooltip("This title has no catalog ROM identity for RomM match.");
            }
            if (ImGui::Button("Cancel", ImVec2(-1, 0))) ImGui::CloseCurrentPopup();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        if (hub.launch_update_prompt_pending.exchange(false))
            ImGui::OpenPopup("Update available###launch_update_prompt");
        if (ImGui::BeginPopupModal("Update available###launch_update_prompt", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            std::string tid, from, to, name;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                tid = hub.launch_update_prompt_id;
                from = hub.launch_update_from;
                to = hub.launch_update_to;
            }
            for (const auto& r : hub.rows) {
                if (r.id == tid) {
                    name = r.name;
                    break;
                }
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
            ImGui::TextWrapped("%s", name.empty() ? tid.c_str() : name.c_str());
            ImGui::Dummy(ImVec2(0, 6));
            ImGui::TextWrapped(
                "A newer release is available.\n\nInstalled: %s\nLatest: %s\n\n"
                "Update before playing?",
                from.empty() ? "?" : from.c_str(), to.empty() ? "?" : to.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            const bool job_busy = hub.job_running.load();
            const bool launch_busy = hub.launch_running.load();
            // Update needs the main worker — disabled while Install/etc. runs.
            ImGui::BeginDisabled(job_busy || launch_busy || tid.empty());
            if (good_button("Update", th, ImVec2(-1, 0))) {
                hub.start_job(HubJob::Update, tid);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            if (job_busy && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Wait for the current install/job to finish, or play "
                                  "without updating.");
            }
            // Play uses launch_worker — OK while another title installs.
            ImGui::BeginDisabled(launch_busy || tid.empty());
            if (ImGui::Button("Play Without Updating", ImVec2(-1, 0))) {
                hub.start_job(HubJob::Launch, tid);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            if (ImGui::Button("Cancel", ImVec2(-1, 0))) ImGui::CloseCurrentPopup();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        // Update prompts in order: launcher → toolchain → games.
        // Avoid opening the next modal on the same frame (IsPopupOpen can lag OpenPopup).
        const bool open_launcher_update = hub.launcher_update_prompt_pending.exchange(false);
        if (open_launcher_update) ImGui::OpenPopup("Retro update###launcher_update");
        if (ImGui::BeginPopupModal("Retro update###launcher_update", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            std::string cur, latest;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                cur = hub.launcher_current_version;
                latest = hub.launcher_latest_tag;
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 380.f);
            ImGui::TextWrapped(
                "A newer Retro Launcher release is available.\n\n"
                "Installed: %s\nLatest: %s\n\n"
#if defined(__ANDROID__)
                "Update now? The app downloads the APK, then Android asks you to confirm "
                "the install and restarts it.",
#else
                "Update now? The app will download the package and restart.",
#endif
                cur.empty() ? "?" : cur.c_str(),
                latest.empty() ? "?" : latest.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            // Never gate these on job_running — CheckUpdates used to arm this modal
            // mid-job and left Update greyed out for the whole game/toolchain scan.
            if (accent_button("Update Retro", th, ImVec2(160, 0))) {
                hub.cancel_prefetch_updates();
                hub.discard_followup_update_prompts();
                hub.start_job(HubJob::SelfUpdate);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Later", ImVec2(120, 0))) {
                hub.release_deferred_followup_updates();
                ImGui::CloseCurrentPopup();
            }
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        const bool launcher_self_updating =
            hub.request_exit.load() ||
            (hub.job_running.load() && hub.job == HubJob::SelfUpdate);
        // Outside-click dismiss is "Later" — release deferred toolchain/game prompts.
        {
            static bool launcher_modal_was_open = false;
            const bool launcher_modal_open =
                open_launcher_update || ImGui::IsPopupOpen("Retro update###launcher_update");
            if (launcher_modal_was_open && !launcher_modal_open && !launcher_self_updating)
                hub.release_deferred_followup_updates();
            launcher_modal_was_open = launcher_modal_open;
        }
        const bool launcher_blocking =
            launcher_self_updating || open_launcher_update ||
            ImGui::IsPopupOpen("Retro update###launcher_update") ||
            hub.launcher_update_prompt_pending.load();

        const bool open_toolchain_update =
            !launcher_blocking && hub.toolchain_prompt_pending.exchange(false);
        if (open_toolchain_update) ImGui::OpenPopup("Toolchain update###toolchain_update");
        if (ImGui::BeginPopupModal("Toolchain update###toolchain_update", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            std::string cur, latest;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                cur = hub.toolchain_current_version;
                latest = hub.toolchain_latest_tag;
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 380.f);
            ImGui::TextWrapped(
                "A newer portable toolchain (cmake-clang-v1) is available.\n\n"
                "Installed: %s\nLatest: %s\n\n"
                "Update now? Builds that use the shared Retro toolchain cache "
                "will pick up the new pack.",
                cur.empty() ? "?" : cur.c_str(),
                latest.empty() ? "?" : latest.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy);
            if (accent_button("Update Toolchain", th, ImVec2(160, 0))) {
                hub.start_job(HubJob::UpdateToolchain);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Later", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndDisabled();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        const bool toolchain_blocking =
            open_toolchain_update || ImGui::IsPopupOpen("Toolchain update###toolchain_update") ||
            hub.toolchain_prompt_pending.load() ||
            (hub.job_running.load() && hub.job == HubJob::UpdateToolchain);

        const bool open_game_updates =
            !launcher_blocking && !toolchain_blocking &&
            hub.game_updates_prompt_pending.exchange(false);
        if (open_game_updates) ImGui::OpenPopup("Game updates###game_updates");
        if (ImGui::BeginPopupModal("Game updates###game_updates", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            int n = 0;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                n = hub.game_updates_prompt_count;
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 380.f);
            if (n == 1) {
                ImGui::TextWrapped(
                    "1 installed game has an update available.\n\n"
                    "Queue it to download/install when the worker is free, or dismiss "
                    "for now.");
            } else {
                ImGui::TextWrapped(
                    "%d installed games have updates available.\n\n"
                    "Queue all updates to run one after another, or dismiss for now.",
                    n);
            }
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 10));
            if (good_button("Queue All Updates", th, ImVec2(-1, 0))) {
                hub.queue_all_updates();
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::Button("Not Right Now", ImVec2(-1, 0))) ImGui::CloseCurrentPopup();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        if (hub.orphan_prompt_pending.exchange(false))
            ImGui::OpenPopup("Unlisted installs###orphan_cleanup");
        if (ImGui::BeginPopupModal("Unlisted installs###orphan_cleanup", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            std::vector<retcomm::OrphanInstall> orphans;
            {
                std::lock_guard<std::mutex> lock(hub.mu);
                orphans = hub.pending_orphans;
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 420.f);
            ImGui::TextWrapped(
                "These local installs are no longer in the catalog. Remove them to free "
                "disk space? Library ROMs and managed saves_root files are not deleted.");
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 8));
            ImGui::BeginChild("orphan_list", ImVec2(420, 140), ImGuiChildFlags_Borders);
            for (const auto& o : orphans) {
                std::string line = o.title_id;
                if (o.title_id != o.dir_name) line += " (" + o.dir_name + ")";
                if (!o.tag.empty()) line += " @" + o.tag;
                if (o.has_preserved_only) line += " [preserved saves only]";
                ImGui::BulletText("%s", line.c_str());
            }
            if (orphans.empty()) ImGui::TextDisabled("(none)");
            ImGui::EndChild();
            ImGui::Dummy(ImVec2(0, 10));
            const bool busy = hub.job_running.load();
            ImGui::BeginDisabled(busy || orphans.empty());
            if (accent_button("Remove (keep saves)", th, ImVec2(180, 0))) {
                hub.start_job(HubJob::CleanupOrphans);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Remove + delete saves", ImVec2(180, 0))) {
                hub.start_job(HubJob::CleanupOrphansPurge);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Keep", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            close_modal_on_outside_click();
            ImGui::EndPopup();
        }

        if (retcomm::hub::overlay::enabled()) retcomm::hub::overlay::end();
        else ImGui::End();
        } // !playing

        // Keep any spawned keyboard in step with ImGui's text-input state. The
        // hint SDL reads inside SDL_StartTextInput() is set earlier, when the
        // pad arms the field, because EndFrame() (inside Render) is where the
        // backend makes that call.
        {
            const std::string osk_note =
                retcomm::hub::osk_sync(window, ImGui::GetIO().WantTextInput);
            if (!osk_note.empty()) hub.append_log(osk_note);
        }

        ImGui::Render();
        int fb_w = 0, fb_h = 0;
        SDL_GetWindowSizeInPixels(window, &fb_w, &fb_h);
        glViewport(0, 0, fb_w, fb_h);
        glClearColor(th.background.x, th.background.y, th.background.z, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        retcomm::hub::touch_before_render(ImGui::GetDrawData());
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(window);
    }

#if defined(RETCOMM_HUB_HAVE_PLAY)
    // Before the GL context goes: the session owns a texture and a runner.
    play.reset();
#endif

    // Leave any netplay room and stop its threads (bounded: a second at most).
    retcomm::hub::netplay_shutdown();
    // The settings page's VRU microphone, before SDL's audio goes.
    stop_vru_panel(core_settings_page());

    // Self-update / hard-reset apply scripts wait on this PID. Prefer a fast
    // exit over a graceful join that can hang on prefetch/launch workers and
    // leave the apply bat stuck until timeout.
    // A running cover fetch claims no new titles; the ones in flight finish.
    hub.boxart_cancel.store(true);
    if (hub.request_exit.load()) {
        hub.cancel_prefetch_updates();
        if (hub.prefetch_worker.joinable()) hub.prefetch_worker.detach();
        if (hub.worker.joinable()) hub.worker.detach();
        if (hub.launch_worker.joinable()) hub.launch_worker.detach();
        if (hub.steam_worker.joinable()) hub.steam_worker.detach();
        hub_close_all_gamepads();
        SDL_Quit();
#if defined(_WIN32)
        ::ExitProcess(0);
#else
        std::_Exit(0);
#endif
    }

    hub.join_worker();
    boxart.destroy_all();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    hub_close_all_gamepads();
    SDL_GL_DestroyContext(gl);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return exit_code;
}
