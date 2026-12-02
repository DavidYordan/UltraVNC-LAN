#include "ClipboardShare.h"
#include <algorithm>
#include <cstring>

namespace ClipboardFiles {
namespace {

constexpr DWORD Version = 1;
constexpr DWORD MaxRecordBytes = MaxClipboardPathUnits * sizeof(wchar_t) + MaxClipboardPaths * 64 + 16;
constexpr size_t RecordNameLength = 16 + 38;

struct Key {
    HKEY value = nullptr;
    ~Key() { if (value) RegCloseKey(value); }
};

LSTATUS OpenCatalogue(Key& key, bool write)
{
    DWORD session = 0;
    wchar_t host[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD hostLength = ARRAYSIZE(host);
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session || !GetComputerNameW(host, &hostLength))
        return ERROR_NO_SUCH_LOGON_SESSION;
    Key profile;
    const LSTATUS opened = RegOpenCurrentUser(write ? KEY_CREATE_SUB_KEY : KEY_READ, &profile.value);
    if (opened != ERROR_SUCCESS)
        return opened;
    const auto path = std::wstring(L"Software\\UltraVNC-LAN\\SharedFiles\\") + host + L'\\' + std::to_wstring(session);
    if (!write)
        return RegOpenKeyExW(profile.value, path.c_str(), 0, KEY_QUERY_VALUE, &key.value);
    return RegCreateKeyExW(profile.value, path.c_str(), 0, nullptr, REG_OPTION_VOLATILE,
        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key.value, nullptr);
}

std::vector<std::wstring> RecordNames(HKEY key)
{
    std::vector<std::wstring> names;
    for (DWORD index = 0; index < 1024; ++index) {
        wchar_t name[RecordNameLength + 1]{};
        DWORD length = ARRAYSIZE(name);
        const LSTATUS status = RegEnumValueW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS)
            break;
        if (status == ERROR_SUCCESS && length == RecordNameLength && name[16] == L'{' && name[53] == L'}')
            names.emplace_back(name, length);
    }
    std::sort(names.begin(), names.end());
    return names;
}

template <class T>
void Append(std::vector<BYTE>& bytes, const T& value)
{
    const auto* first = reinterpret_cast<const BYTE*>(&value);
    bytes.insert(bytes.end(), first, first + sizeof(value));
}

template <class T>
bool Extract(const BYTE*& pos, const BYTE* end, T& value)
{
    if (static_cast<size_t>(end - pos) < sizeof(value))
        return false;
    memcpy(&value, pos, sizeof(value));
    pos += sizeof(value);
    return true;
}

std::vector<BYTE> EncodeSelection(const Candidate& selection)
{
    std::vector<BYTE> data;
    Append(data, Version);
    Append(data, static_cast<DWORD>(selection.files.size()));
    Append(data, BYTE(selection.cut));
    for (const auto& file : selection.files) {
        Append(data, static_cast<DWORD>(file.path.size()));
        const auto* path = reinterpret_cast<const BYTE*>(file.path.data());
        data.insert(data.end(), path, path + file.path.size() * sizeof(wchar_t));
        const auto& id = file.identity;
        Append(data, id.volume);
        Append(data, id.id);
        Append(data, id.created);
        Append(data, id.written);
        Append(data, id.size);
        Append(data, BYTE(id.directory));
    }
    return data;
}

bool DecodeSelection(const std::vector<BYTE>& data, Candidate& selection)
{
    if (data.size() < 9 || data.size() > MaxRecordBytes)
        return false;
    const BYTE* pos = data.data();
    const BYTE* end = pos + data.size();
    DWORD version = 0, count = 0;
    BYTE cut = 0;
    if (!Extract(pos, end, version) || version != Version || !Extract(pos, end, count) ||
        !count || count > MaxClipboardPaths || !Extract(pos, end, cut) || cut > 1)
        return false;
    selection.cut = cut != 0;
    selection.files.reserve(count);
    size_t units = 0;
    for (DWORD index = 0; index < count; ++index) {
        CandidateFile file;
        DWORD length = 0;
        BYTE directory = 0;
        if (!Extract(pos, end, length) || length < 4 || length > 32762 ||
            length > MaxClipboardPathUnits - units || length > static_cast<size_t>(end - pos) / sizeof(wchar_t))
            return false;
        units += length;
        file.path.resize(length);
        memcpy(file.path.data(), pos, length * sizeof(wchar_t));
        pos += length * sizeof(wchar_t);
        auto& id = file.identity;
        if (file.path.find(L'\0') != std::wstring::npos || !Extract(pos, end, id.volume) ||
            !Extract(pos, end, id.id) || !Extract(pos, end, id.created) || !Extract(pos, end, id.written) ||
            !Extract(pos, end, id.size) || !Extract(pos, end, directory) || directory > 1)
            return false;
        id.directory = directory != 0;
        selection.files.push_back(std::move(file));
    }
    return pos == end;
}

}

HANDLE OpenShareUserToken()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetShellWindow(), &pid);
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return nullptr;
    HANDLE token = nullptr;
    const BOOL opened = OpenProcessToken(process, TOKEN_QUERY | TOKEN_DUPLICATE, &token);
    CloseHandle(process);
    if (!opened)
        return nullptr;
    HANDLE result = nullptr;
    DuplicateTokenEx(token, TOKEN_QUERY | TOKEN_IMPERSONATE, nullptr, SecurityImpersonation, TokenImpersonation, &result);
    CloseHandle(token);
    return result;
}

HRESULT SaveSharedSelection(const ClipboardPaths& selection)
{
    try {
        Candidate captured;
        const HRESULT capture = CaptureCandidate(selection, captured);
        if (capture != S_OK)
            return capture == S_FALSE ? E_INVALIDARG : capture;
        Key key;
        const LSTATUS opened = OpenCatalogue(key, true);
        if (opened != ERROR_SUCCESS)
            return HRESULT_FROM_WIN32(opened);

        GUID identifier{};
        const HRESULT generated = CoCreateGuid(&identifier);
        if (FAILED(generated))
            return generated;
        wchar_t identity[39]{};
        if (!StringFromGUID2(identifier, identity, ARRAYSIZE(identity)))
            return E_UNEXPECTED;
        FILETIME now{};
        GetSystemTimePreciseAsFileTime(&now);
        wchar_t name[RecordNameLength + 1]{};
        swprintf_s(name, L"%08lX%08lX%ls", now.dwHighDateTime, now.dwLowDateTime, identity);
        const auto bytes = EncodeSelection(captured);
        const LSTATUS saved = RegSetValueExW(key.value, name, 0, REG_BINARY, bytes.data(), static_cast<DWORD>(bytes.size()));
        if (saved != ERROR_SUCCESS)
            return HRESULT_FROM_WIN32(saved);

        const auto names = RecordNames(key.value);
        for (size_t index = 0; index + SharedHistoryLimit < names.size(); ++index)
            RegDeleteValueW(key.value, names[index].c_str());
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT ReadSharedSelections(std::vector<std::wstring>& seen, std::vector<Candidate>& selections)
{
    selections.clear();
    try {
        Key key;
        const LSTATUS opened = OpenCatalogue(key, false);
        if (opened == ERROR_FILE_NOT_FOUND)
            return S_FALSE;
        if (opened != ERROR_SUCCESS)
            return HRESULT_FROM_WIN32(opened);

        auto names = RecordNames(key.value);
        if (names.size() > SharedHistoryLimit)
            names.erase(names.begin(), names.end() - SharedHistoryLimit);
        std::vector<std::wstring> observed;
        for (const auto& name : names) {
            if (std::find(seen.begin(), seen.end(), name) == seen.end()) {
                DWORD bytes = 0;
                if (RegGetValueW(key.value, nullptr, name.c_str(), RRF_RT_REG_BINARY, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
                    !bytes || bytes > MaxRecordBytes)
                    continue;
                std::vector<BYTE> data(bytes);
                if (RegGetValueW(key.value, nullptr, name.c_str(), RRF_RT_REG_BINARY, nullptr, data.data(), &bytes) != ERROR_SUCCESS)
                    continue;
                data.resize(bytes);
                Candidate selection;
                if (!DecodeSelection(data, selection))
                    continue;
                selections.push_back(std::move(selection));
            }
            observed.push_back(name);
        }
        seen = std::move(observed);
        return selections.empty() ? S_FALSE : S_OK;
    }
    catch (const std::bad_alloc&) {
        selections.clear();
        return E_OUTOFMEMORY;
    }
}

}
