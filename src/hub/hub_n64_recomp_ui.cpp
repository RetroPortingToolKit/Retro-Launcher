#include "hub/hub_n64_recomp_ui.hpp"

#include "hub/hub_core_settings.hpp"
#include "launcher_profile.h"
#include "retcomm/mods.hpp"
#include "transport.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <string_view>

namespace retcomm::hub {
namespace {

constexpr char kDiagnostics[] = "n64.gameplay-diagnostics";
constexpr char kRecord[] = "record";

struct Launcher {
    const TitleInfo& title;
    const fs::path& data;
    ModScanResult mods;
    bool recording = false;
    std::string error;

    void refresh() {
        mods = scan_game_mods(title.title_dir, {}, data);
        auto& pkgs = mods.packages;
        pkgs.erase(std::remove_if(pkgs.begin(), pkgs.end(), [](const ModPackageInfo& p) {
            return p.has_cartridge_patches || p.id == kDiagnostics;
        }), pkgs.end());
        recording = load_gameplay_diagnostics(data, title.id);
    }

    const ModPackageInfo* package(const char* id) const {
        for (const auto& p : mods.packages)
            if (p.id == id) return &p;
        return nullptr;
    }
};

template <size_t N>
void copy(char (&out)[N], const std::string& text) {
    SDL_strlcpy(out, text.c_str(), N);
}

int feature_count(void* ctx) {
    const auto& state = *static_cast<const Launcher*>(ctx);
    int count = 1;
    for (const auto& pkg : state.mods.packages) count += static_cast<int>(pkg.features.size());
    return count;
}

int feature_get(void* ctx, int index, RecompLauncherCModFeature* out) {
    const auto& state = *static_cast<const Launcher*>(ctx);
    *out = {};
    if (index == 0) {
        copy(out->package_id, kDiagnostics);
        copy(out->id, kRecord);
        copy(out->package_name, "Gameplay diagnostics");
        copy(out->name, "Record gameplay and input");
        copy(out->description, "Save session diagnostics and input recordings for replay and troubleshooting.");
        copy(out->group, "Diagnostics");
        out->enabled = state.recording;
        return 1;
    }
    for (const auto& pkg : state.mods.packages) {
        for (const auto& feature : pkg.features) {
            if (--index != 0) continue;
            copy(out->package_id, pkg.id);
            copy(out->package_version, pkg.version);
            copy(out->package_name, pkg.name);
            copy(out->id, feature.id);
            copy(out->name, feature.name);
            copy(out->description, feature.description.empty() ? pkg.description : feature.description);
            copy(out->group, feature.group);
            copy(out->author, pkg.author);
            out->enabled = feature.enabled;
            out->option_count = static_cast<int>(std::count_if(pkg.options.begin(), pkg.options.end(),
                [&](const ModOptionInfo& opt) { return opt.feature_id == feature.id; }));
            return 1;
        }
    }
    return 0;
}

int feature_enable(void* ctx, const char* package, const char* feature, int enabled) {
    auto& state = *static_cast<Launcher*>(ctx);
    state.error.clear();
    const auto* pkg = state.package(package);
    bool saved = false;
    if (std::string_view(package) == kDiagnostics && std::string_view(feature) == kRecord) {
        saved = save_gameplay_diagnostics(state.data, state.title.id, enabled != 0, &state.error);
    } else if (pkg) {
        saved = set_scanned_mod_enabled(state.mods, state.title.title_dir, *pkg, feature,
                                        enabled != 0, &state.error);
    }
    if (saved) state.refresh();
    return saved;
}

int option_get(void* ctx, const char* package, const char* feature, int index,
               RecompLauncherCModOption* out) {
    const auto* pkg = static_cast<const Launcher*>(ctx)->package(package);
    if (!pkg) return 0;
    for (const auto& opt : pkg->options) {
        if (opt.feature_id != feature || index-- != 0) continue;
        *out = {};
        copy(out->id, opt.id);
        copy(out->label, opt.label);
        copy(out->description, opt.description);
        copy(out->value, opt.value);
        copy(out->default_value, opt.default_value);
        out->type = RECOMP_MOD_OPTION_BOOLEAN;
        if (opt.type == "choice") out->type = RECOMP_MOD_OPTION_CHOICE;
        if (opt.type == "integer") out->type = RECOMP_MOD_OPTION_INTEGER;
        out->min_value = opt.min;
        out->max_value = opt.max;
        out->step = opt.step;
        out->choice_count = static_cast<int>(opt.choices.size());
        return 1;
    }
    return 0;
}

int choice_get(void* ctx, const char* package, const char* feature, const char* option,
               int index, RecompLauncherCModChoice* out) {
    const auto* pkg = static_cast<const Launcher*>(ctx)->package(package);
    if (!pkg || index < 0) return 0;
    for (const auto& opt : pkg->options) {
        if (opt.feature_id != feature || opt.id != option || size_t(index) >= opt.choices.size())
            continue;
        *out = {};
        copy(out->value, opt.choices[index].value);
        copy(out->label, opt.choices[index].label);
        return 1;
    }
    return 0;
}

int option_set(void* ctx, const char* package, const char* feature, const char* option,
               const char* value) {
    auto& state = *static_cast<Launcher*>(ctx);
    state.error.clear();
    const auto* pkg = state.package(package);
    if (!pkg || !set_scanned_mod_option(state.mods, state.title.title_dir, *pkg, feature, option,
                                       value, &state.error)) return 0;
    state.refresh();
    return 1;
}

int commit(void* ctx, const char* path) {
    auto& state = *static_cast<Launcher*>(ctx);
    const fs::path image = retro::corelink::utf8_path(path ? path : "");
    const auto checked = check_rom(image, state.title.rom);
    if (!checked.ok) {
        state.error = "Select the original " + state.title.rom.label + " cartridge image. " + checked.error;
        return 0;
    }
    state.error.clear();
    return remember_rom(state.data, image, &state.error);
}
} // namespace

RecompUiResult show_n64_recomp_ui(const TitleInfo& title, const fs::path& data,
                                 const fs::path& assets, std::string& rom,
                                 bool& fullscreen, std::string& error) {
    Launcher state{title, data, {}, false, {}};
    state.refresh();
    RecompLauncherCModProvider mods{};
    mods.ctx = &state;
    mods.feature_count = feature_count;
    mods.feature_get = feature_get;
    mods.feature_enable = feature_enable;
    mods.feature_option_get = option_get;
    mods.feature_choice_get = choice_get;
    mods.feature_set_option = option_set;
    mods.commit = commit;
    mods.last_error = [](void* ctx) { return static_cast<Launcher*>(ctx)->error.c_str(); };

    auto prefs = load_play_prefs(data);
    RecompLauncherCSettings settings{};
    settings.volume = prefs.volume;
    settings.fullscreen = fullscreen;
    RecompLauncherCGameInfo game{};
    launcher_profile_apply("n64", &game);
    game.name = title.name.c_str();
    game.has_renderer = game.has_antialiasing = game.has_supersampling = 0;
    game.lock_device = game.hide_rebind = 1;
    game.mods = &mods;
    game.host_persists_paths = 1;
    static const char* patterns[] = {"*.z64"};
    game.rom_patterns = patterns;
    game.num_rom_patterns = 1;
    game.rom_filter_desc = "Nintendo 64 ROM (.z64)";
    RecompLauncherCRomRevision revision{};
    revision.label = title.rom.label.c_str();
    revision.sha256_hex = title.rom.sha256.c_str();
    revision.supported = 1;
    game.rom_revisions = &revision;
    game.num_rom_revisions = 1;
    const auto config = retro::corelink::path_utf8(data / "recomp-ui.ini");
    const auto rom_config = retro::corelink::path_utf8(data / "rom.cfg");
    game.config_path = config.c_str();
    game.rom_cache_path = rom_config.c_str();
    const auto assets_path = retro::corelink::path_utf8(assets);
    const auto artwork = retro::corelink::path_utf8(title.boxart);
    if (!artwork.empty()) game.boxart_path = artwork.c_str();
    recomp_launcher_set_game_version(title.version.c_str());

    std::array<char, 4096> picked{};
    const int result = recomp_launcher_run_window((title.name + " Launcher").c_str(), &settings,
        &game, assets_path.c_str(), rom.c_str(), picked.data(), picked.size());
    if (result == RECOMP_LAUNCHER_RESULT_UNAVAILABLE) {
        error = "The recomp-ui launcher could not open.";
        return RecompUiResult::Error;
    }
    if (settings.volume != prefs.volume) {
        prefs.volume = settings.volume;
        if (!save_play_prefs(data, prefs, &error)) return RecompUiResult::Error;
    }
    fullscreen = settings.fullscreen != 0;
    if (result != RECOMP_LAUNCHER_RESULT_LAUNCH) return RecompUiResult::Quit;
    rom = picked.data();
    return RecompUiResult::Play;
}

} // namespace retcomm::hub
