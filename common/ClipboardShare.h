#pragma once

#include "ClipboardFiles.h"

namespace ClipboardFiles {

// The catalogue contains references and file identities for this Windows user and session.
HRESULT SaveSharedSelection(const ClipboardPaths& selection);
// Record names removed since the previous successful read are reported separately.
HRESULT ReadSharedSelections(std::vector<std::wstring>& seen, std::vector<Candidate>& selections,
    std::vector<std::wstring>& removed);
HRESULT RemoveSharedSelection(const std::wstring& record);

enum class PasteConsumer { Server, Viewer };

struct SharedPasteRequest {
    uint64_t id = 0;
    SharedDestination destination;
};

HRESULT SaveSharedPasteRequest(std::wstring folder, PasteConsumer consumer);
HRESULT ReadSharedPasteRequest(PasteConsumer consumer, SharedPasteRequest& request);
HRESULT ClaimSharedPasteRequest(PasteConsumer consumer, uint64_t id, SharedDestination& destination);

// Returns an impersonation token for the desktop shell. Close it with CloseHandle.
HANDLE OpenShareUserToken();

// Starts the local COM server only when Explorer activates an installed share verb.
bool RunShareCommand(PasteConsumer consumer, int& exitCode);

}
