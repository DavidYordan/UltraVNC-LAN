#pragma once

#include "ClipboardFiles.h"
#include <array>

namespace ClipboardFiles {
namespace Wire {

constexpr uint8_t MessageType = 101;
constexpr uint8_t Version = 1;
constexpr size_t HeaderBytes = 8;
constexpr DWORD ChunkBytes = 64 * 1024;
constexpr size_t ChannelTicketBytes = 32;
constexpr size_t MaxTargetPathUnits = 32762;
constexpr size_t MaxBodyBytes = 8 + 4 + MaxFileDescriptors * (2 + 2 * (MAX_PATH - 1) + 1 + 8 + 8);
constexpr size_t MaxNativeCompressedBytes = 8 * 1024 * 1024;

enum class Command : uint8_t {
    Refresh = 1,
    Offer,
    Begin,
    Manifest,
    Read,
    Data,
    Cancel,
    Failed,
    PastePrepare,
    PasteReady,
    PasteStart,
    PasteRead,
    PasteData,
    PasteError,
    PasteEnd,
    PasteCancel,
    ChannelOffer,
    PasteIntent,
    PastePrepareTo,
    BeginMove,
    FinishMove,
    MoveEnd,
    OfferRemoved,
    NativeOffer,
    NativeText,
    NativeTextSet,
    NativeTextPrepare,
    NativeTextReady,
    NativeContent,
    NativeContentPrepare,
    WorkspaceCopy,
    WorkspacePrepare,
    WorkspaceUpdate,
    WorkspacePublish,
    WorkspacePublished,
};

// The high bit identifies a physical scan code. Other nonzero values are X keysyms.
constexpr uint32_t PhysicalPasteKey = 0x80000000u;

struct Header {
    Command command = Command::Refresh;
    size_t bodySize = 0;
};

struct Packet {
    Command command = Command::Refresh;
    uint64_t offer = 0;
    uint64_t task = 0;
    uint32_t request = 0;
    uint32_t file = 0;
    uint64_t offset = 0;
    DWORD length = 0;
    HRESULT error = S_OK;
    bool cut = false;
    std::vector<Descriptor> files;
    std::vector<BYTE> bytes;
    std::array<BYTE, ChannelTicketBytes> channelTicket{};
    uint64_t destination = 0;
    std::wstring targetPath;
    std::wstring text;
    NativeClipboardData nativeContent;
};

bool ReadHeader(const BYTE (&bytes)[HeaderBytes], Header& header);
bool Decode(const Header& header, const std::vector<BYTE>& body, Packet& packet);
bool Encode(const Packet& packet, std::vector<BYTE>& frame);
bool IsSourceRequest(Command command);
bool IsTargetRequest(Command command);

}
}
