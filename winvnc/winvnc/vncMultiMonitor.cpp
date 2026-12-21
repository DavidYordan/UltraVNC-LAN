// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.
//


// System headers
#include <assert.h>
#include "stdhdrs.h"
#include <algorithm>
#include <climits>

// Custom headers
//#include <WinAble.h>
#include <omnithread.h>
#include "winvnc.h"
#include "vnchooks/VNCHooks.h"
#include "vncserver.h"
#include "vnckeymap.h"
#include "rfbRegion.h"
#include "rfbRect.h"
#include "vncdesktop.h"
// Modif rdv@2002 - v1.1.x - VideoDriver
#include "vncOSVersion.h"

#include "mmsystem.h" // sf@2002
#include "vncdesktopthread.h"
#include "common/win32_helpers.h"

bool
vncDesktop::Checkmonitors()
{
	std::fill_n(mymonitor, _countof(mymonitor), monitor{});
	devicenaamToPosMap.clear();
	int nextSecondary = 1;
	monitor& primary = mymonitor[MULTI_MON_PRIMARY];
	for (DWORD i = 0; ; ++i) {
		DISPLAY_DEVICE device{};
		device.cb = sizeof(device);
		if (!EnumDisplayDevicesA(nullptr, i, &device, 0))
			break;
		if (!(device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
			(device.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER))
			continue;

		DEVMODE mode{};
		mode.dmSize = sizeof(mode);
		if (!EnumDisplaySettings(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode) ||
			!mode.dmPelsWidth || !mode.dmPelsHeight ||
			mode.dmPelsWidth > USHRT_MAX || mode.dmPelsHeight > USHRT_MAX)
			continue;

		const monitor display{static_cast<int>(mode.dmPelsWidth), static_cast<int>(mode.dmPelsHeight),
			static_cast<int>(mode.dmBitsPerPel), static_cast<int>(mode.dmPosition.x), static_cast<int>(mode.dmPosition.y)};
		if ((device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) && !primary.Width) {
			primary = display;
		} else {
			if (nextSecondary == MULTI_MON_ALL)
				continue;
			mymonitor[nextSecondary++] = display;
		}
		devicenaamToPosMap.emplace(device.DeviceName, display);
	}

	if (!primary.Width && nextSecondary > 1) {
		std::copy(mymonitor + 1, mymonitor + nextSecondary, mymonitor);
		--nextSecondary;
	}
	const bool hasDisplayMode = primary.Width > 0;
	if (!hasDisplayMode) {
		// The console can still expose a GDI screen when there is no attached
		// monitor with a queryable current mode.
		if (HDC screen = GetDC(nullptr)) {
			primary = monitor{GetDeviceCaps(screen, HORZRES), GetDeviceCaps(screen, VERTRES),
				GetDeviceCaps(screen, BITSPIXEL) * GetDeviceCaps(screen, PLANES), 0, 0};
			ReleaseDC(nullptr, screen);
		}
		vnclog.Print(LL_INTINFO, VNCLOG("GDI screen dimensions: %d x %d\n"), primary.Width, primary.Height);
	}
	nr_monitors = primary.Width > 0 && primary.Height > 0 ? nextSecondary : 0;

	monitor& all = mymonitor[MULTI_MON_ALL];
	all = monitor{GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
		primary.Depth, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN)};
	if (nr_monitors <= 1 || all.Width <= 0 || all.Height <= 0)
		all = primary;
	devicenaamToPosMap.emplace("MULTI_MON_ALL", all);
	return hasDisplayMode;
}
