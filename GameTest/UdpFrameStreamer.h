#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class UdpFrameStreamer {
public:
    struct Config {
        std::string address;
        uint16_t port = 0;
        uint16_t codecId = 0;
        size_t chunkPayloadBytes = 1200; // leave margin for UDP/IPv4 headers
    };

    ~UdpFrameStreamer();

    static std::unique_ptr<UdpFrameStreamer> Create(const Config &config);

    void SendFrame(uint32_t frameIndex,
                   const uint8_t *data,
                   size_t numBytes,
                   uint64_t captureTime,
                   uint64_t encodeTime,
                   bool isKeyFrame);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    explicit UdpFrameStreamer(std::unique_ptr<Impl> impl);
};
