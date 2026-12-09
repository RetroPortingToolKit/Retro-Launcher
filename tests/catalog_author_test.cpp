// catalog_author: the optional catalog `author` field replaces the GitHub
// owner in the hub's author line. Run as `retcomm-catalog-author-test <scratch dir>`.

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
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "catalog_author_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    write(root / "index.json", R"({"schema_version":1,"name":"t","titles":["named","owner"]})");
    write(root / "titles" / "named.json",
          R"({"id":"named","name":"Named","kind":"recomp","platform":"psx","author":"A. Person",)"
          R"("release":{"github":"SomeOrg/NamedRecomp"}})");
    write(root / "titles" / "owner.json",
          R"({"id":"owner","name":"Owner","kind":"decomp","platform":"psx",)"
          R"("release":{"github":"mstan/OwnerDecomp"}})");

    const auto cat = retcomm::load_catalog(root);
    const auto* named = find(cat, "named");
    const auto* owner = find(cat, "owner");
    check(named && owner, "both titles load");
    if (named) {
        check(named->author == "A. Person", "author field is read");
        check(named->display_author() == "A. Person", "author replaces the GitHub owner");
        check(named->github_owner() == "SomeOrg", "the GitHub owner is unchanged");
    }
    if (owner) {
        check(owner->author.empty(), "no author field reads empty");
        check(owner->display_author() == "mstan", "no author falls back to the GitHub owner");
    }
    fs::remove_all(root, ec);
    if (g_failures == 0) std::printf("catalog_author: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
