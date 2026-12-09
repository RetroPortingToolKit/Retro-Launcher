#pragma once

#include "retcomm/app_state.hpp"
#include "retcomm/bios_index.hpp"
#include "retcomm/catalog.hpp"
#include "retcomm/config.hpp"
#include "retcomm/core_titles.hpp"
#include "retcomm/data_root_migrate.hpp"
#include "retcomm/install.hpp"
#include "retcomm/launch.hpp"
#include "retcomm/library_index.hpp"
#include "retcomm/paths.hpp"
#include "retcomm/psx_platform_settings.hpp"
#include "retcomm/snes_platform_settings.hpp"
#include "retcomm/romm_fetch.hpp"
#include "retcomm/self_update.hpp"
#include "retcomm/steam_shortcut.hpp"
#include "retcomm/texture_packs.hpp"
#include "hub/hub_batch.hpp"

#include <atomic>
#include <cstddef>
#include <deque>
#include <future>
#include <mutex>
#include <set>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace retcomm::hub {

// Activity log line severity (drives hub UI colors).
enum class LogLevel : int {
    Info = 0, // muted
    Accent,   // notable (catalog / toolchain notices)
    Good,     // success
    Warn,     // recoverable / missing
    Error,    // failures
};

struct LogLine {
    LogLevel level = LogLevel::Info;
    std::string text;
};

enum class HubJob : int {
    None = 0,
    Install,
    InstallPrebuilt,
    InstallWine,
    Update,
    // Force disc→C generate + cmake rebuild (ignores codegen-cache).
    GenerateRebuild,
    Uninstall,
    UninstallPurge,
    // Drop per-title cmake build/ intermediates (keeps Play binary + saves).
    DeleteBuildData,
    // Move apps/<title> tree between configured install roots.
    MoveInstall,
    Launch,
    ScanRoms,
    FullScanRoms,
    ScanBios,
    FullScanBios,
    PurgeMissingFiles,
    CheckUpdates,
    CheckLaunchUpdate, // Play preflight on launch_worker (overlaps Install)
    FetchBoxart,
    FetchRommRom,
    FetchRommBios,
    ScanRommRoms,
    SyncRommSaves,
    SyncRommStates,
    SelfUpdate,
    RefreshCatalog,
    CheckToolchainUpdate,
    UpdateToolchain,
    CleanupOrphans,
    CleanupOrphansPurge,
    CleanupOldReleases,
    // Wipe apps/*/src/*/build/ cmake trees for every install (keeps Play + saves).
    CleanupCmakeBuildDirs,
    // Prune old toolchains / sdks / unreferenced engines / release zips / idle builds.
    CleanupSharedCaches,
    // Purge every install root + managed saves_root + platform/game config prefs.
    DeleteAllAppsAndSaves,
    // Move config+data to a user-chosen root, then relaunch (portable / 2nd drive).
    MigrateDataRoot,
    // Wipe library/RomM config + indexes, clear setup marker, relaunch into wizard.
    HardResetLibrarySettings,
    // Delete every Retro data/config root plus the app itself, then exit for good.
    UninstallEverything,
    // Drop the index rows of per-system folders taken out of Settings
    // (HubModel::queue_folder_removal). Serialized with the scans.
    ApplyFolderRemoval,
};

// Title install/build/update family — mutually exclusive with library scans.
inline bool hub_job_is_install(HubJob j) {
    switch (j) {
    case HubJob::Install:
    case HubJob::InstallPrebuilt:
    case HubJob::InstallWine:
    case HubJob::Update:
    case HubJob::GenerateRebuild:
    case HubJob::Uninstall:
    case HubJob::UninstallPurge:
    case HubJob::DeleteBuildData:
    case HubJob::MoveInstall:
    case HubJob::DeleteAllAppsAndSaves:
    case HubJob::HardResetLibrarySettings:
    case HubJob::UninstallEverything:
    case HubJob::FetchRommRom:
    case HubJob::FetchRommBios:
        return true;
    default:
        return false;
    }
}

// Jobs that may wait behind the current main-worker job (Install/Update/scan queue).
inline bool hub_job_is_queueable(HubJob j) {
    switch (j) {
    case HubJob::Install:
    case HubJob::InstallPrebuilt:
    case HubJob::InstallWine:
    case HubJob::Update:
    case HubJob::GenerateRebuild:
    case HubJob::MoveInstall:
    case HubJob::ScanRoms:
    case HubJob::FullScanRoms:
    case HubJob::ScanBios:
    case HubJob::FullScanBios:
    case HubJob::PurgeMissingFiles:
    case HubJob::ApplyFolderRemoval:
        return true;
    default:
        return false;
    }
}

struct QueuedHubJob {
    HubJob job = HubJob::None;
    std::string title_id;
    bool force_boxart = false;
    bool fetch_romm_first = false;
    // Install family: apps root chosen in the location modal (empty → default).
    fs::path apps_dir;
    // Scan/Purge: platform scope at enqueue time (empty = all platforms).
    std::string platform_filter;
    bool prefetch_catalog = false;
    // Install batch this job belongs to ("Install ready games"); 0 = none.
    int batch_id = 0;
};

// ROM / BIOS / RomM library index scans — mutually exclusive with install jobs.
inline bool hub_job_is_scan(HubJob j) {
    switch (j) {
    case HubJob::ScanRoms:
    case HubJob::FullScanRoms:
    case HubJob::ScanBios:
    case HubJob::FullScanBios:
    case HubJob::PurgeMissingFiles:
    case HubJob::ScanRommRoms:
        return true;
    default:
        return false;
    }
}

// What enqueue_hub_job does with a job that cannot start now: Add it to the
// queue, or Covered (the same work is running or already waiting), or
// Refused. `running*` describe the job holding the worker.
enum class QueueVerdict : int { Add, Covered, Refused };
inline QueueVerdict hub_queue_verdict(const std::deque<QueuedHubJob>& queue, bool running,
                                      HubJob running_job, const std::string& running_title,
                                      const std::string& running_filter, const QueuedHubJob& item) {
    if (!hub_job_is_queueable(item.job)) return QueueVerdict::Refused;
    // A folder removal takes every pending removal when it starts, so one
    // waiting is enough. A running one may already have taken its list, so it
    // never stands in for a new one. It waits beside the scans, not in their
    // one-waiting slot: a scan queued behind it still runs, and after it.
    if (item.job == HubJob::ApplyFolderRemoval) {
        for (const auto& q : queue)
            if (q.job == item.job) return QueueVerdict::Covered;
        return QueueVerdict::Add;
    }
    const bool is_scan = hub_job_is_scan(item.job);
    if (!is_scan && item.title_id.empty()) return QueueVerdict::Refused;
    if (running && running_job == item.job) {
        if (is_scan) {
            if (running_filter == item.platform_filter) return QueueVerdict::Covered;
        } else if (running_title == item.title_id) {
            return QueueVerdict::Covered;
        }
    }
    // At most one library scan/purge waiting — avoid spam-filling the queue.
    if (is_scan) {
        for (const auto& q : queue) {
            if (!hub_job_is_scan(q.job)) continue;
            if (q.job == item.job && q.platform_filter == item.platform_filter)
                return QueueVerdict::Covered;
            return QueueVerdict::Refused;
        }
    } else {
        for (const auto& q : queue) {
            if (q.job == item.job && q.title_id == item.title_id) return QueueVerdict::Covered;
        }
    }
    return QueueVerdict::Add;
}

struct TitleRow {
    std::string id;
    std::string name;
    std::string platform;
    std::string description; // catalog marketing blurb (detail panel)
    std::string kind;
    bool installed = false;
    // apps/<dir> has leftover install/build artifacts but no launch binary (partial install).
    bool install_dir_present = false;
    // apps/<dir>/preserved/ from keep-saves uninstall (not a broken install).
    bool has_preserved_state = false;
    std::string install_issue;   // human-readable reason when !installed && dir present
    std::string expected_binary; // catalog launch name looked for
    std::string installed_tag;
    // Release tag used for update compares (source_ref for build installs).
    std::string release_compare_tag;
    std::string latest_tag;
    bool update_available = false;
    bool has_rom = false;
    bool has_romm = false; // cached RomM identity match (may not be on disk yet)
    std::string romm_file_name; // remote dump name when has_romm
    bool needs_bios = false;
    bool has_bios = false;
    bool supports_openbios = false; // psxrecomp titles can generate MIT OpenBIOS
    // Local build used OpenBIOS only (no SCPH1001 backend). Selecting a retail
    // dump flips Play → "Reinstall w BIOS".
    bool built_with_openbios = false;
    std::string rom_path;
    std::string suggested_rom; // catalog basename hint when unmatched
    std::string bios_path;
    // Dropdown: dump paths + optional kOpenBiosChoice. Labels parallel ids.
    std::vector<std::string> bios_choice_ids;
    std::vector<std::string> bios_choice_labels;
    int preferred_bios_index = -1;
    // Multi-disc sets: one entry per catalog rom_identity.discs[] that resolved
    // to a file in the library. Empty for single-disc titles.
    std::vector<std::string> disc_choice_paths;
    std::vector<std::string> disc_choice_labels;
    int selected_disc_index = -1;
    std::string bios_choice; // selected id (path or kOpenBiosChoice)
    // Active HD texture pack id, or "" for native textures. Just the selection —
    // the pack list itself is scanned on demand (HubModel::texpack_*) because
    // counting a few hundred PNGs per pack has no business running on every
    // library refresh.
    std::string active_texture_pack;
    std::string install_root;
    std::string binary_path;
    // Where the game reads its mods/ tree when that is not beside binary_path:
    // Direct mode's title dir, where a game package's game.toml and mods live.
    std::string game_dir_override;
    // Where an n64lle tree's mods.toml lives when not in the game dir: a
    // title app's data dir (its payload is read-only).
    std::string mods_state_dir;
    std::string runtime; // "native" | "wine"
    std::string author;        // Catalog author, else the GitHub owner from release.github
    std::string github_url;    // source repo URL
    std::string author_notes;  // Optional message from the recomp/decomp author
    std::string boxart_path;   // local cover image when found
    bool can_wine_install = false;
    bool supports_local_build = false;
    bool can_prebuilt_install = false;
    // True when apps/<install>/src/*/build/ exists (cmake intermediates).
    bool has_cmake_build_data = false;
    // install.json method: "build" | "zip" | "core" | "" (unknown / not installed).
    std::string install_method;
    // Runs through an rcore core in the hub's window (core_titles.hpp): the
    // sidecar, and "<core id> <version>" for display. Empty otherwise.
    std::string core_manifest;
    std::string core_label;
    // Its title app, when Play runs one (core_titles.hpp).
    std::string core_app;
    bool has_rom_identity = false;
    bool romm_ready = false; // base_url + api_token configured
    bool busy = false;

    // Managed native saves (library saves_root or install saves/) — ids "saves/<file>".
    std::vector<std::string> save_ids;
    std::vector<std::string> save_labels;
    bool dual_memcard = false; // disc / memcard_glob titles → two dropdowns
    std::string preferred_save; // cart battery or memcard 1 id
    int preferred_save_index = -1;
    std::string preferred_save_card2; // memcard 2 id; "__blank__" = empty card
    int preferred_save_card2_index = -1; // -1 = Empty Card Slot

    // Catalog netplay (recomp-net). Populated when Title::supports_netplay().
    bool netplay_supported = false;
    std::string netplay_game_name;
    std::string netplay_game_version;
    std::string netplay_lobby_url; // resolved: title override || config || default
    int netplay_max_slots = 2;
    bool netplay_joinable = false;     // installed + supported
    bool netplay_version_ok = false;   // installed_tag matches catalog pin (advisory)
    // The version this machine's build sends as game_version: the installed
    // build's source ref, normalised; the catalog pin when not installed.
    std::string netplay_pin;
};

struct PlatformFolderEdit {
    char platform[64]{};
    char folders[256]{}; // comma-separated folder names under library_root
};

struct InstallRootEdit {
    char label[128]{};
    char path[1024]{};
};

// Library settings → Folders: one row per per-system game or BIOS folder
// (AppConfig::platform_rom_dirs / platform_bios_dirs). Each row has a stable
// id, so a folder picker's late answer lands on the row that asked, or on
// none when that row was removed meanwhile.
struct SystemFolderRow {
    int id = 0;
    std::string platform; // catalog platform slug, e.g. psx
    std::string path;     // as typed or picked; relative reads like library_root
    bool bios = false;    // a BIOS folder; else a game folder
};

struct SystemFoldersDraft {
    std::vector<SystemFolderRow> rows;
    int next_id = 1;
    // False until the user changes a row: a save then keeps config.json's
    // lists as they are. True with no rows means "edited to empty".
    bool edited = false;
};

// The rows for cfg's lists, each path as config.json holds it; not edited.
inline SystemFoldersDraft system_folders_from_config(const AppConfig& cfg) {
    SystemFoldersDraft d;
    auto text = [&](const fs::path& p) {
        const auto it = cfg.relative_paths.find(p.generic_string());
        return it != cfg.relative_paths.end() ? it->second : p.string();
    };
    for (const bool bios : {false, true}) {
        for (const auto& [plat, dirs] : bios ? cfg.platform_bios_dirs : cfg.platform_rom_dirs) {
            for (const auto& dir : dirs) d.rows.push_back({d.next_id++, plat, text(dir), bios});
        }
    }
    return d;
}

inline SystemFolderRow* find_system_folder_row(SystemFoldersDraft& d, int id) {
    for (auto& r : d.rows)
        if (r.id == id) return &r;
    return nullptr;
}

// A new empty row; returns its id.
inline int add_system_folder_row(SystemFoldersDraft& d, const std::string& platform, bool bios) {
    d.rows.push_back({d.next_id++, platform, std::string{}, bios});
    d.edited = true;
    return d.rows.back().id;
}

inline bool remove_system_folder_row(SystemFoldersDraft& d, int id) {
    for (auto it = d.rows.begin(); it != d.rows.end(); ++it) {
        if (it->id != id) continue;
        d.rows.erase(it);
        d.edited = true;
        return true;
    }
    return false;
}

// A typed or picked folder for row `id`; false (nothing changes) when the row
// is gone.
inline bool set_system_folder_path(SystemFoldersDraft& d, int id, const std::string& path) {
    SystemFolderRow* r = find_system_folder_row(d, id);
    if (!r) return false;
    if (r->path != path) {
        r->path = path;
        d.edited = true;
    }
    return true;
}

// One folder serves one platform (the index keeps one platform per file).
// Returns a message naming the first folder listed for two, else empty.
inline std::string system_folders_conflict(const SystemFoldersDraft& d, const fs::path& config_path) {
    for (size_t i = 0; i < d.rows.size(); ++i) {
        const auto& a = d.rows[i];
        if (a.platform.empty() || a.path.empty()) continue;
        for (size_t k = i + 1; k < d.rows.size(); ++k) {
            const auto& b = d.rows[k];
            if (b.bios != a.bios || b.platform.empty() || b.platform == a.platform) continue;
            const fs::path pa = resolve_config_path(config_path, a.path);
            const fs::path pb = resolve_config_path(config_path, b.path);
            if (pa.lexically_normal() == pb.lexically_normal() || same_install_root_path(pa, pb))
                return a.path + " is listed for both " + a.platform + " and " + b.platform;
        }
    }
    return {};
}

// The rows into `next` when edited; a row without a platform or a folder is
// skipped. Not edited: `next` keeps its lists.
inline void apply_system_folders(const SystemFoldersDraft& d, AppConfig& next,
                                 const fs::path& config_path) {
    if (!d.edited) return;
    next.platform_rom_dirs.clear();
    next.platform_bios_dirs.clear();
    for (const auto& r : d.rows) {
        if (r.platform.empty() || r.path.empty()) continue;
        auto& list = (r.bios ? next.platform_bios_dirs : next.platform_rom_dirs)[r.platform];
        const fs::path p = resolve_config_path(config_path, r.path);
        bool dup = false;
        for (const auto& q : list) dup = dup || q == p;
        if (!dup) list.push_back(p);
    }
}

struct SettingsDraft {
    char library_root[1024]{};
    char bios_root[1024]{};
    char saves_root[1024]{};
    char exclude_dirs[1024]{}; // comma-separated
    bool prefer_local_boxart = false;
    bool filter_unsupported_titles = false;
    bool check_updates_on_startup = true;
    bool auto_scan_after_catalog_update = true;
    bool check_updates_before_launch = true;
    char github_token[512]{}; // PAT for api.github.com (optional; env still wins)
    bool auto_clean_build_dirs = false;
    bool auto_gc_caches = true;
    int keep_toolchain_versions = 2;
    int keep_sdk_versions = 3;
    int keep_orphan_engine_pins = 1;
    int keep_release_zips_per_repo = 1;
    int idle_build_keep_days = 14;
    int ccache_max_gb = 5;
    int build_jobs = 0; // 0 = automatic
    float ui_scale = 0.f; // 0 = follow the display; applied live, Save persists
    std::vector<PlatformFolderEdit> platform_folders;
    std::vector<InstallRootEdit> install_roots;
    int default_install_root_index = 0;
    SystemFoldersDraft system_folders;
    bool dirty = false;
};

struct RommSettingsDraft {
    char base_url[1024]{};
    char api_token[1024]{}; // Client API token (rmm_…)
    bool sync_boxart = false; // RomM covers; off = Libretro thumbnails
    bool dirty = false;
};

struct PsxSettingsDraft {
    PsxPlatformSettings settings;
    bool dirty = false;
    // Hotkey rebind: index into PsxPlatformSettings::hotkeys, or -1.
    int capturing_hotkey = -1;
    // Controller-hotkey rebind: 0 = rewind, 1 = save-state menu, -1 = idle.
    // A chord is committed on RELEASE, so holding select+r3 records both
    // buttons rather than the first one that happened to land.
    int capturing_pad_hotkey = -1;
    unsigned pad_hotkey_mask = 0;   // buttons seen held during this capture
    // false = Display/Audio/Input system page; true = Gamepads slots page.
    bool gamepads_tab = false;
    // Configure modal: 0..kMaxPlayers-1, or -1 when closed.
    int configuring_player = -1;
    // Bind capture inside Configure (Esc cancels; Map All walks all 24).
    int capturing_bind = -1; // button index, or -1
    bool capture_is_pad = false;
    bool map_all_active = false;
    bool map_all_wait_release = false;
    int map_all_step = 0;
    bool rename_open = false;
    char rename_buf[64]{};
};

struct SnesSettingsDraft {
    SnesPlatformSettings settings;
    bool dirty = false;
    // Hotkey rebind: index into SnesPlatformSettings::hotkeys, or -1.
    int capturing_hotkey = -1;
    // Keyboard bind capture: seat + button, or -1 when idle.
    int capturing_player = -1;
    int capturing_bind = -1;
    // Per-seat controller page: the seat being configured, or -1 for the
    // seat list. Five seats' worth of keyboard and pad maps do not fit as
    // columns in one table, so each seat gets its own page.
    int configuring_player = -1;
    // Gamepads tab, same as the PlayStation page: the seats get the whole
    // window instead of sharing it with Display/Audio.
    bool gamepads_tab = false;
    // Rewind pad-gesture capture: true while holding the chord, with the SDL
    // buttons seen so far. snesrecomp has exactly one gesture, so this is a
    // flag rather than an index.
    // Which gesture is capturing: -1 none, 0 rewind, 1 save-state menu.
    int capturing_gesture = -1;
    unsigned rewind_gesture_mask = 0;
};

// Target buffer for an in-flight SDL folder dialog (callback may be off-thread).
enum class FolderPickTarget : int {
    None = 0,
    LibraryRoot,
    BiosRoot,
    SavesRoot,
    EmulationRoot, // Easy setup: parent of roms/bios/saves
    InstallRoot,   // Library Settings → add/edit game install location
    DataRoot,      // Advanced setup / Settings: Retro's own config+data folder
    SystemFolder,  // Library Settings → a per-system game or BIOS folder row
};

// First-run wizard path after the Easy / Advanced chooser.
enum class SetupPath : int {
    Chooser = 0,
    Easy = 1,
    Advanced = 2,
};

// Native file dialog for Library → Import / activity export (callback may be off-thread).
enum class FilePickKind : int {
    None = 0,
    ImportRom,
    ImportSave,
    ImportBios,
    ImportTexturePack,
    ExportActivityLog,
    // A title bundle (.zip: title.json, core, game package; hub_import.hpp).
    InstallTitle,
};

// Body page: platform cards → title grid for a platform → one title's page.
// Each is full-window; nothing is shown side by side with its parent.
enum class LibraryNav : int {
    Platforms = 0,
    Titles,
    Detail,
};

struct HubModel {
    Paths paths;
    fs::path exe_dir; // directory containing retro-hub (install / portable root)
    AppConfig cfg;
    Catalog catalog;
    LibraryIndex library;
    BiosIndex bios;
    RommRomIndex romm_roms;
    AppState app_state;

    std::vector<TitleRow> rows;
    int selected = 0;
    // Set when a library boxart is clicked (even if already selected) → detail scrolls to top.
    bool detail_scroll_top = false;
    LibraryNav library_nav = LibraryNav::Platforms;
    // When library_nav == Titles: empty = all platforms, else catalog platform slug.
    std::string library_platform;
    bool show_settings = false;
    bool show_romm_settings = false;
    bool show_psx_settings = false; // global PlayStation Configure page
    bool show_snes_settings = false; // global Super Nintendo Configure page
    bool show_core_settings = false; // an rcore platform's settings (n64lle Settings)
    bool show_setup = false; // first-time library/BIOS/RomM wizard
    SetupPath setup_path = SetupPath::Chooser;
    // Advanced wizard: 0 = Retro data folder, 1 = library roots (+ optional
    // RomM), 2 = platform folder mappings.
    int setup_step = 0;
    // Step 0: where Retro keeps config + data. Empty buffer = OS default.
    bool setup_use_custom_data_root = false;
    char setup_data_root[1024]{};
    // Easy setup: Emulation parent folder (…/roms, …/bios, …/saves derived from this).
    char setup_emulation_root[1024]{};
    // After Next on step 0: confirm creating missing roms/saves/bios roots.
    bool setup_confirm_create_roots = false;
    std::vector<std::string> setup_missing_roots; // absolute paths to create
    bool setup_create_platform_folders = true;
    bool pending_open_mods = false;    // title page Mods button -> page next frame
    // Mods is a full-window page, not a popup: it is a list you work down with
    // a detail column beside it, which a floating dialog had no room for.
    bool show_mods_page = false;
    bool show_netplay = false; // the Netplay page (hub_netplay.cpp)
    bool pending_open_library = false; // Drawer Add/Scan Files → open the page next frame
    // Add/Scan Files is a full-window page like the settings pages, not a
    // modal: it is a place you work in (pick platforms, import several files,
    // watch a scan), and a 420px dialog floating over a dimmed library was the
    // wrong shape for that.
    bool show_library_panel = false;
    // Library search box (hub_search.hpp): narrows Home's platform cards and
    // every title grid; empty shows everything. UI thread only.
    char library_search[128] = {};
    bool pending_open_menu = false;    // Legacy: opens the drawer next frame
    // Hamburger drawer (slides in from the left). `drawer_open` is the target,
    // `drawer_t` the animated position; focus flags hand the nav cursor over
    // and back so a controller lands on the first item and returns afterwards.
    bool drawer_open = false;
    float drawer_t = 0.f;
    bool drawer_focus_pending = false;
    bool hub_refocus_pending = false;
    // Put the focus ring on the first Home card the next time Home is drawn
    // (startup, Back, Escape/B, leaving a settings page). ImGui's own default
    // focus only applies while a window is appearing, and the cards arrive a
    // few frames later than the window does.
    bool home_focus_pending = true;
    // Same for the first title when a platform grid opens: the grid is a new
    // child window, and without a hand-off the first move scores from a
    // stale rectangle and jumps to the header.
    bool grid_focus_pending = false;
    // Same for the title page: the ring lands on its first action (Play /
    // Install) so a pad can act without hunting for the column.
    bool detail_focus_pending = false;
    // Same for the mods page: the ring lands on the first togglable row rather
    // than on the toolbar, so a pad opens the page already on a mod.
    bool mods_focus_pending = false;
    // After setup Finish: ask whether to scan the library now.
    bool show_setup_scan_prompt = false;
    // Activity log collapsed by default; expand from the bottom bar.
    // Activity console: hidden until the ` (grave/tilde) key summons it as a
    // translucent overlay over the top half of the window. `t` animates it.
    bool log_overlay_open = false;
    float log_overlay_t = 0.f;
    bool log_overlay_focus_pending = false;
    // When set, ScanRoms/FullScanRoms quietly syncs the catalog first.
    bool job_prefetch_catalog = false;
    // Library modal Advanced scope (empty = all catalog platforms).
    std::string scans_platform_filter;
    // Multi-platform scope for the auto-scan that follows a catalog update.
    // Only consulted when scans_platform_filter is empty.
    std::vector<std::string> scans_platform_list;
    SettingsDraft settings;
    RommSettingsDraft romm_settings;
    PsxSettingsDraft psx_settings;
    SnesSettingsDraft snes_settings;

    mutable std::mutex mu;
    std::string status; // last job/status line (also mirrored into log_lines)
    std::vector<LogLine> log_lines;
    std::string log; // plain joined text for clipboard / legacy callers
    std::atomic<bool> job_running{false};
    // Launch / CheckLaunchUpdate share a thread so Play works during Install.
    std::atomic<bool> launch_running{false};
    std::atomic<bool> request_exit{false}; // set after self-update schedules restart
    HubJob job = HubJob::None;
    std::string job_title_id;
    // Active scan/purge platform scope (mirrors QueuedHubJob::platform_filter).
    std::string job_platform_filter;
    bool job_force_boxart = false; // FetchBoxart: re-download even when cached
    bool job_fetch_romm_first = false;
    std::thread worker;
    std::thread launch_worker;
    // Steam shortcuts. Composing four images and rewriting shortcuts.vdf takes
    // about a second, so it runs off the UI thread the way a launch does.
    std::thread steam_worker;
    std::atomic<bool> steam_busy{false};
    // Read by the UI every frame, so it is refreshed on the main thread and
    // never touches the disk from the draw code. The worker only invalidates it.
    std::atomic<bool> steam_state_valid{false};
    bool steam_found = false;
    std::string steam_hint;
    // Title ids Retro has an entry for, not display names: two titles can
    // share a name, and a player may rename one in Steam.
    std::set<std::string> steam_shortcut_ids;
    // Install/Update/scan backlog while the main worker is busy (guarded by mu).
    std::deque<QueuedHubJob> job_queue;
    std::string launcher_version; // display: running binary version (RETCOMM_VERSION)

    // Shared cmake-clang-v1 toolchain update prompt (launch / Check Updates).
    std::atomic<bool> toolchain_prompt_pending{false};
    // Retro launcher self-update prompt (shown before toolchain on startup).
    std::atomic<bool> launcher_update_prompt_pending{false};
    std::string launcher_current_version;
    std::string launcher_latest_tag;
    bool launcher_update_available = false; // an update this install can take; guarded by mu
    // After launcher prompt: summary when CheckUpdates finds outdated titles.
    std::atomic<bool> game_updates_prompt_pending{false};
    int game_updates_prompt_count = 0; // guarded by mu
    std::vector<std::string> recent_ids_; // guarded by mu
    bool recent_loaded_ = false;
    // Held while the launcher self-update modal is up — released on Later, dropped on Update.
    bool deferred_followup_updates = false; // guarded by mu
    int deferred_game_updates_count = 0;    // guarded by mu
    bool deferred_toolchain_prompt = false; // guarded by mu
    // Background release-zip prefetch (separate from job_running so Update still works).
    std::atomic<bool> prefetch_running{false};
    std::atomic<bool> prefetch_cancel{false}; // SelfUpdate / exit: stop between titles
    std::atomic<bool> boxart_cancel{false};   // exit: cover fetch claims no new titles
    std::thread prefetch_worker;
    // Set by Install/Update/GenerateRebuild when skip_cache_gc; drained when the
    // main worker is idle and the queue is empty (out-of-process prune preferred).
    std::atomic<bool> pending_deferred_cache_gc{false};
    // After idle: CheckUpdates (catalog → launcher → toolchain → games).
    bool pending_startup_update_check = false;
    // Startup catalog auto-update brought new titles: bind/scan once idle, so
    // the boxart job that also fires on update is not fighting for the worker.
    bool pending_auto_scan_new_titles = false;
    // First run skips the startup catalog fetch — nothing may be written before
    // the wizard settles on a data folder. complete_setup() sets this so the
    // catalog downloads as soon as that folder exists.
    bool pending_initial_catalog = false;
    // Brief top-of-window notice (import / scan results). Main thread times display.
    std::string toast_message; // guarded by mu
    std::atomic<bool> toast_pending{false};
    // After Import ROM/BIOS: toast when the follow-up scan finishes.
    std::string pending_import_toast_name;
    std::string pending_import_toast_platform;
    std::string pending_import_toast_kind; // "rom" | "bios"
    // Play preflight: update available → confirm; else launch this id on main thread.
    std::atomic<bool> launch_update_prompt_pending{false};
    std::string launch_update_prompt_id; // guarded by mu
    std::string launch_update_from;
    std::string launch_update_to;
    std::string pending_launch_title_id; // guarded by mu; main thread starts Launch
    // Play for a title that runs through a core (core_titles.hpp): the launch
    // worker resolves it, the main thread runs it in this window. Guarded by mu.
    struct PlayRequest {
        std::string title_id, name;
        fs::path core_library, title_dir;
        std::string rom;
        fs::path package; // a title app payload's game package
    };
    std::optional<PlayRequest> pending_play;
    // Set by the Uninstall job when a core title's row went away: its
    // platform, for the main thread to leave that title's page. Guarded by mu.
    std::string core_title_removed_platform;
    std::string toolchain_current_version;
    std::string toolchain_latest_tag;
    std::string toolchain_status; // short UI line
    bool toolchain_update_available = false;

    // Apps/index entries left after a catalog title was removed (Refresh Catalog).
    std::atomic<bool> orphan_prompt_pending{false};
    std::vector<OrphanInstall> pending_orphans; // guarded by mu

    // Native folder picker (SDL_ShowOpenFolderDialog) — apply on main thread.
    std::mutex folder_pick_mu;
    FolderPickTarget folder_pick_target = FolderPickTarget::None;
    std::string folder_pick_path;
    bool folder_pick_busy = false;
    int folder_pick_install_index = -1; // InstallRoot row being browsed
    int folder_pick_system_row = 0;     // SystemFolder row id being browsed (0 = none)

    // ---- Retro data folder (portable / second-drive root) ----------------
    // Change requested from Settings or wizard Finish; applied by
    // HubJob::MigrateDataRoot, which relaunches on success.
    bool show_data_root_dialog = false;
    char data_root_input[1024]{};
    RootMigrationMode data_root_mode = RootMigrationMode::Move;
    RootMigrationPlan data_root_plan;      // recomputed when the input changes
    bool data_root_plan_dirty = true;
    std::string data_root_plan_path;       // input the plan was computed for
    // Set when the wizard's Finish should migrate before completing setup.
    // pending_data_root empty + pending_data_root_change true = back to default.
    fs::path pending_data_root;
    bool pending_data_root_change = false;

    // ---- uninstall everything (Library Settings > Advanced) ---------------
    // Computed once when the confirm modal opens so the dialog can name the
    // exact paths, and so the per-frame draw does not re-stat the filesystem.
    RetcommUninstallPlan uninstall_plan;
    char uninstall_confirm[32]{}; // must read UNINSTALL before the button arms
    void refresh_uninstall_plan();

    // ---- per-title HD texture packs (Texture Packs modal) ------------------
    // Scanned on demand rather than in refresh_rows: the scan walks every pack
    // directory, and the list is only ever visible while the modal is open.
    std::string texpack_title_id;                     // which title the list is for
    std::vector<retcomm::TexturePack> texpack_list;
    std::string texpack_status;                       // last import/remove result
    void refresh_texture_packs(const std::string& title_id);
    // Select a pack (empty = native textures) and persist it to state.json.
    void set_texture_pack(const std::string& title_id, const std::string& pack_id);
    void remove_texture_pack_now(const std::string& title_id, const std::string& pack_id);

    // Library modal → Import platform (empty = none selected; no "All").
    std::string library_import_platform;
    std::mutex file_pick_mu;
    FilePickKind file_pick_kind = FilePickKind::None;
    std::string file_pick_platform;
    std::string file_pick_title_id; // optional: ImportSave binds preferred for this title
    std::vector<std::string> file_pick_paths; // set by dialog callback
    bool file_pick_busy = false;
    // Filter / default path strings must outlive SDL file dialogs until the callback.
    std::string file_pick_filter_name;
    std::string file_pick_filter_pattern;
    std::string file_pick_default_location;

    // check_updates: query GitHub latest tags for installed titles.
    // force_github_tags: ignore the release-tag TTL (manual Check for Updates).
    // Adds the registered core titles (cfg.core_titles) to `catalog`. Call after
    // every catalog load; see retcomm/core_titles.hpp.
    void apply_core_titles();
    // Uninstall of a registered core title (config.json core_titles): the
    // registration goes; no file is touched. Worker thread (the Uninstall job).
    bool remove_core_title(const Title& t, std::string* message);
    void refresh_rows(bool check_updates, bool force_github_tags = false);
    // After the catalog gained titles: re-bind them from cached hashes (free),
    // then queue a scan of the affected platforms for anything still unmatched.
    // No-op when cfg.auto_scan_after_catalog_update is false. Returns true when
    // a scan was queued.
    bool auto_scan_for_new_titles(const char* reason);
    void append_log(const std::string& line);
    void append_log(const std::string& line, LogLevel level);
    void set_status(const std::string& s);
    // The disc or ROM Play boots for `t`: the library's boot disc, or the disc
    // chosen under the button for a multi-disc title.
    fs::path play_media(const Title& t) const;
    // A launch of `t` as Play starts it -- its media and the player's BIOS --
    // for a netplay match or query (docs/NETPLAY_HANDOFF.md). No save: the
    // game's own match sandbox holds the saves.
    LaunchOptions play_launch_options(const Title& t) const;
    // Queue a short-lived UI toast (shown on the main thread).
    void show_toast(const std::string& message);
    // Scan apps/ for installs not in the current catalog; store under pending_orphans.
    // Returns count found. Safe on UI or worker thread.
    size_t refresh_orphan_installs();
    // Download covers for catalog titles missing from the active cache (or all when force).
    // Safe to call from the hub worker thread.
    void fetch_boxart_for_catalog(bool force = false);
    // fetch_romm_first: Install/Build searches RomM + rescans before building when
    // the library has no verified ROM (set by the hub confirm modal).
    // Queueable jobs (Install/Update/library scan/…) enqueue when the main worker is busy.
    bool start_job(HubJob j, const std::string& title_id = {}, bool force_boxart = false,
                   bool fetch_romm_first = false);
    // Waiting queueable jobs (not including the one currently running).
    std::size_t queued_job_count() const;
    // title_id for install family; platform_filter for scan/purge (empty = all).
    bool is_job_queued(HubJob j, const std::string& title_id,
                       const std::string& platform_filter = {}) const;
    // True when any library scan/purge is already waiting in the backlog.
    bool has_queued_scan() const;
    // True if any queueable job for this title is waiting in the backlog.
    bool is_title_queued(const std::string& title_id) const;
    // Enqueue Update for every installed title with update_available; starts the
    // first when the worker is idle.
    int queue_all_updates();

    // "Install ready games": titles with a matched ROM file and no install,
    // and the ones left out with the reason. UI thread only.
    struct ReadyGame {
        std::string id, name, platform;
    };
    struct ReadyGames {
        std::vector<ReadyGame> games;
        std::vector<std::pair<std::string, std::string>> left_out; // name, reason
    };
    ReadyGames ready_games;
    std::vector<char> ready_selected; // parallel to ready_games.games
    int ready_root_index = 0;         // into effective_install_roots
    void refresh_ready_games();
    // Queues one Install per id into apps_dir as a new batch; returns its id
    // (0 when nothing was queued). Ids already queued or running are kept as
    // "not added" members.
    int queue_install_batch(const std::vector<std::string>& ids, const fs::path& apps_dir);
    // Removes the batch's waiting members from the queue; the running one ends normally.
    void cancel_install_batch(int batch_id);
    void dismiss_install_batch(int batch_id);
    std::vector<retcomm::hub::InstallBatch> install_batches_snapshot() const;
    // Records a member's outcome; logs the summary when its batch finishes.
    void finish_batch_member(int batch_id, const std::string& title_id,
                             retcomm::hub::BatchState state, const std::string& reason);

    // The titles last played, newest first (the overlay Home screen's "Recently
    // played"). Kept in <data dir>/recent.json; read on first use.
    std::vector<std::string> recent_titles(); // ids; loads the file once
    void note_recent_title(const std::string& id);
    // Pop the next queued job and start it (no-op if busy or empty).
    bool start_next_queued_job();
    // Per-system folders taken out between `before` and `after` (a Settings
    // save): remembered, then applied by an ApplyFolderRemoval job in the
    // same serialized queue as the scans.
    void queue_folder_removal(const AppConfig& before, const AppConfig& after);
    // Guarded by mu; ApplyFolderRemoval takes both lists when it starts.
    std::vector<PlatformFolderRef> pending_rom_folder_removals;
    std::vector<PlatformFolderRef> pending_bios_folder_removals;
    // When the worker is idle and the queue is empty, run deferred post-build
    // cache GC out-of-process (no-op if nothing pending / auto_gc off).
    void maybe_run_deferred_cache_gc();
    void join_worker();
    // Download pending game update zips into the release cache (non-blocking job slot).
    // empty ids → all rows with update_available. Safe to call from worker or UI thread.
    void start_prefetch_updates(const std::vector<std::string>& title_ids = {});
    // Ask the prefetch thread to stop between titles (does not join).
    void cancel_prefetch_updates();
    // After dismissing Retro update with Later: show deferred game/toolchain prompts.
    void release_deferred_followup_updates();
    // Accepting Retro self-update / restart: drop follow-up prompts so nothing else starts.
    void discard_followup_update_prompts();

    // Build & Install with no local ROM → quick scan / RomM download chooser.
    bool show_missing_rom_prompt = false;
    std::string missing_rom_prompt_id;
    // Multi-root Install / Move: choose apps/ location before ROM prompts / job.
    bool show_install_root_prompt = false;
    std::string install_root_prompt_id;
    int install_root_prompt_index = 0;
    // When true, confirm starts MoveInstall instead of Install.
    bool install_root_prompt_move = false;
    // Apps root where the title currently lives (empty if none); used to preselect
    // and label "(current)" in the location chooser.
    fs::path install_root_prompt_from_apps;
    // Apps root for the next Install/Update/Move job (empty → default / existing).
    fs::path job_apps_dir;
    // Install batch of the running job (0 = none). Under mu.
    int job_batch_id = 0;
    std::vector<retcomm::hub::InstallBatch> install_batches; // under mu
    int next_install_batch_id = 1;                           // under mu
    // Start Install: may open install-root chooser. Returns true if job started
    // (or ROM prompt shown); false if waiting on install-root modal.
    bool begin_install(const std::string& title_id);
    // Re-read Steam's install, profiles and shortcut list. Cheap (one small
    // binary file per profile); call it when a title page opens.
    void refresh_steam_state();
    // The name Retro gives this title in the Steam library.
    std::string steam_shortcut_name(const TitleRow& row) const;
    // The hidden identity Retro stamps on the entry, so updates and removals
    // find the right one however the player renames it.
    static std::string steam_shortcut_owner_id(const std::string& title_id) {
        return "retcomm:" + title_id;
    }
    // Compose the art and write (or delete) the shortcut, off the UI thread.
    bool begin_steam_shortcut(const std::string& title_id, bool remove);
    // Open install-root chooser to relocate an existing install / preserved tree.
    bool begin_move_install(const std::string& title_id);
    void confirm_install_root_and_continue();
    // If Install will local-build and no verified ROM is bound, purge stale
    // index rows and open the missing-ROM chooser (rescan / RomM). Returns true
    // when the caller must not start Install (prompt shown or hard failure).
    bool prepare_build_rom_or_prompt(const std::string& title_id);
    void add_install_root_row();
    // Set when Quick Scan is started from the missing-ROM prompt; after scan,
    // if still unbound, open_rom_folder_prompt_pending asks to open the folder.
    std::string pending_scan_missing_rom_id;
    std::atomic<bool> open_rom_folder_prompt_pending{false};
    std::string open_rom_folder_prompt_id;       // guarded by mu
    std::string open_rom_folder_prompt_platform; // catalog platform slug

    void open_settings();
    void open_setup();
    // Prefill empty library/bios/saves drafts from ~/Emulation/{roms,bios,saves}.
    void apply_suggested_library_roots(bool overwrite_nonempty = false);
    // Prefill Easy setup emulation parent (default ~/Emulation).
    void apply_suggested_emulation_root(bool overwrite_nonempty = false);
    // Derive library/bios/saves drafts from setup_emulation_root (+ /roms,/bios,/saves).
    void apply_roots_from_emulation_parent();
    // Seed settings.platform_folders from catalog + ES-DE defaults.
    void seed_setup_platform_folders();
    // Collect missing non-empty root paths into setup_missing_roots.
    void collect_missing_setup_roots();
    // Create paths in setup_missing_roots. Clears the list on success.
    bool create_missing_setup_roots(std::string* error = nullptr);
    // Create per-platform folders under configured roots (first CSV name).
    bool create_setup_platform_folders(std::string* error = nullptr);
    // Easy path: apply parent → create missing roots + platform folders → save → complete.
    bool finish_easy_setup(std::string* error = nullptr);
    // Continue / Skip: write install setup marker so the wizard does not reappear.
    bool complete_setup(std::string* error = nullptr);
    // Recompute data_root_plan for data_root_input when it changed. Cheap except
    // for the directory-size walk, so it only runs when the text actually moves.
    void refresh_data_root_plan();
    // Seed data_root_input / setup_use_custom_data_root from the live paths.
    void seed_data_root_input();
    // True when this install should persist its root beside the binary.
    // Directory the data-root marker is written to (portable: beside the stub).
    fs::path root_marker_dir() const;
    // The typed Retro folder: a relative one is the launcher folder's
    // (root_marker_dir), so ".\\RetComM-Data" means beside the launcher.
    fs::path data_root_input_path() const;
    bool prefers_portable_root_marker() const;
    bool save_settings(std::string* error = nullptr);
    void add_platform_folder_row();

    void open_romm_settings();
    // When refresh_boxart is false, persist only (setup wizard does not start a job).
    bool save_romm_settings(std::string* error = nullptr, bool refresh_boxart = true);

    void open_psx_settings();
    bool save_psx_settings(std::string* error = nullptr);
    void open_snes_settings();
    bool save_snes_settings(std::string* error = nullptr);
    // Manage Game Data: blacklist title from global platform Configure merge.
    bool set_title_exclude_platform_config(const std::string& title_id, bool exclude,
                                           std::string* error = nullptr);

    // Persist preferred managed save for a title (empty clears).
    // Cart: battery file. Disc: memcard 1.
    bool set_title_preferred_save(const std::string& title_id, const std::string& save_id,
                                  std::string* error = nullptr);
    // Disc memcard 2. Pass kBlankMemcardId / empty for a blank card2.mcd.
    bool set_title_preferred_save_card2(const std::string& title_id, const std::string& save_id,
                                        std::string* error = nullptr);

    // Persist BIOS choice: absolute dump path, or kOpenBiosChoice.
    bool set_title_preferred_bios(const std::string& title_id, const std::string& bios_choice,
                                  std::string* error = nullptr);
    // Pick which disc of a multi-disc set Play boots. Writes the install's
    // settings.toml [disc] (what the runtime reads) and remembers it in
    // state.json so the choice survives reinstalls that rewrite settings.toml.
    bool set_title_preferred_disc(const std::string& title_id, const std::string& disc_path,
                                  std::string* error = nullptr);

    // Mint a new empty managed save in the library (or install saves/), set preferred.
    // for_card2: assign to memcard 2 without changing card 1 preference.
    bool create_title_save(const std::string& title_id, std::string* error = nullptr,
                           bool for_card2 = false);
    // Delete a managed save file. Clears preferences that pointed at it.
    bool delete_title_save(const std::string& title_id, const std::string& save_id,
                           std::string* error = nullptr);
    // Rename a managed save file (new_label = filename, extension optional).
    bool rename_title_save(const std::string& title_id, const std::string& save_id,
                           const std::string& new_label, std::string* error = nullptr);

    // Apply a completed folder pick into settings drafts (call from UI thread).
    void apply_pending_folder_pick();
    // Copy Library → Import picks into library/bios/saves trees; may start a scan.
    void apply_pending_file_pick();
};

} // namespace retcomm::hub
