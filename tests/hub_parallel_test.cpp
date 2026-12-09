// hub_parallel: parallel_for_index claims each index once, survives a throw
// in the work and a failed thread start, and stops claiming on cancel.

#include "hub/hub_parallel.hpp"

#include <atomic>
#include <cstdio>
#include <stdexcept>
#include <system_error>
#include <vector>

using namespace retcomm::hub;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

void throws_in_work() {
    std::vector<std::atomic<int>> seen(100);
    std::atomic<int> errors{0};
    auto r = parallel_for_index(
        100, 8,
        [&](size_t i) {
            ++seen[i];
            if (i % 20 == 3) throw std::runtime_error("boom");
        },
        nullptr, [&](size_t, const std::string&) { ++errors; });
    bool once = true;
    for (auto& s : seen) once = once && s.load() == 1;
    check(once, "each index seen exactly once");
    check(r.failed == 5 && errors.load() == 5, "5 failures reported");
    check(r.completed == 95 && r.not_started == 0, "95 completed, none left");
    check(r.start_error.empty(), "no start error");
}

void thread_start_fails() {
    int starts = 0;
    ParallelSpawn spawn = [&](std::function<void()> fn) {
        if (++starts == 3)
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        return std::thread(std::move(fn));
    };
    std::vector<std::atomic<int>> seen(50);
    auto r = parallel_for_index(50, 8, [&](size_t i) { ++seen[i]; }, nullptr, {}, spawn);
    bool once = true;
    for (auto& s : seen) once = once && s.load() == 1;
    check(!r.start_error.empty(), "start error reported");
    check(once && r.completed == 50, "remaining work still done once each");
    check(r.completed + r.failed + r.not_started == 50, "every index accounted for");
}

void cancel_stops_claims() {
    std::atomic<bool> cancel{false};
    std::atomic<int> ran{0};
    auto r = parallel_for_index(
        1000, 4,
        [&](size_t) {
            if (++ran == 10) cancel.store(true);
        },
        &cancel);
    check(r.not_started > 0, "cancel leaves indices not started");
    check(r.completed == static_cast<size_t>(ran.load()), "claimed indices finish");
    check(r.completed + r.not_started == 1000, "every index accounted for");
}

void edge_cases() {
    auto r0 = parallel_for_index(0, 8, [](size_t) {});
    check(r0.completed == 0 && r0.not_started == 0, "zero items");
    std::atomic<int> n{0};
    auto r1 = parallel_for_index(3, 0, [&](size_t) { ++n; });
    check(r1.completed == 3 && n.load() == 3, "zero workers runs on the caller");
}

} // namespace

int main() {
    throws_in_work();
    thread_start_fails();
    cancel_stops_claims();
    edge_cases();
    if (g_failures == 0) std::printf("hub_parallel: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
