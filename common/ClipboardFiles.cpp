#include "ClipboardFiles.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <utility>

namespace ClipboardFiles {
namespace {

class Handle {
public:
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
    Handle(Handle&& other) noexcept : value_(other.value_) { other.value_ = INVALID_HANDLE_VALUE; }
    Handle& operator=(Handle&& other) noexcept
    {
        if (this != &other) {
            Close();
            value_ = other.value_;
            other.value_ = INVALID_HANDLE_VALUE;
        }
        return *this;
    }
    ~Handle() { Close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    HANDLE Get() const { return value_; }
    explicit operator bool() const { return value_ != INVALID_HANDLE_VALUE && value_ != nullptr; }

private:
    void Close() { if (*this) CloseHandle(value_); }
    HANDLE value_;
};

class ClipboardLock {
public:
    explicit ClipboardLock(HWND window) : open_(OpenClipboard(window) != FALSE) {}
    ~ClipboardLock() { if (open_) CloseClipboard(); }
    explicit operator bool() const { return open_; }
private:
    bool open_;
};

struct CaseInsensitive {
    bool operator()(const std::wstring& a, const std::wstring& b) const
    {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

HRESULT LastError()
{
    const DWORD error = GetLastError();
    return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
}

bool IsNamePart(const std::wstring& part)
{
    if (part.empty() || part.back() == L'.' || part.back() == L' ')
        return false;
    if (part.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos ||
        std::any_of(part.begin(), part.end(), [](wchar_t ch) { return ch < 32; }))
        return false;

    auto stem = part.substr(0, part.find(L'.'));
    const size_t last = stem.find_last_not_of(L' ');
    if (last != std::wstring::npos)
        stem.resize(last + 1);
    const auto reserved = [&stem](const wchar_t* name) {
        return CompareStringOrdinal(stem.c_str(), -1, name, -1, TRUE) == CSTR_EQUAL;
    };
    if (reserved(L"CON") || reserved(L"PRN") || reserved(L"AUX") || reserved(L"NUL") ||
        reserved(L"CONIN$") || reserved(L"CONOUT$"))
        return false;
    if (stem.size() == 4 && wcschr(L"123456789\u00b9\u00b2\u00b3", stem[3])) {
        stem.pop_back();
        return !reserved(L"COM") && !reserved(L"LPT");
    }
    return true;
}

bool ValidPathParts(const std::wstring& path, size_t from)
{
    while (from < path.size()) {
        const size_t end = path.find(L'\\', from);
        if (!IsNamePart(path.substr(from, end == std::wstring::npos ? end : end - from)))
            return false;
        if (end == std::wstring::npos)
            return true;
        from = end + 1;
    }
    return false;
}

bool NormalizePath(std::wstring& path, bool allowDriveRoot = false)
{
    if (path.compare(0, 4, L"\\\\?\\") == 0)
        path.erase(0, 4);
    if (path.size() < 3 || path.size() > 32762 || path[1] != L':' || path[2] != L'\\' ||
        !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) ||
        (!(allowDriveRoot && path.size() == 3) && !ValidPathParts(path, 3)))
        return false;
    const UINT driveType = GetDriveTypeW(path.substr(0, 3).c_str());
    return driveType == DRIVE_FIXED || driveType == DRIVE_REMOVABLE || driveType == DRIVE_RAMDISK;
}

HRESULT Identity(HANDLE handle, FileIdentity& identity)
{
    BY_HANDLE_FILE_INFORMATION attributes = {};
    FILE_ID_INFO file = {};
    if (!GetFileInformationByHandle(handle, &attributes))
        return LastError();
    if (attributes.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &file, sizeof(file))) {
        const DWORD error = GetLastError();
        if (error != ERROR_INVALID_FUNCTION && error != ERROR_NOT_SUPPORTED && error != ERROR_INVALID_PARAMETER)
            return HRESULT_FROM_WIN32(error);
        const ULONGLONG index = (ULONGLONG(attributes.nFileIndexHigh) << 32) | attributes.nFileIndexLow;
        if (!index)
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        file.VolumeSerialNumber = attributes.dwVolumeSerialNumber;
        memcpy(file.FileId.Identifier, &index, sizeof(index));
    }
    identity.volume = file.VolumeSerialNumber;
    identity.id = file.FileId;
    identity.created = attributes.ftCreationTime;
    identity.written = attributes.ftLastWriteTime;
    identity.size = (uint64_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
    identity.directory = (attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return S_OK;
}

bool SameIdentity(const FileIdentity& a, const FileIdentity& b)
{
    return a.volume == b.volume && std::memcmp(&a.id, &b.id, sizeof(a.id)) == 0 &&
        CompareFileTime(&a.created, &b.created) == 0 && CompareFileTime(&a.written, &b.written) == 0 &&
        a.size == b.size && a.directory == b.directory;
}

bool SameDirectory(const FileIdentity& a, const FileIdentity& b)
{
    return a.directory && b.directory && a.volume == b.volume &&
        std::memcmp(&a.id, &b.id, sizeof(a.id)) == 0 && CompareFileTime(&a.created, &b.created) == 0;
}

constexpr DWORD OpenFlags = FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS;
constexpr DWORD ShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

HRESULT LockDirectory(const std::wstring& path, Handle& directory)
{
    directory = Handle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, OpenFlags, nullptr));
    if (!directory)
        return LastError();
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(directory.Get(), FileAttributeTagInfo, &tag, sizeof(tag)))
        return LastError();
    return (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ?
        S_OK : HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

// Keep ancestors open while resolving the path. A directory opened this way is not
// shared for deletion, so its name cannot be swapped while the child is being opened.
HRESULT LockParents(const std::wstring& path, std::vector<Handle>& parents)
{
    const std::wstring extended = L"\\\\?\\" + path;
    for (size_t end = path.find(L'\\', 3); end != std::wstring::npos; end = path.find(L'\\', end + 1)) {
        Handle parent;
        const HRESULT status = LockDirectory(extended.substr(0, end + 4), parent);
        if (FAILED(status))
            return status;
        parents.push_back(std::move(parent));
    }
    return S_OK;
}

HRESULT Inspect(const std::wstring& path, FileIdentity& file)
{
    std::vector<Handle> parents;
    const HRESULT status = LockParents(path, parents);
    if (FAILED(status))
        return status;
    const std::wstring extended = L"\\\\?\\" + path;
    Handle handle(CreateFileW(extended.c_str(), FILE_READ_ATTRIBUTES, ShareAll, nullptr,
        OPEN_EXISTING, OpenFlags, nullptr));
    return handle ? Identity(handle.Get(), file) : LastError();
}

HRESULT RenameSource(HANDLE source, const std::wstring& destination)
{
    const auto bytes = DWORD(destination.size() * sizeof(wchar_t));
    const DWORD size = sizeof(FILE_RENAME_INFO) + bytes;
    std::vector<BYTE> storage(size);
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->FileNameLength = bytes;
    memcpy(rename->FileName, destination.data(), bytes);
    return SetFileInformationByHandle(source, FileRenameInfo, rename, size) ? S_OK : LastError();
}

struct StagedSource {
    std::wstring original;
    std::wstring folder;
    std::wstring item;
    Handle directory;
    bool created = false;
    bool moved = false;

    ~StagedSource()
    {
        directory = Handle();
        if (moved)
            MoveFileExW(item.c_str(), original.c_str(), MOVEFILE_WRITE_THROUGH);
        if (created)
            RemoveDirectoryW(folder.c_str());
    }
};

HRESULT RecycleSources(const std::vector<StagedSource>& staged)
{
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized))
        return initialized;
    struct ComScope { ~ComScope() { CoUninitialize(); } } apartment;
    Microsoft::WRL::ComPtr<IFileOperation> operation;
    HRESULT status = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&operation));
    if (FAILED(status))
        return status;
    status = operation->SetOperationFlags(FOFX_RECYCLEONDELETE | FOFX_NOCOPYHOOKS | FOFX_EARLYFAILURE |
        FOF_NO_CONNECTED_ELEMENTS | FOF_NOERRORUI | FOF_SILENT | FOF_NOCONFIRMATION);
    if (FAILED(status))
        return status;
    for (const auto& entry : staged) {
        Microsoft::WRL::ComPtr<IShellItem> item;
        // The Shell receives the normal DOS path. Staging and rollback use long paths.
        status = SHCreateItemFromParsingName(entry.item.c_str() + 4, nullptr, IID_PPV_ARGS(&item));
        if (SUCCEEDED(status))
            status = operation->DeleteItem(item.Get(), nullptr);
        if (FAILED(status))
            return status;
    }
    status = operation->PerformOperations();
    if (FAILED(status))
        return status;
    BOOL aborted = FALSE;
    status = operation->GetAnyOperationsAborted(&aborted);
    return SUCCEEDED(status) && aborted ? HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED) : status;
}

class LocalSource final : public Source {
public:
    explicit LocalSource(bool move) : move_(move) {}
    const std::vector<Descriptor>& Files() const override { return files_; }

    HRESULT Add(const CandidateFile& candidate)
    {
        std::wstring path = candidate.path;
        if (!NormalizePath(path))
            return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        std::vector<Handle> parents;
        const HRESULT status = LockParents(path, parents);
        if (FAILED(status))
            return status;
        const HRESULT added = AddPath(L"\\\\?\\" + path, path.substr(path.find_last_of(L'\\') + 1), &candidate.identity);
        if (SUCCEEDED(added) && move_)
            roots_.push_back({std::move(path), candidate.identity});
        return added;
    }

    HRESULT ReadAt(size_t index, uint64_t offset, void* buffer, DWORD size, DWORD& count) override
    {
        count = 0;
        if (index >= files_.size() || files_[index].directory || size > MaxReadBytes)
            return E_INVALIDARG;
        if (size && !buffer)
            return E_POINTER;
        const uint64_t length = files_[index].size;
        const DWORD requested = offset >= length ? 0 : static_cast<DWORD>((std::min)(length - offset, uint64_t(size)));
        Handle event(requested ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr);
        if (requested && !event)
            return LastError();
        HANDLE file;
        OVERLAPPED operation = {};
        operation.Offset = static_cast<DWORD>(offset);
        operation.OffsetHigh = static_cast<DWORD>(offset >> 32);
        operation.hEvent = event.Get();
        {
            std::lock_guard<std::mutex> lock(submission_);
            if (cancelled_)
                return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
            if (requested == 0)
                return S_OK;
            file = handles_[index].Get();
            if (!ReadFile(file, buffer, requested, nullptr, &operation) &&
                GetLastError() != ERROR_IO_PENDING)
                return LastError();
            ++activeReads_;
        }
        const HRESULT status = GetOverlappedResult(file, &operation, &count, TRUE) ? S_OK : LastError();
        std::lock_guard<std::mutex> lock(submission_);
        --activeReads_;
        return FAILED(status) ? status : count == requested ? S_OK : STG_E_READFAULT;
    }

    void Cancel() override
    {
        std::lock_guard<std::mutex> lock(submission_);
        cancelled_ = true;
        for (const auto& handle : handles_) {
            if (handle)
                CancelIoEx(handle.Get(), nullptr);
        }
    }

    HRESULT FinishMove() override
    {
        std::lock_guard<std::mutex> lock(submission_);
        if (!move_ || cancelled_)
            return E_ACCESSDENIED;
        if (activeReads_)
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        cancelled_ = true;
        handles_.clear();
        try {
            LocalSource verified(false);
            for (const auto& root : roots_) {
                const HRESULT status = verified.Add(root);
                if (FAILED(status))
                    return status;
            }
            if (!Matches(verified))
                return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
            verified.handles_.clear();

            // Move each confirmed root by its checked handle, on its own volume.
            // On failure, the staged roots can be restored without replacing a path.
            std::vector<Handle> parents;
            std::vector<StagedSource> staged(roots_.size());
            LocalSource moved(false);
            for (size_t index = 0; index < roots_.size(); ++index) {
                const auto& root = roots_[index];
                auto& item = staged[index];
                HRESULT status = LockParents(root.path, parents);
                if (FAILED(status))
                    return status;
                item.original = L"\\\\?\\" + root.path;
                Handle source(CreateFileW(item.original.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, OpenFlags, nullptr));
                if (!source)
                    return LastError();
                FileIdentity actual;
                status = Identity(source.Get(), actual);
                if (FAILED(status) || !SameIdentity(root.identity, actual))
                    return FAILED(status) ? status : HRESULT_FROM_WIN32(ERROR_FILE_INVALID);

                GUID identifier{};
                wchar_t guid[40]{};
                status = CoCreateGuid(&identifier);
                if (FAILED(status) || !StringFromGUID2(identifier, guid, ARRAYSIZE(guid)))
                    return FAILED(status) ? status : E_UNEXPECTED;
                const size_t parent = item.original.find_last_of(L'\\');
                item.folder = item.original.substr(0, parent + 1) + L".ultravnc-lan-move-" + guid;
                item.item = item.folder + item.original.substr(parent);
                if (!CreateDirectoryW(item.folder.c_str(), nullptr))
                    return LastError();
                item.created = true;
                status = LockDirectory(item.folder, item.directory);
                if (FAILED(status))
                    return status;
                status = RenameSource(source.Get(), item.item);
                if (FAILED(status))
                    return status;
                item.moved = true;
                source = Handle();
                status = moved.Add({item.item.substr(4), root.identity});
                if (FAILED(status))
                    return status;
            }
            if (!Matches(moved))
                return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
            moved.handles_.clear();
            for (auto& item : staged)
                item.directory = Handle();
            const HRESULT result = RecycleSources(staged);
            if (result != S_OK)
                return result;
            for (auto& item : staged) {
                if (GetFileAttributesW(item.item.c_str()) != INVALID_FILE_ATTRIBUTES)
                    return E_FAIL;
                const DWORD error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                    return HRESULT_FROM_WIN32(error);
                item.moved = false;
            }
            return S_OK;
        }
        catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

private:
    bool Matches(const LocalSource& current) const
    {
        if (identities_.size() != current.identities_.size())
            return false;
        for (const auto& entry : identities_) {
            const auto found = current.identities_.find(entry.first);
            if (found == current.identities_.end() || !SameIdentity(entry.second, found->second))
                return false;
        }
        return true;
    }

    HRESULT AddPath(const std::wstring& path, const std::wstring& name, const FileIdentity* expected)
    {
        if (files_.size() >= MaxFileDescriptors)
            return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
        if (!IsDescriptorName(name))
            return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        // Inspect first so a non-directory can be opened for data only after checking its type.
        Handle lookup(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, ShareAll, nullptr,
            OPEN_EXISTING, OpenFlags, nullptr));
        if (!lookup)
            return LastError();
        FileIdentity observed;
        HRESULT status = Identity(lookup.Get(), observed);
        if (FAILED(status))
            return status;
        if (expected && !SameIdentity(*expected, observed))
            return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);

        const DWORD access = observed.directory ? FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES : GENERIC_READ;
        const DWORD sharing = observed.directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ | FILE_SHARE_DELETE;
        const DWORD flags = observed.directory ? OpenFlags : OpenFlags | FILE_FLAG_OVERLAPPED;
        Handle handle(CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING, flags, nullptr));
        if (!handle)
            return LastError();
        FileIdentity actual;
        status = Identity(handle.Get(), actual);
        if (FAILED(status))
            return status;
        if (!SameIdentity(observed, actual))
            return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
        if (!identities_.emplace(name, actual).second)
            return HRESULT_FROM_WIN32(ERROR_DUP_NAME);
        files_.push_back({name, actual.size, actual.written, actual.directory});
        if (!actual.directory) {
            handles_.push_back(std::move(handle));
            return S_OK;
        }
        handles_.emplace_back();
        return AddChildren(path, name);
    }

    HRESULT AddChildren(const std::wstring& path, const std::wstring& name)
    {
        WIN32_FIND_DATAW item = {};
        const HANDLE search = FindFirstFileW((path + L"\\*").c_str(), &item);
        if (search == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_FILE_NOT_FOUND ? S_OK : LastError();
        struct SearchCloser {
            HANDLE search;
            ~SearchCloser() { FindClose(search); }
        } closer{search};
        do {
            if (wcscmp(item.cFileName, L".") == 0 || wcscmp(item.cFileName, L"..") == 0)
                continue;
            if (item.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
            const HRESULT status = AddPath(path + L"\\" + item.cFileName, name + L"\\" + item.cFileName, nullptr);
            if (FAILED(status))
                return status;
        } while (FindNextFileW(search, &item));
        return GetLastError() == ERROR_NO_MORE_FILES ? S_OK : LastError();
    }

    std::vector<Descriptor> files_;
    std::vector<Handle> handles_;
    std::map<std::wstring, FileIdentity, CaseInsensitive> identities_;
    std::vector<CandidateFile> roots_;
    std::mutex submission_;
    size_t activeReads_ = 0;
    const bool move_;
    bool cancelled_ = false;
};

class FileStream final : public IStream {
public:
    FileStream(std::shared_ptr<Source> source, size_t index, uint64_t position = 0)
        : source_(std::move(source)), index_(index), position_(position) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
    {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        if (iid != IID_IUnknown && iid != IID_IStream && iid != IID_ISequentialStream)
            return E_NOINTERFACE;
        *result = static_cast<IStream*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = --references_;
        if (!remaining)
            delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE Read(void* buffer, ULONG requested, ULONG* read) override
    {
        if (read)
            *read = 0;
        if (requested && !buffer)
            return STG_E_INVALIDPOINTER;
        std::lock_guard<std::mutex> lock(cursor_);
        ULONG total = 0;
        auto bytes = static_cast<BYTE*>(buffer);
        while (total < requested) {
            const DWORD chunk = (std::min)(requested - total, MaxReadBytes);
            DWORD count = 0;
            const HRESULT status = source_->ReadAt(index_, position_, bytes + total, chunk, count);
            if (FAILED(status))
                return status;
            if (count > chunk || count > (std::numeric_limits<uint64_t>::max)() - position_)
                return STG_E_READFAULT;
            position_ += count;
            total += count;
            if (read)
                *read = total;
            if (!count)
                break;
        }
        return total == requested ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER movement, DWORD origin, ULARGE_INTEGER* newPosition) override
    {
        std::lock_guard<std::mutex> lock(cursor_);
        uint64_t base = 0;
        switch (origin) {
        case STREAM_SEEK_SET: break;
        case STREAM_SEEK_CUR: base = position_; break;
        case STREAM_SEEK_END: base = source_->Files()[index_].size; break;
        default: return STG_E_INVALIDFUNCTION;
        }
        if (movement.QuadPart >= 0) {
            const auto forward = static_cast<uint64_t>(movement.QuadPart);
            if (forward > (std::numeric_limits<uint64_t>::max)() - base)
                return STG_E_INVALIDFUNCTION;
            position_ = base + forward;
        }
        else {
            const auto backward = static_cast<uint64_t>(-(movement.QuadPart + 1)) + 1;
            if (backward > base)
                return STG_E_INVALIDFUNCTION;
            position_ = base - backward;
        }
        if (newPosition)
            newPosition->QuadPart = position_;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD flags) override
    {
        if (!stat)
            return STG_E_INVALIDPOINTER;
        *stat = {};
        if (flags != STATFLAG_DEFAULT && flags != STATFLAG_NONAME)
            return STG_E_INVALIDFLAG;
        const auto& file = source_->Files()[index_];
        if (flags != STATFLAG_NONAME) {
            const size_t bytes = (file.name.size() + 1) * sizeof(wchar_t);
            stat->pwcsName = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
            if (!stat->pwcsName)
                return E_OUTOFMEMORY;
            memcpy(stat->pwcsName, file.name.c_str(), bytes);
        }
        stat->type = STGTY_STREAM;
        stat->grfMode = STGM_READ;
        stat->cbSize.QuadPart = file.size;
        stat->mtime = file.written;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IStream** stream) override
    {
        if (!stream)
            return E_POINTER;
        std::lock_guard<std::mutex> lock(cursor_);
        *stream = new (std::nothrow) FileStream(source_, index_, position_);
        return *stream ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE CopyTo(IStream* destination, ULARGE_INTEGER length, ULARGE_INTEGER* read,
        ULARGE_INTEGER* written) override
    {
        if (read)
            read->QuadPart = 0;
        if (written)
            written->QuadPart = 0;
        if (!destination)
            return STG_E_INVALIDPOINTER;
        BYTE buffer[64 * 1024];
        while (length.QuadPart) {
            const ULONG request = static_cast<ULONG>((std::min)(length.QuadPart, ULONGLONG(sizeof(buffer))));
            ULONG received = 0;
            const HRESULT result = Read(buffer, request, &received);
            if (read)
                read->QuadPart += received;
            if (FAILED(result))
                return result;
            if (received) {
                ULONG sent = 0;
                const HRESULT status = destination->Write(buffer, received, &sent);
                if (written)
                    written->QuadPart += sent;
                if (FAILED(status))
                    return status;
                if (sent != received)
                    return STG_E_WRITEFAULT;
            }
            length.QuadPart -= received;
            if (received < request)
                return S_FALSE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG* written) override
    {
        if (written)
            *written = 0;
        return STG_E_ACCESSDENIED;
    }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Revert() override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }

private:
    std::atomic<ULONG> references_{1};
    std::shared_ptr<Source> source_;
    size_t index_;
    std::mutex cursor_;
    uint64_t position_;
};

HRESULT CheckManifest(const std::vector<Descriptor>& files);

class FileDataObject final : public IDataObject, public IDataObjectAsyncCapability {
public:
    FileDataObject(std::shared_ptr<Source> source, CLIPFORMAT descriptors, CLIPFORMAT contents,
        CLIPFORMAT dropEffect, std::shared_ptr<PasteOperation> operation, OpenClipboardSource open)
        : source_(std::move(source)), operation_(std::move(operation)), open_(std::move(open)),
          descriptors_(descriptors), contents_(contents), dropEffect_(dropEffect) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
    {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDataObject)
            *result = static_cast<IDataObject*>(this);
        else if (iid == __uuidof(IDataObjectAsyncCapability))
            *result = static_cast<IDataObjectAsyncCapability*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = --references_;
        if (!remaining)
            delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override
    {
        if (!medium)
            return E_POINTER;
        *medium = {};
        const HRESULT status = ValidateFormat(format, false);
        if (FAILED(status))
            return status;
        std::shared_ptr<Source> source;
        if (format->cfFormat != dropEffect_) {
            const HRESULT opened = GetSource(source);
            if (FAILED(opened))
                return opened;
        }
        if (format->cfFormat == contents_) {
            const auto index = static_cast<size_t>(format->lindex);
            if (index >= source->Files().size() || source->Files()[index].directory)
                return DV_E_LINDEX;
            medium->pstm = new (std::nothrow) FileStream(source, index);
            if (!medium->pstm)
                return E_OUTOFMEMORY;
            medium->tymed = TYMED_ISTREAM;
            return S_OK;
        }
        const bool descriptors = format->cfFormat == descriptors_;
        const size_t bytes = descriptors ? FIELD_OFFSET(FILEGROUPDESCRIPTORW, fgd) +
            source->Files().size() * sizeof(FILEDESCRIPTORW) : sizeof(DWORD);
        HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!global)
            return E_OUTOFMEMORY;
        void* data = GlobalLock(global);
        if (!data) {
            GlobalFree(global);
            return STG_E_MEDIUMFULL;
        }
        if (descriptors) {
            const auto& files = source->Files();
            auto group = static_cast<FILEGROUPDESCRIPTORW*>(data);
            group->cItems = static_cast<UINT>(files.size());
            auto entry = reinterpret_cast<FILEDESCRIPTORW*>(static_cast<BYTE*>(data) + FIELD_OFFSET(FILEGROUPDESCRIPTORW, fgd));
            for (const auto& file : files) {
                entry->dwFlags = static_cast<DWORD>(FD_ATTRIBUTES | FD_WRITESTIME | FD_PROGRESSUI | FD_UNICODE);
                entry->dwFileAttributes = file.directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                entry->ftLastWriteTime = file.written;
                if (!file.directory) {
                    entry->dwFlags |= FD_FILESIZE;
                    entry->nFileSizeHigh = static_cast<DWORD>(file.size >> 32);
                    entry->nFileSizeLow = static_cast<DWORD>(file.size);
                }
                memcpy(entry->cFileName, file.name.c_str(), (file.name.size() + 1) * sizeof(wchar_t));
                ++entry;
            }
        }
        else {
            *static_cast<DWORD*>(data) = DROPEFFECT_COPY;
        }
        GlobalUnlock(global);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = global;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override { return ValidateFormat(format, true); }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** result) override
    {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        if (direction != DATADIR_GET)
            return E_NOTIMPL;
        const FORMATETC formats[] = {
            {descriptors_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
            {contents_, nullptr, DVASPECT_CONTENT, -1, TYMED_ISTREAM},
            {dropEffect_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
        };
        return SHCreateStdEnumFmtEtc(ARRAYSIZE(formats), formats, result);
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* output) override
    {
        if (!output)
            return E_POINTER;
        output->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA** result) override
    {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        return OLE_E_ADVISENOTSUPPORTED;
    }

    HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL enabled) override
    {
        async_ = enabled != FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL* enabled) override
    {
        if (!enabled)
            return E_POINTER;
        *enabled = async_ ? TRUE : FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx*) override
    {
        ++operations_;
        if (operation_)
            operation_->started.store(true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE InOperation(BOOL* active) override
    {
        if (!active)
            return E_POINTER;
        *active = operations_ ? TRUE : FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EndOperation(HRESULT result, IBindCtx*, DWORD) override
    {
        auto count = operations_.load();
        while (count != 0 && !operations_.compare_exchange_weak(count, count - 1)) {}
        if (count == 1) {
            if (operation_) {
                operation_->result.store(result);
                operation_->finished.store(true);
            }
            if (open_) {
                std::lock_guard<std::mutex> lock(sourceMutex_);
                source_.reset();
            }
        }
        return count ? S_OK : E_UNEXPECTED;
    }

private:
    HRESULT GetSource(std::shared_ptr<Source>& source)
    {
        std::lock_guard<std::mutex> lock(sourceMutex_);
        if (!source_) {
            try {
                std::shared_ptr<Source> opened;
                const HRESULT result = open_(opened);
                if (FAILED(result))
                    return result;
                if (!opened || opened->Files().empty() || opened->Files().size() > MaxFileDescriptors)
                    return E_INVALIDARG;
                const HRESULT checked = CheckManifest(opened->Files());
                if (FAILED(checked))
                    return checked;
                source_ = std::move(opened);
            }
            catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
        }
        source = source_;
        return S_OK;
    }

    HRESULT ValidateFormat(const FORMATETC* format, bool query) const
    {
        if (!format)
            return E_POINTER;
        if (format->dwAspect != DVASPECT_CONTENT)
            return DV_E_DVASPECT;
        if (format->ptd)
            return DV_E_DVTARGETDEVICE;
        if (format->cfFormat == contents_) {
            if (!(format->tymed & TYMED_ISTREAM))
                return DV_E_TYMED;
            if (query && format->lindex == -1)
                return S_OK;
            if (format->lindex < 0)
                return DV_E_LINDEX;
            if (open_)
                return S_OK;
            const auto index = static_cast<size_t>(format->lindex);
            return index < source_->Files().size() && !source_->Files()[index].directory ? S_OK : DV_E_LINDEX;
        }
        if (format->cfFormat != descriptors_ && format->cfFormat != dropEffect_)
            return DV_E_FORMATETC;
        if (!(format->tymed & TYMED_HGLOBAL))
            return DV_E_TYMED;
        return format->lindex == -1 ? S_OK : DV_E_LINDEX;
    }

    std::atomic<ULONG> references_{1};
    std::atomic<bool> async_{true};
    std::atomic<unsigned> operations_{0};
    std::shared_ptr<Source> source_;
    std::shared_ptr<PasteOperation> operation_;
    OpenClipboardSource open_;
    std::mutex sourceMutex_;
    CLIPFORMAT descriptors_;
    CLIPFORMAT contents_;
    CLIPFORMAT dropEffect_;
};

}

bool IsDescriptorName(const std::wstring& name)
{
    return name.size() < MAX_PATH && ValidPathParts(name, 0);
}

HRESULT ReadClipboardPaths(HWND window, ClipboardPaths& selection)
{
    selection = {};
    try {
        ClipboardPaths result;
        {
            const ClipboardLock clipboard(window);
            if (!clipboard)
                return LastError();
            if (!IsClipboardFormatAvailable(CF_HDROP))
                return S_FALSE;
            const HDROP files = static_cast<HDROP>(GetClipboardData(CF_HDROP));
            if (!files)
                return LastError();
            const UINT count = DragQueryFileW(files, 0xFFFFFFFF, nullptr, 0);
            if (!count)
                return S_FALSE;
            if (count > MaxClipboardPaths)
                return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
            result.paths.reserve(count);
            size_t units = 0;
            for (UINT index = 0; index < count; ++index) {
                const UINT length = DragQueryFileW(files, index, nullptr, 0);
                if (!length || length > 32766)
                    return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
                units += length;
                if (units > MaxClipboardPathUnits)
                    return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
                std::wstring path(length + 1, L'\0');
                if (DragQueryFileW(files, index, &path[0], length + 1) != length)
                    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
                path.resize(length);
                result.paths.push_back(std::move(path));
            }
            const UINT format = RegisterClipboardFormatW(L"Preferred DropEffect");
            HGLOBAL effect = format ? GetClipboardData(format) : nullptr;
            if (effect && GlobalSize(effect) >= sizeof(DWORD)) {
                const auto value = static_cast<const DWORD*>(GlobalLock(effect));
                if (value) {
                    result.cut = (*value & DROPEFFECT_MOVE) != 0;
                    GlobalUnlock(effect);
                }
            }
            result.sequence = GetClipboardSequenceNumber();
        }
        selection = std::move(result);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT ReadClipboardText(std::wstring& text, DWORD& sequence)
{
    text.clear();
    sequence = 0;
    const ClipboardLock clipboard(nullptr);
    if (!clipboard)
        return LastError();
    if (IsClipboardFormatAvailable(CF_HDROP) || !IsClipboardFormatAvailable(CF_UNICODETEXT))
        return S_FALSE;
    const HGLOBAL handle = GetClipboardData(CF_UNICODETEXT);
    if (!handle)
        return LastError();
    const size_t units = (std::min<size_t>)(GlobalSize(handle) / sizeof(wchar_t), MaxNativeTextUnits + 1);
    const auto data = static_cast<const wchar_t*>(GlobalLock(handle));
    if (!data)
        return LastError();
    struct Unlock { HGLOBAL handle; ~Unlock() { GlobalUnlock(handle); } } unlock{handle};
    const auto end = std::find(data, data + units, L'\0');
    if (end == data || end == data + units)
        return S_FALSE;
    try {
        text.assign(data, end);
        sequence = GetClipboardSequenceNumber();
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT CaptureCandidate(const ClipboardPaths& selection, Candidate& candidate)
{
    candidate = {};
    if (selection.paths.empty())
        return S_FALSE;
    if (selection.paths.size() > MaxClipboardPaths)
        return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
    try {
        Candidate result;
        result.cut = selection.cut;
        result.sequence = selection.sequence;
        result.files.reserve(selection.paths.size());
        size_t units = 0;
        for (const auto& selected : selection.paths) {
            if (selected.size() > MaxClipboardPathUnits - units)
                return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
            units += selected.size();
            auto path = selected;
            if (!NormalizePath(path))
                return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
            FileIdentity file;
            const HRESULT status = Inspect(path, file);
            if (FAILED(status))
                return status;
            result.files.push_back({std::move(path), file});
        }
        candidate = std::move(result);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT OpenSource(const Candidate& candidate, std::shared_ptr<Source>& source, bool move)
{
    source.reset();
    if (candidate.files.empty() || candidate.files.size() > MaxClipboardPaths)
        return E_INVALIDARG;
    if (move && !candidate.cut)
        return E_ACCESSDENIED;
    try {
        const auto local = std::make_shared<LocalSource>(move);
        for (const auto& entry : candidate.files) {
            const HRESULT status = local->Add(entry);
            if (FAILED(status))
                return status;
        }
        source = local;
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

namespace {

HRESULT CheckManifest(const std::vector<Descriptor>& files)
{
    if (files.empty() || files.size() > MaxFileDescriptors)
        return E_INVALIDARG;
    std::map<std::wstring, bool, CaseInsensitive> names;
    for (const auto& file : files) {
        if (!IsDescriptorName(file.name) || (!file.directory && file.size > INT64_MAX) ||
            !names.emplace(file.name, file.directory).second)
            return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        const auto separator = file.name.find_last_of(L'\\');
        if (separator != std::wstring::npos) {
            const auto parent = names.find(file.name.substr(0, separator));
            if (parent == names.end() || !parent->second)
                return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        }
    }
    return S_OK;
}

struct PendingCopy {
    struct Item {
        std::wstring path;
        std::wstring finalPath;
        Handle directory;
        bool isDirectory = false;
        bool created = false;
    };
    std::wstring stagingPath;
    Handle stagingDirectory;
    bool stagingCreated = false;
    std::vector<Item> items;

    ~PendingCopy()
    {
        for (auto item = items.rbegin(); item != items.rend(); ++item) {
            if (!item->created)
                continue;
            if (item->isDirectory) {
                item->directory = Handle();
                RemoveDirectoryW(item->path.c_str());
            }
            else
                DeleteFileW(item->path.c_str());
        }
        stagingDirectory = Handle();
        if (stagingCreated)
            RemoveDirectoryW(stagingPath.c_str());
    }
};

HRESULT WriteCopy(const std::wstring& name, Source& source, size_t index, std::vector<BYTE>& buffer,
    const std::function<bool()>& cancelled, bool& created)
{
    const Descriptor& entry = source.Files()[index];
    Handle output(CreateFileW(name.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!output)
        return LastError();
    created = true;
    for (uint64_t offset = 0; offset < entry.size;) {
        if (cancelled())
            return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
        const DWORD requested = static_cast<DWORD>((std::min)(entry.size - offset, uint64_t(buffer.size())));
        DWORD count = 0;
        const HRESULT status = source.ReadAt(index, offset, buffer.data(), requested, count);
        if (FAILED(status))
            return status;
        if (!count || count > requested)
            return STG_E_READFAULT;
        DWORD written = 0;
        if (!WriteFile(output.Get(), buffer.data(), count, &written, nullptr))
            return LastError();
        if (written != count)
            return STG_E_WRITEFAULT;
        offset += written;
    }
    if ((entry.written.dwLowDateTime || entry.written.dwHighDateTime) &&
        !SetFileTime(output.Get(), nullptr, nullptr, &entry.written))
        return LastError();
    return FlushFileBuffers(output.Get()) ? S_OK : LastError();
}

}

HRESULT CaptureSharedDestination(std::wstring path, SharedDestination& destination)
{
    try {
        if (!NormalizePath(path, true))
            return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        FileIdentity identity;
        const HRESULT status = Inspect(path, identity);
        if (FAILED(status))
            return status;
        if (!identity.directory)
            return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
        destination = {std::move(path), identity};
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

static HRESULT CopyToDirectory(const std::wstring& destination, const FileIdentity* expected, Source& source,
    const std::function<bool()>& cancelled)
{
    try {
        auto target = destination;
        if (!NormalizePath(target, true))
            return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        const auto& files = source.Files();
        HRESULT status = CheckManifest(files);
        if (FAILED(status))
            return status;

        std::vector<Handle> parents;
        status = LockParents(target, parents);
        if (FAILED(status))
            return status;
        Handle directory;
        std::wstring base = L"\\\\?\\" + target;
        status = LockDirectory(base, directory);
        if (FAILED(status))
            return status;
        if (expected) {
            FileIdentity actual;
            status = Identity(directory.Get(), actual);
            if (FAILED(status))
                return status;
            if (!SameDirectory(*expected, actual))
                return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        if (base.back() != L'\\')
            base += L'\\';

        GUID identifier{};
        wchar_t guid[40]{};
        status = CoCreateGuid(&identifier);
        if (FAILED(status))
            return status;
        if (!StringFromGUID2(identifier, guid, ARRAYSIZE(guid)))
            return E_UNEXPECTED;
        PendingCopy pending;
        pending.stagingPath = base + L".ultravnc-lan-" + guid + L".tmp";
        pending.items.reserve(files.size());
        for (const auto& entry : files) {
            PendingCopy::Item item;
            item.path = pending.stagingPath + L'\\' + entry.name;
            item.isDirectory = entry.directory;
            if (entry.name.find(L'\\') == std::wstring::npos) {
                item.finalPath = base + entry.name;
                if (GetFileAttributesW(item.finalPath.c_str()) != INVALID_FILE_ATTRIBUTES)
                    return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
                if (GetLastError() != ERROR_FILE_NOT_FOUND)
                    return LastError();
            }
            pending.items.push_back(std::move(item));
        }

        if (!CreateDirectoryW(pending.stagingPath.c_str(), nullptr))
            return LastError();
        pending.stagingCreated = true;
        status = LockDirectory(pending.stagingPath, pending.stagingDirectory);
        if (FAILED(status))
            return status;

        std::vector<BYTE> buffer(MaxReadBytes);
        for (size_t index = 0; index < files.size(); ++index) {
            if (cancelled())
                return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
            auto& item = pending.items[index];
            if (files[index].directory) {
                if (!CreateDirectoryW(item.path.c_str(), nullptr))
                    return LastError();
                item.created = true;
                status = LockDirectory(item.path, item.directory);
            }
            else
                status = WriteCopy(item.path, source, index, buffer, cancelled, item.created);
            if (FAILED(status))
                return status;
        }
        if (cancelled())
            return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);

        // All content was written before publication. Each top-level item is
        // renamed on the same volume, with no replacement of existing items.
        for (auto& item : pending.items)
            item.directory = Handle();
        for (const auto& item : pending.items) {
            if (!item.finalPath.empty() && !MoveFileExW(item.path.c_str(), item.finalPath.c_str(), MOVEFILE_WRITE_THROUGH))
                return LastError();
        }
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT CopyToDirectory(const std::wstring& destination, Source& source, const std::function<bool()>& cancelled)
{
    return CopyToDirectory(destination, nullptr, source, cancelled);
}

HRESULT CopyToDirectory(const SharedDestination& destination, Source& source, const std::function<bool()>& cancelled)
{
    return CopyToDirectory(destination.path, &destination.identity, source, cancelled);
}

static HRESULT CreateFileDataObject(std::shared_ptr<Source> source, IDataObject** object,
    std::shared_ptr<PasteOperation> operation, OpenClipboardSource open)
{
    if (!object)
        return E_POINTER;
    *object = nullptr;
    if (!open && (!source || source->Files().empty() || source->Files().size() > MaxFileDescriptors))
        return E_INVALIDARG;
    try {
        if (source) {
            const HRESULT status = CheckManifest(source->Files());
            if (FAILED(status))
                return status;
        }
        const auto descriptors = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"FileGroupDescriptorW"));
        const auto contents = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"FileContents"));
        const auto effect = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"Preferred DropEffect"));
        if (!descriptors || !contents || !effect)
            return LastError();
        *object = new FileDataObject(std::move(source), descriptors, contents, effect, std::move(operation), std::move(open));
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT CreateDataObject(std::shared_ptr<Source> source, IDataObject** object,
    std::shared_ptr<PasteOperation> operation)
{
    return CreateFileDataObject(std::move(source), object, std::move(operation), {});
}

HRESULT CreateLazyDataObject(OpenClipboardSource open, IDataObject** object)
{
    return CreateFileDataObject({}, object, {}, std::move(open));
}

}
