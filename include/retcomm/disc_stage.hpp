#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace retcomm {

namespace fs = std::filesystem;

// A ROM or disc image lives in the player's emulation library and is never
// duplicated into an app install folder. psxrecomp's prepare_disc still needs
// the tracks while it extracts the boot EXE and builds a working cue, and its
// default answer is to copy the whole Redump set into
// apps/<title>/src/current/disc — 700 MB per PSX title, 40+ GB across a full
// catalog (issue #8). So the launcher seeds that work tree with links to the
// library set before generate runs: prepare_disc then finds every destination
// already resolving to its source and copies nothing. Where the host refuses
// links, the copy still happens and prune_copied_disc_media reclaims it after
// the build — the library stays the one source of truth either way.

// [prepare_disc] of a title's game.toml.
struct DiscWorkTreeSpec {
    fs::path dir;          // <src_root>/<out_dir>
    std::string cue_name;  // working cue prepare_disc writes into dir
    std::string bin_name;  // data track name prepare_disc expects in dir
    std::string boot_exe;  // extracted boot EXE (kept; it is not a disc image)
};

// Parse [prepare_disc] from <src_root>/<config_rel> ("game.toml" when empty).
// False when the file is unreadable or carries no [prepare_disc] section — i.e.
// the title is not a disc title and has no work tree to police.
bool read_disc_work_tree_spec(const fs::path& src_root, const std::string& config_rel,
                              DiscWorkTreeSpec* out);

// FILE "…" entries of a .cue, resolved against the sheet's own directory.
std::vector<fs::path> cue_track_files(const fs::path& cue_path);

struct DiscStageResult {
    bool ok = false;    // work tree now points at the library; nothing left to copy
    int linked = 0;
    std::string message;
};

// Link `library_cue`'s tracks into the work tree under the names prepare_disc
// expects. ok=false is never fatal: it just means the build falls back to the
// copy, which prune_copied_disc_media removes afterwards.
DiscStageResult stage_disc_tracks_from_library(const fs::path& src_root,
                                               const std::string& config_rel,
                                               const fs::path& library_cue);

struct DiscPruneResult {
    std::size_t removed = 0;
    std::uint64_t bytes_freed = 0;
    std::vector<std::string> messages;
};

// Remove disc images that a work tree owns outright — a regular file with one
// hard link, i.e. bytes that exist nowhere else but here. Symlinks and files
// that share their inode with the library cost nothing and are kept, as is the
// extracted boot EXE that lets the next generate skip prepare_disc entirely.
DiscPruneResult prune_copied_disc_media(const fs::path& src_root,
                                        const std::string& config_rel = {});

// True for the extensions the launcher refuses to duplicate into an install
// folder (disc images and cartridge dumps alike).
bool is_rom_or_disc_media_ext(const std::string& lower_ext);

// One build of an install folder at a time. The hub and the CLI can both build
// the same work tree; the second is refused while the first holds this lock.
// The OS drops the lock when the process ends, killed or not (Windows: a file
// opened with no sharing; elsewhere: flock on an open file).
class WorkTreeLock {
public:
    WorkTreeLock() = default;
    ~WorkTreeLock();
    WorkTreeLock(const WorkTreeLock&) = delete;
    WorkTreeLock& operator=(const WorkTreeLock&) = delete;

    // False when another build holds it (or the file cannot be opened); *error
    // says which.
    bool acquire(const fs::path& lock_path, std::string* error = nullptr);
    void release();
    bool held() const { return held_; }

private:
    bool held_ = false;
#if defined(_WIN32)
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

// A build from a .chd (psx): psxrecomp's generate writes a .bin and .cue into
// the work tree's disc folder and opens its targets for writing, through any
// link already there. So the attempt owns that folder outright, in recorded
// phases (record: <title_dir>/.retcomm-chd-attempt.json):
//   intent  - the record exists, nothing moved yet;
//   moved   - the old disc folder is now <disc>.retcomm-parked-<id>;
//   created - a new, empty disc folder holds the marker .retcomm-chd-attempt
//             with this attempt's id; generate runs into it.
// end() (and the destructor, on every failure path) removes the new folder only
// when its marker holds this id, moves the old folder back and deletes the
// record. Nothing that existed before the attempt is opened for writing.
// Callers hold the WorkTreeLock from before recover_chd_disc_attempt until end.
class ChdDiscAttempt {
public:
    ChdDiscAttempt() = default;
    ~ChdDiscAttempt();
    ChdDiscAttempt(const ChdDiscAttempt&) = delete;
    ChdDiscAttempt& operator=(const ChdDiscAttempt&) = delete;

    bool begin(const fs::path& title_dir, const fs::path& disc_dir, std::string* message);
    // True when the work tree is back as it was before begin. Safe to call twice.
    bool end(std::string* message);

    bool active() const { return active_; }
    const std::string& id() const { return id_; }
    const fs::path& parked_dir() const { return parked_; }

private:
    bool active_ = false;
    std::string id_;
    fs::path title_dir_;
    fs::path disc_dir_;
    fs::path parked_;
};

fs::path chd_attempt_record_path(const fs::path& title_dir);
inline constexpr const char* kChdAttemptMarker = ".retcomm-chd-attempt";

// Before any other change to the work tree, under the WorkTreeLock: finish a
// killed attempt from its record and markers alone.
//   no record          - nothing to do;
//   phase intent       - the record is deleted; the disc folder is left as it is
//                        (a parked folder whose disc folder is absent is moved
//                        back: the kill came between the move and the record);
//   phase moved/created - a disc folder holding the dead attempt's marker is
//                        removed, then the parked folder is moved back if the
//                        disc folder is absent. A disc folder with no marker or
//                        another marker was not made by that attempt: nothing is
//                        removed or overwritten, and this returns false with a
//                        message naming both folders.
// False also when the record cannot be read or a move fails; the build stops.
bool recover_chd_disc_attempt(const fs::path& title_dir, std::string* message);

} // namespace retcomm
