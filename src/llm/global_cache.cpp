#include "llm/global_config.hpp"
#include "util/log.hpp"

#include <fstream>
#include <sstream>

namespace orgness::llm {

GlobalConfig LoadGlobalConfig(const std::filesystem::path& path) {
  GlobalConfig empty;
  empty.source_path = path;
  if (path.empty()) {
    return empty;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return empty;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    util::Log().warn("config.org unreadable path='{}'", path.string());
    return empty;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ParseGlobalConfig(ss.str(), path);
}

GlobalConfigCache::GlobalConfigCache(std::filesystem::path path)
    : path_(std::move(path)) {
  cached_.source_path = path_;
}

GlobalConfig GlobalConfigCache::Get() {
  const std::lock_guard<std::mutex> lock(mu_);
  std::error_code ec;
  const bool exists = !path_.empty() && std::filesystem::is_regular_file(path_, ec) && !ec;
  std::filesystem::file_time_type mtime{};
  uintmax_t fsize = 0;
  if (exists) {
    mtime = std::filesystem::last_write_time(path_, ec);
    if (ec) {
      mtime = {};
      ec.clear();
    }
    fsize = std::filesystem::file_size(path_, ec);
    if (ec) {
      fsize = 0;
      ec.clear();
    }
  }
  if (initialized_ && exists == existed_ &&
      (!exists || (mtime == mtime_ && fsize == file_size_))) {
    return cached_;
  }
  initialized_ = true;
  existed_ = exists;
  mtime_ = mtime;
  file_size_ = fsize;
  if (!exists) {
    cached_ = GlobalConfig{};
    cached_.source_path = path_;
  } else {
    cached_ = LoadGlobalConfig(path_);
    util::Log().debug("global config reloaded path='{}' profiles={} hooks={} mcp={}",
                      path_.string(), cached_.profiles.size(),
                      cached_.hooks.size(), cached_.mcp_servers.size());
  }
  return cached_;
}

void GlobalConfigCache::Invalidate() {
  const std::lock_guard<std::mutex> lock(mu_);
  initialized_ = false;
}

}  // namespace orgness::llm
