#include "common/ClipboardFileChannel.h"
#include "common/ClipboardFiles.h"
#include "common/ClipboardFileSession.h"
#include "common/ClipboardFileRemote.h"
#include "common/ClipboardFilePaste.h"

#include <richedit.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winioctl.h>
#include <wrl/client.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** output);

namespace {

using namespace ClipboardFiles;
using Microsoft::WRL::ComPtr;

int checks = 0;
#define CHECK_FILE(value) do { ++checks; if (!(value)) throw std::runtime_error(#value); } while (0)

class ScratchDirectory {
public:
    ScratchDirectory()
    {
        wchar_t temporary[MAX_PATH] = {};
        const DWORD length = GetTempPathW(ARRAYSIZE(temporary), temporary);
        CHECK_FILE(length > 0 && length < ARRAYSIZE(temporary));
        CHECK_FILE(GetTempFileNameW(temporary, L"uvc", 0, name_) != 0);
        CHECK_FILE(DeleteFileW(name_));
        CHECK_FILE(CreateDirectoryW(name_, nullptr));
    }

    ~ScratchDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(name_, error);
    }

    std::wstring Path(const wchar_t* tail) const { return std::wstring(name_) + L"\\" + tail; }
private:
    wchar_t name_[MAX_PATH] = {};
};

struct TestHandle {
    explicit TestHandle(HANDLE handle) : handle(handle) { CHECK_FILE(handle != INVALID_HANDLE_VALUE); }
    ~TestHandle() { CloseHandle(handle); }
    TestHandle(const TestHandle&) = delete;
    TestHandle& operator=(const TestHandle&) = delete;
    HANDLE handle;
};

struct Medium {
    STGMEDIUM value = {};
    ~Medium() { ReleaseStgMedium(&value); }
};

constexpr uint64_t LargeOffset = (uint64_t(100) << 30) + 19;
constexpr std::array<BYTE, 4> Contents = {12, 34, 56, 78};

void MakeFile(const std::wstring& path, bool sparse = false)
{
    TestHandle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (sparse) {
        DWORD ignored = 0;
        CHECK_FILE(DeviceIoControl(file.handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ignored, nullptr));
        LARGE_INTEGER high = {};
        high.QuadPart = LargeOffset;
        CHECK_FILE(SetFilePointerEx(file.handle, high, nullptr, FILE_BEGIN));
    }
    DWORD written = 0;
    CHECK_FILE(WriteFile(file.handle, Contents.data(), static_cast<DWORD>(Contents.size()), &written, nullptr));
    CHECK_FILE(written == Contents.size());
}

FORMATETC Format(const wchar_t* name, DWORD type, LONG index = -1)
{
    const auto format = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(name));
    CHECK_FILE(format != 0);
    return {format, nullptr, DVASPECT_CONTENT, index, type};
}

void PutClipboardData(HWND window, UINT format, const void* bytes, size_t size, bool clear)
{
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, size);
    CHECK_FILE(global != nullptr);
    void* data = GlobalLock(global);
    if (!data) {
        GlobalFree(global);
        CHECK_FILE(data != nullptr);
    }
    memcpy(data, bytes, size);
    GlobalUnlock(global);
    if (!OpenClipboard(window)) {
        GlobalFree(global);
        throw std::runtime_error("could not open the private clipboard");
    }
    const bool placed = (!clear || EmptyClipboard()) && SetClipboardData(format, global);
    CloseClipboard();
    if (!placed)
        GlobalFree(global);
    CHECK_FILE(placed);
}

void TestWindowsClipboard(HWND window, const ScratchDirectory& scratch)
{
    const auto path = scratch.Path(L"private-clipboard.bin");
    MakeFile(path);
    const size_t length = (path.size() + 2) * sizeof(wchar_t);
    std::vector<BYTE> files(sizeof(DROPFILES) + length, 0);
    DROPFILES drop = {};
    drop.pFiles = sizeof(DROPFILES);
    drop.fWide = TRUE;
    memcpy(files.data(), &drop, sizeof(drop));
    memcpy(files.data() + sizeof(drop), path.c_str(), (path.size() + 1) * sizeof(wchar_t));
    PutClipboardData(window, CF_HDROP, files.data(), files.size(), true);
    NativeClipboardData content;
    DWORD nativeSequence = 0;
    CHECK_FILE(!HasNativeClipboardContent() && ReadNativeClipboardContent(content, nativeSequence) == S_FALSE);
    const DWORD move = DROPEFFECT_MOVE;
    const auto effect = Format(L"Preferred DropEffect", TYMED_HGLOBAL);
    PutClipboardData(window, effect.cfFormat, &move, sizeof(move), false);

    const DWORD sequence = GetClipboardSequenceNumber();
    ClipboardPaths selection;
    CHECK_FILE(ReadClipboardPaths(window, selection) == S_OK);
    CHECK_FILE(selection.cut && selection.paths == std::vector<std::wstring>{path});
    CHECK_FILE(selection.sequence == sequence && GetClipboardSequenceNumber() == sequence);

    Candidate candidate;
    CHECK_FILE(CaptureCandidate(selection, candidate) == S_OK);
    std::shared_ptr<Source> source;
    CHECK_FILE(OpenSource(candidate, source) == S_OK);
    ComPtr<IDataObject> object;
    CHECK_FILE(CreateDataObject(source, object.GetAddressOf()) == S_OK);
    CHECK_FILE(OleSetClipboard(object.Get()) == S_OK && OleIsCurrentClipboard(object.Get()) == S_OK);
    ComPtr<IDataObject> receiver;
    CHECK_FILE(OleGetClipboard(receiver.GetAddressOf()) == S_OK);
    auto format = Format(L"FileContents", TYMED_ISTREAM, 0);
    Medium stream;
    CHECK_FILE(receiver->GetData(&format, &stream.value) == S_OK && stream.value.tymed == TYMED_ISTREAM);

    const wchar_t text[] = L"local replacement";
    PutClipboardData(window, CF_UNICODETEXT, text, sizeof(text), true);
    CHECK_FILE(OleIsCurrentClipboard(object.Get()) == S_FALSE);
    CHECK_FILE(ReadClipboardPaths(window, selection) == S_FALSE && selection.paths.empty());
    receiver.Reset();
    object.Reset();
    source.reset();

    std::array<BYTE, 4> bytes = {};
    ULONG read = 0;
    CHECK_FILE(stream.value.pstm->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read) == S_OK);
    CHECK_FILE(read == bytes.size() && bytes == Contents);
}

void PumpWindowsMessages()
{
    MSG message = {};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
}

bool FileMatches(const std::wstring& path)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    std::array<BYTE, Contents.size() + 1> bytes = {};
    DWORD read = 0;
    const bool match = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) &&
        read == Contents.size() && !memcmp(bytes.data(), Contents.data(), Contents.size());
    CloseHandle(file);
    return match;
}

bool ClipboardTextEquals(HWND window, const wchar_t* expected)
{
    if (!OpenClipboard(window))
        return false;
    const HGLOBAL global = GetClipboardData(CF_UNICODETEXT);
    const auto text = global ? static_cast<const wchar_t*>(GlobalLock(global)) : nullptr;
    const bool equals = text && wcscmp(text, expected) == 0;
    if (text)
        GlobalUnlock(global);
    CloseClipboard();
    return equals;
}

constexpr wchar_t CopyDuringRead[] = L"copied during file extraction";

class ClipboardChangingSource : public Source {
public:
    ClipboardChangingSource(std::shared_ptr<Source> source, HWND window)
        : source_(std::move(source)), window_(window) {}
    const std::vector<Descriptor>& Files() const override { return source_->Files(); }
    void Cancel() override { source_->Cancel(); }
    HRESULT ReadAt(size_t index, uint64_t offset, void* bytes, DWORD length, DWORD& count) override
    {
        if (!changed_.exchange(true)) {
            try {
                PutClipboardData(window_, CF_UNICODETEXT, CopyDuringRead, sizeof(CopyDuringRead), true);
            }
            catch (const std::exception&) {
                return E_FAIL;
            }
        }
        return source_->ReadAt(index, offset, bytes, length, count);
    }
private:
    std::shared_ptr<Source> source_;
    HWND window_;
    std::atomic<bool> changed_{false};
};

Wire::Packet RoundTrip(const Wire::Packet& input);

void TestNativeText(HWND window)
{
    const wchar_t copied[] = L"VS Code \u6587\u672c \U0001f642\r\nsecond line";
    const wchar_t local[] = L"newer local clipboard";
    PutClipboardData(window, CF_UNICODETEXT, copied, sizeof(copied), true);
    Wire::Packet update;
    update.command = Wire::Command::NativeText;
    DWORD sequence = 0;
    CHECK_FILE(ReadClipboardText(update.text, sequence) == S_OK && update.text == copied && sequence != 0);
    const auto received = RoundTrip(update);
    CHECK_FILE(received.command == Wire::Command::NativeText && received.text == copied);
    CHECK_FILE(!Wire::IsSourceRequest(received.command) && !Wire::IsTargetRequest(received.command));
    update.command = Wire::Command::NativeTextSet;
    std::vector<BYTE> frame;
    CHECK_FILE(!Wire::Encode(update, frame));
    update.request = sequence;
    const auto paste = RoundTrip(update);
    CHECK_FILE(Wire::IsSourceRequest(paste.command) && !Wire::IsTargetRequest(paste.command));
    CHECK_FILE(paste.request == sequence && paste.text == copied);
    const ClipboardStamp stale;
    update.command = Wire::Command::NativeTextPrepare;
    update.destination = stale.sequence;
    update.file = Wire::PhysicalPasteKey | 0x2f;
    const auto prepare = RoundTrip(update);
    CHECK_FILE(Wire::IsSourceRequest(prepare.command) && !Wire::IsTargetRequest(prepare.command));
    CHECK_FILE(prepare.request == sequence && prepare.destination == stale.sequence &&
        prepare.file == (Wire::PhysicalPasteKey | 0x2f) && prepare.text == copied);
    update.destination = UINT64_C(1) << 32;
    CHECK_FILE(!Wire::Encode(update, frame));
    PutClipboardData(window, CF_UNICODETEXT, local, sizeof(local), true);
    const HWND owner = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK_FILE(owner != nullptr);
    struct WindowScope { HWND window; ~WindowScope() { DestroyWindow(window); } } scope{owner};
    const auto current = [] { return true; };
    Wire::Packet result;
    result.command = Wire::Command::NativeTextReady;
    result.request = prepare.request;
    result.file = prepare.file;
    result.destination = GetClipboardSequenceNumber();
    result.error = PublishTextClipboard(owner, prepare.text, stale, current);
    const auto rejected = RoundTrip(result);
    CHECK_FILE(!Wire::IsSourceRequest(rejected.command) && !Wire::IsTargetRequest(rejected.command));
    CHECK_FILE(rejected.request == prepare.request && rejected.destination == result.destination &&
        rejected.file == prepare.file && rejected.error == HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK_FILE(ClipboardTextEquals(window, local));
    DWORD installed = 0;
    CHECK_FILE(PublishTextClipboard(owner, paste.text, {}, current, &installed) == S_OK);
    result.destination = installed;
    result.error = S_OK;
    const auto ready = RoundTrip(result);
    CHECK_FILE(ready.error == S_OK && ready.destination == installed && ready.request == prepare.request);
    CHECK_FILE(installed != 0 && installed == GetClipboardSequenceNumber());
    CHECK_FILE(IsClipboardFormatAvailable(CF_UNICODETEXT) && ClipboardTextEquals(window, copied));
    const HWND edit = CreateWindowExW(0, L"EDIT", nullptr, WS_CHILD | ES_MULTILINE, 0, 0, 200, 100,
        window, nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK_FILE(edit != nullptr);
    const WindowScope editScope{edit};
    SendMessageW(edit, WM_PASTE, 0, 0);
    wchar_t pasted[ARRAYSIZE(copied)]{};
    CHECK_FILE(GetWindowTextW(edit, pasted, ARRAYSIZE(pasted)) == ARRAYSIZE(copied) - 1);
    CHECK_FILE(wcscmp(pasted, copied) == 0);
    update.text.assign(1, L'\0');
    CHECK_FILE(!Wire::Encode(update, frame));
}

void TestNativeClipboardContent(HWND window)
{
    const auto png = RegisterClipboardFormatW(L"PNG");
    const auto mimePng = RegisterClipboardFormatW(L"image/png");
    const auto html = RegisterClipboardFormatW(L"HTML Format");
    const auto rtf = RegisterClipboardFormatW(L"Rich Text Format");
    const auto privateFormat = RegisterClipboardFormatW(L"Clipboard test private image");
    CHECK_FILE(png && mimePng && html && rtf && privateFormat);
    const BYTE pngImage[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d, 0x49, 0x48, 0x44, 0x52,
        0, 0, 0, 1, 0, 0, 0, 1, 8, 4, 0, 0, 0, 0xb5, 0x1c, 0x0c, 2, 0, 0, 0, 0x0b, 0x49, 0x44,
        0x41, 0x54, 0x78, 0xda, 0x63, 0xfc, 0xff, 0x1f, 0, 3, 3, 2, 0, 0xef, 0xa2, 0xa7, 0x5b,
        0, 0, 0, 0, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
    };
    const wchar_t text[] = L"Rich clipboard";
    const char richText[] = "{\\rtf1\\ansi \\b Rich clipboard\\b0}";
    const char htmlText[] = "Version:0.9\r\nStartHTML:-1\r\nEndHTML:-1\r\nStartFragment:0000000109\r\n"
        "EndFragment:0000000130\r\n<!--StartFragment--><b>Rich clipboard</b><!--EndFragment-->";
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(header);
    header.biWidth = header.biHeight = 2;
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biSizeImage = 16;
    std::array<BYTE, sizeof(header) + 16> dib{};
    memcpy(dib.data(), &header, sizeof(header));
    dib[sizeof(header)] = 0xff;
    PutClipboardData(window, CF_DIB, dib.data(), dib.size(), true);
    PutClipboardData(window, mimePng, pngImage, sizeof(pngImage), false);
    PutClipboardData(window, CF_UNICODETEXT, text, sizeof(text), false);
    PutClipboardData(window, html, htmlText, sizeof(htmlText), false);
    PutClipboardData(window, rtf, richText, sizeof(richText), false);
    PutClipboardData(window, privateFormat, &header, sizeof(header), false);

    Wire::Packet update;
    update.command = Wire::Command::NativeContent;
    DWORD source = 0;
    CHECK_FILE(HasNativeClipboardContent());
    CHECK_FILE(ReadNativeClipboardContent(update.nativeContent, source) == S_OK && source != 0);
    CHECK_FILE(update.nativeContent.size() == 5);
    const auto received = RoundTrip(update);
    CHECK_FILE(received.nativeContent.size() == update.nativeContent.size());
    for (size_t i = 0; i < update.nativeContent.size(); ++i) {
        CHECK_FILE(received.nativeContent[i].format == update.nativeContent[i].format);
        CHECK_FILE(received.nativeContent[i].bytes == update.nativeContent[i].bytes);
    }
    const ClipboardStamp stale;
    const wchar_t local[] = L"Keep the newer destination";
    PutClipboardData(window, CF_UNICODETEXT, local, sizeof(local), true);
    const auto current = [] { return true; };
    CHECK_FILE(PublishNativeClipboardContent(window, received.nativeContent, stale, current) == HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK_FILE(ClipboardTextEquals(window, local));

    const ClipboardStamp destination;
    update.command = Wire::Command::NativeContentPrepare;
    update.request = source;
    update.destination = destination.sequence;
    update.file = Wire::PhysicalPasteKey | 0x2f;
    const auto prepare = RoundTrip(update);
    CHECK_FILE(Wire::IsSourceRequest(prepare.command) && prepare.request == source);
    CHECK_FILE(prepare.destination == destination.sequence && prepare.file == update.file);
    auto invalid = prepare.nativeContent;
    invalid.front().bytes.clear();
    CHECK_FILE(PublishNativeClipboardContent(window, invalid, destination, current) == DV_E_FORMATETC);
    CHECK_FILE(ClipboardTextEquals(window, local));
    DWORD installed = 0;
    CHECK_FILE(PublishNativeClipboardContent(window, prepare.nativeContent, destination, current, &installed) == S_OK);
    CHECK_FILE(installed && installed == GetClipboardSequenceNumber());
    CHECK_FILE(!IsClipboardFormatAvailable(privateFormat) && ClipboardTextEquals(window, text));
    {
        CHECK_FILE(OpenClipboard(window));
        const struct Close { ~Close() { CloseClipboard(); } } close;
        BITMAP bitmap{};
        const auto handle = GetClipboardData(CF_BITMAP);
        CHECK_FILE(handle && GetObjectW(handle, sizeof(bitmap), &bitmap) == sizeof(bitmap));
        CHECK_FILE(bitmap.bmWidth == 2 && bitmap.bmHeight == 2);
        CHECK_FILE(GetClipboardData(CF_DIBV5));
        CHECK_FILE(GetClipboardData(png) && GetClipboardData(mimePng) && GetClipboardData(html) && GetClipboardData(rtf));
    }
    const HMODULE richEdit = LoadLibraryW(L"msftedit.dll");
    CHECK_FILE(richEdit != nullptr);
    const struct Unload { HMODULE dll; ~Unload() { FreeLibrary(dll); } } unload{richEdit};
    const HWND edit = CreateWindowExW(0, L"RICHEDIT50W", nullptr, WS_CHILD | ES_MULTILINE, 0, 0, 200, 100,
        window, nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK_FILE(edit != nullptr);
    const struct WindowScope { HWND window; ~WindowScope() { DestroyWindow(window); } } scope{edit};
    SendMessageW(edit, EM_PASTESPECIAL, rtf, 0);
    wchar_t pasted[ARRAYSIZE(text)]{};
    CHECK_FILE(GetWindowTextW(edit, pasted, ARRAYSIZE(pasted)) == ARRAYSIZE(text) - 1 && wcscmp(pasted, text) == 0);
    SendMessageW(edit, EM_SETSEL, 0, 4);
    CHARFORMATW formatting{sizeof(formatting)};
    SendMessageW(edit, EM_GETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&formatting));
    CHECK_FILE((formatting.dwMask & CFM_BOLD) && (formatting.dwEffects & CFE_BOLD));
    update.nativeContent.push_back(update.nativeContent.front());
    std::vector<BYTE> frame;
    CHECK_FILE(!Wire::Encode(update, frame));
}

void TestShareMenuCommands(const ScratchDirectory& scratch)
{
    const auto executable = scratch.Path(L"downloaded executable fixture.exe");
    MakeFile(executable);
    {
        TestHandle marker(CreateFileW((executable + L":Zone.Identifier").c_str(), GENERIC_WRITE, 0,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        const char internet[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
        DWORD written = 0;
        CHECK_FILE(WriteFile(marker.handle, internet, sizeof(internet) - 1, &written, nullptr));
        CHECK_FILE(written == sizeof(internet) - 1);
    }
    struct AbsoluteItem { PIDLIST_ABSOLUTE id = nullptr; ~AbsoluteItem() { CoTaskMemFree(id); } } item;
    CHECK_FILE(SUCCEEDED(SHParseDisplayName(executable.c_str(), nullptr, &item.id, 0, nullptr)));
    ComPtr<IShellFolder> folder;
    PCUITEMID_CHILD child = nullptr;
    CHECK_FILE(SUCCEEDED(SHBindToParent(item.id, IID_PPV_ARGS(folder.GetAddressOf()), &child)));
    ComPtr<IDataObject> selection;
    CHECK_FILE(SUCCEEDED(folder->GetUIObjectOf(nullptr, 1, &child, IID_IDataObject, nullptr,
        reinterpret_cast<void**>(selection.GetAddressOf()))));

    CLSID clsid{};
    CHECK_FILE(SUCCEEDED(CLSIDFromString(L"{6745D297-BBAC-448B-A7BF-362DB803416F}", &clsid)));
    ComPtr<IClassFactory> factory;
    CHECK_FILE(DllGetClassObject(clsid, IID_PPV_ARGS(factory.GetAddressOf())) == S_OK);
    ComPtr<IShellExtInit> init;
    CHECK_FILE(factory->CreateInstance(nullptr, IID_PPV_ARGS(init.GetAddressOf())) == S_OK);
    CHECK_FILE(init->Initialize(nullptr, selection.Get(), nullptr) == S_OK);
    ComPtr<IContextMenu> share;
    CHECK_FILE(init.As(&share) == S_OK);
    const HMENU native = CreatePopupMenu();
    CHECK_FILE(native);
    const struct Menu { HMENU handle; ~Menu() { DestroyMenu(handle); } } cleanup{native};
    CHECK_FILE(share->QueryContextMenu(native, 0, 1, 10, CMF_DEFAULTONLY) == S_OK);
    CHECK_FILE(GetMenuItemCount(native) == 0);
    const auto inserted = share->QueryContextMenu(native, 0, 1, 10, CMF_NORMAL);
    CHECK_FILE(SUCCEEDED(inserted) && HRESULT_CODE(inserted) == 2);
    CHECK_FILE(GetMenuDefaultItem(native, FALSE, 0) == static_cast<UINT>(-1));
    wchar_t verb[48]{};
    CHECK_FILE(share->GetCommandString(0, GCS_VERBW, nullptr, reinterpret_cast<LPSTR>(verb), ARRAYSIZE(verb)) == S_OK);
    CHECK_FILE(wcscmp(verb, L"UltraVNC-LAN.ShareCopy") == 0);

    // A native Open request must fall through even with a selected executable.
    CHECK_FILE(DeleteFileW(executable.c_str()));
    CMINVOKECOMMANDINFOEX open{};
    open.cbSize = sizeof(open);
    open.fMask = CMIC_MASK_FLAG_NO_UI | CMIC_MASK_UNICODE;
    open.lpVerb = "open";
    open.lpVerbW = L"open";
    CHECK_FILE(share->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&open)) == E_INVALIDARG);
}

void TestWorkspaceNativeFormats(HWND window)
{
    const auto textFormat = NativeFormatBit(NativeFormat::Unicode);
    const auto htmlFormat = NativeFormatBit(NativeFormat::Html);
    const UINT html = RegisterClipboardFormatW(L"HTML Format");
    const wchar_t text[] = L"First native paste \u4e2d\u6587";
    const char markup[] = "<b>First native paste</b>";

    NativeClipboardCapture capture;
    capture.Start(ClipboardStamp{});
    PutClipboardData(window, CF_UNICODETEXT, text, sizeof(text), true);
    PutClipboardData(window, html, markup, sizeof(markup), false);
    CHECK_FILE(capture.Observe(ClipboardStamp{}));
    const auto revision = capture.Revision().id;
    CHECK_FILE(capture.Revision().pending == (textFormat | htmlFormat));
    CHECK_FILE(capture.Read() && capture.Revision().pending == htmlFormat);
    CHECK_FILE(capture.Revision().content->front().format == NativeFormat::Unicode);
    CHECK_FILE(capture.Read() && !capture.Revision().pending && capture.Revision().id == revision);
    CHECK_FILE(capture.Revision().content->size() == 2);

    // A source may claim Unicode without supplying it when asked.
    PutClipboardData(window, html, markup, sizeof(markup), true);
    CHECK_FILE(OpenClipboard(window));
    SetClipboardData(CF_UNICODETEXT, nullptr);
    CloseClipboard();
    NativeClipboardRead read;
    NativeClipboardData data;
    DWORD sequence = 0;
    CHECK_FILE(ReadNativeClipboardContent(data, sequence, &read) == E_PENDING);
    CHECK_FILE(read.advertised == (textFormat | htmlFormat) && read.pending == textFormat && data.empty());

    Wire::Packet notice;
    notice.command = Wire::Command::WorkspaceUpdate;
    notice.request = revision;
    notice.length = textFormat;
    const auto observed = RoundTrip(notice);
    CHECK_FILE(observed.request == revision && observed.length == textFormat && observed.nativeContent.empty());
    Wire::Packet publish;
    publish.command = Wire::Command::WorkspacePublish;
    publish.request = 7;
    publish.destination = observed.request;
    publish.length = observed.length;
    const auto pending = RoundTrip(publish);
    CHECK_FILE(Wire::IsSourceRequest(pending.command) && pending.destination == revision && pending.length == textFormat);
    publish.length = 0;
    publish.nativeContent = NativeTextContent(text);
    const auto complete = RoundTrip(publish);
    CHECK_FILE(complete.nativeContent.size() == 1 && complete.nativeContent.front().bytes == publish.nativeContent.front().bytes);
    std::vector<BYTE> frame;
    publish.length = NativeFormatMask + 1;
    CHECK_FILE(!Wire::Encode(publish, frame));
    Wire::Packet status;
    status.command = Wire::Command::WorkspacePublished;
    status.request = publish.request;
    status.error = CLIPBRD_E_CANT_OPEN;
    CHECK_FILE(RoundTrip(status).error == status.error);

    struct Fixture {
        NativeClipboardPayload payload;
        HANDLE requested = nullptr;
        static LRESULT CALLBACK Procedure(HWND owner, UINT message, WPARAM wParam, LPARAM lParam)
        {
            if (message == WM_NCCREATE) {
                const auto create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
                SetWindowLongPtrW(owner, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
            } else if (message == WM_RENDERFORMAT) {
                const auto fixture = reinterpret_cast<Fixture*>(GetWindowLongPtrW(owner, GWLP_USERDATA));
                SetEvent(fixture->requested);
                fixture->payload.Render(static_cast<UINT>(wParam));
                return 0;
            }
            return DefWindowProcW(owner, message, wParam, lParam);
        }
    } fixture;
    fixture.requested = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK_FILE(fixture.requested);
    WNDCLASSW ownerClass{};
    ownerClass.lpfnWndProc = Fixture::Procedure;
    ownerClass.hInstance = GetModuleHandleW(nullptr);
    ownerClass.lpszClassName = L"UltraVncTestDeferredClipboard";
    CHECK_FILE(RegisterClassW(&ownerClass));
    const HWND owner = CreateWindowExW(0, ownerClass.lpszClassName, nullptr, 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, ownerClass.hInstance, &fixture);
    const HWND edit = CreateWindowExW(0, L"EDIT", nullptr, WS_CHILD | ES_MULTILINE, 0, 0, 80, 40,
        window, nullptr, ownerClass.hInstance, nullptr);
    CHECK_FILE(owner && edit);
    fixture.payload.Update({}, pending.length);
    CHECK_FILE(PublishNativeClipboardContent(owner, {}, ClipboardStamp{}, [] { return true; },
        nullptr, pending.length) == S_OK);
    auto contents = std::make_shared<const NativeClipboardData>(complete.nativeContent);
    std::thread finish([&] {
        if (WaitForSingleObject(fixture.requested, 1000) == WAIT_OBJECT_0)
            fixture.payload.Update(contents, 0);
    });
    SendMessageW(edit, WM_PASTE, 0, 0);
    finish.join();
    wchar_t pasted[64]{};
    GetWindowTextW(edit, pasted, ARRAYSIZE(pasted));
    CHECK_FILE(std::wstring(pasted) == text);
    DestroyWindow(edit);
    DestroyWindow(owner);
    CloseHandle(fixture.requested);
}

void TestWorkspaceClipboard(HWND window)
{
    // Unsolicited bookkeeping must not look like a reply to an application's paste.
    Wire::Packet reading;
    reading.command = Wire::Command::NativeTextReady;
    reading.destination = 41;
    reading.error = E_PENDING;
    const auto pending = RoundTrip(reading);
    CHECK_FILE(pending.command == Wire::Command::NativeTextReady && pending.request == 0 && pending.file == 0);
    CHECK_FILE(pending.destination == 41 && pending.error == E_PENDING);
    reading.error = S_FALSE;
    const auto cancelled = RoundTrip(reading);
    CHECK_FILE(cancelled.destination == pending.destination && cancelled.error == S_FALSE);

    const HWND owner = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    const HWND edit = CreateWindowExW(0, L"EDIT", nullptr, WS_CHILD | ES_MULTILINE, 0, 0, 240, 140,
        window, nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK_FILE(owner && edit);
    const struct Windows { HWND owner, edit; ~Windows() { DestroyWindow(edit); DestroyWindow(owner); } } scope{owner, edit};
    const auto usable = [] { return true; };
    const wchar_t desktopCopy[] = L"Copy from the Windows desktop without Viewer input";
    CHECK_FILE(AddClipboardFormatListener(owner));
    const struct RemoveListener { HWND window; ~RemoveListener() { RemoveClipboardFormatListener(window); } } listener{owner};
    PutClipboardData(window, CF_UNICODETEXT, desktopCopy, sizeof(desktopCopy), true);
    MSG notification{};
    CHECK_FILE(PeekMessageW(&notification, owner, WM_CLIPBOARDUPDATE, WM_CLIPBOARDUPDATE, PM_REMOVE));
    {
        const HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CHECK_FILE(release);
        std::promise<bool> acquired;
        auto result = acquired.get_future();
        std::thread blocker([&] {
            const bool opened = OpenClipboard(owner) != FALSE;
            acquired.set_value(opened);
            if (opened) {
                WaitForSingleObject(release, INFINITE);
                CloseClipboard();
            }
        });
        const struct ReleaseClipboard {
            HANDLE release;
            std::thread& blocker;
            ~ReleaseClipboard() { SetEvent(release); blocker.join(); CloseHandle(release); }
        } releaseClipboard{release, blocker};
        CHECK_FILE(result.get());
        NativeClipboardData temporarilyUnavailable;
        DWORD blockedSequence = 0;
        CHECK_FILE(ReadNativeClipboardContent(temporarilyUnavailable, blockedSequence) == CLIPBRD_E_CANT_OPEN);
        CHECK_FILE(temporarilyUnavailable.empty() && blockedSequence == 0);
    }
    Wire::Packet announced;
    announced.command = Wire::Command::WorkspaceCopy;
    announced.request = 1;
    DWORD nativeSequence = 0;
    CHECK_FILE(ReadNativeClipboardContent(announced.nativeContent, nativeSequence) == S_OK && nativeSequence);
    const auto receivedCopy = RoundTrip(announced);
    const auto expectedCopy = NativeTextContent(desktopCopy);
    CHECK_FILE(receivedCopy.nativeContent.size() == 1 && receivedCopy.nativeContent.front().bytes == expectedCopy.front().bytes);
    const wchar_t original[] = L"original controller text";
    const wchar_t next[] = L"new local copy while an older network update is queued";
    PutClipboardData(window, CF_UNICODETEXT, original, sizeof(original), true);
    const ClipboardStamp input;
    ClipboardStamp published{0, nullptr};

    Wire::Packet copied;
    copied.command = Wire::Command::WorkspaceCopy;
    std::vector<BYTE> frame;
    for (const std::wstring text : {L"First remote copy", L"Second remote copy \u4e2d\u6587", L"Third remote copy"}) {
        copied.nativeContent = NativeTextContent(text);
        CHECK_FILE(copied.request || !Wire::Encode(copied, frame));
        ++copied.request;
        const auto received = RoundTrip(copied);
        CHECK_FILE(received.request == copied.request && !Wire::IsSourceRequest(received.command));
        CHECK_FILE(received.nativeContent.size() == 1);
        DWORD sequence = 0;
        CHECK_FILE(PublishNativeClipboardContent(owner, received.nativeContent,
            ClipboardWriteBaseline(input, {}, published), usable, &sequence) == S_OK);
        CHECK_FILE(sequence && ClipboardStamp{} == (ClipboardStamp{sequence, owner}));
        published = {sequence, owner};
        SetWindowTextW(edit, L"");
        SendMessageW(edit, WM_PASTE, 0, 0);
        wchar_t actual[64]{};
        CHECK_FILE(GetWindowTextW(edit, actual, ARRAYSIZE(actual)) == text.size() && text == actual);
    }
    PutClipboardData(window, CF_UNICODETEXT, next, sizeof(next), true);
    CHECK_FILE(PublishNativeClipboardContent(owner, copied.nativeContent,
        ClipboardWriteBaseline(input, {}, published), usable) == HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK_FILE(ClipboardTextEquals(window, next));

    Wire::Packet prepare;
    prepare.command = Wire::Command::WorkspacePrepare;
    prepare.nativeContent = NativeTextContent(original);
    prepare.destination = copied.request;
    prepare.file = Wire::PhysicalPasteKey | 0x2f;
    prepare.request = 8;
    const auto first = RoundTrip(prepare);
    CHECK_FILE(Wire::IsSourceRequest(first.command) && first.file == prepare.file && first.destination == copied.request);
    CHECK_FILE(PublishNativeClipboardContent(owner, first.nativeContent, input, usable) == HRESULT_FROM_WIN32(ERROR_RETRY));
    ++prepare.request;
    const auto retry = RoundTrip(prepare);
    CHECK_FILE(retry.request != first.request && retry.nativeContent.front().bytes == first.nativeContent.front().bytes);
    CHECK_FILE(PublishNativeClipboardContent(owner, retry.nativeContent, {}, usable) == S_OK);
    CHECK_FILE(ClipboardTextEquals(window, original));
}

void TestExplorerPaste(HWND window, const ScratchDirectory& scratch, bool changeWhileReading)
{
    const auto sourceFolder = scratch.Path(L"source");
    const auto targetFolder = scratch.Path(L"target");
    const auto emptyFolder = sourceFolder + L"\\empty";
    const wchar_t fileName[] = L"\u5b50\u6587\u4ef6.bin";
    CHECK_FILE(CreateDirectoryW(sourceFolder.c_str(), nullptr));
    CHECK_FILE(CreateDirectoryW(emptyFolder.c_str(), nullptr));
    CHECK_FILE(CreateDirectoryW(targetFolder.c_str(), nullptr));
    MakeFile(sourceFolder + L"\\" + fileName);

    ComPtr<IExplorerBrowser> browser;
    CHECK_FILE(SUCCEEDED(CoCreateInstance(CLSID_ExplorerBrowser, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(browser.GetAddressOf()))));
    RECT area = {0, 0, 450, 350};
    CHECK_FILE(SUCCEEDED(browser->Initialize(window, &area, nullptr)));
    struct BrowserScope { IExplorerBrowser* browser; ~BrowserScope() { browser->Destroy(); } } viewScope{browser.Get()};
    ComPtr<IShellItem> folder;
    CHECK_FILE(SUCCEEDED(SHCreateItemFromParsingName(targetFolder.c_str(), nullptr, IID_PPV_ARGS(folder.GetAddressOf()))));
    CHECK_FILE(SUCCEEDED(browser->BrowseToObject(folder.Get(), SBSP_ABSOLUTE)));

    Candidate candidate;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{sourceFolder}, true, 0}, candidate) == S_OK);
    std::shared_ptr<Source> source;
    CHECK_FILE(OpenSource(candidate, source) == S_OK);
    ComPtr<IShellView> view;
    for (unsigned i = 0; !view && i < 40; ++i) {
        PumpWindowsMessages();
        browser->GetCurrentView(IID_PPV_ARGS(view.ReleaseAndGetAddressOf()));
    }
    CHECK_FILE(view != nullptr);
    const wchar_t before[] = L"before confirmation";
    const wchar_t later[] = L"copied while preparing";
    PutClipboardData(window, CF_UNICODETEXT, before, sizeof(before), true);
    const auto obsolete = GetClipboardSequenceNumber();
    PutClipboardData(window, CF_UNICODETEXT, later, sizeof(later), true);
    const auto focused = [] { return true; };
    const auto cancelled = [] { return false; };
    CHECK_FILE(PasteIntoFolderView(view.Get(), window, obsolete, source, focused, cancelled) == HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK_FILE(ClipboardTextEquals(window, later));
    const auto sequence = GetClipboardSequenceNumber();
    CHECK_FILE(PasteIntoFolderView(view.Get(), window, sequence, source, [] { return false; }, cancelled) ==
        HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK_FILE(ClipboardTextEquals(window, later));
    const auto preferred = Format(L"Preferred DropEffect", TYMED_HGLOBAL);
    const DWORD move = DROPEFFECT_MOVE;
    PutClipboardData(window, preferred.cfFormat, &move, sizeof(move), false);
    CHECK_FILE(PasteIntoFolderView(view.Get(), window, GetClipboardSequenceNumber(), source, focused, cancelled) ==
        DV_E_FORMATETC);
    CHECK_FILE(ClipboardTextEquals(window, later));
    PutClipboardData(window, CF_UNICODETEXT, later, sizeof(later), true);
    if (changeWhileReading)
        source = std::make_shared<ClipboardChangingSource>(source, window);
    CHECK_FILE(PasteIntoFolderView(view.Get(), window, GetClipboardSequenceNumber(), source, focused, cancelled) == S_OK);
    CHECK_FILE(ClipboardTextEquals(window, changeWhileReading ? CopyDuringRead : later));

    const auto transmitted = targetFolder + L"\\source\\" + fileName;
    bool match = false;
    for (unsigned i = 0; i < 200 && !match; ++i) {
        PumpWindowsMessages();
        match = FileMatches(transmitted);
    }
    CHECK_FILE(match);
    CHECK_FILE(std::filesystem::is_directory(targetFolder + L"\\source\\empty"));
    CHECK_FILE(FileMatches(sourceFolder + L"\\" + fileName));

    if (!changeWhileReading) {
        const auto nativeFolder = scratch.Path(L"native");
        CHECK_FILE(CreateDirectoryW(nativeFolder.c_str(), nullptr));
        MakeFile(nativeFolder + L"\\" + fileName);
        PIDLIST_ABSOLUTE path = nullptr;
        CHECK_FILE(SUCCEEDED(SHParseDisplayName(nativeFolder.c_str(), nullptr, &path, 0, nullptr)));
        std::unique_ptr<ITEMIDLIST, decltype(&CoTaskMemFree)> itemPath(path, CoTaskMemFree);
        ComPtr<IShellFolder> parent;
        PCUITEMID_CHILD selection = nullptr;
        CHECK_FILE(SUCCEEDED(SHBindToParent(path, IID_PPV_ARGS(parent.GetAddressOf()), &selection)));
        ComPtr<IContextMenu> copy;
        CHECK_FILE(SUCCEEDED(parent->GetUIObjectOf(window, 1, &selection, IID_IContextMenu, nullptr,
            reinterpret_cast<void**>(copy.GetAddressOf()))));
        CHECK_FILE(AddClipboardFormatListener(window));
        struct ListenerScope { HWND window; ~ListenerScope() { RemoveClipboardFormatListener(window); } } listener{window};
        CMINVOKECOMMANDINFO copying = {};
        copying.cbSize = sizeof(copying);
        copying.hwnd = window;
        copying.lpVerb = "copy";
        copying.nShow = SW_SHOWNORMAL;
        CHECK_FILE(SUCCEEDED(copy->InvokeCommand(&copying)));
        MSG update{};
        CHECK_FILE(PeekMessageW(&update, window, WM_CLIPBOARDUPDATE, WM_CLIPBOARDUPDATE, PM_REMOVE));
        ClipboardPaths copied;
        CHECK_FILE(ReadClipboardPaths(window, copied) == S_OK);
        CHECK_FILE(!copied.cut && copied.paths.size() == 1);
        CHECK_FILE(std::filesystem::equivalent(copied.paths.front(), nativeFolder));
        Candidate nativeCandidate;
        CHECK_FILE(CaptureCandidate(copied, nativeCandidate) == S_OK);
        SourceSession sending;
        Wire::Packet offer;
        CHECK_FILE(sending.Offer(std::move(nativeCandidate), offer) == S_OK);
        offer.command = Wire::Command::NativeOffer;
        auto invalid = offer;
        invalid.cut = true;
        std::vector<BYTE> frame;
        CHECK_FILE(!Wire::Encode(invalid, frame));
        std::shared_ptr<RemoteSession> receiving;
        receiving = RemoteSession::Attach([&](const Wire::Packet& frame) {
            const auto packet = RoundTrip(frame);
            if (packet.command == Wire::Command::Begin)
                receiving->Receive(RoundTrip(sending.Begin(packet.offer, packet.task)));
            else if (packet.command == Wire::Command::Read)
                receiving->Receive(RoundTrip(sending.Read(packet)));
            else if (packet.command == Wire::Command::Cancel)
                sending.Cancel(packet.task);
            return true;
        });
        receiving->Receive(RoundTrip(offer));
        unsigned opens = 0;
        ComPtr<IDataObject> native;
        CHECK_FILE(CreateLazyDataObject([&](std::shared_ptr<Source>& opened) {
            ++opens;
            return receiving->Open(offer.offer, opened);
        }, native.GetAddressOf()) == S_OK);
        auto descriptors = Format(L"FileGroupDescriptorW", TYMED_HGLOBAL);
        CHECK_FILE(native->QueryGetData(&descriptors) == S_OK && opens == 0);
        const ClipboardStamp old;
        PutClipboardData(window, CF_UNICODETEXT, before, sizeof(before), true);
        CHECK_FILE(PublishFileClipboard(native.Get(), old, focused) == HRESULT_FROM_WIN32(ERROR_RETRY));
        CHECK_FILE(ClipboardTextEquals(window, before) && opens == 0);
        CHECK_FILE(PublishFileClipboard(native.Get(), {}, focused) == S_OK && opens == 0);
        ComPtr<IContextMenu> menu;
        CHECK_FILE(SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(menu.GetAddressOf()))));
        const HMENU entries = CreatePopupMenu();
        CHECK_FILE(entries != nullptr);
        const HRESULT queried = menu->QueryContextMenu(entries, 0, 1, 0x6fff, CMF_NORMAL);
        bool pasteEnabled = false;
        for (int index = 0; index < GetMenuItemCount(entries); ++index) {
            MENUITEMINFOW item{sizeof(item)};
            item.fMask = MIIM_ID | MIIM_STATE;
            if (!GetMenuItemInfoW(entries, index, TRUE, &item) || item.wID < 1 || item.wID >= 0x6fff)
                continue;
            wchar_t verb[32]{};
            if (menu->GetCommandString(item.wID - 1, GCS_VERBW, nullptr,
                reinterpret_cast<LPSTR>(verb), ARRAYSIZE(verb)) == S_OK && wcscmp(verb, L"paste") == 0) {
                pasteEnabled = !(item.fState & MFS_DISABLED);
                break;
            }
        }
        DestroyMenu(entries);
        CHECK_FILE(SUCCEEDED(queried) && pasteEnabled);
        CMINVOKECOMMANDINFO command = {};
        command.cbSize = sizeof(command);
        command.hwnd = window;
        command.lpVerb = "paste";
        command.nShow = SW_SHOWNORMAL;
        CHECK_FILE(SUCCEEDED(menu->InvokeCommand(&command)));
        const auto nativeTarget = targetFolder + L"\\native\\" + fileName;
        for (unsigned i = 0; i < 200 && !FileMatches(nativeTarget); ++i)
            PumpWindowsMessages();
        CHECK_FILE(FileMatches(nativeTarget) && opens > 0);
        PutClipboardData(window, CF_UNICODETEXT, later, sizeof(later), true);
        ReleaseFileClipboard(native.Get());
        CHECK_FILE(ClipboardTextEquals(window, later));
    }
}

void TestNames()
{
    CHECK_FILE(IsDescriptorName(L"folder\\\u5b50\u6587\u4ef6.txt"));
    CHECK_FILE(!IsDescriptorName(L""));
    CHECK_FILE(!IsDescriptorName(L"..\\elsewhere"));
    CHECK_FILE(!IsDescriptorName(L"folder\\.\\name"));
    CHECK_FILE(!IsDescriptorName(L"C:\\windows"));
    CHECK_FILE(!IsDescriptorName(L"folder\\name:stream"));
    CHECK_FILE(!IsDescriptorName(L"folder\\con.txt"));
    CHECK_FILE(!IsDescriptorName(L"folder\\LPT\u00b2"));
    CHECK_FILE(!IsDescriptorName(L"folder\\file."));
    CHECK_FILE(!IsDescriptorName(L"folder\\\\name"));
    CHECK_FILE(!IsDescriptorName(L"folder\\"));
    CHECK_FILE(!IsDescriptorName(std::wstring(MAX_PATH, L'x')));
}

Wire::Packet RoundTrip(const Wire::Packet& input)
{
    std::vector<BYTE> frame;
    CHECK_FILE(Wire::Encode(input, frame));
    BYTE bytes[Wire::HeaderBytes] = {};
    memcpy(bytes, frame.data(), sizeof(bytes));
    Wire::Header header;
    CHECK_FILE(Wire::ReadHeader(bytes, header));
    Wire::Packet output;
    CHECK_FILE(Wire::Decode(header, {frame.begin() + sizeof(bytes), frame.end()}, output));
    CHECK_FILE(output.command == input.command);
    return output;
}

void TestSourceSession(const ScratchDirectory& scratch)
{
    const auto path = scratch.Path(L"\u5927\u6587\u4ef6.bin");
    MakeFile(path, true);
    Candidate candidate;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{path}, true, 5}, candidate) == S_OK);
    SourceSession source;
    SourceSession another;
    Wire::Packet summary;
    CHECK_FILE(source.Offer(candidate, summary) == S_OK);
    CHECK_FILE(source.Offer(candidate, summary) == S_FALSE);
    const auto offer = RoundTrip(summary);
    CHECK_FILE(offer.cut && offer.offer && offer.files.size() == 1);
    CHECK_FILE(offer.files[0].name == L"\u5927\u6587\u4ef6.bin");
    CHECK_FILE(offer.files[0].size == LargeOffset + Contents.size());

    Wire::Packet read;
    read.command = Wire::Command::Read;
    read.task = 3;
    read.request = 1;
    read.offset = LargeOffset;
    read.length = 4;
    read = RoundTrip(read);
    CHECK_FILE(read.offset == LargeOffset && Wire::IsSourceRequest(read.command));
    CHECK_FILE(source.Read(read).error == E_ACCESSDENIED);
    CHECK_FILE(another.Begin(offer.offer, read.task).error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
    CHECK_FILE(another.Read(read).error == E_ACCESSDENIED);
    const auto manifest = RoundTrip(source.Begin(offer.offer, read.task));
    CHECK_FILE(manifest.command == Wire::Command::Manifest && !Wire::IsSourceRequest(manifest.command));
    CHECK_FILE(manifest.task == read.task && manifest.files[0].size == LargeOffset + Contents.size());
    CHECK_FILE(source.Begin(offer.offer, 4).command == Wire::Command::Manifest);

    for (size_t i = 0; i < SourceSession::HistoryLimit; ++i) {
        ++candidate.sequence;
        CHECK_FILE(source.Offer(candidate, summary) == S_OK);
    }
    CHECK_FILE(source.Offers().size() == SourceSession::HistoryLimit);
    CHECK_FILE(source.Begin(offer.offer, 5).error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
    auto data = RoundTrip(source.Read(read));
    CHECK_FILE(data.command == Wire::Command::Data && data.bytes == std::vector<BYTE>(Contents.begin(), Contents.end()));
    CHECK_FILE(source.Read(read).error == E_ACCESSDENIED);
    source.Cancel(read.task);
    ++read.request;
    CHECK_FILE(source.Read(read).error == E_ACCESSDENIED);
    CHECK_FILE(source.Begin(summary.offer, read.task).error == E_ACCESSDENIED);

    read.task = 4;
    read.offset += 3;
    data = RoundTrip(source.Read(read));
    CHECK_FILE(data.task == 4 && data.bytes.size() == 1 && data.bytes[0] == Contents[3]);
    source.Close();
    ++read.request;
    CHECK_FILE(source.Read(read).error == E_ACCESSDENIED);

    std::vector<BYTE> bytes;
    read.length = Wire::ChunkBytes + 1;
    CHECK_FILE(!Wire::Encode(read, bytes));
    summary.files[0].name = L"../bad";
    CHECK_FILE(!Wire::Encode(summary, bytes));
    const BYTE headerBytes[Wire::HeaderBytes] = {Wire::MessageType, Wire::Version,
        static_cast<BYTE>(Wire::Command::Data), 0, 0xff, 0xff, 0xff, 0xff};
    Wire::Header header;
    CHECK_FILE(!Wire::ReadHeader(headerBytes, header));
}

void TestRemovedOffers(const ScratchDirectory& scratch)
{
    const auto path = scratch.Path(L"removed-offer.bin");
    MakeFile(path);
    Candidate candidate;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{path}, false, 0}, candidate) == S_OK);
    candidate.sharedRecord = L"record-to-remove";

    SourceSession source;
    Wire::Packet first, second;
    CHECK_FILE(source.Offer(candidate, first) == S_OK);
    candidate.sharedRecord = L"unrelated-record";
    CHECK_FILE(source.Offer(candidate, second) == S_OK);
    CHECK_FILE(source.Begin(first.offer, 1).command == Wire::Command::Manifest);

    auto remote = RemoteSession::Attach([](const Wire::Packet&) { return true; });
    remote->Receive(first);
    remote->Receive(second);
    const auto removed = source.RemoveOffers({L"record-to-remove"});
    CHECK_FILE(removed.size() == 1 && removed.front().offer == first.offer);
    const auto notice = RoundTrip(removed.front());
    CHECK_FILE(notice.command == Wire::Command::OfferRemoved && notice.offer == first.offer);
    CHECK_FILE(!Wire::IsSourceRequest(notice.command) && !Wire::IsTargetRequest(notice.command));
    remote->Receive(notice);
    const auto remaining = remote->Offers();
    CHECK_FILE(remaining.size() == 1 && remaining.front().offer == second.offer);
    CHECK_FILE(source.RemoveOffers({L"record-to-remove"}).empty());
    CHECK_FILE(source.Begin(first.offer, 2).error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND));

    Wire::Packet read;
    read.command = Wire::Command::Read;
    read.task = 1;
    read.request = 1;
    read.length = static_cast<DWORD>(Contents.size());
    CHECK_FILE(source.Read(read).bytes == std::vector<BYTE>(Contents.begin(), Contents.end()));

    Wire::Packet invalid;
    invalid.command = Wire::Command::OfferRemoved;
    std::vector<BYTE> bytes;
    CHECK_FILE(!Wire::Encode(invalid, bytes));
    const Wire::Header header{Wire::Command::OfferRemoved, 8};
    CHECK_FILE(!Wire::Decode(header, std::vector<BYTE>(8), invalid));
}

void TestRemoteFile(const ScratchDirectory& scratch)
{
    const auto path = scratch.Path(L"remote-source.bin");
    MakeFile(path, true);
    Candidate candidate;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{path}, false, 8}, candidate) == S_OK);
    SourceSession sending;
    Wire::Packet summary;
    CHECK_FILE(sending.Offer(candidate, summary) == S_OK);
    std::shared_ptr<RemoteSession> remote;
    std::promise<void> requestSent;
    bool holdResponse = false;
    remote = RemoteSession::Attach([&](const Wire::Packet& request) {
        switch (request.command) {
        case Wire::Command::Refresh: remote->Receive(summary); return true;
        case Wire::Command::Begin: remote->Receive(sending.Begin(request.offer, request.task)); return true;
        case Wire::Command::Read:
            if (holdResponse) {
                requestSent.set_value();
                return true;
            }
            remote->Receive(sending.Read(request));
            return true;
        case Wire::Command::Cancel: sending.Cancel(request.task); return true;
        default: return false;
        }
    });
    CHECK_FILE(remote->Refresh() && remote->ReceivedOffers().size() == 1);
    const uint64_t order = remote->ReceivedOffers().front().order;
    const auto other = RemoteSession::Attach([](const Wire::Packet&) { return true; });
    other->Receive(summary);
    CHECK_FILE(other->ReceivedOffers().front().order > order);
    CHECK_FILE(remote->Refresh() && remote->Offers().size() == 1 && remote->ReceivedOffers().front().order == order);

    std::shared_ptr<Source> file;
    std::shared_ptr<Source> independent;
    std::atomic<bool> stopFile{false};
    CHECK_FILE(remote->Open(summary.offer + 1, file) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
    CHECK_FILE(remote->Open(summary.offer, file, [&stopFile] { return stopFile.load(); }) == S_OK);
    CHECK_FILE(remote->Open(summary.offer, independent) == S_OK);
    CHECK_FILE(file->Files()[0].size == LargeOffset + Contents.size());
    std::array<BYTE, 4> bytes = {};
    DWORD amount = 0;
    CHECK_FILE(file->ReadAt(0, LargeOffset, bytes.data(), static_cast<DWORD>(bytes.size()), amount) == S_OK);
    CHECK_FILE(amount == bytes.size() && bytes == Contents);

    holdResponse = true;
    auto blocked = std::async(std::launch::async, [&file] {
        BYTE byte = 0;
        DWORD count = 0;
        return file->ReadAt(0, LargeOffset, &byte, 1, count);
    });
    CHECK_FILE(requestSent.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    stopFile.store(true);
    CHECK_FILE(blocked.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CHECK_FILE(blocked.get() == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));

    holdResponse = false;
    CHECK_FILE(independent->ReadAt(0, LargeOffset, bytes.data(), static_cast<DWORD>(bytes.size()), amount) == S_OK);
    CHECK_FILE(amount == bytes.size() && bytes == Contents);
    remote->Disconnect();
    CHECK_FILE(independent->ReadAt(0, LargeOffset, bytes.data(), 1, amount) == HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
}

void TestMoveAuthorization(const ScratchDirectory& scratch)
{
    const auto folder = scratch.Path(L"move-check");
    CHECK_FILE(CreateDirectoryW(folder.c_str(), nullptr));
    const auto path = folder + L"\\selection.bin";
    MakeFile(path);
    Candidate candidate;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{folder}, true, 0}, candidate) == S_OK);
    candidate.sharedRecord = L"pending-cut";

    SourceSession source;
    Wire::Packet offer;
    CHECK_FILE(source.Offer(candidate, offer) == S_OK);
    CHECK_FILE(source.Begin(offer.offer, 1, true).error == E_ACCESSDENIED);
    CHECK_FILE(source.Begin(offer.offer, 1).command == Wire::Command::Manifest);
    CHECK_FILE(source.FinishMove(1).error == E_ACCESSDENIED);
    source.Cancel(1);

    CHECK_FILE(source.Offer(candidate, offer, true) == S_OK);
    CHECK_FILE(source.Begin(offer.offer, 2, true).command == Wire::Command::Manifest);
    std::wstring completed = L"previous-cut";
    CHECK_FILE(source.FinishMove(2, &completed).error == E_ACCESSDENIED && completed.empty());
    Wire::Packet read;
    read.command = Wire::Command::Read;
    read.task = 2;
    read.request = 1;
    read.file = 1;
    read.offset = 1;
    read.length = 2;
    CHECK_FILE(source.Read(read).error == E_INVALIDARG);
    read.offset = 0;
    read.length = static_cast<DWORD>(Contents.size());
    CHECK_FILE(source.Read(read).bytes == std::vector<BYTE>(Contents.begin(), Contents.end()));
    source.Cancel(2);
    CHECK_FILE(source.FinishMove(2).error == E_ACCESSDENIED);
    CHECK_FILE(std::filesystem::exists(path));

    CHECK_FILE(source.Begin(offer.offer, 3, true).command == Wire::Command::Manifest);
    read.task = 3;
    CHECK_FILE(source.Read(read).command == Wire::Command::Data);
    const auto added = folder + L"\\added-after-start.bin";
    MakeFile(added);
    const auto moved = RoundTrip(source.FinishMove(3, &completed));
    CHECK_FILE(moved.command == Wire::Command::MoveEnd && FAILED(moved.error));
    CHECK_FILE(completed.empty());
    CHECK_FILE(std::filesystem::exists(path) && std::filesystem::exists(added));
}

void TestPasteRelay(const ScratchDirectory& scratch)
{
    const auto path = scratch.Path(L"pasted-source.bin");
    MakeFile(path, true);
    Candidate candidate;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{path}, true, 9}, candidate) == S_OK);
    SourceSession sending;
    Wire::Packet offer;
    CHECK_FILE(sending.Offer(candidate, offer) == S_OK);
    unsigned opened = 0;
    unsigned openedBefore = 0;
    uint64_t activePaste = 0;
    bool closeAfterCompletion = false;
    std::shared_ptr<RemoteSession> target;
    std::shared_ptr<RemoteSession> source;
    source = RemoteSession::Attach([&](const Wire::Packet& input) {
        const auto packet = RoundTrip(input);
        switch (packet.command) {
        case Wire::Command::Begin:
            ++opened;
            source->Receive(RoundTrip(sending.Begin(packet.offer, packet.task)));
            return true;
        case Wire::Command::Read:
            if (closeAfterCompletion) {
                Wire::Packet finished;
                finished.command = Wire::Command::PasteEnd;
                finished.task = activePaste;
                target->Receive(RoundTrip(finished));
                target->Disconnect();
                return true;
            }
            source->Receive(RoundTrip(sending.Read(packet)));
            return true;
        case Wire::Command::Cancel:
            sending.Cancel(packet.task);
            return true;
        default:
            return false;
        }
    });
    source->Receive(offer);
    bool ready = false;
    bool received = false;
    target = RemoteSession::Attach([&](const Wire::Packet& input) {
        const auto packet = RoundTrip(input);
        Wire::Packet reply;
        reply.task = packet.task;
        switch (packet.command) {
        case Wire::Command::PastePrepare:
            CHECK_FILE(opened == openedBefore);
            reply.command = ready ? Wire::Command::PasteReady : Wire::Command::PasteEnd;
            reply.error = ready ? S_OK : HRESULT_FROM_WIN32(ERROR_RETRY);
            target->Receive(RoundTrip(reply));
            return true;
        case Wire::Command::PasteStart:
            CHECK_FILE(opened == openedBefore + 1 && packet.files.size() == 1);
            CHECK_FILE(packet.files[0].size == LargeOffset + Contents.size());
            activePaste = packet.task;
            reply.command = Wire::Command::PasteRead;
            reply.request = 1;
            reply.offset = LargeOffset;
            reply.length = static_cast<DWORD>(Contents.size());
            target->Receive(RoundTrip(reply));
            return true;
        case Wire::Command::PasteData:
            CHECK_FILE(packet.request == 1 && packet.bytes == std::vector<BYTE>(Contents.begin(), Contents.end()));
            received = true;
            reply.command = Wire::Command::PasteEnd;
            target->Receive(RoundTrip(reply));
            return true;
        case Wire::Command::PasteCancel:
            return true;
        default:
            return false;
        }
    });
    const auto cancelled = [] { return false; };
    target->EnablePaste(true);
    CHECK_FILE(target->CanPaste());
    CHECK_FILE(target->PasteFrom(source, offer.offer, cancelled) == HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK_FILE(opened == 0 && !received);
    ready = true;
    DWORD supplied = 0;
    CHECK_FILE(target->PasteFrom(source, offer.offer, cancelled, [&supplied](DWORD bytes) { supplied += bytes; }) == S_OK);
    CHECK_FILE(opened == 1 && received && supplied == Contents.size());
    openedBefore = opened;
    closeAfterCompletion = true;
    CHECK_FILE(target->PasteFrom(source, offer.offer, cancelled) == S_OK);
    CHECK_FILE(!target->CanPaste());
}

void TestMoveAfterPaste()
{
    bool targetCommitted = false;
    HRESULT targetResult = E_FAIL;
    HRESULT moveResult = E_ACCESSDENIED;
    unsigned opened = 0;
    unsigned commits = 0;
    std::shared_ptr<RemoteSession> source;
    std::shared_ptr<RemoteSession> target;
    source = RemoteSession::Attach([&](const Wire::Packet& input) {
        const auto packet = RoundTrip(input);
        Wire::Packet reply;
        reply.task = packet.task;
        switch (packet.command) {
        case Wire::Command::BeginMove:
            ++opened;
            reply.command = Wire::Command::Manifest;
            reply.files.push_back({L"empty.txt", 0, {}, false});
            break;
        case Wire::Command::FinishMove:
            CHECK_FILE(targetCommitted);
            ++commits;
            reply.command = Wire::Command::MoveEnd;
            reply.error = moveResult;
            break;
        case Wire::Command::Cancel:
            return true;
        default:
            return false;
        }
        source->Receive(RoundTrip(reply));
        return true;
    });
    target = RemoteSession::Attach([&](const Wire::Packet& input) {
        const auto packet = RoundTrip(input);
        Wire::Packet reply;
        reply.task = packet.task;
        if (packet.command == Wire::Command::PastePrepareTo) {
            CHECK_FILE(packet.destination == 9);
            targetCommitted = false;
            reply.command = Wire::Command::PasteReady;
        }
        else if (packet.command == Wire::Command::PasteStart) {
            targetCommitted = targetResult == S_OK;
            reply.command = Wire::Command::PasteEnd;
            reply.error = targetResult;
        }
        else
            return packet.command == Wire::Command::PasteCancel;
        target->Receive(RoundTrip(reply));
        return true;
    });
    Wire::Packet offer;
    offer.command = Wire::Command::Offer;
    offer.offer = 1;
    offer.cut = true;
    offer.files.push_back({L"empty.txt", 0, {}, false});
    source->Receive(RoundTrip(offer));
    target->EnablePaste(true);
    const auto running = [] { return false; };
    const auto authorize = [] { return true; };
    const auto denied = [] { return false; };

    CHECK_FILE(target->PasteFrom(source, offer.offer, running, {}, 9, true) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED));
    source->EnableMove(true);
    CHECK_FILE(target->PasteFrom(source, offer.offer, running, {}, 0, true) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED));
    CHECK_FILE(opened == 0 && commits == 0);
    CHECK_FILE(target->PasteFrom(source, offer.offer, running, {}, 9, true, authorize) == E_FAIL);
    CHECK_FILE(opened == 1 && commits == 0);
    targetResult = S_OK;
    CHECK_FILE(target->PasteFrom(source, offer.offer, running, {}, 9, true, denied) == MoveIncomplete);
    CHECK_FILE(opened == 2 && commits == 0);
    CHECK_FILE(target->PasteFrom(source, offer.offer, running, {}, 9, true, authorize) == MoveIncomplete);
    CHECK_FILE(opened == 3 && commits == 1 && !source->Offers().empty());
    moveResult = S_OK;
    CHECK_FILE(target->PasteFrom(source, offer.offer, running, {}, 9, true, authorize) == S_OK);
    CHECK_FILE(opened == 4 && commits == 2 && source->Offers().empty());
}

void TestDirectFileCopy(const ScratchDirectory& scratch)
{
    const auto folder = scratch.Path(L"direct-source");
    const auto output = scratch.Path(L"direct-output");
    const auto retry = scratch.Path(L"direct-retry");
    CHECK_FILE(CreateDirectoryW(folder.c_str(), nullptr));
    CHECK_FILE(CreateDirectoryW(output.c_str(), nullptr));
    CHECK_FILE(CreateDirectoryW(retry.c_str(), nullptr));
    CHECK_FILE(CreateDirectoryW((folder + L"\\empty").c_str(), nullptr));
    const std::wstring name = L"\\\u7cfb\u7edf.txt";
    MakeFile(folder + name);
    ClipboardPaths selection;
    selection.paths = {folder};
    Candidate candidate;
    CHECK_FILE(CaptureCandidate(selection, candidate) == S_OK);
    std::shared_ptr<Source> source;
    CHECK_FILE(OpenSource(candidate, source) == S_OK);

    class FragmentedSource : public Source {
    public:
        explicit FragmentedSource(std::shared_ptr<Source> source) : source(std::move(source)) {}
        const std::vector<Descriptor>& Files() const override { return source->Files(); }
        HRESULT ReadAt(size_t index, uint64_t offset, void* buffer, DWORD length, DWORD& count) override
        {
            ++reads;
            if (fail && offset != 0)
                return STG_E_READFAULT;
            return source->ReadAt(index, offset, buffer, (std::min)(DWORD(2), length), count);
        }
        void Cancel() override { source->Cancel(); }
        size_t reads = 0;
        bool fail = false;
    private:
        std::shared_ptr<Source> source;
    } fragments(source);

    const auto active = [] { return false; };
    CHECK_FILE(CopyToDirectory(output, fragments, active) == S_OK);
    CHECK_FILE(fragments.reads == 2);
    {
        TestHandle file(CreateFileW((output + L"\\direct-source" + name).c_str(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        std::array<BYTE, 8> bytes{};
        DWORD read = 0;
        CHECK_FILE(ReadFile(file.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr));
        CHECK_FILE(read == Contents.size() && std::equal(Contents.begin(), Contents.end(), bytes.begin()));
    }
    CHECK_FILE(std::filesystem::is_empty(output + L"\\direct-source\\empty"));
    CHECK_FILE(std::distance(std::filesystem::directory_iterator(output), std::filesystem::directory_iterator()) == 1);
    CHECK_FILE(std::filesystem::exists(folder + name));
    CHECK_FILE(CopyToDirectory(output, fragments, active) == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS));
    CHECK_FILE(fragments.reads == 2);

    fragments.reads = 0;
    fragments.fail = true;
    CHECK_FILE(CopyToDirectory(retry, fragments, active) == STG_E_READFAULT);
    CHECK_FILE(std::filesystem::is_empty(retry));
    fragments.reads = 0;
    fragments.fail = false;
    CHECK_FILE(CopyToDirectory(retry, fragments, [&] { return fragments.reads != 0; }) ==
        HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
    CHECK_FILE(std::filesystem::is_empty(retry));
    SharedDestination selected;
    CHECK_FILE(CaptureSharedDestination(retry, selected) == S_OK);
    CHECK_FILE(CopyToDirectory(selected, fragments, active) == S_OK);
    const auto moved = scratch.Path(L"direct-moved");
    CHECK_FILE(MoveFileW(retry.c_str(), moved.c_str()));
    CHECK_FILE(CreateDirectoryW(retry.c_str(), nullptr));
    CHECK_FILE(CopyToDirectory(selected, fragments, active) == HRESULT_FROM_WIN32(ERROR_RETRY));
    CHECK_FILE(std::filesystem::is_empty(retry));
}

void TestDataChannel()
{
    WSADATA data{};
    CHECK_FILE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
    struct Winsock { ~Winsock() { WSACleanup(); } } winsock;
    struct Listener {
        SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        Listener()
        {
            CHECK_FILE(socket != INVALID_SOCKET);
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            CHECK_FILE(bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
            CHECK_FILE(listen(socket, 2) == 0);
            int length = sizeof(address);
            CHECK_FILE(getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        }
        ~Listener() { closesocket(socket); }
    } listener, differentPort;
    struct Socket {
        SOCKET value;
        ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
    } viewer{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    CHECK_FILE(viewer.value != INVALID_SOCKET && connect(viewer.value,
        reinterpret_cast<sockaddr*>(&listener.address), sizeof(listener.address)) == 0);
    Socket server{accept(listener.socket, nullptr, nullptr)};
    CHECK_FILE(server.value != INVALID_SOCKET);
    Channel::Endpoints viewerEndpoints;
    CHECK_FILE(viewerEndpoints.Read(viewer.value));
    const auto invite = Channel::Invitation::Issue(server.value);
    CHECK_FILE(invite != nullptr);

    Wire::Packet offer;
    offer.command = Wire::Command::ChannelOffer;
    offer.channelTicket = invite->Key();
    std::vector<BYTE> frame;
    CHECK_FILE(Wire::Encode(offer, frame));
    BYTE headerBytes[Wire::HeaderBytes];
    std::memcpy(headerBytes, frame.data(), sizeof(headerBytes));
    Wire::Header header;
    Wire::Packet decoded;
    CHECK_FILE(Wire::ReadHeader(headerBytes, header) &&
        Wire::Decode(header, {frame.begin() + Wire::HeaderBytes, frame.end()}, decoded) &&
        decoded.channelTicket == invite->Key());

    const auto attach = [](SOCKET listening, const Channel::Endpoints& endpoints, const Channel::Ticket& key) {
        auto client = std::async(std::launch::async, [&] { return Channel::Connect(endpoints, key); });
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listening, &readable);
        timeval timeout{3, 0};
        CHECK_FILE(select(0, &readable, nullptr, nullptr, &timeout) == 1);
        Socket incoming{accept(listening, nullptr, nullptr)};
        CHECK_FILE(incoming.value != INVALID_SOCKET);
        DWORD milliseconds = 3000;
        CHECK_FILE(setsockopt(incoming.value, SOL_SOCKET, SO_RCVTIMEO,
            reinterpret_cast<char*>(&milliseconds), sizeof(milliseconds)) == 0);
        constexpr char version[] = "RFB 003.008\n";
        CHECK_FILE(send(incoming.value, version, sizeof(version) - 1, 0) == sizeof(version) - 1);
        char greeting[sizeof(Channel::Greeting) - 1];
        CHECK_FILE(recv(incoming.value, greeting, sizeof(greeting), MSG_WAITALL) == sizeof(greeting) &&
            std::memcmp(greeting, Channel::Greeting, sizeof(greeting)) == 0);
        Channel::Ticket received;
        CHECK_FILE(recv(incoming.value, reinterpret_cast<char*>(received.data()), static_cast<int>(received.size()),
            MSG_WAITALL) == received.size());
        const bool accepted = Channel::Invitation::Accept(std::exchange(incoming.value, INVALID_SOCKET), received);
        auto connection = client.get();
        CHECK_FILE(accepted == static_cast<bool>(connection));
        return connection;
    };

    auto wrongEndpoints = viewerEndpoints;
    reinterpret_cast<sockaddr_in&>(wrongEndpoints.peer).sin_port = differentPort.address.sin_port;
    CHECK_FILE(!attach(differentPort.socket, wrongEndpoints, invite->Key()));
    CHECK_FILE(!attach(listener.socket, viewerEndpoints, Channel::Ticket{}));
    const auto clientChannel = attach(listener.socket, viewerEndpoints, invite->Key());
    const auto serverChannel = invite->Wait();
    CHECK_FILE(clientChannel && serverChannel);
    CHECK_FILE(!attach(listener.socket, viewerEndpoints, invite->Key()));

    Wire::Packet chunk;
    chunk.command = Wire::Command::Data;
    chunk.task = 4;
    chunk.request = 7;
    chunk.bytes.assign(Wire::ChunkBytes, 0x81);
    CHECK_FILE(serverChannel->Send(chunk));
    CHECK_FILE(clientChannel->Receive(Wire::Command::Data, decoded) && decoded.task == 4 &&
        decoded.request == 7 && decoded.bytes == chunk.bytes);
    chunk.command = Wire::Command::PasteData;
    CHECK_FILE(clientChannel->Send(chunk));
    CHECK_FILE(serverChannel->Receive(Wire::Command::PasteData, decoded) && decoded.bytes == chunk.bytes);
    CHECK_FILE(!clientChannel->Send(offer));
    auto wait = std::async(std::launch::async, [&] { return serverChannel->Receive(Wire::Command::PasteData, decoded); });
    invite->Revoke();
    CHECK_FILE(wait.wait_for(std::chrono::seconds(2)) == std::future_status::ready && !wait.get());
    CHECK_FILE(!clientChannel->Receive(Wire::Command::Data, decoded));
    const auto revoked = Channel::Invitation::Issue(server.value);
    CHECK_FILE(revoked != nullptr);
    revoked->Revoke();
    CHECK_FILE(!attach(listener.socket, viewerEndpoints, revoked->Key()));
}

void TestStableSource(const ScratchDirectory& scratch)
{
    const auto path = scratch.Path(L"document.bin");
    const auto renamed = scratch.Path(L"moved.bin");
    MakeFile(path);
    ClipboardPaths selection{{path}, true, 17};
    Candidate stale;
    CHECK_FILE(CaptureCandidate(selection, stale) == S_OK);
    CHECK_FILE(stale.cut && stale.sequence == 17);
    CHECK_FILE(stale.files[0].identity.size == Contents.size());
    CHECK_FILE(MoveFileW(path.c_str(), renamed.c_str()));
    MakeFile(path);

    std::shared_ptr<Source> source;
    CHECK_FILE(OpenSource(stale, source) == HRESULT_FROM_WIN32(ERROR_FILE_INVALID));
    CHECK_FILE(!source);
    Candidate accepted;
    CHECK_FILE(CaptureCandidate(selection, accepted) == S_OK);
    CHECK_FILE(OpenSource(accepted, source) == S_OK);
    std::shared_ptr<Source> independent;
    CHECK_FILE(OpenSource(accepted, independent) == S_OK);

    const auto duringTransfer = scratch.Path(L"moved-during-read.bin");
    CHECK_FILE(MoveFileW(path.c_str(), duringTransfer.c_str()));
    MakeFile(path);
    Candidate later;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{path}, false, 18}, later) == S_OK);
    CHECK_FILE(!later.cut && later.sequence == 18);
    accepted = {};

    source->Cancel();
    std::array<BYTE, 4> bytes = {};
    DWORD read = 0;
    CHECK_FILE(source->ReadAt(0, 0, bytes.data(), static_cast<DWORD>(bytes.size()), read) ==
        HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
    CHECK_FILE(read == 0);
    CHECK_FILE(independent->ReadAt(0, 0, bytes.data(), static_cast<DWORD>(bytes.size()), read) == S_OK);
    CHECK_FILE(read == bytes.size() && bytes == Contents);
    CHECK_FILE(independent->ReadAt(0, 0, bytes.data(), MaxReadBytes + 1, read) == E_INVALIDARG);
    CHECK_FILE(read == 0);
}

void TestDataObject(const ScratchDirectory& scratch)
{
    const auto folder = scratch.Path(L"files");
    const auto nested = scratch.Path(L"files\\\u5b50\u6587\u4ef6.bin");
    CHECK_FILE(CreateDirectoryW(folder.c_str(), nullptr));
    MakeFile(nested, true);
    Candidate candidate;
    CHECK_FILE(CaptureCandidate(ClipboardPaths{{folder}, true, 0}, candidate) == S_OK);
    CHECK_FILE(candidate.files.size() == 1 && candidate.files[0].identity.directory);

    std::shared_ptr<Source> source;
    CHECK_FILE(OpenSource(candidate, source) == S_OK);
    CHECK_FILE(source->Files().size() == 2);
    CHECK_FILE(source->Files()[1].size == LargeOffset + Contents.size());

    ComPtr<IDataObject> object;
    CHECK_FILE(CreateDataObject(source, object.GetAddressOf()) == S_OK);
    auto descriptors = Format(L"FileGroupDescriptorW", TYMED_HGLOBAL);
    Medium descriptorMedium;
    CHECK_FILE(object->GetData(&descriptors, &descriptorMedium.value) == S_OK);
    const auto group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(descriptorMedium.value.hGlobal));
    CHECK_FILE(group != nullptr);
    CHECK_FILE(group->cItems == 2);
    CHECK_FILE(group->fgd[0].dwFileAttributes == FILE_ATTRIBUTE_DIRECTORY);
    CHECK_FILE(std::wstring(group->fgd[1].cFileName) == L"files\\\u5b50\u6587\u4ef6.bin");
    CHECK_FILE((uint64_t(group->fgd[1].nFileSizeHigh) << 32 | group->fgd[1].nFileSizeLow) ==
        LargeOffset + Contents.size());
    GlobalUnlock(descriptorMedium.value.hGlobal);

    auto effect = Format(L"Preferred DropEffect", TYMED_HGLOBAL);
    Medium effectMedium;
    CHECK_FILE(object->GetData(&effect, &effectMedium.value) == S_OK);
    const auto mode = static_cast<DWORD*>(GlobalLock(effectMedium.value.hGlobal));
    CHECK_FILE(mode && *mode == DROPEFFECT_COPY);
    GlobalUnlock(effectMedium.value.hGlobal);
    ComPtr<IEnumFORMATETC> formats;
    CHECK_FILE(object->EnumFormatEtc(DATADIR_GET, formats.GetAddressOf()) == S_OK);
    FORMATETC list[3] = {};
    ULONG fetched = 0;
    CHECK_FILE(formats->Next(ARRAYSIZE(list), list, &fetched) == S_OK && fetched == 3);

    auto contents = Format(L"FileContents", TYMED_ISTREAM);
    CHECK_FILE(object->QueryGetData(&contents) == S_OK);
    Medium file;
    CHECK_FILE(object->GetData(&contents, &file.value) == DV_E_LINDEX);
    contents.lindex = 0;
    CHECK_FILE(object->GetData(&contents, &file.value) == DV_E_LINDEX);
    contents.lindex = 3;
    CHECK_FILE(object->GetData(&contents, &file.value) == DV_E_LINDEX);
    contents.lindex = 1;
    CHECK_FILE(object->GetData(&contents, &file.value) == S_OK);
    CHECK_FILE(file.value.tymed == TYMED_ISTREAM && file.value.pstm);

    ComPtr<IDataObjectAsyncCapability> async;
    CHECK_FILE(object.As(&async) == S_OK);
    BOOL active = FALSE;
    CHECK_FILE(async->StartOperation(nullptr) == S_OK);
    CHECK_FILE(async->InOperation(&active) == S_OK && active);
    CHECK_FILE(async->EndOperation(S_OK, nullptr, DROPEFFECT_COPY) == S_OK);
    CHECK_FILE(async->InOperation(&active) == S_OK && !active);
    async.Reset();
    object.Reset();
    source.reset();

    auto stream = file.value.pstm;
    LARGE_INTEGER movement = {};
    movement.QuadPart = LargeOffset;
    ULARGE_INTEGER position = {};
    CHECK_FILE(stream->Seek(movement, STREAM_SEEK_SET, &position) == S_OK && position.QuadPart == LargeOffset);
    STATSTG stat = {};
    CHECK_FILE(stream->Stat(&stat, STATFLAG_NONAME) == S_OK);
    CHECK_FILE(stat.cbSize.QuadPart == LargeOffset + Contents.size());

    ComPtr<IStream> copy;
    CHECK_FILE(stream->Clone(copy.GetAddressOf()) == S_OK);
    std::array<BYTE, 4> bytes = {};
    ULONG read = 0;
    CHECK_FILE(stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read) == S_OK);
    CHECK_FILE(read == bytes.size() && bytes == Contents);
    CHECK_FILE(stream->Read(bytes.data(), 1, &read) == S_FALSE && read == 0);
    CHECK_FILE(copy->Read(bytes.data(), 1, &read) == S_OK && read == 1 && bytes[0] == Contents[0]);
    movement.QuadPart = -2;
    CHECK_FILE(copy->Seek(movement, STREAM_SEEK_END, &position) == S_OK &&
        position.QuadPart == LargeOffset + 2);
    CHECK_FILE(copy->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read) == S_FALSE);
    CHECK_FILE(read == 2 && bytes[0] == Contents[2] && bytes[1] == Contents[3]);
}

}

int TestClipboardFiles()
{
    const ScratchDirectory scratch;
    TestNames();
    TestStableSource(scratch);
    TestDataObject(scratch);
    TestSourceSession(scratch);
    TestRemovedOffers(scratch);
    TestRemoteFile(scratch);
    TestMoveAuthorization(scratch);
    TestPasteRelay(scratch);
    TestMoveAfterPaste();
    TestDirectFileCopy(scratch);
    TestDataChannel();
    return checks;
}

int TestClipboardFilesInWindowStation()
{
    // This mode runs in a separate test process. Only the private, non-visible
    // window station can reach the clipboard-writing fixture.
    const HWINSTA original = GetProcessWindowStation();
    const auto name = L"UltraVNCClipboardTest-" + std::to_wstring(GetCurrentProcessId());
    const HWINSTA station = CreateWindowStationW(name.c_str(), 0, WINSTA_ALL_ACCESS, nullptr);
    CHECK_FILE(station && station != original);
    CHECK_FILE(SetProcessWindowStation(station) && GetProcessWindowStation() == station);
    USEROBJECTFLAGS flags = {};
    CHECK_FILE(GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), nullptr) &&
        !(flags.dwFlags & WSF_VISIBLE));
    const HDESK desktop = CreateDesktopW(L"ClipboardTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    CHECK_FILE(desktop && SetThreadDesktop(desktop));
    CHECK_FILE(SUCCEEDED(OleInitialize(nullptr)));
    struct OleScope { ~OleScope() { OleUninitialize(); } } ole;
    const HWND owner = CreateWindowExW(0, L"STATIC", L"Clipboard fixture", WS_OVERLAPPEDWINDOW, 0, 0, 450, 350,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK_FILE(owner != nullptr);
    struct WindowScope { HWND window; ~WindowScope() { DestroyWindow(window); } } window{owner};
    const ScratchDirectory scratch;
    TestWindowsClipboard(owner, scratch);
    TestNativeText(owner);
    TestNativeClipboardContent(owner);
    TestShareMenuCommands(scratch);
    TestWorkspaceNativeFormats(owner);
    TestWorkspaceClipboard(owner);
    TestExplorerPaste(owner, scratch, false);
    const ScratchDirectory withNewClipboard;
    TestExplorerPaste(owner, withNewClipboard, true);
    const ScratchDirectory direct;
    const auto sequence = GetClipboardSequenceNumber();
    TestDirectFileCopy(direct);
    CHECK_FILE(GetClipboardSequenceNumber() == sequence);
    return checks;
}
