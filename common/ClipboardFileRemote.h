#pragma once

#include "ClipboardFileProtocol.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <utility>

namespace ClipboardFiles {

// The target committed, but removing the source could not be confirmed.
constexpr HRESULT MoveIncomplete = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x271);

class RemoteSession : public std::enable_shared_from_this<RemoteSession> {
public:
    using Send = std::function<bool(const Wire::Packet&)>;
    struct ReceivedOffer {
        Wire::Packet packet;
        uint64_t order;
    };
    static std::shared_ptr<RemoteSession> Attach(Send send);

    void Receive(Wire::Packet packet);
    bool Refresh();
    std::vector<Wire::Packet> Offers() const;
    std::vector<ReceivedOffer> ReceivedOffers() const;
    // Call from a worker, away from the window and transport receive threads.
    HRESULT Open(uint64_t offer, std::shared_ptr<Source>& source,
        const std::function<bool()>& cancelled = {}, bool move = false);
    HRESULT Bind(uint64_t task, std::vector<Descriptor> files, std::shared_ptr<Source>& source);
    void EnablePaste(bool enabled);
    bool CanPaste() const;
    void EnableMove(bool enabled);
    bool CanMove() const;
    bool IsConnected() const;
    bool PublishClipboard(uint32_t version, uint32_t expected, uint32_t pending,
        const std::shared_ptr<const NativeClipboardData>& content);
    // Runs on a worker. There is only one outstanding read per paste.
    HRESULT PasteFrom(const std::shared_ptr<RemoteSession>& source, uint64_t offer,
        const std::function<bool()>& cancelled, const std::function<void(DWORD)>& supplied = {},
        uint64_t destination = 0, bool move = false, const std::function<bool()>& beginMove = {});
    void Disconnect();

private:
    class RemoteFile;
    struct Task {
        std::mutex readMutex;
        uint64_t id = 0;
        uint64_t moveOffer = 0;
        bool finishingMove = false;
        uint32_t request = 0;
        HRESULT status = E_PENDING;
        std::vector<Descriptor> files;
        std::vector<BYTE> chunk;
        std::function<bool()> cancelled;
    };
    struct PasteJob {
        uint64_t id = 0;
        bool prepared = false;
        bool running = false;
        std::atomic<bool> finished{false};
        HRESULT status = E_PENDING;
        uint32_t lastRequest = 0;
        Wire::Packet read;
    };

    explicit RemoteSession(Send send) : send_(std::move(send)) {}
    bool Transmit(const Wire::Packet& packet);
    HRESULT Wait(Task& task, int seconds = 20);
    HRESULT Read(Task& task, size_t index, uint64_t offset, void* buffer, DWORD length, DWORD& count);
    void Cancel(Task& task);
    HRESULT FinishMove(Task& task);
    void RemoveOffer(uint64_t id);
    HRESULT RelayPaste(PasteJob& job, Source& source, const std::function<bool()>& cancelled,
        const std::function<void(DWORD)>& supplied);
    void EndPaste(PasteJob& job, bool notifyPeer);

    mutable std::mutex mutex_;
    std::mutex sendMutex_;
    std::condition_variable ready_;
    std::map<uint64_t, std::shared_ptr<Task>> tasks_;
    std::deque<ReceivedOffer> offers_;
    std::map<uint64_t, std::shared_ptr<PasteJob>> pastes_;
    uint64_t lastTask_ = 0;
    uint64_t lastPaste_ = 0;
    bool connected_ = true;
    bool pasteEnabled_ = false;
    bool moveEnabled_ = false;
    Send send_; // serialized so Disconnect can retire the transport callback
};

}
