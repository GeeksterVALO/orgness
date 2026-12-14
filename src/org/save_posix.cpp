#include "org/document.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace orgness::org {

SaveResult WriteFileAtomicSimple(const std::filesystem::path& path,
                                 std::string_view content) {
  std::error_code ec;
  const std::filesystem::path parent = path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return {SaveStatus::Error, "cannot create directory: " + ec.message()};
    }
  }

  const std::filesystem::path tmp =
      path.string() + ".orgness.tmp." + std::to_string(::getpid());
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    return {SaveStatus::Error,
            std::string("open failed: ") + std::strerror(errno)};
  }

  size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      const int err = errno;
      ::close(fd);
      ::unlink(tmp.c_str());
      return {SaveStatus::Error,
              std::string("write failed: ") + std::strerror(err)};
    }
    written += static_cast<size_t>(n);
  }

  if (::fsync(fd) != 0) {
    const int err = errno;
    ::close(fd);
    ::unlink(tmp.c_str());
    return {SaveStatus::Error,
            std::string("fsync failed: ") + std::strerror(err)};
  }
  ::close(fd);

  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    const int err = errno;
    ::unlink(tmp.c_str());
    return {SaveStatus::Error,
            std::string("rename failed: ") + std::strerror(err)};
  }
  return {SaveStatus::Ok, ""};
}

}  // namespace orgness::org
