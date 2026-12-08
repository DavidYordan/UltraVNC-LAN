// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.
//


#include "stdhdrs.h"
#include "vncviewer.h"
#include "VNCviewerApp.h"
#include "Exception.h"
#include "LowLevelHook.h"
#include "Daemon.h"
#include "UltraVNCHelperFunctions.h"
#include "common/win32_helpers.h"
#include "common/ClipboardFileSession.h"
#include "common/ClipboardShare.h"
#include <chrono>
#include <condition_variable>
#include <map>
#include <optional>
#include <thread>
#include <wrl/client.h>
using namespace helper;
extern wchar_t sz_A2[64];
extern wchar_t sz_B1[64];
extern wchar_t sz_B2[64];
extern wchar_t sz_B3[64];
extern HINSTANCE m_hInstResDLL;

// For WinCE Palm, you might want to use this for debugging, since it
// seems impossible to give the command some arguments.
// #define PALM_LOG 1

VNCviewerApp *pApp;

VNCviewerApp::VNCviewerApp(HINSTANCE hInstance, LPTSTR szCmdLine) {
	pApp = this;
	// m_instance points to the resource DLL (language DLL or main exe)
	// Language DLLs contain dialogs, strings, AND images
	m_instance = m_hInstResDLL;

	// Read the command line
	m_options.SetFromCommandLine(szCmdLine);
	
	// Logging info
	vnclog.SetLevel(m_options.m_logLevel);
	if (m_options.m_logToConsole) {
		vnclog.SetMode(Log::ToConsole | Log::ToDebug);
	}
	if (m_options.m_logToFile) {
		vnclog.SetFile(m_options.m_logFilename);
	}
//vnclog.SetLevel(20);
//vnclog.SetMode(1);
//vnclog.SetFile(_T(".\vncviewer.log"));
#ifdef PALM_LOG
	// Hack override for WinCE Palm developers who can't give
	// options to commands, not even via shortcuts.
	vnclog.SetLevel(20);
 	vnclog.SetFile(_T("\\Temp\\log"));
#endif
 	
	// Clear connection list
	for (int i = 0; i < MAX_CONNECTIONS; i++)
		m_clilist[i] = NULL;

	// Initialise winsock
	WORD wVersionRequested = MAKEWORD(2, 0);
	WSADATA wsaData;
	if (WSAStartup(wVersionRequested, &wsaData) != 0) {
		yesUVNCMessageBox(m_hInstResDLL, NULL, sz_B1, sz_A2, MB_ICONSTOP);
		PostQuitMessage(1);
	}
	vnclog.Print(3, _T("Started and Winsock (v %d) initialised\n"), wsaData.wVersion);
	LowLevelHook::Initialize(hInstance);
	m_localPasteTimer = SetTimer(nullptr, 0, 1000, LocalPasteTimer);

}


// The list of clients should fill up from the start and have NULLs
// afterwards. If the first entry is a NULL, the list is empty.

void VNCviewerApp::RegisterConnection(ClientConnection *pConn) {
	omni_mutex_lock l(m_clilistMutex);
	int i;
	for (i = 0; i < MAX_CONNECTIONS; i++) {
		if (m_clilist[i] == NULL) {
			m_clilist[i] = pConn;
			vnclog.Print(4,_T("Registered connection with app\n"));
			return;
		}
	}
	// If we've got here, something is wrong.
	vnclog.Print(-1, _T("Client list overflow!\n"));
	yesUVNCMessageBox(m_hInstResDLL, NULL, sz_B2, sz_B3,MB_ICONSTOP);
	PostQuitMessage(1);

}

void VNCviewerApp::DeregisterConnection(ClientConnection *pConn) {
	omni_mutex_lock l(m_clilistMutex);
	int i;
	for (i = 0; i < MAX_CONNECTIONS; i++) {
		if (m_clilist[i] == pConn) {
			// shuffle everything above downwards
			for (int j = i; m_clilist[j] &&	j < MAX_CONNECTIONS-1 ; j++)
				m_clilist[j] = m_clilist[j+1];
			m_clilist[MAX_CONNECTIONS-1] = NULL;
			vnclog.Print(4,_T("Deregistered connection from app\n"));

			// No clients left? then we should finish, unless we're in
			// listening mode.
			if (m_clilist[0] == NULL && !m_options.m_listening && !m_options.m_trayOnly)
				PostQuitMessage(0);

			return;
		}
	}
	// If we've got here, something is wrong.
	vnclog.Print(-1, _T("Client not found for deregistering!\n"));
	PostQuitMessage(1);
}

void VNCviewerApp::OpenConnectionProfile(const std::wstring& path)
{
	HWND existing = nullptr;
	{
		omni_mutex_lock lock(m_clilistMutex);
		for (const auto connection : m_clilist) {
			if (connection && connection->m_opts->m_configSpecified &&
				_wcsicmp(connection->m_opts->m_configFilename, path.c_str()) == 0) {
				existing = connection->m_hwndMain;
				break;
			}
		}
	}
	if (existing) {
		if (IsIconic(existing))
			ShowWindow(existing, SW_RESTORE);
		SetForegroundWindow(existing);
		return;
	}

	auto connection = std::make_unique<ClientConnection>(this);
	try {
		connection->m_optsCopy = m_options;
		connection->m_opts = &connection->m_optsCopy;
		connection->m_opts->LoadOptions(path.c_str());
		wcscpy_s(connection->m_opts->m_configFilename, path.c_str());
		connection->m_opts->m_configSpecified = true;
		connection->m_Is_Listening = false;
		connection->Run();
		connection.release();
	} catch (Exception& error) {
		connection->CloseWindows();
		error.Report();
	}
}

struct VNCviewerApp::LocalShares {
	HANDLE token = ClipboardFiles::OpenShareUserToken();
	ClipboardFiles::SourceSession source;
	std::vector<std::wstring> seen;
	std::shared_ptr<ClipboardFiles::RemoteSession> remote;

	~LocalShares()
	{
		if (token)
			CloseHandle(token);
	}

	bool Receive(const ClipboardFiles::Wire::Packet& request)
	{
		using namespace ClipboardFiles;
		if (!ImpersonateLoggedOnUser(token))
			return false;
		struct RestoreUser { ~RestoreUser() { RevertToSelf(); } } restore;
		switch (request.command) {
		case Wire::Command::Refresh:
		{
			std::vector<Candidate> selections;
			std::vector<std::wstring> removed;
			if (SUCCEEDED(ReadSharedSelections(seen, selections, removed))) {
				for (auto& retired : source.RemoveOffers(removed))
					remote->Receive(std::move(retired));
				for (auto& selection : selections) {
					Wire::Packet offer;
					if (source.Offer(std::move(selection), offer, true) == S_OK)
						remote->Receive(std::move(offer));
				}
			}
			ClipboardPaths selection;
			Candidate nativeSelection;
			if (ReadClipboardPaths(nullptr, selection) == S_OK && !selection.cut &&
				CaptureCandidate(selection, nativeSelection) == S_OK &&
				GetClipboardSequenceNumber() == selection.sequence) {
				Wire::Packet offer;
				if (source.Offer(std::move(nativeSelection), offer) == S_OK)
					remote->Receive(std::move(offer));
			}
			return true;
		}
		case Wire::Command::Begin:
		case Wire::Command::BeginMove:
			remote->Receive(source.Begin(request.offer, request.task, request.command == Wire::Command::BeginMove));
			return true;
		case Wire::Command::FinishMove:
		{
			std::wstring completed;
			auto response = source.FinishMove(request.task, &completed);
			if (!completed.empty())
				RemoveSharedSelection(completed);
			remote->Receive(std::move(response));
			return true;
		}
		case Wire::Command::Read:
			remote->Receive(source.Read(request));
			return true;
		case Wire::Command::Cancel:
			source.Cancel(request.task);
			return true;
		default:
			return false;
		}
	}
};

std::shared_ptr<ClipboardFiles::RemoteSession> VNCviewerApp::LocalFileShares()
{
	std::lock_guard<std::mutex> lock(m_localSharesMutex);
	if (!m_localShares) {
		auto local = std::make_shared<LocalShares>();
		if (!local->token)
			return {};
		const std::weak_ptr<LocalShares> weak = local;
		local->remote = ClipboardFiles::RemoteSession::Attach([weak](const ClipboardFiles::Wire::Packet& request) {
			const auto local = weak.lock();
			return local && local->Receive(request);
		});
		local->remote->EnableMove(true);
		m_localShares = std::move(local);
	}
	return m_localShares->remote->Refresh() ? m_localShares->remote : nullptr;
}

void CALLBACK VNCviewerApp::LocalPasteTimer(HWND, UINT, UINT_PTR id, DWORD)
{
	if (pApp && pApp->m_localPasteTimer == id) {
		try { pApp->PollLocalFilePaste(); }
		catch (const std::bad_alloc&) {}
	}
}

void VNCviewerApp::PollLocalFilePaste()
{
	using namespace ClipboardFiles;
	const HANDLE token = OpenShareUserToken();
	if (!token)
		return;
	const bool impersonating = ImpersonateLoggedOnUser(token) != FALSE;
	CloseHandle(token);
	if (!impersonating)
		return;
	SharedPasteRequest request;
	const HRESULT found = ReadSharedPasteRequest(PasteConsumer::Viewer, request);
	RevertToSelf();
	if (found != S_OK || request.id == m_lastLocalPaste)
		return;

	omni_mutex_lock lock(m_clilistMutex);
	for (const auto connection : m_clilist) {
		if (connection && connection->m_hwndcn && connection->FileClipboardSession() &&
			!connection->m_clipboardPickerOpen &&
			(!connection->m_clipboardPasteUi || connection->m_clipboardPasteUi->finished.load()) &&
			connection->QueueFileClipboardPaste(nullptr, request.id, request.destination.path)) {
			m_lastLocalPaste = request.id;
			break;
		}
	}
}

struct VNCviewerApp::NativeClipboard {
	using Session = ClipboardFiles::RemoteSession;
	using ClipboardStamp = ClipboardFiles::ClipboardStamp;

	struct Input {
		ClipboardStamp stamp{0, nullptr};
		uint64_t order = 0;
	};

	struct Offer {
		std::shared_ptr<ClipboardFiles::RemoteSession> source;
		uint64_t id = 0;
		ClipboardFiles::NativeClipboardData content;
		ClipboardFiles::ClipboardStamp stamp;
		uint64_t generation = 0;
	};

	struct Reading {
		std::weak_ptr<Session> source;
		uint32_t copy;
		ClipboardStamp stamp;
	};

	HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	std::atomic<bool> stopping{false};
	std::atomic<uint64_t> generation{1};
	std::mutex mutex;
	std::condition_variable readingChanged;
	std::map<std::weak_ptr<Session>, Input, std::owner_less<>> inputs;
	std::weak_ptr<Session> lastInput;
	uint64_t inputOrder = 0;
	uint64_t newestCopyInput = 0;
	std::shared_ptr<const Offer> pending;
	std::shared_ptr<const Offer> admitted;
	std::optional<Reading> reading;
	std::weak_ptr<ClipboardFiles::RemoteSession> clipboardSource;
	ClipboardFiles::ClipboardStamp published{0, nullptr};
	std::thread worker;

	~NativeClipboard()
	{
		if (worker.joinable()) {
			stopping.store(true);
			SetEvent(wake);
			worker.join();
		}
		if (wake)
			CloseHandle(wake);
	}

	void NoteInput(const std::shared_ptr<Session>& source)
	{
		std::lock_guard<std::mutex> lock(mutex);
		for (auto entry = inputs.begin(); entry != inputs.end();) {
			if (entry->first.expired())
				entry = inputs.erase(entry);
			else
				++entry;
		}
		auto& input = inputs[source];
		if (source != lastInput.lock())
			input.order = ++inputOrder;
		input.stamp = ClipboardStamp{};
		lastInput = source;
	}

	bool Queue(std::shared_ptr<Session> source, uint64_t id, ClipboardFiles::NativeClipboardData content,
		bool workspace, uint32_t pendingCopy)
	{
		if (!wake)
			return false;
		{
			std::lock_guard<std::mutex> lock(mutex);
			const auto input = inputs.find(source);
			const ClipboardStamp current;
			ClipboardStamp baseline = current;
			if (pendingCopy) {
				if (!reading || reading->copy != pendingCopy || reading->source.lock() != source)
					return false;
				if (!(current == ClipboardFiles::ClipboardWriteBaseline(reading->stamp, current, published))) {
					// A newer controller copy was made while we waited for this one.
					reading.reset();
					readingChanged.notify_all();
					return false;
				}
			}
			if (!workspace) {
				if (input == inputs.end() || input->second.order < newestCopyInput)
					return false;
				baseline = input->second.stamp;
				if (!(current == baseline) && !(current == published))
					return false;
			}
			if (!worker.joinable())
				worker = std::thread(&NativeClipboard::Run, this);
			auto offer = std::make_shared<const Offer>(Offer{std::move(source), id, std::move(content),
				baseline, generation.load() + 1});
			newestCopyInput = workspace ? inputOrder : input->second.order;
			generation.store(offer->generation);
			admitted = offer;
			pending = std::move(offer);
			if (reading) {
				reading.reset();
				readingChanged.notify_all();
			}
		}
		SetEvent(wake);
		return true;
	}

	void Run()
	{
		using namespace ClipboardFiles;
		using Microsoft::WRL::ComPtr;
		if (FAILED(OleInitialize(nullptr)))
			return;
		const HWND ownerWindow = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0,
			HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
		ComPtr<IDataObject> clipboard;
		while (!stopping.load()) {
			const DWORD result = MsgWaitForMultipleObjectsEx(1, &wake, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
			if (result == WAIT_OBJECT_0) {
				std::shared_ptr<const Offer> offer;
				{
					std::lock_guard<std::mutex> lock(mutex);
					offer = std::move(pending);
				}
				if (!offer || stopping.load() || offer->generation != generation.load())
					continue;
				try {
					const auto current = [this, &offer] {
						return !stopping.load() && offer->generation == generation.load() && offer->source->IsConnected();
					};
					const auto target = [this, &offer] {
						// Another accepted publication may have completed while
						// this offer waited. Only this worker's own version can
						// replace the input-time local clipboard baseline.
						const ClipboardStamp actual;
						std::lock_guard<std::mutex> lock(mutex);
						return ClipboardWriteBaseline(offer->stamp, actual, published);
					};
					if (!offer->content.empty()) {
						for (unsigned attempt = 0; attempt < 6 && current(); ++attempt) {
							DWORD sequence = 0;
							const auto status = PublishNativeClipboardContent(ownerWindow, offer->content, target(), current, &sequence);
							if (SUCCEEDED(status)) {
								clipboard.Reset();
								std::lock_guard<std::mutex> lock(mutex);
								clipboardSource = offer->source;
								published = {sequence, ownerWindow};
							}
							if (status != CLIPBRD_E_CANT_OPEN)
								break;
							Sleep(20);
						}
						continue;
					}
					ComPtr<IDataObject> next;
					const HRESULT status = CreateLazyDataObject([source = offer->source, id = offer->id](std::shared_ptr<Source>& opened) {
						return source->Open(id, opened);
					}, next.GetAddressOf());
					if (SUCCEEDED(status) && SUCCEEDED(PublishFileClipboard(next.Get(), target(), current))) {
						clipboard = std::move(next);
						if (OleIsCurrentClipboard(clipboard.Get()) == S_OK) {
							std::lock_guard<std::mutex> lock(mutex);
							clipboardSource = offer->source;
							published = ClipboardStamp{};
						}
					}
				}
				catch (const std::bad_alloc&) {
				}
			}
			else if (result == WAIT_OBJECT_0 + 1) {
				MSG message{};
				while (!stopping.load() && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
					DispatchMessageW(&message);
				if (clipboard && OleIsCurrentClipboard(clipboard.Get()) != S_OK)
					clipboard.Reset();
			}
			else
				break;
		}
		ReleaseFileClipboard(clipboard.Get());
		clipboard.Reset();
		if (ownerWindow)
			DestroyWindow(ownerWindow);
		OleUninitialize();
	}
};

void VNCviewerApp::NoteNativeClipboardInput(HWND window, const std::shared_ptr<ClipboardFiles::RemoteSession>& source)
{
	if (!source || GetAncestor(window, GA_ROOT) != GetForegroundWindow())
		return;
	std::lock_guard<std::mutex> lock(m_nativeClipboardMutex);
	try {
		if (!m_nativeClipboard)
			m_nativeClipboard = std::make_unique<NativeClipboard>();
		m_nativeClipboard->NoteInput(source);
	}
	catch (const std::bad_alloc&) {
	}
}

bool VNCviewerApp::PublishNativeClipboard(std::shared_ptr<ClipboardFiles::RemoteSession> source,
	uint64_t fileOffer, ClipboardFiles::NativeClipboardData content, bool workspace, uint32_t pendingCopy)
{
	std::lock_guard<std::mutex> lock(m_nativeClipboardMutex);
	if (!source || (!fileOffer && content.empty()))
		return false;
	try {
		if (!m_nativeClipboard)
			m_nativeClipboard = std::make_unique<NativeClipboard>();
		return m_nativeClipboard->Queue(std::move(source), fileOffer, std::move(content), workspace, pendingCopy);
	}
	catch (const std::exception&) {
		return false;
	}
}

void VNCviewerApp::SetWorkspaceClipboardPending(const std::shared_ptr<ClipboardFiles::RemoteSession>& source,
	uint32_t copy, bool pending)
{
	std::lock_guard<std::mutex> workspace(m_nativeClipboardMutex);
	try {
		if (!m_nativeClipboard && pending)
			m_nativeClipboard = std::make_unique<NativeClipboard>();
		if (!m_nativeClipboard)
			return;
		auto& clipboard = *m_nativeClipboard;
		std::lock_guard<std::mutex> lock(clipboard.mutex);
		if (pending) {
			clipboard.reading = NativeClipboard::Reading{source, copy, ClipboardFiles::ClipboardStamp{}};
			clipboard.newestCopyInput = clipboard.inputOrder;
			++clipboard.generation;
			clipboard.pending.reset();
		}
		else if (clipboard.reading && clipboard.reading->source.lock() == source && clipboard.reading->copy == copy)
			clipboard.reading.reset();
		clipboard.readingChanged.notify_all();
	}
	catch (const std::bad_alloc&) {
	}
}

HRESULT VNCviewerApp::ReadWorkspaceClipboard(const std::shared_ptr<ClipboardFiles::RemoteSession>& target,
	ClipboardFiles::NativeClipboardData& content, DWORD& sequence, bool waitForCopy)
{
	std::shared_ptr<const NativeClipboard::Offer> offer;
	{
		std::unique_lock<std::mutex> workspace(m_nativeClipboardMutex);
		if (!m_nativeClipboard)
			return S_FALSE;
		// The paste handler owns the UI thread for the lifetime of this call.
		auto& clipboard = *m_nativeClipboard;
		std::unique_lock<std::mutex> lock(clipboard.mutex);
		workspace.unlock();
		const auto readingSource = [&]() -> std::shared_ptr<ClipboardFiles::RemoteSession> {
			if (!clipboard.reading)
				return {};
			const ClipboardFiles::ClipboardStamp current;
			if (!(current == ClipboardFiles::ClipboardWriteBaseline(clipboard.reading->stamp, current, clipboard.published)))
				return {};
			auto source = clipboard.reading->source.lock();
			return source && source->IsConnected() ? source : nullptr;
		};
		if (waitForCopy) {
			clipboard.readingChanged.wait_for(lock, std::chrono::milliseconds(250), [&] {
				const auto source = readingSource();
				return !source || source == target;
			});
		}
		if (const auto source = readingSource()) {
			if (source != target)
				return E_PENDING;
			sequence = GetClipboardSequenceNumber();
			return S_OK;
		}
		const ClipboardFiles::ClipboardStamp current;
		offer = clipboard.admitted;
		if (!offer || !offer->source->IsConnected() || offer->content.empty() ||
			(!(current == offer->stamp) && !(current == clipboard.published)))
			return S_FALSE;
		sequence = current.sequence;
	}
	if (offer->source != target)
		content = offer->content;
	return S_OK;
}

bool VNCviewerApp::NativeClipboardFrom(const std::shared_ptr<ClipboardFiles::RemoteSession>& source, DWORD sequence)
{
	std::lock_guard<std::mutex> workspace(m_nativeClipboardMutex);
	if (!m_nativeClipboard)
		return false;
	std::lock_guard<std::mutex> lock(m_nativeClipboard->mutex);
	return sequence == m_nativeClipboard->published.sequence && m_nativeClipboard->clipboardSource.lock() == source;
}

struct VNCviewerApp::ClipboardWorkspace {
	using Session = ClipboardFiles::RemoteSession;
	using Stamp = ClipboardFiles::ClipboardStamp;
	using Revision = ClipboardFiles::NativeClipboardRevision;
	using Payload = ClipboardFiles::NativeClipboardPayload;
	using Data = ClipboardFiles::NativeClipboardData;
	using Packet = ClipboardFiles::Wire::Packet;

	struct Peer {
		uint64_t focus = 0;
		uint32_t copy = 0;
		uint32_t sentCopy = 0;
		uint32_t sentVersion = 0;
		uint64_t sentPhase = 0;
		ULONGLONG sentAt = 0;
		ULONGLONG retryAfter = 0;
	};

	struct Entry {
		std::shared_ptr<Session> source;
		Stamp baseline{0, nullptr};
		uint64_t authority = 0;
		uint32_t sourceCopy = 0;
		Revision revision;
		uint64_t phase = 0;
		std::shared_ptr<Payload> payload;
	};

	std::mutex mutex;
	std::mutex sendMutex;
	std::map<std::shared_ptr<Session>, Peer, std::owner_less<std::shared_ptr<Session>>> peers;
	std::shared_ptr<Session> active;
	Entry latest;
	Stamp localStamp;
	uint64_t order = 0;
	uint64_t phase = 0;
	uint32_t version = 0;
	ClipboardFiles::NativeClipboardCapture capture;
	std::shared_ptr<Payload> presented;
	uint32_t presentedVersion = 0;
	HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	std::atomic<bool> stopping{false};
	std::thread worker;

	ClipboardWorkspace()
	{
		if (wake) {
			try {
				worker = std::thread(&ClipboardWorkspace::Run, this);
			}
			catch (...) {
				CloseHandle(wake);
				throw;
			}
		}
	}

	~ClipboardWorkspace()
	{
		if (worker.joinable()) {
			stopping.store(true);
			SetEvent(wake);
			worker.join();
		}
		if (wake)
			CloseHandle(wake);
	}

	uint32_t NextVersion()
	{
		if (++version == 0)
			++version;
		return version;
	}

	void ObserveLocal(const Stamp& stamp)
	{
		if (stamp == localStamp)
			return;
		localStamp = stamp;
		DWORD process = 0;
		GetWindowThreadProcessId(stamp.owner, &process);
		if (process == GetCurrentProcessId())
			return;
		const auto formats = ClipboardFiles::NativeClipboardFormats();
		latest = {{}, stamp, ++order, 0, {NextVersion(), formats, {}}, ++phase, {}};
	}

	void Focus(const std::shared_ptr<Session>& peer, bool focused)
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			ObserveLocal(Stamp{});
			if (focused && active != peer) {
				active = peer;
				peers[peer].focus = ++order;
			} else if (!focused && active == peer) {
				active.reset();
			}
		}
		SetEvent(wake);
		if (focused)
			Forward(true);
	}

	void Remove(const std::shared_ptr<Session>& peer)
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (active == peer)
			active.reset();
		peers.erase(peer);
		if (latest.source == peer) {
			latest.payload->Update(latest.revision.content, 0);
			latest = {};
		}
		SetEvent(wake);
	}

	void Receive(const std::shared_ptr<Session>& source, Packet packet)
	{
		using Command = ClipboardFiles::Wire::Command;
		std::lock_guard<std::mutex> lock(mutex);
		if (!source->IsConnected())
			return;
		ObserveLocal(Stamp{});
		auto& peer = peers[source];
		if (packet.command == Command::WorkspacePublished) {
			if (packet.request == peer.sentVersion && source == active && packet.error == CLIPBRD_E_CANT_OPEN) {
				peer.retryAfter = GetTickCount64() + 25;
				SetEvent(wake);
			}
			return;
		}

		const bool newCopy = peer.copy != packet.request;
		const bool initial = !peer.copy && packet.request == 1;
		peer.copy = packet.request;
		const bool usable = packet.length || !packet.nativeContent.empty();
		if (newCopy && (source == active || (peer.focus && peer.focus >= latest.authority)) &&
			(usable || !initial)) {
			const auto payload = std::make_shared<Payload>();
			if (latest.payload)
				latest.payload->Update(latest.revision.content, 0);
			latest = {source, localStamp, peer.focus, packet.request, {NextVersion(), 0, {}}, 0, payload};
		}
		if (latest.source == source && latest.sourceCopy == packet.request) {
			if (latest.revision.pending && !usable)
				Daemon::NotifyClipboardUnavailable();
			latest.revision.content = std::make_shared<const Data>(std::move(packet.nativeContent));
			latest.revision.pending = packet.length;
			latest.phase = ++phase;
			latest.payload->Update(latest.revision.content, latest.revision.pending);
		}
		SetEvent(wake);
	}

	bool ReadLocal()
	{
		Stamp stamp{0, nullptr};
		{
			std::lock_guard<std::mutex> lock(mutex);
			ObserveLocal(Stamp{});
			if (!latest.revision.id || latest.source ||
				(!latest.revision.pending && (!(capture.Stamp() == latest.baseline) || !capture.NeedsRead())))
				return false;
			stamp = latest.baseline;
		}
		if (!(Stamp{} == stamp))
			return true;
		if (!capture.Revision().id)
			capture.Start({0, nullptr});
		capture.Observe(stamp);
		const bool updated = capture.Read();
		const auto& captured = capture.Revision();
		const auto actual = capture.Stamp();
		std::lock_guard<std::mutex> lock(mutex);
		if (latest.source || !(latest.baseline == stamp))
			return false;
		if (Stamp{} == actual) {
			localStamp = actual;
			latest.baseline = actual;
		}
		if (updated) {
			if (latest.revision.pending && !captured.pending && !captured.content)
				Daemon::NotifyClipboardUnavailable();
			latest.revision.pending = captured.pending;
			latest.revision.content = captured.content;
			latest.phase = ++phase;
			if (FAILED(capture.ReadStatus()))
				vnclog.Print(3, _T("Workspace clipboard format read returned 0x%08lx\n"),
					static_cast<unsigned long>(capture.ReadStatus()));
		}
		return capture.NeedsRead();
	}

	bool PublishLocal(HWND window)
	{
		Entry offer;
		{
			std::lock_guard<std::mutex> lock(mutex);
			ObserveLocal(Stamp{});
			if (!latest.source || presentedVersion == latest.revision.id)
				return false;
			offer = latest;
		}
		const Stamp actual;
		if ((!offer.revision.content || offer.revision.content->empty()) && !offer.revision.pending) {
			if (presented && actual.owner == window) {
				const auto result = ClipboardFiles::ClearNativeClipboard(window, actual);
				if (result == CLIPBRD_E_CANT_OPEN)
					return true;
				presentedVersion = 0;
				presented.reset();
			}
			return false;
		}
		const Stamp expected = actual.owner == window ? actual : offer.baseline;
		static const Data empty;
		const auto status = ClipboardFiles::PublishNativeClipboardContent(window,
			offer.revision.content ? *offer.revision.content : empty, expected,
			[this, &offer] {
				std::lock_guard<std::mutex> lock(mutex);
				if (latest.revision.id != offer.revision.id)
					return false;
				presented = offer.payload;
				return true;
			}, nullptr, offer.revision.pending);
		if (status == S_OK)
			presentedVersion = offer.revision.id;
		return status == CLIPBRD_E_CANT_OPEN;
	}

	bool Forward(bool interactive)
	{
		std::unique_lock<std::mutex> send(sendMutex, std::try_to_lock);
		if (!send.owns_lock())
			return true;
		std::shared_ptr<Session> target;
		Revision offer;
		uint32_t expected = 0;
		uint64_t sending = 0;
		{
			std::lock_guard<std::mutex> lock(mutex);
			ObserveLocal(Stamp{});
			if (!active || !latest.revision.id || active == latest.source)
				return false;
			auto& peer = peers.at(active);
			if (!peer.copy)
				return false;
			if ((!latest.revision.content || latest.revision.content->empty()) &&
				!latest.revision.pending && !peer.sentPhase)
				return false;
			const auto now = GetTickCount64();
			const bool same = peer.sentPhase == latest.phase && peer.sentCopy == peer.copy;
			if (same) {
				if (!peer.retryAfter || now - peer.sentAt > 1000)
					return false;
				if (now < peer.retryAfter)
					return true;
			}
			if (interactive && latest.revision.content) {
				size_t bytes = 0;
				for (const auto& format : *latest.revision.content)
					bytes += format.bytes.size();
				if (bytes > 64 * 1024)
					return true;
			}
			target = active;
			expected = peer.copy;
			offer = latest.revision;
			sending = latest.phase;
			peer.sentCopy = expected;
			peer.sentVersion = offer.id;
			peer.sentPhase = sending;
			peer.retryAfter = 0;
			if (!same)
				peer.sentAt = now;
		}
		if (target->PublishClipboard(offer.id, expected, offer.pending, offer.content))
			return false;
		std::lock_guard<std::mutex> lock(mutex);
		const auto found = peers.find(target);
		if (found != peers.end() && found->second.sentPhase == sending)
			found->second.retryAfter = GetTickCount64() + 25;
		return true;
	}

	static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
		if (message == WM_NCCREATE) {
			const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
			SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
		}
		if (message == WM_RENDERFORMAT) {
			const auto self = reinterpret_cast<ClipboardWorkspace*>(GetWindowLongPtrW(window, GWLP_USERDATA));
			if (self && self->presented && GetClipboardOwner() == window)
				self->presented->Render(static_cast<UINT>(wParam));
			return 0;
		}
		return DefWindowProcW(window, message, wParam, lParam);
	}

	void Run()
	{
		WNDCLASSW cls{};
		cls.lpfnWndProc = WindowProc;
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.lpszClassName = L"UltraVncWorkspaceClipboard";
		if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
			return;
		const HWND window = CreateWindowExW(0, cls.lpszClassName, nullptr, 0, 0, 0, 0, 0,
			HWND_MESSAGE, nullptr, cls.hInstance, this);
		if (!window)
			return;
		const bool listener = AddClipboardFormatListener(window) != FALSE;
		while (!stopping.load()) {
			bool retry = false;
			bool reading = false;
			try {
				reading = ReadLocal();
				retry = PublishLocal(window);
				retry = Forward(false) || retry;
			}
			catch (const std::bad_alloc&) {
				vnclog.Print(2, _T("Workspace clipboard allocation failed\n"));
			}
			const auto timeout = retry || (reading && capture.Revision().pending) ? 20 :
				(reading || !listener ? 100 : INFINITE);
			const auto result = MsgWaitForMultipleObjectsEx(1, &wake, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
			if (result == WAIT_FAILED)
				break;
			MSG message{};
			while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
				TranslateMessage(&message);
				DispatchMessageW(&message);
			}
		}
		if (listener)
			RemoveClipboardFormatListener(window);
		DestroyWindow(window);
	}
};

void VNCviewerApp::SetClipboardWorkspaceFocus(const std::shared_ptr<ClipboardFiles::RemoteSession>& session, bool focused)
{
	if (!session || !session->IsConnected())
		return;
	try {
		ClipboardWorkspace* clipboard = nullptr;
		{
			std::lock_guard<std::mutex> lock(m_clipboardWorkspaceMutex);
			if (!m_clipboardWorkspace && focused)
				m_clipboardWorkspace = std::make_unique<ClipboardWorkspace>();
			clipboard = m_clipboardWorkspace.get();
		}
		if (clipboard)
			clipboard->Focus(session, focused);
	}
	catch (const std::exception&) {
		vnclog.Print(2, _T("Workspace clipboard focus failed\n"));
	}
}

void VNCviewerApp::UpdateClipboardWorkspace(const std::shared_ptr<ClipboardFiles::RemoteSession>& session,
	ClipboardFiles::Wire::Packet packet)
{
	try {
		ClipboardWorkspace* clipboard = nullptr;
		{
			std::lock_guard<std::mutex> lock(m_clipboardWorkspaceMutex);
			if (!m_clipboardWorkspace)
				m_clipboardWorkspace = std::make_unique<ClipboardWorkspace>();
			clipboard = m_clipboardWorkspace.get();
		}
		clipboard->Receive(session, std::move(packet));
	}
	catch (const std::exception&) {
		vnclog.Print(2, _T("Workspace clipboard update failed\n"));
	}
}

void VNCviewerApp::RemoveClipboardWorkspacePeer(const std::shared_ptr<ClipboardFiles::RemoteSession>& session)
{
	std::lock_guard<std::mutex> lock(m_clipboardWorkspaceMutex);
	if (session && m_clipboardWorkspace)
		m_clipboardWorkspace->Remove(session);
}

std::vector<VNCviewerApp::ClipboardPeer> VNCviewerApp::FileClipboardPeers(const ClientConnection* target, bool includeLocal)
{
	std::vector<ClipboardPeer> peers;
	if (auto local = includeLocal ? LocalFileShares() : nullptr) {
		wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1]{};
		DWORD length = ARRAYSIZE(computer);
		if (GetComputerNameW(computer, &length))
			peers.push_back({std::wstring(computer, length), std::move(local)});
	}
	omni_mutex_lock lock(m_clilistMutex);
	for (const auto connection : m_clilist) {
		if (!connection || connection == target)
			continue;
		auto session = connection->FileClipboardSession();
		if (!session)
			continue;
		auto name = std::wstring(connection->m_host);
		if (connection->m_port > 0)
			name += L":" + std::to_wstring(connection->m_port);
		peers.push_back({std::move(name), std::move(session)});
	}
	return peers;
}

bool VNCviewerApp::ManagedClipboard()
{
	omni_mutex_lock lock(m_clilistMutex);
	for (const auto connection : m_clilist) {
		if (connection && connection->FileClipboardSession())
			return true;
	}
	return false;
}

// ----------------------------------------------


VNCviewerApp::~VNCviewerApp() {
	m_clipboardWorkspace.reset();
	m_nativeClipboard.reset();
	if (m_localPasteTimer) {
		KillTimer(nullptr, m_localPasteTimer);
		m_localPasteTimer = 0;
	}
	if (m_localShares)
		m_localShares->remote->Disconnect();
	LowLevelHook::Release();
		
	
	// Clean up winsock
	WSACleanup();
	
	vnclog.Print(2, _T("VNC Viewer closing down\n"));

}
