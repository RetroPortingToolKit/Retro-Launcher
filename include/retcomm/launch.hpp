#pragma once

#include "retcomm/catalog.hpp"
#include "retcomm/paths.hpp"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace retcomm {

// Disc path recorded in an install's settings.toml [disc], or empty. The
// runtime boots this over game.toml's discs list, so it is what the install is
// actually set to — read it back rather than assuming a written preference
// stuck (the player can change discs inside the game).
fs::path read_psxrecomp_settings_disc(const fs::path& settings_path);

// Point an install's settings.toml [disc] at `disc`, leaving [bios] and every
// other table alone. Empty `disc` clears the table (runtime falls back to
// game.toml's discs list).
// `disc_index` is the 1-based position in the title's disc roster; pass 0 when
// unknown. recomp-ui preselects on that index, not on the path.
bool set_psxrecomp_settings_disc(const fs::path& settings_path, const fs::path& disc,
                                 int disc_index, std::string* error = nullptr);

// The disc path Play hands the game for a bound ROM: a .cue (a .bin/.img's
// companion sheet), a .car, or for psx a .chd. Empty when a disc title's bound
// file is none of these (a naked .bin with no sheet, an .iso). Non-disc titles
// get `media` back unchanged.
fs::path launch_media_path(const Title& title, const fs::path& media);

namespace fs = std::filesystem;

// How Retro boots a title. Default opens the game's dedicated recomp-ui
// launcher. Netplay starts a match the hub's lobby negotiated
// (docs/NETPLAY_HANDOFF.md): the game's launcher runs, but takes the match
// from LaunchOptions::netplay_record instead of opening a window.
enum class LaunchMode {
    Default, // dedicated launcher / normal UI (--launcher)
    Direct,  // skip launcher UI when the title supports --no-launcher
    Netplay, // --launcher + RECOMP_NETPLAY_LAUNCH, or --netplay-query
};

struct LaunchOptions {
    LaunchMode mode = LaunchMode::Default;
    fs::path rom_path;  // optional; library index used when empty at CLI layer
    fs::path bios_path; // optional; bios index used when empty at CLI layer
    // Explicit OpenBIOS pick (hub __openbios__). Clears bios_path and stages an
    // empty bios.cfg so a prior retail sidecar cannot win at Play.
    bool use_openbios = false;
    // Optional native save (host path or release-relative "saves/Foo.sav").
    // Cart: --save-path; disc: settings.toml [memcard] card1 via bind.
    fs::path save_path;
    // Disc / dual-memcard: optional card2 path.
    // When save_path_card2_blank is true, force an empty card2.mcd.
    // When both blank-flag and path are unset, bind auto-picks card2.
    fs::path save_path_card2;
    bool save_path_card2_blank = false;
    bool detach = false;
    bool dry_run = false;
    // A set's program id (TitleLaunch::programs); empty starts the program the
    // install record names (the first).
    std::string program;
    // LaunchMode::Netplay (docs/NETPLAY_HANDOFF.md), absolute paths, one of:
    //   netplay_record  the launch record: the game starts that match
    //   netplay_query   a query: the game answers into "<query>.answer", exits
    fs::path netplay_record;
    fs::path netplay_query;
};

// Whether this install boots straight into the game, skipping the engine's own
// launcher screen. Per-install, and each engine spells it its own way:
//   psxrecomp   settings.toml  [launcher] skip_launcher = true|false
//   snesrecomp  config.ini     [General]  SkipLauncher  = 1|0
// `platform` is the catalog slug (psx / snes / …); `game_dir` is the directory
// the game runs from, which is LaunchPlan::cwd.
//
// plan_launch consults this: a command line beats a config file, so asking for
// the launcher screen in argv would override the setting no matter what it
// said. Writes are surgical — only that one key changes.
bool title_skip_launcher(const fs::path& game_dir, const std::string& platform);
bool set_title_skip_launcher(const fs::path& game_dir, const std::string& platform, bool on,
                             std::string* error = nullptr);

struct LaunchPlan {
    const Title* title = nullptr;
    LaunchMode mode = LaunchMode::Default;
    fs::path binary;
    fs::path cwd; // usually binary parent (release dir)
    fs::path media_path; // ROM/disc actually passed / staged (host path)
    fs::path bios_path;  // BIOS passed / staged (host path)
    bool use_openbios = false; // stage empty bios.cfg; strip settings [bios]
    fs::path save_path;  // preferred native save (host path)
    // When set, rom.cfg is written with this path (install-local library.gba)
    // so GBA launcher Save row resolves to sibling library.sav — not the ES-DE tree.
    fs::path staged_rom_link;
    fs::path staged_cfg;      // rom.cfg or disc.cfg
    fs::path staged_bios_cfg; // bios.cfg (path or empty clear for OpenBIOS)
    fs::path staged_settings; // settings.toml ([bios]/[disc] for psxrecomp)
    std::vector<std::string> argv;
    // Extra env for the child (e.g. PSXRECOMP_PROJECT_ROOT → src/current).
    std::vector<std::pair<std::string, std::string>> env;
    bool use_wine = false;
    bool ready = false;
    std::string message;
};

struct LaunchResult {
    bool ok = false;
    bool dry_run = false;
    int exit_code = 0; // meaningful when !detach and process exited
    LaunchPlan plan;
    std::string message;
};

LaunchMode parse_launch_mode(const std::string& s, std::string* error = nullptr);
const char* launch_mode_name(LaunchMode mode);

// Build argv/cwd for the title. Does not spawn.
LaunchPlan plan_launch(const Paths& paths, const Title& title,
                       const LaunchOptions& opts = {});

// Plan + spawn (unless dry_run). Waits for the child unless detach.
LaunchResult launch_title(const Paths& paths, const Title& title,
                          const LaunchOptions& opts = {});

// Whether this install's game can take a match the hub negotiated
// (docs/NETPLAY_HANDOFF.md). Read from the executable, never by running it: a
// build without the support would not understand --netplay-query and would
// open its own launcher instead. An AppImage's AppRun is a script, so its
// payload's usr/bin is read. Remembered per file, size and mtime.
bool launch_supports_netplay_handoff(const LaunchPlan& plan);

// Starts an app on its own (an adopted title app, core_titles.hpp), detached,
// in its own directory, with an environment cleaned of this AppImage's.
bool launch_app_detached(const fs::path& app, const std::vector<std::string>& args,
                         std::string* error = nullptr);

} // namespace retcomm
