#pragma once

#include <cstdint>

namespace transport {

constexpr uint32_t kPacketMagic = 0x55444630; // "UDF0"
constexpr uint16_t kFrameFlagKeyframe = 0x0001;
constexpr size_t kMaxDatagramPayload = 1400;

#pragma pack(push, 1)
struct FramePacketHeader {
    uint32_t magic;
    uint32_t frameIndex;
    uint16_t chunkIndex;
    uint16_t chunkCount;
    uint32_t chunkOffset;
    uint32_t frameBytes;
    uint16_t codecId;
    uint16_t flags;
    uint64_t captureTime;
    uint64_t encodeTime;
};
#pragma pack(pop)

inline bool IsKeyFrame(uint16_t flags)
{
    return (flags & kFrameFlagKeyframe) != 0;
}

} // namespace transport
