#include "ClipboardFileSession.h"

#include <algorithm>
#include <utility>

namespace ClipboardFiles {
namespace {

Wire::Packet Failed(uint64_t task, uint32_t request, HRESULT error)
{
    Wire::Packet result;
    result.command = Wire::Command::Failed;
    result.task = task;
    result.request = request;
    result.error = error;
    return result;
}

}

HRESULT SourceSession::Offer(Candidate candidate, Wire::Packet& response, bool allowMove)
{
    if (candidate.files.empty() || candidate.files.size() > MaxClipboardPaths)
        return E_INVALIDARG;
    try {
        Wire::Packet offer;
        offer.command = Wire::Command::Offer;
        offer.cut = candidate.cut;
        offer.files.reserve(candidate.files.size());
        for (const auto& selected : candidate.files) {
            auto name = selected.path.substr(selected.path.find_last_of(L'\\') + 1);
            const auto& file = selected.identity;
            if (!IsDescriptorName(name) || file.size > INT64_MAX)
                return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
            offer.files.push_back({std::move(name), file.directory ? 0 : file.size, file.written, file.directory});
        }
        auto entry = std::make_shared<Candidate>(std::move(candidate));
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_)
            return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
        if (lastOffer_ == UINT64_MAX)
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        if (!offers_.empty() && entry->sequence && offers_.back().candidate->sequence) {
            const DWORD advance = entry->sequence - offers_.back().candidate->sequence;
            if (!advance || advance > UINT32_MAX / 2)
                return S_FALSE;
        }
        offer.offer = lastOffer_ + 1;
        offers_.push_back({offer, std::move(entry), allowMove && offer.cut});
        lastOffer_ = offer.offer;
        if (offers_.size() > HistoryLimit)
            offers_.pop_front();
        response = std::move(offer);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

std::vector<Wire::Packet> SourceSession::Offers() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Wire::Packet> result;
    result.reserve(offers_.size());
    for (const auto& offer : offers_)
        result.push_back(offer.summary);
    return result;
}

std::vector<Wire::Packet> SourceSession::RemoveOffers(const std::vector<std::wstring>& records)
{
    std::vector<Wire::Packet> result;
    if (records.empty())
        return result;
    std::lock_guard<std::mutex> lock(mutex_);
    result.reserve(offers_.size());
    for (auto entry = offers_.begin(); entry != offers_.end();) {
        const auto& record = entry->candidate->sharedRecord;
        if (record.empty() || std::find(records.begin(), records.end(), record) == records.end()) {
            ++entry;
            continue;
        }
        Wire::Packet removed;
        removed.command = Wire::Command::OfferRemoved;
        removed.offer = entry->summary.offer;
        result.push_back(std::move(removed));
        entry = offers_.erase(entry);
    }
    return result;
}

Wire::Packet SourceSession::Begin(uint64_t offer, uint64_t task, bool move)
{
    try {
        std::shared_ptr<Candidate> candidate;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_ || task <= lastTask_)
                return Failed(task, 0, E_ACCESSDENIED);
            if (tasks_.size() == TaskLimit)
                return Failed(task, 0, HRESULT_FROM_WIN32(ERROR_BUSY));
            for (const auto& entry : offers_) {
                if (entry.summary.offer == offer) {
                    if (move && !entry.allowMove)
                        return Failed(task, 0, E_ACCESSDENIED);
                    candidate = entry.candidate;
                    break;
                }
            }
            if (!candidate)
                return Failed(task, 0, HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
            tasks_.emplace(task, Task{});
            lastTask_ = task;
        }

        std::shared_ptr<Source> source;
        const HRESULT status = OpenSource(*candidate, source, move);
        if (FAILED(status)) {
            Cancel(task);
            return Failed(task, 0, status);
        }
        Wire::Packet response;
        response.command = Wire::Command::Manifest;
        response.task = task;
        response.files = source->Files();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto entry = tasks_.find(task);
            if (entry == tasks_.end())
                return Failed(task, 0, HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
            if (move) {
                entry->second.offer = offer;
                entry->second.supplied.resize(response.files.size());
                entry->second.sharedRecord = candidate->sharedRecord;
            }
            entry->second.source = std::move(source);
        }
        return response;
    }
    catch (const std::bad_alloc&) {
        Cancel(task);
        return Failed(task, 0, E_OUTOFMEMORY);
    }
}

Wire::Packet SourceSession::Read(const Wire::Packet& request)
{
    std::shared_ptr<Source> source;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto entry = tasks_.find(request.task);
        if (closed_ || entry == tasks_.end() || !entry->second.source ||
            request.request <= entry->second.lastRequest)
            return Failed(request.task, request.request, E_ACCESSDENIED);
        if (entry->second.reading)
            return Failed(request.task, request.request, HRESULT_FROM_WIN32(ERROR_BUSY));
        if (!request.length || request.length > Wire::ChunkBytes || request.offset > INT64_MAX)
            return Failed(request.task, request.request, E_INVALIDARG);
        source = entry->second.source;
        if (request.file >= source->Files().size() || source->Files()[request.file].directory)
            return Failed(request.task, request.request, E_INVALIDARG);
        if (entry->second.offer && request.offset != entry->second.supplied[request.file])
            return Failed(request.task, request.request, E_INVALIDARG);
        entry->second.reading = true;
        entry->second.lastRequest = request.request;
    }

    Wire::Packet response;
    response.command = Wire::Command::Data;
    response.task = request.task;
    response.request = request.request;
    HRESULT status = S_OK;
    try {
        response.bytes.resize(request.length);
        DWORD count = 0;
        status = source->ReadAt(request.file, request.offset, response.bytes.data(), request.length, count);
        if (SUCCEEDED(status))
            response.bytes.resize(count);
    }
    catch (const std::bad_alloc&) {
        status = E_OUTOFMEMORY;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto entry = tasks_.find(request.task);
        if (entry == tasks_.end())
            return Failed(request.task, request.request, HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
        if (entry->second.offer && SUCCEEDED(status))
            entry->second.supplied[request.file] += response.bytes.size();
        entry->second.reading = false;
    }
    if (FAILED(status))
        return Failed(request.task, request.request, status);
    return response;
}

Wire::Packet SourceSession::FinishMove(uint64_t task, std::wstring* completedRecord)
{
    if (completedRecord)
        completedRecord->clear();
    Wire::Packet result;
    result.command = Wire::Command::MoveEnd;
    result.task = task;
    result.error = E_ACCESSDENIED;
    std::shared_ptr<Source> source;
    std::wstring sharedRecord;
    uint64_t offer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto entry = tasks_.find(task);
        if (closed_ || entry == tasks_.end() || !entry->second.offer || !entry->second.source || entry->second.reading)
            return result;
        const auto& files = entry->second.source->Files();
        const auto& supplied = entry->second.supplied;
        for (size_t i = 0; i < files.size(); ++i) {
            if (!files[i].directory && supplied[i] != files[i].size)
                return result;
        }
        offer = entry->second.offer;
        sharedRecord = std::move(entry->second.sharedRecord);
        source = std::move(entry->second.source);
        tasks_.erase(entry);
    }
    result.error = source->FinishMove();
    if (result.error == S_OK) {
        if (completedRecord)
            *completedRecord = std::move(sharedRecord);
        std::lock_guard<std::mutex> lock(mutex_);
        offers_.erase(std::remove_if(offers_.begin(), offers_.end(), [offer](const Entry& item) {
            return item.summary.offer == offer;
        }), offers_.end());
    }
    return result;
}

void SourceSession::Cancel(uint64_t task)
{
    std::shared_ptr<Source> source;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto entry = tasks_.find(task);
        if (entry == tasks_.end())
            return;
        source = std::move(entry->second.source);
        tasks_.erase(entry);
    }
    if (source)
        source->Cancel();
}

void SourceSession::Close()
{
    std::map<uint64_t, Task> tasks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
        offers_.clear();
        tasks.swap(tasks_);
    }
    for (const auto& entry : tasks) {
        if (entry.second.source)
            entry.second.source->Cancel();
    }
}

}
