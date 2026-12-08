#include "ClipboardFilePaste.h"

#include <exdisp.h>
#include <ole2.h>
#include <servprov.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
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

UINT ClipboardFormat(NativeFormat format)
{
    switch (format) {
    case NativeFormat::Unicode: return CF_UNICODETEXT;
    case NativeFormat::Html: return RegisterClipboardFormatW(L"HTML Format");
    case NativeFormat::RichText: return RegisterClipboardFormatW(L"Rich Text Format");
    case NativeFormat::Dib: return CF_DIB;
    case NativeFormat::DibV5: return CF_DIBV5;
    case NativeFormat::Png: return RegisterClipboardFormatW(L"PNG");
    }
    return 0;
}

bool ValidImageSize(uint64_t width, uint64_t height)
{
    return width && height && width <= 16384 && height <= 16384 && width * height <= 16 * 1024 * 1024;
}

bool ValidDib(const BYTE* bytes, size_t size, bool v5)
{
    if (size < sizeof(BITMAPINFOHEADER))
        return false;
    BITMAPINFOHEADER header{};
    memcpy(&header, bytes, sizeof(header));
    if (header.biSize > size || header.biWidth <= 0 || header.biPlanes != 1 ||
        (v5 && header.biSize != sizeof(BITMAPV5HEADER)))
        return false;
    switch (header.biSize) {
    case sizeof(BITMAPINFOHEADER): case 52: case 56: case sizeof(BITMAPV4HEADER): case sizeof(BITMAPV5HEADER): break;
    default: return false;
    }
    switch (header.biBitCount) {
    case 1: case 4: case 8: case 16: case 24: case 32: break;
    default: return false;
    }
    if (header.biCompression != BI_RGB && (header.biCompression != BI_BITFIELDS ||
        (header.biBitCount != 16 && header.biBitCount != 32)))
        return false;
    const uint64_t height = header.biHeight < 0 ? -int64_t(header.biHeight) : header.biHeight;
    if (!ValidImageSize(header.biWidth, height))
        return false;
    const uint64_t palette = header.biClrUsed ? header.biClrUsed :
        (header.biBitCount <= 8 ? (1u << header.biBitCount) : 0u);
    const uint64_t masks = header.biSize == sizeof(BITMAPINFOHEADER) && header.biCompression == BI_BITFIELDS ? 12 : 0;
    const uint64_t stride = ((uint64_t(header.biWidth) * header.biBitCount + 31) / 32) * 4;
    if (header.biSize + masks + palette * sizeof(RGBQUAD) + stride * height > size)
        return false;
    if (header.biSize == sizeof(BITMAPV5HEADER)) {
        BITMAPV5HEADER extended{};
        memcpy(&extended, bytes, sizeof(extended));
        if (extended.bV5CSType == PROFILE_LINKED ||
            (extended.bV5ProfileSize && (extended.bV5ProfileData < sizeof(extended) ||
                uint64_t(extended.bV5ProfileData) + extended.bV5ProfileSize > size)))
            return false;
    }
    return true;
}

bool ValidContent(NativeFormat format, const BYTE* bytes, size_t size)
{
    if (!size || size > MaxNativeClipboardBytes)
        return false;
    switch (format) {
    case NativeFormat::Unicode:
        return size > sizeof(wchar_t) && size <= (MaxNativeTextUnits + 1) * sizeof(wchar_t) &&
            size % sizeof(wchar_t) == 0 && !bytes[size - 1] && !bytes[size - 2];
    case NativeFormat::Html:
    case NativeFormat::RichText:
        return bytes[0] != 0 && memchr(bytes, 0, size) != nullptr;
    case NativeFormat::Dib:
    case NativeFormat::DibV5:
        return ValidDib(bytes, size, format == NativeFormat::DibV5);
    case NativeFormat::Png: {
        const BYTE header[] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
        if (size < 33 || memcmp(bytes, header, sizeof(header)) != 0)
            return false;
        const auto dimension = [](const BYTE* p) {
            return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        };
        return ValidImageSize(dimension(bytes + 16), dimension(bytes + 20));
    }
    }
    return false;
}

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

uint32_t NativeClipboardFormats()
{
    if (IsClipboardFormatAvailable(CF_HDROP))
        return 0;
    uint32_t mask = 0;
    for (size_t index = 1; index <= NativeFormatCount; ++index) {
        const auto format = static_cast<NativeFormat>(index);
        const UINT id = ClipboardFormat(format);
        if (id && IsClipboardFormatAvailable(id))
            mask |= NativeFormatBit(format);
    }
    if (IsClipboardFormatAvailable(RegisterClipboardFormatW(L"image/png")))
        mask |= NativeFormatBit(NativeFormat::Png);
    if (mask & NativeFormatBit(NativeFormat::DibV5))
        mask &= ~NativeFormatBit(NativeFormat::Dib);
    return mask;
}

bool HasNativeClipboardContent()
{
    return NativeClipboardFormats() != 0;
}

HRESULT ReadNativeClipboardContent(NativeClipboardData& content, DWORD& sequence,
    NativeClipboardRead* details, uint32_t requested)
{
    content.clear();
    sequence = 0;
    NativeClipboardRead result;
    struct Report {
        NativeClipboardRead* out;
        NativeClipboardRead& value;
        ~Report() { if (out) *out = value; }
    } report{details, result};
    const ClipboardLock lock(nullptr);
    result.advertised = NativeClipboardFormats() & requested;
    if (!lock.open) {
        result.pending = result.advertised;
        return CLIPBRD_E_CANT_OPEN;
    }
    result.opened = ClipboardStamp{};
    if (!result.advertised)
        return S_FALSE;
    try {
        NativeClipboardData snapshot;
        size_t total = 0;
        for (size_t index = 1; index <= NativeFormatCount; ++index) {
            const auto format = static_cast<NativeFormat>(index);
            const auto bit = NativeFormatBit(format);
            if (!(result.advertised & bit))
                continue;
            SetLastError(ERROR_SUCCESS);
            HGLOBAL handle = GetClipboardData(ClipboardFormat(format));
            if (!handle && format == NativeFormat::Png)
                handle = GetClipboardData(RegisterClipboardFormatW(L"image/png"));
            if (!handle) {
                const auto error = GetLastError();
                result.pending |= bit;
                result.formatError = error ? HRESULT_FROM_WIN32(error) : E_PENDING;
                continue;
            }
            auto size = GlobalSize(handle);
            if (format != NativeFormat::Unicode && size > MaxNativeClipboardBytes - total) {
                result.formatError = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
                continue;
            }
            const auto bytes = size ? static_cast<const BYTE*>(GlobalLock(handle)) : nullptr;
            if (!bytes) {
                result.formatError = DV_E_FORMATETC;
                continue;
            }
            struct Unlock { HGLOBAL handle; ~Unlock() { GlobalUnlock(handle); } } unlock{handle};
            if (format == NativeFormat::Unicode) {
                const auto start = reinterpret_cast<const wchar_t*>(bytes);
                const auto end = start + (std::min)(size / sizeof(wchar_t), MaxNativeTextUnits + 1);
                const auto terminator = std::find(start, end, L'\0');
                size = terminator == end ? 0 : (terminator - start + 1) * sizeof(wchar_t);
            }
            if (!ValidContent(format, bytes, size)) {
                result.formatError = DV_E_FORMATETC;
                continue;
            }
            snapshot.push_back({format, {bytes, bytes + size}});
            total += size;
        }
        sequence = GetClipboardSequenceNumber();
        const auto unicode = NativeFormatBit(NativeFormat::Unicode);
        if ((result.advertised & unicode) && (snapshot.empty() || snapshot.front().format != NativeFormat::Unicode))
            return result.pending & unicode ? E_PENDING : result.formatError;
        if (snapshot.empty())
            return result.pending ? E_PENDING : result.formatError;
        content = std::move(snapshot);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

NativeClipboardData NativeTextContent(const std::wstring& text)
{
    if (text.empty() || text.size() > MaxNativeTextUnits || text.find(L'\0') != std::wstring::npos)
        return {};
    const auto bytes = reinterpret_cast<const BYTE*>(text.c_str());
    return {{NativeFormat::Unicode, {bytes, bytes + (text.size() + 1) * sizeof(wchar_t)}}};
}

HRESULT PublishNativeClipboardContent(HWND window, const NativeClipboardData& content, ClipboardStamp expected,
    const std::function<bool()>& stillCurrent, DWORD* sequence, uint32_t waiting)
{
    if (sequence)
        *sequence = 0;
    if (!window || (!expected.sequence && GetClipboardSequenceNumber()) || (content.empty() && !waiting) ||
        content.size() > NativeFormatCount || (waiting & ~NativeFormatMask))
        return E_INVALIDARG;
    struct PendingFormat {
        UINT id = 0;
        HGLOBAL data = nullptr;
        ~PendingFormat() { if (data) GlobalFree(data); }
    } pending[NativeFormatCount + 1];
    size_t total = 0;
    size_t count = 0;
    unsigned seen = 0;
    const auto allocate = [&](UINT format, const std::vector<BYTE>& bytes) -> HRESULT {
        auto& next = pending[count++];
        if (!format)
            return DV_E_FORMATETC;
        next.id = format;
        next.data = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        if (!next.data)
            return E_OUTOFMEMORY;
        void* contents = GlobalLock(next.data);
        if (!contents)
            return E_OUTOFMEMORY;
        memcpy(contents, bytes.data(), bytes.size());
        GlobalUnlock(next.data);
        return S_OK;
    };
    for (const auto& entry : content) {
        const auto type = static_cast<unsigned>(entry.format);
        const auto bytes = entry.bytes.size();
        if (!type || type > NativeFormatCount || (seen & NativeFormatBit(entry.format)) || bytes > MaxNativeClipboardBytes - total ||
            !ValidContent(entry.format, entry.bytes.data(), bytes))
            return DV_E_FORMATETC;
        seen |= NativeFormatBit(entry.format);
        total += bytes;
        const auto allocated = allocate(ClipboardFormat(entry.format), entry.bytes);
        if (FAILED(allocated))
            return allocated;
        // Qt applications can request the MIME name while other Windows
        // applications use the registered PNG format or the DIB alternative.
        if (entry.format == NativeFormat::Png) {
            const auto alias = allocate(RegisterClipboardFormatW(L"image/png"), entry.bytes);
            if (FAILED(alias))
                return alias;
        }
    }
    for (size_t index = 1; index <= NativeFormatCount; ++index) {
        const auto format = static_cast<NativeFormat>(index);
        if (waiting & ~seen & NativeFormatBit(format)) {
            if (!(pending[count++].id = ClipboardFormat(format)))
                return DV_E_FORMATETC;
            if (format == NativeFormat::Png)
                pending[count++].id = RegisterClipboardFormatW(L"image/png");
        }
    }
    {
        const ClipboardLock lock(window);
        if (!lock.open)
            return CLIPBRD_E_CANT_OPEN;
        if (GetClipboardSequenceNumber() != expected.sequence || GetClipboardOwner() != expected.owner || !stillCurrent())
            return Changed;
        if (!EmptyClipboard())
            return CLIPBRD_E_CANT_EMPTY;
        for (size_t i = 0; i < count; ++i) {
            auto& entry = pending[i];
            if (entry.data) {
                if (!SetClipboardData(entry.id, entry.data))
                    return CLIPBRD_E_CANT_SET;
            } else {
                SetLastError(ERROR_SUCCESS);
                SetClipboardData(entry.id, nullptr);
                if (GetLastError() && !IsClipboardFormatAvailable(entry.id))
                    return CLIPBRD_E_CANT_SET;
            }
            entry.data = nullptr;
        }
    }
    if (sequence) {
        const DWORD published = GetClipboardSequenceNumber();
        *sequence = GetClipboardOwner() == window ? published : 0;
    }
    return S_OK;
}

HRESULT ClearNativeClipboard(HWND owner, ClipboardStamp expected)
{
    if (!owner || expected.owner != owner)
        return S_FALSE;
    const ClipboardLock lock(owner);
    if (!lock.open)
        return CLIPBRD_E_CANT_OPEN;
    if (!(ClipboardStamp{} == expected))
        return S_FALSE;
    return EmptyClipboard() ? S_OK : CLIPBRD_E_CANT_EMPTY;
}

void NativeClipboardPayload::Update(std::shared_ptr<const NativeClipboardData> content, uint32_t pending)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        content_ = std::move(content);
        pending_ = pending;
    }
    changed_.notify_all();
}

bool NativeClipboardPayload::Render(UINT id)
{
    for (size_t index = 1; index <= NativeFormatCount; ++index) {
        const auto format = static_cast<NativeFormat>(index);
        if (id != ClipboardFormat(format) &&
            (format != NativeFormat::Png || id != RegisterClipboardFormatW(L"image/png")))
            continue;
        std::shared_ptr<const NativeClipboardData> snapshot;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, std::chrono::milliseconds(350), [&] {
                return !(pending_ & NativeFormatBit(format));
            });
            snapshot = content_;
        }
        if (snapshot) {
            for (const auto& entry : *snapshot) {
                if (entry.format != format || !ValidContent(format, entry.bytes.data(), entry.bytes.size()))
                    continue;
                const auto handle = GlobalAlloc(GMEM_MOVEABLE, entry.bytes.size());
                if (!handle)
                    return false;
                if (const auto data = GlobalLock(handle)) {
                    memcpy(data, entry.bytes.data(), entry.bytes.size());
                    GlobalUnlock(handle);
                    if (SetClipboardData(id, handle))
                        return true;
                }
                GlobalFree(handle);
            }
        }
        return false;
    }
    return false;
}

void NativeClipboardCapture::Start(ClipboardStamp baseline)
{
    stamp_ = baseline;
    revision_ = {1, 0, {}};
    readUntil_ = 0;
    requested_ = 0;
    readTextFirst_ = false;
    readStatus_ = S_OK;
}

bool NativeClipboardCapture::Observe(ClipboardStamp stamp)
{
    if (stamp == stamp_)
        return false;
    stamp_ = stamp;
    const auto formats = NativeClipboardFormats();
    revision_ = {revision_.id == UINT32_MAX ? 1u : revision_.id + 1, formats, {}};
    requested_ = formats;
    readStatus_ = S_OK;
    readUntil_ = GetTickCount64() + 1000;
    const auto unicode = NativeFormatBit(NativeFormat::Unicode);
    readTextFirst_ = (formats & unicode) && formats != unicode;
    return true;
}

bool NativeClipboardCapture::Read()
{
    if (!requested_)
        return false;
    NativeClipboardRead details;
    NativeClipboardData content;
    DWORD sequence = 0;
    const auto unicode = NativeFormatBit(NativeFormat::Unicode);
    const uint32_t requested = readTextFirst_ ? unicode : NativeFormatMask;
    const HRESULT status = ReadNativeClipboardContent(content, sequence, &details, requested);
    const ClipboardStamp current;
    if (current.owner != stamp_.owner || current.sequence != (sequence ? sequence : stamp_.sequence) ||
        (status != CLIPBRD_E_CANT_OPEN && !(details.opened == stamp_)))
        return false;
    stamp_ = current;
    readStatus_ = status == S_OK ? details.formatError : status;

    const bool expired = GetTickCount64() >= readUntil_;
    if (status == CLIPBRD_E_CANT_OPEN || status == E_PENDING) {
        if (!expired || !revision_.pending)
            return false;
        revision_.pending = 0;
        return true;
    }
    if (status == S_OK) {
        requested_ = (requested_ & ~requested) | details.pending;
        const auto pending = !expired ? requested_ : 0;
        const auto sameContent = [&] {
            if (!revision_.content || revision_.content->size() != content.size())
                return false;
            for (size_t index = 0; index < content.size(); ++index) {
                if ((*revision_.content)[index].format != content[index].format ||
                    (*revision_.content)[index].bytes != content[index].bytes)
                    return false;
            }
            return true;
        };
        readTextFirst_ = false;
        if (pending == revision_.pending && sameContent())
            return false;
        revision_.pending = pending;
        revision_.content = std::make_shared<const NativeClipboardData>(std::move(content));
    } else {
        // Preserve already captured text if optional data never materializes.
        revision_.pending = 0;
        requested_ = 0;
    }
    return true;
}

HRESULT PublishTextClipboard(HWND window, const std::wstring& text, ClipboardStamp expected,
    const std::function<bool()>& stillCurrent, DWORD* sequence)
{
    try {
        return PublishNativeClipboardContent(window, NativeTextContent(text), expected, stillCurrent, sequence);
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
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
