// log.h - plug SN2LAN's logging into the loader's log through Sn2Api.
//
// The standalone mod wrote its own sn2lan.log; as a plugin everything goes to
// the loader's log file with the plugin id attached, so the framework has one
// place to look at.
#pragma once

#include <sn2/sn2.h>

namespace sn2lan {

enum class LogLevel { Debug, Info, Warn, Error };

void logSetApi(const Sn2Api* api);
void logWrite(LogLevel level, const char* fmt, ...);

}  // namespace sn2lan

#define SN2_LOG_DEBUG(...) ::sn2lan::logWrite(::sn2lan::LogLevel::Debug, __VA_ARGS__)
#define SN2_LOG_INFO(...) ::sn2lan::logWrite(::sn2lan::LogLevel::Info, __VA_ARGS__)
#define SN2_LOG_WARN(...) ::sn2lan::logWrite(::sn2lan::LogLevel::Warn, __VA_ARGS__)
#define SN2_LOG_ERROR(...) ::sn2lan::logWrite(::sn2lan::LogLevel::Error, __VA_ARGS__)
