#pragma once

#include "ClipboardFileProtocol.h"

#include <deque>
#include <map>
#include <mutex>

namespace ClipboardFiles {

class SourceSession {
public:
    static constexpr size_t HistoryLimit = SharedHistoryLimit;
    static constexpr size_t TaskLimit = 4;

    // The candidate is collected under the Windows session's user identity.
    HRESULT Offer(Candidate candidate, Wire::Packet& response);
    std::vector<Wire::Packet> Offers() const;
    Wire::Packet Begin(uint64_t offer, uint64_t task);
    Wire::Packet Read(const Wire::Packet& request);
    void Cancel(uint64_t task);
    void Close();

private:
    struct Entry {
        Wire::Packet summary;
        std::shared_ptr<Candidate> candidate;
    };

    struct Task {
        std::shared_ptr<Source> source;
        uint32_t lastRequest = 0;
        bool reading = false;
    };

    mutable std::mutex mutex_;
    std::deque<Entry> offers_;
    std::map<uint64_t, Task> tasks_;
    uint64_t lastOffer_ = 0;
    uint64_t lastTask_ = 0;
    bool closed_ = false;
};

}
