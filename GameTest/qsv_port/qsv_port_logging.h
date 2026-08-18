#pragma once

#include <string>
#include <cstdarg>

// Mirror OBS log level constants for compatibility.
enum QsvPortLogLevel {
    LOG_DEBUG = 0,
    LOG_INFO = 1,
    LOG_WARNING = 2,
    LOG_ERROR = 3,
};

void QsvPortLog(QsvPortLogLevel level, const char *fmt, ...);

// OBS code expects a blog() macro. Map it onto our logger.
#define blog(level, fmt, ...) QsvPortLog(static_cast<QsvPortLogLevel>(level), fmt, __VA_ARGS__)

// Convenience function for string logging
extern void Log(const std::string &message);
