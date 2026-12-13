// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>

namespace CursorObservation {
constexpr wchar_t SinkClass[] = L"WinVNC desktop sink";
constexpr wchar_t Message[] = L"UltraVNC-LAN.CursorObserved";
constexpr wchar_t Active[] = L"UltraVNC-LAN.CursorObserverActive";
constexpr wchar_t LastCursor[] = L"UltraVNC-LAN.LastObservedCursor";
constexpr wchar_t LastWindow[] = L"UltraVNC-LAN.LastObservedCursorWindow";

inline HCURSOR GlobalCursor()
{
    struct CursorInfo { DWORD size, flags; HCURSOR cursor; POINT position; };
    using ReadCursor = BOOL (WINAPI*)(CursorInfo*);
    static const auto read = reinterpret_cast<ReadCursor>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetCursorInfo"));
    CursorInfo current{sizeof(current)};
    return read && read(&current) ? current.cursor : nullptr;
}
}
