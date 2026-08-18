#include "UdpFrameServer.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <WinSock2.h>
#include <WS2tcpip.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../TransportProtocol.h"

extern void Log(const std::string &msg);

namespace {

constexpr size_t kMaxInFlightFrames = 32;
constexpr auto kFrameAssemblyGrace = std::chrono::milliseconds(20);
constexpr auto kFrameAssemblyTimeout = std::chrono::milliseconds(100);
constexpr auto kFrameDeliveryBudget = std::chrono::milliseconds(120);
constexpr uint32_t kChecksumSeed = 2166136261u;

std::string SocketErrorToString(int error)
{
    std::stringstream ss;
    ss << "WSA error=" << error;
    return ss.str();
}

uint32_t UpdateChecksum(uint32_t checksum, const uint8_t *payload, size_t payloadBytes)
{
    uint32_t value = checksum ? checksum : kChecksumSeed;
    constexpr uint32_t kPrime = 16777619u;
    for (size_t i = 0; i < payloadBytes; ++i) {
        value ^= payload[i];
        value *= kPrime;
    }
    return value;
}

} // namespace

struct FrameAssembly {
    transport::FramePacketHeader header = {};
    std::vector<uint8_t> buffer;
    std::vector<uint8_t> chunkReceived;
    uint16_t receivedChunks = 0;
    std::chrono::steady_clock::time_point createdAt;
    std::chrono::steady_clock::time_point lastChunkAt;
    bool lateNotified = false;
    uint32_t checksum = 0;
};

struct UdpFrameServer::Impl {
    std::string address;
    uint16_t port;
    FrameCallback callback;
    SOCKET socket = INVALID_SOCKET;
    bool winsockInitialized = false;
    std::atomic<bool> running{false};
    std::thread receiveThread;
    uint64_t packetsReceived = 0;
    std::unordered_map<uint32_t, FrameAssembly> assemblies;
    std::deque<uint32_t> assemblyOrder;
    std::atomic<uint64_t> framesCompleted{0};
    std::atomic<uint64_t> framesLate{0};
    std::atomic<uint64_t> framesDroppedTimeout{0};
    std::atomic<uint64_t> packetLossBursts{0};
    std::atomic<uint64_t> framesDroppedLateDelivery{0};
    std::chrono::steady_clock::time_point lastDropAt{std::chrono::steady_clock::time_point::min()};

    Impl(std::string addr, uint16_t p, FrameCallback cb)
        : address(std::move(addr)), port(p), callback(std::move(cb))
    {
    }

    ~Impl()
    {
        Stop();
        if (socket != INVALID_SOCKET) {
            closesocket(socket);
            socket = INVALID_SOCKET;
        }
        if (winsockInitialized) {
            WSACleanup();
        }
    }

    bool Initialize()
    {
        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            Log("UdpFrameServer: WSAStartup failed");
            return false;
        }
        winsockInitialized = true;

        socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket == INVALID_SOCKET) {
            Log("UdpFrameServer: socket creation failed");
            return false;
        }

        BOOL reuse = TRUE;
        setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

        // Increase receive buffer size to handle bursts
        int recvBufSize = 1024 * 1024; // 1MB
        setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&recvBufSize), sizeof(recvBufSize));

        sockaddr_in localAddr = {};
        localAddr.sin_family = AF_INET;
        localAddr.sin_port = htons(port);
        if (address.empty() || address == "0.0.0.0") {
            localAddr.sin_addr.s_addr = INADDR_ANY;
        } else if (InetPtonA(AF_INET, address.c_str(), &localAddr.sin_addr) != 1) {
            Log("UdpFrameServer: InetPton failed for address " + address);
            return false;
        }

        if (bind(socket, reinterpret_cast<const sockaddr *>(&localAddr), sizeof(localAddr)) == SOCKET_ERROR) {
            Log("UdpFrameServer: bind failed " + SocketErrorToString(WSAGetLastError()));
            return false;
        }

        std::stringstream ss;
        ss << "UdpFrameServer: Listening for raw UDP on " << (address.empty() ? std::string("0.0.0.0") : address)
           << ':' << port;
        Log(ss.str());
        return true;
    }

    void Start()
    {
        if (running.exchange(true))
            return;
        receiveThread = std::thread([this]() { ReceiveLoop(); });
    }

    void Stop()
    {
        running = false;
        if (socket != INVALID_SOCKET) {
            shutdown(socket, SD_BOTH);
        }
        if (receiveThread.joinable()) {
            receiveThread.join();
        }
    }

    void ReceiveLoop()
    {
        std::array<uint8_t, 64 * 1024> buffer{};
        while (running) {
            sockaddr_in from = {};
            int fromLen = sizeof(from);
            const int received = recvfrom(socket,
                                          reinterpret_cast<char *>(buffer.data()),
                                          static_cast<int>(buffer.size()),
                                          0,
                                          reinterpret_cast<sockaddr *>(&from),
                                          &fromLen);
            if (received == SOCKET_ERROR) {
                const int err = WSAGetLastError();
                if (running && err != WSAEINTR && err != WSAENOTSOCK && err != WSAESHUTDOWN) {
                    Log("UdpFrameServer: recvfrom failed " + SocketErrorToString(err));
                }
                continue;
            }

            if (received < static_cast<int>(sizeof(transport::FramePacketHeader))) {
                Log("UdpFrameServer: received datagram smaller than header; dropping");
                continue;
            }

            const auto *header = reinterpret_cast<const transport::FramePacketHeader *>(buffer.data());
            const size_t payloadBytes = static_cast<size_t>(received) - sizeof(transport::FramePacketHeader);

            if (header->magic != transport::kPacketMagic) {
                continue;
            }
            if (header->chunkCount == 0 || header->chunkIndex >= header->chunkCount) {
                continue;
            }
            if (header->frameBytes == 0 || header->chunkOffset + payloadBytes > header->frameBytes) {
                continue;
            }

            packetsReceived++;
            IngestChunk(*header, buffer.data() + sizeof(transport::FramePacketHeader), payloadBytes);
            PruneAssemblies();
        }
        Log("UdpFrameServer: Receive loop exiting");
    }

    void IngestChunk(const transport::FramePacketHeader &header, const uint8_t *payload, size_t payloadBytes)
    {
        auto &assembly = assemblies[header.frameIndex];
        if (assembly.buffer.empty()) {
            assembly.header = header;
            assembly.buffer.resize(header.frameBytes);
            assembly.chunkReceived.assign(header.chunkCount, 0);
            assembly.receivedChunks = 0;
            assembly.createdAt = std::chrono::steady_clock::now();
            assembly.lastChunkAt = assembly.createdAt;
            assemblyOrder.push_back(header.frameIndex);
        } else {
            // Validate consistency; if mismatch, reset assembly.
            if (assembly.header.chunkCount != header.chunkCount || assembly.header.frameBytes != header.frameBytes) {
                assembly.buffer.assign(header.frameBytes, 0);
                assembly.chunkReceived.assign(header.chunkCount, 0);
                assembly.receivedChunks = 0;
                assembly.header = header;
                assembly.createdAt = std::chrono::steady_clock::now();
                assembly.lastChunkAt = assembly.createdAt;
            }
        }

        if (assembly.chunkReceived[header.chunkIndex]) {
            return;
        }

        std::memcpy(assembly.buffer.data() + header.chunkOffset, payload, payloadBytes);
        assembly.chunkReceived[header.chunkIndex] = 1;
        ++assembly.receivedChunks;
        assembly.lastChunkAt = std::chrono::steady_clock::now();
        assembly.checksum = UpdateChecksum(assembly.checksum, payload, payloadBytes);

        if (assembly.receivedChunks == header.chunkCount) {
            const auto completionTime = std::chrono::steady_clock::now();
            const auto totalAge = completionTime - assembly.createdAt;
            if (assembly.lateNotified || totalAge > kFrameDeliveryBudget) {
                std::stringstream dropLog;
                dropLog << "UdpFrameServer: Dropping completed frame " << header.frameIndex
                        << " due to late delivery (" << std::chrono::duration_cast<std::chrono::milliseconds>(totalAge).count()
                        << "ms)";
                Log(dropLog.str());
                framesDroppedLateDelivery.fetch_add(1, std::memory_order_relaxed);
                RecordDropEvent(completionTime);
                assemblies.erase(header.frameIndex);
                RemoveFromOrder(header.frameIndex);
                return;
            }
            // auto receiveCompleteTime = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // Log("Frame " + std::to_string(header.frameIndex) + " receive complete at " + std::to_string(receiveCompleteTime) + " size=" + std::to_string(header.frameBytes));
        // Log("UdpFrameServer: Calling callback for frame " + std::to_string(header.frameIndex) + " codec=" + std::to_string(header.codecId));
            callback(header.codecId,
                     header.frameIndex,
                     header.flags,
                     std::move(assembly.buffer),
                     header.captureTime,
                     header.encodeTime,
                     assembly.lateNotified,
                     assembly.checksum);
            framesCompleted.fetch_add(1, std::memory_order_relaxed);
            assemblies.erase(header.frameIndex);
            RemoveFromOrder(header.frameIndex);
        }
    }

    void RemoveFromOrder(uint32_t frameIndex)
    {
        auto it = std::find(assemblyOrder.begin(), assemblyOrder.end(), frameIndex);
        if (it != assemblyOrder.end()) {
            assemblyOrder.erase(it);
        }
    }

    void PruneAssemblies()
    {
        const auto now = std::chrono::steady_clock::now();
        while (!assemblyOrder.empty()) {
            const uint32_t frameIndex = assemblyOrder.front();
            auto it = assemblies.find(frameIndex);
            if (it == assemblies.end()) {
                assemblyOrder.pop_front();
                continue;
            }

            const auto age = now - it->second.createdAt;
            if (!it->second.lateNotified && age > kFrameAssemblyGrace) {
                it->second.lateNotified = true;
                framesLate.fetch_add(1, std::memory_order_relaxed);
                std::stringstream lateLog;
                lateLog << "UdpFrameServer: Frame " << frameIndex << " marked late after "
                        << std::chrono::duration_cast<std::chrono::milliseconds>(age).count() << "ms";
                Log(lateLog.str());
            }

            const bool timeoutExceeded = age > kFrameAssemblyTimeout;
            const bool exceedsLimit = assemblies.size() > kMaxInFlightFrames;
            if (!timeoutExceeded && !exceedsLimit) {
                break;
            }

            std::stringstream ss;
            ss << "UdpFrameServer: Dropping incomplete frame " << frameIndex
               << (timeoutExceeded ? " due to timeout" : " due to in-flight limit");
            Log(ss.str());
            framesDroppedTimeout.fetch_add(1, std::memory_order_relaxed);
            RecordDropEvent(now);

            assemblies.erase(it);
            assemblyOrder.pop_front();
        }
    }

    void RecordDropEvent(std::chrono::steady_clock::time_point now)
    {
        constexpr auto kBurstWindow = std::chrono::milliseconds(50);
        if (lastDropAt == std::chrono::steady_clock::time_point::min() || now - lastDropAt > kBurstWindow) {
            packetLossBursts.fetch_add(1, std::memory_order_relaxed);
        }
        lastDropAt = now;
    }

    UdpFrameServer::Stats SnapshotStats() const
    {
        UdpFrameServer::Stats stats;
        stats.packetsReceived = packetsReceived;
        stats.framesCompleted = framesCompleted.load(std::memory_order_relaxed);
        stats.framesLate = framesLate.load(std::memory_order_relaxed);
        stats.framesDroppedTimeout = framesDroppedTimeout.load(std::memory_order_relaxed);
        stats.packetLossBursts = packetLossBursts.load(std::memory_order_relaxed);
        stats.framesDroppedLateDelivery = framesDroppedLateDelivery.load(std::memory_order_relaxed);
        return stats;
    }
};

UdpFrameServer::UdpFrameServer(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl))
{
}

UdpFrameServer::~UdpFrameServer() = default;

std::unique_ptr<UdpFrameServer> UdpFrameServer::Create(const std::string &address, uint16_t port, FrameCallback callback)
{
    auto impl = std::make_unique<Impl>(address, port, std::move(callback));
    if (!impl->Initialize())
        return nullptr;
    return std::unique_ptr<UdpFrameServer>(new UdpFrameServer(std::move(impl)));
}

bool UdpFrameServer::Start()
{
    if (!impl_)
        return false;
    impl_->Start();
    return true;
}

void UdpFrameServer::Stop()
{
    if (impl_)
        impl_->Stop();
}

UdpFrameServer::Stats UdpFrameServer::GetStats() const
{
    if (!impl_)
        return {};
    return impl_->SnapshotStats();
}