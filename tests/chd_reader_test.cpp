// chd_reader: the CHD reader against generated fixtures
// (tests/fixtures/chd, made by make_chd_fixtures.py from fixed seeds; no game
// data). For each good CHD the track count, track 1's frames and all four
// track 1 digests equal the values the script took from the source .bin; each
// refusal fixture gives its own named error and no crash.
//
// The binary also reads a zip through retcomm::zip, so the launcher's miniz and
// libchdr's are linked into one program: a duplicate mz_* symbol fails the link.
//
//   retcomm-chd-reader-test <fixture dir>
//   retcomm-chd-reader-test --probe <file.chd>...   (prints, asserts nothing)

#include "retcomm/chd_reader.hpp"
#include "retcomm/zip_extract.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>

using namespace retcomm;
using nlohmann::json;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    if (ok) return;
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
}

int probe(int argc, char** argv) {
    for (int i = 2; i < argc; ++i) {
        const fs::path path = fs::u8path(argv[i]);
        ChdTrack1Digests d;
        ChdInfo info;
        const auto t0 = std::chrono::steady_clock::now();
        const ChdResult r = hash_chd_track1(path, d, &info);
        const double secs =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("%s\n  version=%u parent=%d tracks=%zu hunk_bytes=%u\n", argv[i],
                    info.version, info.has_parent ? 1 : 0, info.tracks.size(), info.hunk_bytes);
        for (const ChdTrack& t : info.tracks)
            std::printf("  track %d %s frames=%u pregap=%u pgtype=%s first_frame=%llu\n",
                        t.number, t.type.c_str(), t.frames, t.pregap, t.pregap_type.c_str(),
                        static_cast<unsigned long long>(t.first_frame));
        if (!r.ok()) {
            std::printf("  refused: %s: %s\n", chd_error_name(r.error), r.reason.c_str());
            continue;
        }
        std::printf("  track1 bytes=%llu crc32=%s md5=%s\n  sha1=%s\n  sha256=%s\n"
                    "  seconds=%.2f\n",
                    static_cast<unsigned long long>(d.bytes), d.crc32.c_str(), d.md5.c_str(),
                    d.sha1.c_str(), d.sha256.c_str(), secs);
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--probe") return probe(argc, argv);
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <fixture dir>\n", argv[0]);
        return 2;
    }
    const fs::path dir = fs::u8path(argv[1]);
    json expected;
    {
        std::ifstream in(dir / "expected.json");
        if (!in) {
            std::fprintf(stderr, "cannot read %s\n", (dir / "expected.json").string().c_str());
            return 2;
        }
        in >> expected;
    }

    for (const auto& [name, want] : expected.at("good").items()) {
        ChdTrack1Digests d;
        ChdInfo info;
        const ChdResult r = hash_chd_track1(dir / name, d, &info);
        check(r.ok(), name + ": refused: " + chd_error_name(r.error) + " " + r.reason);
        if (!r.ok()) continue;
        check(info.version == 5, name + ": version");
        check(!info.has_parent, name + ": parent");
        check(info.tracks.size() == want.at("tracks").get<std::size_t>(), name + ": track count");
        check(info.tracks.front().frames == want.at("track1_frames").get<std::uint32_t>(),
              name + ": track 1 frames");
        check(info.tracks.front().pregap_kind == ChdPregap::None, name + ": track 1 pregap");
        check(chd_track1_bytes(info) == want.at("bytes").get<std::uint64_t>(),
              name + ": track 1 bytes from metadata");
        check(d.bytes == want.at("bytes").get<std::uint64_t>(), name + ": bytes hashed");
        check(d.crc32 == want.at("crc32").get<std::string>(), name + ": crc32 " + d.crc32);
        check(d.md5 == want.at("md5").get<std::string>(), name + ": md5 " + d.md5);
        check(d.sha1 == want.at("sha1").get<std::string>(), name + ": sha1 " + d.sha1);
        check(d.sha256 == want.at("sha256").get<std::string>(), name + ": sha256 " + d.sha256);
        if (info.tracks.size() == 2) {
            // Track 1's 64 frames need no padding; track 2 starts right after.
            check(info.tracks[1].type == "AUDIO", name + ": track 2 type");
            check(info.tracks[1].first_frame == 64, name + ": track 2 first frame");
        }
        std::printf("ok   %-22s tracks=%zu frames=%u sha1=%s\n", name.c_str(),
                    info.tracks.size(), info.tracks.front().frames, d.sha1.c_str());
    }

    for (const auto& [name, want] : expected.at("refused").items()) {
        ChdTrack1Digests d;
        const ChdResult r = hash_chd_track1(dir / name, d);
        const std::string got = chd_error_name(r.error);
        check(got == want.get<std::string>(),
              name + ": error " + got + " (want " + want.get<std::string>() + "): " + r.reason);
        check(r.ok() || !r.reason.empty(), name + ": a refusal carries a reason");
        check(d.sha1.empty(), name + ": no digest from a refused file");
        std::printf("ok   %-22s refused %s: %s\n", name.c_str(), got.c_str(), r.reason.c_str());
    }

    // The metadata-only path refuses the same way before any sector is read.
    {
        ChdInfo info;
        const ChdResult r = read_chd_info(dir / "virtual_pregap.chd", info);
        check(r.ok(), "read_chd_info(virtual_pregap): opens");
        check(info.tracks.size() == 1 && info.tracks[0].pregap == 150 &&
                  info.tracks[0].pregap_kind == ChdPregap::Virtual,
              "read_chd_info(virtual_pregap): pregap reported");
        check(check_psx_chd_track1(info).error == ChdError::Track1VirtualPregap,
              "check_psx_chd_track1(virtual_pregap)");
        info = ChdInfo{};
        const ChdResult v4 = read_chd_info(dir / "version4.chd", info);
        check(v4.error == ChdError::UnsupportedVersion && info.version == 4,
              "read_chd_info(version4): version reported");
    }
    {
        ChdTrack1Digests d;
        const ChdResult r = hash_chd_track1(dir / "no-such-file.chd", d);
        check(r.error == ChdError::OpenFailed, "missing file: open_failed");
    }

    // Pull the launcher's zip reader into this link beside libchdr's miniz.
    {
        std::vector<std::string> names;
        std::string err;
        check(!zip::list_file(dir / "expected.json", &names, &err), "zip reader: not a zip");
    }

    if (g_failures) {
        std::fprintf(stderr, "chd_reader: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("chd_reader: all checks passed\n");
    return 0;
}
