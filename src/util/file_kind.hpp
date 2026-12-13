#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace orgness::util {

enum class FileKind {
  Missing,
  Directory,
  Text,
  Image,
  Video,
  Other,
};

struct FileLinkSpec {
  std::string path_part;
  int line = 0;    // 1-based; 0 when absent.
  int column = 0;  // 1-based; 0 when absent.
  std::string search;
};

struct FileProbeResult {
  FileKind kind = FileKind::Missing;
  std::filesystem::path path;
  std::string mime;
  int line = 0;
  int column = 0;
  std::string search;
};

// Splits an Org file link target into its path portion (without leading
// "file:") and optional trailing "::line", "::line:col", or "::search" anchor.
FileLinkSpec ParseFileLinkTarget(std::string_view file_target);

// Resolves an Org file link target (with or without leading "file:" and
// optional "::anchor") relative to base_dir, expanding "~" and normalizing
// lexical segments.
std::filesystem::path ResolveFileLinkPath(std::string_view file_target,
                                          const std::filesystem::path& base_dir);

FileKind ClassifyMimeType(std::string_view mime);
std::string DetectMimeFromBytes(std::string_view bytes);
std::string_view MediaExtensionForMime(std::string_view mime);

// Detects the file type by reading its magic bytes via libmagic (like `file`),
// following symbolic links. For relative targets missing under base_dir, retries
// under fallback_dir when non-empty.
FileProbeResult ProbeFileLink(std::string_view file_target,
                              const std::filesystem::path& base_dir,
                              const std::filesystem::path& fallback_dir = {});

// Returns the 1-based line number of the first line in path containing needle
// (preferring an exact match, otherwise falling back to ASCII case-insensitive),
// capped at max_bytes read. Returns 0 when not found or unreadable.
int FindTextAnchorLine(const std::filesystem::path& path,
                       std::string_view needle,
                       size_t max_bytes = 8 * 1024 * 1024);

// Splits editor_spec into argv tokens (falling back to "nano" when empty) and
// formats optional 1-based line/column jump flags for the detected editor.
std::vector<std::string> BuildEditorCommand(const std::filesystem::path& path,
                                            std::string_view editor_spec,
                                            int line = 0,
                                            int column = 0);
std::vector<std::string> BuildEditorCommand(const std::filesystem::path& path,
                                            int line = 0,
                                            int column = 0);

}  // namespace orgness::util
