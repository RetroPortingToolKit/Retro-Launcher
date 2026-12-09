// Per-system game and BIOS folders (platform_rom_dirs / platform_bios_dirs):
// the config round trip, coverage-based pruning, row origin, removing a
// folder, the queue rule for the removal job, and the Settings editor's model
// (rows by stable id, edited versus not edited). Run as
// `retcomm-library-folders-test <scratch dir>`. Every ROM and BIOS here is a
// few bytes of text made by the test; their CRCs are the catalog's identity.

#include "hub/hub_model.hpp"
#include "retcomm/bios_index.hpp"
#include "retcomm/config.hpp"
#include "retcomm/hash.hpp"
#include "retcomm/library_index.hpp"
#include "retcomm/romscan.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using namespace retcomm;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

fs::path g_root;

fs::path fresh(const std::string& name) {
    const fs::path d = g_root / name;
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    return d;
}

void write_file(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << text;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string norm(const fs::path& p) {
    std::error_code ec;
    const fs::path c = fs::weakly_canonical(p, ec);
    return (ec ? p : c).string();
}

// A catalog: two SNES titles that share one dump (a hack and its base), a GBA
// title, and a PS1 title that needs a BIOS.
struct Fixture {
    Catalog cat;
    std::string snes_crc, gba_crc, bios_crc;
};

Fixture make_fixture(const fs::path& dir) {
    Fixture f;
    const fs::path s = dir / "_ids" / "smw.sfc";
    const fs::path g = dir / "_ids" / "game.gba";
    const fs::path b = dir / "_ids" / "scph.bin";
    write_file(s, "snes dump");
    write_file(g, "gba dump");
    write_file(b, "bios dump");
    f.snes_crc = file_crc32_hex(s);
    f.gba_crc = file_crc32_hex(g);
    f.bios_crc = file_crc32_hex(b);
    Title a;
    a.id = "smw";
    a.name = "Base";
    a.platform = "snes";
    a.rom_extensions = {".sfc"};
    a.rom_identity.crc32 = {f.snes_crc};
    Title c = a;
    c.id = "smw-coop";
    c.name = "Coop";
    Title gba;
    gba.id = "gba-game";
    gba.name = "GBA";
    gba.platform = "gba";
    gba.rom_extensions = {".gba"};
    gba.rom_identity.crc32 = {f.gba_crc};
    Title ps;
    ps.id = "ps-game";
    ps.name = "PS";
    ps.platform = "psx";
    ps.rom_extensions = {".cue", ".bin"};
    ps.bios_identity.crc32 = {f.bios_crc};
    f.cat.titles = {a, c, gba, ps};
    return f;
}

AppConfig base_config() {
    AppConfig cfg;
    cfg.platform_folders = default_platform_folders();
    cfg.exclude_dirs = default_exclude_dirs();
    return cfg;
}

void scan_into(LibraryIndex& idx, const Catalog& cat, const AppConfig& cfg,
               ScanResult* out = nullptr, std::vector<std::string> platforms = {}) {
    ScanOptions opts;
    opts.index = &idx;
    opts.platforms = std::move(platforms);
    ScanResult r = scan_rom_library(cat, cfg, opts);
    merge_scan_into_index(idx, cat, r, cfg.library_root);
    if (out) *out = std::move(r);
}

std::map<std::string, std::vector<fs::path>> remaining_rom_roots(
    const AppConfig& after, const std::vector<PlatformFolderRef>& removed) {
    std::map<std::string, std::vector<fs::path>> m;
    for (const auto& r : removed) m[r.platform] = configured_rom_roots(after, r.platform);
    return m;
}

// ------------------------------------------------------------------ config

void test_config_round_trip() {
    const fs::path dir = fresh("config");
    const fs::path cfg_path = dir / "config" / "config.json";
    const fs::path abs_dir = dir / "abs games";
    const std::string odd = " odd;name, with spaces ";
    {
        nlohmann::json j;
        j["platform_rom_dirs"] = {{"psx", {abs_dir.string(), "rel/psx", odd}},
                                  {"snes", "single/snes"}};
        j["platform_bios_dirs"] = {{"psx", {"bios/ps1"}}};
        write_file(cfg_path, j.dump(2));
    }
    AppConfig a = load_app_config(cfg_path);
    check(a.platform_rom_dirs.count("snes") && a.platform_rom_dirs.at("snes").size() == 1,
          "a single string is accepted as a one-folder list");
    check(a.platform_rom_dirs.count("psx") && a.platform_rom_dirs.at("psx").size() == 3,
          "three psx game folders load");
    if (a.platform_rom_dirs.count("psx") && a.platform_rom_dirs.at("psx").size() == 3) {
        check(a.platform_rom_dirs.at("psx")[0] == abs_dir, "an absolute folder stays as written");
        check(a.platform_rom_dirs.at("psx")[1] == (dir / "rel/psx").lexically_normal(),
              "a relative folder resolves from the same base as library_root");
    }
    check(a.has_rom_folders() && a.has_bios_folders(),
          "per-system folders alone count as folders to scan (setup done)");

    std::string err;
    check(save_app_config(cfg_path, a, &err), "save");
    const std::string first = read_file(cfg_path);
    const auto j = nlohmann::json::parse(first);
    check(j.at("platform_rom_dirs").at("psx").at(1) == "rel/psx",
          "a relative folder is written back relative");
    check(j.at("platform_rom_dirs").at("psx").at(2) == odd,
          "a folder with ';', a comma and edge spaces is written back unchanged");
    AppConfig b = load_app_config(cfg_path);
    check(b.platform_rom_dirs == a.platform_rom_dirs, "load, save, load: equal game lists");
    check(b.platform_bios_dirs == a.platform_bios_dirs, "load, save, load: equal BIOS lists");
    check(save_app_config(cfg_path, b, &err), "second save");
    check(read_file(cfg_path) == first, "a save with no edit changes nothing in the file");

    // Empty lists are not written.
    AppConfig none = base_config();
    check(save_app_config(cfg_path, none, &err), "save without folders");
    const auto jn = nlohmann::json::parse(read_file(cfg_path));
    check(!jn.contains("platform_rom_dirs") && !jn.contains("platform_bios_dirs"),
          "no per-system keys are written when no platform lists a folder");
    check(!none.has_rom_folders(), "no root and no folder: nothing to scan (setup pending)");
}

void test_config_portable_move() {
    const fs::path dir = fresh("portable");
    const fs::path launcher = dir / "Retro";
    write_file(launcher / "retcomm-root.json", "{\"root\": \".\"}");
    const fs::path cfg_path = launcher / "config" / "config.json";
    AppConfig a = base_config();
    a.platform_rom_dirs["psx"] = {launcher / "games" / "ps1"};
    a.platform_bios_dirs["psx"] = {launcher / "bios" / "ps1"};
    std::string err;
    check(save_app_config(cfg_path, a, &err), "portable save");
    const auto j = nlohmann::json::parse(read_file(cfg_path));
    check(j.at("platform_rom_dirs").at("psx").at(0) == "games/ps1",
          "a portable setup writes its folders relative to the launcher");
    const fs::path moved = dir / "Moved";
    fs::rename(launcher, moved);
    AppConfig b = load_app_config(moved / "config" / "config.json");
    check(b.platform_rom_dirs.count("psx") &&
              b.platform_rom_dirs.at("psx") ==
                  std::vector<fs::path>{(moved / "games" / "ps1").lexically_normal()},
          "after the tree is moved, the game folder follows it");
    check(b.platform_bios_dirs.count("psx") &&
              b.platform_bios_dirs.at("psx") ==
                  std::vector<fs::path>{(moved / "bios" / "ps1").lexically_normal()},
          "after the tree is moved, the BIOS folder follows it");
}

void test_config_one_folder_two_platforms() {
    const fs::path dir = fresh("twoplat");
    const fs::path cfg_path = dir / "config" / "config.json";
    const fs::path shared = dir / "shared";
    nlohmann::json j;
    j["platform_rom_dirs"] = {{"gba", {shared.string()}}, {"snes", {shared.string()}}};
    write_file(cfg_path, j.dump());
    AppConfig a = load_app_config(cfg_path);
    check(a.platform_rom_dirs.count("gba") == 1, "the first platform keeps the folder");
    check(a.platform_rom_dirs.count("snes") == 0, "the second listing is refused");
    check(a.load_warnings.size() == 1 &&
              a.load_warnings[0].find("listed for both") != std::string::npos,
          "the refusal is one message");
}

// ------------------------------------------------------------------ scanning

void test_parent_and_child_folder() {
    const fs::path dir = fresh("nested");
    Fixture fx = make_fixture(dir);
    const fs::path parent = dir / "games";
    const fs::path child = parent / "snes";
    write_file(child / "smw.sfc", "snes dump");
    AppConfig cfg = base_config();
    cfg.platform_rom_dirs["snes"] = {parent, child};
    LibraryIndex idx;
    ScanResult r;
    scan_into(idx, fx.cat, cfg, &r);
    int snes_walks = 0;
    for (const auto& c : r.coverage) snes_walks += c.platform == "snes" ? 1 : 0;
    check(snes_walks == 1, "a folder inside another of the same platform is walked once");
    check(r.files.size() == 1, "the shared file is found once");
    check(!idx.preferred_rom("smw").empty(), "a scan with no root finds the game");

    // Removing the child keeps the row: the parent still holds it.
    AppConfig after = cfg;
    after.platform_rom_dirs["snes"] = {parent};
    const auto removed = removed_platform_folders(cfg.platform_rom_dirs, after.platform_rom_dirs);
    check(removed.size() == 1, "one folder removed");
    const auto rr = drop_removed_folder_rows(idx, removed, remaining_rom_roots(after, removed));
    check(rr.removed_files == 0, "removing one of two overlapping folders keeps the row");
    check(!idx.preferred_rom("smw").empty(), "the title stays ready");
}

void test_platform_scoped_scan_keeps_other_platform() {
    const fs::path dir = fresh("scoped");
    Fixture fx = make_fixture(dir);
    const fs::path snes = dir / "snes";
    const fs::path gba = dir / "gba";
    write_file(snes / "smw.sfc", "snes dump");
    write_file(gba / "game.gba", "gba dump");
    AppConfig cfg = base_config();
    cfg.platform_rom_dirs["snes"] = {snes};
    cfg.platform_rom_dirs["gba"] = {gba};
    LibraryIndex idx;
    scan_into(idx, fx.cat, cfg);
    check(idx.files.size() == 2, "both platforms indexed");
    // A gba row whose file lies under the snes folder (as a scan of a parent
    // folder for gba would leave it). Path-only pruning dropped it.
    write_file(snes / "extra.gba", "gba dump");
    LibraryFile extra;
    extra.path = norm(snes / "extra.gba");
    extra.platform = "gba";
    extra.origin = kOriginConfigured;
    idx.files.push_back(extra);
    idx.rebuild_path_map();
    scan_into(idx, fx.cat, cfg, nullptr, {"snes"});
    check(idx.find_path(norm(gba / "game.gba")) != nullptr,
          "a scan limited to snes leaves the gba rows");
    check(idx.find_path(extra.path) != nullptr,
          "a gba row under the snes folder survives a snes walk");
}

void test_missing_folder_keeps_rows() {
    const fs::path dir = fresh("missing");
    Fixture fx = make_fixture(dir);
    const fs::path a = dir / "a";
    const fs::path m = dir / "m";
    write_file(m / "smw.sfc", "snes dump");
    fs::create_directories(a);
    AppConfig cfg = base_config();
    cfg.platform_rom_dirs["snes"] = {a, m};
    LibraryIndex idx;
    scan_into(idx, fx.cat, cfg);
    check(idx.find_path(norm(m / "smw.sfc")) != nullptr, "indexed before the folder goes");
    const std::string row = norm(m / "smw.sfc");
    fs::rename(m, dir / "unplugged");
    ScanResult r;
    scan_into(idx, fx.cat, cfg, &r);
    int lines = 0;
    for (const auto& e : r.errors) lines += e.find(m.string()) != std::string::npos ? 1 : 0;
    check(lines == 1, "a missing folder is one error line");
    check(idx.find_path(row) != nullptr, "a missing folder keeps its rows");

    // The hub's Scan BIOS prints the same kind of line (G6).
    AppConfig bcfg = base_config();
    bcfg.platform_bios_dirs["psx"] = {dir / "no-such-bios"};
    const auto br = scan_bios_library(fx.cat, bcfg);
    bool said = false;
    for (const auto& e : br.errors) said = said || e.find("no-such-bios") != std::string::npos;
    check(said, "a BIOS folder that does not exist is an error line");
}

void test_remove_last_folder_drops_row() {
    const fs::path dir = fresh("remove");
    Fixture fx = make_fixture(dir);
    const fs::path s = dir / "s";
    write_file(s / "smw.sfc", "snes dump");
    AppConfig cfg = base_config();
    cfg.platform_rom_dirs["snes"] = {s};
    LibraryIndex idx;
    scan_into(idx, fx.cat, cfg);
    check(!idx.preferred_rom("smw").empty(), "ready after the scan");
    AppConfig after = base_config();
    const auto removed = removed_platform_folders(cfg.platform_rom_dirs, after.platform_rom_dirs);
    const auto rr = drop_removed_folder_rows(idx, removed, remaining_rom_roots(after, removed));
    check(rr.removed_files == 1, "removing the last folder that holds a file drops its row");
    check(idx.preferred_rom("smw").empty(), "the title is no longer ready");
}

void test_explicit_row_survives_removal() {
    const fs::path dir = fresh("explicit");
    Fixture fx = make_fixture(dir);
    const fs::path s = dir / "lib" / "snes"; // basename maps to the snes platform
    write_file(s / "smw.sfc", "snes dump");
    AppConfig cfg = base_config();
    cfg.platform_rom_dirs["snes"] = {s};
    LibraryIndex idx;
    scan_into(idx, fx.cat, cfg);
    {
        ScanOptions opts;
        opts.index = &idx;
        ScanResult r = scan_rom_roots(fx.cat, cfg, {s}, opts);
        merge_scan_into_index(idx, fx.cat, r, {});
    }
    const fs::path index_path = dir / "library_index.json";
    check(save_library_index(index_path, idx), "index saved");
    LibraryIndex loaded = load_library_index(index_path);
    const LibraryFile* f = loaded.find_path(norm(s / "smw.sfc"));
    check(f && f->origin == kOriginExplicit, "origin survives save and load");
    AppConfig after = base_config();
    const auto removed = removed_platform_folders(cfg.platform_rom_dirs, after.platform_rom_dirs);
    drop_removed_folder_rows(loaded, removed, remaining_rom_roots(after, removed));
    check(loaded.find_path(norm(s / "smw.sfc")) != nullptr,
          "a row found by --rom-dir inside a removed folder stays");
}

void test_shared_dump_two_titles() {
    // One copy only: its folder removed, neither title lists it.
    {
        const fs::path dir = fresh("shared1");
        Fixture fx = make_fixture(dir);
        const fs::path s = dir / "s";
        write_file(s / "smw.sfc", "snes dump");
        AppConfig cfg = base_config();
        cfg.platform_rom_dirs["snes"] = {s};
        LibraryIndex idx;
        scan_into(idx, fx.cat, cfg);
        check(!idx.preferred_rom("smw").empty() && !idx.preferred_rom("smw-coop").empty(),
              "one dump binds both titles");
        AppConfig after = base_config();
        const auto removed =
            removed_platform_folders(cfg.platform_rom_dirs, after.platform_rom_dirs);
        drop_removed_folder_rows(idx, removed, remaining_rom_roots(after, removed));
        const std::string gone = norm(s / "smw.sfc");
        bool listed = false;
        for (const auto& b : idx.titles)
            for (const auto& p : b.paths) listed = listed || p == gone;
        check(!listed, "neither title lists the dropped path");
        check(idx.preferred_rom("smw").empty() && idx.preferred_rom("smw-coop").empty(),
              "neither title is ready");
    }
    // A second copy elsewhere: both titles move to it.
    {
        const fs::path dir = fresh("shared2");
        Fixture fx = make_fixture(dir);
        const fs::path s = dir / "s";
        const fs::path t = dir / "t";
        write_file(s / "smw.sfc", "snes dump");
        write_file(t / "smw.sfc", "snes dump");
        AppConfig cfg = base_config();
        cfg.platform_rom_dirs["snes"] = {t};
        LibraryIndex idx;
        scan_into(idx, fx.cat, cfg); // hashes the copy in t
        cfg.platform_rom_dirs["snes"] = {s, t};
        scan_into(idx, fx.cat, cfg); // s hashed, t from the index
        const auto* a = idx.find_title("smw");
        const auto* c = idx.find_title("smw-coop");
        check(a && c && a->paths.size() == 2 && c->paths.size() == 2,
              "both titles list both copies");
        AppConfig after = base_config();
        after.platform_rom_dirs["snes"] = {t};
        const auto removed =
            removed_platform_folders(cfg.platform_rom_dirs, after.platform_rom_dirs);
        const auto rr = drop_removed_folder_rows(idx, removed, remaining_rom_roots(after, removed));
        check(rr.removed_files == 1 && rr.titles_rebound == 2, "both titles re-bound");
        const std::string keep = norm(t / "smw.sfc");
        a = idx.find_title("smw");
        c = idx.find_title("smw-coop");
        check(a && a->preferred_path == keep && a->paths.size() == 1,
              "the base title points to the second copy");
        check(c && c->preferred_path == keep && c->paths.size() == 1,
              "the second title points to the second copy");
        check(idx.preferred_rom("smw-coop") == fs::path(keep), "and is ready from it");
    }
}

void test_bios_folder() {
    const fs::path dir = fresh("bios");
    Fixture fx = make_fixture(dir);
    const fs::path b = dir / "bios-ps1";
    write_file(b / "scph1001.bin", "bios dump");
    AppConfig cfg = base_config();
    cfg.platform_bios_dirs["psx"] = {b};
    BiosIndex idx;
    BiosScanOptions opts;
    opts.index = &idx;
    auto r = scan_bios_library(fx.cat, cfg, opts);
    merge_bios_scan_into_index(idx, fx.cat, r, cfg.bios_root);
    check(!idx.preferred_bios("ps-game").empty(), "a per-system BIOS folder binds the BIOS");
    check(!idx.files.empty() && idx.files[0].origin == kOriginConfigured,
          "a configured BIOS row says so");

    // An explicit BIOS scan walks only its roots (B8).
    const fs::path other = dir / "other";
    fs::create_directories(other);
    auto er = scan_bios_roots(fx.cat, cfg, {other});
    check(er.files.empty(), "--bios-dir does not also walk the configured folders");

    AppConfig after = base_config();
    const auto removed = removed_platform_folders(cfg.platform_bios_dirs, after.platform_bios_dirs);
    std::map<std::string, std::vector<fs::path>> remaining;
    for (const auto& rm : removed) remaining[rm.platform] = configured_bios_roots(after, rm.platform);
    const auto gone = drop_removed_bios_folder_rows(idx, fx.cat, removed, remaining);
    check(gone.size() == 1, "removing the BIOS folder drops its row");
    check(idx.preferred_bios("ps-game").empty(), "the title has no BIOS bound");
}

// ------------------------------------------------------------------ the queue

void test_removal_queued_behind_scan() {
    using namespace retcomm::hub;
    std::deque<QueuedHubJob> queue;
    QueuedHubJob removal;
    removal.job = HubJob::ApplyFolderRemoval;
    QueuedHubJob scan;
    scan.job = HubJob::ScanRoms;

    // A scan holds the worker: the removal waits behind it.
    check(hub_queue_verdict(queue, true, HubJob::ScanRoms, {}, {}, removal) == QueueVerdict::Add,
          "a removal queued while a scan runs is added");
    queue.push_back(removal);
    check(hub_queue_verdict(queue, true, HubJob::ScanRoms, {}, {}, removal) ==
              QueueVerdict::Covered,
          "one waiting removal covers the next");
    check(hub_queue_verdict(queue, true, HubJob::ApplyFolderRemoval, {}, {}, scan) ==
              QueueVerdict::Add,
          "a scan still queues behind a waiting removal");
    queue.push_back(scan);
    check(queue.front().job == HubJob::ApplyFolderRemoval,
          "the removal runs first after the running scan");
    // A running removal never covers a new one (it may have taken its list).
    std::deque<QueuedHubJob> empty;
    check(hub_queue_verdict(empty, true, HubJob::ApplyFolderRemoval, {}, {}, removal) ==
              QueueVerdict::Add,
          "a removal queued while another removal runs is added");
    // The scan rule is unchanged: one scan waiting.
    std::deque<QueuedHubJob> scans{scan};
    QueuedHubJob full;
    full.job = HubJob::FullScanRoms;
    check(hub_queue_verdict(scans, true, HubJob::Install, "x", {}, full) == QueueVerdict::Refused,
          "a second different scan is still refused");
}

// ------------------------------------------------------------------ the editor

void test_editor_rows() {
    using namespace retcomm::hub;
    const fs::path dir = fresh("editor");
    const fs::path cfg_path = dir / "config" / "config.json";
    AppConfig cfg = base_config();
    cfg.platform_rom_dirs["psx"] = {dir / "a"};
    cfg.platform_bios_dirs["psx"] = {dir / "bios"};

    SystemFoldersDraft draft = system_folders_from_config(cfg);
    check(draft.rows.size() == 2 && !draft.edited, "rows from config, not edited");

    // Not edited: a save keeps config.json's lists.
    AppConfig next = cfg;
    next.platform_rom_dirs.clear();
    apply_system_folders(draft, next, cfg_path);
    check(next.platform_rom_dirs.empty(), "not edited leaves the target untouched");

    // A picker answer that arrives after its row was removed changes nothing.
    const int id = add_system_folder_row(draft, "psx", false);
    check(remove_system_folder_row(draft, id), "row removed");
    const auto before = draft.rows.size();
    check(!set_system_folder_path(draft, id, (dir / "late").string()),
          "a late picker result for a removed row is dropped");
    check(draft.rows.size() == before, "and no row appears or changes");
    for (const auto& r : draft.rows)
        check(r.path != (dir / "late").string(), "no row got the late path");

    // Two rows for one platform.
    const int b = add_system_folder_row(draft, "psx", false);
    check(set_system_folder_path(draft, b, (dir / "b").string()), "path set by id");
    AppConfig two = cfg;
    apply_system_folders(draft, two, cfg_path);
    check(two.platform_rom_dirs.count("psx") && two.platform_rom_dirs.at("psx").size() == 2,
          "two rows for one platform make a two-folder list");

    // Edited to empty is not the same as not edited.
    for (const auto& r : std::vector<SystemFolderRow>(draft.rows)) remove_system_folder_row(draft, r.id);
    AppConfig emptied = cfg;
    apply_system_folders(draft, emptied, cfg_path);
    check(draft.edited && emptied.platform_rom_dirs.empty() && emptied.platform_bios_dirs.empty(),
          "edited to empty clears the lists");

    // One folder for two platforms is refused at save.
    SystemFoldersDraft clash;
    const int c1 = add_system_folder_row(clash, "psx", false);
    const int c2 = add_system_folder_row(clash, "snes", false);
    set_system_folder_path(clash, c1, (dir / "same").string());
    set_system_folder_path(clash, c2, (dir / "same").string());
    check(!system_folders_conflict(clash, cfg_path).empty(),
          "one folder for two platforms is refused");
}

// The editor's flow with a folder standing in for E:\PS1: add it, scan, the
// titles are ready; remove it, they are not.
void test_editor_add_scan_remove() {
    using namespace retcomm::hub;
    const fs::path dir = fresh("editor-flow");
    Fixture fx = make_fixture(dir);
    const fs::path drive = dir / "E" / "SNES";
    write_file(drive / "smw.sfc", "snes dump");
    const fs::path cfg_path = dir / "config" / "config.json";

    AppConfig cfg = base_config();
    SystemFoldersDraft draft = system_folders_from_config(cfg);
    const int id = add_system_folder_row(draft, "snes", false);
    set_system_folder_path(draft, id, drive.string());
    AppConfig saved = cfg;
    apply_system_folders(draft, saved, cfg_path);
    std::string err;
    check(save_app_config(cfg_path, saved, &err), "settings saved");
    saved = load_app_config(cfg_path);

    LibraryIndex idx;
    scan_into(idx, fx.cat, saved);
    check(!idx.preferred_rom("smw").empty() && !idx.preferred_rom("smw-coop").empty(),
          "after adding the folder and a scan, the titles are ready");

    SystemFoldersDraft again = system_folders_from_config(saved);
    check(again.rows.size() == 1, "the saved folder is one row");
    remove_system_folder_row(again, again.rows.front().id);
    AppConfig after = saved;
    apply_system_folders(again, after, cfg_path);
    const auto removed = removed_platform_folders(saved.platform_rom_dirs, after.platform_rom_dirs);
    check(removed.size() == 1, "the save removes one folder");
    drop_removed_folder_rows(idx, removed, remaining_rom_roots(after, removed));
    check(idx.preferred_rom("smw").empty() && idx.preferred_rom("smw-coop").empty(),
          "after removing it, the titles are no longer ready");
}

} // namespace

int main(int argc, char** argv) {
    g_root = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "library_folders_test";
    std::error_code ec;
    fs::remove_all(g_root, ec);
    fs::create_directories(g_root);
    g_root = fs::weakly_canonical(g_root);

    test_config_round_trip();
    test_config_portable_move();
    test_config_one_folder_two_platforms();
    test_parent_and_child_folder();
    test_platform_scoped_scan_keeps_other_platform();
    test_missing_folder_keeps_rows();
    test_remove_last_folder_drops_row();
    test_explicit_row_survives_removal();
    test_shared_dump_two_titles();
    test_bios_folder();
    test_removal_queued_behind_scan();
    test_editor_rows();
    test_editor_add_scan_remove();

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("library_folders: all passed\n");
    return 0;
}
