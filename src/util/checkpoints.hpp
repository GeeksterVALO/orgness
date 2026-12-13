#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace orgness::util {

struct CheckpointMeta {
  std::string id;
  std::string rel_path;
  bool existed_before = false;
  std::string sha256_before;
  std::string sha256_after;
  std::string timestamp;
};

struct RevertResult {
  enum class Status {
    Ok,
    Conflict,
    Missing,
    Error,
  };
  Status status = Status::Error;
  std::string rel_path;
  std::string message;
};

std::string Sha256Hex(std::string_view data);

std::filesystem::path CheckpointsDirForSession(
    const std::filesystem::path& session_path);

// Saves a pre-edit filesystem snapshot under <session>.artifacts/checkpoints/<id>/.
// Returns the generated checkpoint ID on success.
std::optional<std::string> SaveFileCheckpoint(
    const std::filesystem::path& session_path,
    std::string_view rel_path,
    bool existed_before,
    std::string_view before_bytes,
    std::string_view after_bytes,
    std::string* error_out = nullptr);

std::optional<CheckpointMeta> LoadFileCheckpointMeta(
    const std::filesystem::path& session_path,
    std::string_view checkpoint_id);

// Reverts a saved checkpoint inside workspace_dir. When force=false, verifies
// the current file hash matches sha256_after and returns Status::Conflict if
// the user modified the file manually since the model edited it.
RevertResult RevertFileCheckpoint(const std::filesystem::path& session_path,
                                  const std::filesystem::path& workspace_dir,
                                  std::string_view checkpoint_id,
                                  bool force = false);

}  // namespace orgness::util
