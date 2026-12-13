#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::llm {

enum class SandboxMode {
  None,
  Workspace,
  WorkspaceOffline,
};

SandboxMode ParseSandboxMode(std::string_view value);

bool IsBubblewrapAvailable(std::filesystem::path* out_path = nullptr);

// Builds an execv-compatible argv vector invoking bubblewrap (bwrap) with
// read-only root, read-write workspace bind, isolated /tmp, masked secret dirs
// (~/.ssh, ~/.gnupg, ~/.password-store), and optional --unshare-net.
std::vector<std::string> BuildBwrapArgv(
    SandboxMode mode,
    const std::filesystem::path& workspace_dir,
    const std::string& command,
    const std::filesystem::path& bwrap_path = "/usr/bin/bwrap");

}  // namespace orgness::llm
