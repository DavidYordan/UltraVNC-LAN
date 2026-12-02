#pragma once

#include "ClipboardFiles.h"

namespace ClipboardFiles {

// The catalogue contains references and file identities for this Windows user and session.
HRESULT SaveSharedSelection(const ClipboardPaths& selection);
HRESULT ReadSharedSelections(std::vector<std::wstring>& seen, std::vector<Candidate>& selections);

// Returns an impersonation token for the desktop shell. Close it with CloseHandle.
HANDLE OpenShareUserToken();

// Starts the local COM server only when Explorer activates an installed share verb.
bool RunShareCommand(int& exitCode);

}
