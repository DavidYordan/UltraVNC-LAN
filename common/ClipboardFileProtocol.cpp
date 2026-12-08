#include "ClipboardFileProtocol.h"

#include <algorithm>
#include <utility>
#ifdef _VCPKG
#include <zlib.h>
#else
#include "../zlib/zlib.h"
#endif

namespace ClipboardFiles {
namespace Wire {
namespace {

class Writer {
public:
    explicit Writer(std::vector<BYTE>& bytes) : bytes_(bytes) {}

    void Number(uint64_t n, size_t count)
    {
        while (count)
            bytes_.push_back(static_cast<BYTE>(n >> (--count * 8)));
    }

    void Files(const std::vector<Descriptor>& files)
    {
        Number(files.size(), 4);
        for (const auto& file : files) {
            Number(file.name.size(), 2);
            for (const wchar_t unit : file.name)
                Number(unit, 2);
            Number(file.directory, 1);
            Number(file.directory ? 0 : file.size, 8);
            Number((uint64_t(file.written.dwHighDateTime) << 32) | file.written.dwLowDateTime, 8);
        }
    }

    bool Content(const NativeClipboardData& content, size_t count)
    {
        if (!count || count > NativeFormatCount || count > content.size())
            return false;
        unsigned seen = 0;
        size_t size = 0;
        for (size_t index = 0; index < count; ++index) {
            const auto& entry = content[index];
            const auto type = static_cast<unsigned>(entry.format);
            if (!type || type > NativeFormatCount || (seen & (1u << type)) || entry.bytes.empty() ||
                entry.bytes.size() > MaxNativeClipboardBytes - size)
                return false;
            seen |= 1u << type;
            size += entry.bytes.size();
        }
        std::vector<BYTE> plain;
        plain.reserve(size + 1 + 5 * count);
        Writer layouts(plain);
        layouts.Number(count, 1);
        for (size_t index = 0; index < count; ++index) {
            const auto& entry = content[index];
            layouts.Number(static_cast<unsigned>(entry.format), 1);
            layouts.Number(entry.bytes.size(), 4);
            plain.insert(plain.end(), entry.bytes.begin(), entry.bytes.end());
        }
        Number(plain.size(), 4);
        const auto offset = bytes_.size();
        uLongf compressed = (std::min)(compressBound(static_cast<uLong>(plain.size())),
            static_cast<uLong>(MaxNativeCompressedBytes));
        bytes_.resize(offset + compressed);
        if (compress2(bytes_.data() + offset, &compressed, plain.data(), static_cast<uLong>(plain.size()), Z_BEST_SPEED) != Z_OK)
            return false;
        bytes_.resize(offset + compressed);
        return true;
    }

private:
    std::vector<BYTE>& bytes_;
};

class Reader {
public:
    explicit Reader(const std::vector<BYTE>& bytes) : bytes_(bytes) {}

    uint64_t Number(size_t count)
    {
        if (!valid_ || Remaining() < count) {
            valid_ = false;
            return 0;
        }
        uint64_t n = 0;
        while (count--)
            n = (n << 8) | bytes_[position_++];
        return n;
    }

    bool Files(std::vector<Descriptor>& files, size_t maximum, bool rootsOnly)
    {
        const size_t count = static_cast<size_t>(Number(4));
        constexpr size_t minimumEntry = 2 + 2 + 1 + 8 + 8;
        if (!count || count > maximum || count > Remaining() / minimumEntry)
            return false;
        files.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const auto length = static_cast<size_t>(Number(2));
            if (!length || length >= MAX_PATH || Remaining() < 2 * length + 17)
                return false;
            Descriptor file;
            file.name.reserve(length);
            for (size_t n = 0; n < length; ++n)
                file.name.push_back(static_cast<wchar_t>(Number(2)));
            const auto kind = Number(1);
            file.directory = kind == 1;
            file.size = Number(8);
            const auto lastWrite = Number(8);
            file.written.dwLowDateTime = static_cast<DWORD>(lastWrite);
            file.written.dwHighDateTime = static_cast<DWORD>(lastWrite >> 32);
            if (kind > 1 || (file.directory && file.size != 0) ||
                !SafeDescriptor(file, rootsOnly))
                return false;
            files.push_back(std::move(file));
        }
        return valid_;
    }

    bool Data(std::vector<BYTE>& bytes)
    {
        if (!valid_ || Remaining() > ChunkBytes)
            return false;
        bytes.assign(bytes_.begin() + position_, bytes_.end());
        position_ = bytes_.size();
        return true;
    }

    bool Content(NativeClipboardData& content)
    {
        const auto size = static_cast<size_t>(Number(4));
        if (!valid_ || size < 7 || size > MaxNativeClipboardBytes + 1 + 5 * NativeFormatCount ||
            !Remaining() || Remaining() > MaxNativeCompressedBytes)
            return false;
        std::vector<BYTE> plain(size);
        z_stream stream{};
        stream.next_in = const_cast<Bytef*>(bytes_.data() + position_);
        stream.avail_in = static_cast<uInt>(Remaining());
        stream.next_out = plain.data();
        stream.avail_out = static_cast<uInt>(size);
        if (inflateInit(&stream) != Z_OK)
            return false;
        const auto result = inflate(&stream, Z_FINISH);
        const bool complete = result == Z_STREAM_END && !stream.avail_in && stream.total_out == size;
        inflateEnd(&stream);
        if (!complete)
            return false;
        Reader layouts(plain);
        const auto count = layouts.Number(1);
        if (!count || count > NativeFormatCount)
            return false;
        unsigned seen = 0;
        size_t total = 0;
        for (size_t index = 0; index < count; ++index) {
            const auto type = static_cast<unsigned>(layouts.Number(1));
            const auto length = static_cast<size_t>(layouts.Number(4));
            if (!type || type > NativeFormatCount || (seen & (1u << type)) || !length ||
                length > layouts.Remaining() || length > MaxNativeClipboardBytes - total)
                return false;
            const BYTE* start = plain.data() + layouts.position_;
            content.push_back({static_cast<NativeFormat>(type), {start, start + length}});
            layouts.position_ += length;
            seen |= 1u << type;
            total += length;
        }
        position_ = bytes_.size();
        return layouts.Done();
    }

    bool Done() const { return valid_ && Remaining() == 0; }

    static bool SafeDescriptor(const Descriptor& file, bool rootsOnly)
    {
        return file.size <= INT64_MAX && IsDescriptorName(file.name) &&
            (!rootsOnly || file.name.find(L'\\') == std::wstring::npos);
    }

private:
    size_t Remaining() const { return bytes_.size() - position_; }
    const std::vector<BYTE>& bytes_;
    size_t position_ = 0;
    bool valid_ = true;
};

bool CheckLength(Command command, size_t length)
{
    switch (command) {
    case Command::Refresh: return length == 0;
    case Command::Offer:
    case Command::NativeOffer: return length >= 13 && length <= MaxBodyBytes;
    case Command::NativeText: return length >= 2 && length <= 2 * MaxNativeTextUnits && length % 2 == 0;
    case Command::NativeTextSet: return length >= 6 && length <= 4 + 2 * MaxNativeTextUnits && length % 2 == 0;
    case Command::NativeTextPrepare: return length >= 14 && length <= 12 + 2 * MaxNativeTextUnits && length % 2 == 0;
    case Command::NativeTextReady: return length == 16;
    case Command::NativeContent: return length > 4 && length <= 4 + MaxNativeCompressedBytes;
    case Command::NativeContentPrepare: return length > 16 && length <= 16 + MaxNativeCompressedBytes;
    case Command::WorkspaceCopy: return length > 8 && length <= 8 + MaxNativeCompressedBytes;
    case Command::WorkspacePrepare: return length > 16 && length <= 16 + MaxNativeCompressedBytes;
    case Command::WorkspaceUpdate: return length == 8 || (length > 12 && length <= 12 + MaxNativeCompressedBytes);
    case Command::WorkspacePublish: return length == 12 || (length > 16 && length <= 16 + MaxNativeCompressedBytes);
    case Command::WorkspacePublished: return length == 8;
    case Command::Begin:
    case Command::BeginMove: return length == 16;
    case Command::Manifest: return length >= 12 && length <= MaxBodyBytes;
    case Command::PasteStart: return length >= 12 && length <= MaxBodyBytes;
    case Command::Read: return length == 28;
    case Command::PasteRead: return length == 28;
    case Command::Data: return length >= 12 && length <= 12 + ChunkBytes;
    case Command::PasteData: return length >= 12 && length <= 12 + ChunkBytes;
    case Command::Cancel:
    case Command::FinishMove:
    case Command::OfferRemoved: return length == 8;
    case Command::Failed: return length == 16;
    case Command::PasteError: return length == 16;
    case Command::PastePrepare:
    case Command::PasteReady:
    case Command::PasteCancel: return length == 8;
    case Command::PasteEnd:
    case Command::MoveEnd: return length == 12;
    case Command::ChannelOffer: return length == ChannelTicketBytes;
    case Command::PasteIntent: return length >= 14 && length <= 8 + 2 * MaxTargetPathUnits && length % 2 == 0;
    case Command::PastePrepareTo: return length == 16;
    }
    return false;
}

bool SafeTargetLabel(const std::wstring& path)
{
    if (path.size() < 3 || path.size() > MaxTargetPathUnits || path[1] != L':' || path[2] != L'\\')
        return false;
    if (!((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')))
        return false;
    for (wchar_t unit : path) {
        if (unit < 32)
            return false;
    }
    return true;
}

bool CheckFiles(const std::vector<Descriptor>& files, size_t maximum, bool rootsOnly)
{
    if (files.empty() || files.size() > maximum)
        return false;
    for (const auto& file : files) {
        if (!Reader::SafeDescriptor(file, rootsOnly))
            return false;
    }
    return true;
}

bool ReadBody(const Header& header, const std::vector<BYTE>& body, Packet& packet)
{
    Reader input(body);
    packet.command = header.command;
    switch (header.command) {
    case Command::Refresh:
        break;
    case Command::NativeText:
    case Command::NativeTextSet:
    case Command::NativeTextPrepare: {
        const bool prepare = header.command == Command::NativeTextPrepare;
        const size_t prefix = prepare ? 12 : (header.command == Command::NativeTextSet ? 4 : 0);
        if (prefix && !(packet.request = static_cast<uint32_t>(input.Number(4))))
            return false;
        if (prepare) {
            packet.destination = input.Number(4);
            packet.file = static_cast<uint32_t>(input.Number(4));
        }
        packet.text.reserve((body.size() - prefix) / 2);
        for (size_t position = prefix; position < body.size(); position += 2) {
            const auto unit = static_cast<wchar_t>(input.Number(2));
            if (!unit)
                return false;
            packet.text.push_back(unit);
        }
        break;
    }
    case Command::NativeTextReady:
        packet.request = static_cast<uint32_t>(input.Number(4));
        packet.destination = input.Number(4);
        packet.error = static_cast<HRESULT>(input.Number(4));
        packet.file = static_cast<uint32_t>(input.Number(4));
        break;
    case Command::WorkspaceCopy:
        packet.request = static_cast<uint32_t>(input.Number(4));
        return packet.request && input.Content(packet.nativeContent) && input.Done();
    case Command::WorkspacePublished:
        packet.request = static_cast<uint32_t>(input.Number(4));
        packet.error = static_cast<HRESULT>(input.Number(4));
        return packet.request && input.Done();
    case Command::WorkspaceUpdate:
    case Command::WorkspacePublish: {
        const bool publish = header.command == Command::WorkspacePublish;
        packet.request = static_cast<uint32_t>(input.Number(4));
        if (publish)
            packet.destination = input.Number(4);
        packet.length = static_cast<DWORD>(input.Number(4));
        return packet.request && (!publish || packet.destination) && !(packet.length & ~NativeFormatMask) &&
            (input.Done() || (input.Content(packet.nativeContent) && input.Done()));
    }
    case Command::WorkspacePrepare:
    case Command::NativeContentPrepare:
        packet.request = static_cast<uint32_t>(input.Number(4));
        packet.destination = input.Number(4);
        packet.file = static_cast<uint32_t>(input.Number(4));
        if (!packet.request)
            return false;
        [[fallthrough]];
    case Command::NativeContent:
        if (!input.Content(packet.nativeContent))
            return false;
        break;
    case Command::Offer:
    case Command::NativeOffer: {
        packet.offer = input.Number(8);
        const auto cut = input.Number(1);
        if (!packet.offer || cut > 1 || (cut && header.command == Command::NativeOffer) ||
            !input.Files(packet.files, MaxClipboardPaths, true))
            return false;
        packet.cut = cut != 0;
        break;
    }
    case Command::OfferRemoved:
        packet.offer = input.Number(8);
        if (!packet.offer)
            return false;
        break;
    case Command::Begin:
    case Command::BeginMove:
        packet.offer = input.Number(8);
        packet.task = input.Number(8);
        if (!packet.offer || !packet.task)
            return false;
        break;
    case Command::Manifest:
    case Command::PasteStart:
        packet.task = input.Number(8);
        if (!packet.task || !input.Files(packet.files, MaxFileDescriptors, false))
            return false;
        break;
    case Command::Read:
    case Command::PasteRead:
        packet.task = input.Number(8);
        packet.request = static_cast<uint32_t>(input.Number(4));
        packet.file = static_cast<uint32_t>(input.Number(4));
        packet.offset = input.Number(8);
        packet.length = static_cast<DWORD>(input.Number(4));
        if (!packet.task || !packet.request || packet.file >= MaxFileDescriptors ||
            packet.offset > INT64_MAX || !packet.length || packet.length > ChunkBytes)
            return false;
        break;
    case Command::Data:
    case Command::PasteData:
        packet.task = input.Number(8);
        packet.request = static_cast<uint32_t>(input.Number(4));
        if (!packet.task || !packet.request || !input.Data(packet.bytes))
            return false;
        break;
    case Command::Cancel:
    case Command::FinishMove:
    case Command::PastePrepare:
    case Command::PasteReady:
    case Command::PasteCancel:
        packet.task = input.Number(8);
        if (!packet.task)
            return false;
        break;
    case Command::Failed:
    case Command::PasteError:
        packet.task = input.Number(8);
        packet.request = static_cast<uint32_t>(input.Number(4));
        packet.error = static_cast<HRESULT>(input.Number(4));
        if (!packet.task || !FAILED(packet.error))
            return false;
        break;
    case Command::PasteEnd:
    case Command::MoveEnd:
        packet.task = input.Number(8);
        packet.error = static_cast<HRESULT>(input.Number(4));
        if (!packet.task || (packet.error != S_OK && !FAILED(packet.error)))
            return false;
        break;
    case Command::ChannelOffer:
        for (auto& byte : packet.channelTicket)
            byte = static_cast<BYTE>(input.Number(1));
        break;
    case Command::PasteIntent:
        packet.destination = input.Number(8);
        for (size_t unit = 8; unit < body.size(); unit += 2)
            packet.targetPath.push_back(static_cast<wchar_t>(input.Number(2)));
        if (!packet.destination || !SafeTargetLabel(packet.targetPath))
            return false;
        break;
    case Command::PastePrepareTo:
        packet.task = input.Number(8);
        packet.destination = input.Number(8);
        if (!packet.task || !packet.destination)
            return false;
        break;
    }
    return input.Done();
}

bool WriteBody(const Packet& packet, std::vector<BYTE>& frame)
{
    Writer output(frame);
    switch (packet.command) {
    case Command::Refresh:
        return true;
    case Command::NativeText:
    case Command::NativeTextSet:
    case Command::NativeTextPrepare:
        if (packet.text.empty() || packet.text.size() > MaxNativeTextUnits || packet.text.find(L'\0') != std::wstring::npos)
            return false;
        if (packet.command != Command::NativeText) {
            if (!packet.request)
                return false;
            output.Number(packet.request, 4);
        }
        if (packet.command == Command::NativeTextPrepare) {
            if (packet.destination > UINT32_MAX)
                return false;
            output.Number(packet.destination, 4);
            output.Number(packet.file, 4);
        }
        for (const wchar_t unit : packet.text)
            output.Number(unit, 2);
        return true;
    case Command::NativeTextReady:
        if (packet.destination > UINT32_MAX)
            return false;
        output.Number(packet.request, 4);
        output.Number(packet.destination, 4);
        output.Number(static_cast<uint32_t>(packet.error), 4);
        output.Number(packet.file, 4);
        return true;
    case Command::WorkspaceCopy:
        if (!packet.request)
            return false;
        output.Number(packet.request, 4);
        return output.Content(packet.nativeContent, packet.nativeContent.size());
    case Command::WorkspacePublished:
        if (!packet.request)
            return false;
        output.Number(packet.request, 4);
        output.Number(static_cast<uint32_t>(packet.error), 4);
        return true;
    case Command::WorkspaceUpdate:
    case Command::WorkspacePublish: {
        const bool publish = packet.command == Command::WorkspacePublish;
        if (!packet.request || (publish && (!packet.destination || packet.destination > UINT32_MAX)) ||
            (packet.length & ~NativeFormatMask))
            return false;
        output.Number(packet.request, 4);
        if (publish)
            output.Number(packet.destination, 4);
        output.Number(packet.length, 4);
        // The capture orders Unicode first. Optional large formats should not
        // prevent a usable representation from reaching the destination.
        const auto prefix = frame.size();
        for (size_t count = packet.nativeContent.size(); count; --count) {
            if (output.Content(packet.nativeContent, count))
                break;
            frame.resize(prefix);
        }
        return true;
    }
    case Command::WorkspacePrepare:
    case Command::NativeContentPrepare:
        if (!packet.request || packet.destination > UINT32_MAX)
            return false;
        output.Number(packet.request, 4);
        output.Number(packet.destination, 4);
        output.Number(packet.file, 4);
        [[fallthrough]];
    case Command::NativeContent:
        return output.Content(packet.nativeContent, packet.nativeContent.size());
    case Command::Offer:
    case Command::NativeOffer:
        if (!packet.offer || (packet.cut && packet.command == Command::NativeOffer) ||
            !CheckFiles(packet.files, MaxClipboardPaths, true))
            return false;
        output.Number(packet.offer, 8);
        output.Number(packet.cut, 1);
        output.Files(packet.files);
        return true;
    case Command::OfferRemoved:
        if (!packet.offer)
            return false;
        output.Number(packet.offer, 8);
        return true;
    case Command::Begin:
    case Command::BeginMove:
        if (!packet.offer || !packet.task)
            return false;
        output.Number(packet.offer, 8);
        output.Number(packet.task, 8);
        return true;
    case Command::Manifest:
    case Command::PasteStart:
        if (!packet.task || !CheckFiles(packet.files, MaxFileDescriptors, false))
            return false;
        output.Number(packet.task, 8);
        output.Files(packet.files);
        return true;
    case Command::Read:
    case Command::PasteRead:
        if (!packet.task || !packet.request || packet.file >= MaxFileDescriptors ||
            packet.offset > INT64_MAX || !packet.length || packet.length > ChunkBytes)
            return false;
        output.Number(packet.task, 8);
        output.Number(packet.request, 4);
        output.Number(packet.file, 4);
        output.Number(packet.offset, 8);
        output.Number(packet.length, 4);
        return true;
    case Command::Data:
    case Command::PasteData:
        if (!packet.task || !packet.request || packet.bytes.size() > ChunkBytes)
            return false;
        output.Number(packet.task, 8);
        output.Number(packet.request, 4);
        frame.insert(frame.end(), packet.bytes.begin(), packet.bytes.end());
        return true;
    case Command::Cancel:
    case Command::FinishMove:
    case Command::PastePrepare:
    case Command::PasteReady:
    case Command::PasteCancel:
        if (!packet.task)
            return false;
        output.Number(packet.task, 8);
        return true;
    case Command::Failed:
    case Command::PasteError:
        if (!packet.task || !FAILED(packet.error))
            return false;
        output.Number(packet.task, 8);
        output.Number(packet.request, 4);
        output.Number(static_cast<uint32_t>(packet.error), 4);
        return true;
    case Command::PasteEnd:
    case Command::MoveEnd:
        if (!packet.task || (packet.error != S_OK && !FAILED(packet.error)))
            return false;
        output.Number(packet.task, 8);
        output.Number(static_cast<uint32_t>(packet.error), 4);
        return true;
    case Command::ChannelOffer:
        for (auto byte : packet.channelTicket)
            output.Number(byte, 1);
        return true;
    case Command::PasteIntent:
        if (!packet.destination || !SafeTargetLabel(packet.targetPath))
            return false;
        output.Number(packet.destination, 8);
        for (const wchar_t unit : packet.targetPath)
            output.Number(unit, 2);
        return true;
    case Command::PastePrepareTo:
        if (!packet.task || !packet.destination)
            return false;
        output.Number(packet.task, 8);
        output.Number(packet.destination, 8);
        return true;
    }
    return false;
}

}

bool IsSourceRequest(Command command)
{
    return command == Command::Refresh || command == Command::Begin || command == Command::BeginMove ||
        command == Command::Read || command == Command::Cancel || command == Command::FinishMove ||
        command == Command::NativeTextSet || command == Command::NativeTextPrepare ||
        command == Command::NativeContentPrepare || command == Command::WorkspacePrepare || command == Command::WorkspacePublish;
}

bool IsTargetRequest(Command command)
{
    return command == Command::PastePrepare || command == Command::PastePrepareTo || command == Command::PasteStart ||
        command == Command::PasteData || command == Command::PasteError || command == Command::PasteCancel;
}

bool ReadHeader(const BYTE (&bytes)[HeaderBytes], Header& header)
{
    if (bytes[0] != MessageType || bytes[1] != Version || bytes[3] != 0)
        return false;
    const auto command = static_cast<Command>(bytes[2]);
    const size_t length = (uint32_t(bytes[4]) << 24) | (uint32_t(bytes[5]) << 16) |
        (uint32_t(bytes[6]) << 8) | bytes[7];
    if (!CheckLength(command, length))
        return false;
    header = {command, length};
    return true;
}

bool Decode(const Header& header, const std::vector<BYTE>& body, Packet& packet)
{
    if (body.size() != header.bodySize || !CheckLength(header.command, header.bodySize))
        return false;
    try {
        Packet result;
        if (!ReadBody(header, body, result))
            return false;
        packet = std::move(result);
        return true;
    }
    catch (const std::bad_alloc&) {
        return false;
    }
}

bool Encode(const Packet& packet, std::vector<BYTE>& frame)
{
    try {
        std::vector<BYTE> result(HeaderBytes, 0);
        result[0] = MessageType;
        result[1] = Version;
        result[2] = static_cast<BYTE>(packet.command);
        if (!WriteBody(packet, result))
            return false;
        size_t length = result.size() - HeaderBytes;
        for (size_t i = HeaderBytes; i > 4;) {
            result[--i] = static_cast<BYTE>(length);
            length >>= 8;
        }
        frame.swap(result);
        return true;
    }
    catch (const std::bad_alloc&) {
        return false;
    }
}

}
}
