// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.
//
 

#ifndef VNCVIEWERAPP_H__
#define VNCVIEWERAPP_H__

#pragma once

// The state of the application as a whole is contained in the app object
class VNCviewerApp;

// I doubt we'll ever want more simultaneous connections than this
#define MAX_CONNECTIONS 128

#include "ClientConnection.h"
#include "common/ClipboardFilePaste.h"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class ClientConnection;
namespace ClipboardFiles {
class RemoteSession;
namespace Wire { struct Packet; }
}

class VNCviewerApp {
public:
	VNCviewerApp(HINSTANCE hInstance, LPTSTR szCmdLine);

	virtual void NewConnection(bool Is_Listening) = 0;
	virtual void NewConnection(bool Is_Listening,TCHAR *host, int port) = 0;
	virtual void NewConnection(bool Is_Listening,SOCKET sock) = 0;
	void OpenConnectionProfile(const std::wstring& path);
		
	~VNCviewerApp();

	// This should be used by Connections to register and deregister 
	// themselves. When the last connection is deregistered, the app
	// will close unless in listening mode.
	void RegisterConnection(ClientConnection *pConn);
	void DeregisterConnection(ClientConnection *pConn);
	struct ClipboardPeer {
		std::wstring name;
		std::shared_ptr<ClipboardFiles::RemoteSession> session;
	};
	std::vector<ClipboardPeer> FileClipboardPeers(const ClientConnection* target, bool includeLocal = true);
	bool ManagedClipboard();
	void NoteNativeClipboardInput(HWND window, const std::shared_ptr<ClipboardFiles::RemoteSession>& source);
	void SetWorkspaceClipboardPending(const std::shared_ptr<ClipboardFiles::RemoteSession>& source,
		uint32_t copy, bool pending);
	bool PublishNativeClipboard(std::shared_ptr<ClipboardFiles::RemoteSession> source,
		uint64_t fileOffer, ClipboardFiles::NativeClipboardData content, bool workspace = false, uint32_t pendingCopy = 0);
	HRESULT ReadWorkspaceClipboard(const std::shared_ptr<ClipboardFiles::RemoteSession>& target,
		ClipboardFiles::NativeClipboardData& content, DWORD& sequence, bool waitForCopy);
	bool NativeClipboardFrom(const std::shared_ptr<ClipboardFiles::RemoteSession>& source, DWORD sequence);
	void SetClipboardWorkspaceFocus(const std::shared_ptr<ClipboardFiles::RemoteSession>& session, bool focused);
	void UpdateClipboardWorkspace(const std::shared_ptr<ClipboardFiles::RemoteSession>& session,
		ClipboardFiles::Wire::Packet packet);
	void RemoveClipboardWorkspacePeer(const std::shared_ptr<ClipboardFiles::RemoteSession>& session);
	
	VNCOptions m_options;
	HINSTANCE  m_instance;

private:
	static void CALLBACK LocalPasteTimer(HWND, UINT, UINT_PTR, DWORD);
	void PollLocalFilePaste();
	UINT_PTR m_localPasteTimer = 0;
	uint64_t m_lastLocalPaste = 0;
	struct NativeClipboard;
	std::mutex m_nativeClipboardMutex;
	std::unique_ptr<NativeClipboard> m_nativeClipboard;
	struct ClipboardWorkspace;
	std::mutex m_clipboardWorkspaceMutex;
	std::unique_ptr<ClipboardWorkspace> m_clipboardWorkspace;
	struct LocalShares;
	std::shared_ptr<ClipboardFiles::RemoteSession> LocalFileShares();
	std::mutex m_localSharesMutex;
	std::shared_ptr<LocalShares> m_localShares;
	ClientConnection *m_clilist[MAX_CONNECTIONS];
	omni_mutex m_clilistMutex;
};

#endif
