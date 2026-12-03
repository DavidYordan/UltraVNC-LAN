// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.
//
 

// This is the source for the low-level keyboard hook, which allows intercepting and sending
// special keys (such as ALT,CTRL, ALT+TAB, etc) to the VNCServer side.
// written by Assaf Gordon (Assaf@mazleg.com), 10/9/2003


#pragma once
#include <winsock2.h>
#include <windows.h>

inline constexpr UINT WM_REMOTE_PHYSICAL_KEY = WM_APP + 42;

inline constexpr unsigned PhysicalScanCode(unsigned scan, bool extended)
{
    // Right Shift has its own scan code, with no E0 prefix. Some injected
    // Windows events still mark it as extended.
    return scan | ((extended && scan != 0x36) ? 0x80u : 0u);
}

class LowLevelHook
{
public:
	static void Initialize(HINSTANCE instance);
	static void Release();
	static void SetRemoteInputEnabled(HWND viewport, bool enabled, bool physicalKeys = false);
	static bool ForwardsPhysicalKeys(HWND viewport);
};
