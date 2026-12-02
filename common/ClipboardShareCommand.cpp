#include "ClipboardShare.h"
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl.h>

namespace ClipboardFiles {
namespace {

using namespace Microsoft::WRL;
constexpr CLSID ShareCopyClass = {0x0f7ed1a4, 0x68e1, 0x4570, {0xa8, 0x88, 0x07, 0xb3, 0x86, 0x9d, 0x83, 0x1b}};
constexpr CLSID ShareCutClass = {0x34f986f2, 0xe518, 0x4fe8, {0x88, 0x11, 0x12, 0x56, 0xcf, 0x45, 0xa3, 0x09}};

void ReleaseLocalServer()
{
    if (!CoReleaseServerProcess())
        PostQuitMessage(0);
}

class SelectionCommand final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IExecuteCommand, IObjectWithSelection> {
public:
    explicit SelectionCommand(bool cut) : cut_(cut) { CoAddRefServerProcess(); }
    ~SelectionCommand() { ReleaseLocalServer(); }

    IFACEMETHODIMP SetSelection(IShellItemArray* items) override
    {
        items_ = items;
        return S_OK;
    }

    IFACEMETHODIMP GetSelection(REFIID iid, void** output) override
    {
        if (!items_)
            return E_UNEXPECTED;
        return items_.CopyTo(iid, output);
    }

    IFACEMETHODIMP SetKeyState(DWORD) override { return S_OK; }
    IFACEMETHODIMP SetParameters(LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP SetPosition(POINT) override { return S_OK; }
    IFACEMETHODIMP SetShowWindow(int) override { return S_OK; }
    IFACEMETHODIMP SetDirectory(LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP SetNoShowUI(BOOL noUI) override { noUI_ = noUI != FALSE; return S_OK; }

    IFACEMETHODIMP Execute() override
    {
        HRESULT result;
        try {
            result = ShareSelection();
        }
        catch (const std::bad_alloc&) {
            result = E_OUTOFMEMORY;
        }
        if (FAILED(result) && !noUI_) {
            const bool chinese = GetUserDefaultUILanguage() == MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED);
            wchar_t message[180]{};
            swprintf_s(message, chinese ? L"\u65e0\u6cd5\u5171\u4eab\u6240\u9009\u6587\u4ef6\u6216\u6587\u4ef6\u5939\u3002\u9519\u8bef %08lX\u3002" :
                L"The selected files or folders could not be shared. Error %08lX.", static_cast<unsigned long>(result));
            MessageBoxW(nullptr, message, L"UltraVNC-LAN", MB_OK | MB_ICONWARNING);
        }
        return result;
    }

private:
    HRESULT ShareSelection()
    {
        if (!items_)
            return E_INVALIDARG;
        DWORD count = 0;
        HRESULT result = items_->GetCount(&count);
        if (FAILED(result))
            return result;
        if (!count || count > MaxClipboardPaths)
            return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
        ClipboardPaths selection;
        selection.cut = cut_;
        selection.paths.reserve(count);
        for (DWORD index = 0; index < count; ++index) {
            ComPtr<IShellItem> item;
            result = items_->GetItemAt(index, item.GetAddressOf());
            if (FAILED(result))
                return result;
            struct Name {
                PWSTR text = nullptr;
                ~Name() { CoTaskMemFree(text); }
            } path;
            result = item->GetDisplayName(SIGDN_FILESYSPATH, &path.text);
            if (FAILED(result) || !path.text)
                return FAILED(result) ? result : E_UNEXPECTED;
            selection.paths.emplace_back(path.text);
        }
        return SaveSharedSelection(selection);
    }

    ComPtr<IShellItemArray> items_;
    const bool cut_;
    bool noUI_ = false;
};

class Factory final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory> {
public:
    explicit Factory(bool cut) : cut_(cut) {}

    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** output) override
    {
        if (outer)
            return CLASS_E_NOAGGREGATION;
        activated = true;
        const auto command = Make<SelectionCommand>(cut_);
        if (!command)
            return E_OUTOFMEMORY;
        return command.CopyTo(iid, output);
    }

    IFACEMETHODIMP LockServer(BOOL lock) override
    {
        if (lock) {
            activated = true;
            CoAddRefServerProcess();
        }
        else
            ReleaseLocalServer();
        return S_OK;
    }

    bool activated = false;

private:
    const bool cut_;
};

int RunLocalServer()
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
        return 1;
    struct OleScope { ~OleScope() { CoUninitialize(); } } ole;
    const auto copy = Make<Factory>(false);
    const auto cut = Make<Factory>(true);
    struct Registration {
        DWORD cookie = 0;
        ~Registration() { if (cookie) CoRevokeClassObject(cookie); }
    } copyRegistration, cutRegistration;
    constexpr DWORD flags = REGCLS_MULTIPLEUSE | REGCLS_SUSPENDED;
    if (!copy || !cut || FAILED(CoRegisterClassObject(ShareCopyClass, copy.Get(), CLSCTX_LOCAL_SERVER, flags,
        &copyRegistration.cookie)) || FAILED(CoRegisterClassObject(ShareCutClass, cut.Get(), CLSCTX_LOCAL_SERVER, flags,
        &cutRegistration.cookie)) || FAILED(CoResumeClassObjects()))
        return 1;
    const UINT_PTR timer = SetTimer(nullptr, 0, 15000, nullptr);
    MSG message{};
    BOOL read = 0;
    while ((read = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (message.message == WM_TIMER && message.wParam == timer) {
            KillTimer(nullptr, timer);
            if (!copy->activated && !cut->activated)
                break;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (timer)
        KillTimer(nullptr, timer);
    return read == -1 ? 1 : 0;
}

}

bool RunShareCommand(PasteConsumer consumer, int& exitCode)
{
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments)
        return false;
    struct Arguments { LPWSTR* value; ~Arguments() { LocalFree(value); } } memory{arguments};
    if (count > 1 && _wcsicmp(arguments[1], L"-share-command") == 0) {
        exitCode = RunLocalServer();
        return true;
    }
    if (count < 2 || _wcsicmp(arguments[1], L"-share-paste-here") != 0)
        return false;
    HRESULT status = E_INVALIDARG;
    try {
        if (count == 3) {
            std::wstring folder(arguments[2]);
            // The installer appends \\. so a drive-root backslash never escapes the closing quote.
            if (folder.size() > 2 && folder.compare(folder.size() - 2, 2, L"\\.") == 0) {
                folder.resize(folder.size() - 2);
                while (folder.size() > 3 && folder.back() == L'\\')
                    folder.pop_back();
                if (folder.size() == 2 && folder.back() == L':')
                    folder.push_back(L'\\');
                status = SaveSharedPasteRequest(std::move(folder), consumer);
            }
        }
    }
    catch (const std::bad_alloc&) {
        status = E_OUTOFMEMORY;
    }
    if (FAILED(status)) {
        const bool chinese = GetUserDefaultUILanguage() == MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED);
        const wchar_t* message = chinese ? L"\u65e0\u6cd5\u5c06\u6b64\u6587\u4ef6\u5939\u7528\u4f5c\u5171\u4eab\u7c98\u8d34\u7684\u76ee\u6807\u3002" :
            L"This folder could not be selected as the destination for the shared paste.";
        MessageBoxW(nullptr, message, L"UltraVNC-LAN", MB_OK | MB_ICONWARNING);
    }
    exitCode = SUCCEEDED(status) ? 0 : 1;
    return true;
}

}
