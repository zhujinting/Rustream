#include "qsv_port_logging.h"

#include <cstdio>
#include <vector>
#include <cstdarg>

// Log function defined in GameTest.cpp
void Log(const std::string &message);

namespace {
std::string LevelToTag(QsvPortLogLevel level)
{
	switch (level) {
	case LOG_ERROR:
		return "[QSV][ERR] ";
	case LOG_WARNING:
		return "[QSV][WRN] ";
	case LOG_INFO:
		return "[QSV][INF] ";
	case LOG_DEBUG:
	default:
		return "[QSV][DBG] ";
	}
}
}

void QsvPortLog(QsvPortLogLevel level, const char *fmt, ...)
{
	if (!fmt) {
		return;
	}

	std::vector<char> buffer(512);
	va_list args;
	va_start(args, fmt);
	int needed = std::vsnprintf(buffer.data(), buffer.size(), fmt, args);
	va_end(args);

	if (needed < 0) {
		Log(LevelToTag(level) + "Logging error");
		return;
	}

	if (static_cast<size_t>(needed) >= buffer.size()) {
		buffer.resize(static_cast<size_t>(needed) + 1);
		va_list args2;
		va_start(args2, fmt);
		std::vsnprintf(buffer.data(), buffer.size(), fmt, args2);
		va_end(args2);
	}

	Log(LevelToTag(level) + std::string(buffer.data()));
}
