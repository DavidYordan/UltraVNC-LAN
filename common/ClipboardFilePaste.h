#pragma once

#include "ClipboardFiles.h"
#include <condition_variable>
#include <functional>
#include <mutex>

struct IShellView;

namespace ClipboardFiles {

struct ExplorerFolder {
    HWND window = nullptr;
    HWND view = nullptr;
    HWND focus = nullptr;
    DWORD process = 0;
    std::wstring path;
};

struct ClipboardStamp {
    DWORD sequence = GetClipboardSequenceNumber();
    HWND owner = GetClipboardOwner();

    bool operator==(const ClipboardStamp& other) const
    {
        return sequence == other.sequence && owner == other.owner;
    }
};

// A queued write may follow a newer publication made by the same
// coordinator. A local application taking ownership still invalidates it.
inline ClipboardStamp ClipboardWriteBaseline(ClipboardStamp input, ClipboardStamp current, ClipboardStamp published)
{
    return published.sequence && current == published ? published : input;
}

// Called on an OLE-initialized STA. The clipboard lock covers the final ownership check.
HRESULT PublishFileClipboard(IDataObject* object, ClipboardStamp expected, const std::function<bool()>& stillCurrent);
bool HasNativeClipboardContent();
uint32_t NativeClipboardFormats();
struct NativeClipboardRead {
    ClipboardStamp opened{0, nullptr};
    uint32_t advertised = 0;
    uint32_t pending = 0;
    HRESULT formatError = S_OK;
};
HRESULT ReadNativeClipboardContent(NativeClipboardData& content, DWORD& sequence,
    NativeClipboardRead* details = nullptr, uint32_t requested = NativeFormatMask);
NativeClipboardData NativeTextContent(const std::wstring& text);
HRESULT PublishNativeClipboardContent(HWND window, const NativeClipboardData& content, ClipboardStamp expected,
    const std::function<bool()>& stillCurrent, DWORD* sequence = nullptr, uint32_t pending = 0);
HRESULT ClearNativeClipboard(HWND owner, ClipboardStamp expected);

// One clipboard revision. A Win32 reader can request an advertised format while
// its bytes are still arriving. Completion never needs to open the clipboard.
class NativeClipboardPayload {
public:
    void Update(std::shared_ptr<const NativeClipboardData> content, uint32_t pending);
    bool Render(UINT format);

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::shared_ptr<const NativeClipboardData> content_;
    uint32_t pending_ = 0;
};

struct NativeClipboardRevision {
    uint32_t id = 0;
    uint32_t pending = 0;
    std::shared_ptr<const NativeClipboardData> content;
};

// Observed and read by a single worker in its interactive Windows window station.
class NativeClipboardCapture {
public:
    void Start(ClipboardStamp baseline);
    bool Observe(ClipboardStamp stamp);
    bool Read();
    const NativeClipboardRevision& Revision() const { return revision_; }
    ClipboardStamp Stamp() const { return stamp_; }
    HRESULT ReadStatus() const { return readStatus_; }
    bool NeedsRead() const { return requested_ != 0; }

private:
    ClipboardStamp stamp_{0, nullptr};
    NativeClipboardRevision revision_;
    ULONGLONG readUntil_ = 0;
    uint32_t requested_ = 0;
    bool readTextFirst_ = false;
    HRESULT readStatus_ = S_OK;
};
HRESULT PublishTextClipboard(HWND window, const std::wstring& text, ClipboardStamp expected,
    const std::function<bool()>& stillCurrent, DWORD* sequence = nullptr);
void ReleaseFileClipboard(IDataObject* object);

// Both operations must run on an OLE-initialized STA in the interactive desktop.
HRESULT CaptureExplorerFolder(ExplorerFolder& target);
HRESULT PasteIntoExplorer(const ExplorerFolder& target, std::shared_ptr<Source> source,
    const std::function<bool()>& cancelled);

// Uses the Shell's native background paste verb for an already resolved folder view.
HRESULT PasteIntoFolderView(IShellView* view, HWND owner, DWORD sequence, std::shared_ptr<Source> source,
    const std::function<bool()>& stillCurrent, const std::function<bool()>& cancelled,
    const std::function<bool()>& exactFolder = {});

}
