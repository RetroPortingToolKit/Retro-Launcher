// CHD (MAME compressed hunks of data) reader for CD images, over the vendored
// libchdr (third_party/libchdr). It reads what a scan needs to know about a
// disc without unpacking it to disk: the header's version and parent, the
// track list from the CD metadata, and the bytes of track 1 as the matching
// Redump "Track 01.bin" holds them, hashed in one pass.
//
// Every failure is a returned ChdError with a reason; nothing throws across
// this API, and a truncated or damaged file is a refusal, never a crash.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace retcomm {

namespace fs = std::filesystem;

enum class ChdError {
    None,
    OpenFailed,          // the file cannot be opened or read
    NotChd,              // no "MComprHD" tag
    Truncated,           // shorter than its header says, or a read ran past the end
    UnsupportedVersion,  // not CHD version 5
    HasParent,           // a parent CHD is referenced (delta image)
    OpenRejected,        // libchdr refused the file for another reason
    NoCdMetadata,        // no CD track metadata (hard-disk, DVD, GD-ROM ...)
    BadMetadata,         // CD metadata present but unparsable or inconsistent
    NotCdLayout,         // hunk or unit size is not whole 2,448-byte CD frames
    Track1NotMode2Raw,   // track 1 is not MODE2_RAW
    Track1StoredPregap,  // track 1 has a pregap stored in the file
    Track1VirtualPregap, // track 1 has a pregap that is not stored (added on read)
    DamagedBlock,        // a hunk failed to decompress or failed its CRC
};

// Stable lowercase name ("track1_virtual_pregap"), for logs and tests.
const char* chd_error_name(ChdError e);

enum class ChdPregap { None, Stored, Virtual };

struct ChdTrack {
    int number = 0;
    std::string type;     // MODE2_RAW, MODE1_RAW, AUDIO ...
    std::string subtype;  // NONE, RW, RW_RAW
    std::uint32_t frames = 0;  // as the metadata states, pregap included
    std::uint32_t pregap = 0;
    ChdPregap pregap_kind = ChdPregap::None;
    std::string pregap_type;  // PGTYPE as stored ("VAUDIO" = stored pregap)
    std::uint32_t postgap = 0;
    std::uint64_t first_frame = 0;  // frame index in the CHD's logical data
};

struct ChdInfo {
    std::uint32_t version = 0;
    bool has_parent = false;
    std::uint64_t file_size = 0;
    std::uint64_t logical_bytes = 0;
    std::uint32_t hunk_bytes = 0;
    std::uint32_t unit_bytes = 0;
    std::vector<ChdTrack> tracks;  // ordered by track number, 1..n
};

struct ChdResult {
    ChdError error = ChdError::None;
    std::string reason;  // one line naming what was wrong; empty when ok
    bool ok() const { return error == ChdError::None; }
};

// Header and CD track metadata only; decodes no sector. Fills `out` as far as
// the file allows (version and parent even for a refused file).
ChdResult read_chd_info(const fs::path& path, ChdInfo& out);

// The accepted subset for a PS1 disc (version 5, no parent, CD frames, track 1
// MODE2_RAW with no pregap of either kind), judged on `info` alone.
ChdResult check_psx_chd_track1(const ChdInfo& info);

// Bytes of track 1: frames x 2,352 (subcode dropped, padding frames excluded).
std::uint64_t chd_track1_bytes(const ChdInfo& info);

struct ChdTrack1Digests {
    std::uint64_t bytes = 0;  // decoded length hashed
    std::string crc32;        // lowercase hex, as file_crc32_hex
    std::string md5;
    std::string sha1;
    std::string sha256;
};

// read_chd_info + check_psx_chd_track1, then stream every frame of track 1 in
// order into the four digests. `info_out`, when given, receives the info.
ChdResult hash_chd_track1(const fs::path& path, ChdTrack1Digests& out,
                          ChdInfo* info_out = nullptr);

} // namespace retcomm
