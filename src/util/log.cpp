#include "util/log.hpp"

#include <spdlog/sinks/null_sink.h>
#include <spdlog/sinks/systemd_sink.h>
#include <spdlog/spdlog.h>

#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>

namespace orgness::util {

namespace {

std::mutex g_log_mu;
std::shared_ptr<spdlog::logger> g_logger;

spdlog::level::level_enum ResolveEnvLevel() {
  const char* raw = std::getenv("ORGNESS_LOG");
  if (!raw || raw[0] == '\0') {
    return spdlog::level::debug;
  }
  return spdlog::level::from_str(std::string(raw));
}

}  // namespace

void InitLogging() {
  const std::lock_guard<std::mutex> lock(g_log_mu);
  auto sink = std::make_shared<spdlog::sinks::systemd_sink_mt>(
      "orgness", /*enable_formatting=*/false);
  auto logger = std::make_shared<spdlog::logger>("orgness", std::move(sink));
  const auto lvl = ResolveEnvLevel();
  logger->set_level(lvl);
  logger->flush_on(spdlog::level::debug);
  g_logger = std::move(logger);
  spdlog::set_default_logger(g_logger);
}

spdlog::logger& Log() {
  const std::lock_guard<std::mutex> lock(g_log_mu);
  if (!g_logger) {
    auto sink = std::make_shared<spdlog::sinks::null_sink_mt>();
    g_logger = std::make_shared<spdlog::logger>("orgness", std::move(sink));
    g_logger->set_level(spdlog::level::off);
  }
  return *g_logger;
}

}  // namespace orgness::util
