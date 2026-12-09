#pragma once

#include "retcomm/catalog.hpp"
#include "retcomm/config.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace retcomm {

namespace fs = std::filesystem;

struct LibraryIndex; // defined in library_index.hpp

struct RomFile {
    fs::path path;
    std::string platform;  // catalog platform that owned this scan root
    std::string ext;       // lowercase including dot
    std::string crc32;     // lowercase hex, may be empty if skipped
    std::string md5;       // computed only when a title needs md5
    std::string sha1;      // computed only when a title needs sha1
    std::string sha256;    // computed only when a title needs sha256
    std::uint64_t size = 0;
    std::int64_t mtime_sec = 0;
    bool from_cache = false;
    // How the scan reached the file: kOriginConfigured (library_root or a
    // per-system folder) or kOriginExplicit (a root given on the command line).
    std::string origin;
    // .chd only: digests above are of track 1 as decoded (verify_psx_chd).
    std::uint64_t decoded_size = 0;
    int track_count = 0;
};

inline constexpr const char* kOriginConfigured = "configured";
inline constexpr const char* kOriginExplicit = "explicit";

// One folder a scan walked for one platform ("*" = every platform, the flat
// BIOS walk). Index rows are pruned only under a walk that completed.
struct ScanCoverage {
    fs::path root;
    std::string platform;
    bool completed = false;
};

// True when `path` (an index row's normalized path) of `platform` lies under a
// completed walk in `coverage`.
bool covered_by_scan(const std::string& path, const std::string& platform,
                     const std::vector<ScanCoverage>& coverage);

struct TitleMatch {
    const Title* title = nullptr;
    fs::path rom_path;          // preferred path for launch
    std::string matched_by;     // "crc32" | "md5" | "sha1" | "sha256"
    std::vector<fs::path> all_paths;
};

struct ScanResult {
    std::vector<RomFile> files;
    std::vector<TitleMatch> matches;
    std::vector<std::string> errors;
    std::vector<fs::path> scanned_roots;
    std::vector<ScanCoverage> coverage;
    size_t hashed_files = 0;
    size_t skipped_hash = 0;
    size_t cache_hits = 0;
};

struct ScanProgress {
    std::string phase;     // "walk" | "hash" | "match" | "cache"
    std::string platform;
    fs::path path;
    size_t current = 0;
    size_t total = 0;
};

using ScanProgressFn = std::function<void(const ScanProgress&)>;

struct ScanOptions {
    bool compute_sha1_when_needed = true;
    bool compute_sha256_when_needed = true;
    bool compute_md5_when_needed = true;
    bool compute_crc_when_needed = true;
    // Ignore library-index cache and recompute digests for every candidate.
    bool full_rescan = false;
    // If set, only these platforms are scanned (catalog slugs). Empty = all in catalog.
    std::vector<std::string> platforms;
    ScanProgressFn on_progress;
    // Optional persistent index for incremental hashing (ignored when full_rescan).
    const LibraryIndex* index = nullptr;
};

// Platform-scoped scan of the configured folders: library_root (RomM layout)
// and each platform's own folders (platform_rom_dirs). A listed folder that is
// missing or unreadable is an error line; nothing under it is pruned.
ScanResult scan_rom_library(const Catalog& catalog, const AppConfig& config,
                            const ScanOptions& opts = {});

// Explicit roots only (platform_rom_dirs are not walked): each path is treated
// as a platform folder when its basename maps back to a catalog platform via
// config.platform_folders, or as a library root. Used for `--rom-dir snes`.
ScanResult scan_rom_roots(const Catalog& catalog, const AppConfig& config,
                          const std::vector<fs::path>& roots,
                          const ScanOptions& opts = {});

} // namespace retcomm
