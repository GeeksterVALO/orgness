#include "util/file_kind.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <mutex>

#ifndef ORGNESS_QT_MIME
#include <magic.h>
#endif

namespace orgness::util {

namespace {

std::string NormalizeMime(std::string_view raw) {
  const size_t semi = raw.find(';');
  if (semi != std::string_view::npos) {
    raw = raw.substr(0, semi);
  }
  while (!raw.empty() &&
         std::isspace(static_cast<unsigned char>(raw.front()))) {
    raw.remove_prefix(1);
  }
  while (!raw.empty() &&
         std::isspace(static_cast<unsigned char>(raw.back()))) {
    raw.remove_suffix(1);
  }
  std::string out(raw);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

#ifndef ORGNESS_QT_MIME
class MagicHandle {
 public:
  MagicHandle()
      : cookie_(::magic_open(MAGIC_MIME_TYPE | MAGIC_SYMLINK | MAGIC_ERROR)) {
    if (cookie_ && ::magic_load(cookie_, nullptr) != 0) {
      ::magic_close(cookie_);
      cookie_ = nullptr;
    }
  }

  ~MagicHandle() {
    if (cookie_) {
      ::magic_close(cookie_);
    }
  }

  MagicHandle(const MagicHandle&) = delete;
  MagicHandle& operator=(const MagicHandle&) = delete;

  std::string MimeOf(const std::filesystem::path& path) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (!cookie_) {
      return {};
    }
    const std::string native = path.string();
    const char* res = ::magic_file(cookie_, native.c_str());
    return res ? NormalizeMime(res) : std::string{};
  }

  std::string MimeOfBytes(std::string_view bytes) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (!cookie_ || bytes.empty()) {
      return {};
    }
    const char* res = ::magic_buffer(cookie_, bytes.data(), bytes.size());
    return res ? NormalizeMime(res) : std::string{};
  }

 private:
  std::mutex mu_;
  magic_t cookie_ = nullptr;
};

MagicHandle& SharedMagic() {
  static MagicHandle instance;
  return instance;
}
#endif

bool StartsWithIgnoreCase(std::string_view s, std::string_view prefix) {
  if (s.size() < prefix.size()) {
    return false;
  }
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(s[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

std::vector<std::string> SplitCommand(std::string_view spec) {
  std::vector<std::string> out;
  std::string cur;
  bool in_token = false;
  char quote = '\0';
  for (size_t i = 0; i < spec.size(); ++i) {
    const char c = spec[i];
    if (quote != '\0') {
      if (c == quote) {
        quote = '\0';
      } else if (c == '\\' && quote == '"' && i + 1 < spec.size()) {
        cur.push_back(spec[++i]);
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
      in_token = true;
    } else if (std::isspace(static_cast<unsigned char>(c))) {
      if (in_token) {
        out.push_back(std::move(cur));
        cur.clear();
        in_token = false;
      }
    } else if (c == '\\' && i + 1 < spec.size()) {
      cur.push_back(spec[++i]);
      in_token = true;
    } else {
      cur.push_back(c);
      in_token = true;
    }
  }
  if (in_token) {
    out.push_back(std::move(cur));
  }
  return out;
}

bool ParsePositiveInt(std::string_view sv, int& out) {
  if (sv.empty() || !std::isdigit(static_cast<unsigned char>(sv.front()))) {
    return false;
  }
  int val = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (ec != std::errc{} || ptr != sv.data() + sv.size() || val <= 0) {
    return false;
  }
  out = val;
  return true;
}

bool ContainsIgnoreCaseAscii(std::string_view haystack,
                             std::string_view needle) {
  if (needle.empty() || needle.size() > haystack.size()) {
    return false;
  }
  const auto it = std::search(
      haystack.begin(), haystack.end(), needle.begin(), needle.end(),
      [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
      });
  return it != haystack.end();
}

std::string DetectEditorName(const std::vector<std::string>& cmd) {
  size_t idx = 0;
  if (!cmd.empty() &&
      std::filesystem::path(cmd[0]).filename().string() == "env") {
    idx = 1;
    while (idx < cmd.size()) {
      const std::string& tok = cmd[idx];
      if (tok == "--") {
        ++idx;
        break;
      }
      if (!tok.empty() && (tok.front() == '-' || tok.find('=') != std::string::npos)) {
        ++idx;
        continue;
      }
      break;
    }
  }
  if (idx >= cmd.size()) {
    return {};
  }
  std::string name = std::filesystem::path(cmd[idx]).filename().string();
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return name;
}

bool IsRelativeRawFilePath(std::string_view path_part) {
  if (path_part.starts_with("///") || path_part.starts_with("/") ||
      path_part == "~" || path_part.starts_with("~/")) {
    return false;
  }
  return std::filesystem::path(path_part).is_relative();
}

}  // namespace

FileLinkSpec ParseFileLinkTarget(std::string_view file_target) {
  if (StartsWithIgnoreCase(file_target, "file:")) {
    file_target.remove_prefix(5);
  }
  FileLinkSpec spec;
  const size_t sep = file_target.rfind("::");
  if (sep == std::string_view::npos) {
    spec.path_part.assign(file_target);
    return spec;
  }
  spec.path_part.assign(file_target.substr(0, sep));
  const std::string_view anchor = file_target.substr(sep + 2);
  if (anchor.empty()) {
    return spec;
  }
  int line = 0;
  if (ParsePositiveInt(anchor, line)) {
    spec.line = line;
    return spec;
  }
  if (const size_t colon = anchor.find(':'); colon != std::string_view::npos) {
    int col = 0;
    if (ParsePositiveInt(anchor.substr(0, colon), line) &&
        ParsePositiveInt(anchor.substr(colon + 1), col)) {
      spec.line = line;
      spec.column = col;
      return spec;
    }
  }
  spec.search.assign(anchor);
  return spec;
}

std::filesystem::path ResolveParsedFilePath(
    std::string_view path_part,
    const std::filesystem::path& base_dir) {
  std::string raw(path_part);
  if (raw.starts_with("///")) {
    raw.erase(0, 2);
  }
  if (raw == "~" || raw.starts_with("~/")) {
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
      raw = std::string(home) + raw.substr(1);
    }
  }
  std::filesystem::path p(raw);
  if (p.is_relative() && !base_dir.empty()) {
    p = base_dir / p;
  }
  return p.lexically_normal();
}

std::filesystem::path ResolveFileLinkPath(
    std::string_view file_target,
    const std::filesystem::path& base_dir) {
  return ResolveParsedFilePath(ParseFileLinkTarget(file_target).path_part,
                               base_dir);
}

FileKind ClassifyMimeType(std::string_view raw_mime) {
  const std::string mime = NormalizeMime(raw_mime);
  if (mime.empty()) {
    return FileKind::Other;
  }
  if (mime == "inode/directory") {
    return FileKind::Directory;
  }
  if (mime == "inode/x-empty" || mime.starts_with("text/")) {
    return FileKind::Text;
  }
  if (mime.starts_with("image/")) {
    return FileKind::Image;
  }
  if (mime.starts_with("video/")) {
    return FileKind::Video;
  }
  if (mime.starts_with("application/")) {
    const std::string_view sub = std::string_view(mime).substr(12);
    if (sub == "json" || sub == "xml" || sub == "javascript" ||
        sub == "ecmascript" || sub == "typescript" || sub == "yaml" ||
        sub == "toml" || sub == "sql" || sub == "x-javascript" ||
        sub == "x-shellscript" || sub == "x-sh" || sub == "x-bash" ||
        sub == "x-zsh" || sub == "x-perl" || sub == "x-python" ||
        sub == "x-script.python" || sub == "x-ruby" || sub == "x-php" ||
        sub == "x-yaml" || sub == "x-toml" || sub == "x-ndjson" ||
        sub == "x-wine-extension-ini" || sub == "x-sql" ||
        sub == "x-subrip" || sub == "x-tex" || sub == "x-empty" ||
        sub.ends_with("+json") || sub.ends_with("+xml")) {
      return FileKind::Text;
    }
  }
  return FileKind::Other;
}

#ifdef ORGNESS_QT_MIME
std::string DetectFileMime(const std::filesystem::path& path);
#else
std::string DetectMimeFromBytes(std::string_view bytes) {
  return SharedMagic().MimeOfBytes(bytes);
}
#endif

std::string_view MediaExtensionForMime(std::string_view raw_mime) {
  const std::string mime = NormalizeMime(raw_mime);
  if (mime == "image/png") return "png";
  if (mime == "image/jpeg") return "jpg";
  if (mime == "image/gif") return "gif";
  if (mime == "image/webp") return "webp";
  if (mime == "image/avif") return "avif";
  if (mime == "image/bmp" || mime == "image/x-ms-bmp") return "bmp";
  if (mime == "image/tiff") return "tif";
  if (mime == "video/mp4") return "mp4";
  if (mime == "video/webm") return "webm";
  if (mime == "video/x-matroska") return "mkv";
  if (mime == "video/quicktime") return "mov";
  if (mime == "video/x-msvideo") return "avi";
  if (mime == "video/x-m4v") return "m4v";
  return {};
}

FileProbeResult ProbeFileLink(std::string_view file_target,
                              const std::filesystem::path& base_dir,
                              const std::filesystem::path& fallback_dir) {
  const FileLinkSpec spec = ParseFileLinkTarget(file_target);
  FileProbeResult out;
  out.line = spec.line;
  out.column = spec.column;
  out.search = spec.search;
  out.path = ResolveParsedFilePath(spec.path_part, base_dir);
  std::error_code ec;
  auto st = std::filesystem::status(out.path, ec);
  if ((ec || !std::filesystem::exists(st)) && !fallback_dir.empty() &&
      IsRelativeRawFilePath(spec.path_part)) {
    const std::filesystem::path alt =
        ResolveParsedFilePath(spec.path_part, fallback_dir);
    std::error_code alt_ec;
    const auto alt_st = std::filesystem::status(alt, alt_ec);
    if (!alt_ec && std::filesystem::exists(alt_st)) {
      out.path = alt;
      st = alt_st;
      ec.clear();
    }
  }
  if (ec || !std::filesystem::exists(st)) {
    out.kind = FileKind::Missing;
    return out;
  }
  if (std::filesystem::is_directory(st)) {
    out.kind = FileKind::Directory;
    out.mime = "inode/directory";
    return out;
  }
#ifdef ORGNESS_QT_MIME
  out.mime = DetectFileMime(out.path);
#else
  out.mime = SharedMagic().MimeOf(out.path);
#endif
  out.kind = ClassifyMimeType(out.mime);
  return out;
}

int FindTextAnchorLine(const std::filesystem::path& path,
                       std::string_view needle,
                       size_t max_bytes) {
  if (needle.empty()) {
    return 0;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return 0;
  }
  std::string line;
  int line_no = 0;
  int first_ci = 0;
  size_t total_bytes = 0;
  while (total_bytes < max_bytes && std::getline(in, line)) {
    ++line_no;
    total_bytes += line.size() + 1;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.find(needle) != std::string::npos) {
      return line_no;
    }
    if (first_ci == 0 && ContainsIgnoreCaseAscii(line, needle)) {
      first_ci = line_no;
    }
  }
  return first_ci;
}

std::vector<std::string> BuildEditorCommand(const std::filesystem::path& path,
                                            std::string_view editor_spec,
                                            int line,
                                            int column) {
  std::vector<std::string> cmd = SplitCommand(editor_spec);
  if (cmd.empty()) {
    cmd.emplace_back("nano");
  }
  const int safe_line = std::max(0, line);
  const int safe_col = safe_line > 0 ? std::max(0, column) : 0;
  const std::string editor = DetectEditorName(cmd);
  auto path_with_pos = [&]() {
    std::string s = path.string() + ":" + std::to_string(safe_line);
    if (safe_col > 0) {
      s += ":" + std::to_string(safe_col);
    }
    return s;
  };
  if (safe_line > 0) {
    if (editor == "code" || editor == "code-insiders" || editor == "codium") {
      cmd.emplace_back("--goto");
      cmd.push_back(path_with_pos());
      return cmd;
    }
    if (editor == "hx" || editor == "helix" || editor == "micro" ||
        editor == "subl" || editor == "sublime_text" || editor == "zed") {
      cmd.emplace_back("--");
      cmd.push_back(path_with_pos());
      return cmd;
    }
    if (editor == "nano" || editor == "emacs" || editor == "emacsclient") {
      std::string arg = "+" + std::to_string(safe_line);
      if (safe_col > 0) {
        arg += "," + std::to_string(safe_col);
      }
      cmd.push_back(std::move(arg));
    } else if (editor == "vim" || editor == "nvim" || editor == "vi" ||
               editor == "view" || editor == "gvim") {
      if (safe_col > 0) {
        cmd.push_back("+call cursor(" + std::to_string(safe_line) + "," +
                      std::to_string(safe_col) + ")");
      } else {
        cmd.push_back("+" + std::to_string(safe_line));
      }
    } else {
      cmd.push_back("+" + std::to_string(safe_line));
    }
  }
  cmd.emplace_back("--");
  cmd.push_back(path.string());
  return cmd;
}

std::vector<std::string> BuildEditorCommand(const std::filesystem::path& path,
                                            int line,
                                            int column) {
  if (const char* visual = std::getenv("VISUAL"); visual && visual[0] != '\0') {
    return BuildEditorCommand(path, visual, line, column);
  }
  if (const char* editor = std::getenv("EDITOR"); editor && editor[0] != '\0') {
    return BuildEditorCommand(path, editor, line, column);
  }
  return BuildEditorCommand(path, "nano", line, column);
}

}  // namespace orgness::util
