#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class UdpFrameServer {
public:
    struct Stats {
        uint64_t packetsReceived = 0;
        uint64_t framesCompleted = 0;
        uint64_t framesLate = 0;
        uint64_t framesDroppedTimeout = 0;
        uint64_t packetLossBursts = 0;
        uint64_t framesDroppedLateDelivery = 0;
    };

    using FrameCallback = std::function<void(uint16_t codecId,
                                             uint32_t frameIndex,
                                             uint16_t flags,
                                             std::vector<uint8_t> &&payload,
                                             uint64_t captureTime,
                                             uint64_t encodeTime,
                                             bool late,
                                             uint32_t checksum)>;

    ~UdpFrameServer();

    static std::unique_ptr<UdpFrameServer> Create(const std::string &address, uint16_t port, FrameCallback callback);

    bool Start();
    void Stop();
    Stats GetStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    explicit UdpFrameServer(std::unique_ptr<Impl> impl);
};