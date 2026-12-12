// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>
#include <array>
#include <cstdint>
#include <string>

namespace WindowsSignIn {
constexpr size_t MaxField = 256;
constexpr size_t KeyBytes = 32;
constexpr size_t SignatureBytes = 64;
constexpr size_t SealOverhead = 48;
constexpr ULONGLONG RequestLifetime = 20000;
constexpr DWORD DesktopReadyTimeout = 60000;
using PublicKey = std::array<unsigned char, KeyBytes>;

struct Credentials {
    wchar_t account[MaxField + 1]{};
    wchar_t password[MaxField + 1]{};

    Credentials() = default;
    Credentials(const Credentials&) = delete;
    Credentials& operator=(const Credentials&) = delete;
    ~Credentials() { Clear(); }

    void Clear() { SecureZeroMemory(this, sizeof(*this)); }
    bool Valid() const {
        return account[0] && password[0] && account[MaxField] == 0 && password[MaxField] == 0;
    }
};

struct Offer {
    PublicKey ephemeral{};
    std::array<unsigned char, SignatureBytes> signature{};
};

using Submission = std::array<unsigned char, sizeof(Credentials) + SealOverhead>;

enum class Message : uint8_t {
    Offer = 1,
    Submit = 2,
    Unavailable = 3,
    Submitted = 4,
    Rejected = 5,
    DesktopPresent = 6,
    DesktopReady = 7,
};

class Challenge {
public:
    Challenge() = default;
    Challenge(const Challenge&) = delete;
    Challenge& operator=(const Challenge&) = delete;
    ~Challenge() { Cancel(); }

    bool Start(Offer& offer);
    bool Consume(const Submission& submission, Credentials& credentials);
    void Cancel();

private:
    PublicKey publicKey_{};
    std::array<unsigned char, KeyBytes> privateKey_{};
    ULONGLONG expires_ = 0;
};

// Provisioning and inspection take place locally on the machine being paired.
bool ReadIdentity(PublicKey& publicKey);
bool CreateIdentity(PublicKey& publicKey);
bool DeleteIdentity();
std::wstring FormatPublicKey(const PublicKey& key);
bool ParsePublicKey(const wchar_t* text, PublicKey& key);

bool VerifyOffer(const Offer& offer, const PublicKey& pairedKey);
bool Seal(const Offer& offer, const Credentials& credentials, Submission& submission);

inline std::wstring PipeName(DWORD session) {
    return LR"(\\.\pipe\UltraVNC-LAN.WindowsSignIn.v1.)" + std::to_wstring(session);
}

// Used by the service and provider so that local ordinary users cannot
// impersonate either endpoint by creating a pipe with the expected name.
bool IsSystemProcess(DWORD processId, DWORD sessionId, const wchar_t* systemExecutable = nullptr);
bool ConsoleSignInSession(DWORD& sessionId);
bool LogonUIAvailable(DWORD sessionId);
bool SubmitToLogonUI(const Credentials& credentials, DWORD sessionId);
}
