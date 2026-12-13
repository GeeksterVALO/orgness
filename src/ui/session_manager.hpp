#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "llm/global_config.hpp"

namespace orgness::ui {

struct RecentSessionEntry {
  std::filesystem::path path;
  std::string title;
  std::string cwd;
  std::string last_opened;
};

struct SessionTemplate {
  std::string name;
  std::string description;
  std::filesystem::path path;  // Empty for built-in template.
  std::string content;
};

struct CrossSessionHit {
  std::filesystem::path file_path;
  std::string file_title;
  std::string node_id;
  std::string heading;
  std::string snippet;
};

std::filesystem::path DefaultRecentSessionsPath();
std::filesystem::path DefaultTemplatesDir();
std::filesystem::path ResolveSessionsDir(const llm::GlobalConfig& cfg);

std::vector<RecentSessionEntry> LoadRecentSessions(
    const std::filesystem::path& recent_path = DefaultRecentSessionsPath(),
    bool include_missing = false);

bool RecordRecentSession(
    const std::filesystem::path& session_path,
    std::string_view title,
    std::string_view cwd,
    const std::filesystem::path& recent_path = DefaultRecentSessionsPath());

std::vector<RecentSessionEntry> ListAllSessions(
    const std::filesystem::path& sessions_dir,
    const std::filesystem::path& recent_path = DefaultRecentSessionsPath());

std::vector<SessionTemplate> DiscoverSessionTemplates(
    const std::filesystem::path& templates_dir = DefaultTemplatesDir());

std::string ExpandSessionTemplate(std::string_view content,
                                  std::string_view title,
                                  std::string_view cwd,
                                  std::string_view date_str);

bool CreateSessionFromTemplate(const SessionTemplate& tpl,
                               const std::filesystem::path& dest_dir,
                               std::string_view title,
                               std::string_view cwd,
                               std::string_view default_profile,
                               std::filesystem::path& out_path,
                               std::string* error_out = nullptr);

std::vector<CrossSessionHit> SearchAcrossSessions(
    std::string_view query,
    const std::vector<std::filesystem::path>& session_files,
    size_t max_hits = 50);

}  // namespace orgness::ui
