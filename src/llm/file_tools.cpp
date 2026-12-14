#include "llm/tools.hpp"
#include "llm/bg_process.hpp"
#include "llm/sandbox.hpp"
#include "util/checkpoints.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#ifdef _WIN32
#include "util/windows_process.hpp"
#else
#include <fcntl.h>
#endif
#include <filesystem>
#include <fstream>
#include <optional>
#ifndef _WIN32
#include <poll.h>
#endif
#include <regex>
#ifndef _WIN32
#include <signal.h>
#endif
#include <sstream>
#include <string>
#include <string_view>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <vector>

namespace orgness::llm {

namespace {

namespace fs = std::filesystem;

constexpr int kDefaultReadLines = 400;
constexpr int kMaxReadLines = 400;
constexpr size_t kMaxReadOutputBytes = 32 * 1024;
constexpr size_t kMaxWriteBytes = 2 * 1024 * 1024;
constexpr size_t kMaxEditFileBytes = 4 * 1024 * 1024;
constexpr size_t kBinaryProbeBytes = 8192;
constexpr size_t kMaxDiffCells = 4'000'000;
constexpr size_t kDiffContextLines = 3;
constexpr int kDefaultListDepth = 2;
constexpr int kMaxListDepth = 6;
constexpr int kDefaultListEntries = 200;
constexpr int kMaxListEntries = 500;
constexpr size_t kMaxGrepFileBytes = 2 * 1024 * 1024;
constexpr size_t kMaxGrepOutputBytes = 32 * 1024;
constexpr size_t kMaxGrepLineBytes = 400;
constexpr int kDefaultGrepMatches = 100;
constexpr int kMaxGrepMatches = 200;
constexpr int kDefaultCommandTimeoutSec = 30;
constexpr int kMaxCommandTimeoutSec = 120;
constexpr size_t kMaxCommandOutputBytes = 64 * 1024;

bool IsPathWithinRoot(const fs::path& root, const fs::path& candidate) {
  auto rit = root.begin();
  auto cit = candidate.begin();
  for (; rit != root.end(); ++rit, ++cit) {
    if (cit == candidate.end() || *rit != *cit) {
      return false;
    }
  }
  return true;
}

bool ResolveWorkspacePath(const fs::path& workspace_dir,
                          std::string_view raw_path,
                          bool must_exist,
                          fs::path& out_abs,
                          std::string& out_rel,
                          std::string& out_err) {
  if (workspace_dir.empty()) {
    out_err = "workspace directory is not set";
    return false;
  }
  if (raw_path.empty()) {
    out_err = "missing required parameter: path";
    return false;
  }
  if (raw_path.find('\0') != std::string_view::npos) {
    out_err = "invalid NUL byte in path";
    return false;
  }

  std::error_code ec;
  const fs::path canon_root = fs::canonical(workspace_dir, ec);
  if (ec || !fs::is_directory(canon_root, ec)) {
    out_err = "workspace directory is unavailable";
    return false;
  }

  fs::path input(raw_path);
  fs::path combined = input.is_absolute() ? input : (canon_root / input);
  combined = combined.lexically_normal();

  // Walk upward to the nearest existing path component so symlinks cannot
  // escape the workspace boundary even when creating new nested files.
  fs::path existing = combined;
  std::vector<fs::path> missing_tail;
  while (!fs::exists(existing, ec) && !fs::is_symlink(existing, ec)) {
    const fs::path parent = existing.parent_path();
    if (parent.empty() || parent == existing) {
      out_err = "cannot resolve parent directory for path";
      return false;
    }
    missing_tail.push_back(existing.filename());
    existing = parent;
  }

  if (must_exist && !missing_tail.empty()) {
    out_err = "file not found: " + std::string(raw_path);
    return false;
  }

  fs::path resolved = fs::canonical(existing, ec);
  if (ec) {
    out_err = must_exist ? ("file not found: " + std::string(raw_path))
                         : ("cannot resolve path: " + ec.message());
    return false;
  }
  for (auto it = missing_tail.rbegin(); it != missing_tail.rend(); ++it) {
    if (*it == "..") {
      out_err = "path escapes workspace root: " + std::string(raw_path);
      return false;
    }
    if (!it->empty() && *it != ".") {
      resolved /= *it;
    }
  }

  if (!IsPathWithinRoot(canon_root, resolved)) {
    out_err = "path escapes workspace root: " + std::string(raw_path);
    return false;
  }

  const fs::path rel = resolved.lexically_relative(canon_root);
  out_abs = std::move(resolved);
  out_rel = rel.empty() ? "." : rel.generic_string();
  return true;
}

bool LooksBinary(std::string_view data) {
  const size_t n = std::min(data.size(), kBinaryProbeBytes);
  return data.substr(0, n).find('\0') != std::string_view::npos;
}

bool ReadFileBounded(const fs::path& abs,
                     size_t max_bytes,
                     std::string& out,
                     std::string& out_err) {
  std::error_code ec;
  if (fs::is_directory(abs, ec)) {
    out_err = "path is a directory";
    return false;
  }
  const auto sz = fs::file_size(abs, ec);
  if (ec) {
    out_err = "failed to stat file: " + ec.message();
    return false;
  }
  if (sz > max_bytes) {
    out_err = "file exceeds size limit (" + std::to_string(sz) + " > " +
              std::to_string(max_bytes) + " bytes)";
    return false;
  }
  std::ifstream in(abs, std::ios::binary);
  if (!in) {
    out_err = "failed to open file for reading";
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  if (sz > 0) {
    in.read(out.data(), static_cast<std::streamsize>(sz));
    if (!in && !in.eof()) {
      out_err = "failed while reading file";
      return false;
    }
    out.resize(static_cast<size_t>(in.gcount()));
  }
  return true;
}

std::vector<std::string_view> SplitLines(std::string_view text) {
  std::vector<std::string_view> lines;
  if (text.empty()) {
    return lines;
  }
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    std::string_view line = text.substr(pos, end - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.push_back(line);
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return lines;
}

struct DiffOp {
  char tag = ' ';  // ' ', '-', '+'
  std::string_view line;
  size_t old_no = 0;  // 1-based line number (0 unused for '+').
  size_t new_no = 0;  // 1-based line number (0 unused for '-').
};

struct DiffResult {
  std::string text;
  size_t added = 0;
  size_t removed = 0;
};

std::string FormatRange(size_t start, size_t count) {
  if (count == 0) {
    return std::to_string(start > 0 ? start - 1 : 0) + ",0";
  }
  if (count == 1) {
    return std::to_string(start);
  }
  return std::to_string(start) + "," + std::to_string(count);
}

DiffResult MakeUnifiedDiff(std::string_view rel_path,
                           std::string_view old_text,
                           std::string_view new_text,
                           bool is_new_file) {
  DiffResult res;
  const auto old_lines = SplitLines(old_text);
  const auto new_lines = SplitLines(new_text);

  size_t prefix = 0;
  while (prefix < old_lines.size() && prefix < new_lines.size() &&
         old_lines[prefix] == new_lines[prefix]) {
    ++prefix;
  }
  size_t suffix = 0;
  while (suffix < old_lines.size() - prefix &&
         suffix < new_lines.size() - prefix &&
         old_lines[old_lines.size() - 1 - suffix] ==
             new_lines[new_lines.size() - 1 - suffix]) {
    ++suffix;
  }

  const size_t mid_old = old_lines.size() - prefix - suffix;
  const size_t mid_new = new_lines.size() - prefix - suffix;
  if (mid_old == 0 && mid_new == 0 && !is_new_file) {
    res.text = "(no changes)";
    return res;
  }

  std::vector<DiffOp> ops;
  ops.reserve(old_lines.size() + new_lines.size());
  for (size_t i = 0; i < prefix; ++i) {
    ops.push_back({' ', old_lines[i], i + 1, i + 1});
  }

  if (mid_old > 0 && mid_new > 0 && mid_old * mid_new <= kMaxDiffCells) {
    const size_t cols = mid_new + 1;
    std::vector<uint32_t> dp((mid_old + 1) * cols, 0);
    for (size_t i = mid_old; i-- > 0;) {
      for (size_t j = mid_new; j-- > 0;) {
        if (old_lines[prefix + i] == new_lines[prefix + j]) {
          dp[i * cols + j] = dp[(i + 1) * cols + (j + 1)] + 1;
        } else {
          dp[i * cols + j] =
              std::max(dp[(i + 1) * cols + j], dp[i * cols + (j + 1)]);
        }
      }
    }
    size_t i = 0;
    size_t j = 0;
    while (i < mid_old && j < mid_new) {
      if (old_lines[prefix + i] == new_lines[prefix + j]) {
        ops.push_back(
            {' ', old_lines[prefix + i], prefix + i + 1, prefix + j + 1});
        ++i;
        ++j;
      } else if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
        ops.push_back({'-', old_lines[prefix + i], prefix + i + 1, 0});
        ++res.removed;
        ++i;
      } else {
        ops.push_back({'+', new_lines[prefix + j], 0, prefix + j + 1});
        ++res.added;
        ++j;
      }
    }
    while (i < mid_old) {
      ops.push_back({'-', old_lines[prefix + i], prefix + i + 1, 0});
      ++res.removed;
      ++i;
    }
    while (j < mid_new) {
      ops.push_back({'+', new_lines[prefix + j], 0, prefix + j + 1});
      ++res.added;
      ++j;
    }
  } else {
    for (size_t i = 0; i < mid_old; ++i) {
      ops.push_back({'-', old_lines[prefix + i], prefix + i + 1, 0});
      ++res.removed;
    }
    for (size_t j = 0; j < mid_new; ++j) {
      ops.push_back({'+', new_lines[prefix + j], 0, prefix + j + 1});
      ++res.added;
    }
  }

  for (size_t k = 0; k < suffix; ++k) {
    const size_t oi = old_lines.size() - suffix + k;
    const size_t ni = new_lines.size() - suffix + k;
    ops.push_back({' ', old_lines[oi], oi + 1, ni + 1});
  }

  std::vector<std::pair<size_t, size_t>> hunks;
  for (size_t i = 0; i < ops.size(); ++i) {
    if (ops[i].tag == ' ') {
      continue;
    }
    const size_t lo = (i > kDiffContextLines) ? (i - kDiffContextLines) : 0;
    const size_t hi = std::min(ops.size(), i + kDiffContextLines + 1);
    if (!hunks.empty() && lo <= hunks.back().second) {
      hunks.back().second = std::max(hunks.back().second, hi);
    } else {
      hunks.emplace_back(lo, hi);
    }
  }

  std::ostringstream out;
  if (is_new_file) {
    out << "--- /dev/null\n";
  } else {
    out << "--- a/" << rel_path << '\n';
  }
  out << "+++ b/" << rel_path << '\n';

  for (const auto& [lo, hi] : hunks) {
    size_t old_count = 0;
    size_t new_count = 0;
    size_t old_start = 1;
    size_t new_start = 1;
    bool have_old = false;
    bool have_new = false;
    size_t prev_old = 0;
    size_t prev_new = 0;
    for (size_t p = 0; p < lo; ++p) {
      if (ops[p].tag != '+') prev_old = ops[p].old_no;
      if (ops[p].tag != '-') prev_new = ops[p].new_no;
    }
    for (size_t p = lo; p < hi; ++p) {
      if (ops[p].tag != '+') {
        if (!have_old) {
          old_start = ops[p].old_no;
          have_old = true;
        }
        ++old_count;
      }
      if (ops[p].tag != '-') {
        if (!have_new) {
          new_start = ops[p].new_no;
          have_new = true;
        }
        ++new_count;
      }
    }
    if (!have_old) old_start = prev_old + 1;
    if (!have_new) new_start = prev_new + 1;

    out << "@@ -" << FormatRange(old_start, old_count) << " +"
        << FormatRange(new_start, new_count) << " @@\n";
    for (size_t p = lo; p < hi; ++p) {
      out << ops[p].tag << ops[p].line << '\n';
    }
  }
  res.text = out.str();
  return res;
}

ToolOutput FileError(std::string msg, std::string summary) {
  return {std::move(msg), true, std::move(summary), "", /*persist_node=*/true};
}

std::string DiffStatsSuffix(const DiffResult& d) {
  return " (+" + std::to_string(d.added) + "/-" + std::to_string(d.removed) +
         ")";
}

ToolOutput HandleReadFile(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string())
          ? args["path"].get<std::string>()
          : std::string{};
  fs::path abs;
  std::string rel;
  std::string err;
  if (!ResolveWorkspacePath(ctx.workspace_dir, raw_path, /*must_exist=*/true,
                            abs, rel, err)) {
    return FileError(err, raw_path);
  }
  std::error_code ec;
  if (fs::is_directory(abs, ec)) {
    return FileError("path is a directory: " + rel, rel);
  }

  std::ifstream in(abs, std::ios::binary);
  if (!in) {
    return FileError("failed to open file: " + rel, rel);
  }
  char probe[kBinaryProbeBytes];
  in.read(probe, sizeof(probe));
  const auto probed = static_cast<size_t>(in.gcount());
  if (LooksBinary(std::string_view(probe, probed))) {
    return FileError("cannot read binary file as text: " + rel, rel);
  }
  in.clear();
  in.seekg(0);

  const bool has_range = args.contains("start_line") || args.contains("end_line");
  const int start_line =
      (args.contains("start_line") && args["start_line"].is_number_integer())
          ? std::max(1, args["start_line"].get<int>())
          : 1;
  const int requested_end =
      (args.contains("end_line") && args["end_line"].is_number_integer())
          ? std::max(start_line, args["end_line"].get<int>())
          : (start_line + kDefaultReadLines - 1);
  const int end_line = std::min(requested_end, start_line + kMaxReadLines - 1);

  std::ostringstream body;
  std::string line;
  int line_no = 0;
  int emitted_first = 0;
  int emitted_last = 0;
  bool capped_bytes = false;
  size_t emitted_bytes = 0;
  while (std::getline(in, line)) {
    ++line_no;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line_no < start_line || line_no > end_line) {
      continue;
    }
    const std::string formatted = std::to_string(line_no) + ": " + line + "\n";
    if (emitted_bytes + formatted.size() > kMaxReadOutputBytes &&
        emitted_last > 0) {
      capped_bytes = true;
      continue;
    }
    body << formatted;
    emitted_bytes += formatted.size();
    if (emitted_first == 0) {
      emitted_first = line_no;
    }
    emitted_last = line_no;
  }

  std::ostringstream out;
  if (emitted_last == 0) {
    out << rel << " (total lines: " << line_no << ", requested " << start_line
        << ".." << end_line << " is empty)\n";
  } else {
    out << rel << " (lines " << emitted_first << ".." << emitted_last << " of "
        << line_no << ")\n"
        << body.str();
    if (emitted_last < line_no || capped_bytes) {
      out << "[more lines follow; call read_file with start_line="
          << (emitted_last + 1) << "]\n";
    }
  }
  std::string summary = rel;
  if (has_range && emitted_last > 0) {
    summary += ":" + std::to_string(emitted_first) + "-" +
               std::to_string(emitted_last);
  }
  return {out.str(), false, std::move(summary), "", /*persist_node=*/true};
}

ToolOutput HandleWriteFile(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string())
          ? args["path"].get<std::string>()
          : std::string{};
  if (!args.contains("content") || !args["content"].is_string()) {
    return FileError("missing required parameter: content", raw_path);
  }
  const std::string content = args["content"].get<std::string>();
  if (content.size() > kMaxWriteBytes) {
    return FileError("content exceeds 2 MB write limit", raw_path);
  }
  if (content.find('\0') != std::string::npos) {
    return FileError("content contains NUL byte; binary writes are unsupported",
                     raw_path);
  }

  fs::path abs;
  std::string rel;
  std::string err;
  if (!ResolveWorkspacePath(ctx.workspace_dir, raw_path, /*must_exist=*/false,
                            abs, rel, err)) {
    return FileError(err, raw_path);
  }

  std::error_code ec;
  const bool existed = fs::exists(abs, ec);
  std::string previous;
  if (existed) {
    if (!ReadFileBounded(abs, kMaxEditFileBytes, previous, err)) {
      return FileError(err + ": " + rel, rel);
    }
    if (LooksBinary(previous)) {
      return FileError("refusing to overwrite binary file: " + rel, rel);
    }
  } else if (!abs.parent_path().empty()) {
    fs::create_directories(abs.parent_path(), ec);
    if (ec) {
      return FileError("failed to create parent directories: " + ec.message(),
                       rel);
    }
  }

  const auto saved = org::WriteFileAtomicSimple(abs, content);
  if (saved.status != org::SaveStatus::Ok) {
    return FileError("write failed: " + saved.error, rel);
  }
  std::string cp_id;
  if (!ctx.session_path.empty()) {
    if (const auto cp = util::SaveFileCheckpoint(ctx.session_path, rel, existed,
                                                 previous, content)) {
      cp_id = *cp;
    }
  }

  const DiffResult diff = MakeUnifiedDiff(rel, previous, content, !existed);
  const std::string summary =
      rel + (existed ? "" : " (new)") + DiffStatsSuffix(diff);
  return {diff.text, false, summary, "diff", /*persist_node=*/true,
          std::move(cp_id)};
}

ToolOutput HandleEditFile(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string())
          ? args["path"].get<std::string>()
          : std::string{};
  if (!args.contains("old_string") || !args["old_string"].is_string() ||
      args["old_string"].get_ref<const std::string&>().empty()) {
    return FileError("missing required non-empty parameter: old_string",
                     raw_path);
  }
  if (!args.contains("new_string") || !args["new_string"].is_string()) {
    return FileError("missing required parameter: new_string", raw_path);
  }
  const std::string& old_str = args["old_string"].get_ref<const std::string&>();
  const std::string& new_str = args["new_string"].get_ref<const std::string&>();
  if (old_str.find('\0') != std::string::npos ||
      new_str.find('\0') != std::string::npos) {
    return FileError("NUL bytes are unsupported in edit_file", raw_path);
  }
  const bool replace_all =
      args.contains("replace_all") && args["replace_all"].is_boolean() &&
      args["replace_all"].get<bool>();

  fs::path abs;
  std::string rel;
  std::string err;
  if (!ResolveWorkspacePath(ctx.workspace_dir, raw_path, /*must_exist=*/true,
                            abs, rel, err)) {
    return FileError(err, raw_path);
  }

  std::string original;
  if (!ReadFileBounded(abs, kMaxEditFileBytes, original, err)) {
    return FileError(err + ": " + rel, rel);
  }
  if (LooksBinary(original)) {
    return FileError("cannot edit binary file: " + rel, rel);
  }

  size_t count = 0;
  size_t pos = 0;
  while ((pos = original.find(old_str, pos)) != std::string::npos) {
    ++count;
    pos += old_str.size();
  }
  if (count == 0) {
    return FileError("old_string not found in " + rel, rel);
  }
  if (count > 1 && !replace_all) {
    return FileError("old_string matches " + std::to_string(count) +
                         " locations in " + rel +
                         "; provide more context or set replace_all=true",
                     rel);
  }

  std::string updated;
  updated.reserve(original.size());
  pos = 0;
  while (true) {
    const size_t hit = original.find(old_str, pos);
    if (hit == std::string::npos) {
      updated.append(original, pos, std::string::npos);
      break;
    }
    updated.append(original, pos, hit - pos);
    updated.append(new_str);
    pos = hit + old_str.size();
    if (!replace_all) {
      updated.append(original, pos, std::string::npos);
      break;
    }
  }

  if (updated.size() > kMaxEditFileBytes) {
    return FileError("edited file exceeds 4 MB limit", rel);
  }
  const auto saved = org::WriteFileAtomicSimple(abs, updated);
  if (saved.status != org::SaveStatus::Ok) {
    return FileError("write failed: " + saved.error, rel);
  }
  std::string cp_id;
  if (!ctx.session_path.empty()) {
    if (const auto cp = util::SaveFileCheckpoint(ctx.session_path, rel, true,
                                                 original, updated)) {
      cp_id = *cp;
    }
  }

  const DiffResult diff = MakeUnifiedDiff(rel, original, updated, false);
  return {diff.text, false, rel + DiffStatsSuffix(diff), "diff",
          /*persist_node=*/true, std::move(cp_id)};
}

std::string TruncateUtf8Line(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) {
    return std::string(s);
  }
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  return std::string(s.substr(0, cut)) + "…";
}

std::string ToLowerAsciiStr(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

bool GlobMatch(std::string_view pat, std::string_view text) {
  size_t pi = 0;
  size_t ti = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  while (ti < text.size()) {
    if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_p = pi++;
      star_t = ti;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1;
      ti = ++star_t;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') {
    ++pi;
  }
  return pi == pat.size();
}

bool IsCancelled(const ToolContext& ctx) {
  return ctx.is_cancelled && ctx.is_cancelled();
}

ToolOutput HandleListDir(const nlohmann::json& args, const ToolContext& ctx) {
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string() &&
       !args["path"].get_ref<const std::string&>().empty())
          ? args["path"].get<std::string>()
          : std::string(".");
  const int max_depth =
      (args.contains("max_depth") && args["max_depth"].is_number_integer())
          ? std::clamp(args["max_depth"].get<int>(), 1, kMaxListDepth)
          : kDefaultListDepth;
  const int max_entries =
      (args.contains("max_entries") && args["max_entries"].is_number_integer())
          ? std::clamp(args["max_entries"].get<int>(), 1, kMaxListEntries)
          : kDefaultListEntries;

  fs::path abs;
  std::string rel;
  std::string err;
  if (!ResolveWorkspacePath(ctx.workspace_dir, raw_path, /*must_exist=*/true,
                            abs, rel, err)) {
    return FileError(err, raw_path);
  }
  std::error_code ec;
  if (!fs::is_directory(abs, ec)) {
    return FileError("path is not a directory: " + rel, rel);
  }

  std::vector<std::string> lines;
  bool truncated = false;
  bool cancelled = false;
  std::function<void(const fs::path&, const std::string&, int)> walk =
      [&](const fs::path& dir, const std::string& prefix, int depth) {
        if (truncated || cancelled) {
          return;
        }
        if (IsCancelled(ctx)) {
          cancelled = true;
          return;
        }
        std::vector<fs::directory_entry> entries;
        std::error_code it_ec;
        for (const auto& entry : fs::directory_iterator(
                 dir, fs::directory_options::skip_permission_denied, it_ec)) {
          const std::string name = entry.path().filename().generic_string();
          if (name == ".git") {
            continue;
          }
          entries.push_back(entry);
        }
        std::sort(entries.begin(), entries.end(),
                  [](const fs::directory_entry& a,
                     const fs::directory_entry& b) {
                    return a.path().filename().generic_string() <
                           b.path().filename().generic_string();
                  });
        for (const auto& entry : entries) {
          if (static_cast<int>(lines.size()) >= max_entries) {
            truncated = true;
            return;
          }
          std::error_code st_ec;
          const bool is_sym = entry.is_symlink(st_ec);
          const bool is_dir = !is_sym && entry.is_directory(st_ec);
          const std::string name = entry.path().filename().generic_string();
          const std::string item = prefix.empty() ? name : (prefix + "/" + name);
          lines.push_back(is_dir ? (item + "/") : (is_sym ? (item + "@") : item));
          if (is_dir && depth < max_depth) {
            walk(entry.path(), item, depth + 1);
          }
        }
      };

  walk(abs, "", 1);
  if (cancelled) {
    return FileError("cancelled", rel);
  }
  std::ostringstream out;
  out << rel << "/ (" << lines.size() << " entries"
      << (truncated ? ", truncated" : "") << ")\n";
  for (const auto& l : lines) {
    out << l << '\n';
  }
  return {out.str(), false, rel, "", /*persist_node=*/true};
}

ToolOutput HandleGrep(const nlohmann::json& args, const ToolContext& ctx) {
  if (!args.contains("pattern") || !args["pattern"].is_string() ||
      args["pattern"].get_ref<const std::string&>().empty()) {
    return FileError("missing required non-empty parameter: pattern", "");
  }
  const std::string pattern = args["pattern"].get<std::string>();
  const std::string raw_path =
      (args.contains("path") && args["path"].is_string() &&
       !args["path"].get_ref<const std::string&>().empty())
          ? args["path"].get<std::string>()
          : std::string(".");
  const std::string glob =
      (args.contains("glob") && args["glob"].is_string())
          ? args["glob"].get<std::string>()
          : std::string{};
  const bool fixed = args.contains("fixed_strings") &&
                     args["fixed_strings"].is_boolean() &&
                     args["fixed_strings"].get<bool>();
  const bool icase = args.contains("case_insensitive") &&
                     args["case_insensitive"].is_boolean() &&
                     args["case_insensitive"].get<bool>();
  const int max_matches =
      (args.contains("max_matches") && args["max_matches"].is_number_integer())
          ? std::clamp(args["max_matches"].get<int>(), 1, kMaxGrepMatches)
          : kDefaultGrepMatches;

  std::string summary = TruncateUtf8Line(pattern, 40);
  fs::path abs;
  std::string rel;
  std::string err;
  if (!ResolveWorkspacePath(ctx.workspace_dir, raw_path, /*must_exist=*/true,
                            abs, rel, err)) {
    return FileError(err, summary);
  }
  if (rel != ".") {
    summary += " in " + rel;
  }

  std::optional<std::regex> re;
  std::string needle_lower;
  if (fixed) {
    if (icase) {
      needle_lower = ToLowerAsciiStr(pattern);
    }
  } else {
    try {
      auto flags = std::regex::ECMAScript;
      if (icase) {
        flags |= std::regex::icase;
      }
      re.emplace(pattern, flags);
    } catch (const std::regex_error& ex) {
      return FileError(std::string("invalid regex: ") + ex.what(), summary);
    }
  }

  std::error_code root_ec;
  const fs::path canon_root = fs::canonical(ctx.workspace_dir, root_ec);
  std::ostringstream out;
  int matches = 0;
  size_t out_bytes = 0;
  bool truncated = false;
  bool cancelled = false;

  auto line_matches = [&](std::string_view line) -> bool {
    if (fixed) {
      if (icase) {
        return ToLowerAsciiStr(line).find(needle_lower) != std::string::npos;
      }
      return line.find(pattern) != std::string_view::npos;
    }
    return std::regex_search(line.begin(), line.end(), *re);
  };

  auto search_file = [&](const fs::path& file_path) {
    if (truncated || cancelled) {
      return;
    }
    if (IsCancelled(ctx)) {
      cancelled = true;
      return;
    }
    const std::string file_rel =
        file_path.lexically_relative(canon_root).generic_string();
    const std::string file_name = file_path.filename().generic_string();
    if (!glob.empty() && !GlobMatch(glob, file_name) &&
        !GlobMatch(glob, file_rel)) {
      return;
    }
    std::error_code sz_ec;
    const auto sz = fs::file_size(file_path, sz_ec);
    if (sz_ec || sz > kMaxGrepFileBytes) {
      return;
    }
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
      return;
    }
    char probe[kBinaryProbeBytes];
    in.read(probe, sizeof(probe));
    if (LooksBinary(std::string_view(probe, static_cast<size_t>(in.gcount())))) {
      return;
    }
    in.clear();
    in.seekg(0);
    std::string line;
    int line_no = 0;
    while (std::getline(in, line)) {
      ++line_no;
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (!line_matches(line)) {
        continue;
      }
      const std::string formatted = file_rel + ":" + std::to_string(line_no) +
                                    ": " +
                                    TruncateUtf8Line(line, kMaxGrepLineBytes) +
                                    "\n";
      if (matches >= max_matches ||
          (out_bytes + formatted.size() > kMaxGrepOutputBytes && matches > 0)) {
        truncated = true;
        return;
      }
      out << formatted;
      out_bytes += formatted.size();
      ++matches;
    }
  };

  if (fs::is_regular_file(abs, root_ec)) {
    search_file(abs);
  } else if (fs::is_directory(abs, root_ec)) {
    std::function<void(const fs::path&)> walk = [&](const fs::path& dir) {
      if (truncated || cancelled) {
        return;
      }
      if (IsCancelled(ctx)) {
        cancelled = true;
        return;
      }
      std::vector<fs::directory_entry> entries;
      std::error_code it_ec;
      for (const auto& entry : fs::directory_iterator(
               dir, fs::directory_options::skip_permission_denied, it_ec)) {
        const std::string name = entry.path().filename().generic_string();
        if (name == ".git") {
          continue;
        }
        entries.push_back(entry);
      }
      std::sort(entries.begin(), entries.end(),
                [](const fs::directory_entry& a, const fs::directory_entry& b) {
                  return a.path().filename().generic_string() <
                         b.path().filename().generic_string();
                });
      for (const auto& entry : entries) {
        std::error_code st_ec;
        if (entry.is_symlink(st_ec)) {
          continue;
        }
        if (entry.is_directory(st_ec)) {
          walk(entry.path());
        } else if (entry.is_regular_file(st_ec)) {
          search_file(entry.path());
        }
        if (truncated || cancelled) {
          return;
        }
      }
    };
    walk(abs);
  } else {
    return FileError("unsupported file type: " + rel, summary);
  }

  if (cancelled) {
    return FileError("cancelled", summary);
  }
  if (matches == 0) {
    return {"(no matches)\n", false, summary, "", /*persist_node=*/true};
  }
  std::string body = out.str();
  if (truncated) {
    body += "[results truncated at " + std::to_string(matches) + " matches]\n";
  }
  return {std::move(body), false,
          summary + " (" + std::to_string(matches) + ")", "",
          /*persist_node=*/true};
}

ToolOutput HandleRunCommand(const nlohmann::json& args,
                            const ToolContext& ctx) {
  if (!args.contains("command") || !args["command"].is_string() ||
      args["command"].get_ref<const std::string&>().empty()) {
    return FileError("missing required non-empty parameter: command", "");
  }
  const std::string command = args["command"].get<std::string>();
  std::string one_line = command;
  for (char& c : one_line) {
    if (c == '\n' || c == '\r' || c == '\t') {
      c = ' ';
    }
  }
  const std::string summary = TruncateUtf8Line(one_line, 60);
  if (command.find('\0') != std::string::npos) {
    return FileError("invalid NUL byte in command", summary);
  }
  if (ctx.workspace_dir.empty()) {
    return FileError("workspace directory is not set", summary);
  }
  std::error_code ec;
  const fs::path canon_root = fs::canonical(ctx.workspace_dir, ec);
  if (ec || !fs::is_directory(canon_root, ec)) {
    return FileError("workspace directory is unavailable", summary);
  }
  const bool background =
      args.contains("background") && args["background"].is_boolean() &&
      args["background"].get<bool>();
  if (background) {
    if (!ctx.bg_processes) {
      return FileError("background process manager is unavailable", summary);
    }
    std::string bg_err;
    const std::string bg_id =
        ctx.bg_processes->Start(canon_root, command, ctx.sandbox_mode, &bg_err);
    if (bg_id.empty()) {
      return FileError(bg_err.empty() ? "failed to start background process"
                                      : bg_err,
                       summary);
    }
    BgProcessInfo info;
    (void)ctx.bg_processes->GetStatus(bg_id, info);
    std::ostringstream res;
    res << "started background process id=" << bg_id << " pid=" << info.pid
        << "\nUse bg_output(id=\"" << bg_id << "\") to inspect output or "
        << "bg_stop(id=\"" << bg_id << "\") to terminate.\n";
    return {res.str(), false, summary + " [" + bg_id + "]", "",
            /*persist_node=*/true};
  }

  const int timeout_sec =
      (args.contains("timeout_sec") && args["timeout_sec"].is_number_integer())
          ? std::clamp(args["timeout_sec"].get<int>(), 1, kMaxCommandTimeoutSec)
          : kDefaultCommandTimeoutSec;

  const SandboxMode sb_mode = ParseSandboxMode(ctx.sandbox_mode);
  std::vector<std::string> exec_argv;
  if (sb_mode != SandboxMode::None) {
    fs::path bwrap_bin;
    if (!IsBubblewrapAvailable(&bwrap_bin)) {
      return FileError(
          "SANDBOX=" + ctx.sandbox_mode +
              " requested, but bubblewrap (bwrap) was not found",
          summary);
    }
    exec_argv = BuildBwrapArgv(sb_mode, canon_root, command, bwrap_bin);
  } else {
    exec_argv = {"/bin/sh", "-c", command};
  }
#ifdef _WIN32
  win::Command cmd;
  cmd.argv = {command};
  cmd.cwd = canon_root;
  cmd.merge = true;
  cmd.stop = ctx.is_cancelled;
  cmd.progress = ctx.on_progress;
  cmd.deadline = win::Clock::now() + std::chrono::seconds(timeout_sec);
  cmd.output_limit = kMaxCommandOutputBytes;
  auto result = win::Execute(cmd);
  const auto& output = result.out;
  const bool capped = result.out_cut;
  bool is_error = result.code != 0;
  std::ostringstream res;
  if (result.cancelled) res << "[cancelled]\n";
  else if (result.timeout) res << "[timed out after " << timeout_sec << "s]\n";
  else if (result.failed) return FileError("Could not start shell", summary);
  else res << "exit_code: " << result.code << "\n";
#else
  std::vector<char*> c_argv;
  c_argv.reserve(exec_argv.size() + 1);
  for (auto& a : exec_argv) {
    c_argv.push_back(a.data());
  }
  c_argv.push_back(nullptr);

  int pipe_fds[2] = {-1, -1};
  if (::pipe(pipe_fds) != 0) {
    return FileError("pipe() failed", summary);
  }
  (void)::fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC);
  (void)::fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC);
  const int fl = ::fcntl(pipe_fds[0], F_GETFL, 0);
  if (fl >= 0) {
    (void)::fcntl(pipe_fds[0], F_SETFL, fl | O_NONBLOCK);
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    return FileError("fork() failed", summary);
  }
  if (pid == 0) {
    (void)::setpgid(0, 0);
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    (void)::dup2(pipe_fds[1], STDOUT_FILENO);
    (void)::dup2(pipe_fds[1], STDERR_FILENO);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    if (::chdir(canon_root.c_str()) != 0) {
      _exit(126);
    }
    ::execv(c_argv[0], c_argv.data());
    _exit(127);
  }
  ::close(pipe_fds[1]);
  (void)::setpgid(pid, pid);

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
  std::string output;
  bool capped = false;
  bool timed_out = false;
  bool cancelled = false;
  bool eof = false;
  char buf[4096];

  while (!eof) {
    if (IsCancelled(ctx)) {
      cancelled = true;
      (void)::kill(-pid, SIGKILL);
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      (void)::kill(-pid, SIGKILL);
      break;
    }
    struct pollfd pfd{};
    pfd.fd = pipe_fds[0];
    pfd.events = POLLIN | POLLHUP;
    const int pr = ::poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (pr == 0) {
      continue;
    }
    while (true) {
      const ssize_t n = ::read(pipe_fds[0], buf, sizeof(buf));
      if (n > 0) {
        const size_t got = static_cast<size_t>(n);
        if (ctx.on_progress) {
          ctx.on_progress(std::string_view(buf, got));
        }
        if (output.size() < kMaxCommandOutputBytes) {
          const size_t take = std::min(got, kMaxCommandOutputBytes - output.size());
          output.append(buf, take);
          if (take < got) {
            capped = true;
          }
        } else {
          capped = true;
        }
      } else if (n == 0) {
        eof = true;
        break;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      } else if (errno == EINTR) {
        continue;
      } else {
        eof = true;
        break;
      }
    }
  }
  ::close(pipe_fds[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }

  std::ostringstream res;
  bool is_error = false;
  if (cancelled) {
    res << "[cancelled]\n";
    is_error = true;
  } else if (timed_out) {
    res << "[timed out after " << timeout_sec << "s]\n";
    is_error = true;
  } else if (WIFEXITED(status)) {
    const int code = WEXITSTATUS(status);
    res << "exit_code: " << code << "\n";
    is_error = (code != 0);
  } else if (WIFSIGNALED(status)) {
    res << "killed by signal: " << WTERMSIG(status) << "\n";
    is_error = true;
  }
#endif
  if (!output.empty()) {
    res << output;
    if (output.back() != '\n') {
      res << '\n';
    }
  }
  if (capped) {
    res << "[output truncated at 64 KB]\n";
  }
  return {res.str(), is_error, summary, "", /*persist_node=*/true};
}

}  // namespace

void RegisterFileTools(ToolRegistry& registry) {
  registry.Register(
      ToolSpec{
          .name = "read_file",
          .description =
              "Read a UTF-8 text file inside the workspace directory with "
              "1-based line numbers (at most 400 lines per call).",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Relative or absolute path within workspace."}}},
                {"start_line",
                 {{"type", "integer"},
                  {"description", "1-based inclusive start line (default 1)."}}},
                {"end_line",
                 {{"type", "integer"},
                  {"description", "1-based inclusive end line."}}}}},
              {"required", nlohmann::json::array({"path"})},
          },
      },
      HandleReadFile);

  registry.Register(
      ToolSpec{
          .name = "write_file",
          .description =
              "Create or overwrite a text file inside the workspace directory "
              "atomically and return a unified diff.",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Relative or absolute path within workspace."}}},
                {"content",
                 {{"type", "string"},
                  {"description", "Full replacement file text."}}}}},
              {"required", nlohmann::json::array({"path", "content"})},
          },
          .requires_approval = true,
      },
      HandleWriteFile);

  registry.Register(
      ToolSpec{
          .name = "edit_file",
          .description =
              "Replace exact text in an existing text file inside the workspace "
              "directory atomically and return a unified diff.",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Relative or absolute path within workspace."}}},
                {"old_string",
                 {{"type", "string"},
                  {"description", "Exact existing text to replace."}}},
                {"new_string",
                 {{"type", "string"},
                  {"description", "Replacement text."}}},
                {"replace_all",
                 {{"type", "boolean"},
                  {"description", "Replace every match (default false)."}}}}},
              {"required",
               nlohmann::json::array({"path", "old_string", "new_string"})},
          },
          .requires_approval = true,
      },
      HandleEditFile);

  registry.Register(
      ToolSpec{
          .name = "list_dir",
          .description =
              "List files and subdirectories inside the workspace directory "
              "(skips .git, does not follow symlinks).",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"path",
                 {{"type", "string"},
                  {"description", "Directory path within workspace (default '.')."}}},
                {"max_depth",
                 {{"type", "integer"},
                  {"description", "Recursion depth 1..6 (default 2)."}}},
                {"max_entries",
                 {{"type", "integer"},
                  {"description", "Maximum entries 1..500 (default 200)."}}}}},
          },
      },
      HandleListDir);

  registry.Register(
      ToolSpec{
          .name = "grep",
          .description =
              "Search text files inside the workspace directory by ECMAScript "
              "regex or fixed substring and return matching file:line:text rows.",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"pattern",
                 {{"type", "string"},
                  {"description", "Non-empty regex or substring to match."}}},
                {"path",
                 {{"type", "string"},
                  {"description", "File or directory within workspace (default '.')."}}},
                {"glob",
                 {{"type", "string"},
                  {"description", "Optional wildcard filename/path filter (e.g. '*.cpp')."}}},
                {"fixed_strings",
                 {{"type", "boolean"},
                  {"description", "Match literal substring instead of regex."}}},
                {"case_insensitive",
                 {{"type", "boolean"},
                  {"description", "Case-insensitive ASCII match."}}},
                {"max_matches",
                 {{"type", "integer"},
                  {"description", "Maximum matching lines 1..200 (default 100)."}}}}},
              {"required", nlohmann::json::array({"pattern"})},
          },
      },
      HandleGrep);

  registry.Register(
      ToolSpec{
          .name = "run_command",
          .description =
              "Execute a shell command via /bin/sh -c inside the workspace "
              "directory (stdout and stderr merged, capped at 64 KB).",
          .input_schema = nlohmann::json{
              {"type", "object"},
              {"properties",
               {{"command",
                 {{"type", "string"},
                  {"description", "Shell command string to run."}}},
                {"timeout_sec",
                 {{"type", "integer"},
                  {"description", "Timeout in seconds 1..120 (default 30)."}}},
                {"background",
                 {{"type", "boolean"},
                  {"description",
                   "Start detached in the background and return a process id "
                   "(inspect with bg_output, stop with bg_stop)."}}}}},
              {"required", nlohmann::json::array({"command"})},
          },
          .requires_approval = true,
      },
      HandleRunCommand);
}

}  // namespace orgness::llm
