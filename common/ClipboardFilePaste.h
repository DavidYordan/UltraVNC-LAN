#pragma once

#include "ClipboardFiles.h"
#include <functional>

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
HRESULT ReadNativeClipboardContent(NativeClipboardData& content, DWORD& sequence);
NativeClipboardData NativeTextContent(const std::wstring& text);
HRESULT PublishNativeClipboardContent(HWND window, const NativeClipboardData& content, ClipboardStamp expected,
    const std::function<bool()>& stillCurrent, DWORD* sequence = nullptr);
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
