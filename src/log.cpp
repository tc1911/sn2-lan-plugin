#include "log.h"

#include <cstdarg>
#include <cstdio>

namespace sn2lan {
namespace {

const Sn2Api* g_api = nullptr;

}  // namespace

void logSetApi(const Sn2Api* api) {
    g_api = api;
}

void logWrite(LogLevel level, const char* fmt, ...) {
    if (g_api == nullptr || g_api->log == nullptr || fmt == nullptr) {
        return;
    }
    char message[2048];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    int sn2_level = SN2_LOG_INFO;
    switch (level) {
        case LogLevel::Debug:
            sn2_level = SN2_LOG_DEBUG;
            break;
        case LogLevel::Info:
            sn2_level = SN2_LOG_INFO;
            break;
        case LogLevel::Warn:
            sn2_level = SN2_LOG_WARN;
            break;
        case LogLevel::Error:
            sn2_level = SN2_LOG_ERROR;
            break;
    }
    g_api->log(sn2_level, message);
}

}  // namespace sn2lan
