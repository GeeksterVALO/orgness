#pragma once

#include <spdlog/logger.h>

namespace orgness::util {

// Initializes the process-wide journald logger (SYSLOG_IDENTIFIER=orgness).
// Level defaults to debug and can be overridden with ORGNESS_LOG
// (trace|debug|info|warn|error|critical|off).
void InitLogging();

// Returns the active logger (defaults to a silent null sink when InitLogging()
// has not been called, e.g. inside unit tests).
spdlog::logger& Log();

}  // namespace orgness::util
