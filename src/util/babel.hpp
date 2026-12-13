#pragma once

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace orgness::util {

enum class BabelResultsMode {
  Replace,
  Raw,
  File,
  Silent,
};

struct BabelHeaderArgs {
  std::string file;
  std::string dir;
  std::string db;
  BabelResultsMode mode = BabelResultsMode::Replace;
  int timeout_sec = 30;
};

struct BabelRequest {
  std::string language;
  std::string header_args;
  std::string code;  // Already comma-unescaped (block mode).
  std::filesystem::path session_path;
  std::filesystem::path working_dir;

  BabelRequest() = default;
  BabelRequest(std::string lang,
               std::string hdr,
               std::string src,
               std::filesystem::path session,
               std::filesystem::path work = {})
      : language(std::move(lang)),
        header_args(std::move(hdr)),
        code(std::move(src)),
        session_path(std::move(session)),
        working_dir(std::move(work)) {}
};

struct BabelOutcome {
  bool supported = true;
  bool cancelled = false;
  bool timed_out = false;
  bool modify_document = false;
  int exit_code = 0;
  std::string formatted_result;  // Empty removes an existing #+RESULTS: block.
  std::string notice;
};

bool IsBabelLanguageSupported(std::string_view language);
BabelHeaderArgs ParseBabelHeaderArgs(std::string_view raw_args);
std::string EscapeOrgExampleBody(std::string_view text);
BabelOutcome RunBabelBlock(const BabelRequest& req,
                           const std::atomic<bool>& cancel_flag);

// Inserts, replaces, or (when formatted_result is empty) removes the #+RESULTS:
// element immediately following the targeted #+begin_src ... #+end_src block in
// raw_body. Returns std::nullopt if the block can no longer be matched.
std::optional<std::string> UpsertBabelResultInBody(
    std::string_view raw_body,
    size_t expected_block_index,
    std::string_view expected_unescaped_code,
    std::string_view formatted_result);

}  // namespace orgness::util
