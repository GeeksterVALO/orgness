#include "storage.hpp"
#include <QDir>
#include <QFileInfo>
#include <QSaveFile>

namespace orgness::org {

SaveResult WriteFileAtomicSimple(const std::filesystem::path& path, std::string_view content) {
  const auto name = desktop::DisplayPath(path);
  if (!QDir().mkpath(QFileInfo(name).absolutePath())) {
    return {SaveStatus::Error, "Cannot create parent directory"};
  }
  QSaveFile file(name);
  if (!file.open(QIODevice::WriteOnly) ||
      file.write(content.data(), qint64(content.size())) != qint64(content.size()) ||
      !file.commit()) {
    return {SaveStatus::Error, file.errorString().toStdString()};
  }
  return {SaveStatus::Ok, {}};
}
}  // namespace orgness::org
