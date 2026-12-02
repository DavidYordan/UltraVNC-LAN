// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>
#include <cwchar>
#include <string>

inline HMODULE LoadSimplifiedChineseResources(const wchar_t* filename)
{
    wchar_t executable[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, executable, _countof(executable));
    if (!length || length >= _countof(executable))
        return nullptr;

    const wchar_t* slash = std::wcsrchr(executable, L'\\');
    if (!slash)
        return nullptr;

    const std::wstring directory(executable, static_cast<size_t>(slash - executable + 1));
    const DWORD flags = LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE;
    HMODULE resources = LoadLibraryExW((directory + L"languages\\" + filename).c_str(), nullptr, flags);
    if (resources)
        return resources;

    return LoadLibraryExW((directory + filename).c_str(), nullptr, flags);
}

inline void InitializeLanguageCombo(HWND combo, const wchar_t* filename, bool preferChinese)
{
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    const LRESULT english = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"English"));
    if (english >= 0)
        SendMessageW(combo, CB_SETCURSEL, english, 0);

    HMODULE resources = LoadSimplifiedChineseResources(filename);
    if (!resources)
        return;
    FreeLibrary(resources);

    const LRESULT chinese = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u7b80\u4f53\u4e2d\u6587"));
    if (chinese >= 0) {
        SendMessageW(combo, CB_SETITEMDATA, chinese, TRUE);
        if (preferChinese)
            SendMessageW(combo, CB_SETCURSEL, chinese, 0);
    }
}
