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

namespace {
	const wchar_t remoteInputProperty[] = L"UltraVNC-LAN.RemoteInput";
	HANDLE hookThread = nullptr;
	DWORD hookThreadId = 0;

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
			GetAncestor(info.hwndFocus, GA_ROOT) != foreground ||
			!GetPropW(info.hwndFocus, remoteInputProperty))
			return nullptr;

		return info.hwndFocus;
	}

	struct FocusedKeyPress {
		bool down = false;
		HWND viewport = nullptr;
	};

	bool ForwardFocusedKey(FocusedKeyPress& press, HWND viewport, WPARAM message,
		const KBDLLHOOKSTRUCT& key, bool down)
	{
		const bool freshPress = down && !press.down;
		press.down = down;

		if (freshPress)
			press.viewport = viewport;

		const HWND destination = press.viewport;
		if (!down)
			press.viewport = nullptr;
		if (!destination)
			return false;

		// The connection releases its keys on focus loss. Keep the rest of this
		// key press away from the local desktop and any newly focused session.
		if (destination != viewport)
			return true;
		if (down && !freshPress && key.vkCode != VK_SNAPSHOT)
			return true;

		DWORD keyData = 1 | ((key.scanCode & 0xff) << 16);
		if (key.flags & LLKHF_EXTENDED)
			keyData |= 1u << 24;
		if (key.flags & LLKHF_ALTDOWN)
			keyData |= 1u << 29;
		if (!down)
			keyData |= 3u << 30;

		if (PostMessageW(destination, static_cast<UINT>(message), key.vkCode, keyData))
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
			if (ForwardFocusedKey(*press, viewport, message, key, down))
				return 1;
			return CallNextHookEx(nullptr, code, message, data);
		}
		if (!viewport)
			return CallNextHookEx(nullptr, code, message, data);

		const HWND frame = GetAncestor(viewport, GA_ROOT);
		const bool captureSpecialKeys = (GetKeyState(VK_SCROLL) & 1) != 0;
		const bool altDown = (key.flags & LLKHF_ALTDOWN) != 0;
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
		SetEvent(startup.ready);
		if (!hook)
			return 0;

		while (GetMessageW(&message, nullptr, 0, 0) > 0) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		UnhookWindowsHookEx(hook);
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

void LowLevelHook::SetRemoteInputEnabled(HWND viewport, bool enabled)
{
	if (!viewport)
		return;
	if (enabled)
		SetPropW(viewport, remoteInputProperty, reinterpret_cast<HANDLE>(1));
	else
		RemovePropW(viewport, remoteInputProperty);
}
