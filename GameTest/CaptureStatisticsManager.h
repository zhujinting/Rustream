#pragma once

#include <chrono>
#include <string>
#include <filesystem>
#include <cstdint>
#include <functional>

#include "CaptureStatistics.h"

using Clock = std::chrono::steady_clock;

static double DurationMs(Clock::time_point start, Clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

struct FrameStageTimings {
    double captureMs = 0.0;
    double convertMs = 0.0;
    double encodeMs = 0.0;
    double decodeMs = 0.0;
    double renderMs = 0.0;
    double totalMs = 0.0;
};

class ScopedDurationRecorder {
public:
    explicit ScopedDurationRecorder(double *target)
        : target_(target)
    {
        if (target_)
            start_ = Clock::now();
    }

    ~ScopedDurationRecorder()
    {
        if (target_)
            *target_ = DurationMs(start_, Clock::now());
    }

private:
    double *target_ = nullptr;
    Clock::time_point start_{};
};

class CaptureStatisticsManager {
public:
    CaptureStatisticsManager();
    ~CaptureStatisticsManager();

    void StartFrame();
    void RecordCaptureStage();
    void RecordConvertStage();
    void RecordEncodeStage();
    void RecordRenderStage();
    void RecordDecodeStage();
    void EndFrame();

    void SetFrameIndex(uint64_t frameIndex);
    void SetTimestamp(uint64_t timestampUs);
    void SetEncodedBytes(size_t bytes);
    void SetKeyFrame(bool isKey);
    void SetFrameProperties(uint32_t width, uint32_t height, uint32_t format);

    void LogFrameTimings(const std::string &prefix = "Frame pipeline");

    bool ExportMetrics(const std::filesystem::path &filePath) const;
    bool ExportSummary(const std::filesystem::path &filePath) const;
    std::string GenerateReport() const;

    void CleanupAndExport(const std::filesystem::path &outputDir);

    const FrameStageTimings &GetCurrentTimings() const { return currentTimings_; }
    const StatisticsSummary &GetSummary() const { return captureStats_.GetSummary(); }

private:
    CaptureStatistics captureStats_;
    FrameStageTimings currentTimings_;
    FrameMetrics currentMetrics_;

    Clock::time_point frameStart_;
    Clock::time_point captureStart_;
    Clock::time_point convertStart_;
    Clock::time_point encodeStart_;
    Clock::time_point renderStart_;
    Clock::time_point decodeStart_;

    bool frameStarted_;
    bool captureRecorded_;
    bool convertRecorded_;
    bool encodeRecorded_;
    bool renderRecorded_;
    bool decodeRecorded_;
};
