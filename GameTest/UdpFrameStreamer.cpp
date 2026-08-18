#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "UdpFrameStreamer.h"

#include <WinSock2.h>
#include <WS2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <sstream>
#include <vector>

#include "../TransportProtocol.h"

#pragma comment(lib, "Ws2_32.lib")

extern void Log(const std::string &msg);

namespace {

std::string SocketErrorToString(int error)
{
    std::stringstream ss;
    ss << "WSA error=" << error;
    return ss.str();
}

size_t ClampChunkPayload(size_t configured)
{
    if (configured == 0)
        return transport::kMaxDatagramPayload;
    return std::min(configured, transport::kMaxDatagramPayload);
}

} // namespace

struct UdpFrameStreamer::Impl {
    Config config;
    SOCKET socket = INVALID_SOCKET;
    sockaddr_in remoteAddr = {};
    bool winsockInitialized = false;
    std::chrono::steady_clock::time_point lastErrorLog;
    std::vector<uint8_t> packetBuffer;

    ~Impl()
    {
        if (socket != INVALID_SOCKET) {
            closesocket(socket);
            socket = INVALID_SOCKET;
        }
        if (winsockInitialized) {
            WSACleanup();
        }
    }

    bool Initialize(const Config &cfg)
    {
        config = cfg;

        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            Log("UdpFrameStreamer: WSAStartup failed");
            return false;
        }
        winsockInitialized = true;

        socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket == INVALID_SOCKET) {
            Log("UdpFrameStreamer: socket creation failed");
            return false;
        }

        // Increase send buffer to reduce drops when frames spike.
        const int kSendBuf = 4 * 1024 * 1024;
        setsockopt(socket, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&kSendBuf), sizeof(kSendBuf));

        // Set non-blocking mode
        u_long mode = 1;
        if (ioctlsocket(socket, FIONBIO, &mode) != 0) {
            Log("UdpFrameStreamer: ioctlsocket(FIONBIO) failed");
            return false;
        }

        std::memset(&remoteAddr, 0, sizeof(remoteAddr));
        remoteAddr.sin_family = AF_INET;
        remoteAddr.sin_port = htons(config.port);
        if (InetPtonA(AF_INET, config.address.c_str(), &remoteAddr.sin_addr) != 1) {
            Log("UdpFrameStreamer: InetPton failed for address " + config.address);
            return false;
        }

        std::stringstream ss;
        ss << "UdpFrameStreamer: Using raw UDP socket for " << config.address << ':' << config.port;
        Log(ss.str());

        packetBuffer.resize(sizeof(transport::FramePacketHeader) + transport::kMaxDatagramPayload);
        return true;
    }

    void Send(uint32_t frameIndex,
              const uint8_t *data,
              size_t numBytes,
              uint64_t captureTime,
              uint64_t encodeTime,
              bool isKeyFrame)
    {
        if (socket == INVALID_SOCKET || !data || numBytes == 0)
            return;

        // auto sendStartTime = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        // Log("Frame " + std::to_string(frameIndex) + " send start at " + std::to_string(sendStartTime) + " size=" + std::to_string(numBytes));

        const size_t chunkPayload = ClampChunkPayload(config.chunkPayloadBytes);
        const size_t requiredChunks = (numBytes + chunkPayload - 1) / chunkPayload;
        if (requiredChunks == 0) {
            return;
        }

        if (requiredChunks >= std::numeric_limits<uint16_t>::max()) {
            Log("UdpFrameStreamer: Frame too large to be chunked (exceeds chunk count limit); dropping frame");
            return;
        }

        const uint16_t chunkCount = static_cast<uint16_t>(requiredChunks);

        const uint16_t flags = isKeyFrame ? transport::kFrameFlagKeyframe : 0;
        size_t offset = 0;
        for (uint16_t chunkIndex = 0; chunkIndex < chunkCount; ++chunkIndex) {
            const size_t remaining = numBytes - offset;
            const size_t chunkBytes = std::min(chunkPayload, remaining);
            const size_t packetSize = sizeof(transport::FramePacketHeader) + chunkBytes;

            if (packetBuffer.size() < packetSize) {
                packetBuffer.resize(packetSize);
            }

            auto *header = reinterpret_cast<transport::FramePacketHeader *>(packetBuffer.data());
            header->magic = transport::kPacketMagic;
            header->frameIndex = frameIndex;
            header->chunkIndex = chunkIndex;
            header->chunkCount = chunkCount;
            header->chunkOffset = static_cast<uint32_t>(offset);
            header->frameBytes = static_cast<uint32_t>(numBytes);
            header->codecId = config.codecId;
            header->flags = flags;
            header->captureTime = captureTime;
            header->encodeTime = encodeTime;

            std::memcpy(packetBuffer.data() + sizeof(transport::FramePacketHeader), data + offset, chunkBytes);

            const int sent = sendto(socket,
                                    reinterpret_cast<const char *>(packetBuffer.data()),
                                    static_cast<int>(packetSize),
                                    0,
                                    reinterpret_cast<const sockaddr *>(&remoteAddr),
                                    sizeof(remoteAddr));
            if (sent == SOCKET_ERROR) {
                const int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK) {
                    Log("UdpFrameStreamer: sendto would block; dropping frame " + std::to_string(frameIndex));
                    break;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now - lastErrorLog > std::chrono::seconds(1)) {
                    Log("UdpFrameStreamer: sendto failed " + SocketErrorToString(err));
                    lastErrorLog = now;
                }
                break;
            }

            offset += chunkBytes;
        }
    }
};

UdpFrameStreamer::UdpFrameStreamer(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl))
{
}

UdpFrameStreamer::~UdpFrameStreamer() = default;

std::unique_ptr<UdpFrameStreamer> UdpFrameStreamer::Create(const Config &config)
{
    auto impl = std::make_unique<Impl>();
    if (!impl->Initialize(config))
        return nullptr;
    return std::unique_ptr<UdpFrameStreamer>(new UdpFrameStreamer(std::move(impl)));
}

void UdpFrameStreamer::SendFrame(uint32_t frameIndex,
                                 const uint8_t *data,
                                 size_t numBytes,
                                 uint64_t captureTime,
                                 uint64_t encodeTime,
                                 bool isKeyFrame)
{
    if (!impl_)
        return;
    impl_->Send(frameIndex, data, numBytes, captureTime, encodeTime, isKeyFrame);
}
