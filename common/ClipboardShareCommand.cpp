#include "ClipboardShare.h"
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl.h>

namespace ClipboardFiles {
namespace {

using namespace Microsoft::WRL;
constexpr CLSID ShareCopyClass = {0x0f7ed1a4, 0x68e1, 0x4570, {0xa8, 0x88, 0x07, 0xb3, 0x86, 0x9d, 0x83, 0x1b}};

void ReleaseLocalServer()
{
    if (!CoReleaseServerProcess())
        PostQuitMessage(0);
}

class CopyCommand final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IExecuteCommand, IObjectWithSelection> {
public:
    CopyCommand() { CoAddRefServerProcess(); }
    ~CopyCommand() { ReleaseLocalServer(); }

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
            result = Copy();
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
    HRESULT Copy()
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
    bool noUI_ = false;
};

class Factory final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory> {
public:
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** output) override
    {
        if (outer)
            return CLASS_E_NOAGGREGATION;
        activated = true;
        const auto command = Make<CopyCommand>();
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
};

int RunLocalServer()
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
        return 1;
    struct OleScope { ~OleScope() { CoUninitialize(); } } ole;
    const auto factory = Make<Factory>();
    DWORD registration = 0;
    if (!factory || FAILED(CoRegisterClassObject(ShareCopyClass, factory.Get(), CLSCTX_LOCAL_SERVER,
        REGCLS_MULTIPLEUSE, &registration)))
        return 1;
    const UINT_PTR timer = SetTimer(nullptr, 0, 15000, nullptr);
    MSG message{};
    BOOL read = 0;
    while ((read = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (message.message == WM_TIMER && message.wParam == timer) {
            KillTimer(nullptr, timer);
            if (!factory->activated)
                break;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (timer)
        KillTimer(nullptr, timer);
    CoRevokeClassObject(registration);
    return read == -1 ? 1 : 0;
}

}

bool RunShareCommand(int& exitCode)
{
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments)
        return false;
    const bool requested = count > 1 && _wcsicmp(arguments[1], L"-share-command") == 0;
    LocalFree(arguments);
    if (requested)
        exitCode = RunLocalServer();
    return requested;
}

}
