#include "llm/sandbox.hpp"

#include "org/document.hpp"

#include <cstdlib>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace orgness::llm {

namespace {

namespace fs = std::filesystem;

bool PathIsAncestorOrEqual(const fs::path& ancestor, const fs::path& child) {
  std::error_code ec1, ec2;
  const fs::path a = fs::weakly_canonical(ancestor, ec1);
  const fs::path c = fs::weakly_canonical(child, ec2);
  const std::string as = (ec1 ? ancestor.lexically_normal() : a).generic_string();
  const std::string cs = (ec2 ? child.lexically_normal() : c).generic_string();
  if (as == cs) {
    return true;
  }
  return cs.size() > as.size() && cs.starts_with(as) && cs[as.size()] == '/';
}

}  // namespace

SandboxMode ParseSandboxMode(std::string_view value) {
  if (org::EqualsIgnoreCaseAscii(value, "workspace")) {
    return SandboxMode::Workspace;
  }
  if (org::EqualsIgnoreCaseAscii(value, "workspace-offline")) {
    return SandboxMode::WorkspaceOffline;
  }
  return SandboxMode::None;
}

bool IsBubblewrapAvailable(fs::path* out_path) {
#ifdef _WIN32
  (void)out_path;
#else
  static constexpr const char* kCandidates[] = {
      "/usr/bin/bwrap",
      "/bin/bwrap",
      "/usr/local/bin/bwrap",
  };
  for (const char* p : kCandidates) {
    if (::access(p, X_OK) == 0) {
      if (out_path) {
        *out_path = p;
      }
      return true;
    }
  }
#endif
  return false;
}

std::vector<std::string> BuildBwrapArgv(SandboxMode mode,
                                        const fs::path& workspace_dir,
                                        const std::string& command,
                                        const fs::path& bwrap_path) {
  if (mode == SandboxMode::None) {
    return {"/bin/sh", "-c", command};
  }
  std::error_code ec;
  const fs::path ws_canon = fs::weakly_canonical(workspace_dir, ec);
  const fs::path ws = ec ? workspace_dir.lexically_normal() : ws_canon;
  const std::string ws_str = ws.string();

  std::vector<std::string> argv = {
      bwrap_path.string(),
      "--die-with-parent",
      "--new-session",
      "--ro-bind",
      "/",
      "/",
      "--dev",
      "/dev",
      "--proc",
      "/proc",
      "--tmpfs",
      "/tmp",
      "--bind",
      ws_str,
      ws_str,
  };

  // Mask sensitive credential directories unless workspace itself lives inside them.
  if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
    const fs::path h(home);
    const fs::path secret_dirs[] = {
        h / ".ssh",
        h / ".gnupg",
        h / ".password-store",
    };
    for (const auto& sdir : secret_dirs) {
      std::error_code sec;
      if (fs::is_directory(sdir, sec) && !sec &&
          !PathIsAncestorOrEqual(sdir, ws)) {
        argv.emplace_back("--tmpfs");
        argv.emplace_back(sdir.string());
      }
    }
  }

  if (mode == SandboxMode::WorkspaceOffline) {
    argv.emplace_back("--unshare-net");
  }
  argv.emplace_back("--chdir");
  argv.emplace_back(ws_str);
  argv.emplace_back("--");
  argv.emplace_back("/bin/sh");
  argv.emplace_back("-c");
  argv.emplace_back(command);
  return argv;
}

}  // namespace orgness::llm
