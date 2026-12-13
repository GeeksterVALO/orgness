#pragma once

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace orgness::llm {

struct ConfigEntry {
  std::string name;
  std::vector<std::pair<std::string, std::string>> properties;
  std::string body;

  std::optional<std::string_view> Get(std::string_view key) const;
};

struct GlobalConfig {
  std::filesystem::path source_path;
  bool loaded = false;
  std::vector<std::pair<std::string, std::string>> defaults;
  std::vector<ConfigEntry> profiles;
  std::vector<std::string> permission_lines;
  std::vector<std::pair<std::string, std::string>> web_search_props;
  std::vector<ConfigEntry> hooks;
  std::vector<ConfigEntry> mcp_servers;

  std::optional<std::string_view> GetDefault(std::string_view key) const;
  std::optional<std::string_view> GetWebSearchProp(std::string_view key) const;
  const ConfigEntry* FindProfile(std::string_view name) const;
};

// Returns $XDG_CONFIG_HOME/orgness/config.org (fallback ~/.config/orgness/config.org).
std::filesystem::path DefaultGlobalConfigPath();

// Parses global configuration from an Org document string.
GlobalConfig ParseGlobalConfig(std::string_view org_source,
                               const std::filesystem::path& source_path = {});

// Loads global configuration from disk. Returns loaded=false if missing or unreadable.
GlobalConfig LoadGlobalConfig(
    const std::filesystem::path& path = DefaultGlobalConfigPath());

// Caches GlobalConfig and hot-reloads automatically when the file's mtime/size changes.
class GlobalConfigCache {
 public:
  explicit GlobalConfigCache(
      std::filesystem::path path = DefaultGlobalConfigPath());

  const std::filesystem::path& Path() const { return path_; }
  GlobalConfig Get();
  void Invalidate();

 private:
  std::filesystem::path path_;
  mutable std::mutex mu_;
  bool initialized_ = false;
  bool existed_ = false;
  std::filesystem::file_time_type mtime_{};
  uintmax_t file_size_ = 0;
  GlobalConfig cached_;
};

}  // namespace orgness::llm
