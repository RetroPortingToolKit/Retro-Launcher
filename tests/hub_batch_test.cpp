// hub_batch: install batch membership, cancel, outcomes and the summary line.

#include "hub/hub_batch.hpp"

#include <cstdio>
#include <deque>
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

struct FakeJob {
    int kind; // 1 install, 2 update, 3 scan
    std::string title_id;
    int batch_id = 0;
};

void membership() {
    InstallBatch b;
    b.id = 7;
    auto q = plan_batch_members(b, {"a", "b", "c", "d", "e", "a"},
                                [](const std::string& id) { return id == "c"; });
    check(q.size() == 4, "4 queued");
    check(b.members.size() == 5, "5 members (duplicate id ignored)");
    check(b.find("c") && b.find("c")->state == BatchState::NotAdded, "busy title is not added");
    check(b.count(BatchState::Waiting) == 4, "4 waiting");
    check(!b.finished(), "not finished while waiting");
}

void cancel_keeps_other_jobs() {
    InstallBatch b;
    b.id = 3;
    plan_batch_members(b, {"r", "w1", "w2", "w3"}, {});
    std::deque<FakeJob> queue{{3, "", 0}, {1, "w1", 3}, {2, "u", 0}, {1, "w2", 3}, {1, "w3", 3}};
    b.set("r", BatchState::Running); // "r" was popped and is running
    const auto removed = remove_batch_jobs(queue, 3);
    for (const auto& id : removed) b.set(id, BatchState::Cancelled, "cancelled");
    check(removed.size() == 3, "3 waiting members removed");
    check(queue.size() == 2 && queue[0].kind == 3 && queue[1].kind == 2, "scan and update stay queued");
    check(b.find("r")->state == BatchState::Running, "running member keeps running");
    check(b.count(BatchState::Cancelled) == 3, "3 cancelled");
    check(remove_batch_jobs(queue, 0).empty(), "batch 0 removes nothing");
}

void outcomes_and_summary() {
    InstallBatch b;
    b.id = 1;
    plan_batch_members(b, {"x", "y", "z"}, {});
    b.set("x", BatchState::Installed);
    b.set("y", BatchState::Failed, "error: boom"); // a throw in the job
    check(!b.finished(), "z still waiting");
    b.set("z", BatchState::Skipped, "data in another location");
    check(b.finished(), "finished");
    check(!b.set("nope", BatchState::Installed), "non-member is refused");
    const std::string s = b.summary();
    check(s == "installed 1, failed 1 (y: error: boom), skipped 1 (z: data in another location)",
          "summary text");
}

} // namespace

int main() {
    membership();
    cancel_keeps_other_jobs();
    outcomes_and_summary();
    if (g_failures == 0) std::printf("hub_batch: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
