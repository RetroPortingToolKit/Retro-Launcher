#include "hub/hub_batch.hpp"

#include <sstream>

namespace retcomm::hub {

const char* batch_state_name(BatchState s) {
    switch (s) {
    case BatchState::Waiting: return "waiting";
    case BatchState::Running: return "running";
    case BatchState::Installed: return "installed";
    case BatchState::Failed: return "failed";
    case BatchState::Skipped: return "skipped";
    case BatchState::Cancelled: return "cancelled";
    case BatchState::NotAdded: return "not added";
    }
    return "?";
}

BatchMember* InstallBatch::find(const std::string& title_id) {
    for (auto& m : members)
        if (m.id == title_id) return &m;
    return nullptr;
}

bool InstallBatch::set(const std::string& title_id, BatchState s, std::string reason) {
    BatchMember* m = find(title_id);
    if (!m) return false;
    m->state = s;
    m->reason = std::move(reason);
    return true;
}

size_t InstallBatch::count(BatchState s) const {
    return static_cast<size_t>(std::count_if(members.begin(), members.end(),
                                             [&](const BatchMember& m) { return m.state == s; }));
}

bool InstallBatch::finished() const {
    return count(BatchState::Waiting) == 0 && count(BatchState::Running) == 0;
}

std::string InstallBatch::summary() const {
    std::ostringstream out;
    bool first = true;
    for (BatchState s : {BatchState::Installed, BatchState::Failed, BatchState::Skipped,
                         BatchState::Cancelled, BatchState::NotAdded, BatchState::Waiting,
                         BatchState::Running}) {
        const size_t n = count(s);
        if (n == 0) continue;
        out << (first ? "" : ", ") << batch_state_name(s) << ' ' << n;
        first = false;
        if (s == BatchState::Installed || s == BatchState::Waiting || s == BatchState::Running)
            continue;
        out << " (";
        bool f2 = true;
        for (const auto& m : members) {
            if (m.state != s) continue;
            out << (f2 ? "" : "; ") << m.id;
            if (!m.reason.empty()) out << ": " << m.reason;
            f2 = false;
        }
        out << ')';
    }
    return first ? std::string("empty") : out.str();
}

std::vector<std::string> plan_batch_members(InstallBatch& b, const std::vector<std::string>& ids,
                                            const std::function<bool(const std::string&)>& busy) {
    std::vector<std::string> to_queue;
    for (const auto& id : ids) {
        if (id.empty() || b.find(id)) continue;
        BatchMember m;
        m.id = id;
        if (busy && busy(id)) {
            m.state = BatchState::NotAdded;
            m.reason = "already queued or running";
        } else {
            to_queue.push_back(id);
        }
        b.members.push_back(std::move(m));
    }
    return to_queue;
}

} // namespace retcomm::hub
