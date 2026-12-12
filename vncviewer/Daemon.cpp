// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.
//


#define _WINSOCK_DEPRECATED_NO_WARNINGS
#pragma warning(disable: 4996) // Suppress deprecated API warnings

// Daemon.cpp: implementation of the Daemon class.

#include "stdhdrs.h"
#include "vncviewer.h"
#include "Daemon.h"
#include "Exception.h"
//#include "ClientConnection.h"
#include "AboutBox.h"
#include "common/win32_helpers.h"
#include <shlobj.h>

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
#define DAEMON_CLASS_NAME _T("VNCviewer Daemon")
namespace {
	constexpr wchar_t WorkspaceProperty[] = L"UltraVNC-LAN.Workspace.v1";
	constexpr ULONG_PTR WorkspaceRequest = 0x554c5753;
	constexpr UINT OpenWorkspaceConnection = WM_APP + 43;
	constexpr UINT ClipboardUnavailable = WM_APP + 61;
}

extern wchar_t sz_I1[64];
extern wchar_t sz_I2[64];
extern wchar_t sz_I3[64];

Daemon::Daemon(int port, bool ipv6)
{
	this->ipv6 = ipv6;
	// Create a dummy window
	WNDCLASSEX wndclass;

	wndclass.cbSize			= sizeof(wndclass);
	wndclass.style			= CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
	wndclass.lpfnWndProc	= Daemon::WndProc;
	wndclass.cbClsExtra		= 0;
	wndclass.cbWndExtra		= 0;
	wndclass.hInstance		= m_hInstResDLL;
	wndclass.hIcon			= LoadIcon(NULL, IDI_APPLICATION);
	wndclass.hCursor		= LoadCursor(NULL, IDC_ARROW);
	wndclass.hbrBackground	= (HBRUSH) GetStockObject(WHITE_BRUSH);
	wndclass.lpszMenuName	= (const TCHAR *) NULL;
	wndclass.lpszClassName	= DAEMON_CLASS_NAME;
	wndclass.hIconSm		= LoadIcon(NULL, IDI_APPLICATION);

	RegisterClassEx(&wndclass);

	m_hwnd = CreateWindow(DAEMON_CLASS_NAME,
				DAEMON_CLASS_NAME,
				WS_OVERLAPPEDWINDOW,
				CW_USEDEFAULT,
				CW_USEDEFAULT,
				200, 200,
				NULL,
				NULL,
				m_hInstResDLL,
				NULL);
	
	// record which client created this window
    helper::SafeSetWindowUserData(m_hwnd, (LONG_PTR)this);

	// Load a popup menu
	m_hmenu = LoadMenu(m_hInstResDLL, MAKEINTRESOURCE(IDR_TRAYMENU));

	// sf@2003 - Store Port number for systray display
	m_nPort = port;

	// Create a listening socket
	if (!port) {
		if (m_hmenu)
			DeleteMenu(GetSubMenu(m_hmenu, 0), ID_LISTEN_MODE, MF_BYCOMMAND);
	}
	else if (ipv6) {
		struct sockaddr_in6 addr6;
		memset(&addr6, 0, sizeof(addr6));
		addr6.sin6_family = AF_INET6;
		addr6.sin6_port = htons(port);
		addr6.sin6_addr = in6addr_any;
		m_deamon_sock6 = socket(AF_INET6, SOCK_STREAM, 0);

		struct sockaddr_in addr4;
		memset(&addr4, 0, sizeof(addr4));
		addr4.sin_family = AF_INET;
		addr4.sin_port = htons(port);
		addr4.sin_addr.s_addr = INADDR_ANY;
		m_deamon_sock4 = socket(AF_INET6, SOCK_STREAM, 0);
		if (!m_deamon_sock6 && !m_deamon_sock4) throw WarningException(sz_I1);


		if (m_deamon_sock4 && !m_deamon_sock6)
			try {
			int res4 = 0;
			res4 = bind(m_deamon_sock4, (struct sockaddr*)&addr4, sizeof(addr4));
			if (res4 == SOCKET_ERROR) throw WarningException(sz_I2);

			res4 = listen(m_deamon_sock4, 5);
			if (res4 == SOCKET_ERROR) throw WarningException(sz_I3);
		}
		catch (...) {
			closesocket(m_deamon_sock4);
			m_deamon_sock4 = INVALID_SOCKET;
			throw;
		}
		if (m_deamon_sock4 && m_deamon_sock6)
			try {
			int res4 = 0;
			int res6 = 0;
			res4 = bind(m_deamon_sock4, (struct sockaddr*)&addr4, sizeof(addr4));
			res6 = bind(m_deamon_sock6, (struct sockaddr*)&addr6, sizeof(addr6));
			if (res4 == SOCKET_ERROR && res6 == SOCKET_ERROR) throw WarningException(sz_I2);

			res4 = listen(m_deamon_sock4, 5);
			res6 = listen(m_deamon_sock6, 5);
			if (res4 == SOCKET_ERROR && res6 == SOCKET_ERROR) throw WarningException(sz_I3);
			if (res4 == SOCKET_ERROR)
			{
				closesocket(m_deamon_sock4);
				m_deamon_sock4 = INVALID_SOCKET;
			}
			if (res6 == SOCKET_ERROR)
			{
				closesocket(m_deamon_sock6);
				m_deamon_sock6 = INVALID_SOCKET;
			}


		}
		catch (...) {
			closesocket(m_deamon_sock4);
			m_deamon_sock4 = INVALID_SOCKET;
			closesocket(m_deamon_sock6);
			m_deamon_sock6 = INVALID_SOCKET;
			throw;
		}

		// Send a message to specified window on an incoming connection
		WSAAsyncSelect(m_deamon_sock6, m_hwnd, WM_SOCKEVENT6, FD_ACCEPT);
		// Send a message to specified window on an incoming connection
		WSAAsyncSelect(m_deamon_sock4, m_hwnd, WM_SOCKEVENT4, FD_ACCEPT);
	}
	else {
		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_port = htons(port);
		addr.sin_addr.s_addr = INADDR_ANY;
		m_deamon_sock = socket(AF_INET, SOCK_STREAM, 0);
		if (!m_deamon_sock) throw WarningException(sz_I1);



		try {
			int res = 0;
			res = bind(m_deamon_sock, (struct sockaddr*)&addr, sizeof(addr));
			if (res == SOCKET_ERROR) throw WarningException(sz_I2);

			res = listen(m_deamon_sock, 5);
			if (res == SOCKET_ERROR) throw WarningException(sz_I3);
		}
		catch (...) {
			closesocket(m_deamon_sock);
			m_deamon_sock = INVALID_SOCKET;
			throw;
		}

		// Send a message to specified window on an incoming connection
		WSAAsyncSelect(m_deamon_sock, m_hwnd, WM_SOCKEVENT, FD_ACCEPT);
	}
	

	// Create the Tray icon
	AddTrayIcon();
	
	// A timer checks that the Tray icon is intact
	m_timer = SetTimer( m_hwnd, IDT_TRAYTIMER,  15000, NULL);
	if (!m_nPort)
		SetPropW(m_hwnd, WorkspaceProperty, reinterpret_cast<HANDLE>(1));
}

HWND Daemon::FindWorkspace()
{
	wchar_t executable[MAX_PATH] = {};
	const DWORD exeLength = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
	if (!exeLength || exeLength >= ARRAYSIZE(executable))
		return nullptr;
	HWND window = nullptr;
	while ((window = FindWindowExW(nullptr, window, DAEMON_CLASS_NAME, nullptr))) {
		if (!GetPropW(window, WorkspaceProperty))
			continue;
		DWORD process = 0;
		GetWindowThreadProcessId(window, &process);
		const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process);
		if (!handle)
			continue;
		wchar_t image[MAX_PATH] = {};
		DWORD chars = ARRAYSIZE(image);
		const bool same = QueryFullProcessImageNameW(handle, 0, image, &chars) &&
			_wcsicmp(executable, image) == 0;
		CloseHandle(handle);
		if (same)
			return window;
	}
	return nullptr;
}

void Daemon::NotifyClipboardUnavailable()
{
	HWND window = nullptr;
	while ((window = FindWindowExW(nullptr, window, DAEMON_CLASS_NAME, nullptr))) {
		DWORD process = 0;
		GetWindowThreadProcessId(window, &process);
		if (process == GetCurrentProcessId()) {
			PostMessageW(window, ClipboardUnavailable, 0, 0);
			return;
		}
	}
}

std::wstring Daemon::WorkspaceProfilePath(const std::wstring& profile)
{
	// The receiver accepts names of locally managed connection profiles.
	// Paths and network shares are kept on the ordinary -config entry point.
	if (profile.size() < 5 || profile.size() >= MAX_PATH ||
		profile.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos ||
		profile.find(L'\0') != std::wstring::npos ||
		_wcsicmp(profile.c_str() + profile.size() - 4, L".vnc") != 0)
		return {};
	wchar_t base[MAX_PATH] = {};
	if (FAILED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, SHGFP_TYPE_CURRENT, base)))
		return {};
	std::wstring path = std::wstring(base) + L"\\UltraVNC-LAN\\Connections\\" + profile;
	if (path.size() >= MAX_PATH)
		return {};
	const DWORD attributes = GetFileAttributesW(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES &&
		!(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ? path : std::wstring{};
}

bool Daemon::SubmitWorkspaceRequest(HWND workspace, const std::wstring& profile)
{
	DWORD process = 0;
	GetWindowThreadProcessId(workspace, &process);
	if (process)
		AllowSetForegroundWindow(process);
	COPYDATASTRUCT request = { WorkspaceRequest, static_cast<DWORD>((profile.size() + 1) * sizeof(wchar_t)),
		const_cast<wchar_t*>(profile.c_str()) };
	DWORD_PTR accepted = 0;
	return SendMessageTimeoutW(workspace, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&request),
		SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT, 2500, &accepted) && accepted;
}

void Daemon::AddTrayIcon() {
	vnclog.Print(4, _T("Adding Tray icon\n"));
	SendTrayMsg(NIM_ADD);
}

void Daemon::CheckTrayIcon() {
	vnclog.Print(8, _T("Checking Tray icon\n"));
	if (!SendTrayMsg(NIM_MODIFY)) {
		vnclog.Print(4, _T("Tray icon not there - reinstalling\n"));
		AddTrayIcon();
	};
}

void Daemon::RemoveTrayIcon() {
	vnclog.Print(4, _T("Deleting Tray icon\n"));
	SendTrayMsg(NIM_DELETE);
}

bool Daemon::SendTrayMsg(DWORD msg)
{
	m_nid.hWnd = m_hwnd;
	m_nid.cbSize = sizeof(m_nid);
	m_nid.uID = IDR_TRAY;	// never changes after construction

	// Phil Money @ Advantig, LLC 7-9-2005
	// Load icons from main executable, not language DLL
	extern HINSTANCE hInstance;
	if (!m_nPort || GetListenMode()) {
        m_nid.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDR_TRAY));
	}else{ 
        m_nid.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDR_TRAY_DISABLED)); // Phil Money @ Advantig, LLC 7-9-2005
	} 
  	

	m_nid.uFlags = NIF_ICON | NIF_MESSAGE;
	m_nid.uCallbackMessage = WM_TRAYNOTIFY;
	m_nid.szTip[0] = '\0';
	// Use resource string as tip if there is one
	if (LoadString(m_hInstResDLL, m_nPort ? IDR_TRAY : IDS_VIEWER_TRAY, m_nid.szTip, _countof(m_nid.szTip))) {
		m_nid.uFlags |= NIF_TIP;
	}

	// sf@2003 - Add the port number to the tip
	if (m_nPort) {
		TCHAR szTmp[16];
		_sntprintf_s(szTmp, _countof(szTmp), _TRUNCATE, _T(" - Port:%ld"), m_nPort);
		_tcscat_s(m_nid.szTip, _countof(m_nid.szTip), szTmp);
	}

	return (bool) (Shell_NotifyIcon(msg, &m_nid) != 0);
}

// Process window messages
LRESULT CALLBACK Daemon::WndProc(HWND hwnd, UINT iMsg, WPARAM wParam, LPARAM lParam) {
	// This is a static method, so we don't know which instantiation we're 
	// dealing with. We have stored a pseudo-this in the window user data, 
	// though.
    Daemon *_this = helper::SafeGetWindowUserData<Daemon>(hwnd);

	switch (iMsg) {

	case ClipboardUnavailable:
		if (_this) {
			NOTIFYICONDATAW notice{sizeof(notice)};
			notice.hWnd = hwnd;
			notice.uID = IDR_TRAY;
			notice.uFlags = NIF_INFO;
			notice.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
			LoadStringW(m_hInstResDLL, IDS_MENU_CLIPBOARD, notice.szInfoTitle, ARRAYSIZE(notice.szInfoTitle));
			if (LoadStringW(m_hInstResDLL, IDS_CLIPBOARD_SYNC_UNAVAILABLE, notice.szInfo, ARRAYSIZE(notice.szInfo)))
				Shell_NotifyIconW(NIM_MODIFY, &notice);
		}
		return 0;

	case WM_COPYDATA:
	{
		const auto* request = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
		if (!_this || _this->m_nPort || !request || request->dwData != WorkspaceRequest ||
			!request->lpData || request->cbData == 0 || request->cbData % sizeof(wchar_t) ||
			request->cbData > MAX_PATH * sizeof(wchar_t) || _this->m_workspaceRequests.size() >= MAX_CONNECTIONS)
			return FALSE;
		const auto* name = static_cast<const wchar_t*>(request->lpData);
		const size_t length = request->cbData / sizeof(wchar_t) - 1;
		if (name[length] != L'\0')
			return FALSE;
		try {
			std::wstring profile(name, length);
			if (!profile.empty() && WorkspaceProfilePath(profile).empty())
				return FALSE;
			_this->m_workspaceRequests.push_back(std::move(profile));
		} catch (const std::bad_alloc&) {
			return FALSE;
		}
		if (!PostMessageW(hwnd, OpenWorkspaceConnection, 0, 0)) {
			_this->m_workspaceRequests.pop_back();
			return FALSE;
		}
		return TRUE;
	}
	case OpenWorkspaceConnection:
		if (!_this || _this->m_openingWorkspace)
			return 0;
		_this->m_openingWorkspace = true;
		while (!_this->m_workspaceRequests.empty()) {
			auto profile = std::move(_this->m_workspaceRequests.front());
			_this->m_workspaceRequests.pop_front();
			if (profile.empty()) {
				pApp->NewConnection(false);
			} else {
				const auto path = WorkspaceProfilePath(profile);
				if (!path.empty())
					pApp->OpenConnectionProfile(path);
			}
		}
		_this->m_openingWorkspace = false;
		return 0;

	case WM_CREATE:
		{
			return 0;
		}
	case WM_SOCKEVENT4:
	{
		assert(HIWORD(lParam) == 0);
		// A new socket created by accept might send messages to
		// this procedure. We can ignore them.
		if(wParam != _this->m_deamon_sock4) {
			return 0;
		}

		switch(lParam) {
		case FD_ACCEPT:
		{
			struct sockaddr_in incoming;
			int size_incoming = sizeof(incoming);
			memset(&incoming, 0, sizeof(incoming));

			SOCKET hNewSock;
			hNewSock = accept(_this->m_deamon_sock4, (struct sockaddr *)&incoming,&size_incoming);
			WSAAsyncSelect(hNewSock, hwnd, 0, 0);
			unsigned long nbarg = 0;
			ioctlsocket(hNewSock, FIONBIO, &nbarg);
			// Phil Money @ Advantig, LLC 7-9-2005
			if (ListenMode){ 

				pApp->NewConnection(true,hNewSock);

			}else{ 
				closesocket(hNewSock); 
				hNewSock = INVALID_SOCKET;
			} 

			break;
		}
		case FD_READ:
		{
			unsigned long numbytes=0;
			ioctlsocket(_this->m_deamon_sock4, FIONREAD, &numbytes);
			recv(_this->m_deamon_sock4, _this->netbuf, numbytes, 0);
			break;
		}
		case FD_CLOSE:
			vnclog.Print(5, _T("Daemon connection closed\n"));
			DestroyWindow(hwnd);
			break;
		}

		return 0;
	}

	case WM_SOCKEVENT6:
	{
		assert(HIWORD(lParam) == 0);
		// A new socket created by accept might send messages to
		// this procedure. We can ignore them.
		if (wParam != _this->m_deamon_sock6) {
			return 0;
		}

		switch (lParam) {
		case FD_ACCEPT:
		{
			struct sockaddr_in6 incoming;
			int size_incoming = sizeof(incoming);
			memset(&incoming, 0, sizeof(incoming));


			SOCKET hNewSock;
			hNewSock = accept(_this->m_deamon_sock6, (struct sockaddr *)&incoming, &size_incoming);
			WSAAsyncSelect(hNewSock, hwnd, 0, 0);
			unsigned long nbarg = 0;
			ioctlsocket(hNewSock, FIONBIO, &nbarg);
			// Phil Money @ Advantig, LLC 7-9-2005
			if (ListenMode){

				pApp->NewConnection(true, hNewSock);

			}
			else{
				closesocket(hNewSock);
				hNewSock = INVALID_SOCKET;
			}

			break;
		}
		case FD_READ:
		{
			unsigned long numbytes = 0;
			ioctlsocket(_this->m_deamon_sock6, FIONREAD, &numbytes);
			recv(_this->m_deamon_sock6, _this->netbuf, numbytes, 0);
			break;
		}
		case FD_CLOSE:
			vnclog.Print(5, _T("Daemon connection closed\n"));
			DestroyWindow(hwnd);
			break;
		}

		return 0;
	}

	case WM_SOCKEVENT:
		{
			assert(HIWORD(lParam) == 0);
			// A new socket created by accept might send messages to
			// this procedure. We can ignore them.
			if(wParam != _this->m_deamon_sock) {
				return 0;
			}

			switch(lParam) {
			case FD_ACCEPT:
				{
					struct sockaddr_in incoming;
					int size_incoming = sizeof(incoming);
					memset(&incoming, 0, sizeof(incoming));


					SOCKET hNewSock;
					hNewSock = accept(_this->m_deamon_sock, (struct sockaddr *)&incoming,&size_incoming);
					WSAAsyncSelect(hNewSock, hwnd, 0, 0);
					unsigned long nbarg = 0;
					ioctlsocket(hNewSock, FIONBIO, &nbarg);
					// Phil Money @ Advantig, LLC 7-9-2005
					if (ListenMode){ 

						pApp->NewConnection(true,hNewSock);

					}else{ 
						closesocket(hNewSock); 
						hNewSock = INVALID_SOCKET;
					} 
					
					break;
				}
			case FD_READ:
				{
					unsigned long numbytes=0;
					ioctlsocket(_this->m_deamon_sock, FIONREAD, &numbytes);
					recv(_this->m_deamon_sock, _this->netbuf, numbytes, 0);
					break;
				}
			case FD_CLOSE:
				vnclog.Print(5, _T("Daemon connection closed\n"));
				DestroyWindow(hwnd);
				break;
			}
			
			return 0;
		}

	case WM_COMMAND:
		switch (LOWORD(wParam)) {
		case ID_NEWCONN:
			pApp->NewConnection(false);
			break;
		case IDC_OPTIONBUTTON:
			pApp->m_options.DoDialog();
			break;
		case ID_STARTUP_TASK: {
			wchar_t systemDirectory[MAX_PATH];
			const UINT length = GetSystemDirectoryW(systemDirectory, ARRAYSIZE(systemDirectory));
			if (length && length < ARRAYSIZE(systemDirectory)) {
				const auto console = std::wstring(systemDirectory) + L"\\taskschd.msc";
				if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd, L"open", console.c_str(),
						nullptr, nullptr, SW_SHOWNORMAL)) > 32)
					break;
			}
			wchar_t message[256];
			if (LoadStringW(m_hInstResDLL, IDS_STARTUP_TASK_UNAVAILABLE, message, ARRAYSIZE(message)))
				MessageBoxW(hwnd, message, L"UltraVNC-LAN", MB_OK | MB_ICONWARNING);
			break;
		}
		// Phil Money @ Advantig, LLC 7-9-2005
		case ID_LISTEN_MODE:
			if (GetListenMode()){ 
				SetListenMode(false); 
			}else{ 
				SetListenMode(true); 
			} 
			_this->CheckTrayIcon(); 
			break;
		case ID_CLOSEAPP:
			PostQuitMessage(0);
			//DestroyWindow(hwnd);
			break;
		case ID_CLOSEDAEMON:
			//if (_this->m_sock!=NULL) shutdown(_this->m_sock, SD_BOTH);
			//if (_this->m_sock!=NULL) closesocket(_this->m_sock);
			//_this->m_sock=NULL;
			break;
		case IDD_APP_ABOUT:
			ShowAboutBox();
			break;
		}
		return 0;
	case WM_TRAYNOTIFY:
		{
			HMENU hSubMenu = GetSubMenu(_this->m_hmenu, 0);
			if (lParam==WM_LBUTTONDBLCLK) {
				// double click: execute first menu item
				::SendMessage(_this->m_nid.hWnd, WM_COMMAND, 
					GetMenuItemID(hSubMenu, 0), 0);
			} else if (lParam==WM_RBUTTONUP) {
				if (hSubMenu == NULL) { 
					vnclog.Print(2, _T("No systray submenu\n"));
					return 0;
				}
				// Make first menu item the default (bold font)
				::SetMenuDefaultItem(hSubMenu, 0, TRUE);
				/*if (_this->m_sock==NULL){
					MENUITEMINFO pItem;
					ZeroMemory( &pItem, sizeof(pItem) );
					pItem.cbSize		= sizeof(pItem);
					pItem.fMask			= MIIM_TYPE;
					pItem.fType			= MFT_STRING;
					pItem.dwTypeData	= (LPTSTR)"Deamon closed !!!";

					SetMenuItemInfo( hSubMenu, 5, TRUE, &pItem );
					::SetMenuDefaultItem(hSubMenu, 5, TRUE);
				}*/
				
				// Display the menu at the current mouse location. There's a "bug"
				// (Microsoft calls it a feature) in Windows 95 that requires calling
				// SetForegroundWindow. To find out more, search for Q135788 in MSDN.
				//
				POINT mouse;
				GetCursorPos(&mouse);
				::SetForegroundWindow(_this->m_nid.hWnd);
				::TrackPopupMenu(hSubMenu, 0, mouse.x, mouse.y, 0,
					_this->m_nid.hWnd, NULL);
				
			} 
			return 0;
		}
	case WM_TIMER:
		_this->CheckTrayIcon();
		return 0;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	
	return DefWindowProc(hwnd, iMsg, wParam, lParam);
}

Daemon::~Daemon()
{
	KillTimer(m_hwnd, m_timer);
	RemoveTrayIcon();
	DestroyMenu(m_hmenu);

	if (m_deamon_sock6!=INVALID_SOCKET) 
		shutdown(m_deamon_sock6, SD_BOTH);
	if (m_deamon_sock6!=INVALID_SOCKET) 
		closesocket(m_deamon_sock6);
	if (m_deamon_sock4!=INVALID_SOCKET) 
		shutdown(m_deamon_sock4, SD_BOTH);
	if (m_deamon_sock4 != INVALID_SOCKET) 
		closesocket(m_deamon_sock4);

	if (m_deamon_sock != INVALID_SOCKET) 
		shutdown(m_deamon_sock, SD_BOTH);
	if (m_deamon_sock != INVALID_SOCKET) 
closesocket(m_deamon_sock);

}


// Phil Money @ Advantig, LLC 7-9-2005
void 
SetListenMode(bool listenmode) 
{ 
	ListenMode = listenmode; 
	return; 
} 

bool 
GetListenMode() 
{ 
	return(ListenMode); 
} 
