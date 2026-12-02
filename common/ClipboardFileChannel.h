#pragma once

#include <winsock2.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include "ClipboardFileProtocol.h"

namespace ClipboardFiles::Channel {

using Ticket = std::array<BYTE, Wire::ChannelTicketBytes>;
inline constexpr char Greeting[] = "UVNC.CLIP.1\n";
static_assert(sizeof(Greeting) - 1 == 12);

class Connection {
public:
    explicit Connection(SOCKET socket) : socket_(socket) {}
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    bool Send(const Wire::Packet& packet);
    bool Receive(Wire::Command command, Wire::Packet& packet);
    void Stop();

private:
    const SOCKET socket_;
    std::atomic<bool> stopped_{false};
    std::mutex writer_;
};

class Invitation {
public:
    static std::shared_ptr<Invitation> Issue(SOCKET control);

    const Ticket& Key() const { return key_; }
    std::shared_ptr<Connection> Wait();
    void Revoke();

    // Takes ownership of the socket, including on failure.
    static bool Accept(SOCKET incoming, const Ticket& key);

private:
    Invitation() = default;
    std::mutex mutex_;
    std::condition_variable ready_;
    Ticket key_{};
    sockaddr_storage peer_{};
    sockaddr_storage local_{};
    std::chrono::steady_clock::time_point expiry_;
    std::shared_ptr<Connection> connection_;
    bool revoked_ = false;
};

struct Endpoints {
    sockaddr_storage peer{};
    sockaddr_storage local{};
    int peerLength = sizeof(peer);
    int localLength = sizeof(local);

    bool Read(SOCKET control);
};

std::shared_ptr<Connection> Connect(const Endpoints& endpoints, const Ticket& ticket);

}
