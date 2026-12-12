// SPDX-License-Identifier: GPL-3.0-or-later
#include "WindowsSignIn.h"

#include <wtsapi32.h>
#include <cwchar>

#pragma comment(lib, "Wtsapi32.lib")

namespace WindowsSignIn {
bool IsSystemProcess(DWORD processId, DWORD sessionId, const wchar_t* systemExecutable) {
    DWORD actualSession = 0;
    if (!ProcessIdToSessionId(processId, &actualSession) || actualSession != sessionId)
        return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process)
        return false;
    HANDLE token = nullptr;
    bool ok = false;
    if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
        alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
        DWORD bytes = 0;
        ok = GetTokenInformation(token, TokenUser, user, sizeof(user), &bytes) &&
            IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, WinLocalSystemSid);
        CloseHandle(token);
    }
    if (ok && systemExecutable) {
        wchar_t actual[MAX_PATH]{}, directory[MAX_PATH]{};
        DWORD chars = ARRAYSIZE(actual);
        const UINT length = GetSystemDirectoryW(directory, ARRAYSIZE(directory));
        ok = length && length < ARRAYSIZE(directory) &&
            QueryFullProcessImageNameW(process, 0, actual, &chars) &&
            _wcsicmp(actual, (std::wstring(directory) + L"\\" + systemExecutable).c_str()) == 0;
    }
    CloseHandle(process);
    return ok;
}

bool ConsoleSignInSession(DWORD& sessionId) {
    DWORD processSession = 0;
    sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId == 0 || sessionId == MAXDWORD ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &processSession) || processSession != sessionId ||
        !IsSystemProcess(GetCurrentProcessId(), sessionId))
        return false;
    wchar_t* user = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessionId, WTSUserName, &user, &bytes))
        return false;
    const bool awaitingSignIn = user && bytes >= sizeof(*user) && !*user;
    WTSFreeMemory(user);
    return awaitingSignIn;
}

bool LogonUIAvailable(DWORD sessionId) {
    return WaitNamedPipeW(PipeName(sessionId).c_str(), 1) != FALSE;
}

bool SubmitToLogonUI(const Credentials& credentials, DWORD sessionId) {
    const auto pipeName = PipeName(sessionId);
    HANDLE pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE)
        return false;
    ULONG server = 0;
    const bool trusted = GetNamedPipeServerProcessId(pipe, &server) &&
        IsSystemProcess(server, sessionId, L"LogonUI.exe");
    OVERLAPPED op{};
    op.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD transferred = 0;
    bool sent = false;
    if (trusted && op.hEvent) {
        sent = WriteFile(pipe, &credentials, sizeof(credentials), &transferred, &op) != FALSE;
        if (!sent && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(op.hEvent, 1000) == WAIT_OBJECT_0)
                sent = GetOverlappedResult(pipe, &op, &transferred, FALSE) != FALSE;
            else {
                CancelIoEx(pipe, &op);
                GetOverlappedResult(pipe, &op, &transferred, TRUE);
            }
        }
    }
    BYTE accepted = 0;
    bool acknowledged = false;
    if (sent && transferred == sizeof(credentials)) {
        ResetEvent(op.hEvent);
        const HANDLE event = op.hEvent;
        op = {};
        op.hEvent = event;
        acknowledged = ReadFile(pipe, &accepted, sizeof(accepted), &transferred, &op) != FALSE;
        if (!acknowledged && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(op.hEvent, 1000) == WAIT_OBJECT_0)
                acknowledged = GetOverlappedResult(pipe, &op, &transferred, FALSE) != FALSE;
            else {
                CancelIoEx(pipe, &op);
                GetOverlappedResult(pipe, &op, &transferred, TRUE);
            }
        }
    }
    if (op.hEvent)
        CloseHandle(op.hEvent);
    CloseHandle(pipe);
    return acknowledged && transferred == sizeof(accepted) && accepted == 1;
}
}
