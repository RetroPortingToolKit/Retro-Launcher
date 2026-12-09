#include "retcomm/chd_reader.hpp"
#include "retcomm/hash.hpp"

#include <libchdr/chd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <system_error>
#include <vector>

namespace retcomm {
namespace {

// A CD frame as CHD stores it: 2,352 bytes of sector, then 96 of subcode.
constexpr std::uint32_t kFrameBytes = 2448;
constexpr std::uint32_t kSectorBytes = 2352;
// chdman pads every track to a multiple of 4 frames (MAME CD_TRACK_PADDING).
constexpr std::uint32_t kTrackPadding = 4;
constexpr std::size_t kV5HeaderBytes = 124;

std::uint32_t be32(const unsigned char* p) {
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
           (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]);
}

std::uint64_t be64(const unsigned char* p) {
    return (std::uint64_t(be32(p)) << 32) | be32(p + 4);
}

ChdResult fail(ChdError e, std::string reason) { return ChdResult{e, std::move(reason)}; }

struct FileCloser {
    void operator()(std::FILE* f) const {
        if (f) std::fclose(f);
    }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

struct ChdCloser {
    void operator()(chd_file* c) const {
        if (c) chd_close(c);
    }
};
using ChdPtr = std::unique_ptr<chd_file, ChdCloser>;

FilePtr open_read(const fs::path& path) {
#if defined(_WIN32)
    return FilePtr(_wfopen(path.c_str(), L"rb"));
#else
    return FilePtr(std::fopen(path.c_str(), "rb"));
#endif
}

// "TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:1234 ..." -- CHT2 has eight
// fields, the older CHTR the first four (and no pregap).
bool parse_track(const char* text, bool v2, ChdTrack& t) {
    char type[32] = {}, sub[32] = {}, pgtype[32] = {}, pgsub[32] = {};
    int number = 0, frames = 0, pregap = 0, postgap = 0;
    if (v2) {
        if (std::sscanf(text,
                        "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PREGAP:%d PGTYPE:%31s "
                        "PGSUB:%31s POSTGAP:%d",
                        &number, type, sub, &frames, &pregap, pgtype, pgsub, &postgap) != 8)
            return false;
    } else {
        if (std::sscanf(text, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d", &number, type, sub,
                        &frames) != 4)
            return false;
    }
    if (number < 1 || frames < 1 || pregap < 0 || postgap < 0) return false;
    t.number = number;
    t.type = type;
    t.subtype = sub;
    t.frames = static_cast<std::uint32_t>(frames);
    t.pregap = static_cast<std::uint32_t>(pregap);
    t.pregap_type = pgtype;
    t.postgap = static_cast<std::uint32_t>(postgap);
    // MAME marks a pregap whose sectors are in the file with a leading 'V'
    // (PGTYPE:VAUDIO); any other pregap is synthesised by the reader.
    if (t.pregap == 0)
        t.pregap_kind = ChdPregap::None;
    else
        t.pregap_kind = (!t.pregap_type.empty() && t.pregap_type[0] == 'V') ? ChdPregap::Stored
                                                                             : ChdPregap::Virtual;
    return true;
}

// Header checks done on the raw bytes, then libchdr's open and the track list.
// On success `chd_out` holds the open file; `fp_out` must outlive it.
ChdResult open_chd(const fs::path& path, ChdInfo& info, FilePtr& fp_out, ChdPtr& chd_out) {
    info = ChdInfo{};
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) return fail(ChdError::OpenFailed, "cannot read the file size: " + ec.message());
    info.file_size = static_cast<std::uint64_t>(size);

    FilePtr fp = open_read(path);
    if (!fp) return fail(ChdError::OpenFailed, "cannot open the file for reading");

    unsigned char h[kV5HeaderBytes] = {};
    const std::size_t got = std::fread(h, 1, sizeof(h), fp.get());
    if (got < 16 || std::memcmp(h, "MComprHD", 8) != 0)
        return fail(ChdError::NotChd, "no CHD header (tag MComprHD missing)");
    info.version = be32(h + 12);
    if (info.version != 5) {
        // CHD v3 and v4 keep a flags word at 16; bit 0 is "has parent".
        if (got >= 20 && (info.version == 3 || info.version == 4))
            info.has_parent = (be32(h + 16) & 1u) != 0;
        return fail(ChdError::UnsupportedVersion,
                    "CHD version " + std::to_string(info.version) + ", only version 5 is read");
    }
    if (got < kV5HeaderBytes)
        return fail(ChdError::Truncated, "file ends inside the CHD header");
    info.logical_bytes = be64(h + 32);
    const std::uint64_t map_offset = be64(h + 40);
    const std::uint64_t meta_offset = be64(h + 48);
    info.hunk_bytes = be32(h + 56);
    info.unit_bytes = be32(h + 60);
    for (int i = 104; i < 124; ++i) {
        if (h[i] != 0) info.has_parent = true;
    }
    if (info.has_parent)
        return fail(ChdError::HasParent, "the CHD references a parent CHD");
    if (map_offset >= info.file_size || meta_offset >= info.file_size)
        return fail(ChdError::Truncated, "file is shorter than its header says (" +
                                             std::to_string(info.file_size) + " bytes)");

    std::rewind(fp.get());
    chd_file* raw = nullptr;
    const chd_error err = chd_open_file(fp.get(), CHD_OPEN_READ, nullptr, &raw);
    ChdPtr chd(raw);
    if (err != CHDERR_NONE) {
        if (err == CHDERR_REQUIRES_PARENT)
            return fail(ChdError::HasParent, "the CHD requires a parent CHD");
        if (err == CHDERR_UNSUPPORTED_VERSION)
            return fail(ChdError::UnsupportedVersion, "libchdr: unsupported CHD version");
        return fail(ChdError::OpenRejected, std::string("libchdr: ") + chd_error_string(err));
    }

    bool v2 = true;
    for (std::uint32_t index = 0;; ++index) {
        char text[256] = {};
        std::uint32_t len = 0, tag = 0;
        std::uint8_t flags = 0;
        chd_error me = chd_get_metadata(chd.get(), v2 ? CDROM_TRACK_METADATA2_TAG
                                                      : CDROM_TRACK_METADATA_TAG,
                                        index, text, sizeof(text) - 1, &len, &tag, &flags);
        if (me != CHDERR_NONE && index == 0 && v2) {
            v2 = false;
            me = chd_get_metadata(chd.get(), CDROM_TRACK_METADATA_TAG, index, text,
                                  sizeof(text) - 1, &len, &tag, &flags);
        }
        if (me == CHDERR_METADATA_NOT_FOUND) break;
        if (me != CHDERR_NONE)
            return fail(ChdError::BadMetadata,
                        std::string("CD track metadata unreadable: ") + chd_error_string(me));
        text[std::min<std::uint32_t>(len, sizeof(text) - 1)] = '\0';
        ChdTrack t;
        if (!parse_track(text, v2, t))
            return fail(ChdError::BadMetadata,
                        std::string("CD track metadata unparsable: \"") + text + "\"");
        info.tracks.push_back(std::move(t));
    }
    if (info.tracks.empty())
        return fail(ChdError::NoCdMetadata, "no CD track metadata (not a CD image)");

    std::sort(info.tracks.begin(), info.tracks.end(),
              [](const ChdTrack& a, const ChdTrack& b) { return a.number < b.number; });
    std::uint64_t frame = 0;
    for (std::size_t i = 0; i < info.tracks.size(); ++i) {
        ChdTrack& t = info.tracks[i];
        if (t.number != static_cast<int>(i) + 1)
            return fail(ChdError::BadMetadata, "CD track numbers are not 1.." +
                                                   std::to_string(info.tracks.size()));
        t.first_frame = frame;
        frame += (std::uint64_t(t.frames) + kTrackPadding - 1) / kTrackPadding * kTrackPadding;
    }
    if (info.unit_bytes == kFrameBytes && frame * kFrameBytes > info.logical_bytes)
        return fail(ChdError::BadMetadata, "CD tracks need " + std::to_string(frame) +
                                               " frames, more than the CHD holds");

    fp_out = std::move(fp);
    chd_out = std::move(chd);
    return {};
}

} // namespace

const char* chd_error_name(ChdError e) {
    switch (e) {
    case ChdError::None: return "none";
    case ChdError::OpenFailed: return "open_failed";
    case ChdError::NotChd: return "not_chd";
    case ChdError::Truncated: return "truncated";
    case ChdError::UnsupportedVersion: return "unsupported_version";
    case ChdError::HasParent: return "has_parent";
    case ChdError::OpenRejected: return "open_rejected";
    case ChdError::NoCdMetadata: return "no_cd_metadata";
    case ChdError::BadMetadata: return "bad_metadata";
    case ChdError::NotCdLayout: return "not_cd_layout";
    case ChdError::Track1NotMode2Raw: return "track1_not_mode2_raw";
    case ChdError::Track1StoredPregap: return "track1_stored_pregap";
    case ChdError::Track1VirtualPregap: return "track1_virtual_pregap";
    case ChdError::DamagedBlock: return "damaged_block";
    }
    return "unknown";
}

ChdResult read_chd_info(const fs::path& path, ChdInfo& out) {
    try {
        FilePtr fp;
        ChdPtr chd;
        return open_chd(path, out, fp, chd);
    } catch (const std::exception& e) {
        return fail(ChdError::OpenFailed, std::string("reading the CHD failed: ") + e.what());
    } catch (...) {
        return fail(ChdError::OpenFailed, "reading the CHD failed");
    }
}

ChdResult check_psx_chd_track1(const ChdInfo& info) {
    if (info.version != 5)
        return fail(ChdError::UnsupportedVersion,
                    "CHD version " + std::to_string(info.version) + ", only version 5 is read");
    if (info.has_parent) return fail(ChdError::HasParent, "the CHD references a parent CHD");
    if (info.tracks.empty())
        return fail(ChdError::NoCdMetadata, "no CD track metadata (not a CD image)");
    if (info.unit_bytes != kFrameBytes || info.hunk_bytes == 0 ||
        info.hunk_bytes % kFrameBytes != 0)
        return fail(ChdError::NotCdLayout, "hunks of " + std::to_string(info.hunk_bytes) +
                                               " bytes are not whole 2,448-byte CD frames");
    const ChdTrack& t1 = info.tracks.front();
    if (t1.type != "MODE2_RAW")
        return fail(ChdError::Track1NotMode2Raw, "track 1 is " + t1.type + ", not MODE2_RAW");
    if (t1.pregap_kind == ChdPregap::Stored)
        return fail(ChdError::Track1StoredPregap,
                    "track 1 has a stored pregap of " + std::to_string(t1.pregap) + " frames");
    if (t1.pregap_kind == ChdPregap::Virtual)
        return fail(ChdError::Track1VirtualPregap,
                    "track 1 has a pregap of " + std::to_string(t1.pregap) +
                        " frames that is not in the file");
    return {};
}

std::uint64_t chd_track1_bytes(const ChdInfo& info) {
    if (info.tracks.empty()) return 0;
    return std::uint64_t(info.tracks.front().frames) * kSectorBytes;
}

ChdResult hash_chd_track1(const fs::path& path, ChdTrack1Digests& out, ChdInfo* info_out) {
    out = ChdTrack1Digests{};
    try {
        ChdInfo info;
        FilePtr fp;
        ChdPtr chd;
        ChdResult r = open_chd(path, info, fp, chd);
        if (info_out) *info_out = info;
        if (!r.ok()) return r;
        r = check_psx_chd_track1(info);
        if (!r.ok()) return r;

        const ChdTrack& t1 = info.tracks.front();
        const std::uint32_t per_hunk = info.hunk_bytes / kFrameBytes;
        const std::uint64_t hunks = (info.logical_bytes + info.hunk_bytes - 1) / info.hunk_bytes;
        std::vector<unsigned char> hunk(info.hunk_bytes);
        std::uint64_t loaded = UINT64_MAX;
        MultiDigest digest;
        for (std::uint64_t f = t1.first_frame; f < t1.first_frame + t1.frames; ++f) {
            const std::uint64_t h = f / per_hunk;
            if (h >= hunks)
                return fail(ChdError::BadMetadata, "track 1 runs past the last hunk");
            if (h != loaded) {
                const chd_error e = chd_read(chd.get(), static_cast<std::uint32_t>(h), hunk.data());
                if (e == CHDERR_READ_ERROR)
                    return fail(ChdError::Truncated,
                                "hunk " + std::to_string(h) + " lies past the end of the file");
                if (e != CHDERR_NONE)
                    return fail(ChdError::DamagedBlock, "hunk " + std::to_string(h) +
                                                            " is damaged (" +
                                                            chd_error_string(e) + ")");
                loaded = h;
            }
            digest.update(hunk.data() + (f % per_hunk) * kFrameBytes, kSectorBytes);
        }
        out.bytes = std::uint64_t(t1.frames) * kSectorBytes;
        digest.finish(out.crc32, out.md5, out.sha1, out.sha256);
        return {};
    } catch (const std::exception& e) {
        return fail(ChdError::OpenFailed, std::string("reading the CHD failed: ") + e.what());
    } catch (...) {
        return fail(ChdError::OpenFailed, "reading the CHD failed");
    }
}

} // namespace retcomm
