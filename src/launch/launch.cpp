#include "retcomm/launch.hpp"
#include "retcomm/fs_util.hpp"
#include "retcomm/app_state.hpp"
#include "retcomm/config.hpp"
#include "retcomm/disc_stage.hpp"
#include "retcomm/install.hpp"
#include "retcomm/library_index.hpp"
#include "retcomm/process_env.hpp"
#include "retcomm/platform_settings.hpp"
#include "retcomm/psx_platform_settings.hpp"
#include "retcomm/snes_platform_settings.hpp"
#include "retcomm/texture_packs.hpp"
#include "retcomm/romm_saves.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cwctype>
#include <windows.h>
#else
#include <cstring>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace retcomm {
namespace {

std::string lower_ext(const fs::path& p) {
    std::string e = p.extension().string();
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

bool is_disc_platform(const std::string& platform) {
    return platform == "psx" || platform == "ps2" || platform == "saturn";
}

// UTF-8 path for argv / cfg (Windows CreateProcess converts UTF-8 → UTF-16).
std::string path_utf8(const fs::path& p) {
#if defined(_WIN32)
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
    return p.string();
#endif
}

// Normalize to an absolute host path (native), or Wine Z:/… guest path.
// Use forward slashes for Wine: several recomp launchers interpret `\a` / `\r`
// / `\n` in paths as C escapes, which corrupts `/home/...` into garbage.
std::string path_for_guest(const fs::path& host, bool use_wine) {
    if (host.empty()) return {};
    std::error_code ec;
    fs::path abs = fs::weakly_canonical(host, ec);
    if (ec || abs.empty()) {
        ec.clear();
        abs = fs::absolute(host, ec);
        if (ec) abs = host;
    }
#if defined(_WIN32)
    (void)use_wine;
    return path_utf8(abs);
#else
    const std::string s = abs.generic_string();
    if (use_wine) {
        if (!s.empty() && s[0] == '/') return "Z:" + s;
        return path_utf8(host);
    }
    return s.empty() ? path_utf8(host) : s;
#endif
}

// Disc titles launch from a .cue, or a self-contained official image (.car,
// e.g. Steam Tomba! Special Edition's t_data_u.car), or for psx a .chd the
// library bound through verify_psx_chd (the game opens it itself) — never a
// naked track .bin/.img or a cooked .iso. If the library preferred a raw dump,
// resolve a companion .cue when present.
fs::path prefer_media_path(const Title& title, fs::path media) {
    if (media.empty()) return media;
    std::error_code ec;
    if (!fs::is_regular_file(media, ec)) return media;

    if (is_disc_platform(title.platform)) {
        const std::string ext = lower_ext(media);
        if (ext == ".cue") return media;
        if (ext == ".car") return media; // complete single-file image, no cue exists
        if (ext == ".chd" && title.platform == "psx") return media;
        if (ext == ".bin" || ext == ".img") {
            const fs::path cue = companion_cue_for_disc_dump(media);
            if (!cue.empty() && fs::is_regular_file(cue, ec)) return cue;
        }
        // Refuse dumps / cooked images — Play must pass a .cue sheet (or .car,
        // or a psx .chd).
        return {};
    }
    return media;
}

bool write_text_file(const fs::path& path, const std::string& body, std::string* error) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        if (error) {
            *error = "cannot write " + path.string() +
                     " (permission denied? install dir may be owned by another user/root)";
        }
        return false;
    }
    out << body;
    if (!body.empty() && body.back() != '\n') out << '\n';
    out.flush();
    if (!out) {
        if (error) *error = "failed writing " + path.string();
        return false;
    }
    return true;
}

// Prefer release-relative saves/… for argv (works for native + Wine cwd).
std::string save_arg_for_plan(const LaunchPlan& plan) {
    if (plan.save_path.empty()) return {};
    std::error_code ec;
    if (!plan.cwd.empty()) {
        fs::path rel = fs::relative(plan.save_path, plan.cwd, ec);
        if (!ec && !rel.empty()) {
            const std::string s = rel.generic_string();
            if (s.rfind("..", 0) != 0 && s.find("/../") == std::string::npos)
                return s;
        }
    }
    return path_for_guest(plan.save_path, plan.use_wine);
}

void append_save_path_argv(LaunchPlan& plan, const Title& title) {
    if (plan.save_path.empty() || is_disc_platform(title.platform)) return;
    // snesrecomp hosts take no --save-path: SRAM is always <exe dir>/saves/save.srm
    // (bound by bind_recomp_save_paths), and the runner's ROM resolver treats the
    // first non-flag argv as the ROM, so the flag's value would be booted as the
    // cartridge and the first-run wizard would demand a ROM named *.srm.
    if (is_snes_platform(title.platform)) return;
    const std::string arg = save_arg_for_plan(plan);
    if (arg.empty()) return;
    plan.argv.emplace_back("--save-path");
    plan.argv.push_back(arg);
}

fs::path absolute_target(const fs::path& target) {
    std::error_code ec;
    fs::path abs = fs::weakly_canonical(target, ec);
    if (ec || abs.empty()) {
        ec.clear();
        abs = fs::absolute(target, ec);
        if (ec) abs = target;
    }
    return abs;
}

// True when dest already exposes the same bytes as target. A symlink or hard
// link always counts — both share the target's inode. A still-fresh copy counts
// only where copying is permitted at all (saves); for media it must not, or a
// ROM copied in by an older release would be reused forever instead of dropped.
bool sidecar_already_staged(const fs::path& dest, const fs::path& abs_target, bool accept_copy) {
    std::error_code ec;
    if (!fs::exists(dest, ec) && !fs::is_symlink(dest, ec)) return false;
    if (fs::equivalent(dest, abs_target, ec) && !ec) return true;
    if (fs::is_symlink(dest, ec)) {
        const fs::path cur = fs::weakly_canonical(dest, ec);
        if (!ec && !cur.empty() && cur == abs_target) return true;
    }
    if (accept_copy && fs::is_regular_file(dest, ec) && fs::is_regular_file(abs_target, ec)) {
        const auto sd = fs::file_size(dest, ec);
        if (ec) return false;
        const auto st = fs::file_size(abs_target, ec);
        if (ec || sd != st) return false;
        const auto td = fs::last_write_time(dest, ec);
        if (ec) return false;
        const auto tt = fs::last_write_time(abs_target, ec);
        if (!ec && td == tt) return true;
    }
    return false;
}

// Stage dest → target for launch sidecars. Prefer symlink (Unix / Dev Mode),
// then hardlink (same volume). `allow_copy` is the last resort for small
// sidecars only: a ROM or disc image is never copied into an install folder —
// the library is its one home, and rom.cfg can name it by absolute path.
bool stage_sidecar_file(const fs::path& dest, const fs::path& target, bool allow_copy,
                        std::string* method, std::string* error) {
    const fs::path abs = absolute_target(target);
    std::error_code ec;

    if (sidecar_already_staged(dest, abs, allow_copy)) {
        if (method) *method = "reuse";
        return true;
    }

    if (fs::exists(dest, ec) || fs::is_symlink(dest, ec)) {
        fs::remove(dest, ec);
        if (ec) {
            if (error)
                *error = "cannot replace " + dest.string() + ": " + ec.message() +
                         " (chown the install release dir to your user?)";
            return false;
        }
    }

    // Relative symlink when target is under dest's parent (nicer Wine / moves).
    {
        fs::path rel = fs::relative(abs, dest.parent_path(), ec);
        if (!ec && !rel.empty()) {
            const std::string s = rel.generic_string();
            if (s.rfind("..", 0) != 0 && s.find("/../") == std::string::npos) {
                ec.clear();
                fs::create_symlink(rel, dest, ec);
                if (!ec) {
                    if (method) *method = "symlink";
                    return true;
                }
            }
        }
    }

    ec.clear();
    fs::create_symlink(abs, dest, ec);
    if (!ec) {
        if (method) *method = "symlink";
        return true;
    }

    ec.clear();
    fs::create_hard_link(abs, dest, ec);
    if (!ec) {
        if (method) *method = "hardlink";
        return true;
    }

    if (allow_copy) {
        ec.clear();
        fs::copy_file(abs, dest, fs::copy_options::overwrite_existing, ec);
        if (!ec) {
            if (method) *method = "copy";
            return true;
        }
    }

    if (error) {
        *error = "cannot link " + dest.string() + " → " + abs.string() + ": " + ec.message();
        if (!allow_copy) *error += " (and a ROM is never copied into an install folder)";
    }
    return false;
}

// Delete an install-local ROM that an earlier build of Retro copied in. Only a
// file that owns its bytes outright is removed: a symlink or a second hard link
// costs nothing and is left for stage_sidecar_file to reuse.
std::uint64_t drop_copied_rom_sidecar(const fs::path& dest) {
    std::error_code ec;
    if (!is_rom_or_disc_media_ext(lower_ext(dest))) return 0;
    if (fs::is_symlink(dest, ec) || !fs::is_regular_file(dest, ec)) return 0;
    const auto links = fs::hard_link_count(dest, ec);
    if (!ec && links > 1) return 0;
    ec.clear();
    const auto size = fs::file_size(dest, ec);
    const std::uint64_t bytes = ec ? 0 : static_cast<std::uint64_t>(size);
    ec.clear();
    fs::remove(dest, ec);
    return ec ? 0 : bytes;
}

// Stage install-local library.<ext> → library ROM so rom.cfg can use a path
// next to the binary (native absolute or Wine Z:/…/library.ext). GBA also
// stages library.sav for the launcher Save row (ignores --save-path).
// The ROM itself is only ever linked; when the host refuses links the plan
// falls back to naming the library path outright rather than copying it in.
bool stage_cart_launcher_sidecars(LaunchPlan& plan, const Title& title, std::string* note) {
    if (is_disc_platform(title.platform) || plan.media_path.empty() || plan.cwd.empty())
        return false;

    std::error_code ec;
    const std::string ext = plan.media_path.extension().string();
    if (ext.empty()) return false;

    const fs::path rom_link = plan.cwd / ("library" + ext);
    std::string err;
    std::string rom_method;
    if (!stage_sidecar_file(rom_link, plan.media_path, /*allow_copy=*/false, &rom_method, &err)) {
        // A copy left by an older release is pure duplication now — reclaim it
        // and let rom.cfg point straight at the library instead.
        const std::uint64_t freed = drop_copied_rom_sidecar(rom_link);
        if (note) {
            *note = err;
            if (freed > 0) {
                const double mib = static_cast<double>(freed) / (1024.0 * 1024.0);
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.0f", mib);
                *note += "; removed the ROM copy it had left behind (~" + std::string(buf) +
                         " MiB) — rom.cfg now points at the library";
            }
        }
        return false;
    }
    plan.staged_rom_link = rom_link;

    if (title.platform == "gba" && !plan.save_path.empty() &&
        (fs::is_regular_file(plan.save_path, ec) || fs::is_symlink(plan.save_path, ec))) {
        const fs::path sav_link = plan.cwd / "library.sav";
        std::string sav_method;
        // Saves are small and must exist beside the binary for the GBA launcher
        // UI, so a copy is acceptable here — unlike the ROM.
        if (!stage_sidecar_file(sav_link, plan.save_path, /*allow_copy=*/true, &sav_method,
                                &err)) {
            if (note)
                *note = "library" + ext + " (" + rom_method + "); library.sav failed: " + err;
            return true; // rom sidecar still useful
        }
        if (note)
            *note = "staged library" + ext + " (" + rom_method + ") + library.sav (" + sav_method +
                    ") → " + plan.save_path.filename().string();
    } else if (note) {
        *note = "staged library" + ext + " (" + rom_method + ")";
    }
    return true;
}

// Rebuild argv for a cart direct boot (positional ROM, no --launcher).
void set_cart_direct_argv(LaunchPlan& plan, const Title& title) {
    plan.argv.clear();
    plan.argv.push_back(path_utf8(plan.binary));
    if (!plan.media_path.empty()) {
        plan.argv.push_back(path_for_guest(plan.media_path, plan.use_wine));
    } else {
        plan.argv.emplace_back("--no-launcher");
    }
    if (!plan.bios_path.empty()) {
        plan.argv.emplace_back("--bios");
        plan.argv.push_back(path_for_guest(plan.bios_path, plan.use_wine));
    }
    append_save_path_argv(plan, title);
}

std::string toml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

// Drop a top-level TOML table `[name]` through the next `^[` line or EOF.
void strip_toml_table(std::string& body, const std::string& name) {
    const std::string header = "[" + name + "]";
    std::istringstream in(body);
    std::ostringstream out;
    std::string line;
    bool skipping = false;
    while (std::getline(in, line)) {
        std::string trimmed = line;
        if (!trimmed.empty() && trimmed.back() == '\r') trimmed.pop_back();

        const bool is_table = !trimmed.empty() && trimmed.front() == '[';
        if (skipping) {
            if (is_table) skipping = false;
            else continue;
        }
        if (!skipping && trimmed == header) {
            skipping = true;
            continue;
        }
        out << line << '\n';
    }
    body = out.str();
}

} // namespace

fs::path launch_media_path(const Title& title, const fs::path& media) {
    return prefer_media_path(title, media);
}

fs::path read_psxrecomp_settings_disc(const fs::path& settings_path) {
    // The runtime boots settings.toml [disc] path when present (it overrides
    // game.toml's discs list), so this is the authoritative answer to "which
    // disc is this install set to" — including changes made inside the game.
    std::ifstream in(settings_path);
    if (!in) return {};
    std::string line;
    bool in_disc = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = line;
        const auto first = t.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        t = t.substr(first);
        if (t.front() == '[') {
            in_disc = (t.rfind("[disc]", 0) == 0);
            continue;
        }
        if (!in_disc) continue;
        if (t.rfind("path", 0) != 0) continue;
        const auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        const auto q1 = t.find('"', eq);
        if (q1 == std::string::npos) continue;
        std::string val;
        for (size_t i = q1 + 1; i < t.size(); ++i) {
            if (t[i] == '\\' && i + 1 < t.size()) {
                val.push_back(t[++i]);
                continue;
            }
            if (t[i] == '"') break;
            val.push_back(t[i]);
        }
        if (!val.empty()) return fs::path(val);
    }
    return {};
}

bool set_psxrecomp_settings_disc(const fs::path& settings_path, const fs::path& disc,
                                 int disc_index, std::string* error) {
    // Only the [disc] table is rewritten. upsert_psxrecomp_settings() replaces
    // [bios] as well, which would drop a configured BIOS when the caller has
    // none to pass (OpenBIOS titles keep no bios path).
    std::string body;
    {
        std::ifstream in(settings_path);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            body = ss.str();
        }
    }
    strip_toml_table(body, "disc");
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r' ||
                             body.back() == ' ' || body.back() == '\t'))
        body.pop_back();
    if (!body.empty()) body.push_back('\n');
    if (!disc.empty()) {
        body += "\n[disc]\npath = \"";
        body += toml_escape(path_utf8(disc));
        body += "\"\n";
        // `selected` is the 1-based roster index recomp-ui actually preselects
        // on (RecompLauncherCSettings.disc_index). `path` alone is not enough:
        // the host normalizes a .cue to its .bin before seeding the launcher,
        // so matching that path against a roster of .cue entries misses and the
        // UI falls back to disc 1. Harmless on builds that predate the key.
        if (disc_index >= 1) {
            body += "selected = ";
            body += std::to_string(disc_index);
            body += "\n";
        }
    }
    return write_text_file(settings_path, body, error);
}

namespace {

// Upsert MotK/psxrecomp [bios]/[disc] tables next to the release binary.
// Paths should already be guest-facing (Wine Z:\… when needed).
bool upsert_psxrecomp_settings(const fs::path& settings_path, const std::string& bios,
                               const std::string& disc, std::string* error) {
    std::string body;
    {
        std::ifstream in(settings_path);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            body = ss.str();
        }
    }

    strip_toml_table(body, "bios");
    strip_toml_table(body, "disc");

    while (!body.empty() && (body.back() == '\n' || body.back() == '\r' || body.back() == ' ' ||
                             body.back() == '\t'))
        body.pop_back();
    if (!body.empty()) body.push_back('\n');

    if (!bios.empty()) {
        body += "\n[bios]\npath = \"";
        body += toml_escape(bios);
        body += "\"\n";
    }
    if (!disc.empty()) {
        body += "\n[disc]\npath = \"";
        body += toml_escape(disc);
        body += "\"\n";
    }

    return write_text_file(settings_path, body, error);
}

void append_default_argv(LaunchPlan& plan, const Title& title, bool open_launcher) {
    plan.argv.clear();
    plan.argv.push_back(path_utf8(plan.binary));

    const bool disc = is_disc_platform(title.platform);
    const bool open_ui = open_launcher && plan.mode != LaunchMode::Direct;

    if (open_ui) {
        // Dedicated launcher UI. Cart ROM is seeded via rom.cfg only — a
        // positional path after --launcher makes snesrecomp skip the GUI.
        plan.argv.emplace_back("--launcher");
    } else if (!disc && !plan.media_path.empty()) {
        // Direct cart boot: ROM must be argv[1] (first non-flag) for
        // snesrecomp's resolver. Do not prefix with --no-launcher.
        plan.argv.push_back(path_for_guest(plan.media_path, plan.use_wine));
    } else {
        plan.argv.emplace_back("--no-launcher");
    }

    if (!plan.bios_path.empty()) {
        plan.argv.emplace_back("--bios");
        plan.argv.push_back(path_for_guest(plan.bios_path, plan.use_wine));
    }

    append_save_path_argv(plan, title);

    // Disc titles: stage settings.toml + disc.cfg; never pass --disc.
    // Cart + launcher UI: no positional ROM (rom.cfg / Wine Z:\ library path).
}

std::string format_argv(const std::vector<std::string>& argv) {
    std::ostringstream oss;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) oss << ' ';
        const bool need_quote = argv[i].find(' ') != std::string::npos;
        if (need_quote) oss << '"' << argv[i] << '"';
        else oss << argv[i];
    }
    return oss.str();
}

// Retro local-build tree: apps/<title>/src/current (game.toml + SDK CLI).
// Staged Play binaries live under releases/<tag>/, so the game must be told
// where Generate & rebuild can find the project (PSXRECOMP_PROJECT_ROOT).
fs::path retcomm_src_current_root(const fs::path& install_root) {
    if (install_root.empty()) return {};
    std::error_code ec;
    const fs::path root = install_root / "src" / "current";
    if (!fs::is_regular_file(root / "game.toml", ec)) return {};
    return root;
}

void append_psx_codegen_launch_env(LaunchPlan& lp, const Title& title,
                                   const fs::path& install_root) {
    const bool psx = title.platform == "psx" ||
                     title.build.generate.engine == "psxrecomp" ||
                     (title.build.generate.engine.empty() && title.platform == "psx");
    if (!psx || !title.supports_local_build()) return;
    const fs::path project = retcomm_src_current_root(install_root);
    if (project.empty()) return;

    lp.env.emplace_back("PSXRECOMP_PROJECT_ROOT", path_utf8(project));
    const fs::path build_rel = title.build.cmake.build_dir.empty()
                                   ? fs::path("build")
                                   : fs::path(title.build.cmake.build_dir);
    std::error_code ec;
    const fs::path build_dir = project / build_rel;
    if (fs::is_directory(build_dir, ec))
        lp.env.emplace_back("PSXRECOMP_BUILD_DIR", path_utf8(build_dir));
}

// An AppImage install launches through the payload's AppRun, which needs APPDIR
// to find its own tree. Left to itself it would also seed and run the game out
// of ~/.local/share/<Game>, outside anything Retro manages — so it is handed a
// private XDG_DATA_HOME inside the install root. AppRun resolves the game's
// data directory under that, cds there, and points the runtime's argv[0] at a
// symlink inside it; psxrecomp anchors settings, saves, memory cards and cache
// to argv[0], so everything Retro stages into that directory (settings.toml,
// config.ini, disc.cfg, bios.cfg, restored preserved/ state) is exactly what
// the game reads. Returns the data directory, or empty when not an AppImage.
fs::path plan_appimage_launch(LaunchPlan& lp, const Title& title, const InstallPlan& inst) {
    const bool appimage = (inst.record && install_is_appimage(*inst.record)) ||
                          (!lp.binary.empty() && lp.binary.filename() == "AppRun");
    if (!appimage) return {};

    const fs::path appdir = lp.binary.parent_path();
    const fs::path xdg_data_home = appimage_data_home(inst.install_root);
    const fs::path data_dir = appimage_data_dir(title, inst.install_root);
    std::error_code ec;
    fs::create_directories(data_dir, ec);

    lp.env.emplace_back("APPDIR", path_utf8(appdir));
    lp.env.emplace_back("XDG_DATA_HOME", path_utf8(xdg_data_home));
    lp.cwd = data_dir;
    return data_dir;
}

// snesrecomp's local rewind is on unless SNESRECOMP_REWIND=0 is in the
// environment — it reads no config.ini key for it (runner/src/state/
// snes_rewind.c). So Retro's "Rewind" checkbox has to travel as env, which
// means it holds for launches through Retro and not for the exe run by hand.
void append_snes_rewind_launch_env(LaunchPlan& lp, const Paths& paths, const Title& title) {
    if (!is_snes_platform(title.platform)) return;
    if (load_snes_platform_settings(paths).rewind_enabled) return;  // runner default
    lp.env.emplace_back("SNESRECOMP_REWIND", "0");
}

#if defined(_WIN32)

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()),
                                nullptr, 0);
    if (n > 0) {
        std::wstring out(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()),
                            out.data(), n);
        return out;
    }
    // Legacy / ACP-sourced strings (path.string() without UTF-8).
    n = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring win_quote_arg(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    bool need = false;
    for (wchar_t c : arg) {
        if (c == L' ' || c == L'\t' || c == L'"') {
            need = true;
            break;
        }
    }
    if (!need) return arg;
    std::wstring out = L"\"";
    for (wchar_t c : arg) {
        if (c == L'"') out += L"\\\"";
        else out += c;
    }
    out += L'"';
    return out;
}

std::wstring build_launch_env_block(
    const std::vector<std::pair<std::string, std::string>>& env_extra) {
    if (env_extra.empty()) return {};
    std::map<std::wstring, std::wstring, std::less<>> vars;
    LPWCH strings = GetEnvironmentStringsW();
    if (strings) {
        for (LPCWSTR p = strings; *p;) {
            const std::wstring entry(p);
            p += entry.size() + 1;
            const size_t eq = entry.find(L'=');
            if (eq == std::wstring::npos || eq == 0) continue;
            std::wstring key = entry.substr(0, eq);
            for (wchar_t& c : key) c = static_cast<wchar_t>(towlower(c));
            vars[key] = entry;
        }
        FreeEnvironmentStringsW(strings);
    }
    for (const auto& [k, v] : env_extra) {
        if (k.empty()) continue;
        const std::wstring wk = utf8_to_wide(k);
        std::wstring key_l = wk;
        for (wchar_t& c : key_l) c = static_cast<wchar_t>(towlower(c));
        vars[key_l] = wk + L"=" + utf8_to_wide(v);
    }
    std::wstring block;
    for (const auto& [_, entry] : vars) {
        block += entry;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

bool spawn_process(const LaunchPlan& plan, bool detach, int* exit_code, std::string* error) {
    std::wstring cmdline;
    for (size_t i = 0; i < plan.argv.size(); ++i) {
        if (i) cmdline.push_back(L' ');
        cmdline += win_quote_arg(utf8_to_wide(plan.argv[i]));
    }
    std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back(L'\0');

    std::wstring cwd;
    if (!plan.cwd.empty()) cwd = plan.cwd.wstring();

    std::wstring env_block = build_launch_env_block(plan.env);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = detach ? DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP : 0;
    if (!env_block.empty()) flags |= CREATE_UNICODE_ENVIRONMENT;
    const BOOL ok = CreateProcessW(
        nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, flags,
        env_block.empty() ? nullptr : env_block.data(),
        cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    if (!ok) {
        if (error) *error = "CreateProcess failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    if (detach) {
        CloseHandle(pi.hProcess);
        if (exit_code) *exit_code = 0;
        return true;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (exit_code) *exit_code = static_cast<int>(code);
    return true;
}

#else

bool spawn_process(const LaunchPlan& plan, bool detach, int* exit_code, std::string* error) {
    std::vector<char*> av;
    av.reserve(plan.argv.size() + 1);
    for (const auto& s : plan.argv) av.push_back(const_cast<char*>(s.c_str()));
    av.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) {
        if (error) *error = "fork failed";
        return false;
    }
    if (pid == 0) {
        sanitize_env_for_external_child();
        for (const auto& [k, v] : plan.env) {
            if (k.empty()) continue;
            ::setenv(k.c_str(), v.c_str(), 1);
        }
        if (!plan.cwd.empty()) {
            if (chdir(plan.cwd.c_str()) != 0) {
                // Still try exec — titles usually anchor on exe dir.
            }
        }
        // Exec argv[0], not plan.binary. For Wine launches argv is
        // [wine, game.exe, ...] — exec'ing the .exe via binfmt while leaving
        // "wine" as argv[0] shifts arguments so the .exe path is seen as a
        // positional ROM (Wrong ROM / rom.cfg rewritten to the exe).
        execv(av[0], av.data());
        _exit(127);
    }

    if (detach) {
        if (exit_code) *exit_code = 0;
        return true;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        if (error) *error = "waitpid failed";
        return false;
    }
    if (WIFEXITED(status)) {
        if (exit_code) *exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        if (exit_code) *exit_code = 128 + WTERMSIG(status);
        if (error) *error = "process killed by signal";
    } else {
        if (exit_code) *exit_code = 1;
    }
    return true;
}

#endif

} // namespace

bool launch_app_detached(const fs::path& app, const std::vector<std::string>& args,
                         std::string* error) {
    LaunchPlan plan;
    plan.binary = app;
    plan.cwd = app.parent_path();
    plan.argv.push_back(app.string());
    plan.argv.insert(plan.argv.end(), args.begin(), args.end());
    int code = 0;
    return spawn_process(plan, /*detach=*/true, &code, error);
}

LaunchMode parse_launch_mode(const std::string& s, std::string* error) {
    if (s.empty() || s == "default" || s == "launcher") return LaunchMode::Default;
    if (s == "direct" || s == "no-launcher") return LaunchMode::Direct;
    if (s == "netplay") return LaunchMode::Netplay;
    if (error) *error = "unknown launch mode '" + s + "' (default|direct|netplay)";
    return LaunchMode::Default;
}

const char* launch_mode_name(LaunchMode mode) {
    switch (mode) {
    case LaunchMode::Default:
        return "default";
    case LaunchMode::Direct:
        return "direct";
    case LaunchMode::Netplay:
        return "netplay";
    }
    return "default";
}

namespace {

// Small file/line helpers for the per-install settings below. Local rather
// than shared: these edit a game's own config, and the launcher's other
// writers here already have their own conventions.
std::string skip_read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string skip_trim(std::string s) {
    const char* ws = " \t\r\n";
    const auto b = s.find_first_not_of(ws);
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(ws) - b + 1);
}

std::vector<std::string> skip_split_lines(const std::string& body) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : body) {
        if (c == '\n') { out.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string skip_unquote(std::string v) {
    v = skip_trim(std::move(v));
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                          (v.front() == '\'' && v.back() == '\'')))
        v = v.substr(1, v.size() - 2);
    return v;
}

bool skip_truthy(const std::string& v) {
    const std::string t = skip_unquote(v);
    return t == "true" || t == "1" || t == "yes";
}

bool is_snes_slug(const std::string& p) { return p == "snes" || p == "sfc"; }

// Replace `key = value` inside [section], or append the section/key. Same
// surgical shape as set_mod_enabled: everything else in the file is preserved
// byte for byte, because these are the game's own settings.
bool upsert_keyed_line(const fs::path& path, const std::string& section, const std::string& key,
                       const std::string& value, bool toml, std::string* error) {
    std::vector<std::string> lines = skip_split_lines(skip_read_file(path));
    const std::string want = toml ? (key + " = " + value) : (key + "=" + value);
    const std::string header = "[" + section + "]";

    long sec_begin = -1, sec_end = static_cast<long>(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = skip_trim(lines[i]);
        if (t.empty() || t[0] != '[') continue;
        if (sec_begin < 0) {
            std::string name = t;
            const size_t close = name.find(']');
            if (close != std::string::npos) name = skip_trim(name.substr(1, close - 1));
            if (name == section) { sec_begin = static_cast<long>(i); continue; }
        } else {
            sec_end = static_cast<long>(i);
            break;
        }
    }

    bool replaced = false;
    if (sec_begin >= 0) {
        for (long i = sec_begin + 1; i < sec_end; ++i) {
            const std::string t = skip_trim(lines[static_cast<size_t>(i)]);
            const size_t eq = t.find('=');
            if (t.empty() || t[0] == '#' || eq == std::string::npos) continue;
            if (skip_trim(t.substr(0, eq)) != key) continue;
            lines[static_cast<size_t>(i)] = want;
            replaced = true;
            break;
        }
        if (!replaced) {
            lines.insert(lines.begin() + sec_begin + 1, want);
            replaced = true;
        }
    }
    if (!replaced) {
        if (!lines.empty() && !skip_trim(lines.back()).empty()) lines.push_back("");
        lines.push_back(header);
        lines.push_back(want);
    }

    std::string out;
    for (const std::string& l : lines) { out += l; out += '\n'; }
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path temp = path.string() + ".tmp";
    {
        std::ofstream f(temp, std::ios::trunc | std::ios::binary);
        if (!f) {
            if (error) *error = "cannot write " + temp.string();
            return false;
        }
        f << out;
        if (!f) {
            if (error) *error = "cannot finish " + temp.string();
            return false;
        }
    }
    retcomm::robust_rename(temp, path, ec);
    if (ec) {
        ec.clear();
        fs::remove(path, ec);
        ec.clear();
        retcomm::robust_rename(temp, path, ec);
    }
    if (ec) {
        if (error) *error = "cannot publish " + path.string() + ": " + ec.message();
        return false;
    }
    return true;
}

// One key in one section. Both files are flat ini/toml here, so this walks
// them directly rather than dragging in a general parser for a single lookup.
std::string read_keyed_line(const fs::path& path, const std::string& section,
                            const std::string& key) {
    bool in_section = false;
    for (const std::string& raw : skip_split_lines(skip_read_file(path))) {
        const std::string line = skip_trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[') {
            const size_t close = line.find(']');
            in_section = close != std::string::npos &&
                         skip_trim(line.substr(1, close - 1)) == section;
            continue;
        }
        if (!in_section) continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (skip_trim(line.substr(0, eq)) != key) continue;
        return skip_unquote(line.substr(eq + 1));
    }
    return {};
}

} // namespace

bool title_skip_launcher(const fs::path& game_dir, const std::string& platform) {
    if (game_dir.empty()) return false;
    if (is_snes_slug(platform))
        return skip_truthy(read_keyed_line(game_dir / "config.ini", "General", "SkipLauncher"));
    return skip_truthy(read_keyed_line(game_dir / "settings.toml", "launcher", "skip_launcher"));
}

bool set_title_skip_launcher(const fs::path& game_dir, const std::string& platform, bool on,
                             std::string* error) {
    if (game_dir.empty()) {
        if (error) *error = "no game directory";
        return false;
    }
    if (is_snes_slug(platform)) {
        return upsert_keyed_line(game_dir / "config.ini", "General", "SkipLauncher",
                                 on ? "1" : "0", /*toml=*/false, error);
    }
    return upsert_keyed_line(game_dir / "settings.toml", "launcher", "skip_launcher",
                             on ? "true" : "false", /*toml=*/true, error);
}

LaunchPlan plan_launch(const Paths& paths, const Title& title, const LaunchOptions& opts) {
    LaunchPlan lp;
    lp.title = &title;
    lp.mode = opts.mode;

    if (opts.mode == LaunchMode::Netplay && opts.netplay_record.empty() &&
        opts.netplay_query.empty()) {
        lp.ready = false;
        lp.message = "launch mode 'netplay' starts a match the hub's lobby "
                     "negotiated; it needs a launch record (docs/NETPLAY_HANDOFF.md)\n";
        return lp;
    }

    const AppConfig cfg = load_app_config(paths.config_path);
    const InstallPlan inst = inspect_install_any(paths, cfg, title);
    lp.binary = inst.binary_path;
    if (!inst.installed || lp.binary.empty()) {
        lp.ready = false;
        std::ostringstream oss;
        oss << "cannot launch: " << inst.message << "\n"
            << "  tip: retcomm install " << title.id << "\n";
        lp.message = oss.str();
        return lp;
    }
    // A set installs one executable per program in one folder; the install
    // record names the first. Another program is its sibling.
    if (!opts.program.empty() && !title.launch.programs.empty()) {
        const TitleProgram* prog = nullptr;
        for (const auto& p : title.launch.programs)
            if (p.id == opts.program) prog = &p;
        const std::string name = prog ? program_binary_for_host(*prog) : std::string();
        const fs::path sibling = name.empty() ? fs::path() : lp.binary.parent_path() / name;
        std::error_code ec;
        if (sibling.empty() || !fs::is_regular_file(sibling, ec)) {
            lp.ready = false;
            lp.message = "cannot launch: " + title.id + " has no program '" + opts.program +
                         "' in " + lp.binary.parent_path().string() + "\n";
            return lp;
        }
        lp.binary = sibling;
    }

    lp.cwd = lp.binary.parent_path();
    // Must run before anything derives paths from lp.cwd: an AppImage install
    // moves the game's working directory out of the release tree.
    plan_appimage_launch(lp, title, inst);
    append_psx_codegen_launch_env(lp, title, inst.install_root);
    append_snes_rewind_launch_env(lp, paths, title);
    lp.media_path = launch_media_path(title, opts.rom_path);
    if (is_disc_platform(title.platform)) {
        if (!opts.rom_path.empty() && lp.media_path.empty()) {
            lp.ready = false;
            std::ostringstream oss;
            oss << "cannot launch: disc titles require a .cue or .car, or for psx a .chd "
                   "(not a .bin/.img)\n"
                << "  bound:  " << opts.rom_path.string() << "\n"
                << "  tip: keep the Redump .cue next to the track images, then "
                   "Refresh Library / ROM scan\n";
            lp.message = oss.str();
            return lp;
        }
        const std::string media_ext = lower_ext(lp.media_path);
        if (!lp.media_path.empty() && media_ext != ".cue" && media_ext != ".car" &&
            !(media_ext == ".chd" && title.platform == "psx")) {
            lp.ready = false;
            lp.message = "cannot launch: internal error — refusing non-.cue/.car/.chd disc path: " +
                         lp.media_path.string() + "\n";
            return lp;
        }
    }
    lp.bios_path = opts.bios_path;
    lp.use_openbios = opts.use_openbios;
    if (lp.use_openbios) lp.bios_path.clear();
    if (!opts.save_path.empty()) {
        std::error_code ec;
        fs::path sp = opts.save_path;
        if (!sp.is_absolute()) {
            const std::string s = opts.save_path.generic_string();
            if (s.rfind("saves/", 0) == 0 || s.rfind("saves\\", 0) == 0)
                sp = lp.cwd / opts.save_path;
            else
                sp = lp.cwd / "saves" / opts.save_path.filename();
        }
        if (fs::exists(sp, ec)) lp.save_path = sp;
        else lp.save_path = opts.save_path; // bind may still resolve / report
    }

    lp.use_wine =
        (inst.record && inst.record->runtime == "wine") ||
        (host_os_key() != "windows" && lower_ext(lp.binary) == ".exe");
    std::string wine_bin;
    if (lp.use_wine) {
        std::string wine_err;
        wine_bin = resolve_wine_binary(&wine_err);
        if (wine_bin.empty()) {
            lp.ready = false;
            lp.message = "cannot launch via Wine: " + wine_err + "\n" +
                         "  tip: install wine/wine64 and ensure it is on PATH\n";
            return lp;
        }
    }

    // Skip Launcher is a per-install setting (settings.toml [launcher] for
    // psxrecomp, config.ini [General] for snesrecomp), but a command line wins
    // over a config file: passing --launcher here re-opened the engine's own
    // launcher screen no matter what the setting said, which made the hub's
    // checkbox look broken. Honour it by not asking for the screen at all.
    const bool skip_launcher = title_skip_launcher(lp.cwd, title.platform);
    // A netplay launch always runs the game's launcher, whatever Skip Launcher
    // says: that is where the match record is taken (recomp-ui
    // recomp_launcher_run_window), and it opens no window for it.
    const bool netplay = opts.mode == LaunchMode::Netplay;
    const bool open_launcher = netplay || ((opts.mode == LaunchMode::Default) && !skip_launcher);
    append_default_argv(lp, title, open_launcher);
    if (netplay && !opts.netplay_query.empty()) {
        lp.argv.emplace_back("--netplay-query");
        lp.argv.push_back(path_for_guest(opts.netplay_query, lp.use_wine));
    } else if (netplay) {
        lp.env.emplace_back("RECOMP_NETPLAY_LAUNCH",
                            path_for_guest(opts.netplay_record, lp.use_wine));
    }
    if (lp.use_wine) lp.argv.insert(lp.argv.begin(), wine_bin);

    // Persist paths where recomp-ui / hosts already look.
    if (!lp.media_path.empty()) {
        const char* cfg_name = is_disc_platform(title.platform) ? "disc.cfg" : "rom.cfg";
        lp.staged_cfg = lp.cwd / cfg_name;
    }
    // Retail: write the dump path. OpenBIOS: write an empty bios.cfg so a
    // prior SCPH sidecar cannot hydrate the game launcher / runtime.
    if (!lp.bios_path.empty() || lp.use_openbios) lp.staged_bios_cfg = lp.cwd / "bios.cfg";

    // psxrecomp launcher preselect: stage settings.toml [bios]/[disc] for
    // current release builds (CLI --disc is intentionally omitted).
    // OpenBIOS also stages so a stale [bios] path is stripped.
    if (is_disc_platform(title.platform) &&
        (!lp.bios_path.empty() || lp.use_openbios || !lp.media_path.empty())) {
        lp.staged_settings = lp.cwd / "settings.toml";
    }

    lp.ready = true;
    std::ostringstream oss;
    oss << "launch plan for " << title.id << "\n"
        << "  mode:   " << launch_mode_name(lp.mode) << "\n"
        << "  binary: " << lp.binary.string() << "\n"
        << "  cwd:    " << lp.cwd.string() << "\n";
    if (lp.use_wine) oss << "  runtime: wine\n";
    if (!inst.installed_tag.empty()) oss << "  version:" << " " << inst.installed_tag << "\n";
    if (lp.use_openbios)
        oss << "  bios:   (OpenBIOS — clear bios.cfg)\n";
    else if (!lp.bios_path.empty())
        oss << "  bios:   " << lp.bios_path.string() << "\n"
            << "          guest: " << path_for_guest(lp.bios_path, lp.use_wine) << "\n";
    else if (title.requires_bios())
        oss << "  bios:   (missing — run retcomm bios scan or pass --bios)\n";
    if (!lp.media_path.empty())
        oss << "  media:  " << lp.media_path.string() << "\n"
            << "          guest: " << path_for_guest(lp.media_path, lp.use_wine) << "\n";
    else
        oss << "  media:  (none — game launcher can browse/prompt)\n";
    if (!lp.save_path.empty()) {
        oss << "  save:   " << lp.save_path.string() << "\n";
        if (!is_snes_platform(title.platform))
            oss << "          argv:  " << save_arg_for_plan(lp) << "\n";
    }
    if (!lp.staged_bios_cfg.empty()) {
        oss << "  stage:  " << lp.staged_bios_cfg.string();
        if (lp.use_openbios) oss << " (empty = OpenBIOS)";
        oss << "\n";
    }
    if (!lp.staged_cfg.empty()) oss << "  stage:  " << lp.staged_cfg.string() << "\n";
    if (!lp.staged_settings.empty())
        oss << "  stage:  " << lp.staged_settings.string() << " ([bios]/[disc])\n";
    for (const auto& [k, v] : lp.env)
        oss << "  env:    " << k << "=" << v << "\n";
    oss << "  argv:   " << format_argv(lp.argv) << "\n";
    lp.message = oss.str();
    return lp;
}

namespace {

// The flag a build that takes hub matches parses (psxrecomp main.cpp,
// snesrecomp host_main.c): it is in the executable as a string literal.
bool file_contains(const fs::path& file, const std::string& needle) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    std::vector<char> buf(1 << 20);
    std::string carry;
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        std::string chunk = carry;
        chunk.append(buf.data(), static_cast<size_t>(got));
        if (chunk.find(needle) != std::string::npos) return true;
        carry = chunk.size() >= needle.size() ? chunk.substr(chunk.size() - needle.size() + 1)
                                              : chunk;
    }
    return false;
}

} // namespace

bool launch_supports_netplay_handoff(const LaunchPlan& plan) {
    static std::mutex mu;
    using FileStamp = std::pair<std::uintmax_t, fs::file_time_type>;
    static std::map<std::string, std::pair<FileStamp, bool>> memo;  // path -> (stamp, answer)
    std::vector<fs::path> files;
    std::error_code ec;
    if (plan.binary.filename() == "AppRun") {
        for (const auto& e : fs::directory_iterator(plan.binary.parent_path() / "usr" / "bin", ec))
            if (e.is_regular_file(ec)) files.push_back(e.path());
    } else if (!plan.binary.empty()) {
        files.push_back(plan.binary);
    }
    for (const fs::path& f : files) {
        const auto size = fs::file_size(f, ec);
        if (ec) continue;
        const auto mtime = fs::last_write_time(f, ec);
        if (ec) continue;
        const FileStamp stamp{size, mtime};
        bool yes = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            const auto it = memo.find(path_utf8(f));
            if (it != memo.end() && it->second.first == stamp) {
                if (it->second.second) return true;
                continue;
            }
        }
        yes = file_contains(f, "--netplay-query");
        std::lock_guard<std::mutex> lk(mu);
        memo[path_utf8(f)] = {stamp, yes};
        if (yes) return true;
    }
    return false;
}

LaunchResult launch_title(const Paths& paths, const Title& title, const LaunchOptions& opts) {
    LaunchResult result;
    result.plan = plan_launch(paths, title, opts);
    result.dry_run = opts.dry_run;

    if (!result.plan.ready) {
        result.message = result.plan.message;
        return result;
    }

    // Canonicalize saves (promote install→library, mint if needed), then bind
    // [memcard] / cart slots before staging rom.cfg.
    {
        const AppConfig cfg = load_app_config(paths.config_path);
        auto ensured =
            ensure_canonical_save(paths, cfg, title, opts.rom_path, /*mint_if_missing=*/true);
        if (ensured.ok) {
            if (result.plan.save_path.empty()) result.plan.save_path = ensured.save.host_path;
            if (!ensured.message.empty())
                result.plan.message += "  saves:  " + ensured.message + "\n";
        } else if (!ensured.message.empty()) {
            result.plan.message += "  warning: " + ensured.message + "\n";
        }
        auto bind = bind_recomp_save_paths(paths, cfg, title, result.plan.use_wine,
                                           result.plan.save_path, opts.save_path_card2,
                                           opts.save_path_card2_blank);
        if (bind.ok) {
            if (result.plan.save_path.empty() && !bind.active_save.empty())
                result.plan.save_path = bind.active_save;
            if (!is_disc_platform(title.platform) && !result.plan.save_path.empty()) {
                const bool has_flag = std::find(result.plan.argv.begin(), result.plan.argv.end(),
                                                "--save-path") != result.plan.argv.end();
                if (!has_flag) append_save_path_argv(result.plan, title);
            }
            if (!bind.message.empty())
                result.plan.message += "  saves:  " + bind.message + "\n";
        } else if (!bind.message.empty()) {
            result.plan.message += "  warning: " + bind.message + "\n";
        }
    }

    // Cart: install-local library.<ext> so rom.cfg is next to the binary
    // (native + Wine). GBA also gets library.sav for the launcher Save row.
    {
        std::string note;
        // Not linking the ROM is a normal outcome (no symlink privilege, library
        // on another volume) — rom.cfg then names the library path directly, so
        // report it as staging detail rather than a warning.
        if (stage_cart_launcher_sidecars(result.plan, title, &note) && !note.empty())
            result.plan.message += "  stage:  " + note + "\n";
        else if (!note.empty())
            result.plan.message += "  stage:  ROM stays in the library — " + note + "\n";
    }

    if (!result.plan.staged_bios_cfg.empty() &&
        (result.plan.use_openbios || !result.plan.bios_path.empty())) {
        std::string err;
        // Empty file = intentional OpenBIOS (psxrecomp BIOS_SELECTION.md).
        // Do not delete: a missing bios.cfg can rediscover a nearby SCPH dump.
        const std::string bios_line =
            result.plan.use_openbios
                ? std::string{}
                : path_for_guest(result.plan.bios_path, result.plan.use_wine);
        if (!write_text_file(result.plan.staged_bios_cfg, bios_line, &err)) {
            result.plan.message += "  warning: " + err + "\n";
        }
    }
    if (!result.plan.staged_cfg.empty() && !result.plan.media_path.empty()) {
        std::string err;
        const fs::path cfg_media =
            !result.plan.staged_rom_link.empty() ? result.plan.staged_rom_link
                                                 : result.plan.media_path;
        const std::string guest_media = path_for_guest(cfg_media, result.plan.use_wine);
        if (!write_text_file(result.plan.staged_cfg, guest_media, &err)) {
            // Disc: never keep a stale disc.cfg (often a prior .bin path).
            if (is_disc_platform(title.platform)) {
                result.message = result.plan.message + "  error: " + err + "\n" +
                                 "  tip: chown the install dir so Retro can write disc.cfg\n";
                return result;
            }
            // Cart + --launcher seeds ONLY via rom.cfg. A stale file (often the
            // .exe path left by a prior root-owned install) causes Wrong ROM.
            // Fall back to a positional direct boot so Play still works.
            const bool cart_launcher = opts.mode == LaunchMode::Default;
            result.plan.message += "  warning: " + err + "\n";
            if (cart_launcher) {
                set_cart_direct_argv(result.plan, title);
                if (result.plan.use_wine) {
                    std::string wine_err;
                    const std::string wine_bin = resolve_wine_binary(&wine_err);
                    if (!wine_bin.empty())
                        result.plan.argv.insert(result.plan.argv.begin(), wine_bin);
                }
                result.plan.message +=
                    "  warning: could not seed rom.cfg — launching ROM directly "
                    "(skipping dedicated launcher UI)\n"
                    "  tip: chown the install dir to your user, then Play again "
                    "for the launcher UI\n"
                    "  argv:   " +
                    format_argv(result.plan.argv) + "\n";
            } else {
                result.plan.message += "  warning: continuing with existing cfg / argv\n";
            }
        }
    }
    if (!result.plan.staged_settings.empty()) {
        std::string err;
        if (!upsert_psxrecomp_settings(
                result.plan.staged_settings,
                path_for_guest(result.plan.bios_path, result.plan.use_wine),
                path_for_guest(result.plan.media_path, result.plan.use_wine), &err)) {
            if (is_disc_platform(title.platform)) {
                result.message = result.plan.message + "  error: " + err + "\n" +
                                 "  tip: chown the install dir so Retro can write settings.toml\n";
                return result;
            }
            result.plan.message += "  warning: " + err + "\n";
        }
    }

    // Active HD texture pack → install settings.toml. Runs for every PSX title,
    // including ones excluded from the global platform merge below: the pack is a
    // per-title choice, not a global display preference.
    if (is_psx_platform(title.platform) && !result.plan.staged_settings.empty()) {
        const AppState st = load_app_state(paths.state_path);
        const std::string pack_id = active_texture_pack_for(st, title.id);
        std::string pack_dir;
        if (!pack_id.empty()) {
            const fs::path dir = texture_packs_dir(paths, title.id) / pack_id;
            std::error_code ec;
            if (fs::is_directory(dir, ec))
                pack_dir = path_for_guest(dir, result.plan.use_wine);
            else
                result.plan.message +=
                    "  warning: texture pack '" + pack_id + "' is missing — using native textures\n";
        }
        std::string err;
        if (!apply_texture_pack_settings(result.plan.staged_settings, !pack_dir.empty(),
                                         pack_dir, &err))
            result.plan.message += "  warning: " + err + "\n";
        else if (!pack_dir.empty())
            result.plan.message += "  textures: " + pack_id + "\n";
    }

    // Global platform Configure prefs (PSX settings.toml / config.ini, SNES
    // config.ini / keybinds.ini) → the install cwd.
    if (platform_has_config_section(title.platform) && !result.plan.cwd.empty()) {
        const AppState st = load_app_state(paths.state_path);
        auto applied = apply_platform_defaults(paths, st, title, result.plan.cwd);
        if (!applied.message.empty()) {
            if (applied.ok && !applied.skipped)
                result.plan.message += "  platform: " + applied.message + "\n";
            else if (!applied.ok)
                result.plan.message += "  warning: " + applied.message + "\n";
        }
    }

    if (opts.dry_run) {
        result.ok = true;
        result.message = result.plan.message + "  status: dry-run (not spawned)\n";
        return result;
    }

    std::string err;
    int code = 0;
    if (!spawn_process(result.plan, opts.detach, &code, &err)) {
        result.message = result.plan.message + "  error: " + err + "\n";
        return result;
    }

    result.ok = true;
    result.exit_code = code;
    if (opts.detach) {
        result.message = result.plan.message + "  status: launched (detached)\n";
    } else {
        std::ostringstream oss;
        oss << result.plan.message << "  status: exited with code " << code << "\n";
        result.message = oss.str();
        // Treat signal deaths / exec failure as failure; normal game quit (0) ok.
        if (code == 127) {
            result.ok = false;
            result.message += "  error: exec failed (binary missing or not executable)\n";
        }
    }
    return result;
}

} // namespace retcomm
