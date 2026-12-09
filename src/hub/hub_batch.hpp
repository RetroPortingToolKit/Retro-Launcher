#pragma once

// Install batches ("Install ready games"): which titles a batch holds and how
// each one ended. Pure bookkeeping, no window and no job thread, so it is unit
// tested on its own (tests/hub_batch_test.cpp). HubModel keeps the batches
// under its `mu` and runs each member as an ordinary queued Install job.

#include <algorithm>
#include <deque>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace retcomm::hub {

enum class BatchState {
    Waiting,   // queued, not started
    Running,   // its Install job is running
    Installed,
    Failed,    // reason says why
    Skipped,   // reason says why (nothing was touched)
    Cancelled, // removed from the queue before it started
    NotAdded,  // already queued or running when the batch was made
};

const char* batch_state_name(BatchState s);

struct BatchMember {
    std::string id;
    BatchState state = BatchState::Waiting;
    std::string reason;
};

struct InstallBatch {
    int id = 0;
    std::filesystem::path apps_dir; // every member installs here
    std::vector<BatchMember> members;

    BatchMember* find(const std::string& title_id);
    // Sets a member's outcome; false when the title is not a member.
    bool set(const std::string& title_id, BatchState s, std::string reason = {});
    size_t count(BatchState s) const;
    // No member waiting or running.
    bool finished() const;
    // "installed 4, failed 1 (x: ROM missing), ..." for the log and the toast.
    std::string summary() const;
};

// Adds `ids` to `b`: a title for which `busy(id)` is true (already queued or
// running) becomes NotAdded, every other one Waiting. Returns the ids to queue.
std::vector<std::string> plan_batch_members(InstallBatch& b, const std::vector<std::string>& ids,
                                            const std::function<bool(const std::string&)>& busy);

// Removes the queued jobs of batch `batch_id` from `queue` (any type with
// `batch_id` and `title_id`) and returns their title ids. Other jobs stay.
template <class Q>
std::vector<std::string> remove_batch_jobs(std::deque<Q>& queue, int batch_id) {
    std::vector<std::string> removed;
    if (batch_id == 0) return removed;
    for (const auto& q : queue)
        if (q.batch_id == batch_id) removed.push_back(q.title_id);
    queue.erase(std::remove_if(queue.begin(), queue.end(),
                               [&](const Q& q) { return q.batch_id == batch_id; }),
                queue.end());
    return removed;
}

} // namespace retcomm::hub
