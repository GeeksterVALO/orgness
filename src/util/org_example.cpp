#include "util/babel.hpp"

namespace orgness::util {

std::string EscapeOrgExampleBody(std::string_view text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.remove_suffix(1);
  }
  std::string out;
  while (!text.empty()) {
    const auto nl = text.find('\n');
    auto line = text.substr(0, nl);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const auto first = line.find_first_not_of(" \t");
    if (first != std::string_view::npos) {
      auto rest = line.substr(first);
      auto stars = rest.find_first_not_of('*');
      if (rest.starts_with("#+") || rest.starts_with(",#+") ||
          rest.starts_with(",*") || stars == std::string_view::npos ||
          (stars > 0 && rest[stars] == ' ')) {
        out.append(line.substr(0, first));
        out.push_back(',');
        line = rest;
      }
    }
    out.append(line);
    if (nl == std::string_view::npos) break;
    out.push_back('\n');
    text.remove_prefix(nl + 1);
  }
  return out;
}

}  // namespace orgness::util
