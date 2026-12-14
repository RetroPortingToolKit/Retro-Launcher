#pragma once

#include "retcomm/catalog.hpp"
#include "retcomm/romscan.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace retcomm {

namespace fs = std::filesystem;

// One indexed ROM/disc file under the user's library.
struct LibraryFile {
    std::string path;
    std::string platform;
    std::string ext;
    std::uint64_t size = 0;
    std::int64_t mtime_sec = 0;
    std::string crc32;
    std::string md5;
    std::string sha1;
    std::string sha256;
    std::string title_id;   // empty if unmatched
    std::string matched_by; // crc32 | md5 | sha1 | sha256 | …
    // kOriginConfigured or kOriginExplicit (romscan.hpp); empty for rows from
    // an older index or a download bind. Saved in the index file.
    std::string origin;
    // .chd only: the digests above are of track 1 as decoded; these are its
    // length (what sizes[] is compared with) and the disc's track count.
    std::uint64_t decoded_size = 0;
    int track_count = 0;
};

// What a scan learnt about a .chd: track 1 decoded and hashed (CHD identity
// contract, docs/CATALOG.md).
struct PsxChdFacts {
    int track_count = 0;
    std::uint64_t track1_bytes = 0;
    std::string crc32, md5, sha1, sha256;
};

PsxChdFacts psx_chd_facts(const LibraryFile& f);
PsxChdFacts psx_chd_facts(const RomFile& f);

// A psx title may take a CHD when it lists its track counts (track_counts, or
// every discs[] entry's). The CHD's own track count must then be one of them;
// verify_psx_chd checks that. False sets *why.
bool psx_chd_title_eligible(const Title& title, std::string* why = nullptr);

// The only way a .chd gets a title: platform psx, the rollout rule, one track,
// track 1's decoded length in sizes[], and a track 1 digest in rom_identity.
// Used by the scan match, the secondary attach, the rematch and (refusing) the
// direct bind. False sets *why to the rule that refused it.
bool verify_psx_chd(const PsxChdFacts& facts, const Title& title, std::string* why = nullptr);

bool is_chd_path(const fs::path& path);

// Preferred launch binding for a catalog title.
struct LibraryTitleBind {
    std::string title_id;
    std::string preferred_path;
    std::vector<std::string> paths;
};

struct LibraryIndex {
    int schema_version = 1;
    std::string library_root;
    std::vector<LibraryFile> files;
    std::vector<LibraryTitleBind> titles;

    // Fast lookup by absolute path string.
    std::unordered_map<std::string, size_t> by_path;

    void rebuild_path_map();
    const LibraryFile* find_path(const std::string& path) const;
    LibraryFile* find_path_mut(const std::string& path);

    // True when cached entry is still valid for this on-disk file.
    bool is_fresh(const LibraryFile& f, std::uint64_t size, std::int64_t mtime_sec) const;

    // Preferred ROM path for a title (empty if none).
    fs::path preferred_rom(const std::string& title_id) const;
    const LibraryTitleBind* find_title(const std::string& title_id) const;
};

LibraryIndex load_library_index(const fs::path& path);
bool save_library_index(const fs::path& path, const LibraryIndex& index);

// Merge a scan into the index: upsert seen files, drop vanished ones of the
// platform a completed walk covered (scan.coverage), refresh title bindings /
// preferred paths.
void merge_scan_into_index(LibraryIndex& index, const Catalog& catalog,
                           const ScanResult& scan, const fs::path& library_root);

// Drop index rows whose paths are gone from disk. Empty platform = all platforms.
// Rebuilds title bindings from remaining files.
struct PurgeMissingResult {
    std::size_t removed_files = 0;
    std::size_t removed_title_binds = 0;
    std::vector<std::string> removed_paths;
};
PurgeMissingResult purge_missing_library_files(LibraryIndex& index,
                                               const std::string& platform = {});

// A per-system folder taken out of the config. Drops the rows a configured
// scan found under a removed (platform, folder) that no remaining folder of
// the same platform contains (`remaining`: platform -> configured_rom_roots).
// Rows found by an explicit root stay. Every title that listed a dropped path
// loses it and picks its preferred path again; a title left with no path has
// no binding.
struct FolderRemovalResult {
    std::size_t removed_files = 0;
    std::size_t titles_rebound = 0;
    std::size_t removed_title_binds = 0;
    std::vector<std::string> removed_paths;
};
FolderRemovalResult drop_removed_folder_rows(
    LibraryIndex& index, const std::vector<PlatformFolderRef>& removed,
    const std::map<std::string, std::vector<fs::path>>& remaining);

// After RomM (or manual) download: hash dumps next to saved_path, enforce TOC,
// and upsert the title bind into the library index (does not write disk).
struct BindDownloadResult {
    bool ok = false;
    std::string message;
    fs::path preferred_path; // .cue when present
    std::string matched_by;
    fs::path matched_dump;
};

BindDownloadResult bind_downloaded_rom_to_index(LibraryIndex& index, const Title& title,
                                                const fs::path& saved_path,
                                                const fs::path& library_root = {});

// Extension preference for launch staging (lower = better).
int rom_path_rank(const std::string& ext);

// Same-stem sibling .cue, else a sheet whose FILE "…" basename matches the dump.
fs::path companion_cue_for_disc_dump(const fs::path& dump_path);

// Count TRACK lines in a .cue sheet (0 if unreadable / not a cue).
int count_cue_tracks(const fs::path& cue_path);

// After a digest hit: enforce rom_identity.track_counts / require_cue.
// Resolves companion .cue for .bin/.iso dumps. True when policy is empty or met.
bool rom_identity_toc_ok(const RomIdentity& id, const fs::path& matched_path);

// ROM path that boots the title. For a multi-disc set this is the disc whose
// digests match rom_identity.discs[index==1] — the disc `generate` must be given,
// since the recompiler is built against that disc's boot EXE. Falls back to
// preferred_rom for single-disc titles or when the boot disc is not indexed.
fs::path boot_disc_rom(const LibraryIndex& index, const Title& title);

// Re-bind catalog titles against digests already stored in the index. No disk
// I/O and no hashing — this only rescues titles the catalog gained since the
// last scan whose ROM was already hashed. Returns files newly bound.
std::size_t rematch_library_titles(LibraryIndex& index, const Catalog& catalog);

// Catalog titles that have a rom_identity but no binding in the index. Fills
// the distinct platforms (for a scoped rescan) and, optionally, the title ids.
std::size_t catalog_titles_without_rom(const LibraryIndex& index, const Catalog& catalog,
                                       std::vector<std::string>* platforms_out = nullptr,
                                       std::vector<std::string>* title_ids_out = nullptr);

std::int64_t file_mtime_sec(const fs::path& path);

} // namespace retcomm
