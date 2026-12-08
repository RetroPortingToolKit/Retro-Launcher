#pragma once

// parallel_for_index: run fn(i) for i in [0, total) on a few threads.
//
// - Each index is claimed by exactly one worker (an atomic counter).
// - A throw inside fn is caught in the worker and counted as that index's
//   failure; it never reaches std::terminate.
// - `cancel`, when set, stops new claims; an index already claimed finishes.
// - The caller's thread is one of the workers. If starting a helper thread
//   fails, the helpers already started are joined and the caller still works
//   through the remaining indices; the failure is reported in start_error.
// - Every started thread is joined before the function returns, on every path.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace retcomm::hub {

struct ParallelForResult {
    size_t completed = 0;   // fn returned
    size_t failed = 0;      // fn threw
    size_t not_started = 0; // never claimed (cancelled)
    std::string start_error; // a helper thread could not be started
};

using ParallelSpawn = std::function<std::thread(std::function<void()>)>;

inline ParallelForResult parallel_for_index(
    size_t total, size_t workers, const std::function<void(size_t)>& fn,
    const std::atomic<bool>* cancel = nullptr,
    const std::function<void(size_t, const std::string&)>& on_error = {},
    const ParallelSpawn& spawn = {}) {
    std::atomic<size_t> next{0}, completed{0}, failed{0};
    auto report = [&](size_t i, const std::string& what) {
        ++failed;
        if (!on_error) return;
        try {
            on_error(i, what);
        } catch (...) {
        }
    };
    std::function<void()> run = [&] {
        for (;;) {
            if (cancel && cancel->load()) return;
            const size_t i = next.fetch_add(1);
            if (i >= total) return;
            try {
                fn(i);
                ++completed;
            } catch (const std::exception& e) {
                report(i, e.what());
            } catch (...) {
                report(i, "unknown error");
            }
        }
    };

    ParallelForResult r;
    std::vector<std::thread> pool;
    struct Joiner {
        std::vector<std::thread>& threads;
        ~Joiner() {
            for (auto& t : threads)
                if (t.joinable()) t.join();
        }
    } joiner{pool};

    const size_t n = std::max<size_t>(1, std::min(workers, total));
    try {
        pool.reserve(n);
        for (size_t w = 1; w < n; ++w) pool.push_back(spawn ? spawn(run) : std::thread(run));
    } catch (const std::exception& e) {
        r.start_error = e.what();
    } catch (...) {
        r.start_error = "thread start failed";
    }
    run();
    for (auto& t : pool)
        if (t.joinable()) t.join();

    r.completed = completed.load();
    r.failed = failed.load();
    r.not_started = total - r.completed - r.failed;
    return r;
}

} // namespace retcomm::hub
