// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "common/WindowsSignIn.h"

namespace ViewerWindowsSignIn {
void Configure(HWND owner, const wchar_t* host, int port);
bool ReadPairedKey(const wchar_t* host, int port, WindowsSignIn::PublicKey& key);
bool LoadCredentials(const wchar_t* host, int port, const WindowsSignIn::PublicKey& key,
    WindowsSignIn::Credentials& credentials);
std::wstring VncCredentialTarget(const wchar_t* host, int port);
}
