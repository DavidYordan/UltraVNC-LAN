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

#include "LowLevelHook.h"
#include "res/resource.h"
#include <array>
#include <atomic>

namespace {
	const wchar_t remoteInputProperty[] = L"UltraVNC-LAN.RemoteInput";
	constexpr INT_PTR physicalKeyInput = 2;
	constexpr INT_PTR manualCapsInput = 4;
	HANDLE hookThread = nullptr;
	DWORD hookThreadId = 0;
	std::atomic<bool> hookInstalled{false};

	struct HookStartup {
		HINSTANCE instance;
		HANDLE ready;
	};

	HWND FocusedRemoteViewport()
	{
		const HWND foreground = GetForegroundWindow();
		DWORD process = 0;
		const DWORD thread = GetWindowThreadProcessId(foreground, &process);
		if (!thread || process != GetCurrentProcessId())
			return nullptr;

		GUITHREADINFO info = {};
		info.cbSize = sizeof(info);
		if (!GetGUIThreadInfo(thread, &info) || !info.hwndFocus ||
			(info.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) ||
			GetAncestor(info.hwndFocus, GA_ROOT) != foreground ||
			!GetPropW(info.hwndFocus, remoteInputProperty))
			return nullptr;

		return info.hwndFocus;
	}

	struct FocusedKeyPress {
		bool down = false;
		HWND viewport = nullptr;
		bool suppressed = false;
		bool mirrorAlt = false;
	};

	bool ForwardFocusedKey(FocusedKeyPress& press, HWND viewport, HWND pressTarget, UINT message,
		const KBDLLHOOKSTRUCT& key, bool down, bool allowRepeat, bool suppress = false)
	{
		const bool freshPress = down && !press.down;
		press.down = down;

		if (freshPress) {
			press.viewport = pressTarget;
			press.suppressed = suppress;
		}

		const HWND destination = press.viewport;
		const bool suppressed = press.suppressed;
		if (!down) {
			press.viewport = nullptr;
			press.suppressed = false;
		}
		if (!destination)
			return false;

		// The connection releases its keys on focus loss. Keep the rest of this
		// key press away from the local desktop and any newly focused session.
		if (destination != viewport || suppressed)
			return true;
		if (down && !freshPress && !allowRepeat)
			return true;

		DWORD keyData = 1 | ((key.scanCode & 0xff) << 16);
		if (key.flags & LLKHF_EXTENDED)
			keyData |= 1u << 24;
		if (key.flags & LLKHF_ALTDOWN)
			keyData |= 1u << 29;
		if (!freshPress)
			keyData |= 1u << 30;
		if (!down)
			keyData |= 3u << 30;

		if (PostMessageW(destination, message, key.vkCode, keyData))
			return true;
		if (freshPress) {
			press.viewport = nullptr;
			return false;
		}
		return true;
	}

	LRESULT CALLBACK KeyboardHook(int code, WPARAM message, LPARAM data)
	{
		if (code != HC_ACTION)
			return CallNextHookEx(nullptr, code, message, data);

		const auto& key = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
		const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
		const HWND viewport = FocusedRemoteViewport();

		static FocusedKeyPress printScreen;
		static FocusedKeyPress capsLock;
		static FocusedKeyPress numLock;
		FocusedKeyPress* press = nullptr;
		switch (key.vkCode) {
		case VK_SNAPSHOT: press = &printScreen; break;
		case VK_CAPITAL: press = &capsLock; break;
		case VK_NUMLOCK: press = &numLock; break;
		}
		if (press) {
			const bool suppress = viewport && key.vkCode == VK_CAPITAL && (key.flags & LLKHF_INJECTED) &&
				(reinterpret_cast<INT_PTR>(GetPropW(viewport, remoteInputProperty)) & manualCapsInput);
			if (ForwardFocusedKey(*press, viewport, viewport, static_cast<UINT>(message), key, down,
				key.vkCode == VK_SNAPSHOT, suppress))
				return 1;
			return CallNextHookEx(nullptr, code, message, data);
		}

		const bool captureSpecialKeys = (GetKeyState(VK_SCROLL) & 1) != 0;
		const bool altDown = (key.flags & LLKHF_ALTDOWN) != 0;
		const bool altKey = key.vkCode == VK_MENU || key.vkCode == VK_LMENU || key.vkCode == VK_RMENU;
		const bool localShortcut = key.vkCode == VK_SCROLL || key.vkCode == VK_PACKET ||
			key.vkCode == VK_LWIN || key.vkCode == VK_RWIN ||
			(altDown && (key.vkCode == VK_TAB || key.vkCode == VK_ESCAPE || key.vkCode == VK_SPACE));
		const bool captureCommand = captureSpecialKeys && (key.vkCode == VK_PAUSE || key.vkCode == VK_APPS);
		bool forwardNewPress = viewport && LowLevelHook::ForwardsPhysicalKeys(viewport) &&
			!localShortcut && !captureCommand;
		if (forwardNewPress && ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000))
			forwardNewPress = false;

		// Keep modifiers and ordinary keys on one ordered route even when
		// Scroll Lock enables the separate window commands.
		static std::array<FocusedKeyPress, 512> physicalPresses;
		const unsigned scan = RemoteScanCode(key.vkCode, key.scanCode & 0xff, (key.flags & LLKHF_EXTENDED) != 0);
		const unsigned keyIndex = scan ? scan : 256 + (key.vkCode & 0xff);
		const HWND physicalTarget = forwardNewPress ? viewport : nullptr;
		auto& physicalPress = physicalPresses[keyIndex];
		if (down && !physicalPress.down)
			physicalPress.mirrorAlt = altKey && !captureSpecialKeys;
		if (ForwardFocusedKey(physicalPress, viewport, physicalTarget, WM_REMOTE_PHYSICAL_KEY, key, down, true))
			return physicalPress.mirrorAlt ? CallNextHookEx(nullptr, code, message, data) : 1;
		if (!viewport)
			return CallNextHookEx(nullptr, code, message, data);

		const HWND frame = GetAncestor(viewport, GA_ROOT);
		if (!captureSpecialKeys) {
			if (key.vkCode == VK_SPACE && altDown) {
				if (!down)
					PostMessageW(frame, WM_SYSCOMMAND, SC_KEYMENU, VK_SPACE);
				return 1;
			}
			return CallNextHookEx(nullptr, code, message, data);
		}

		UINT command = 0;
		switch (key.vkCode) {
		case VK_PAUSE:
			if (down)
				command = ID_FULLSCREEN;
			break;
		case VK_LCONTROL:
		case VK_RCONTROL:
			command = down ? ID_CONN_CTLDOWN : ID_CONN_CTLUP;
			break;
		case VK_LMENU:
		case VK_RMENU:
			command = down ? ID_CONN_ALTDOWN : ID_CONN_ALTUP;
			break;
		case VK_LWIN:
			command = down ? ID_VK_LWINDOWN : ID_VK_LWINUP;
			break;
		case VK_RWIN:
			command = down ? ID_VK_RWINDOWN : ID_VK_RWINUP;
			break;
		case VK_APPS:
			command = down ? ID_VK_APPSDOWN : ID_VK_APPSUP;
			break;
		case VK_TAB:
			if (altDown) {
				if (down)
					PostMessageW(viewport, WM_KEYDOWN, VK_TAB, 0);
				return 1;
			}
			break;
		case VK_ESCAPE:
			if (altDown)
				return 1;
			break;
		}

		if (command && PostMessageW(frame, WM_SYSCOMMAND, command, 0))
			return 1;
		return CallNextHookEx(nullptr, code, message, data);
	}

	DWORD WINAPI RunKeyboardHook(LPVOID parameter)
	{
		const auto startup = *static_cast<const HookStartup*>(parameter);
		MSG message;
		PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
		const HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, startup.instance, 0);
		hookInstalled = hook != nullptr;
		SetEvent(startup.ready);
		if (!hook)
			return 0;

		while (GetMessageW(&message, nullptr, 0, 0) > 0) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		UnhookWindowsHookEx(hook);
		hookInstalled = false;
		return 0;
	}
}

void LowLevelHook::Initialize(HINSTANCE instance)
{
	const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!ready)
		return;
	HookStartup startup = {instance, ready};
	hookThread = CreateThread(nullptr, 0, RunKeyboardHook, &startup, 0, &hookThreadId);
	if (hookThread) {
		const HANDLE signals[] = {ready, hookThread};
		WaitForMultipleObjects(_countof(signals), signals, FALSE, INFINITE);
	}
	CloseHandle(ready);
}

void LowLevelHook::Release()
{
	if (!hookThread)
		return;
	PostThreadMessageW(hookThreadId, WM_QUIT, 0, 0);
	WaitForSingleObject(hookThread, INFINITE);
	CloseHandle(hookThread);
	hookThread = nullptr;
	hookThreadId = 0;
}

bool LowLevelHook::IsInstalled()
{
	return hookInstalled.load();
}

void LowLevelHook::SetRemoteInputEnabled(HWND viewport, bool enabled, bool physicalKeys, bool manualCapsLock)
{
	if (!viewport)
		return;
	if (enabled) {
		INT_PTR mode = physicalKeys && hookInstalled ? physicalKeyInput : 1;
		if (manualCapsLock && hookInstalled)
			mode |= manualCapsInput;
		SetPropW(viewport, remoteInputProperty, reinterpret_cast<HANDLE>(mode));
	} else {
		RemovePropW(viewport, remoteInputProperty);
	}
}

bool LowLevelHook::ForwardsPhysicalKeys(HWND viewport)
{
	return (reinterpret_cast<INT_PTR>(GetPropW(viewport, remoteInputProperty)) & physicalKeyInput) != 0;
}
