// config_build_jobs: AppConfig::build_jobs round-trips through config.json,
// a negative value is clamped, and 0 resolves to half the CPUs (at least 1).

#include "retcomm/config.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

namespace fs = std::filesystem;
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

int main(int argc, char** argv) {
    const fs::path dir = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "config_build_jobs_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "config", ec);
    const fs::path cfg_path = dir / "config" / "config.json";

    check(effective_build_jobs(3) == 3, "explicit count is kept");
    const unsigned hc = std::thread::hardware_concurrency();
    const int want_auto = hc >= 2 ? static_cast<int>(hc / 2) : 1;
    check(effective_build_jobs(0) == want_auto, "0 = half the logical CPUs");
    check(effective_build_jobs(0) >= 1, "auto is at least 1");

    AppConfig a;
    check(a.build_jobs == 0, "default is automatic");
    a.build_jobs = 6;
    check(save_app_config(cfg_path, a), "save");
    check(load_app_config(cfg_path).build_jobs == 6, "round trip keeps 6");

    { std::ofstream(cfg_path) << R"({"build_jobs": -4})"; }
    check(normalize_config(load_app_config(cfg_path)).build_jobs == 0, "negative clamps to 0");

    { std::ofstream(cfg_path) << R"({})"; }
    check(load_app_config(cfg_path).build_jobs == 0, "missing key = automatic");

    fs::remove_all(dir, ec);
    if (g_failures == 0) std::printf("config_build_jobs: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
