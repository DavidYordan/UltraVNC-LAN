#include "ClipboardFilePaste.h"

#include <exdisp.h>
#include <ole2.h>
#include <servprov.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <cwchar>
#include <utility>

namespace ClipboardFiles {
namespace {

using Microsoft::WRL::ComPtr;

constexpr HRESULT Changed = HRESULT_FROM_WIN32(ERROR_RETRY);
constexpr HRESULT Unsupported = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
constexpr SIZE_T BackupBytes = 32 * 1024 * 1024;

struct ClipboardLock {
    explicit ClipboardLock(HWND window) : open(OpenClipboard(window) != FALSE) {}
    ~ClipboardLock() { if (open) CloseClipboard(); }
    bool open;
};

bool BackupFormat(UINT format)
{
    switch (format) {
    case CF_TEXT:
    case CF_OEMTEXT:
    case CF_UNICODETEXT:
    case CF_LOCALE:
    case CF_DIB:
    case CF_DIBV5:
    case CF_HDROP:
        return true;
    }
    if (format < 0xC000)
        return false;
    wchar_t name[96] = {};
    if (!GetClipboardFormatNameW(format, name, ARRAYSIZE(name)))
        return false;
    for (const auto known : {L"HTML Format", L"Rich Text Format", L"Rich Text Format Without Objects",
            L"CSV", L"PNG", L"FileName", L"FileNameW", L"Shell IDList Array", L"Preferred DropEffect"}) {
        if (wcscmp(name, known) == 0)
            return true;
    }
    return false;
}

class ClipboardBackup {
public:
    HRESULT Save()
    {
        const UINT preferred = RegisterClipboardFormatW(L"Preferred DropEffect");
        if (preferred && IsClipboardFormatAvailable(preferred)) {
            const HGLOBAL effect = GetClipboardData(preferred);
            if (!effect || GlobalSize(effect) < sizeof(DWORD))
                return DV_E_FORMATETC;
            const auto value = static_cast<const DWORD*>(GlobalLock(effect));
            if (!value)
                return DV_E_FORMATETC;
            const bool move = (*value & DROPEFFECT_MOVE) != 0;
            GlobalUnlock(effect);
            if (move)
                return DV_E_FORMATETC;
        }

        SIZE_T total = 0;
        UINT format = 0;
        for (;;) {
            SetLastError(ERROR_SUCCESS);
            format = EnumClipboardFormats(format);
            if (!format) {
                const auto error = GetLastError();
                return error ? HRESULT_FROM_WIN32(error) : S_OK;
            }
            if (!BackupFormat(format))
                return DV_E_FORMATETC;
            const HGLOBAL original = GetClipboardData(format);
            if (!original)
                return DV_E_FORMATETC;
            const SIZE_T bytes = GlobalSize(original);
            if (bytes == 0 || bytes > BackupBytes - total)
                return DV_E_FORMATETC;
            Entry copy;
            copy.format = format;
            copy.data = OleDuplicateData(original, static_cast<CLIPFORMAT>(format), GMEM_MOVEABLE);
            if (!copy.data)
                return E_OUTOFMEMORY;
            total += bytes;
            entries_.push_back(std::move(copy));
        }
    }

    HRESULT Restore(HWND owner, IDataObject* object)
    {
        const HRESULT current = OleIsCurrentClipboard(object);
        if (current != S_OK)
            return current == S_FALSE ? S_OK : current;
        ClipboardLock lock(owner);
        if (!lock.open)
            return CLIPBRD_E_CANT_OPEN;
        // This STA creates exactly one OLE clipboard object at a time. An
        // external copy changes the owner even if it races OleIsCurrentClipboard.
        if (GetClipboardOwner() != owner)
            return S_OK;
        if (!EmptyClipboard())
            return CLIPBRD_E_CANT_EMPTY;
        HRESULT result = S_OK;
        for (auto& entry : entries_) {
            if (SetClipboardData(entry.format, entry.data))
                entry.data = nullptr;
            else
                result = CLIPBRD_E_CANT_SET;
        }
        return result;
    }

private:
    struct Entry {
        UINT format = 0;
        HGLOBAL data = nullptr;
        Entry() = default;
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;
        Entry(Entry&& other) noexcept : format(other.format), data(other.data) { other.data = nullptr; }
        ~Entry() { if (data) GlobalFree(data); }
    };
    std::vector<Entry> entries_;
};

HWND OleClipboardWindow()
{
    HWND window = nullptr;
    while ((window = FindWindowExW(HWND_MESSAGE, window, L"CLIPBRDWNDCLASS", nullptr)) != nullptr) {
        if (GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId())
            return window;
    }
    return nullptr;
}

void PumpSta(DWORD wait)
{
    MsgWaitForMultipleObjectsEx(0, nullptr, wait, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    MSG msg = {};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

HRESULT RestorePasteClipboard(ClipboardBackup& previous, HWND owner, IDataObject* object)
{
    HRESULT status = previous.Restore(owner, object);
    for (unsigned i = 0; status == CLIPBRD_E_CANT_OPEN && i < 40; ++i) {
        PumpSta(25);
        status = previous.Restore(owner, object);
    }
    return status;
}

bool OpenedOnLocalDisk(const std::wstring& path)
{
    if (path.size() < 3 || path[1] != L':' || path[2] != L'\\')
        return false;
    const auto drive = GetDriveTypeW(path.substr(0, 3).c_str());
    if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE && drive != DRIVE_RAMDISK)
        return false;
    size_t end = 3;
    while (end < path.size()) {
        end = path.find(L'\\', end);
        const auto attributes = GetFileAttributesW(path.substr(0, end).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return false;
        if (end == std::wstring::npos)
            break;
        ++end;
    }
    return true;
}

HRESULT ResolveExplorer(ExplorerFolder& target, IShellView** result)
{
    *result = nullptr;
    ExplorerFolder current;
    current.window = GetForegroundWindow();
    wchar_t type[32] = {};
    if (!current.window || !GetClassNameW(current.window, type, ARRAYSIZE(type)) || wcscmp(type, L"CabinetWClass"))
        return Unsupported;
    const DWORD thread = GetWindowThreadProcessId(current.window, &current.process);
    GUITHREADINFO gui = {sizeof(gui)};
    if (!thread || !GetGUIThreadInfo(thread, &gui) || !gui.hwndFocus)
        return Changed;
    current.focus = gui.hwndFocus;
    current.sequence = GetClipboardSequenceNumber();
    if (!current.sequence)
        return E_ACCESSDENIED;

    ComPtr<IShellWindows> windows;
    HRESULT status = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
        IID_PPV_ARGS(windows.GetAddressOf()));
    if (FAILED(status))
        return status;
    long count = 0;
    status = windows->get_Count(&count);
    if (FAILED(status))
        return status;
    for (long i = 0; i < count; ++i) {
        VARIANT index = {};
        index.vt = VT_I4;
        index.lVal = i;
        ComPtr<IDispatch> item;
        ComPtr<IWebBrowserApp> browser;
        SHANDLE_PTR handle = 0;
        if (FAILED(windows->Item(index, item.GetAddressOf())) || !item || FAILED(item.As(&browser)) ||
            FAILED(browser->get_HWND(&handle)) || reinterpret_cast<HWND>(handle) != current.window)
            continue;
        ComPtr<IServiceProvider> provider;
        ComPtr<IShellBrowser> shell;
        ComPtr<IShellView> view;
        ComPtr<IFolderView> folder;
        ComPtr<IPersistFolder2> location;
        if (FAILED(item.As(&provider)) || FAILED(provider->QueryService(SID_STopLevelBrowser,
                IID_PPV_ARGS(shell.GetAddressOf()))) || FAILED(shell->QueryActiveShellView(view.GetAddressOf())) ||
            FAILED(view->GetWindow(&current.view)) || !current.view || FAILED(view.As(&folder)) ||
            FAILED(folder->GetFolder(IID_PPV_ARGS(location.GetAddressOf()))))
            continue;
        if (current.focus != current.view && !IsChild(current.view, current.focus))
            return Changed;
        if (GetClassNameW(current.focus, type, ARRAYSIZE(type)) && _wcsicmp(type, L"Edit") == 0)
            return Changed;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(location->GetCurFolder(&pidl)) || !pidl)
            return Unsupported;
        PWSTR path = nullptr;
        status = SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &path);
        CoTaskMemFree(pidl);
        if (FAILED(status) || !path)
            return Unsupported;
        try {
            current.path = path;
        }
        catch (...) {
            CoTaskMemFree(path);
            throw;
        }
        CoTaskMemFree(path);
        if (!OpenedOnLocalDisk(current.path))
            return Unsupported;
        if (GetForegroundWindow() != current.window || GetClipboardSequenceNumber() != current.sequence)
            return Changed;
        target = std::move(current);
        *result = view.Detach();
        return S_OK;
    }
    return Unsupported;
}

bool Matches(const ExplorerFolder& expected, const ExplorerFolder& actual)
{
    return expected.window == actual.window && expected.view == actual.view && expected.focus == actual.focus &&
        expected.process == actual.process && expected.sequence == actual.sequence && expected.path == actual.path;
}

class PasteFolderView {
public:
    ~PasteFolderView()
    {
        view.Reset();
        if (browser_)
            browser_->Destroy();
        if (window_)
            DestroyWindow(window_);
    }

    HRESULT Open(const std::wstring& path, const std::function<bool()>& cancelled)
    {
        window_ = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"",
            WS_OVERLAPPEDWINDOW, 0, 0, 450, 350, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!window_)
            return HRESULT_FROM_WIN32(GetLastError());
        HRESULT status = CoCreateInstance(CLSID_ExplorerBrowser, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(browser_.GetAddressOf()));
        if (FAILED(status))
            return status;
        RECT area = {0, 0, 450, 350};
        status = browser_->Initialize(window_, &area, nullptr);
        if (FAILED(status))
            return status;
        ComPtr<IShellItem> folder;
        status = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(folder.GetAddressOf()));
        if (FAILED(status))
            return status;
        status = browser_->BrowseToObject(folder.Get(), SBSP_ABSOLUTE);
        if (FAILED(status))
            return status;
        for (unsigned i = 0; i < 60 && !cancelled(); ++i) {
            if (SUCCEEDED(browser_->GetCurrentView(IID_PPV_ARGS(view.ReleaseAndGetAddressOf()))) && view)
                return S_OK;
            PumpSta(50);
        }
        return Changed;
    }

    ComPtr<IShellView> view;

private:
    HWND window_ = nullptr;
    ComPtr<IExplorerBrowser> browser_;
};

}

HRESULT CaptureExplorerFolder(ExplorerFolder& target)
{
    try {
        ComPtr<IShellView> view;
        return ResolveExplorer(target, view.GetAddressOf());
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT PasteIntoFolderView(IShellView* view, HWND owner, DWORD sequence, std::shared_ptr<Source> source,
    const std::function<bool()>& stillCurrent, const std::function<bool()>& cancelled,
    const std::function<bool()>& exactFolder)
{
    if (!view || !source || !sequence)
        return E_INVALIDARG;
    try {
        auto operation = std::make_shared<PasteOperation>();
        ComPtr<IDataObject> object;
        HRESULT status = CreateDataObject(source, object.GetAddressOf(), operation);
        if (FAILED(status))
            return status;

        // Initialize the OLE clipboard window without altering the clipboard.
        ComPtr<IDataObject> current;
        status = OleGetClipboard(current.GetAddressOf());
        if (FAILED(status))
            return status;
        current.Reset();
        const HWND clipboardWindow = OleClipboardWindow();
        if (!clipboardWindow)
            return Unsupported;
        ComPtr<IContextMenu> menu;
        status = view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(menu.GetAddressOf()));
        if (FAILED(status))
            return status;
        const HMENU entries = CreatePopupMenu();
        if (!entries)
            return E_OUTOFMEMORY;
        struct MenuCloser { HMENU menu; ~MenuCloser() { DestroyMenu(menu); } } closer{entries};

        ClipboardBackup previous;
        struct RestoreScope {
            ClipboardBackup& previous;
            HWND owner;
            IDataObject* object;
            bool active = false;
            ~RestoreScope() { if (active) RestorePasteClipboard(previous, owner, object); }
        } restore{previous, clipboardWindow, object.Get()};
        {
            ClipboardLock lock(clipboardWindow);
            if (!lock.open)
                return CLIPBRD_E_CANT_OPEN;
            if (cancelled() || !stillCurrent() || GetClipboardSequenceNumber() != sequence)
                return Changed;
            status = previous.Save();
            if (FAILED(status))
                return status;
            if (cancelled() || !stillCurrent() || GetClipboardSequenceNumber() != sequence)
                return Changed;
            // Win10 OLE opens this same STA's clipboard window. If OLE no
            // longer uses this window on a future platform, the held lock
            // makes OleSetClipboard fail without modifying other data.
            status = OleSetClipboard(object.Get());
            if (FAILED(status))
                return status;
            restore.active = true;
        }

        status = menu->QueryContextMenu(entries, 0, 1, 0x6fff, CMF_NORMAL);
        if (SUCCEEDED(status)) {
            if (cancelled() || !stillCurrent() || (exactFolder && !exactFolder()) ||
                OleIsCurrentClipboard(object.Get()) != S_OK)
                status = Changed;
            else {
                ClipboardLock lock(clipboardWindow);
                if (!lock.open || GetClipboardOwner() != clipboardWindow || cancelled() || !stillCurrent())
                    status = Changed;
                else {
                    CMINVOKECOMMANDINFO command = {};
                    command.cbSize = sizeof(command);
                    command.hwnd = owner;
                    command.lpVerb = "paste";
                    command.nShow = SW_SHOWNORMAL;
                    status = menu->InvokeCommand(&command);
                }
            }
        }
        if (SUCCEEDED(status) && operation->started.load()) {
            while (!operation->finished.load() && !cancelled())
                PumpSta(50);
            if (operation->finished.load())
                status = operation->result.load();
            else {
                source->Cancel();
                status = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
            }
        }
        const HRESULT restored = RestorePasteClipboard(previous, clipboardWindow, object.Get());
        restore.active = false;
        return FAILED(restored) ? restored : status;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT PasteIntoExplorer(const ExplorerFolder& target, std::shared_ptr<Source> source,
    const std::function<bool()>& cancelled)
{
    try {
        ExplorerFolder current;
        HRESULT status = CaptureExplorerFolder(current);
        if (FAILED(status))
            return status;
        if (!Matches(target, current))
            return Changed;
        const auto focused = [&target]() {
            GUITHREADINFO gui = {sizeof(gui)};
            DWORD pid = 0;
            const DWORD thread = GetWindowThreadProcessId(target.window, &pid);
            return GetForegroundWindow() == target.window && pid == target.process && IsWindow(target.view) &&
                GetGUIThreadInfo(thread, &gui) && gui.hwndFocus == target.focus;
        };
        // Keep the Shell consumer on this STA. It acquires the selected data
        // object while we hold the same clipboard window open, and the actual
        // user window remains our focus/authorization check.
        PasteFolderView consumer;
        status = consumer.Open(target.path, cancelled);
        if (FAILED(status))
            return status;
        if (FAILED(CaptureExplorerFolder(current)) || !Matches(target, current))
            return Changed;
        const auto sameFolder = [&target]() {
            ExplorerFolder now;
            if (FAILED(CaptureExplorerFolder(now)))
                return false;
            now.sequence = target.sequence;
            return Matches(target, now);
        };
        return PasteIntoFolderView(consumer.view.Get(), target.window, target.sequence, std::move(source),
            focused, cancelled, sameFolder);
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

}
