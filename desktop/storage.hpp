#pragma once

#include <QFile>
#include <QString>
#include "org/document.hpp"

namespace desktop {
inline std::filesystem::path Path(const QString& text) {
#ifdef _WIN32
  return std::filesystem::path(text.toStdWString());
#else
  return std::filesystem::path(text.toStdString());
#endif
}

inline QString DisplayPath(const std::filesystem::path& path) {
#ifdef _WIN32
  return QString::fromStdWString(path.native());
#else
  return QString::fromStdString(path.native());
#endif
}
}  // namespace desktop
