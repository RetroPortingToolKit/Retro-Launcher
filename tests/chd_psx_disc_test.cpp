// chd_psx_disc: a .chd as a PS1 disc, end to end without a game. Uses the PR 4
// fixtures (tests/fixtures/chd, generated data) copied into a temporary library,
// and a catalog built in code.
//
//   - scan, merge and rematch bind a .chd only through verify_psx_chd;
//   - the track-count rule (a CHD of N tracks binds only to a title that lists
//     N), the G7 case (a one-track CHD and a two-track title with the same
//     digests), a two-track CHD, a cue preferred over a CHD, an unknown digest, a replaced file
//     (contract item 7), the cache, and the direct bind's refusal;
//   - Play's media path accepts a psx .chd;
//   - the build's work-tree lock, the CHD disc attempt and its recovery.
//
//   retcomm-chd-psx-disc-test <fixture dir>

#include "retcomm/disc_stage.hpp"
#include "retcomm/hash.hpp"
#include "retcomm/launch.hpp"
#include "retcomm/library_index.hpp"
#include "retcomm/romscan.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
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

std::string canon(const fs::path& p) {
    std::error_code ec;
    const fs::path c = fs::weakly_canonical(p, ec);
    return (ec ? p : c).string();
}

struct Fixture {
    std::uint64_t bytes = 0;
    std::string crc32, md5, sha1, sha256;
};

json g_expected;
fs::path g_fixtures;

Fixture good(const std::string& name) {
    const json& j = g_expected.at("good").at(name);
    return {j.at("bytes").get<std::uint64_t>(), j.at("crc32").get<std::string>(),
            j.at("md5").get<std::string>(), j.at("sha1").get<std::string>(),
            j.at("sha256").get<std::string>()};
}

// A single-disc psx title that may take a CHD (track_counts [1]).
Title psx_title(const std::string& id, const Fixture& f) {
    Title t;
    t.id = id;
    t.name = id;
    t.platform = "psx";
    t.install_dir_name = id;
    t.rom_extensions = {".cue", ".bin"};
    t.rom_identity.sha1 = {f.sha1};
    t.rom_identity.sha256 = {f.sha256};
    t.rom_identity.sizes = {f.bytes};
    t.rom_identity.track_counts = {1};
    return t;
}

void write_bytes(const fs::path& p, std::size_t n, unsigned seed) {
    std::mt19937 gen(seed);
    std::string s(n, '\0');
    for (char& c : s) c = static_cast<char>(gen() & 0xff);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
}

std::string read_all(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_text(const fs::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
}

// Copy a fixture over `dest` and move its mtime on, so the cache sees a new file.
void place(const std::string& fixture, const fs::path& dest, int bump_sec = 0) {
    std::error_code ec;
    fs::copy_file(g_fixtures / fixture, dest, fs::copy_options::overwrite_existing, ec);
    if (bump_sec) {
        const auto t = fs::last_write_time(dest, ec);
        fs::last_write_time(dest, t + std::chrono::seconds(bump_sec), ec);
    }
}

struct Library {
    fs::path root;
    fs::path psx;
    LibraryIndex index;

    explicit Library(const fs::path& base) : root(base) {
        std::error_code ec;
        fs::remove_all(root, ec);
        psx = root / "psx";
        fs::create_directories(psx, ec);
    }

    ScanResult scan(const Catalog& cat, bool use_cache = true) {
        AppConfig cfg;
        cfg.library_root = root;
        ScanOptions opts;
        if (use_cache) opts.index = &index;
        ScanResult r = scan_rom_roots(cat, cfg, {psx}, opts);
        merge_scan_into_index(index, cat, r, root);
        return r;
    }

    const LibraryFile* row(const fs::path& p) const { return index.find_path(canon(p)); }
};

bool is_cue(const fs::path& p) { return p.extension() == ".cue"; }

bool has_error(const ScanResult& r, const std::string& needle) {
    for (const auto& e : r.errors)
        if (e.find(needle) != std::string::npos) return true;
    return false;
}

void test_scan(const fs::path& tmp) {
    const Fixture a = good("single_a.chd");
    const Fixture b = good("single_b.chd");
    const Fixture two = good("two_track.chd");

    // The single-track fixture binds; a second scan is a cache hit.
    {
        Library lib(tmp / "lib1");
        const fs::path chd = lib.psx / "Game A.chd";
        place("single_a.chd", chd);
        Catalog cat;
        cat.titles.push_back(psx_title("title-a", a));
        const ScanResult r1 = lib.scan(cat);
        check(r1.hashed_files == 1, "single_a: decoded once");
        const LibraryFile* f = lib.row(chd);
        check(f && f->title_id == "title-a", "single_a: bound to title-a");
        check(f && f->decoded_size == a.bytes && f->track_count == 1,
              "single_a: decoded length and track count stored");
        check(f && f->sha1 == a.sha1, "single_a: track 1 sha1 stored");
        check(canon(lib.index.preferred_rom("title-a")) == canon(chd),
              "single_a: preferred rom is the chd");
        check(canon(launch_media_path(cat.titles[0], lib.index.preferred_rom("title-a"))) ==
                  canon(chd),
              "launch: Play gets the chd as its media");

        const ScanResult r2 = lib.scan(cat);
        check(r2.cache_hits == 1 && r2.hashed_files == 0, "second scan: cache hit, no decode");
        f = lib.row(chd);
        check(f && f->title_id == "title-a", "second scan: still bound");

        // Direct bind (download / import path) refuses a .chd in this step.
        const BindDownloadResult bd = bind_downloaded_rom_to_index(lib.index, cat.titles[0], chd);
        check(!bd.ok && bd.message.find(".chd") != std::string::npos,
              "direct bind: a .chd is refused with a message");

        // Replaced at the same path by a refusal fixture: the row keeps nothing.
        place("track1_mode1.chd", chd, 30);
        const ScanResult r3 = lib.scan(cat);
        f = lib.row(chd);
        check(f && f->title_id.empty(), "replaced by refusal: no title");
        check(f && f->sha1.empty() && f->crc32.empty() && f->decoded_size == 0,
              "replaced by refusal: no digests, no decoded length");
        check(has_error(r3, "CHD refused") && has_error(r3, "track1_not_mode2_raw"),
              "replaced by refusal: the scan log names the file and the reason");
        check(rematch_library_titles(lib.index, cat) == 0, "replaced by refusal: rematch binds nothing");
        check(lib.index.find_title("title-a") == nullptr, "replaced by refusal: title not ready");

        // Replaced by the second single-track fixture: the new digests, the new title.
        cat.titles.push_back(psx_title("title-b", b));
        place("single_b.chd", chd, 60);
        lib.scan(cat);
        f = lib.row(chd);
        check(f && f->title_id == "title-b", "replaced by single_b: bound to title-b");
        check(f && f->sha1 == b.sha1, "replaced by single_b: new digests");
        check(lib.index.find_title("title-a") == nullptr, "replaced by single_b: title-a unbound");
    }

    // The two-track fixture does not bind to a title that lists its track 1.
    {
        Library lib(tmp / "lib2");
        const fs::path chd = lib.psx / "Two.chd";
        place("two_track.chd", chd);
        Catalog cat;
        cat.titles.push_back(psx_title("title-two", two));
        const ScanResult r = lib.scan(cat);
        const LibraryFile* f = lib.row(chd);
        check(f && f->title_id.empty(), "two_track: not bound");
        check(r.hashed_files == 0, "two_track: not decoded (gate from metadata)");
        check(has_error(r, "CHD not used") && has_error(r, "2 tracks"),
              "two_track: the scan log names the rule");
    }

    // A digest that is not in the catalog stays unbound.
    {
        Library lib(tmp / "lib3");
        const fs::path chd = lib.psx / "Unknown.chd";
        place("single_a.chd", chd);
        Fixture other = a;
        other.sha1 = std::string(40, '0');
        other.sha256 = std::string(64, '0');
        Catalog cat;
        cat.titles.push_back(psx_title("title-x", other));
        const ScanResult r = lib.scan(cat);
        const LibraryFile* f = lib.row(chd);
        check(r.hashed_files == 1, "unknown digest: decoded (its length is listed)");
        check(f && f->title_id.empty(), "unknown digest: unbound");
        check(rematch_library_titles(lib.index, cat) == 0, "unknown digest: rematch binds nothing");
    }

    // G7: a multi-track title with its own cue/bin that also lists single_a's
    // digests never gets the CHD; its cue stays bound.
    {
        Library lib(tmp / "lib4");
        const fs::path chd = lib.psx / "Same digests.chd";
        place("single_a.chd", chd);
        const fs::path set = lib.psx / "Multi";
        fs::create_directories(set);
        write_bytes(set / "Multi (Track 1).bin", 2352 * 10, 7);
        write_bytes(set / "Multi (Track 2).bin", 2352 * 4, 8);
        write_text(set / "Multi.cue",
                   "FILE \"Multi (Track 1).bin\" BINARY\n  TRACK 01 MODE2/2352\n"
                   "    INDEX 01 00:00:00\nFILE \"Multi (Track 2).bin\" BINARY\n"
                   "  TRACK 02 AUDIO\n    INDEX 00 00:00:00\n    INDEX 01 00:02:00\n");
        Title t = psx_title("title-multi", a);
        t.rom_identity.sha1.push_back(file_sha1_hex(set / "Multi (Track 1).bin"));
        t.rom_identity.sha256.clear();
        t.rom_identity.sizes.push_back(2352 * 10);
        t.rom_identity.track_counts = {2};
        t.rom_identity.require_cue = true;
        Catalog cat;
        cat.titles.push_back(t);
        const ScanResult r = lib.scan(cat);
        const LibraryFile* f = lib.row(chd);
        check(f && f->title_id.empty(), "G7: the chd is not bound to the multi-track title");
        check(has_error(r, "CHD not used") && has_error(r, "does not list"),
              "G7: the scan log names the track-count rule");
        check(lib.index.find_title("title-multi") != nullptr &&
                  is_cue(lib.index.preferred_rom("title-multi")),
              "G7: the cue stays bound");
    }

    // A two-track CHD binds to a title that lists two tracks and its track 1
    // digests, and not to the same digests listed as one track.
    {
        Library lib(tmp / "lib4b");
        const fs::path chd = lib.psx / "Two Tracks.chd";
        place("two_track.chd", chd);
        const Fixture two = good("two_track.chd");
        Title t = psx_title("title-two", two);
        t.rom_identity.track_counts = {2};
        t.rom_identity.require_cue = true;
        Catalog cat;
        cat.titles.push_back(t);
        lib.scan(cat);
        const LibraryFile* f = lib.row(chd);
        check(f && f->title_id == "title-two" && f->track_count == 2,
              "multi-track: the two-track chd binds to the two-track title");
        check(canon(lib.index.preferred_rom("title-two")) == canon(chd),
              "multi-track: Play gets the chd");

        Library lib1(tmp / "lib4c");
        const fs::path chd1 = lib1.psx / "Two Tracks.chd";
        place("two_track.chd", chd1);
        Title one = psx_title("title-one", two);
        Catalog cat1;
        cat1.titles.push_back(one);
        const ScanResult r1 = lib1.scan(cat1);
        const LibraryFile* f1 = lib1.row(chd1);
        check(f1 && f1->title_id.empty(), "multi-track: not bound to a one-track listing");
        check(has_error(r1, "2 tracks"), "multi-track: the scan log names the count");
    }

    // A cue/bin and a CHD of the same title: the cue is preferred and the CHD
    // is not attached as a second file.
    {
        Library lib(tmp / "lib5");
        const fs::path chd = lib.psx / "Game A.chd";
        place("single_a.chd", chd);
        write_bytes(lib.psx / "Game A.bin", 2352 * 10, 9);
        write_text(lib.psx / "Game A.cue",
                   "FILE \"Game A.bin\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n");
        Title t = psx_title("title-a", a);
        t.rom_identity.sha1.push_back(file_sha1_hex(lib.psx / "Game A.bin"));
        t.rom_identity.sha256.clear();
        t.rom_identity.sizes.push_back(2352 * 10);
        Catalog cat;
        cat.titles.push_back(t);
        const ScanResult r = lib.scan(cat);
        check(canon(lib.index.preferred_rom("title-a")) == canon(lib.psx / "Game A.cue"),
              "cue and chd: the cue is preferred");
        const LibraryFile* f = lib.row(chd);
        check(f && f->title_id.empty(), "cue and chd: the chd is not attached");
        check(r.hashed_files == 1, "cue and chd: the chd is not decoded once the cue binds");
    }
}


void test_verifier() {
    const Fixture a = good("single_a.chd");
    const PsxChdFacts ok{1, a.bytes, a.crc32, a.md5, a.sha1, a.sha256};
    std::string why;
    Title t = psx_title("t", a);
    check(verify_psx_chd(ok, t, &why), "verifier: accepts the matching facts: " + why);

    Title u = t;
    u.platform = "ps2";
    check(!verify_psx_chd(ok, u, &why) && why.find("psx") != std::string::npos,
          "verifier: not psx");
    u = t;
    u.rom_identity.discs.resize(2);
    check(!verify_psx_chd(ok, u, &why) && why.find("no track count") != std::string::npos,
          "verifier: multi-disc with discs that list no track count");
    // A set whose discs are all single-track: the CHD binds to its own disc.
    u = t;
    u.rom_identity.discs.resize(2);
    for (int i = 0; i < 2; ++i) {
        u.rom_identity.discs[i].index = i + 1;
        u.rom_identity.discs[i].track_counts = {1};
    }
    u.rom_identity.discs[0].crc32 = {"00000000"};
    u.rom_identity.discs[0].sizes = {a.bytes + 2352};
    u.rom_identity.discs[1].crc32 = {a.crc32};
    u.rom_identity.discs[1].sizes = {a.bytes};
    check(verify_psx_chd(ok, u, &why), "verifier: set, accepts disc 2's own facts: " + why);
    Title v = u;
    v.rom_identity.discs[1].sizes = {a.bytes + 2352};
    check(!verify_psx_chd(ok, v, &why) && why.find("discs") != std::string::npos,
          "verifier: set, the digests match disc 2 but the size does not");
    v = u;
    v.rom_identity.discs[1].crc32 = {"00000000"};
    v.rom_identity.discs[0].sizes = {a.bytes};
    v.rom_identity.discs[0].crc32 = {"00000000"};
    check(!verify_psx_chd(ok, v, &why), "verifier: set, no disc has these digests");
    v = u;
    v.rom_identity.discs[0].crc32 = {a.crc32};
    v.rom_identity.discs[1].crc32 = {"00000000"};
    check(!verify_psx_chd(ok, v, &why),
          "verifier: set, the size is disc 2's and the digests disc 1's");
    v = u;
    v.rom_identity.discs[1].track_counts = {2};
    check(!verify_psx_chd(ok, v, &why) && why.find("discs") != std::string::npos,
          "verifier: set, the matching disc lists another track count");
    v = u;
    v.rom_identity.discs[0].track_counts = {2};
    check(verify_psx_chd(ok, v, &why),
          "verifier: set, another disc being multi-track does not matter: " + why);
    u = t;
    u.rom_identity.track_counts = {};
    check(!verify_psx_chd(ok, u, &why) && why.find("no track count") != std::string::npos,
          "verifier: no track_counts listed");
    u = t;
    u.rom_identity.track_counts = {2};
    check(!verify_psx_chd(ok, u, &why) && why.find("has 2") != std::string::npos,
          "verifier: one-track chd, title lists 2");
    u = t;
    u.rom_identity.track_counts = {1, 2};
    check(verify_psx_chd(ok, u, &why), "verifier: one of the listed counts: " + why);
    PsxChdFacts f = ok;
    f.track_count = 2;
    check(!verify_psx_chd(f, t, &why) && why.find("2 tracks") != std::string::npos,
          "verifier: a two-track chd, title lists 1");
    u = t;
    u.rom_identity.track_counts = {3};
    f.track_count = 3;
    check(verify_psx_chd(f, u, &why), "verifier: a three-track chd, title lists 3: " + why);
    f = ok;
    f.track1_bytes += 2352;
    check(!verify_psx_chd(f, t, &why) && why.find("bytes") != std::string::npos,
          "verifier: decoded length not in sizes");
    u = t;
    u.rom_identity.sizes.clear();
    check(!verify_psx_chd(ok, u, &why), "verifier: a title with no sizes");
    f = ok;
    f.sha1 = std::string(40, '1');
    f.sha256 = std::string(64, '1');
    f.crc32.clear();
    f.md5.clear();
    check(!verify_psx_chd(f, t, &why) && why.find("digests") != std::string::npos,
          "verifier: digest not listed");
    u = t;
    u.rom_identity.require_cue = true;
    check(verify_psx_chd(ok, u, &why), "verifier: require_cue is not read");
}

void test_launch(const fs::path& tmp) {
    const fs::path dir = tmp / "launch";
    std::error_code ec;
    fs::create_directories(dir, ec);
    place("single_a.chd", dir / "g.chd");
    write_bytes(dir / "g.iso", 2048, 1);
    Title psx = psx_title("p", good("single_a.chd"));
    Title ps2 = psx;
    ps2.platform = "ps2";
    check(launch_media_path(psx, dir / "g.chd") == dir / "g.chd", "launch: psx .chd accepted");
    check(launch_media_path(ps2, dir / "g.chd").empty(), "launch: ps2 .chd refused");
    check(launch_media_path(psx, dir / "g.iso").empty(), "launch: psx .iso refused");
}

void test_lock(const fs::path& tmp) {
    const fs::path lock = tmp / "app" / ".retcomm-build.lock";
    WorkTreeLock first;
    std::string err;
    check(first.acquire(lock, &err), "lock: first acquire: " + err);
    {
        WorkTreeLock second;
        check(!second.acquire(lock, &err), "lock: a second build is refused");
        check(err.find("another build") != std::string::npos, "lock: the refusal says why");
    }
    first.release();
    WorkTreeLock third;
    check(third.acquire(lock, &err), "lock: free again after release: " + err);
}

// A work tree as a cue/bin build leaves it: the library track hard-linked in
// the disc folder, and a file at the generator's output path.
struct WorkTree {
    fs::path title_dir, disc, library_track, linked, sentinel;
    std::string library_bytes, sentinel_bytes;
    fs::file_time_type library_mtime;

    explicit WorkTree(const fs::path& base) {
        std::error_code ec;
        fs::remove_all(base, ec);
        title_dir = base / "app";
        disc = title_dir / "src" / "current" / "disc";
        fs::create_directories(disc, ec);
        fs::create_directories(base / "library", ec);
        library_track = base / "library" / "Game (Track 1).bin";
        write_bytes(library_track, 4096, 11);
        linked = disc / "Game.bin";
        fs::create_hard_link(library_track, linked, ec);
        if (ec) fs::copy_file(library_track, linked, ec); // no links here: still a file to keep
        sentinel = disc / "Game.cue";
        write_text(sentinel, "FILE \"Game.bin\" BINARY\n");
        library_bytes = read_all(library_track);
        sentinel_bytes = read_all(sentinel);
        library_mtime = fs::last_write_time(library_track, ec);
    }

    // What generate does: write its .bin and .cue at the same names.
    void generate_writes() const {
        write_bytes(disc / "Game.bin", 8192, 99);
        write_text(disc / "Game.cue", "generated\n");
    }

    bool unchanged(const std::string& what) const {
        std::error_code ec;
        bool ok = true;
        auto c = [&](bool b, const std::string& m) {
            check(b, what + ": " + m);
            ok = ok && b;
        };
        c(read_all(library_track) == library_bytes, "library track bytes unchanged");
        c(fs::last_write_time(library_track, ec) == library_mtime, "library track mtime unchanged");
        c(read_all(linked) == library_bytes, "linked track unchanged");
        c(read_all(sentinel) == sentinel_bytes, "file at the output path unchanged");
        c(!fs::exists(disc / kChdAttemptMarker, ec), "no attempt marker left");
        c(!fs::exists(chd_attempt_record_path(title_dir), ec), "no attempt record left");
        int parked = 0;
        for (const auto& e : fs::directory_iterator(disc.parent_path(), ec))
            if (e.path().filename().string().find(".retcomm-parked-") != std::string::npos)
                ++parked;
        c(parked == 0, "no parked folder left");
        return ok;
    }
};

void write_record(const fs::path& title_dir, const std::string& id, const std::string& phase,
                  const fs::path& disc, const fs::path& parked) {
    const json j = {{"id", id},
                    {"phase", phase},
                    {"disc_dir", disc.u8string()},
                    {"parked", parked.u8string()}};
    write_text(chd_attempt_record_path(title_dir), j.dump(2));
}

fs::path parked_for(const fs::path& disc, const std::string& id) {
    fs::path p = disc;
    p += ".retcomm-parked-" + id;
    return p;
}

void test_attempt(const fs::path& tmp) {
    std::string msg;
    // Success: begin, generate writes, end.
    {
        WorkTree w(tmp / "attempt-ok");
        ChdDiscAttempt at;
        check(at.begin(w.title_dir, w.disc, &msg), "attempt: begin: " + msg);
        check(fs::exists(w.disc / kChdAttemptMarker) && fs::exists(at.parked_dir()),
              "attempt: a new marked disc folder, the old one parked");
        check(!fs::exists(w.disc / "Game.bin"), "attempt: generate sees an empty folder");
        w.generate_writes();
        check(at.end(&msg), "attempt: end: " + msg);
        w.unchanged("after success");
        // Retry on the same work tree.
        ChdDiscAttempt again;
        check(again.begin(w.title_dir, w.disc, &msg), "retry: begin: " + msg);
        w.generate_writes();
        check(again.end(&msg), "retry: end: " + msg);
        w.unchanged("after retry");
    }
    // Failure: the attempt goes out of scope without end().
    {
        WorkTree w(tmp / "attempt-fail");
        {
            ChdDiscAttempt at;
            check(at.begin(w.title_dir, w.disc, &msg), "failure: begin: " + msg);
            w.generate_writes();
        }
        w.unchanged("after a failure");
    }
    // A record left behind blocks a new attempt until recovery.
    {
        WorkTree w(tmp / "attempt-blocked");
        write_record(w.title_dir, "dead", "intent", w.disc, parked_for(w.disc, "dead"));
        ChdDiscAttempt at;
        check(!at.begin(w.title_dir, w.disc, &msg), "attempt: refused while a record exists");
        check(recover_chd_disc_attempt(w.title_dir, &msg), "attempt: recovery: " + msg);
        check(at.begin(w.title_dir, w.disc, &msg) && at.end(&msg), "attempt: runs after recovery");
        w.unchanged("after recovery and a new attempt");
    }
}

void test_recovery(const fs::path& tmp) {
    std::string msg;
    std::error_code ec;
    // No record: nothing to do.
    {
        WorkTree w(tmp / "rec-none");
        msg.clear();
        check(recover_chd_disc_attempt(w.title_dir, &msg) && msg.empty(), "recovery: no record");
        w.unchanged("no record");
    }
    // Phase intent, killed before the move: the folder is left as it is.
    {
        WorkTree w(tmp / "rec-intent");
        write_record(w.title_dir, "id1", "intent", w.disc, parked_for(w.disc, "id1"));
        check(recover_chd_disc_attempt(w.title_dir, &msg), "recovery intent: " + msg);
        w.unchanged("intent");
    }
    // Phase intent, killed between the move and the phase write.
    {
        WorkTree w(tmp / "rec-intent-moved");
        const fs::path parked = parked_for(w.disc, "id2");
        write_record(w.title_dir, "id2", "intent", w.disc, parked);
        fs::rename(w.disc, parked, ec);
        check(recover_chd_disc_attempt(w.title_dir, &msg), "recovery intent+moved: " + msg);
        w.unchanged("intent, folder already moved");
    }
    // Phase moved, killed before generate: the old folder is put back.
    {
        WorkTree w(tmp / "rec-moved");
        const fs::path parked = parked_for(w.disc, "id3");
        fs::rename(w.disc, parked, ec);
        write_record(w.title_dir, "id3", "moved", w.disc, parked);
        check(recover_chd_disc_attempt(w.title_dir, &msg), "recovery moved: " + msg);
        w.unchanged("moved");
    }
    // Phase created, killed after the extraction: the dead attempt's folder goes.
    {
        WorkTree w(tmp / "rec-created");
        const fs::path parked = parked_for(w.disc, "id4");
        fs::rename(w.disc, parked, ec);
        fs::create_directories(w.disc, ec);
        write_text(w.disc / kChdAttemptMarker, "id4\n");
        write_record(w.title_dir, "id4", "created", w.disc, parked);
        w.generate_writes();
        check(recover_chd_disc_attempt(w.title_dir, &msg), "recovery created: " + msg);
        w.unchanged("created, killed after extraction");
    }
    // A disc folder made by hand after the kill (no marker), or with another
    // attempt's marker: nothing removed or overwritten, the build stops.
    for (const std::string marker : {std::string(), std::string("someone-else")}) {
        WorkTree w(tmp / (marker.empty() ? "rec-hand" : "rec-other"));
        const fs::path parked = parked_for(w.disc, "id5");
        fs::rename(w.disc, parked, ec);
        fs::create_directories(w.disc, ec);
        write_text(w.disc / "made by hand.txt", "keep me\n");
        if (!marker.empty()) write_text(w.disc / kChdAttemptMarker, marker + "\n");
        write_record(w.title_dir, "id5", "created", w.disc, parked);
        const bool ok = recover_chd_disc_attempt(w.title_dir, &msg);
        const std::string label = marker.empty() ? "hand-made folder" : "another marker";
        check(!ok, label + ": recovery stops");
        check(msg.find(w.disc.string()) != std::string::npos &&
                  msg.find(parked.string()) != std::string::npos,
              label + ": the message names both folders: " + msg);
        check(read_all(w.disc / "made by hand.txt") == "keep me\n", label + ": folder kept");
        check(fs::exists(parked / "Game.cue"), label + ": parked folder kept");
        check(fs::exists(chd_attempt_record_path(w.title_dir)), label + ": record kept");
        check(!recover_chd_disc_attempt(w.title_dir, &msg), label + ": still stops next time");
    }
}

} // namespace


int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <fixture dir>\n", argv[0]);
        return 2;
    }
    g_fixtures = fs::u8path(argv[1]);
    {
        std::ifstream in(g_fixtures / "expected.json");
        if (!in) {
            std::fprintf(stderr, "cannot read expected.json\n");
            return 2;
        }
        in >> g_expected;
    }
    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path() / ("retcomm-chd-psx-disc-" +
                         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmp, ec);

    test_verifier();
    test_scan(tmp);
    test_launch(tmp);
    test_lock(tmp);
    test_attempt(tmp);
    test_recovery(tmp);

    fs::remove_all(tmp, ec);
    if (g_failures) {
        std::fprintf(stderr, "chd_psx_disc: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("chd_psx_disc: all checks passed\n");
    return 0;
}
