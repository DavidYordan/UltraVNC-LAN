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

inline unsigned RemoteScanCode(unsigned virtualKey, unsigned scan, bool extended)
{
    // These virtual keys have a fixed physical identity. Remote input can
    // describe the same press with different scan fields on down and up.
    switch (virtualKey) {
    case VK_PACKET: return 0;
    case VK_SNAPSHOT: return 0x54;
    case VK_PAUSE: case VK_CANCEL: return 0xc6;
    case VK_CAPITAL: return 0x3a;
    case VK_NUMLOCK: return 0x45;
    case VK_LSHIFT: return 0x2a;
    case VK_RSHIFT: return 0x36;
    case VK_LCONTROL: return 0x1d;
    case VK_RCONTROL: return 0x9d;
    case VK_LMENU: return 0x38;
    case VK_RMENU: return 0xb8;
    }
    if (scan && scan < 0x7f)
        return PhysicalScanCode(scan, extended);
    const unsigned mapped = MapVirtualKeyW(virtualKey, MAPVK_VK_TO_VSC_EX);
    const unsigned code = mapped & 0xff;
    return code && code < 0x7f ? PhysicalScanCode(code, (mapped & 0xff00) == 0xe000) : 0;
}

class InjectedLockTaps
{
public:
    bool Repeats(HWND destination, DWORD time) const
    {
        // An upstream remote control can resend a complete tap to reconcile
        // the local state of a lock key consumed by the focused Viewer.
        return viewport_ && destination == viewport_ && time - release_ <= 90;
    }

    void Released(HWND destination, DWORD time)
    {
        viewport_ = destination;
        release_ = time;
    }

private:
    HWND viewport_ = nullptr;
    DWORD release_ = 0;
};

class LowLevelHook
{
public:
	static void Initialize(HINSTANCE instance);
	static void Release();
	static void SetRemoteInputEnabled(HWND viewport, bool enabled, bool physicalKeys = false);
	static bool ForwardsPhysicalKeys(HWND viewport);
};
