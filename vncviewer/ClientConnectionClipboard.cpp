// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2025 UltraVNC Team Members. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999-2002 Vdacc-VNC & eSVNC Projects. All Rights Reserved.
// SPDX-FileCopyrightText: Copyright (C) 1999 AT&T Laboratories Cambridge. All Rights Reserved.
//


#include "stdhdrs.h"
#include "vncviewer.h"
#include "ClientConnection.h"
#include "VNCviewerApp.h"
#include "Exception.h"
#include "common/ClipboardFileChannel.h"
#include "common/ClipboardFileSession.h"
#include "common/ClipboardShare.h"
#include <atomic>
#include <commctrl.h>
#include <thread>
extern char sz_C1[64];
extern char sz_C2[64];
extern char sz_C3[64];

namespace {
std::wstring PasteText(UINT id)
{
	wchar_t value[512] = {};
	if (!LoadStringW(m_hInstResDLL, id, value, ARRAYSIZE(value)))
		LoadStringW(GetModuleHandleW(nullptr), id, value, ARRAYSIZE(value));
	return value;
}

HWND LocalPasteOwner()
{
	const HWND foreground = GetForegroundWindow();
	wchar_t name[40] = {};
	if (GetClassNameW(foreground, name, ARRAYSIZE(name)) &&
		(wcscmp(name, L"CabinetWClass") == 0 || wcscmp(name, L"ExploreWClass") == 0))
		return foreground;
	return nullptr;
}

}

bool ClientConnection::QueueFileClipboardPaste(std::shared_ptr<ClipboardFiles::RemoteSession> remote,
	uint64_t destination, std::wstring path)
{
	const auto intent = std::make_shared<ClipboardPasteIntent>(ClipboardPasteIntent{std::move(remote), destination, std::move(path)});
	auto& slot = intent->remote ? m_clipboardPasteIntent : m_localClipboardPasteIntent;
	const auto previous = std::atomic_exchange(&slot, intent);
	if (PostMessageW(m_hwndcn, WM_SHARE_PASTE, 0, 0))
		return true;
	auto queued = intent;
	std::atomic_compare_exchange_strong(&slot, &queued, previous);
	return false;
}

void ClientConnection::ShowQueuedFileClipboardPaste()
{
	const auto local = std::atomic_load(&m_localClipboardPasteIntent);
	const auto intent = local ? local : std::atomic_load(&m_clipboardPasteIntent);
	if (!intent || m_clipboardPickerOpen || (m_clipboardPasteUi && !m_clipboardPasteUi->finished.load()))
		return;
	if (intent->remote && GetAncestor(GetForegroundWindow(), GA_ROOT) != m_hwndMain)
		return;
	ShowFileClipboardPaste();
}

namespace {
HRESULT PasteOnViewer(const std::shared_ptr<ClipboardFiles::RemoteSession>& from, uint64_t offer, uint64_t target,
	const std::function<bool()>& cancelled, bool move, const std::function<bool()>& beginMove)
{
	using namespace ClipboardFiles;
	const HANDLE token = OpenShareUserToken();
	if (!token)
		return E_ACCESSDENIED;
	struct CloseToken { HANDLE token; ~CloseToken() { CloseHandle(token); } } close{token};
	if (!ImpersonateLoggedOnUser(token))
		return E_ACCESSDENIED;
	struct RestoreUser { ~RestoreUser() { RevertToSelf(); } } restore;
	SharedDestination destination;
	HRESULT status = ClaimSharedPasteRequest(PasteConsumer::Viewer, target, destination);
	if (FAILED(status))
		return status;
	std::shared_ptr<Source> source;
	status = from->Open(offer, source, cancelled, move);
	if (FAILED(status))
		return status;
	status = CopyToDirectory(destination, *source, cancelled);
	if (move && status == S_OK && (!beginMove() || source->FinishMove() != S_OK))
		return MoveIncomplete;
	return status;
}

std::wstring MenuLabel(const std::wstring& label)
{
	std::wstring result;
	for (const auto ch : label) {
		if (ch == L'&')
			result += L'&';
		result += ch;
	}
	return result;
}
}

std::shared_ptr<ClipboardFiles::RemoteSession> ClientConnection::FileClipboardSession() const
{
	return std::atomic_load(&m_remoteFileClipboard);
}

void ClientConnection::AddFileClipboardButton()
{
	const auto target = FileClipboardSession();
	if (!m_hwndTB || !target || !target->CanPaste() || m_opts->m_restricted)
		return;
	wchar_t label[128] = {};
	const auto text = PasteText(IDS_FILE_PASTE);
	wcsncpy_s(label, text.c_str(), _TRUNCATE);
	const auto index = SendMessageW(m_hwndTB, TB_ADDSTRINGW, 0, reinterpret_cast<LPARAM>(label));
	if (index < 0)
		return;
	TBBUTTON button = {};
	button.iBitmap = I_IMAGENONE;
	button.idCommand = ID_FILE_PASTE;
	button.fsState = TBSTATE_ENABLED;
	button.fsStyle = BTNS_BUTTON | BTNS_AUTOSIZE | BTNS_SHOWTEXT;
	button.iString = index;
	SendMessage(m_hwndTB, TB_ADDBUTTONS, 1, reinterpret_cast<LPARAM>(&button));
}

void ClientConnection::ShowFileClipboardPaste()
{
	if (m_clipboardPickerOpen)
		return;
	m_clipboardPickerOpen = true;
	struct ClosePicker {
		ClientConnection& connection;
		~ClosePicker() {
			connection.m_clipboardPickerOpen = false;
			if (std::atomic_load(&connection.m_localClipboardPasteIntent) || std::atomic_load(&connection.m_clipboardPasteIntent))
				PostMessageW(connection.m_hwndcn, WM_SHARE_PASTE, 0, 0);
		}
	} picker{*this};
	try {
		const auto title = PasteText(IDS_FILE_PASTE);
		const auto active = m_clipboardPasteUi;
		if (active && !active->finished.load()) {
			if (active->phase.load() == ClipboardPasteUi::Phase::Moving) {
				MessageBoxW(m_hwndMain, PasteText(IDS_FILE_MOVE_IN_PROGRESS).c_str(), title.c_str(), MB_ICONINFORMATION);
				return;
			}
			wchar_t status[512] = {};
			const auto bytes = std::to_wstring(active->supplied.load());
			_snwprintf_s(status, _TRUNCATE, PasteText(IDS_FILE_PASTE_ACTIVE).c_str(), bytes.c_str());
			if (MessageBoxW(m_hwndMain, status, title.c_str(), MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) == IDYES) {
				auto copying = ClipboardPasteUi::Phase::Copying;
				active->phase.compare_exchange_strong(copying, ClipboardPasteUi::Phase::Cancelled);
			}
			return;
		}
		auto intent = std::atomic_exchange(&m_localClipboardPasteIntent, std::shared_ptr<ClipboardPasteIntent>{});
		if (!intent)
			intent = std::atomic_exchange(&m_clipboardPasteIntent, std::shared_ptr<ClipboardPasteIntent>{});
		const bool local = intent && !intent->remote;
		const HWND promptOwner = local ? LocalPasteOwner() : m_hwndMain;
		const UINT promptFlags = local ? MB_SETFOREGROUND : 0;
		const auto target = FileClipboardSession();
		if ((!local && (!target || !target->CanPaste() || (intent && intent->remote != target))) ||
			m_opts->m_ViewOnly || m_opts->m_DisableClipboard) {
			MessageBoxW(promptOwner, PasteText(IDS_FILE_PASTE_UNAVAILABLE).c_str(), title.c_str(), MB_ICONINFORMATION | promptFlags);
			return;
		}
		struct Choice {
			VNCviewerApp::ClipboardPeer peer;
			uint64_t offer;
			std::wstring summary;
			bool cut;
			bool move;
			uint64_t order;
		};
		std::vector<Choice> choices;
		for (const auto& peer : m_pApp->FileClipboardPeers(local ? nullptr : this, !local)) {
			const bool canMove = intent && peer.session->CanMove();
			for (const auto& received : peer.session->ReceivedOffers()) {
				const auto& offer = received.packet;
				if (offer.files.empty())
					continue;
				auto summary = offer.files.front().name;
				if (offer.files.size() > 1)
					summary += L" (+" + std::to_wstring(offer.files.size() - 1) + L")";
				choices.push_back({peer, offer.offer, std::move(summary), offer.cut, canMove && offer.cut, received.order});
			}
		}
		if (choices.empty()) {
			MessageBoxW(promptOwner, PasteText(IDS_FILE_PASTE_EMPTY).c_str(), title.c_str(), MB_ICONINFORMATION | promptFlags);
			return;
		}
		std::sort(choices.begin(), choices.end(), [](const Choice& a, const Choice& b) { return a.order > b.order; });
		if (choices.size() > ClipboardFiles::SourceSession::HistoryLimit)
			choices.resize(ClipboardFiles::SourceSession::HistoryLimit);
		int id = 0;
		if (intent) {
			std::vector<std::wstring> labels;
			const auto moveLabel = PasteText(IDS_FILE_MOVE_LABEL);
			for (const auto& choice : choices)
				labels.push_back(MenuLabel(choice.summary + L"\n" + choice.peer.name + (choice.move ? L"  " + moveLabel : L"")));
			std::vector<TASKDIALOG_BUTTON> buttons;
			for (size_t index = 0; index < labels.size(); ++index)
				buttons.push_back({100 + static_cast<int>(index), labels[index].c_str()});
			TASKDIALOGCONFIG dialog{};
			dialog.cbSize = sizeof(dialog);
			dialog.hwndParent = promptOwner;
			dialog.pszWindowTitle = title.c_str();
			dialog.pszContent = intent->path.c_str();
			dialog.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
			dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
			dialog.cButtons = static_cast<UINT>(buttons.size());
			dialog.pButtons = buttons.data();
			dialog.nDefaultButton = IDCANCEL;
			if (local && promptOwner)
				dialog.dwFlags |= TDF_POSITION_RELATIVE_TO_WINDOW;
			if (FAILED(TaskDialogIndirect(&dialog, &id, nullptr, nullptr))) {
				MessageBoxW(promptOwner, PasteText(IDS_FILE_PASTE_UNAVAILABLE).c_str(), title.c_str(), MB_ICONINFORMATION | promptFlags);
				return;
			}
			id -= 99;
		}
		else {
			const HMENU popup = CreatePopupMenu();
			if (!popup)
				return;
			struct MenuScope { HMENU menu; ~MenuScope() { DestroyMenu(menu); } } menu{popup};
			for (size_t i = 0; i < choices.size(); ++i) {
				const auto label = MenuLabel(choices[i].peer.name + L"  " + choices[i].summary);
				AppendMenuW(popup, MF_STRING, i + 1, label.c_str());
			}
			POINT cursor{};
			GetCursorPos(&cursor);
			id = TrackPopupMenu(popup, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
				cursor.x, cursor.y, 0, m_hwndMain, nullptr);
		}
		if (id < 1 || static_cast<size_t>(id) > choices.size())
			return;
		const auto& choice = choices[id - 1];
		auto destination = local ? std::wstring() : std::wstring(m_host);
		if (!local && m_port > 0)
			destination += L":" + std::to_wstring(m_port);
		if (intent)
			destination += (local ? L"" : L"\n") + intent->path;
		std::vector<wchar_t> preview(1024 + destination.size() + choice.summary.size() + choice.peer.name.size());
		_snwprintf_s(preview.data(), preview.size(), _TRUNCATE,
			PasteText(choice.move ? IDS_FILE_MOVE_CONFIRM : IDS_FILE_PASTE_CONFIRM).c_str(),
			choice.summary.c_str(), choice.peer.name.c_str(), destination.c_str());
		std::wstring question(preview.data());
		if (choice.cut && !choice.move)
			question += L"\n\n" + PasteText(IDS_FILE_PASTE_CUT);
		if (MessageBoxW(promptOwner, question.c_str(), title.c_str(), MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2 | promptFlags) != IDYES)
			return;

		if (!SetTimer(m_hwndMain, CLIPBOARD_PASTE_TIMER, 250, nullptr))
			return;
		m_clipboardPasteUi = std::make_shared<ClipboardPasteUi>();
		const auto state = m_clipboardPasteUi;
		const auto source = choice.peer.session;
		const auto offer = choice.offer;
		const uint64_t destinationId = intent ? intent->destination : 0;
		const bool move = choice.move;
		std::thread([target, state, source, offer, local, destinationId, move] {
			const auto cancelled = [state] { return state->phase.load() == ClipboardPasteUi::Phase::Cancelled; };
			const auto beginMove = [state] {
				auto copying = ClipboardPasteUi::Phase::Copying;
				return state->phase.compare_exchange_strong(copying, ClipboardPasteUi::Phase::Moving);
			};
			const HRESULT result = local ? PasteOnViewer(source, offer, destinationId, cancelled, move, beginMove) :
				target->PasteFrom(source, offer, cancelled, [state](DWORD amount) { state->supplied.fetch_add(amount); },
					destinationId, move, beginMove);
			state->result.store(result);
			state->finished.store(true);
		}).detach();
	}
	catch (const std::exception&) {
		KillTimer(m_hwndMain, CLIPBOARD_PASTE_TIMER);
		m_clipboardPasteUi.reset();
	}
}

void ClientConnection::PollFileClipboardPaste()
{
	if (!m_clipboardPasteUi || !m_clipboardPasteUi->finished.load())
		return;
	const HRESULT result = m_clipboardPasteUi->result.load();
	m_clipboardPasteUi.reset();
	KillTimer(m_hwndMain, CLIPBOARD_PASTE_TIMER);
	if (std::atomic_load(&m_localClipboardPasteIntent) || std::atomic_load(&m_clipboardPasteIntent))
		PostMessageW(m_hwndcn, WM_SHARE_PASTE, 0, 0);
	if (SUCCEEDED(result) || result == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED))
		return;
	UINT label;
	if (result == ClipboardFiles::MoveIncomplete)
		label = IDS_FILE_MOVE_INCOMPLETE;
	else if (result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
		label = IDS_FILE_PASTE_TARGET;
	else if (result == HRESULT_FROM_WIN32(ERROR_RETRY))
		label = IDS_FILE_PASTE_CHANGED;
	else if (result == DV_E_FORMATETC)
		label = IDS_FILE_PASTE_CLIPBOARD;
	else
		label = IDS_FILE_PASTE_FAILED;
	wchar_t message[512] = {};
	if (label == IDS_FILE_PASTE_FAILED)
		_snwprintf_s(message, _TRUNCATE, PasteText(label).c_str(), static_cast<unsigned long>(result));
	else
		wcsncpy_s(message, PasteText(label).c_str(), _TRUNCATE);
	MessageBoxW(m_hwndMain, message, PasteText(IDS_FILE_PASTE).c_str(), MB_ICONWARNING);
}

struct ClientConnection::FileClipboardChannel {
	std::mutex mutex;
	std::shared_ptr<ClipboardFiles::Channel::Connection> connection;
	bool started = false;
	bool closed = false;

	void Stop()
	{
		std::lock_guard<std::mutex> lock(mutex);
		closed = true;
		if (connection)
			connection->Stop();
	}

	bool Send(const ClipboardFiles::Wire::Packet& packet)
	{
		std::shared_ptr<ClipboardFiles::Channel::Connection> live;
		{
			std::lock_guard<std::mutex> lock(mutex);
			live = connection;
		}
		return live && live->Send(packet);
	}

	static void Start(const std::shared_ptr<FileClipboardChannel>& state,
		const std::shared_ptr<ClipboardFiles::RemoteSession>& transport, SOCKET control,
		const ClipboardFiles::Channel::Ticket& ticket)
	{
		using namespace ClipboardFiles;
		Channel::Endpoints endpoints;
		if (!endpoints.Read(control))
			return;
		{
			std::lock_guard<std::mutex> lock(state->mutex);
			if (state->started || state->closed)
				return;
			state->started = true;
		}
		try {
			std::thread([state, transport, endpoints, ticket] {
				std::shared_ptr<Channel::Connection> live;
				try {
					live = Channel::Connect(endpoints, ticket);
				}
				catch (const std::bad_alloc&) {
					return;
				}
				if (!live)
					return;
				{
					std::lock_guard<std::mutex> lock(state->mutex);
					if (state->closed)
						return;
					state->connection = live;
				}
				Wire::Packet packet;
				while (live->Receive(Wire::Command::Data, packet))
					transport->Receive(std::move(packet));
				std::lock_guard<std::mutex> lock(state->mutex);
				state->connection.reset();
			}).detach();
		}
		catch (const std::system_error&) {
		}
	}
};

void ClientConnection::SetFileClipboardSupport(bool enabled)
{
	if (!enabled || !m_running || m_bKillThread || m_fUsePlugin ||
		m_opts->m_ViewOnly || m_opts->m_DisableClipboard) {
		DisconnectFileClipboard();
		return;
	}
	if (std::atomic_load(&m_remoteFileClipboard))
		return;
	try {
		const auto channel = std::make_shared<FileClipboardChannel>();
		const auto transport = ClipboardFiles::RemoteSession::Attach([this, channel](const ClipboardFiles::Wire::Packet& packet) {
			if (!m_running || m_bKillThread || m_sock == INVALID_SOCKET)
				return false;
			if ((m_opts->m_ViewOnly || m_opts->m_DisableClipboard) && packet.command != ClipboardFiles::Wire::Command::Cancel)
				return false;
			if (packet.command == ClipboardFiles::Wire::Command::PasteData && channel->Send(packet))
				return true;
			std::vector<BYTE> frame;
			if (!ClipboardFiles::Wire::Encode(packet, frame))
				return false;
			return Write(reinterpret_cast<char*>(frame.data()), static_cast<int>(frame.size()), false);
		});
		m_textAttemptedSequence.store(GetClipboardSequenceNumber());
		std::atomic_store(&m_fileClipboardChannel, channel);
		std::atomic_store(&m_remoteFileClipboard, transport);
		if (!transport->Refresh())
			DisconnectFileClipboard();
	}
	catch (const std::bad_alloc&) {
		DisconnectFileClipboard();
	}
}

void ClientConnection::ReadFileClipboard()
{
	namespace Wire = ClipboardFiles::Wire;
	const auto transport = std::atomic_load(&m_remoteFileClipboard);
	Wire::Header header;
	BYTE bytes[Wire::HeaderBytes] = {rfbClipboardFiles};
	ReadExact(reinterpret_cast<char*>(bytes + 1), sizeof(bytes) - 1);
	if (m_nTO != 1 || !Wire::ReadHeader(bytes, header) ||
		Wire::IsSourceRequest(header.command) || Wire::IsTargetRequest(header.command))
		throw ErrorException(L"Invalid file clipboard response.");
	try {
		std::vector<BYTE> body(header.bodySize);
		ReadExact(reinterpret_cast<char*>(body.data()), static_cast<int>(body.size()));
		Wire::Packet packet;
		if (!Wire::Decode(header, body, packet))
			throw ErrorException(L"Invalid file clipboard data.");
		if (!transport || m_opts->m_ViewOnly || m_opts->m_DisableClipboard)
			return;
		if (packet.command == Wire::Command::WorkspaceUpdate || packet.command == Wire::Command::WorkspacePublished) {
			if (m_workspaceSyncSupported.load())
				m_pApp->UpdateClipboardWorkspace(transport, std::move(packet));
			return;
		}
		if (packet.command == Wire::Command::NativeTextReady) {
			if (m_workspaceClipboardSupported.load()) {
				if (!packet.request && !packet.file && packet.destination) {
					const auto copy = static_cast<uint32_t>(packet.destination);
					if (packet.error == E_PENDING) {
						m_workspacePendingCopy.store(copy);
						m_pApp->SetWorkspaceClipboardPending(transport, copy, true);
					}
					else if (packet.error == S_FALSE && m_workspacePendingCopy.load() == copy) {
						m_workspacePendingCopy.store(0);
						m_pApp->SetWorkspaceClipboardPending(transport, copy, false);
					}
				}
				else if (packet.request && packet.file && FAILED(packet.error))
					PostMessageW(m_hwndcn, WM_TEXT_CLIPBOARD_RESULT, packet.request, packet.error);
			}
			else if (m_textPrepareSupported.load()) {
				m_textTargetSequence.store(static_cast<DWORD>(packet.destination));
				if (packet.request && SUCCEEDED(packet.error))
					m_textPreparedSequence.store(packet.request);
				if (packet.request && packet.file && FAILED(packet.error))
					PostMessageW(m_hwndcn, WM_TEXT_CLIPBOARD_RESULT, packet.request, packet.error);
			}
			return;
		}
		if (packet.command == Wire::Command::WorkspaceCopy && m_workspaceClipboardSupported.load()) {
			const auto before = GetClipboardSequenceNumber();
			const auto pendingCopy = m_workspacePendingCopy.exchange(0);
			const bool accepted = m_pApp->PublishNativeClipboard(transport, 0, std::move(packet.nativeContent),
				true, pendingCopy == packet.request ? pendingCopy : 0);
			m_workspaceRemoteCopy.store((uint64_t(packet.request) << 32) | (accepted ? before : 0));
			return;
		}
		if (packet.command == Wire::Command::PasteIntent) {
			if (transport->CanPaste())
				QueueFileClipboardPaste(transport, packet.destination, std::move(packet.targetPath));
			return;
		}
		if (packet.command == Wire::Command::ChannelOffer) {
			const auto channel = std::atomic_load(&m_fileClipboardChannel);
			if (channel && !m_Is_Listening && m_connectionType == DIRECT_TCP && !m_fUsePlugin && transport->CanPaste())
				FileClipboardChannel::Start(channel, transport, m_sock, packet.channelTicket);
		}
		else if (packet.command == Wire::Command::NativeOffer || packet.command == Wire::Command::NativeText ||
			(packet.command == Wire::Command::NativeContent && m_nativeContentSupported.load())) {
			auto update = std::make_shared<NativeClipboardUpdate>();
			if (packet.command == Wire::Command::NativeOffer) {
				update->fileOffer = packet.offer;
				transport->Receive(std::move(packet));
			}
			else if (packet.command == Wire::Command::NativeText)
				update->content = ClipboardFiles::NativeTextContent(packet.text);
			else
				update->content = std::move(packet.nativeContent);
			std::atomic_store(&m_nativeClipboardUpdate, std::move(update));
			PostMessageW(m_hwndcn, WM_NATIVE_CLIPBOARD, 0, 0);
		}
		else
			transport->Receive(std::move(packet));
	}
	catch (const std::bad_alloc&) {
		throw ErrorException(L"Unable to receive file clipboard data.");
	}
}

void ClientConnection::ApplyNativeClipboardUpdate()
{
	auto update = std::atomic_exchange(&m_nativeClipboardUpdate, std::shared_ptr<NativeClipboardUpdate>{});
	if (update && !m_opts->m_ViewOnly && !m_opts->m_DisableClipboard)
		m_pApp->PublishNativeClipboard(FileClipboardSession(), update->fileOffer, std::move(update->content));
}

bool ClientConnection::UsesLegacyClipboard() const
{
	return !m_workspaceSyncSupported.load() && !m_textPasteSupported.load() && !m_textPrepareSupported.load() &&
		(!m_pApp->ManagedClipboard() || GetForegroundWindow() == m_hwndMain);
}

bool ClientConnection::PrepareNativeClipboard(uint32_t pasteKey)
{
	if (m_workspaceSyncSupported.load())
		return true;
	const bool workspace = m_workspaceClipboardSupported.load();
	const bool content = m_nativeContentSupported.load();
	const bool guarded = workspace || content || m_textPrepareSupported.load();
	if ((!guarded && !m_textPasteSupported.load()) ||
		!m_running || m_opts->m_ViewOnly || m_opts->m_DisableClipboard ||
		m_remote_mouse_disable || GetForegroundWindow() != m_hwndMain ||
		(GetFocus() != m_hwndcn && GetFocus() != m_hwndMain))
		return true;
	const auto session = FileClipboardSession();
	if (!session)
		return true;
	using namespace ClipboardFiles;
	const DWORD current = GetClipboardSequenceNumber();
	if (!pasteKey && current && current == m_textAttemptedSequence.load())
		return true;
	uint32_t request = 0;
	if (workspace) {
		if (++m_workspaceRequest == 0)
			++m_workspaceRequest;
		request = m_workspaceRequest;
	}
	const auto reject = [&](DWORD sequence, HRESULT status) {
		if (!guarded || !pasteKey)
			return true;
		if (!workspace)
			m_textGuardedSequence.store(sequence);
		PostMessageW(m_hwndcn, WM_TEXT_CLIPBOARD_RESULT, workspace ? request : sequence, status);
		return false;
	};
	try {
		Wire::Packet packet;
		DWORD sequence = 0;
		const bool rich = workspace || content;
		const HRESULT workspaceRead = workspace ?
			m_pApp->ReadWorkspaceClipboard(session, packet.nativeContent, sequence, pasteKey != 0) : S_FALSE;
		if (workspaceRead == E_PENDING)
			return reject(current, workspaceRead);
		const bool routed = workspaceRead == S_OK;
		HRESULT read = routed ? (packet.nativeContent.empty() ? S_FALSE : S_OK) :
			(rich ? ReadNativeClipboardContent(packet.nativeContent, sequence) : ReadClipboardText(packet.text, sequence));
		for (unsigned attempt = 0; workspace && pasteKey && read == CLIPBRD_E_CANT_OPEN && attempt < 4; ++attempt) {
			Sleep(8);
			read = ReadNativeClipboardContent(packet.nativeContent, sequence);
		}
		if (FAILED(read) && current && (rich ? HasNativeClipboardContent() : IsClipboardFormatAvailable(CF_UNICODETEXT)))
			return reject(current, read);
		if (read != S_OK || !sequence || (!workspace && sequence == m_textPreparedSequence.load()) ||
			(!routed && m_pApp->NativeClipboardFrom(session, sequence)))
			return true;
		if (GetClipboardSequenceNumber() != sequence)
			return reject(GetClipboardSequenceNumber(), HRESULT_FROM_WIN32(ERROR_RETRY));
		packet.command = workspace ? Wire::Command::WorkspacePrepare : content ? Wire::Command::NativeContentPrepare :
			(guarded ? Wire::Command::NativeTextPrepare : Wire::Command::NativeTextSet);
		packet.request = workspace ? request : sequence;
		if (workspace) {
			const auto observed = m_workspaceRemoteCopy.load();
			packet.destination = static_cast<DWORD>(observed) == sequence ? 0 : observed >> 32;
		}
		else
			packet.destination = m_textTargetSequence.load();
		packet.file = pasteKey;
		std::vector<BYTE> frame;
		if (!Wire::Encode(packet, frame))
			return reject(sequence, HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE));
		// A bitmap can exceed the socket buffer. Finish the framed write before
		// the following input event uses the short interactive send timeout.
		const bool largeFrame = frame.size() >= G_SENDBUFFER;
		if (Write(reinterpret_cast<char*>(frame.data()), static_cast<int>(frame.size()), !largeFrame, true,
			largeFrame ? 250 : 5)) {
			m_textAttemptedSequence.store(sequence);
			if (!workspace && guarded && pasteKey)
				m_textGuardedSequence.store(sequence);
			return true;
		}
	}
	catch (const std::bad_alloc&) {
		return reject(current, E_OUTOFMEMORY);
	}
	return !guarded || !pasteKey;
}

void ClientConnection::UpdateWorkspaceClipboardFocus(bool focused)
{
	if (m_workspaceSyncSupported.load()) {
		const bool usable = focused && m_running && !m_opts->m_ViewOnly && !m_opts->m_DisableClipboard &&
			!m_remote_mouse_disable && GetForegroundWindow() == m_hwndMain &&
			(GetFocus() == m_hwndcn || GetFocus() == m_hwndMain);
		m_pApp->SetClipboardWorkspaceFocus(FileClipboardSession(), usable);
	}
}

void ClientConnection::TextClipboardResult(DWORD request, HRESULT status)
{
	if (m_workspaceClipboardSupported.load()) {
		if (request != m_workspaceRequest || GetForegroundWindow() != m_hwndMain)
			return;
		const UINT message = status == DV_E_FORMATETC || status == HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE) ?
			IDS_CLIPBOARD_CONTENT_UNAVAILABLE : IDS_WORKSPACE_PASTE_NOT_READY;
		MessageBoxW(m_hwndMain, PasteText(message).c_str(),
			PasteText(IDS_MENU_CLIPBOARD).c_str(), MB_ICONINFORMATION);
		return;
	}
	if (m_textGuardedSequence.load() != request || m_textPreparedSequence.load() == request ||
		GetClipboardSequenceNumber() != request || GetForegroundWindow() != m_hwndMain)
		return;
	m_textGuardedSequence.store(0);
	if (status == HRESULT_FROM_WIN32(ERROR_RETRY))
		m_textPreparedSequence.store(request); // A newer copy belongs to the destination.
	const UINT message = status == DV_E_FORMATETC || status == HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE) ?
		IDS_CLIPBOARD_CONTENT_UNAVAILABLE : IDS_TEXT_CLIPBOARD_NOT_READY;
	MessageBoxW(m_hwndMain, PasteText(message).c_str(),
		PasteText(IDS_MENU_CLIPBOARD).c_str(), MB_ICONINFORMATION);
}

void ClientConnection::DisconnectFileClipboard()
{
	m_textPasteSupported.store(false);
	m_textPrepareSupported.store(false);
	m_nativeContentSupported.store(false);
	m_workspaceClipboardSupported.store(false);
	m_workspaceSyncSupported.store(false);
	const auto pendingCopy = m_workspacePendingCopy.exchange(0);
	m_workspaceRemoteCopy.store(0);
	m_textTargetSequence.store(0);
	m_textAttemptedSequence.store(0);
	m_textPreparedSequence.store(0);
	m_textGuardedSequence.store(0);
	std::atomic_store(&m_nativeClipboardUpdate, std::shared_ptr<NativeClipboardUpdate>{});
	const auto channel = std::atomic_exchange(&m_fileClipboardChannel, std::shared_ptr<FileClipboardChannel>{});
	if (channel)
		channel->Stop();
	const auto transport = std::atomic_exchange(&m_remoteFileClipboard,
		std::shared_ptr<ClipboardFiles::RemoteSession>{});
	if (transport) {
		transport->Disconnect();
		m_pApp->RemoveClipboardWorkspacePeer(transport);
	}
	if (transport && pendingCopy)
		m_pApp->SetWorkspaceClipboardPending(transport, pendingCopy, false);
}

// This file contains the code for getting text from, and putting text into
// the Windows clipboard.

//
// ProcessClipboardChange
// Called by ClientConnection::WndProc.
// We've been informed that the local clipboard has been updated.
// If it's text we want to send it to the server.
//

void ClientConnection::ProcessLocalClipboardChange()
{
	vnclog.Print(2, _T("Clipboard changed\n"));
	m_textAttemptedSequence.store(0);
	
	HWND hOwner = GetClipboardOwner();

	//adzm 2010-05-11 - Ignore clipboard while initializing (copying a password, for example, will end up sending a packet and causing a failure)
	if (!m_running)
	{
		vnclog.Print(2, _T("Ignore Clipboard while initializing!\n"));
		//m_initialClipboardSeen = true;
	}
	else if (m_settingClipboardViewer)
	{
		vnclog.Print(2, _T("Ignore Clipboard while setting viewer!\n"));
		//m_initialClipboardSeen = true;
	}
	else if (m_pFileTransfer && (m_pFileTransfer->m_fFileTransferRunning ||m_pFileTransfer->m_fFileUploadRunning || m_pFileTransfer->m_fFileDownloadRunning))
	{
		vnclog.Print(2, _T("Ignore Clipboard while File Transfer is buzy!\n"));
		//m_initialClipboardSeen = true;
	}
	else if (hOwner == m_hwndcn) {
		vnclog.Print(2, _T("We changed it - ignore!\n"));
	/*} else if (!m_initialClipboardSeen) {
		vnclog.Print(2, _T("Don't send initial clipboard!\n"));
		m_initialClipboardSeen = true;*/
	} else if (!m_opts->m_DisableClipboard && !m_opts->m_ViewOnly && UsesLegacyClipboard()) {
		UpdateRemoteClipboard();
	}
	// Pass the message to the next window in clipboard viewer chain
	if (m_hwndNextViewer != NULL && m_hwndNextViewer != (HWND)INVALID_HANDLE_VALUE) {
		vnclog.Print(6, _T("Passing WM_DRAWCLIPBOARD to 0x%08x\n"), m_hwndNextViewer);
		// use SendNotifyMessage instead of SendMessage so misbehaving or hung applications
		// (like ourself before this) won't cause our thread to hang.
		::SendNotifyMessage(m_hwndNextViewer, WM_DRAWCLIPBOARD , 0,0); 
	} else {
		vnclog.Print(6, _T("No next window in chain; WM_DRAWCLIPBOARD will not be passed\n"), m_hwndNextViewer);
	}
}


// adzm - 2010-07 - Extended clipboard
void ClientConnection::UpdateRemoteClipboard(CARD32 overrideFlags)
{			
	if (!UsesLegacyClipboard())
		return;
	// The clipboard should not be modified by more than one thread at once
	omni_mutex_lock l(m_clipMutex);
	
	if (m_clipboard.settings.m_bSupportsEx) {
		if (m_opts->m_DisableClipboard || m_opts->m_ViewOnly || !m_running ||
			(m_pFileTransfer && (m_pFileTransfer->m_fFileTransferRunning || m_pFileTransfer->m_fFileUploadRunning || m_pFileTransfer->m_fFileDownloadRunning)))
			return;
		ClipboardData newClipboard;

		if (newClipboard.Load(NULL, true)) {
			if (m_clipboard.m_hasExtendedCRC && newClipboard.ExtendedCRC() == m_clipboard.m_extendedCRC && overrideFlags == 0) {
				vnclog.Print(6, _T("Ignoring extended SendClientCutText due to identical data\n"));
				return;
			}

			m_clipboard.UpdateClipTextEx(newClipboard, overrideFlags);
			
			if (m_clipboard.m_bNeedToProvide) {
				m_clipboard.m_bNeedToProvide = false;
				int actualLen = m_clipboard.extendedClipboardDataMessage.GetDataLength();

				rfbClientCutTextMsg message;
				memset(&message, 0, sizeof(rfbClientCutTextMsg));
				message.type = rfbClientCutText;

				message.length = Swap32IfLE(-actualLen);
				
				//adzm 2010-09
				WriteExactQueue((char*)&message, sz_rfbClientCutTextMsg, rfbClientCutText);
				WriteExact((char*)(m_clipboard.extendedClipboardDataMessage.GetData()), m_clipboard.extendedClipboardDataMessage.GetDataLength());
			
				vnclog.Print(6, _T("Sent extended clipboard\n"));
			}

			m_clipboard.extendedClipboardDataMessage.Reset();

			if (m_clipboard.m_bNeedToNotify) {
				m_clipboard.m_bNeedToNotify = false;
				if (m_clipboard.settings.m_bSupportsEx) {

					int actualLen =m_clipboard.extendedClipboardDataNotifyMessage.GetDataLength();

					rfbClientCutTextMsg message;
					memset(&message, 0, sizeof(rfbClientCutTextMsg));
					message.type = rfbClientCutText;

					message.length = Swap32IfLE(-actualLen);

					WriteExactQueue((char*)&message, sz_rfbClientCutTextMsg, rfbClientCutText);
					WriteExact((char*)(m_clipboard.extendedClipboardDataNotifyMessage.GetData()), m_clipboard.extendedClipboardDataNotifyMessage.GetDataLength());

				}
				m_clipboard.extendedClipboardDataNotifyMessage.Reset();
			}

		} else {
			vnclog.Print(6, _T("Failed to load local clipboard!\n"));
		}
	} else {		
		vnclog.Print(6, _T("Checking clipboard...\n"));
		ClipboardHolder holder(m_hwndcn);
		if (holder.m_bIsOpen) {
			vnclog.Print(6, _T("Opened...\n"));
			HGLOBAL hglb = GetClipboardData(CF_TEXT); 
			if (hglb == NULL) {				
				vnclog.Print(6, _T("No CF_TEXT!\n"));
			} else {
				vnclog.Print(6, _T("Got CF_TEXT!\n"));
				LPSTR lpstr = (LPSTR) GlobalLock(hglb);  
				
				char *contents = new char[strlen(lpstr) + 1];
				char *unixcontents = new char[strlen(lpstr) + 1];
				strcpy_s(contents, strlen(lpstr) + 1, lpstr);
				GlobalUnlock(hglb);  		
				
				// Translate to Unix-format lines before sending
				int j = 0;
				for (int i = 0; contents[i] != '\0'; i++) {
					if (contents[i] != '\x0d') {
						unixcontents[j++] = contents[i];
					}
				}
				unixcontents[j] = '\0';
				try {
					SendClientCutText(unixcontents, strlen(unixcontents));
				} catch (WarningException &e) {
					vnclog.Print(0, _T("Exception while sending clipboard text : %s\n"), e.GetInfo());
					DestroyWindow(m_hwndcn);
				}
				delete [] contents; 
				delete [] unixcontents;
			}
		} 
	}
}

// adzm - 2010-07 - Extended clipboard
void ClientConnection::UpdateRemoteClipboardCaps(bool bSavePreferences)
{
	omni_mutex_lock l(m_clipMutex);
	if (!m_clipboard.settings.m_bSupportsEx) return;

	ExtendedClipboardDataMessage extendedClipboardDataMessage;
	
	if (m_opts->m_DisableClipboard || m_opts->m_ViewOnly) {
		// messages and formats that we can handle
		extendedClipboardDataMessage.m_pExtendedData->flags = Swap32IfLE(clipCaps | clipText | clipRTF | clipHTML | clipDIB);

		// now include our limits in order of enum value
		extendedClipboardDataMessage.AppendInt(0);
		extendedClipboardDataMessage.AppendInt(0);
		extendedClipboardDataMessage.AppendInt(0);
		extendedClipboardDataMessage.AppendInt(0);
	} else {
		if (bSavePreferences) {
			SaveClipboardPreferences();
		}
		m_clipboard.settings.PrepareCapsPacket(extendedClipboardDataMessage);
	}

	int actualLen = extendedClipboardDataMessage.GetDataLength();

	rfbClientCutTextMsg message;
	memset(&message, 0, sizeof(rfbClientCutTextMsg));
	message.type = rfbClientCutText;

	message.length = Swap32IfLE(-actualLen);
	
	//adzm 2010-09
	WriteExactQueue((char*)&message, sz_rfbClientCutTextMsg, rfbClientCutText);
	WriteExact((char*)(extendedClipboardDataMessage.GetData()), extendedClipboardDataMessage.GetDataLength());
}

void ClientConnection::RequestRemoteClipboard(CARD32 formats, bool automatic)
{
	if (!UsesLegacyClipboard())
		return;
	omni_mutex_lock l(m_clipMutex);
	if (!m_clipboard.settings.m_bSupportsEx || m_opts->m_DisableClipboard || m_opts->m_ViewOnly || !m_running ||
		(m_pFileTransfer && (m_pFileTransfer->m_fFileTransferRunning || m_pFileTransfer->m_fFileUploadRunning || m_pFileTransfer->m_fFileDownloadRunning)))
		return;
	formats = m_clipboard.RequestFormats(formats, automatic);
	if (!formats)
		return;
	ExtendedClipboardDataMessage extendedClipboardDataMessage;

	int actualLen = extendedClipboardDataMessage.GetDataLength();
	extendedClipboardDataMessage.AddFlag(clipRequest | formats);

	rfbClientCutTextMsg message;
	memset(&message, 0, sizeof(rfbClientCutTextMsg));
	message.type = rfbClientCutText;

	message.length = Swap32IfLE(-actualLen);
	
	//adzm 2010-09
	WriteExactQueue((char*)&message, sz_rfbClientCutTextMsg, rfbClientCutText);
	WriteExact((char*)(extendedClipboardDataMessage.GetData()), extendedClipboardDataMessage.GetDataLength());
}

// We've read some text from the remote server, and
// we need to copy it into the local clipboard.
// Called by ClientConnection::ReadServerCutText()
// adzm - 2010-07 - Extended clipboard
void ClientConnection::UpdateLocalClipboard(char *buf, int len)
{	
	if (m_opts->m_DisableClipboard || m_opts->m_ViewOnly || !UsesLegacyClipboard())
		return;

	// Copy to wincontents replacing LF with CR-LF
	char *wincontents = new char[len * 2 + 1];

	int j = 0;;
	for (int i = 0; buf[i] != 0; i++, j++) {
		if (buf[i] == '\x0a') {
			wincontents[j++] = '\x0d';
			len++;
		}
		wincontents[j] = buf[i];
	}
	wincontents[j] = '\0';

    // The clipboard should not be modified by more than one thread at once
    {
        omni_mutex_lock l(m_clipMutex);
		ClipboardHolder holder(m_hwndcn);

		if (!holder.m_bIsOpen) {
			vnclog.Print(2, _T("UpdateLocalClipboard: Failed to open clipboard! Last error 0x%08x"), GetLastError());
			delete [] wincontents;
			return;
        }
        if (! ::EmptyClipboard()) {
			vnclog.Print(2, _T("UpdateLocalClipboard: Failed to empty clipboard! Last error 0x%08x"), GetLastError());
			delete [] wincontents;
			return;
        }
			
		int finalLen = strlen(wincontents) + 1;

        // Allocate a global memory object for the text. 
        HGLOBAL hglbCopy = GlobalAlloc(GMEM_DDESHARE, finalLen); // in bytes
        if (hglbCopy != NULL) { 
	        // Lock the handle and copy the text to the buffer.  
	        LPSTR lpstrCopy = (LPSTR) GlobalLock(hglbCopy);
			memcpy(lpstrCopy, wincontents, finalLen); // in bytes
	        lpstrCopy[finalLen - 1] = 0;    // null character
	        GlobalUnlock(hglbCopy);          // Place the handle on the clipboard.  
			
			// Convert ANSI to Unicode for m_strLastCutText (now std::wstring)
			int nWideLen = MultiByteToWideChar(CP_ACP, 0, wincontents, -1, NULL, 0);
			if (nWideLen > 0) {
				wchar_t* wideStr = new wchar_t[nWideLen];
				MultiByteToWideChar(CP_ACP, 0, wincontents, -1, wideStr, nWideLen);
				m_clipboard.m_strLastCutText = wideStr;
				delete[] wideStr;
			}

	        SetClipboardData(CF_TEXT, hglbCopy); 
        }
		
        delete [] wincontents;
    }
}

void ClientConnection::SaveClipboardPreferences()
{
	omni_mutex_lock l(m_clipMutex);

	{
		DWORD dwClipboardPrefs = 0;
		if (m_clipboard.settings.m_nLimitText > 0) {
			dwClipboardPrefs |= clipText;
		}
		if (m_clipboard.settings.m_nLimitRTF > 0) {
			dwClipboardPrefs |= clipRTF;
		}
		if (m_clipboard.settings.m_nLimitHTML > 0) {
			dwClipboardPrefs |= clipHTML;
		}
		//ofnInit();
		char buf[32];
		sprintf_s(buf, "%d", dwClipboardPrefs);
		{ char _fn[MAX_PATH]; WideCharToMultiByte(CP_UTF8,0,m_opts->getDefaultOptionsFileName(),-1,_fn,MAX_PATH,NULL,NULL); vnclog.Print(1, _T("Saving to %S\n"), m_opts->getDefaultOptionsFileName()); WritePrivateProfileStringA("connection", "ClipboardPrefs", buf, _fn); }
	}
}

bool ClientConnection::LoadClipboardPreferences()
{
	omni_mutex_lock l(m_clipMutex);
	DWORD dwClipboardPrefs = 0;
//	ofnInit();
	{ char _fn[MAX_PATH]; WideCharToMultiByte(CP_UTF8,0,m_opts->getDefaultOptionsFileName(),-1,_fn,MAX_PATH,NULL,NULL); vnclog.Print(1, _T("Loading from %S\n"), m_opts->getDefaultOptionsFileName()); dwClipboardPrefs = clipText | clipRTF | clipHTML; dwClipboardPrefs = GetPrivateProfileIntA("connection", "ClipboardPrefs", dwClipboardPrefs, _fn); }
	dwClipboardPrefs |= clipText;
	if (!(dwClipboardPrefs & clipRTF)) {
		m_clipboard.settings.m_nLimitRTF = 0;
	}
	if (!(dwClipboardPrefs & clipHTML)) {
		m_clipboard.settings.m_nLimitHTML = 0;
	}
	return true;
}
