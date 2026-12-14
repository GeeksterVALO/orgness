#include "llm/global_config.hpp"

#include "org/document.hpp"
#include "org/parser.hpp"
#include <cstdlib>
#include <sstream>

namespace orgness::llm {

namespace {

std::string_view TrimWs(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

std::optional<std::string_view> LookupKv(
    const std::vector<std::pair<std::string, std::string>>& kvs,
    std::string_view key) {
  for (auto it = kvs.rbegin(); it != kvs.rend(); ++it) {
    if (org::EqualsIgnoreCaseAscii(it->first, key)) {
      const std::string_view trimmed = TrimWs(it->second);
      if (!trimmed.empty()) {
        return trimmed;
      }
      return std::nullopt;
    }
  }
  return std::nullopt;
}

void CollectBodyLines(std::string_view body, std::vector<std::string>& out) {
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    const std::string_view line = TrimWs(body.substr(pos, end - pos));
    if (!line.empty() && !line.starts_with('#')) {
      out.emplace_back(line);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
}

void CollectChildEntries(const org::OrgDocument& doc,
                         const org::OrgNode& section,
                         std::vector<ConfigEntry>& out) {
  for (const auto& cid : section.children) {
    const org::OrgNode* child = doc.Find(cid);
    if (!child || org::HasTag(*child, "noexport")) {
      continue;
    }
    const std::string_view name = TrimWs(child->title);
    if (name.empty()) {
      continue;
    }
    ConfigEntry entry;
    entry.name.assign(name);
    entry.properties = child->properties;
    entry.body = child->body;
    out.push_back(std::move(entry));
  }
}

}  // namespace

std::optional<std::string_view> ConfigEntry::Get(std::string_view key) const {
  return LookupKv(properties, key);
}

std::optional<std::string_view> GlobalConfig::GetDefault(
    std::string_view key) const {
  return LookupKv(defaults, key);
}

std::optional<std::string_view> GlobalConfig::GetWebSearchProp(
    std::string_view key) const {
  return LookupKv(web_search_props, key);
}

const ConfigEntry* GlobalConfig::FindProfile(std::string_view name) const {
  const std::string_view target = TrimWs(name);
  if (target.empty()) {
    return nullptr;
  }
  for (const auto& p : profiles) {
    if (org::EqualsIgnoreCaseAscii(p.name, target)) {
      return &p;
    }
  }
  return nullptr;
}

std::filesystem::path DefaultGlobalConfigPath() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return std::filesystem::path(xdg) / "orgness" / "config.org";
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::filesystem::path(home) / ".config" / "orgness" / "config.org";
  }
  return std::filesystem::path(".config") / "orgness" / "config.org";
}

GlobalConfig ParseGlobalConfig(std::string_view org_source,
                               const std::filesystem::path& source_path) {
  GlobalConfig cfg;
  cfg.source_path = source_path;
  cfg.loaded = true;
  const org::OrgDocument doc = org::ParseOrg(org_source);
  cfg.defaults = doc.file_keywords;

  for (const auto& rid : doc.root_ids) {
    const org::OrgNode* root = doc.Find(rid);
    if (!root || org::HasTag(*root, "noexport")) {
      continue;
    }
    const std::string_view title = TrimWs(root->title);
    if (org::EqualsIgnoreCaseAscii(title, "Profiles")) {
      CollectChildEntries(doc, *root, cfg.profiles);
    } else if (org::EqualsIgnoreCaseAscii(title, "Permissions")) {
      CollectBodyLines(root->body, cfg.permission_lines);
      for (const auto& cid : root->children) {
        if (const org::OrgNode* child = doc.Find(cid);
            child && !org::HasTag(*child, "noexport")) {
          CollectBodyLines(child->body, cfg.permission_lines);
        }
      }
    } else if (org::EqualsIgnoreCaseAscii(title, "WebSearch")) {
      cfg.web_search_props = root->properties;
    } else if (org::EqualsIgnoreCaseAscii(title, "Hooks")) {
      CollectChildEntries(doc, *root, cfg.hooks);
    } else if (org::EqualsIgnoreCaseAscii(title, "MCP")) {
      CollectChildEntries(doc, *root, cfg.mcp_servers);
    }
  }
  return cfg;
}


}  // namespace orgness::llm
