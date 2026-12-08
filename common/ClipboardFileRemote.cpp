#include "ClipboardFileRemote.h"
#include "ClipboardFileSession.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

namespace ClipboardFiles {
namespace {

constexpr HRESULT Disconnected = HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
constexpr HRESULT Cancelled = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
constexpr HRESULT Timeout = HRESULT_FROM_WIN32(ERROR_TIMEOUT);

}

class RemoteSession::RemoteFile final : public Source {
public:
    RemoteFile(std::shared_ptr<RemoteSession> owner, std::shared_ptr<Task> task)
        : owner_(std::move(owner)), task_(std::move(task)) {}
    ~RemoteFile() override { Cancel(); }

    const std::vector<Descriptor>& Files() const override { return task_->files; }
    HRESULT ReadAt(size_t index, uint64_t offset, void* buffer, DWORD length, DWORD& count) override
    {
        return owner_->Read(*task_, index, offset, buffer, length, count);
    }
    void Cancel() override { owner_->Cancel(*task_); }
    HRESULT FinishMove() override { return owner_->FinishMove(*task_); }

private:
    std::shared_ptr<RemoteSession> owner_;
    std::shared_ptr<Task> task_;
};

std::shared_ptr<RemoteSession> RemoteSession::Attach(Send send)
{
    return std::shared_ptr<RemoteSession>(new RemoteSession(std::move(send)));
}

void RemoteSession::Receive(Wire::Packet packet)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_)
        return;
    if (packet.command == Wire::Command::PasteReady || packet.command == Wire::Command::PasteRead ||
        packet.command == Wire::Command::PasteEnd) {
        const auto found = pastes_.find(packet.task);
        if (found == pastes_.end() || found->second->finished)
            return;
        auto& paste = *found->second;
        if (packet.command == Wire::Command::PasteReady && !paste.running) {
            paste.prepared = true;
        }
        else if (packet.command == Wire::Command::PasteRead && paste.running &&
            packet.request > paste.lastRequest && !paste.read.task) {
            paste.lastRequest = packet.request;
            paste.read = std::move(packet);
        }
        else if (packet.command == Wire::Command::PasteEnd) {
            paste.status = packet.error;
            paste.finished = true;
        }
        ready_.notify_all();
        return;
    }
    if (packet.command == Wire::Command::Offer || packet.command == Wire::Command::NativeOffer) {
        static std::atomic<uint64_t> nextOrder{0};
        auto position = std::lower_bound(offers_.begin(), offers_.end(), packet.offer,
            [](const ReceivedOffer& entry, uint64_t id) { return entry.packet.offer < id; });
        if (position == offers_.end() || position->packet.offer != packet.offer)
            offers_.insert(position, {std::move(packet), nextOrder.fetch_add(1, std::memory_order_relaxed) + 1});
        if (offers_.size() > SourceSession::HistoryLimit)
            offers_.pop_front();
        return;
    }
    if (packet.command == Wire::Command::OfferRemoved) {
        RemoveOffer(packet.offer);
        return;
    }
    const auto found = tasks_.find(packet.task);
    if (found == tasks_.end() || found->second->status != E_PENDING)
        return;
    auto& task = *found->second;
    if (task.finishingMove && packet.command == Wire::Command::MoveEnd) {
        task.status = packet.error == E_PENDING ? E_FAIL : packet.error;
        if (task.status == S_OK)
            RemoveOffer(task.moveOffer);
    }
    else if (!task.finishingMove && packet.command == Wire::Command::Manifest && task.request == 0) {
        task.files = std::move(packet.files);
        task.status = S_OK;
    }
    else if (!task.finishingMove && packet.command == Wire::Command::Data && task.request != 0 && task.request == packet.request) {
        task.chunk = std::move(packet.bytes);
        task.status = S_OK;
    }
    else if (!task.finishingMove && packet.command == Wire::Command::Failed && task.request == packet.request) {
        task.status = packet.error == E_PENDING ? E_FAIL : packet.error;
    }
    ready_.notify_all();
}

bool RemoteSession::Transmit(const Wire::Packet& packet)
{
    std::lock_guard<std::mutex> send(sendMutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_)
            return false;
    }
    try {
        return send_ && send_(packet);
    }
    catch (...) {
        return false;
    }
}

bool RemoteSession::Refresh()
{
    return Transmit(Wire::Packet{});
}

bool RemoteSession::PublishClipboard(uint32_t version, uint32_t expected, uint32_t pending,
    const std::shared_ptr<const NativeClipboardData>& content)
{
    Wire::Packet packet;
    packet.command = Wire::Command::WorkspacePublish;
    packet.request = version;
    packet.destination = expected;
    packet.length = pending;
    if (content)
        packet.nativeContent = *content;
    return Transmit(packet);
}

void RemoteSession::RemoveOffer(uint64_t id)
{
    offers_.erase(std::remove_if(offers_.begin(), offers_.end(), [id](const ReceivedOffer& offer) {
        return offer.packet.offer == id;
    }), offers_.end());
}

std::vector<Wire::Packet> RemoteSession::Offers() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Wire::Packet> packets;
    packets.reserve(offers_.size());
    for (const auto& offer : offers_)
        packets.push_back(offer.packet);
    return packets;
}

std::vector<RemoteSession::ReceivedOffer> RemoteSession::ReceivedOffers() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return {offers_.begin(), offers_.end()};
}

void RemoteSession::EnablePaste(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    pasteEnabled_ = enabled;
}

bool RemoteSession::CanPaste() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_ && pasteEnabled_;
}

bool RemoteSession::IsConnected() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_;
}

void RemoteSession::EnableMove(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    moveEnabled_ = enabled;
}

bool RemoteSession::CanMove() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_ && moveEnabled_;
}

HRESULT RemoteSession::Bind(uint64_t id, std::vector<Descriptor> files, std::shared_ptr<Source>& source)
{
    source.reset();
    if (!id || files.empty() || files.size() > MaxFileDescriptors)
        return E_INVALIDARG;
    std::shared_ptr<Task> task;
    try {
        task = std::make_shared<Task>();
        task->id = id;
        task->files = std::move(files);
        task->status = S_OK;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_)
                return Disconnected;
            if (tasks_.size() >= SourceSession::TaskLimit || !tasks_.emplace(id, task).second)
                return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
        source = std::make_shared<RemoteFile>(shared_from_this(), task);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        if (task)
            Cancel(*task);
        return E_OUTOFMEMORY;
    }
}

HRESULT RemoteSession::PasteFrom(const std::shared_ptr<RemoteSession>& from, uint64_t offer,
    const std::function<bool()>& cancelled, const std::function<void(DWORD)>& supplied,
    uint64_t destination, bool move, const std::function<bool()>& beginMove)
{
    if (!from || from.get() == this || !offer)
        return E_INVALIDARG;
    if (move && (!destination || !from->CanMove()))
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    std::shared_ptr<PasteJob> job;
    try {
        job = std::make_shared<PasteJob>();
        Wire::Packet prepare;
        prepare.command = destination ? Wire::Command::PastePrepareTo : Wire::Command::PastePrepare;
        prepare.destination = destination;
        bool sent;
        {
            std::lock_guard<std::mutex> send(sendMutex_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!connected_)
                    return Disconnected;
                if (!pasteEnabled_)
                    return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
                if (pastes_.size() >= SourceSession::TaskLimit)
                    return HRESULT_FROM_WIN32(ERROR_BUSY);
                if (lastPaste_ == UINT64_MAX)
                    return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
                job->id = ++lastPaste_;
                prepare.task = job->id;
                pastes_.emplace(job->id, job);
            }
            sent = send_ && send_(prepare);
        }
        HRESULT status = sent ? S_OK : Disconnected;
        if (SUCCEEDED(status)) {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (!job->prepared && !job->finished && !cancelled() && std::chrono::steady_clock::now() < deadline)
                ready_.wait_for(lock, std::chrono::milliseconds(100));
            if (job->finished)
                status = job->status == S_OK ? E_UNEXPECTED : job->status;
            else if (cancelled())
                status = Cancelled;
            else if (!job->prepared)
                status = Timeout;
        }
        std::shared_ptr<Source> source;
        if (SUCCEEDED(status))
            status = from->Open(offer, source, [cancelled, job] {
                return job->finished.load() || cancelled();
            }, move);
        if (SUCCEEDED(status) && cancelled())
            status = Cancelled;
        if (SUCCEEDED(status)) {
            Wire::Packet start;
            start.command = Wire::Command::PasteStart;
            start.task = job->id;
            start.files = source->Files();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (job->finished)
                    status = job->status == S_OK ? E_UNEXPECTED : job->status;
                else
                    job->running = true;
            }
            if (SUCCEEDED(status))
                status = Transmit(start) ? RelayPaste(*job, *source, cancelled, supplied) : Disconnected;
        }
        EndPaste(*job, FAILED(status));
        if (move && status == S_OK) {
            const bool authorized = beginMove ? beginMove() : !cancelled();
            if (!authorized || source->FinishMove() != S_OK)
                return MoveIncomplete;
        }
        return status;
    }
    catch (const std::bad_alloc&) {
        if (job)
            EndPaste(*job, true);
        return E_OUTOFMEMORY;
    }
    catch (...) {
        if (job)
            EndPaste(*job, true);
        return E_FAIL;
    }
}

HRESULT RemoteSession::RelayPaste(PasteJob& job, Source& source, const std::function<bool()>& cancelled,
    const std::function<void(DWORD)>& supplied)
{
    while (!cancelled()) {
        Wire::Packet request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait_for(lock, std::chrono::milliseconds(100),
                [&job] { return job.finished || job.read.task != 0; });
            if (job.finished)
                return job.status;
            if (!job.read.task)
                continue;
            request = std::move(job.read);
            job.read = {};
        }
        Wire::Packet response;
        response.command = Wire::Command::PasteData;
        response.task = job.id;
        response.request = request.request;
        response.bytes.resize(request.length);
        DWORD count = 0;
        const HRESULT status = source.ReadAt(request.file, request.offset, response.bytes.data(), request.length, count);
        if (cancelled())
            return Cancelled;
        if (job.finished.load()) {
            std::lock_guard<std::mutex> lock(mutex_);
            return job.status;
        }
        if (FAILED(status) || count != request.length) {
            response.command = Wire::Command::PasteError;
            response.error = FAILED(status) ? status : STG_E_READFAULT;
            response.bytes.clear();
        }
        if (!Transmit(response)) {
            std::lock_guard<std::mutex> lock(mutex_);
            return job.finished ? job.status : Disconnected;
        }
        if (supplied && response.command == Wire::Command::PasteData)
            supplied(count);
    }
    return Cancelled;
}

void RemoteSession::EndPaste(PasteJob& job, bool notifyPeer)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pastes_.erase(job.id) || job.finished)
            return;
    }
    if (notifyPeer) {
        Wire::Packet cancel;
        cancel.command = Wire::Command::PasteCancel;
        cancel.task = job.id;
        Transmit(cancel);
    }
}

HRESULT RemoteSession::Open(uint64_t offer, std::shared_ptr<Source>& source, const std::function<bool()>& cancelled, bool move)
{
    source.reset();
    std::shared_ptr<Task> task;
    try {
        if (cancelled && cancelled())
            return Cancelled;
        task = std::make_shared<Task>();
        task->cancelled = cancelled;
        Wire::Packet packet;
        packet.command = move ? Wire::Command::BeginMove : Wire::Command::Begin;
        packet.offer = offer;
        bool sent = false;
        {
            // Assign and send task IDs in order, including concurrent confirmations.
            std::lock_guard<std::mutex> send(sendMutex_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!connected_)
                    return Disconnected;
                if (tasks_.size() >= SourceSession::TaskLimit)
                    return HRESULT_FROM_WIN32(ERROR_BUSY);
                if (lastTask_ == UINT64_MAX)
                    return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
                const auto found = std::find_if(offers_.begin(), offers_.end(), [offer](const ReceivedOffer& current) {
                    return current.packet.offer == offer;
                });
                if (found == offers_.end())
                    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
                if (move && (!moveEnabled_ || !found->packet.cut))
                    return E_ACCESSDENIED;
                packet.task = ++lastTask_;
                task->id = packet.task;
                task->moveOffer = move ? offer : 0;
                tasks_.emplace(task->id, task);
            }
            sent = send_ && send_(packet);
        }
        const HRESULT status = sent ? Wait(*task) : Disconnected;
        if (FAILED(status)) {
            Cancel(*task);
            return status;
        }
        source = std::make_shared<RemoteFile>(shared_from_this(), task);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        if (task)
            Cancel(*task);
        return E_OUTOFMEMORY;
    }
    catch (...) {
        if (task)
            Cancel(*task);
        return E_FAIL;
    }
}

HRESULT RemoteSession::Wait(Task& task, int seconds)
{
    std::unique_lock<std::mutex> lock(mutex_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    const auto hasResponse = [&task] { return task.status != E_PENDING; };
    if (!task.cancelled) {
        if (!ready_.wait_until(lock, deadline, hasResponse))
            return Timeout;
        return task.status;
    }
    while (!hasResponse()) {
        lock.unlock();
        const bool stop = task.cancelled();
        lock.lock();
        if (stop)
            return Cancelled;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return hasResponse() ? task.status : Timeout;
        ready_.wait_until(lock, (std::min)(deadline, now + std::chrono::milliseconds(100)), hasResponse);
    }
    return task.status;
}

HRESULT RemoteSession::Read(Task& task, size_t index, uint64_t offset, void* buffer, DWORD length, DWORD& count)
{
    count = 0;
    if (index >= task.files.size() || task.files[index].directory || length > MaxReadBytes)
        return E_INVALIDARG;
    if (length && !buffer)
        return E_POINTER;
    const auto size = task.files[index].size;
    const auto requested = offset >= size ? 0 : static_cast<DWORD>(
        (std::min)(size - offset, uint64_t((std::min)(length, Wire::ChunkBytes))));
    std::lock_guard<std::mutex> read(task.readMutex);
    Wire::Packet packet;
    packet.command = Wire::Command::Read;
    packet.task = task.id;
    packet.file = static_cast<uint32_t>(index);
    packet.offset = offset;
    packet.length = requested;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_)
            return Disconnected;
        if (!tasks_.count(task.id))
            return Cancelled;
        if (task.finishingMove)
            return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
        if (!requested)
            return S_OK;
        if (task.request == UINT32_MAX)
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        packet.request = ++task.request;
        task.status = E_PENDING;
    }
    const HRESULT status = Transmit(packet) ? Wait(task) : Disconnected;
    if (FAILED(status)) {
        Cancel(task);
        return status;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (FAILED(task.status))
        return task.status;
    if (task.chunk.size() != requested)
        return STG_E_READFAULT;
    memcpy(buffer, task.chunk.data(), requested);
    task.chunk.clear();
    count = requested;
    return S_OK;
}

HRESULT RemoteSession::FinishMove(Task& task)
{
    std::lock_guard<std::mutex> read(task.readMutex);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_)
            return Disconnected;
        if (!moveEnabled_ || !task.moveOffer || task.finishingMove || !tasks_.count(task.id) || task.status != S_OK)
            return E_ACCESSDENIED;
        task.finishingMove = true;
        task.status = E_PENDING;
        // Once authorized, the source may already be moving. Wait for its acknowledgment.
        task.cancelled = {};
    }
    Wire::Packet packet;
    packet.command = Wire::Command::FinishMove;
    packet.task = task.id;
    return Transmit(packet) ? Wait(task, 60) : Disconnected;
}

void RemoteSession::Cancel(Task& task)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!tasks_.erase(task.id))
            return;
        task.status = Cancelled;
        ready_.notify_all();
    }
    Wire::Packet packet;
    packet.command = Wire::Command::Cancel;
    packet.task = task.id;
    Transmit(packet);
}

void RemoteSession::Disconnect()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connected_ = false;
        offers_.clear();
        for (auto& entry : tasks_)
            entry.second->status = Disconnected;
        tasks_.clear();
        for (auto& entry : pastes_) {
            if (!entry.second->finished) {
                entry.second->status = Disconnected;
                entry.second->finished = true;
            }
        }
        pastes_.clear();
        ready_.notify_all();
    }
    std::lock_guard<std::mutex> send(sendMutex_);
    send_ = nullptr;
}

}
