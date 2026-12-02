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
    DWORD sequence = 0;
    std::wstring path;
};

// Both operations must run on an OLE-initialized STA in the interactive desktop.
HRESULT CaptureExplorerFolder(ExplorerFolder& target);
HRESULT PasteIntoExplorer(const ExplorerFolder& target, std::shared_ptr<Source> source,
    const std::function<bool()>& cancelled);

// Uses the Shell's native background paste verb for an already resolved folder view.
HRESULT PasteIntoFolderView(IShellView* view, HWND owner, DWORD sequence, std::shared_ptr<Source> source,
    const std::function<bool()>& stillCurrent, const std::function<bool()>& cancelled,
    const std::function<bool()>& exactFolder = {});

}
