// hub_boxart_urls: the Libretro box-art hosts and their order.

#include "hub/hub_boxart_urls.hpp"

#include <cstdio>
#include <string>

using namespace retcomm::hub;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

// Stand-in for curl_easy_escape on the characters these names use.
std::string encode(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == ' ') out += "%20";
        else if (c == '(') out += "%28";
        else if (c == ')') out += "%29";
        else out.push_back(c);
    }
    return out;
}

} // namespace

int main() {
    check(libretro_github_repo("Sony - PlayStation") == "Sony_-_PlayStation", "psx repo name");
    check(libretro_github_repo("Nintendo - Super Nintendo Entertainment System") ==
              "Nintendo_-_Super_Nintendo_Entertainment_System",
          "snes repo name");

    const auto urls = libretro_boxart_urls("Sony - PlayStation", "Alundra (USA).png", encode);
    check(urls.size() == 2, "two hosts");
    check(urls[0] == "https://thumbnails.libretro.com/Sony%20-%20PlayStation/Named_Boxarts/"
                     "Alundra%20%28USA%29.png",
          "primary first");
    check(urls[1] == "https://raw.githubusercontent.com/libretro-thumbnails/Sony_-_PlayStation/"
                     "master/Named_Boxarts/Alundra%20%28USA%29.png",
          "github second");

    const auto flipped =
        libretro_boxart_urls("Sony - PlayStation", "Alundra (USA).png", encode, true);
    check(flipped.size() == 2 && flipped[0] == urls[1] && flipped[1] == urls[0],
          "github first when asked");

    // raw.githubusercontent.com serves a git symlink as its target's name.
    check(libretro_symlink_target("Covert Ops - Nuclear Dawn (USA).png") ==
              "Covert Ops - Nuclear Dawn (USA).png",
          "symlink target");
    check(libretro_symlink_target("Alundra (USA).png\n") == "Alundra (USA).png",
          "symlink target, trailing newline");
    check(libretro_symlink_target("").empty(), "empty body");
    check(libretro_symlink_target("../Named_Snaps/x.png").empty(), "no other folder");
    check(libretro_symlink_target("<html>404</html>").empty(), "not a png name");
    check(libretro_symlink_target(std::string("\x89PNG\r\n\x1a\n", 8)).empty(), "image bytes");

    if (g_failures == 0) std::printf("hub_boxart_urls: ok\n");
    return g_failures == 0 ? 0 : 1;
}
