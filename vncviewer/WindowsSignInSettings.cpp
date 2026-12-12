// SPDX-License-Identifier: GPL-3.0-or-later
#include "stdhdrs.h"
#include "vncviewer.h"
#include "CredentialManager.h"
#include "WindowsSignInSettings.h"

#include <wincrypt.h>

namespace ViewerWindowsSignIn {
namespace {
constexpr wchar_t ProfileKey[] = LR"(Software\UltraVNC-LAN\WindowsSignIn)";
constexpr wchar_t TrustKey[] = LR"(Software\UltraVNC-LAN\WindowsSignIn\TrustedHosts)";
constexpr wchar_t CredentialAliases[] = LR"(Software\UltraVNC-LAN\WindowsSignIn\CredentialAliases)";
constexpr wchar_t SignInTargetPrefix[] = L"ULTRAVNC:WINDOWS-SIGN-IN:";
using StoredProfile = std::array<BYTE, 4096>;

struct Settings {
    std::wstring endpoint;
    WindowsSignIn::PublicKey trustedKey{};
    bool managed = false;
};

std::wstring Endpoint(const wchar_t* host, int port) {
    wchar_t name[320]{};
    CredentialManager::BuildTargetName(L"windows-sign-in", host, port, name, ARRAYSIZE(name));
    CharUpperBuffW(name, static_cast<DWORD>(wcslen(name)));
    return name;
}

std::wstring Entropy(const std::wstring& endpoint, const WindowsSignIn::PublicKey& key) {
    return endpoint + L":" + WindowsSignIn::FormatPublicKey(key);
}

bool ReadProfile(const std::wstring& endpoint, StoredProfile& profile, DWORD& size) {
    size = static_cast<DWORD>(profile.size());
    return RegGetValueW(HKEY_CURRENT_USER, ProfileKey, endpoint.c_str(),
        RRF_RT_REG_BINARY | RRF_ZEROONFAILURE, nullptr, profile.data(), &size) == ERROR_SUCCESS &&
        size > WindowsSignIn::KeyBytes;
}

bool ReadKey(const std::wstring& endpoint, WindowsSignIn::PublicKey& key) {
    StoredProfile profile{};
    DWORD size = 0;
    if (!ReadProfile(endpoint, profile, size))
        return false;
    memcpy(key.data(), profile.data(), key.size());
    return true;
}

bool ReadTrustedKey(const std::wstring& endpoint, WindowsSignIn::PublicKey& key) {
    HKEY registry = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, TrustKey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY,
            &registry) != ERROR_SUCCESS)
        return false;
    DWORD size = static_cast<DWORD>(key.size());
    const auto result = RegGetValueW(registry, nullptr, endpoint.c_str(),
        RRF_RT_REG_BINARY | RRF_ZEROONFAILURE, nullptr, key.data(), &size);
    RegCloseKey(registry);
    return result == ERROR_SUCCESS && size == key.size();
}

bool ReadCredential(const std::wstring& endpoint, const WindowsSignIn::PublicKey& key,
    WindowsSignIn::Credentials& input) {
    input.Clear();
    StoredProfile profile{};
    DWORD size = 0;
    if (!ReadProfile(endpoint, profile, size) || memcmp(profile.data(), key.data(), key.size()) != 0)
        return false;
    auto tag = Entropy(endpoint, key);
    DATA_BLOB entropy{static_cast<DWORD>(tag.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(tag.data())};
    DATA_BLOB encrypted{size - static_cast<DWORD>(key.size()), profile.data() + key.size()};
    DATA_BLOB clear{};
    if (!CryptUnprotectData(&encrypted, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &clear))
        return false;
    if (clear.cbData == sizeof(input))
        memcpy(&input, clear.pbData, sizeof(input));
    SecureZeroMemory(clear.pbData, clear.cbData);
    LocalFree(clear.pbData);
    return input.Valid();
}

DWORD Save(const std::wstring& endpoint, const WindowsSignIn::PublicKey& key,
    WindowsSignIn::Credentials& input) {
    auto tag = Entropy(endpoint, key);
    DATA_BLOB entropy{static_cast<DWORD>(tag.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(tag.data())};
    DATA_BLOB clear{sizeof(input), reinterpret_cast<BYTE*>(&input)};
    DATA_BLOB encrypted{};
    if (!CryptProtectData(&clear, L"UltraVNC-LAN", &entropy, nullptr, nullptr,
            CRYPTPROTECT_UI_FORBIDDEN, &encrypted))
        return GetLastError();
    StoredProfile profile{};
    const size_t bytes = key.size() + encrypted.cbData;
    if (bytes > profile.size()) {
        LocalFree(encrypted.pbData);
        return ERROR_INSUFFICIENT_BUFFER;
    }
    memcpy(profile.data(), key.data(), key.size());
    memcpy(profile.data() + key.size(), encrypted.pbData, encrypted.cbData);
    LocalFree(encrypted.pbData);
    HKEY registry = nullptr;
    DWORD result = RegCreateKeyExW(HKEY_CURRENT_USER, ProfileKey, 0, nullptr, 0, KEY_SET_VALUE,
        nullptr, &registry, nullptr);
    if (result != ERROR_SUCCESS)
        return result;
    result = RegSetValueExW(registry, endpoint.c_str(), 0, REG_BINARY, profile.data(),
        static_cast<DWORD>(bytes));
    RegCloseKey(registry);
    return result;
}

bool Remove(const std::wstring& endpoint) {
    HKEY profile = nullptr;
    const auto opened = RegOpenKeyExW(HKEY_CURRENT_USER, ProfileKey, 0, KEY_SET_VALUE, &profile);
    if (opened != ERROR_SUCCESS)
        return opened == ERROR_FILE_NOT_FOUND;
    const auto status = RegDeleteValueW(profile, endpoint.c_str());
    RegCloseKey(profile);
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
}

INT_PTR CALLBACK DialogProc(HWND dialog, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_INITDIALOG) {
        const auto* settings = reinterpret_cast<const Settings*>(lp);
        SetWindowLongPtrW(dialog, DWLP_USER, lp);
        for (int field : {IDC_LAN_SIGNIN_ACCOUNT, IDC_LAN_SIGNIN_PASSWORD})
            SendDlgItemMessageW(dialog, field, EM_SETLIMITTEXT, WindowsSignIn::MaxField, 0);
        if (!settings->managed)
            SendDlgItemMessageW(dialog, IDC_LAN_SIGNIN_KEY, EM_SETLIMITTEXT, WindowsSignIn::KeyBytes * 2, 0);
        WindowsSignIn::PublicKey key{};
        const bool saved = ReadKey(settings->endpoint, key);
        EnableWindow(GetDlgItem(dialog, IDC_LAN_SIGNIN_FORGET), saved);
        if (saved && (!settings->managed || key == settings->trustedKey)) {
            if (!settings->managed)
                SetDlgItemTextW(dialog, IDC_LAN_SIGNIN_KEY, WindowsSignIn::FormatPublicKey(key).c_str());
            WindowsSignIn::Credentials stored;
            if (ReadCredential(settings->endpoint, key, stored))
                SetDlgItemTextW(dialog, IDC_LAN_SIGNIN_ACCOUNT, stored.account);
        }
        return TRUE;
    }
    if (message == WM_DESTROY) {
        SetDlgItemTextW(dialog, IDC_LAN_SIGNIN_PASSWORD, L"");
        return FALSE;
    }
    const auto* settings = reinterpret_cast<const Settings*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message != WM_COMMAND || !settings)
        return FALSE;
    const auto command = LOWORD(wp);
    bool ok = false;
    UINT error = IDS_LAN_SIGNIN_SAVE_ERROR;
    DWORD code = ERROR_SUCCESS;
    switch (command) {
    case IDOK: {
        WindowsSignIn::Credentials input;
        GetDlgItemTextW(dialog, IDC_LAN_SIGNIN_ACCOUNT, input.account, ARRAYSIZE(input.account));
        GetDlgItemTextW(dialog, IDC_LAN_SIGNIN_PASSWORD, input.password, ARRAYSIZE(input.password));
        auto key = settings->trustedKey;
        bool validKey = settings->managed;
        if (!settings->managed) {
            wchar_t text[WindowsSignIn::KeyBytes * 2 + 1]{};
            GetDlgItemTextW(dialog, IDC_LAN_SIGNIN_KEY, text, ARRAYSIZE(text));
            validKey = WindowsSignIn::ParsePublicKey(text, key);
        }
        if (input.Valid() && validKey) {
            code = Save(settings->endpoint, key, input);
            ok = code == ERROR_SUCCESS;
        } else
            error = settings->managed ? IDS_LAN_SIGNIN_ACCOUNT_REQUIRED : IDS_LAN_SIGNIN_INPUT_ERROR;
        break;
    }
    case IDC_LAN_SIGNIN_FORGET:
        ok = Remove(settings->endpoint);
        break;
    case IDCANCEL:
        ok = true;
        break;
    default:
        return FALSE;
    }
    if (ok) {
        SetDlgItemTextW(dialog, IDC_LAN_SIGNIN_PASSWORD, L"");
        EndDialog(dialog, command);
    } else {
        wchar_t text[256]{};
        LoadStringW(m_hInstResDLL, error, text, ARRAYSIZE(text));
        std::wstring message(text);
        if (code != ERROR_SUCCESS)
            message += L" (" + std::to_wstring(code) + L")";
        MessageBoxW(dialog, message.c_str(), L"UltraVNC-LAN", MB_OK | MB_ICONWARNING);
    }
    return TRUE;
}
}

void Configure(HWND owner, const wchar_t* host, int port) {
    Settings settings{Endpoint(host, port)};
    settings.managed = ReadTrustedKey(settings.endpoint, settings.trustedKey);
    const auto dialog = settings.managed ? IDD_LAN_WINDOWS_SIGNIN_MANAGED : IDD_LAN_WINDOWS_SIGNIN;
    DialogBoxParamW(m_hInstResDLL, MAKEINTRESOURCEW(dialog), owner,
        DialogProc, reinterpret_cast<LPARAM>(&settings));
}

bool ReadPairedKey(const wchar_t* host, int port, WindowsSignIn::PublicKey& key) {
    const auto endpoint = Endpoint(host, port);
    WindowsSignIn::PublicKey trusted{};
    return ReadKey(endpoint, key) && (!ReadTrustedKey(endpoint, trusted) || trusted == key);
}

bool LoadCredentials(const wchar_t* host, int port, const WindowsSignIn::PublicKey& key,
    WindowsSignIn::Credentials& credentials) {
    const auto endpoint = Endpoint(host, port);
    WindowsSignIn::PublicKey current{};
    return ReadPairedKey(host, port, current) && current == key && ReadCredential(endpoint, key, credentials);
}

std::wstring VncCredentialTarget(const wchar_t* host, int port) {
    const auto endpoint = Endpoint(host, port);
    HKEY registry = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, CredentialAliases, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY,
            &registry) != ERROR_SUCCESS)
        return {};
    wchar_t primary[320]{};
    DWORD size = sizeof(primary);
    const auto result = RegGetValueW(registry, nullptr, endpoint.c_str(),
        RRF_RT_REG_SZ | RRF_ZEROONFAILURE, nullptr, primary, &size);
    RegCloseKey(registry);
    const auto prefix = ARRAYSIZE(SignInTargetPrefix) - 1;
    if (result != ERROR_SUCCESS || _wcsnicmp(primary, SignInTargetPrefix, prefix) != 0 ||
            _wcsicmp(primary, endpoint.c_str()) == 0)
        return {};
    WindowsSignIn::PublicKey expected{}, current{};
    if (!ReadTrustedKey(endpoint, expected) || !ReadTrustedKey(primary, current) || current != expected)
        return {};
    return std::wstring(L"ultravnc:vnc:") + (primary + prefix);
}
}
