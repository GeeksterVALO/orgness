#include "storage.hpp"
#include "util/log.hpp"
#include "util/file_kind.hpp"
#include <QMimeDatabase>
#include <spdlog/sinks/null_sink.h>

namespace orgness::util {
spdlog::logger& Log() {
  // Desktop errors are presented by the UI. Never log the prompt or key command.
  static spdlog::logger logger("desktop", std::make_shared<spdlog::sinks::null_sink_mt>());
  return logger;
}
std::string DetectMimeFromBytes(std::string_view bytes) {
  return QMimeDatabase()
      .mimeTypeForData(QByteArray::fromRawData(bytes.data(), qsizetype(bytes.size())))
      .name()
      .toStdString();
}
std::string DetectFileMime(const std::filesystem::path& path) {
  return QMimeDatabase()
      .mimeTypeForFile(desktop::DisplayPath(path), QMimeDatabase::MatchContent)
      .name()
      .toStdString();
}
}  // namespace orgness::util
