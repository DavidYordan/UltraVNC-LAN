// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/WindowsSignIn.h"

#include <credentialprovider.h>
#include <ntsecapi.h>
#include <sddl.h>
#include <wincred.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Credui.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Secur32.lib")
#pragma comment(lib, "User32.lib")

namespace {
// Must match the optional provider registration in the LAN installer.
constexpr GUID ProviderId{0x507e31df, 0x73ab, 0x4e2f, {0xbb, 0x32, 0x73, 0xc7, 0x8c, 0x26, 0x1e, 0xda}};
constexpr wchar_t Label[] = L"UltraVNC-LAN";
constexpr wchar_t WindowClass[] = L"UltraVNC-LAN.WindowsSignIn.Provider";
constexpr UINT CredentialsReady = WM_APP + 1;
std::atomic<long> moduleReferences{0};
HINSTANCE moduleInstance = nullptr;

HRESULT CopyLabel(wchar_t** text) {
    *text = static_cast<wchar_t*>(CoTaskMemAlloc(sizeof(Label)));
    if (!*text)
        return E_OUTOFMEMORY;
    memcpy(*text, Label, sizeof(Label));
    return S_OK;
}

HRESULT PackCredential(WindowsSignIn::Credentials& input,
    CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION& serialized) {
    std::wstring account(input.account);
    if ((account.find(L'\\') == std::wstring::npos && account.find(L'@') == std::wstring::npos) ||
        account.compare(0, 2, L".\\") == 0) {
        wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1]{};
        DWORD length = ARRAYSIZE(computer);
        if (!GetComputerNameW(computer, &length))
            return HRESULT_FROM_WIN32(GetLastError());
        if (account.compare(0, 2, L".\\") == 0)
            account.erase(0, 2);
        account = std::wstring(computer, length) + L"\\" + account;
    }
    HANDLE lsa = nullptr;
    NTSTATUS status = LsaConnectUntrusted(&lsa);
    if (status < 0)
        return HRESULT_FROM_WIN32(LsaNtStatusToWinError(status));
    char packageName[] = "Negotiate";
    LSA_STRING package{sizeof(packageName) - 1, sizeof(packageName), packageName};
    ULONG packageId = 0;
    status = LsaLookupAuthenticationPackage(lsa, &package, &packageId);
    LsaDeregisterLogonProcess(lsa);
    if (status < 0)
        return HRESULT_FROM_WIN32(LsaNtStatusToWinError(status));

    DWORD bytes = 0;
    constexpr DWORD flags = CRED_PACK_PROTECTED_CREDENTIALS;
    CredPackAuthenticationBufferW(flags, account.data(), input.password, nullptr, &bytes);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || !bytes)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    auto* buffer = static_cast<BYTE*>(CoTaskMemAlloc(bytes));
    if (!buffer)
        return E_OUTOFMEMORY;
    const DWORD allocated = bytes;
    if (!CredPackAuthenticationBufferW(flags, account.data(), input.password, buffer, &bytes)) {
        const auto error = GetLastError();
        SecureZeroMemory(buffer, allocated);
        CoTaskMemFree(buffer);
        return HRESULT_FROM_WIN32(error);
    }
    serialized.ulAuthenticationPackage = packageId;
    serialized.clsidCredentialProvider = ProviderId;
    serialized.cbSerialization = bytes;
    serialized.rgbSerialization = buffer;
    return S_OK;
}

class Provider final : public ICredentialProvider, public ICredentialProviderCredential {
public:
    Provider() { ++moduleReferences; }
    ~Provider() { UnAdvise(); --moduleReferences; }

    IFACEMETHODIMP QueryInterface(REFIID id, void** result) override {
        *result = nullptr;
        if (id == IID_IUnknown || id == IID_ICredentialProvider)
            *result = static_cast<ICredentialProvider*>(this);
        else if (id == IID_ICredentialProviderCredential)
            *result = static_cast<ICredentialProviderCredential*>(this);
        if (!*result)
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG remaining = --references_;
        if (!remaining)
            delete this;
        return remaining;
    }

    IFACEMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO scenario, DWORD) override {
        if (scenario != CPUS_LOGON)
            return E_NOTIMPL;
        enabled_ = WindowsSignIn::ConsoleSignInSession(session_);
        return enabled_ ? S_OK : E_NOTIMPL;
    }
    IFACEMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION*) override {
        return E_NOTIMPL;
    }
    IFACEMETHODIMP Advise(ICredentialProviderEvents* events, UINT_PTR context) override {
        UnAdvise();
        if (!enabled_ || !events)
            return S_OK;
        WNDCLASSW wc{};
        wc.lpfnWndProc = WindowProc;
        wc.hInstance = moduleInstance;
        wc.lpszClassName = WindowClass;
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return HRESULT_FROM_WIN32(GetLastError());
        window_ = CreateWindowExW(0, WindowClass, Label, 0, 0, 0, 0, 0,
            HWND_MESSAGE, nullptr, moduleInstance, this);
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!window_ || !stop_) {
            UnAdvise();
            return E_FAIL;
        }
        events_ = events;
        events_->AddRef();
        context_ = context;
        try {
            worker_ = std::thread([this] {
                try {
                    Listen();
                } catch (...) {
                    // A provider failure must leave the system's sign-in options usable.
                }
            });
        } catch (...) {
            UnAdvise();
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }
    IFACEMETHODIMP UnAdvise() override {
        if (stop_)
            SetEvent(stop_);
        if (worker_.joinable())
            worker_.join();
        if (stop_) {
            CloseHandle(stop_);
            stop_ = nullptr;
        }
        if (window_) {
            DestroyWindow(window_);
            window_ = nullptr;
        }
        UnregisterClassW(WindowClass, moduleInstance);
        if (events_) {
            events_->Release();
            events_ = nullptr;
        }
        std::lock_guard<std::mutex> guard(lock_);
        ClearPending();
        return S_OK;
    }
    IFACEMETHODIMP GetFieldDescriptorCount(DWORD* count) override {
        *count = 1;
        return S_OK;
    }
    IFACEMETHODIMP GetFieldDescriptorAt(DWORD index, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** field) override {
        *field = nullptr;
        if (index)
            return E_INVALIDARG;
        auto* descriptor = static_cast<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*>(
            CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR)));
        if (!descriptor)
            return E_OUTOFMEMORY;
        *descriptor = {0, CPFT_LARGE_TEXT, nullptr, GUID_NULL};
        const HRESULT h = CopyLabel(&descriptor->pszLabel);
        if (FAILED(h)) {
            CoTaskMemFree(descriptor);
            return h;
        }
        *field = descriptor;
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialCount(DWORD* count, DWORD* defaultIndex, BOOL* autoLogon) override {
        const bool ready = HasPending();
        *count = ready ? 1 : 0;
        *defaultIndex = ready ? 0 : CREDENTIAL_PROVIDER_NO_DEFAULT;
        *autoLogon = ready;
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialAt(DWORD index, ICredentialProviderCredential** credential) override {
        *credential = nullptr;
        if (index || !HasPending())
            return E_INVALIDARG;
        *credential = this;
        AddRef();
        return S_OK;
    }

    IFACEMETHODIMP Advise(ICredentialProviderCredentialEvents*) override { return S_OK; }
    IFACEMETHODIMP SetSelected(BOOL* autoLogon) override {
        *autoLogon = HasPending();
        return S_OK;
    }
    IFACEMETHODIMP SetDeselected() override { return S_OK; }
    IFACEMETHODIMP GetFieldState(DWORD index, CREDENTIAL_PROVIDER_FIELD_STATE* state,
        CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE* interactive) override {
        if (index)
            return E_INVALIDARG;
        *state = CPFS_DISPLAY_IN_BOTH;
        *interactive = CPFIS_NONE;
        return S_OK;
    }
    IFACEMETHODIMP GetStringValue(DWORD index, wchar_t** text) override {
        return index ? E_INVALIDARG : CopyLabel(text);
    }
    IFACEMETHODIMP GetBitmapValue(DWORD, HBITMAP*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCheckboxValue(DWORD, BOOL*, wchar_t**) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetSubmitButtonValue(DWORD, DWORD*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueCount(DWORD, DWORD*, DWORD*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueAt(DWORD, DWORD, wchar_t**) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetStringValue(DWORD, const wchar_t*) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetCheckboxValue(DWORD, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP CommandLinkClicked(DWORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* response,
        CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* serialized, wchar_t** statusText,
        CREDENTIAL_PROVIDER_STATUS_ICON* statusIcon) override {
        *serialized = {};
        *statusText = nullptr;
        *statusIcon = CPSI_NONE;
        *response = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
        WindowsSignIn::Credentials input;
        {
            std::lock_guard<std::mutex> guard(lock_);
            DWORD console = 0;
            if (expires_ && GetTickCount64() <= expires_ &&
                WindowsSignIn::ConsoleSignInSession(console) && console == session_)
                memcpy(&input, &pending_, sizeof(input));
            ClearPending();
        }
        if (!input.Valid())
            return S_OK;
        HRESULT result = E_OUTOFMEMORY;
        try {
            result = PackCredential(input, *serialized);
        } catch (const std::bad_alloc&) {
            return result;
        }
        if (SUCCEEDED(result))
            *response = CPGSR_RETURN_CREDENTIAL_FINISHED;
        return result;
    }
    IFACEMETHODIMP ReportResult(NTSTATUS, NTSTATUS, wchar_t** statusText,
        CREDENTIAL_PROVIDER_STATUS_ICON* statusIcon) override {
        *statusText = nullptr;
        *statusIcon = CPSI_NONE;
        return S_OK; // LogonUI presents the system authentication result.
    }

private:
    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* provider = reinterpret_cast<Provider*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == CredentialsReady && provider && provider->events_) {
            SetTimer(window, 1, static_cast<UINT>(WindowsSignIn::RequestLifetime + 1000), nullptr);
            provider->events_->CredentialsChanged(provider->context_);
            return 0;
        }
        if (message == WM_TIMER && provider) {
            KillTimer(window, 1);
            provider->HasPending();
            return 0;
        }
        return DefWindowProcW(window, message, wp, lp);
    }

    void ClearPending() {
        pending_.Clear();
        expires_ = 0;
    }

    bool HasPending() {
        std::lock_guard<std::mutex> guard(lock_);
        if (expires_ && GetTickCount64() > expires_)
            ClearPending();
        return expires_ != 0;
    }

    bool WaitForIo(HANDLE pipe, OVERLAPPED& operation, DWORD& bytes, DWORD timeout) {
        HANDLE signals[]{stop_, operation.hEvent};
        if (WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE, timeout) == WAIT_OBJECT_0 + 1)
            return GetOverlappedResult(pipe, &operation, &bytes, FALSE) != FALSE;
        CancelIoEx(pipe, &operation);
        GetOverlappedResult(pipe, &operation, &bytes, TRUE);
        return false;
    }

    bool Receive(HANDLE pipe, HANDLE signal) {
        ULONG client = 0;
        DWORD console = 0;
        if (!GetNamedPipeClientProcessId(pipe, &client) ||
            !WindowsSignIn::IsSystemProcess(client, session_) ||
            !WindowsSignIn::ConsoleSignInSession(console) || console != session_)
            return false;
        WindowsSignIn::Credentials input;
        OVERLAPPED operation{};
        operation.hEvent = signal;
        ResetEvent(signal);
        DWORD bytes = 0;
        bool read = ReadFile(pipe, &input, sizeof(input), &bytes, &operation) != FALSE;
        if (!read && GetLastError() == ERROR_IO_PENDING)
            read = WaitForIo(pipe, operation, bytes, 1000);
        if (!read || bytes != sizeof(input) || !input.Valid())
            return false;
        std::lock_guard<std::mutex> guard(lock_);
        if (expires_ && GetTickCount64() <= expires_)
            return false;
        memcpy(&pending_, &input, sizeof(input));
        expires_ = GetTickCount64() + WindowsSignIn::RequestLifetime;
        if (!PostMessageW(window_, CredentialsReady, 0, 0)) {
            ClearPending();
            return false;
        }
        return true;
    }

    void Listen() {
        const auto pipeName = WindowsSignIn::PipeName(session_);
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)", SDDL_REVISION_1, &descriptor, nullptr))
            return;
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
        HANDLE pipe = CreateNamedPipeW(pipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 32, sizeof(WindowsSignIn::Credentials), 1000, &attributes);
        LocalFree(descriptor);
        if (pipe == INVALID_HANDLE_VALUE)
            return;
        HANDLE signal = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (signal) {
            while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT) {
                OVERLAPPED operation{};
                operation.hEvent = signal;
                ResetEvent(signal);
                DWORD bytes = 0;
                bool connected = ConnectNamedPipe(pipe, &operation) != FALSE;
                if (!connected) {
                    const DWORD error = GetLastError();
                    connected = error == ERROR_PIPE_CONNECTED ||
                        (error == ERROR_IO_PENDING && WaitForIo(pipe, operation, bytes, INFINITE));
                }
                if (!connected)
                    break;
                const BYTE accepted = Receive(pipe, signal) ? 1 : 0;
                operation = {};
                operation.hEvent = signal;
                ResetEvent(signal);
                if (WriteFile(pipe, &accepted, sizeof(accepted), &bytes, &operation) ||
                    (GetLastError() == ERROR_IO_PENDING && WaitForIo(pipe, operation, bytes, 1000))) {
                    BYTE finished = 0;
                    operation = {};
                    operation.hEvent = signal;
                    ResetEvent(signal);
                    // The peer closes after reading the reply. Keep the pipe
                    // connected until then so DisconnectNamedPipe cannot discard it.
                    if (!ReadFile(pipe, &finished, sizeof(finished), &bytes, &operation) &&
                        GetLastError() == ERROR_IO_PENDING)
                        WaitForIo(pipe, operation, bytes, 1000);
                }
                DisconnectNamedPipe(pipe);
            }
            CloseHandle(signal);
        }
        CloseHandle(pipe);
    }

    std::atomic<ULONG> references_{1};
    bool enabled_ = false;
    DWORD session_ = 0;
    HWND window_ = nullptr;
    HANDLE stop_ = nullptr;
    ICredentialProviderEvents* events_ = nullptr;
    UINT_PTR context_ = 0;
    std::thread worker_;
    std::mutex lock_;
    WindowsSignIn::Credentials pending_;
    ULONGLONG expires_ = 0;
};

class Factory final : public IClassFactory {
public:
    Factory() { ++moduleReferences; }
    ~Factory() { --moduleReferences; }
    IFACEMETHODIMP QueryInterface(REFIID id, void** result) override {
        *result = nullptr;
        if (id != IID_IUnknown && id != IID_IClassFactory)
            return E_NOINTERFACE;
        *result = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG remaining = --references_;
        if (!remaining)
            delete this;
        return remaining;
    }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID id, void** result) override {
        *result = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;
        auto* provider = new (std::nothrow) Provider();
        if (!provider)
            return E_OUTOFMEMORY;
        const HRESULT status = provider->QueryInterface(id, result);
        provider->Release();
        return status;
    }
    IFACEMETHODIMP LockServer(BOOL lock) override {
        if (lock)
            ++moduleReferences;
        else
            --moduleReferences;
        return S_OK;
    }
private:
    std::atomic<ULONG> references_{1};
};
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH)
        moduleInstance = instance;
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID id, void** object) {
    *object = nullptr;
    if (clsid != ProviderId)
        return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new (std::nothrow) Factory();
    if (!factory)
        return E_OUTOFMEMORY;
    const HRESULT result = factory->QueryInterface(id, object);
    factory->Release();
    return result;
}

STDAPI DllCanUnloadNow() {
    return moduleReferences == 0 ? S_OK : S_FALSE;
}
