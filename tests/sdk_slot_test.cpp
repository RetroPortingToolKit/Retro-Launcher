// sdk_slot: a harvested SDK's cache folder names the kit's engine pin, so two
// kits with the same release tag and different engine commits never share one.

#include "retcomm/build.hpp"

#include <cstdio>
#include <string>

using namespace retcomm;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

} // namespace

int main() {
    const std::string a = harvested_sdk_slot_name("v0.1.1", "b55dd44a0c1e2f3a4b5c6d7e8f90a1b2c3d4e5f6");
    const std::string b = harvested_sdk_slot_name("v0.1.1", "578bd3b0123456789abcdef0123456789abcdef0");
    check(a != b, "same tag, different engine commits: different slots");
    check(a == "v0.1.1@b55dd44a0c1e", "commit pin is cut to 12 characters");
    check(harvested_sdk_slot_name("v0.1.1", "b55dd44a0c1e2f3a4b5c6d7e8f90a1b2c3d4e5f6") == a,
          "same tag and engine: same slot");
    check(harvested_sdk_slot_name("v0.1.0", "c-0123456789abcdef0123") == "v0.1.0@c-0123456789ab",
          "content pin keeps its prefix and 12 characters");
    check(harvested_sdk_slot_name("v0.1.0", "") == "v0.1.0", "no pin: bare tag");
    check(harvested_sdk_slot_name("v0.1.0", "unknown") == "v0.1.0", "unknown pin: bare tag");
    check(harvested_sdk_slot_name("", "") == "embedded", "no tag: embedded");
    check(harvested_sdk_slot_name("feat/x", "") == "feat_x", "tag is made safe for a folder");
    if (g_failures == 0) std::printf("sdk_slot: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
