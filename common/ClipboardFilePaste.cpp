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
        if (GetForegroundWindow() != current.window)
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
        expected.process == actual.process && expected.path == actual.path;
}

}

HRESULT PublishFileClipboard(IDataObject* object, ClipboardStamp expected, const std::function<bool()>& stillCurrent)
{
    if (!object || !expected.sequence)
        return E_INVALIDARG;
    ComPtr<IDataObject> current;
    const HRESULT result = OleGetClipboard(current.GetAddressOf());
    if (FAILED(result))
        return result;
    current.Reset();
    const HWND window = OleClipboardWindow();
    if (!window)
        return Unsupported;
    const ClipboardLock lock(window);
    if (!lock.open)
        return CLIPBRD_E_CANT_OPEN;
    if (GetClipboardSequenceNumber() != expected.sequence || GetClipboardOwner() != expected.owner || !stillCurrent())
        return Changed;
    return OleSetClipboard(object);
}

HRESULT PublishTextClipboard(HWND window, const std::wstring& text, ClipboardStamp expected,
    const std::function<bool()>& stillCurrent, DWORD* sequence)
{
    if (!window || !expected.sequence || text.empty() || text.size() > MaxNativeTextUnits ||
        text.find(L'\0') != std::wstring::npos)
        return E_INVALIDARG;
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory)
        return E_OUTOFMEMORY;
    struct PendingText { HGLOBAL data; ~PendingText() { if (data) GlobalFree(data); } } data{memory};
    void* contents = GlobalLock(memory);
    if (!contents)
        return E_OUTOFMEMORY;
    memcpy(contents, text.c_str(), bytes);
    GlobalUnlock(memory);
    {
        const ClipboardLock lock(window);
        if (!lock.open)
            return CLIPBRD_E_CANT_OPEN;
        if (GetClipboardSequenceNumber() != expected.sequence || GetClipboardOwner() != expected.owner || !stillCurrent())
            return Changed;
        if (!EmptyClipboard())
            return CLIPBRD_E_CANT_EMPTY;
        if (!SetClipboardData(CF_UNICODETEXT, memory))
            return CLIPBRD_E_CANT_SET;
        data.data = nullptr;
    }
    if (sequence) {
        const DWORD published = GetClipboardSequenceNumber();
        *sequence = GetClipboardOwner() == window ? published : 0;
    }
    return S_OK;
}

void ReleaseFileClipboard(IDataObject* object)
{
    if (!object)
        return;
    const HWND window = OleClipboardWindow();
    if (!window)
        return;
    const ClipboardLock lock(window);
    if (lock.open && GetClipboardOwner() == window && OleIsCurrentClipboard(object) == S_OK)
        OleSetClipboard(nullptr);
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
    if (!source)
        return E_INVALIDARG;
    ExplorerFolder current;
    const HRESULT status = CaptureExplorerFolder(current);
    if (FAILED(status))
        return status;
    if (!Matches(target, current))
        return Changed;
    return CopyToDirectory(target.path, *source, cancelled);
}

}
