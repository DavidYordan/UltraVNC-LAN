#pragma once

#include <windows.h>
#include <objidl.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ClipboardFiles {

constexpr size_t MaxClipboardPaths = 1024;
constexpr size_t MaxClipboardPathUnits = 256 * 1024;
constexpr size_t MaxFileDescriptors = 4096;
constexpr size_t SharedHistoryLimit = 10;
constexpr size_t MaxNativeTextUnits = 128 * 1024;
constexpr size_t MaxNativeClipboardBytes = 48 * 1024 * 1024;
constexpr DWORD MaxReadBytes = 1024 * 1024;

struct ClipboardPaths {
    std::vector<std::wstring> paths;
    bool cut = false;
    DWORD sequence = 0;
};

enum class NativeFormat : uint8_t { Unicode = 1, Html, RichText, Dib, DibV5, Png };
constexpr size_t NativeFormatCount = static_cast<size_t>(NativeFormat::Png);
constexpr uint32_t NativeFormatBit(NativeFormat format)
{
    return 1u << (static_cast<unsigned>(format) - 1);
}
constexpr uint32_t NativeFormatMask = (1u << NativeFormatCount) - 1;

struct NativeClipboardEntry {
    NativeFormat format;
    std::vector<BYTE> bytes;
};
using NativeClipboardData = std::vector<NativeClipboardEntry>;

struct FileIdentity {
    ULONGLONG volume = 0;
    FILE_ID_128 id = {};
    FILETIME created = {};
    FILETIME written = {};
    uint64_t size = 0;
    bool directory = false;
};

struct CandidateFile {
    std::wstring path;
    FileIdentity identity;
};

struct Candidate {
    std::vector<CandidateFile> files;
    bool cut = false;
    DWORD sequence = 0;
    std::wstring sharedRecord;
};

struct SharedDestination {
    std::wstring path;
    FileIdentity identity;
};

struct Descriptor {
    std::wstring name;
    uint64_t size = 0;
    FILETIME written = {};
    bool directory = false;
};

class Source {
public:
    virtual ~Source() = default;

    virtual const std::vector<Descriptor>& Files() const = 0;
    // A read returns at most MaxReadBytes and never advances a shared cursor.
    virtual HRESULT ReadAt(size_t index, uint64_t offset, void* buffer, DWORD size, DWORD& count) = 0;
    virtual void Cancel() = 0;
    virtual HRESULT FinishMove() { return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED); }
};

struct PasteOperation {
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::atomic<HRESULT> result{E_PENDING};
};

// Copy the paths out of CF_HDROP before starting any filesystem work.
// S_FALSE means there is no file selection on the clipboard.
HRESULT ReadClipboardPaths(HWND window, ClipboardPaths& selection);
HRESULT ReadClipboardText(std::wstring& text, DWORD& sequence);
HRESULT CaptureCandidate(const ClipboardPaths& selection, Candidate& candidate);
HRESULT OpenSource(const Candidate& candidate, std::shared_ptr<Source>& source, bool move = false);
HRESULT CaptureSharedDestination(std::wstring path, SharedDestination& destination);
HRESULT CopyToDirectory(const std::wstring& destination, Source& source, const std::function<bool()>& cancelled);
HRESULT CopyToDirectory(const SharedDestination& destination, Source& source, const std::function<bool()>& cancelled);

// Accepts both a local source and a source supplied by a negotiated transfer.
HRESULT CreateDataObject(std::shared_ptr<Source> source, IDataObject** object,
    std::shared_ptr<PasteOperation> operation = {});
using OpenClipboardSource = std::function<HRESULT(std::shared_ptr<Source>&)>;
HRESULT CreateLazyDataObject(OpenClipboardSource open, IDataObject** object);

// FILEDESCRIPTORW has a fixed-size name field. These names are relative to the paste target.
bool IsDescriptorName(const std::wstring& name);

}
