// SPDX-License-Identifier: GPL-3.0-or-later
#include "WindowsSignIn.h"

#include <sodium.h>
#include <sddl.h>
#include <cwchar>
#include <cstring>

namespace WindowsSignIn {
namespace {
constexpr wchar_t IdentityKey[] = LR"(SOFTWARE\UltraVNC-LAN\WindowsSignIn)";
constexpr wchar_t IdentityValue[] = L"Ed25519Seed";
constexpr unsigned char OfferContext[] = "UltraVNC-LAN Windows sign-in offer v1";
using Seed = std::array<unsigned char, crypto_sign_SEEDBYTES>;
using SignatureKey = std::array<unsigned char, crypto_sign_SECRETKEYBYTES>;

static_assert(sizeof(wchar_t) == 2 && sizeof(Credentials) == (MaxField + 1) * 4);
static_assert(KeyBytes == crypto_sign_PUBLICKEYBYTES && KeyBytes == crypto_box_PUBLICKEYBYTES);
static_assert(SealOverhead == crypto_box_SEALBYTES && SignatureBytes == crypto_sign_BYTES);

bool LoadSeed(Seed& seed) {
    DWORD size = static_cast<DWORD>(seed.size());
    return RegGetValueW(HKEY_LOCAL_MACHINE, IdentityKey, IdentityValue,
        RRF_RT_REG_BINARY | RRF_SUBKEY_WOW6464KEY | RRF_ZEROONFAILURE,
        nullptr, seed.data(), &size) == ERROR_SUCCESS && size == seed.size();
}

auto SignedOffer(const Offer& offer) {
    std::array<unsigned char, sizeof(OfferContext) + KeyBytes> contents{};
    memcpy(contents.data(), OfferContext, sizeof(OfferContext));
    memcpy(contents.data() + sizeof(OfferContext), offer.ephemeral.data(), KeyBytes);
    return contents;
}
}

bool ReadIdentity(PublicKey& publicKey) {
    Seed seed{};
    SignatureKey key{};
    const bool ok = sodium_init() >= 0 && LoadSeed(seed) &&
        crypto_sign_seed_keypair(publicKey.data(), key.data(), seed.data()) == 0;
    SecureZeroMemory(seed.data(), seed.size());
    SecureZeroMemory(key.data(), key.size());
    return ok;
}

bool CreateIdentity(PublicKey& publicKey) {
    if (ReadIdentity(publicKey))
        return true;
    if (sodium_init() < 0)
        return false;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;KA;;;SY)(A;;KA;;;BA)", SDDL_REVISION_1, &descriptor, nullptr))
        return false;
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    HKEY key = nullptr;
    DWORD disposition = 0;
    const LSTATUS opened = RegCreateKeyExW(HKEY_LOCAL_MACHINE, IdentityKey, 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE | KEY_WOW64_64KEY, &attributes, &key, &disposition);
    LocalFree(descriptor);
    if (opened != ERROR_SUCCESS)
        return false;
    bool ok = disposition == REG_CREATED_NEW_KEY;
    if (ok) {
        Seed seed{};
        randombytes_buf(seed.data(), seed.size());
        ok = RegSetValueExW(key, IdentityValue, 0, REG_BINARY, seed.data(),
            static_cast<DWORD>(seed.size())) == ERROR_SUCCESS;
        SecureZeroMemory(seed.data(), seed.size());
    }
    RegCloseKey(key);
    if (ok)
        return ReadIdentity(publicKey);
    return disposition == REG_OPENED_EXISTING_KEY && ReadIdentity(publicKey);
}

bool DeleteIdentity() {
    const auto status = RegDeleteKeyExW(HKEY_LOCAL_MACHINE, IdentityKey, KEY_WOW64_64KEY, 0);
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
}

std::wstring FormatPublicKey(const PublicKey& key) {
    char hex[KeyBytes * 2 + 1]{};
    sodium_bin2hex(hex, sizeof(hex), key.data(), key.size());
    return std::wstring(hex, hex + KeyBytes * 2);
}

bool ParsePublicKey(const wchar_t* text, PublicKey& key) {
    if (!text || wcslen(text) != KeyBytes * 2)
        return false;
    char hex[KeyBytes * 2]{};
    for (size_t i = 0; i < sizeof(hex); ++i) {
        if (text[i] > 127)
            return false;
        hex[i] = static_cast<char>(text[i]);
    }
    size_t bytes = 0;
    return sodium_hex2bin(key.data(), key.size(), hex, sizeof(hex), nullptr, &bytes, nullptr) == 0 &&
        bytes == key.size();
}

bool Challenge::Start(Offer& offer) {
    Cancel();
    Seed seed{};
    SignatureKey identity{};
    PublicKey signingPublic{};
    bool ok = sodium_init() >= 0 && LoadSeed(seed) &&
        crypto_sign_seed_keypair(signingPublic.data(), identity.data(), seed.data()) == 0 &&
        crypto_box_keypair(publicKey_.data(), privateKey_.data()) == 0;
    if (ok) {
        offer.ephemeral = publicKey_;
        const auto data = SignedOffer(offer);
        ok = crypto_sign_detached(offer.signature.data(), nullptr, data.data(), data.size(),
            identity.data()) == 0;
    }
    SecureZeroMemory(seed.data(), seed.size());
    SecureZeroMemory(identity.data(), identity.size());
    if (ok)
        expires_ = GetTickCount64() + RequestLifetime;
    else
        Cancel();
    return ok;
}

bool Challenge::Consume(const Submission& submission, Credentials& credentials) {
    credentials.Clear();
    const bool ok = expires_ && GetTickCount64() <= expires_ &&
        crypto_box_seal_open(reinterpret_cast<unsigned char*>(&credentials), submission.data(),
            submission.size(), publicKey_.data(), privateKey_.data()) == 0 && credentials.Valid();
    Cancel();
    if (!ok)
        credentials.Clear();
    return ok;
}

void Challenge::Cancel() {
    expires_ = 0;
    SecureZeroMemory(privateKey_.data(), privateKey_.size());
}

bool VerifyOffer(const Offer& offer, const PublicKey& pairedKey) {
    const auto data = SignedOffer(offer);
    return sodium_init() >= 0 && crypto_sign_verify_detached(offer.signature.data(),
        data.data(), data.size(), pairedKey.data()) == 0;
}

bool Seal(const Offer& offer, const Credentials& credentials, Submission& submission) {
    return credentials.Valid() && crypto_box_seal(submission.data(),
        reinterpret_cast<const unsigned char*>(&credentials), sizeof(credentials),
        offer.ephemeral.data()) == 0;
}
}
