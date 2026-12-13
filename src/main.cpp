#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include "llm/global_config.hpp"
#include "org/parser.hpp"
#include "ui/viewer_app.hpp"
#include "util/log.hpp"

namespace {

void PrintUsage(std::ostream& out) {
  out << "usage: orgness [file.org] [--no-kitty] [--debug-keys] [--help]\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path file_path;
  orgness::ui::ViewerOptions options;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      PrintUsage(std::cout);
      return 0;
    }

    if (arg == "--no-kitty") {
      options.use_kitty = false;
      continue;
    }

    if (arg == "--debug-keys") {
      options.debug_keys = true;
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      std::cerr << "unknown option: " << arg << "\n";
      PrintUsage(std::cerr);
      return 1;
    }

    if (!file_path.empty()) {
      std::cerr << "unexpected argument: " << arg << "\n";
      PrintUsage(std::cerr);
      return 1;
    }
    file_path = arg;
  }

  if (file_path.empty()) {
    const std::filesystem::path demo = "examples/demo.org";
    if (!std::filesystem::exists(demo)) {
      PrintUsage(std::cerr);
      return 1;
    }
    file_path = demo;
  }

  orgness::org::OrgDocument doc;
  std::error_code exists_ec;
  if (!std::filesystem::exists(file_path, exists_ec) && !exists_ec) {
    std::error_code cwd_ec;
    const auto pwd = std::filesystem::current_path(cwd_ec);
    std::string init;
    if (!cwd_ec && !pwd.empty()) {
      init += "#+CWD: " + pwd.string() + "\n";
    }
    const auto gcfg = orgness::llm::LoadGlobalConfig();
    if (const auto prof = gcfg.GetDefault("PROFILE"); prof && !prof->empty()) {
      init += "#+PROFILE: " + std::string(*prof) + "\n";
    }
    doc = orgness::org::ParseOrg(init);
  } else {
    auto parsed = orgness::org::ParseOrgFile(file_path);
    if (!parsed.document.has_value()) {
      std::cerr << parsed.error << "\n";
      return 1;
    }
    doc = std::move(*parsed.document);
  }

  options.file_path = file_path;
  options.display_name = file_path.filename().string();

  if (options.display_name.empty()) {
    options.display_name = file_path.string();
  }

  orgness::util::InitLogging();
  const char* term = std::getenv("TERM");
  const char* tmux = std::getenv("TMUX");
  orgness::util::Log().info(
      "startup file='{}' kitty={} term='{}' tmux={}", file_path.string(),
      options.use_kitty, term ? term : "", (tmux && tmux[0] != '\0'));

  const int rc = orgness::ui::RunViewer(doc, options);
  orgness::util::Log().info("exit rc={}", rc);
  return rc;
}
