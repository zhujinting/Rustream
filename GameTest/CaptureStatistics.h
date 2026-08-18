#pragma once

#include <chrono>
#include <string>
#include <vector>
#include <map>
#include <fstream>
#include <mutex>
#include <cstdint>

using Clock = std::chrono::steady_clock;

struct FrameMetrics {
    uint64_t frameIndex;
    uint64_t timestampUs;

    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    uint32_t format;

    double captureMs;
    double convertMs;
    double encodeMs;
    double renderMs;
    double totalMs;

    size_t encodedBytes;
    bool isKeyFrame;

    FrameMetrics()
        : frameIndex(0)
        , timestampUs(0)
        , width(0)
        , height(0)
        , dpi(96)
        , format(0)
        , captureMs(0.0)
        , convertMs(0.0)
        , encodeMs(0.0)
        , renderMs(0.0)
        , totalMs(0.0)
        , encodedBytes(0)
        , isKeyFrame(false)
    {
    }
};

struct StatisticsSummary {
    uint64_t totalFrames;
    uint64_t keyFrames;

    double avgCaptureMs;
    double avgConvertMs;
    double avgEncodeMs;
    double avgRenderMs;
    double avgTotalMs;

    double maxCaptureMs;
    double maxConvertMs;
    double maxEncodeMs;
    double maxRenderMs;
    double maxTotalMs;

    double minCaptureMs;
    double minConvertMs;
    double minEncodeMs;
    double minRenderMs;
    double minTotalMs;

    double avgFps;
    double avgEncodedBytes;

    uint32_t width;
    uint32_t height;
    uint32_t dpi;

    StatisticsSummary()
        : totalFrames(0)
        , keyFrames(0)
        , avgCaptureMs(0.0)
        , avgConvertMs(0.0)
        , avgEncodeMs(0.0)
        , avgRenderMs(0.0)
        , avgTotalMs(0.0)
        , maxCaptureMs(0.0)
        , maxConvertMs(0.0)
        , maxEncodeMs(0.0)
        , maxRenderMs(0.0)
        , maxTotalMs(0.0)
        , minCaptureMs(0.0)
        , minConvertMs(0.0)
        , minEncodeMs(0.0)
        , minRenderMs(0.0)
        , minTotalMs(0.0)
        , avgFps(0.0)
        , avgEncodedBytes(0.0)
        , width(0)
        , height(0)
        , dpi(0)
    {
    }
};

class CaptureStatistics {
public:
    CaptureStatistics();
    ~CaptureStatistics();

    void RecordFrame(const FrameMetrics &metrics);
    void Reset();

    StatisticsSummary GetSummary() const;
    std::vector<FrameMetrics> GetAllMetrics() const;

    bool ExportToCsv(const std::string &filePath) const;
    bool ExportSummaryToCsv(const std::string &filePath) const;
    std::string GenerateReport() const;

    void SetResolution(uint32_t width, uint32_t height);
    void SetDpi(uint32_t dpi);
    void SetFormat(uint32_t format);

private:
    void UpdateSummary(const FrameMetrics &metrics);
    std::string FormatToString(uint32_t format) const;

    mutable std::mutex mutex_;
    std::vector<FrameMetrics> metrics_;

    uint32_t currentWidth_;
    uint32_t currentHeight_;
    uint32_t currentDpi_;
    uint32_t currentFormat_;

    StatisticsSummary summary_;
};
