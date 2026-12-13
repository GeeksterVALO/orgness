#pragma once

#include <filesystem>
#include <string>

#include "org/document.hpp"

namespace orgness::ui {

struct ViewerOptions {
  std::filesystem::path file_path;
  std::string display_name;
  bool use_kitty = true;
  bool debug_keys = false;
};

int RunViewer(org::OrgDocument& doc, const ViewerOptions& options);

}  // namespace orgness::ui
