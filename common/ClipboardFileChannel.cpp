#include "ClipboardFileChannel.h"
#include <ws2tcpip.h>
#include <bcrypt.h>
#include <algorithm>
#include <cstring>
#include <map>

#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ws2_32.lib")
#endif

namespace ClipboardFiles::Channel {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto NoDeadline = (Clock::time_point::max)();
constexpr auto HandshakeTimeout = std::chrono::seconds(5);
constexpr auto InvitationTimeout = std::chrono::seconds(10);
constexpr auto FrameTimeout = std::chrono::seconds(5);
constexpr BYTE Accepted = 1;

struct SocketOwner {
    SOCKET value;
    ~SocketOwner() { if (value != INVALID_SOCKET) closesocket(value); }
    std::shared_ptr<Connection> Share()
    {
        auto result = std::make_shared<Connection>(value);
        value = INVALID_SOCKET;
        return result;
    }
};

std::mutex registryLock;
std::map<Ticket, std::weak_ptr<Invitation>> registry;

bool SameEndpoint(const sockaddr_storage& a, const sockaddr_storage& b, bool matchPort)
{
    if (a.ss_family != b.ss_family)
        return false;
    if (a.ss_family == AF_INET) {
        const auto& left = reinterpret_cast<const sockaddr_in&>(a);
        const auto& right = reinterpret_cast<const sockaddr_in&>(b);
        return left.sin_addr.s_addr == right.sin_addr.s_addr && (!matchPort || left.sin_port == right.sin_port);
    }
    if (a.ss_family == AF_INET6) {
        const auto& left = reinterpret_cast<const sockaddr_in6&>(a);
        const auto& right = reinterpret_cast<const sockaddr_in6&>(b);
        return left.sin6_scope_id == right.sin6_scope_id && (!matchPort || left.sin6_port == right.sin6_port) &&
            std::memcmp(&left.sin6_addr, &right.sin6_addr, sizeof(left.sin6_addr)) == 0;
    }
    return false;
}

bool Select(SOCKET socket, bool write, Clock::time_point deadline, bool connecting = false)
{
    fd_set io, errors;
    FD_ZERO(&io);
    FD_ZERO(&errors);
    FD_SET(socket, &io);
    if (connecting)
        FD_SET(socket, &errors);
    timeval timeout{};
    if (deadline != NoDeadline) {
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - Clock::now()).count();
        if (remaining <= 0)
            return false;
        timeout.tv_sec = static_cast<long>(remaining / 1000000);
        timeout.tv_usec = static_cast<long>(remaining % 1000000);
    }
    return select(0, write ? nullptr : &io, write ? &io : nullptr, connecting ? &errors : nullptr,
        deadline == NoDeadline ? nullptr : &timeout) > 0;
}

bool Write(SOCKET socket, const void* bytes, size_t length, Clock::time_point deadline)
{
    auto next = static_cast<const char*>(bytes);
    while (length) {
        if (Clock::now() >= deadline)
            return false;
        const int count = send(socket, next, static_cast<int>(length), 0);
        if (count > 0) {
            next += count;
            length -= count;
        }
        else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK || !Select(socket, true, deadline))
            return false;
    }
    return true;
}

bool Read(SOCKET socket, void* bytes, size_t length, Clock::time_point deadline)
{
    auto next = static_cast<char*>(bytes);
    while (length) {
        if (Clock::now() >= deadline)
            return false;
        const int count = recv(socket, next, static_cast<int>(length), 0);
        if (count > 0) {
            next += count;
            length -= count;
        }
        else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK || !Select(socket, false, deadline))
            return false;
    }
    return true;
}

bool Configure(SOCKET socket)
{
    u_long nonblocking = 1;
    const int enabled = 1;
    return ioctlsocket(socket, FIONBIO, &nonblocking) == 0 &&
        setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof(enabled)) == 0;
}

void Unregister(const Ticket& key)
{
    std::lock_guard<std::mutex> lock(registryLock);
    registry.erase(key);
}

}

Connection::~Connection()
{
    Stop();
    closesocket(socket_);
}

void Connection::Stop()
{
    if (!stopped_.exchange(true))
        shutdown(socket_, SD_BOTH);
}

bool Connection::Send(const Wire::Packet& packet)
{
    if (packet.command != Wire::Command::Data && packet.command != Wire::Command::PasteData)
        return false;
    std::vector<BYTE> frame;
    if (!Wire::Encode(packet, frame))
        return false;
    std::lock_guard<std::mutex> lock(writer_);
    if (stopped_ || !Write(socket_, frame.data(), frame.size(), Clock::now() + FrameTimeout)) {
        Stop();
        return false;
    }
    return true;
}

bool Connection::Receive(Wire::Command command, Wire::Packet& packet)
{
    if (!stopped_ && Select(socket_, false, NoDeadline)) {
        const auto deadline = Clock::now() + FrameTimeout;
        BYTE bytes[Wire::HeaderBytes];
        Wire::Header header;
        if (Read(socket_, bytes, sizeof(bytes), deadline) && Wire::ReadHeader(bytes, header) &&
            (command == Wire::Command::Data || command == Wire::Command::PasteData) && header.command == command) {
            try {
                std::vector<BYTE> body(header.bodySize);
                if (Read(socket_, body.data(), body.size(), deadline) && Wire::Decode(header, body, packet))
                    return true;
            }
            catch (const std::bad_alloc&) {
            }
        }
    }
    Stop();
    return false;
}

bool Endpoints::Read(SOCKET control)
{
    peerLength = sizeof(peer);
    localLength = sizeof(local);
    return getpeername(control, reinterpret_cast<sockaddr*>(&peer), &peerLength) == 0 &&
        getsockname(control, reinterpret_cast<sockaddr*>(&local), &localLength) == 0 &&
        peer.ss_family == local.ss_family && (peer.ss_family == AF_INET || peer.ss_family == AF_INET6);
}

std::shared_ptr<Invitation> Invitation::Issue(SOCKET control)
{
    Endpoints endpoints;
    if (!endpoints.Read(control))
        return {};
    auto invitation = std::shared_ptr<Invitation>(new Invitation);
    if (BCryptGenRandom(nullptr, invitation->key_.data(), static_cast<ULONG>(invitation->key_.size()),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return {};
    invitation->peer_ = endpoints.peer;
    invitation->local_ = endpoints.local;
    invitation->expiry_ = Clock::now() + InvitationTimeout;
    std::lock_guard<std::mutex> lock(registryLock);
    for (auto item = registry.begin(); item != registry.end();) {
        const auto active = item->second.lock();
        if (!active || Clock::now() >= active->expiry_)
            item = registry.erase(item);
        else
            ++item;
    }
    if (registry.size() >= 512 || !registry.emplace(invitation->key_, invitation).second)
        return {};
    return invitation;
}

std::shared_ptr<Connection> Invitation::Wait()
{
    std::unique_lock<std::mutex> lock(mutex_);
    ready_.wait_until(lock, expiry_, [this] { return revoked_ || connection_; });
    return revoked_ ? nullptr : connection_;
}

void Invitation::Revoke()
{
    Unregister(key_);
    std::lock_guard<std::mutex> lock(mutex_);
    revoked_ = true;
    if (connection_)
        connection_->Stop();
    ready_.notify_all();
}

bool Invitation::Accept(SOCKET incoming, const Ticket& key)
{
    SocketOwner socket{incoming};
    Endpoints endpoints;
    const auto deadline = Clock::now() + HandshakeTimeout;
    if (!endpoints.Read(incoming) || !Configure(incoming))
        return false;
    std::shared_ptr<Invitation> invitation;
    {
        std::lock_guard<std::mutex> lock(registryLock);
        const auto item = registry.find(key);
        if (item == registry.end())
            return false;
        invitation = item->second.lock();
        if (!invitation || Clock::now() >= invitation->expiry_ ||
            !SameEndpoint(invitation->peer_, endpoints.peer, false) || !SameEndpoint(invitation->local_, endpoints.local, true))
            return false;
        registry.erase(item);
    }
    auto connection = socket.Share();
    std::lock_guard<std::mutex> lock(invitation->mutex_);
    if (invitation->revoked_ || !Write(incoming, &Accepted, sizeof(Accepted), (std::min)(deadline, invitation->expiry_)))
        return false;
    invitation->connection_ = std::move(connection);
    invitation->ready_.notify_all();
    return true;
}

std::shared_ptr<Connection> Connect(const Endpoints& endpoints, const Ticket& ticket)
{
    const auto deadline = Clock::now() + HandshakeTimeout;
    auto local = endpoints.local;
    if (local.ss_family == AF_INET)
        reinterpret_cast<sockaddr_in&>(local).sin_port = 0;
    else if (local.ss_family == AF_INET6)
        reinterpret_cast<sockaddr_in6&>(local).sin6_port = 0;
    else
        return {};
    SocketOwner socket{::socket(local.ss_family, SOCK_STREAM, IPPROTO_TCP)};
    if (socket.value == INVALID_SOCKET || !Configure(socket.value) ||
        bind(socket.value, reinterpret_cast<const sockaddr*>(&local), endpoints.localLength) != 0)
        return {};
    if (connect(socket.value, reinterpret_cast<const sockaddr*>(&endpoints.peer), endpoints.peerLength) != 0) {
        int error = 0;
        int length = sizeof(error);
        if (WSAGetLastError() != WSAEWOULDBLOCK || !Select(socket.value, true, deadline, true) ||
            getsockopt(socket.value, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0 || error != 0)
            return {};
    }
    char version[12];
    BYTE response = 0;
    if (!Read(socket.value, version, sizeof(version), deadline) || std::memcmp(version, "RFB ", 4) != 0 ||
        !Write(socket.value, Greeting, sizeof(Greeting) - 1, deadline) ||
        !Write(socket.value, ticket.data(), ticket.size(), deadline) ||
        !Read(socket.value, &response, sizeof(response), deadline) || response != Accepted)
        return {};
    return socket.Share();
}

}
