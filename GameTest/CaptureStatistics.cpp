#include "CaptureStatistics.h"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <numeric>
#include <cmath>

extern void Log(const std::string &message);

CaptureStatistics::CaptureStatistics()
    : currentWidth_(0)
    , currentHeight_(0)
    , currentDpi_(96)
    , currentFormat_(0)
{
}

CaptureStatistics::~CaptureStatistics()
{
}

void CaptureStatistics::RecordFrame(const FrameMetrics &metrics)
{
    std::lock_guard<std::mutex> lock(mutex_);

    FrameMetrics m = metrics;

    if (m.width == 0) {
        m.width = currentWidth_;
    }
    if (m.height == 0) {
        m.height = currentHeight_;
    }
    if (m.dpi == 0) {
        m.dpi = currentDpi_;
    }
    if (m.format == 0) {
        m.format = currentFormat_;
    }

    metrics_.push_back(m);
    UpdateSummary(m);
}

void CaptureStatistics::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    metrics_.clear();
    summary_ = StatisticsSummary();
}

StatisticsSummary CaptureStatistics::GetSummary() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return summary_;
}

std::vector<FrameMetrics> CaptureStatistics::GetAllMetrics() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return metrics_;
}

void CaptureStatistics::UpdateSummary(const FrameMetrics &metrics)
{
    summary_.totalFrames++;

    if (metrics.isKeyFrame) {
        summary_.keyFrames++;
    }

    if (summary_.totalFrames == 1) {
        summary_.width = metrics.width;
        summary_.height = metrics.height;
        summary_.dpi = metrics.dpi;
    }

    const double epsilon = 1e-9;

    if (summary_.totalFrames == 1) {
        summary_.avgCaptureMs = metrics.captureMs;
        summary_.avgConvertMs = metrics.convertMs;
        summary_.avgEncodeMs = metrics.encodeMs;
        summary_.avgRenderMs = metrics.renderMs;
        summary_.avgTotalMs = metrics.totalMs;

        summary_.maxCaptureMs = metrics.captureMs;
        summary_.maxConvertMs = metrics.convertMs;
        summary_.maxEncodeMs = metrics.encodeMs;
        summary_.maxRenderMs = metrics.renderMs;
        summary_.maxTotalMs = metrics.totalMs;

        summary_.minCaptureMs = metrics.captureMs;
        summary_.minConvertMs = metrics.convertMs;
        summary_.minEncodeMs = metrics.encodeMs;
        summary_.minRenderMs = metrics.renderMs;
        summary_.minTotalMs = metrics.totalMs;
    } else {
        const double n = static_cast<double>(summary_.totalFrames);
        const double nMinus1 = n - 1.0;

        summary_.avgCaptureMs = (summary_.avgCaptureMs * nMinus1 + metrics.captureMs) / n;
        summary_.avgConvertMs = (summary_.avgConvertMs * nMinus1 + metrics.convertMs) / n;
        summary_.avgEncodeMs = (summary_.avgEncodeMs * nMinus1 + metrics.encodeMs) / n;
        summary_.avgRenderMs = (summary_.avgRenderMs * nMinus1 + metrics.renderMs) / n;
        summary_.avgTotalMs = (summary_.avgTotalMs * nMinus1 + metrics.totalMs) / n;

        summary_.maxCaptureMs = std::max(summary_.maxCaptureMs, metrics.captureMs);
        summary_.maxConvertMs = std::max(summary_.maxConvertMs, metrics.convertMs);
        summary_.maxEncodeMs = std::max(summary_.maxEncodeMs, metrics.encodeMs);
        summary_.maxRenderMs = std::max(summary_.maxRenderMs, metrics.renderMs);
        summary_.maxTotalMs = std::max(summary_.maxTotalMs, metrics.totalMs);

        summary_.minCaptureMs = std::min(summary_.minCaptureMs, metrics.captureMs);
        summary_.minConvertMs = std::min(summary_.minConvertMs, metrics.convertMs);
        summary_.minEncodeMs = std::min(summary_.minEncodeMs, metrics.encodeMs);
        summary_.minRenderMs = std::min(summary_.minRenderMs, metrics.renderMs);
        summary_.minTotalMs = std::min(summary_.minTotalMs, metrics.totalMs);
    }

    const double totalBytes = static_cast<double>(summary_.totalFrames) * summary_.avgEncodedBytes + metrics.encodedBytes;
    summary_.avgEncodedBytes = totalBytes / static_cast<double>(summary_.totalFrames);

    if (metrics_.size() >= 2) {
        const uint64_t firstTimestamp = metrics_[0].timestampUs;
        const uint64_t lastTimestamp = metrics.timestampUs;
        const double durationSeconds = static_cast<double>(lastTimestamp - firstTimestamp) / 1000000.0;

        if (durationSeconds > epsilon) {
            summary_.avgFps = static_cast<double>(metrics_.size()) / durationSeconds;
        }
    }
}

bool CaptureStatistics::ExportToCsv(const std::string &filePath) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::ofstream file(filePath);
    if (!file.is_open()) {
        Log("Failed to open CSV file: " + filePath);
        return false;
    }

    file << "FrameIndex,TimestampUs,Width,Height,DPI,Format,CaptureMs,ConvertMs,EncodeMs,RenderMs,TotalMs,EncodedBytes,IsKeyFrame\n";

    for (const auto &m : metrics_) {
        file << m.frameIndex << ","
             << m.timestampUs << ","
             << m.width << ","
             << m.height << ","
             << m.dpi << ","
             << m.format << ","
             << std::fixed << std::setprecision(3)
             << m.captureMs << ","
             << m.convertMs << ","
             << m.encodeMs << ","
             << m.renderMs << ","
             << m.totalMs << ","
             << m.encodedBytes << ","
             << (m.isKeyFrame ? 1 : 0) << "\n";
    }

    file.close();
    Log("Exported " + std::to_string(metrics_.size()) + " frame metrics to " + filePath);
    return true;
}

bool CaptureStatistics::ExportSummaryToCsv(const std::string &filePath) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::ofstream file(filePath);
    if (!file.is_open()) {
        Log("Failed to open summary CSV file: " + filePath);
        return false;
    }

    file << "Metric,Value\n";
    file << "TotalFrames," << summary_.totalFrames << "\n";
    file << "KeyFrames," << summary_.keyFrames << "\n";
    file << "AvgFPS," << std::fixed << std::setprecision(2) << summary_.avgFps << "\n";
    file << "AvgEncodedBytes," << std::fixed << std::setprecision(0) << summary_.avgEncodedBytes << "\n";
    file << "AvgCaptureMs," << std::fixed << std::setprecision(3) << summary_.avgCaptureMs << "\n";
    file << "AvgConvertMs," << std::fixed << std::setprecision(3) << summary_.avgConvertMs << "\n";
    file << "AvgEncodeMs," << std::fixed << std::setprecision(3) << summary_.avgEncodeMs << "\n";
    file << "AvgRenderMs," << std::fixed << std::setprecision(3) << summary_.avgRenderMs << "\n";
    file << "AvgTotalMs," << std::fixed << std::setprecision(3) << summary_.avgTotalMs << "\n";
    file << "MaxCaptureMs," << std::fixed << std::setprecision(3) << summary_.maxCaptureMs << "\n";
    file << "MaxConvertMs," << std::fixed << std::setprecision(3) << summary_.maxConvertMs << "\n";
    file << "MaxEncodeMs," << std::fixed << std::setprecision(3) << summary_.maxEncodeMs << "\n";
    file << "MaxRenderMs," << std::fixed << std::setprecision(3) << summary_.maxRenderMs << "\n";
    file << "MaxTotalMs," << std::fixed << std::setprecision(3) << summary_.maxTotalMs << "\n";
    file << "MinCaptureMs," << std::fixed << std::setprecision(3) << summary_.minCaptureMs << "\n";
    file << "MinConvertMs," << std::fixed << std::setprecision(3) << summary_.minConvertMs << "\n";
    file << "MinEncodeMs," << std::fixed << std::setprecision(3) << summary_.minEncodeMs << "\n";
    file << "MinRenderMs," << std::fixed << std::setprecision(3) << summary_.minRenderMs << "\n";
    file << "MinTotalMs," << std::fixed << std::setprecision(3) << summary_.minTotalMs << "\n";

    file.close();
    Log("Exported summary statistics to " + filePath);
    return true;
}

std::string CaptureStatistics::GenerateReport() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::stringstream ss;
    ss << "\n========== Capture Statistics Report ==========\n";
    ss << "Total Frames: " << summary_.totalFrames << "\n";
    ss << "Key Frames: " << summary_.keyFrames << "\n";
    ss << "Average FPS: " << std::fixed << std::setprecision(2) << summary_.avgFps << "\n";
    ss << "Average Encoded Bytes: " << std::fixed << std::setprecision(0) << summary_.avgEncodedBytes << "\n";
    ss << "\n--- Timing Breakdown (Average) ---\n";
    ss << "Capture:   " << std::fixed << std::setprecision(3) << summary_.avgCaptureMs << " ms\n";
    ss << "Convert:   " << std::fixed << std::setprecision(3) << summary_.avgConvertMs << " ms\n";
    ss << "Encode:    " << std::fixed << std::setprecision(3) << summary_.avgEncodeMs << " ms\n";
    ss << "Render:    " << std::fixed << std::setprecision(3) << summary_.avgRenderMs << " ms\n";
    ss << "Total:     " << std::fixed << std::setprecision(3) << summary_.avgTotalMs << " ms\n";
    ss << "\n--- Timing Breakdown (Maximum) ---\n";
    ss << "Capture:   " << std::fixed << std::setprecision(3) << summary_.maxCaptureMs << " ms\n";
    ss << "Convert:   " << std::fixed << std::setprecision(3) << summary_.maxConvertMs << " ms\n";
    ss << "Encode:    " << std::fixed << std::setprecision(3) << summary_.maxEncodeMs << " ms\n";
    ss << "Render:    " << std::fixed << std::setprecision(3) << summary_.maxRenderMs << " ms\n";
    ss << "Total:     " << std::fixed << std::setprecision(3) << summary_.maxTotalMs << " ms\n";
    ss << "\n--- Timing Breakdown (Minimum) ---\n";
    ss << "Capture:   " << std::fixed << std::setprecision(3) << summary_.minCaptureMs << " ms\n";
    ss << "Convert:   " << std::fixed << std::setprecision(3) << summary_.minConvertMs << " ms\n";
    ss << "Encode:    " << std::fixed << std::setprecision(3) << summary_.minEncodeMs << " ms\n";
    ss << "Render:    " << std::fixed << std::setprecision(3) << summary_.minRenderMs << " ms\n";
    ss << "Total:     " << std::fixed << std::setprecision(3) << summary_.minTotalMs << " ms\n";
    ss << "=============================================\n";

    return ss.str();
}

void CaptureStatistics::SetResolution(uint32_t width, uint32_t height)
{
    std::lock_guard<std::mutex> lock(mutex_);
    currentWidth_ = width;
    currentHeight_ = height;
}

void CaptureStatistics::SetDpi(uint32_t dpi)
{
    std::lock_guard<std::mutex> lock(mutex_);
    currentDpi_ = dpi;
}

void CaptureStatistics::SetFormat(uint32_t format)
{
    std::lock_guard<std::mutex> lock(mutex_);
    currentFormat_ = format;
}

std::string CaptureStatistics::FormatToString(uint32_t format) const
{
    switch (format) {
        case 87: return "DXGI_FORMAT_B8G8R8A8_UNORM";
        case 28: return "DXGI_FORMAT_R8G8B8A8_UNORM";
        case 88: return "DXGI_FORMAT_B8G8R8X8_UNORM";
        case 42: return "DXGI_FORMAT_NV12";
        default:
            std::stringstream ss;
            ss << "Format_" << format;
            return ss.str();
    }
}
