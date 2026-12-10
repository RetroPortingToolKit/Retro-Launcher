// program_set: a title whose discs boot different programs (Resident Evil 2)
// lists them under launch.programs; the disc chosen under Play picks the
// program, and a psxrecomp set.toml (a [set] table) is recognised as a set.
// Run as `retcomm-program-set-test <scratch dir>`.

#include "retcomm/build.hpp"
#include "retcomm/catalog.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}
void write(const fs::path& p, const std::string& body) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << body;
}
const retcomm::Title* find(const retcomm::Catalog& c, const std::string& id) {
    for (const auto& t : c.titles)
        if (t.id == id) return &t;
    return nullptr;
}
} // namespace

int main(int argc, char** argv) {
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "program_set_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    write(root / "catalog" / "index.json",
          R"({"schema_version":1,"name":"t","titles":["re2","plain"]})");
    write(root / "catalog" / "titles" / "re2.json",
          R"({"id":"re2","name":"RE2","kind":"recomp","platform":"psx",)"
          R"("release":{"github":"o/re2"},"launch":{"windows":"Leon.exe","linux":"Leon",)"
          R"("programs":[{"id":"leon","name":"Leon","discs":[1],"windows":"Leon.exe","linux":"Leon"},)"
          R"({"id":"claire","name":"Claire","discs":[2],"windows":"Claire.exe","linux":"Claire"},)"
          R"({"name":"no id is skipped","discs":[3]}]}})");
    write(root / "catalog" / "titles" / "plain.json",
          R"({"id":"plain","name":"Plain","kind":"recomp","platform":"psx",)"
          R"("release":{"github":"o/plain"},"launch":{"windows":"Plain.exe"}})");

    const auto cat = retcomm::load_catalog(root / "catalog");
    const auto* re2 = find(cat, "re2");
    const auto* plain = find(cat, "plain");
    check(re2 && plain, "both titles load");
    if (re2) {
        check(re2->launch.programs.size() == 2, "two programs; one without an id is skipped");
        const auto* p1 = retcomm::program_for_disc(re2->launch, 1);
        const auto* p2 = retcomm::program_for_disc(re2->launch, 2);
        check(p1 && p1->id == "leon" && p1->name == "Leon", "disc 1 starts Leon");
        check(p2 && p2->id == "claire", "disc 2 starts Claire");
        check(retcomm::program_for_disc(re2->launch, 3) == nullptr, "no program owns disc 3");
        if (p2) {
            const std::string& bin = retcomm::program_binary_for_host(*p2);
            check(bin == "Claire.exe" || bin == "Claire" || bin.empty(),
                  "Claire's binary for this host");
        }
    }
    if (plain) {
        check(plain->launch.programs.empty(), "an ordinary title has no programs");
        check(retcomm::program_for_disc(plain->launch, 1) == nullptr, "no program for a plain title");
    }

    write(root / "set" / "set.toml", "# a set\n[set]  # the table\nname = \"x\"\n");
    write(root / "set" / "game.toml", "[game]\nname = \"x\"\n# [set] in a comment\n");
    write(root / "set" / "other.toml", "[settings]\n");
    check(retcomm::is_program_set_config(root / "set" / "set.toml"), "set.toml with [set] is a set");
    check(!retcomm::is_program_set_config(root / "set" / "game.toml"), "[set] in a comment is not");
    check(!retcomm::is_program_set_config(root / "set" / "other.toml"), "[settings] is not [set]");
    check(!retcomm::is_program_set_config(root / "set" / "missing.toml"), "a missing file is not");

    fs::remove_all(root, ec);
    if (g_failures == 0) std::printf("program_set: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
