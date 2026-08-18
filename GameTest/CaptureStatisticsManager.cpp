#include "CaptureStatisticsManager.h"

#include <iomanip>
#include <sstream>
#include <chrono>

extern void Log(const std::string &message);
extern std::string PathToUtf8(const std::filesystem::path &path);
extern std::wstring GenerateTimestampedFilename(const std::wstring &baseName, const std::wstring &extension, 
                                                 uint32_t width = 0, uint32_t height = 0, uint32_t dpi = 0);

CaptureStatisticsManager::CaptureStatisticsManager()
    : frameStarted_(false)
    , captureRecorded_(false)
    , convertRecorded_(false)
    , encodeRecorded_(false)
    , renderRecorded_(false)
    , decodeRecorded_(false)
{
}

CaptureStatisticsManager::~CaptureStatisticsManager()
{
}

void CaptureStatisticsManager::StartFrame()
{
    frameStart_ = Clock::now();
    captureStart_ = frameStart_;
    convertStart_ = frameStart_;
    encodeStart_ = frameStart_;
    renderStart_ = frameStart_;
    decodeStart_ = frameStart_;

    currentTimings_ = FrameStageTimings{};
    currentMetrics_ = FrameMetrics{};

    frameStarted_ = true;
    captureRecorded_ = false;
    convertRecorded_ = false;
    encodeRecorded_ = false;
    renderRecorded_ = false;
    decodeRecorded_ = false;
}

void CaptureStatisticsManager::RecordCaptureStage()
{
    if (!frameStarted_ || captureRecorded_)
        return;

    currentTimings_.captureMs = DurationMs(captureStart_, Clock::now());
    captureRecorded_ = true;
}

void CaptureStatisticsManager::RecordConvertStage()
{
    if (!frameStarted_ || convertRecorded_)
        return;

    currentTimings_.convertMs = DurationMs(convertStart_, Clock::now());
    convertRecorded_ = true;
}

void CaptureStatisticsManager::RecordEncodeStage()
{
    if (!frameStarted_ || encodeRecorded_)
        return;

    currentTimings_.encodeMs = DurationMs(encodeStart_, Clock::now());
    encodeRecorded_ = true;
}

void CaptureStatisticsManager::RecordRenderStage()
{
    if (!frameStarted_ || renderRecorded_)
        return;

    currentTimings_.renderMs = DurationMs(renderStart_, Clock::now());
    renderRecorded_ = true;
}

void CaptureStatisticsManager::RecordDecodeStage()
{
    if (!frameStarted_ || decodeRecorded_)
        return;

    currentTimings_.decodeMs = DurationMs(decodeStart_, Clock::now());
    decodeRecorded_ = true;
}

void CaptureStatisticsManager::EndFrame()
{
    if (!frameStarted_)
        return;

    currentTimings_.totalMs = DurationMs(frameStart_, Clock::now());

    currentMetrics_.captureMs = currentTimings_.captureMs;
    currentMetrics_.convertMs = currentTimings_.convertMs;
    currentMetrics_.encodeMs = currentTimings_.encodeMs;
    currentMetrics_.renderMs = currentTimings_.renderMs;
    currentMetrics_.totalMs = currentTimings_.totalMs;

    captureStats_.RecordFrame(currentMetrics_);

    frameStarted_ = false;
}

void CaptureStatisticsManager::SetFrameIndex(uint64_t frameIndex)
{
    currentMetrics_.frameIndex = frameIndex;
}

void CaptureStatisticsManager::SetTimestamp(uint64_t timestampUs)
{
    currentMetrics_.timestampUs = timestampUs;
}

void CaptureStatisticsManager::SetEncodedBytes(size_t bytes)
{
    currentMetrics_.encodedBytes = bytes;
}

void CaptureStatisticsManager::SetKeyFrame(bool isKey)
{
    currentMetrics_.isKeyFrame = isKey;
}

void CaptureStatisticsManager::SetFrameProperties(uint32_t width, uint32_t height, uint32_t format)
{
    currentMetrics_.width = width;
    currentMetrics_.height = height;
    currentMetrics_.format = format;
}

void CaptureStatisticsManager::LogFrameTimings(const std::string &prefix)
{
    std::stringstream timingLog;
    timingLog << std::fixed << std::setprecision(3) << prefix << " capture=" << currentTimings_.captureMs << "ms convert="
              << currentTimings_.convertMs << "ms encode=" << currentTimings_.encodeMs << "ms decode=" << currentTimings_.decodeMs
              << "ms render=" << currentTimings_.renderMs << "ms total=" << currentTimings_.totalMs << "ms";

    if (currentMetrics_.frameIndex > 0) {
        timingLog << " frame=" << currentMetrics_.frameIndex << " bytes=" << currentMetrics_.encodedBytes;
    } else {
        timingLog << " frame=n/a bytes=0";
    }

    timingLog << " (decode stage pending external consumer)";
    Log(timingLog.str());
}

bool CaptureStatisticsManager::ExportMetrics(const std::filesystem::path &filePath) const
{
    return captureStats_.ExportToCsv(PathToUtf8(filePath));
}

bool CaptureStatisticsManager::ExportSummary(const std::filesystem::path &filePath) const
{
    return captureStats_.ExportSummaryToCsv(PathToUtf8(filePath));
}

std::string CaptureStatisticsManager::GenerateReport() const
{
    return captureStats_.GenerateReport();
}

void CaptureStatisticsManager::CleanupAndExport(const std::filesystem::path &outputDir)
{
    auto summary = captureStats_.GetSummary();
    if (summary.totalFrames > 0) {
        Log(captureStats_.GenerateReport());

        std::filesystem::path csvPath = outputDir / PathToUtf8(GenerateTimestampedFilename(L"capture_metrics", L"csv", 
                                                                                              summary.width, summary.height, summary.dpi));
        std::filesystem::path summaryPath = outputDir / PathToUtf8(GenerateTimestampedFilename(L"capture_summary", L"csv", 
                                                                                                  summary.width, summary.height, summary.dpi));

        captureStats_.ExportToCsv(PathToUtf8(csvPath));
        captureStats_.ExportSummaryToCsv(PathToUtf8(summaryPath));
    }
}
