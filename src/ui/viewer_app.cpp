#include "ui/viewer_app.hpp"
#include "ui/i18n.hpp"
#include "ui/session_manager.hpp"
#include "llm/config.hpp"
#include "llm/global_config.hpp"
#include "llm/context.hpp"
#include "llm/instructions.hpp"
#include "llm/policy.hpp"
#include "llm/runner.hpp"
#include "llm/subagents.hpp"
#include "org/schedule.hpp"
#include "util/checkpoints.hpp"
#include "util/hooks.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ftxui-kitty/component/captured_mouse.hpp"
#include "ftxui-kitty/component/component.hpp"
#include "ftxui-kitty/component/component_options.hpp"
#include "ftxui-kitty/component/event.hpp"
#include "ftxui-kitty/component/mouse.hpp"
#include "ftxui-kitty/component/screen_interactive.hpp"
#include "ftxui-kitty/component/terminal.hpp"
#include "ftxui-kitty/dom/elements.hpp"
#include "ftxui-kitty/dom/graphics.hpp"
#include "ftxui-kitty/screen/box.hpp"
#include "ftxui-kitty/screen/terminal.hpp"
#include "ftxui-org/media.hpp"
#include "ftxui-org/org_view.hpp"
#include "org/doc_history.hpp"
#include "org/parser.hpp"
#include "org/sparse_filter.hpp"
#include "ui/tree_state.hpp"
#include "util/babel.hpp"
#include "util/file_kind.hpp"

namespace orgness::ui {

namespace {

// Disable software flow control (IXON) so Ctrl+S and Ctrl+Q reach the TUI.
class FlowControlGuard {
 public:
  FlowControlGuard() {
    if (!::isatty(STDIN_FILENO)) {
      return;
    }
    if (::tcgetattr(STDIN_FILENO, &saved_) != 0) {
      return;
    }
    termios raw = saved_;
    raw.c_iflag &= ~static_cast<tcflag_t>(IXON | IXOFF);
    if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
      active_ = true;
    }
  }

  ~FlowControlGuard() {
    if (active_) {
      ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
    }
  }

  FlowControlGuard(const FlowControlGuard&) = delete;
  FlowControlGuard& operator=(const FlowControlGuard&) = delete;

 private:
  termios saved_{};
  bool active_ = false;
};

std::string Base64Encode(std::string_view data) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((data.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 3 <= data.size(); i += 3) {
    const uint32_t n =
        (uint32_t(static_cast<unsigned char>(data[i])) << 16) |
        (uint32_t(static_cast<unsigned char>(data[i + 1])) << 8) |
        uint32_t(static_cast<unsigned char>(data[i + 2]));
    out.push_back(kTable[(n >> 18) & 0x3F]);
    out.push_back(kTable[(n >> 12) & 0x3F]);
    out.push_back(kTable[(n >> 6) & 0x3F]);
    out.push_back(kTable[n & 0x3F]);
  }
  const size_t rest = data.size() - i;
  if (rest == 1) {
    const uint32_t n = uint32_t(static_cast<unsigned char>(data[i])) << 16;
    out.push_back(kTable[(n >> 18) & 0x3F]);
    out.push_back(kTable[(n >> 12) & 0x3F]);
    out += "==";
  } else if (rest == 2) {
    const uint32_t n =
        (uint32_t(static_cast<unsigned char>(data[i])) << 16) |
        (uint32_t(static_cast<unsigned char>(data[i + 1])) << 8);
    out.push_back(kTable[(n >> 18) & 0x3F]);
    out.push_back(kTable[(n >> 12) & 0x3F]);
    out.push_back(kTable[(n >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

void CopyToClipboardOsc52(std::string_view text) {
  std::string seq = "\033]52;c;" + Base64Encode(text) + "\033\\";
  const char* tmux = std::getenv("TMUX");
  const char* term = std::getenv("TERM");
  const bool in_tmux =
      tmux != nullptr && tmux[0] != '\0' && term != nullptr &&
      (std::string_view(term).starts_with("tmux") ||
       std::string_view(term).starts_with("screen"));
  if (in_tmux) {
    std::string wrapped = "\033Ptmux;";
    for (char c : seq) {
      wrapped.push_back(c);
      if (c == '\033') {
        wrapped.push_back('\033');
      }
    }
    wrapped += "\033\\";
    seq = std::move(wrapped);
  }
  std::cout << seq << std::flush;
}

bool RunCaptureCommand(const std::vector<const char*>& argv,
                       std::string& out,
                       int timeout_ms = 1500,
                       size_t max_bytes = 32u * 1024u * 1024u) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) {
    return false;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::execvp(argv[0], const_cast<char* const*>(argv.data()));
    ::_exit(127);
  }
  ::close(pipefd[1]);
  const int flags = ::fcntl(pipefd[0], F_GETFL, 0);
  if (flags >= 0) {
    ::fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
  }

  out.clear();
  bool aborted = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  char buf[16384];
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      aborted = true;
      break;
    }
    const int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count());
    pollfd pfd{pipefd[0], POLLIN, 0};
    const int pr = ::poll(&pfd, 1, std::max(1, rem_ms));
    if (pr < 0) {
      if (errno == EINTR) continue;
      aborted = true;
      break;
    }
    if (pr == 0) {
      aborted = true;
      break;
    }
    const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
    if (n > 0) {
      if (out.size() + static_cast<size_t>(n) > max_bytes) {
        aborted = true;
        break;
      }
      out.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EAGAIN && errno != EINTR) {
      aborted = true;
      break;
    }
  }
  ::close(pipefd[0]);
  if (aborted) {
    ::kill(pid, SIGKILL);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return !aborted && WIFEXITED(status) && WEXITSTATUS(status) == 0 && !out.empty();
}

std::string ReadClipboardPng() {
  std::string bytes;
  if (const char* wl = std::getenv("WAYLAND_DISPLAY"); wl && wl[0] != '\0') {
    if (RunCaptureCommand(
            {"wl-paste", "--no-newline", "--type", "image/png", nullptr},
            bytes)) {
      return bytes;
    }
  }
  if (const char* x11 = std::getenv("DISPLAY"); x11 && x11[0] != '\0') {
    if (RunCaptureCommand({"xclip", "-selection", "clipboard", "-t",
                           "image/png", "-o", nullptr},
                          bytes)) {
      return bytes;
    }
  }
  return {};
}

bool RunFeedCommand(const std::vector<const char*>& argv,
                    std::string_view data,
                    int timeout_ms = 1000) {
  static std::once_flag sigpipe_once;
  std::call_once(sigpipe_once, [] { std::signal(SIGPIPE, SIG_IGN); });

  int pipefd[2];
  if (::pipe(pipefd) != 0) {
    return false;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    ::close(pipefd[1]);
    ::dup2(pipefd[0], STDIN_FILENO);
    ::close(pipefd[0]);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::execvp(argv[0], const_cast<char* const*>(argv.data()));
    ::_exit(127);
  }
  ::close(pipefd[0]);
  const int flags = ::fcntl(pipefd[1], F_GETFL, 0);
  if (flags >= 0) {
    ::fcntl(pipefd[1], F_SETFL, flags | O_NONBLOCK);
  }

  size_t off = 0;
  bool aborted = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (off < data.size()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      aborted = true;
      break;
    }
    const int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count());
    pollfd pfd{pipefd[1], POLLOUT, 0};
    const int pr = ::poll(&pfd, 1, std::max(1, rem_ms));
    if (pr < 0) {
      if (errno == EINTR) continue;
      aborted = true;
      break;
    }
    if (pr == 0) {
      aborted = true;
      break;
    }
    const ssize_t n =
        ::write(pipefd[1], data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
      continue;
    } else {
      aborted = true;
      break;
    }
  }
  ::close(pipefd[1]);
  if (aborted) {
    ::kill(pid, SIGKILL);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return !aborted && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

void WriteClipboardText(std::string_view text) {
  CopyToClipboardOsc52(text);
  if (const char* wl = std::getenv("WAYLAND_DISPLAY"); wl && wl[0] != '\0') {
    if (RunFeedCommand({"wl-copy", nullptr}, text)) {
      return;
    }
  }
  if (const char* x11 = std::getenv("DISPLAY"); x11 && x11[0] != '\0') {
    if (RunFeedCommand({"xclip", "-selection", "clipboard", "-i", nullptr},
                       text)) {
      return;
    }
    RunFeedCommand({"xsel", "--clipboard", "--input", nullptr}, text);
  }
}

std::string ReadClipboardText(const std::string& fallback) {
  constexpr size_t kMaxPasteBytes = 4u * 1024u * 1024u;
  std::string text;
  if (const char* wl = std::getenv("WAYLAND_DISPLAY"); wl && wl[0] != '\0') {
    if (RunCaptureCommand({"wl-paste", "--no-newline", nullptr}, text, 1500,
                          kMaxPasteBytes)) {
      return text;
    }
  }
  if (const char* x11 = std::getenv("DISPLAY"); x11 && x11[0] != '\0') {
    if (RunCaptureCommand({"xclip", "-selection", "clipboard", "-o", nullptr},
                          text, 1500, kMaxPasteBytes)) {
      return text;
    }
    if (RunCaptureCommand({"xsel", "--clipboard", "--output", nullptr}, text,
                          1500, kMaxPasteBytes)) {
      return text;
    }
  }
  return fallback;
}

std::string FoldCaseUtf8WithMap(std::string_view input,
                                std::vector<uint32_t>* byte_map) {
  std::string out;
  out.reserve(input.size());
  if (byte_map) {
    byte_map->clear();
    byte_map->reserve(input.size());
  }
  size_t i = 0;
  while (i < input.size()) {
    const uint8_t b0 = static_cast<uint8_t>(input[i]);
    if (b0 < 0x80) {
      out.push_back(static_cast<char>(std::tolower(b0)));
      if (byte_map) byte_map->push_back(static_cast<uint32_t>(i));
      ++i;
      continue;
    }
    if (i + 1 < input.size() && (b0 & 0xE0) == 0xC0) {
      const uint8_t b1 = static_cast<uint8_t>(input[i + 1]);
      const uint32_t cp = ((uint32_t(b0) & 0x1F) << 6) | (uint32_t(b1) & 0x3F);
      uint32_t folded = cp;
      if (cp >= 0x0410 && cp <= 0x042F) {
        folded = cp + 0x20;
      } else if (cp == 0x0401) {
        folded = 0x0451;
      }
      out.push_back(static_cast<char>(0xC0 | (folded >> 6)));
      out.push_back(static_cast<char>(0x80 | (folded & 0x3F)));
      if (byte_map) {
        byte_map->push_back(static_cast<uint32_t>(i));
        byte_map->push_back(static_cast<uint32_t>(i));
      }
      i += 2;
      continue;
    }
    out.push_back(input[i]);
    if (byte_map) byte_map->push_back(static_cast<uint32_t>(i));
    ++i;
  }
  return out;
}

std::vector<uint32_t> FindMatches(std::string_view haystack,
                                  std::string_view query) {
  if (query.empty()) {
    return {};
  }
  const std::string needle = FoldCaseUtf8WithMap(query, nullptr);
  if (needle.empty()) {
    return {};
  }
  std::vector<uint32_t> byte_map;
  const std::string folded = FoldCaseUtf8WithMap(haystack, &byte_map);
  std::vector<uint32_t> hits;
  size_t pos = 0;
  while ((pos = folded.find(needle, pos)) != std::string::npos) {
    hits.push_back(byte_map[pos]);
    pos += needle.size();
  }
  return hits;
}

std::string FormatKeyDebug(const ftxui::Event& event) {
  std::string out = event.DebugString();
  const std::string& bytes = event.input();
  out += " [";
  char hex[4];
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i > 0) out.push_back(' ');
    std::snprintf(hex, sizeof(hex), "%02x",
                  static_cast<unsigned char>(bytes[i]));
    out += hex;
  }
  out.push_back(']');
  return out;
}

bool IsDebuggableKeyEvent(const ftxui::Event& event) {
  if (event.is_mouse() || event.is_cursor_position() ||
      event.is_cursor_shape() || event.IsTerminalNameVersion() ||
      event.IsTerminalEmulator() || event.IsTerminalCapabilities() ||
      event == ftxui::Event::Custom) {
    return false;
  }
  const std::string& in = event.input();
  if (in.empty()) {
    return false;
  }
  // Ignore EmbeddedTerminal's internal PTY reader wake marker.
  if (in == std::string_view("\x01ftxui-kitty-term-wake\x01", 23)) {
    return false;
  }
  // Ignore raw DCS (ESC P) and OSC (ESC ]) terminal probe replies (e.g. DECRQSS).
  if (in.size() >= 2 && in[0] == '\x1b' && (in[1] == 'P' || in[1] == ']')) {
    return false;
  }
  return true;
}

bool IsAltReturn(const ftxui::Event& event) {
  const std::string& in = event.input();
  return in == "\x1b\r" || in == "\x1b\n";
}

bool HasNonWhitespace(std::string_view sv) {
  return sv.find_first_not_of(" \t\r\n") != std::string_view::npos;
}

struct SourceSegment {
  std::string node_id;
  size_t view_start = 0;
  size_t doc_start = 0;
  size_t length = 0;
};

bool LaunchExternalUrl(std::string_view url, std::string& error_out) {
  if (!url.starts_with("http://") && !url.starts_with("https://")) {
    error_out = "unsupported url";
    return false;
  }
  for (char c : url) {
    if (c == '\0' || c == '\r' || c == '\n') {
      error_out = "invalid url";
      return false;
    }
  }
  int errpipe[2];
  if (::pipe(errpipe) != 0) {
    error_out = std::string("pipe failed: ") + std::strerror(errno);
    return false;
  }
  ::fcntl(errpipe[0], F_SETFD, FD_CLOEXEC);
  ::fcntl(errpipe[1], F_SETFD, FD_CLOEXEC);

  const std::string url_str(url);
  const pid_t mid = ::fork();
  if (mid < 0) {
    const int err = errno;
    ::close(errpipe[0]);
    ::close(errpipe[1]);
    error_out = std::string("fork failed: ") + std::strerror(err);
    return false;
  }
  if (mid == 0) {
    ::close(errpipe[0]);
    ::setsid();
    const pid_t grand = ::fork();
    if (grand < 0) {
      const int err = errno;
      const ssize_t ignored = ::write(errpipe[1], &err, sizeof(err));
      (void)ignored;
      ::_exit(127);
    }
    if (grand > 0) {
      ::_exit(0);
    }
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    const char* argv[] = {"xdg-open", url_str.c_str(), nullptr};
    ::execvp(argv[0], const_cast<char* const*>(argv));
    const int err = errno;
    const ssize_t ignored = ::write(errpipe[1], &err, sizeof(err));
    (void)ignored;
    ::_exit(127);
  }
  ::close(errpipe[1]);
  int status = 0;
  while (::waitpid(mid, &status, 0) < 0 && errno == EINTR) {
  }
  int child_err = 0;
  ssize_t n = 0;
  do {
    n = ::read(errpipe[0], &child_err, sizeof(child_err));
  } while (n < 0 && errno == EINTR);
  ::close(errpipe[0]);
  if (n == static_cast<ssize_t>(sizeof(child_err)) && child_err != 0) {
    error_out = (child_err == ENOENT)
                    ? "xdg-open not found"
                    : std::string("xdg-open: ") + std::strerror(child_err);
    return false;
  }
  return true;
}

enum class PromptMode {
  None,
  Search,
  Filter,
  Child,
  Branch,
  Merge,
  Rename,
  Attach,
  Property,
};

std::string_view PromptPrefix(PromptMode mode) {
  switch (mode) {
    case PromptMode::Search:
      return "/ ";
    case PromptMode::Filter:
      return "filter ";
    case PromptMode::Child:
      return "child ";
    case PromptMode::Branch:
      return "branch ";
    case PromptMode::Merge:
      return "merge ";
    case PromptMode::Rename:
      return "rename ";
    case PromptMode::Attach:
      return "attach ";
    case PromptMode::Property:
      return "prop ";
    case PromptMode::None:
      return "";
  }
  return "";
}

bool IsSendPromptEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return in == "\x1b[13;5u" || in == "\x1b[27;5;13~" || in == "\x1b\r" ||
         in == "\x1b\n" || in == "\x1b[13;3u" || in == "\x1b[27;3;13~";
}

bool IsAltDEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::AltD || in == "\x1b" "D" || in == "\x1b[100;3u" ||
         in == "\x1b[68;3u" || in == "\x1b[27;3;100~" ||
         in == "\x1b[27;3;68~";
}

bool IsCtrlZEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::CtrlZ || in == "\x1b[122;5u" ||
         in == "\x1b[27;5;122~";
}

bool IsCtrlUEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::CtrlU || in == "\x1b[117;5u" ||
         in == "\x1b[27;5;117~";
}

bool IsAltSEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::AltS || in == "\x1b" "S" || in == "\x1b[115;3u" ||
         in == "\x1b[83;3u" || in == "\x1b[27;3;115~" ||
         in == "\x1b[27;3;83~";
}

bool IsAltOEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  // Avoid bare ESC+O which introduces VT100 SS3 arrow/function sequences.
  return event == ftxui::Event::AltO || in == "\x1b[111;3u" ||
         in == "\x1b[79;3u" || in == "\x1b[27;3;111~" ||
         in == "\x1b[27;3;79~";
}

bool IsAltTEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::AltT || in == "\x1b" "T" ||
         in == "\x1b[116;3u" || in == "\x1b[84;3u" ||
         in == "\x1b[27;3;116~" || in == "\x1b[27;3;84~";
}

bool IsAltGEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::AltG || in == "\x1b" "G" ||
         in == "\x1b[103;3u" || in == "\x1b[71;3u" ||
         in == "\x1b[27;3;103~" || in == "\x1b[27;3;71~";
}

bool IsAltUEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::AltU || in == "\x1b" "U" ||
         in == "\x1b[117;3u" || in == "\x1b[85;3u" ||
         in == "\x1b[27;3;117~" || in == "\x1b[27;3;85~";
}

bool IsAltREvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::AltR || in == "\x1b" "R" ||
         in == "\x1b[114;3u" || in == "\x1b[82;3u" ||
         in == "\x1b[27;3;114~" || in == "\x1b[27;3;82~";
}

bool IsAltHEvent(const ftxui::Event& event) {
  const std::string& in = event.input();
  return event == ftxui::Event::AltH || in == "\x1b" "H" ||
         in == "\x1b[104;3u" || in == "\x1b[72;3u" ||
         in == "\x1b[27;3;104~" || in == "\x1b[27;3;72~";
}

std::string SanitizeOrgLinkLabel(std::string_view raw,
                                 std::string_view untitled) {
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    if (c == '[') {
      out.push_back('(');
    } else if (c == ']') {
      out.push_back(')');
    } else if (c == '\r' || c == '\n') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  while (!out.empty() && out.front() == ' ') {
    out.erase(out.begin());
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out.empty() ? std::string(untitled) : out;
}

std::string FormatShortScheduleClock(const org::OrgTimestamp& ts,
                                     std::chrono::system_clock::time_point now) {
  const std::time_t now_tt = std::chrono::system_clock::to_time_t(now);
  std::tm lnow{};
  const bool have_now = (::localtime_r(&now_tt, &lnow) != nullptr);
  const bool same_day =
      have_now && (lnow.tm_year + 1900 == ts.year) &&
      (lnow.tm_mon + 1 == ts.month) && (lnow.tm_mday == ts.day);
  char buf[32];
  if (same_day) {
    std::snprintf(buf, sizeof(buf), "%02d:%02d", ts.hour, ts.minute);
  } else if (ts.has_time) {
    std::snprintf(buf, sizeof(buf), "%02d-%02d %02d:%02d", ts.month, ts.day,
                  ts.hour, ts.minute);
  } else {
    std::snprintf(buf, sizeof(buf), "%02d-%02d", ts.month, ts.day);
  }
  return std::string(buf);
}

std::string FormatRepeaterSuffix(const org::OrgRepeater& rep) {
  if (!rep.Valid()) {
    return {};
  }
  std::string out;
  switch (rep.kind) {
    case org::RepeaterKind::Cumulative:
      out.push_back('+');
      break;
    case org::RepeaterKind::CatchUp:
      out += "++";
      break;
    case org::RepeaterKind::Restart:
      out += ".+";
      break;
    case org::RepeaterKind::None:
      return {};
  }
  out += std::to_string(rep.amount);
  switch (rep.unit) {
    case org::RepeaterUnit::Minute:
      out.push_back('m');
      break;
    case org::RepeaterUnit::Hour:
      out.push_back('h');
      break;
    case org::RepeaterUnit::Day:
      out.push_back('d');
      break;
    case org::RepeaterUnit::Week:
      out.push_back('w');
      break;
    case org::RepeaterUnit::Month:
      out.push_back('M');
      break;
    case org::RepeaterUnit::Year:
      out.push_back('y');
      break;
  }
  return out;
}

std::string BuildAgendaOrgSource(const org::OrgDocument& doc,
                                 std::chrono::system_clock::time_point now,
                                 Lang lang,
                                 const llm::GlobalConfig* global_cfg) {
  struct Entry {
    std::chrono::system_clock::time_point tp;
    std::string id;
    std::string title;
    org::OrgTimestamp ts;
    org::NodeKind kind = org::NodeKind::Raw;
    llm::ToolApprovalMode tools_mode = llm::ToolApprovalMode::Ask;
  };
  std::vector<Entry> scheduled;
  std::vector<Entry> deadlines;
  std::unordered_set<std::string> visited;
  std::function<void(const std::string&)> dfs = [&](const std::string& id) {
    if (!visited.insert(id).second) {
      return;
    }
    const org::OrgNode* n = doc.Find(id);
    if (!n) {
      return;
    }
    const org::NodePlanning plan = org::ExtractNodePlanning(doc, *n);
    const bool closed_kw = org::IsNodeClosedHeading(*n);
    if (plan.scheduled && plan.scheduled->active && !closed_kw) {
      Entry e{plan.scheduled->time_point, n->id, n->title, *plan.scheduled,
              n->kind, llm::ToolApprovalMode::Ask};
      if (n->kind == org::NodeKind::User || n->kind == org::NodeKind::Merge) {
        if (const auto cfg = llm::ResolveConfig(doc, n->id, global_cfg);
            cfg.Ok()) {
          e.tools_mode = cfg.config.schedule_tools;
        }
      }
      scheduled.push_back(std::move(e));
    }
    if (plan.deadline && plan.deadline->active && !closed_kw) {
      deadlines.push_back({plan.deadline->time_point, n->id, n->title,
                           *plan.deadline, n->kind,
                           llm::ToolApprovalMode::Ask});
    }
    for (const auto& cid : n->children) {
      dfs(cid);
    }
  };
  for (const auto& rid : doc.root_ids) {
    dfs(rid);
  }
  auto by_time = [](const Entry& a, const Entry& b) { return a.tp < b.tp; };
  std::stable_sort(scheduled.begin(), scheduled.end(), by_time);
  std::stable_sort(deadlines.begin(), deadlines.end(), by_time);

  auto format_date_code = [](const org::OrgTimestamp& ts) {
    char buf[32];
    if (ts.has_time) {
      std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d", ts.year,
                    ts.month, ts.day, ts.hour, ts.minute);
    } else {
      std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", ts.year, ts.month,
                    ts.day);
    }
    return std::string(buf);
  };

  const std::string_view untitled = Tr(lang, TextKey::AgendaUntitled);
  std::string out = "* " + std::string(Tr(lang, TextKey::AgendaScheduledHeading)) +
                    " (" + std::to_string(scheduled.size()) + ")\n";
  if (scheduled.empty()) {
    out += std::string(Tr(lang, TextKey::AgendaScheduledEmpty)) + "\n";
  } else {
    for (const auto& e : scheduled) {
      const auto delta =
          std::chrono::duration_cast<std::chrono::seconds>(e.tp - now);
      out += "- ~" + format_date_code(e.ts) + "~";
      if (e.ts.repeater.Valid()) {
        out += " (" + FormatRepeaterSuffix(e.ts.repeater) + ")";
      }
      out += " · " + FormatRelativeDurationLocalized(lang, delta);
      out += " · [[id:" + e.id + "][" + SanitizeOrgLinkLabel(e.title, untitled) +
             "]]";
      if (e.kind == org::NodeKind::User || e.kind == org::NodeKind::Merge) {
        if (e.tools_mode == llm::ToolApprovalMode::Readonly) {
          out += " · ~readonly~";
        } else if (e.tools_mode == llm::ToolApprovalMode::Auto) {
          out += " · ~auto~";
        }
      } else {
        out += " · (" + std::string(Tr(lang, TextKey::AgendaNoteSuffix)) + ")";
      }
      out.push_back('\n');
    }
  }
  out += "\n* " + std::string(Tr(lang, TextKey::AgendaDeadlinesHeading)) + " (" +
         std::to_string(deadlines.size()) + ")\n";
  if (deadlines.empty()) {
    out += std::string(Tr(lang, TextKey::AgendaDeadlinesEmpty)) + "\n";
  } else {
    for (const auto& e : deadlines) {
      const auto delta =
          std::chrono::duration_cast<std::chrono::seconds>(e.tp - now);
      out += "- ~" + format_date_code(e.ts) + "~ · " +
             FormatRelativeDurationLocalized(lang, delta) + " · [[id:" + e.id +
             "][" + SanitizeOrgLinkLabel(e.title, untitled) + "]]\n";
    }
  }
  return out;
}

std::string TruncateDisplayCols(std::string_view text,
                                int max_cols,
                                bool* was_truncated = nullptr,
                                bool append_ellipsis = true) {
  std::string out;
  int cols = 0;
  size_t i = 0;
  size_t last_space_bytes = 0;
  int last_space_cols = 0;
  bool truncated = false;
  const int budget = (append_ellipsis && max_cols > 1) ? (max_cols - 1) : max_cols;
  while (i < text.size()) {
    const unsigned char b0 = static_cast<unsigned char>(text[i]);
    size_t len = 1;
    if ((b0 & 0xE0) == 0xC0) len = 2;
    else if ((b0 & 0xF0) == 0xE0) len = 3;
    else if ((b0 & 0xF8) == 0xF0) len = 4;
    len = std::min(len, text.size() - i);
    const std::string_view cp = text.substr(i, len);
    const int w = std::max(0, ftxui::string_width(std::string(cp)));
    if (cols + w > max_cols) {
      truncated = true;
      break;
    }
    if ((cp == " " || cp == "\t") && cols <= budget && !out.empty()) {
      last_space_bytes = out.size();
      last_space_cols = cols;
    }
    out.append(cp);
    cols += w;
    i += len;
  }
  if (truncated && append_ellipsis && max_cols > 1) {
    if (last_space_bytes > 0 && last_space_cols >= budget / 2) {
      out.resize(last_space_bytes);
    } else {
      // Back off by at most one grapheme so the trailing ellipsis fits in max_cols.
      while (!out.empty() && ftxui::string_width(out) > budget) {
        size_t cut = out.size() - 1;
        while (cut > 0 &&
               (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) {
          --cut;
        }
        out.resize(cut);
      }
    }
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) {
    out.pop_back();
  }
  if (truncated && append_ellipsis && max_cols > 1 && !out.empty()) {
    out += "…";
  }
  if (was_truncated) {
    *was_truncated = truncated;
  }
  return out;
}

std::pair<std::string, std::string> SplitDraftTitleAndBody(
    std::string_view edited) {
  size_t pos = 0;
  while (pos < edited.size()) {
    const size_t nl = edited.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? edited.size() : nl;
    std::string_view line = edited.substr(pos, end - pos);
    while (!line.empty() &&
           (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
      line.remove_prefix(1);
    }
    while (!line.empty() &&
           (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.remove_suffix(1);
    }
    if (!line.empty()) {
      std::string title = TruncateDisplayCols(line, 72);
      return {std::move(title), std::string(edited)};
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return {{}, {}};
}

std::string DeriveAssistantTitle(std::string_view body,
                                 org::NodeStatus status) {
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? body.size() : nl;
    std::string_view line = body.substr(pos, end - pos);
    while (!line.empty() &&
           (line.front() == ' ' || line.front() == '\t' || line.front() == '#' ||
            line.front() == '*' || line.front() == '-')) {
      line.remove_prefix(1);
    }
    while (!line.empty() &&
           (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.remove_suffix(1);
    }
    if (!line.empty()) {
      return TruncateDisplayCols(line, 64);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  if (status == org::NodeStatus::Cancelled) return "cancelled";
  if (status == org::NodeStatus::Error) return "error";
  return "reply";
}

ftxui::Element RenderPromptLine(std::string_view buf,
                                int cursor_pos,
                                int avail_cols,
                                bool caret_on) {
  using namespace ftxui;
  const size_t n = buf.size();
  size_t pos = static_cast<size_t>(std::clamp(cursor_pos, 0, static_cast<int>(n)));
  while (pos < n && (static_cast<unsigned char>(buf[pos]) & 0xC0) == 0x80) {
    ++pos;
  }
  size_t glyph_end = pos;
  if (pos < n) {
    glyph_end = pos + 1;
    while (glyph_end < n &&
           (static_cast<unsigned char>(buf[glyph_end]) & 0xC0) == 0x80) {
      ++glyph_end;
    }
  }
  const std::string_view glyph =
      (pos < n) ? buf.substr(pos, glyph_end - pos) : std::string_view(" ");
  const int caret_w = std::max(1, string_width(std::string(glyph)));
  const int limit = std::max(1, avail_cols);
  size_t view_start = 0;
  while (view_start < pos &&
         string_width(std::string(buf.substr(view_start, pos - view_start))) +
                 caret_w >
             limit) {
    ++view_start;
    while (view_start < pos &&
           (static_cast<unsigned char>(buf[view_start]) & 0xC0) == 0x80) {
      ++view_start;
    }
  }
  Elements parts;
  if (pos > view_start) {
    parts.push_back(text(std::string(buf.substr(view_start, pos - view_start))));
  }
  Element caret_el = text(std::string(glyph));
  if (caret_on) {
    caret_el = std::move(caret_el) | inverted;
  }
  parts.push_back(std::move(caret_el));
  if (glyph_end < n) {
    parts.push_back(text(std::string(buf.substr(glyph_end))));
  }
  parts.push_back(filler());
  return hbox(std::move(parts));
}

ftxui::Element RenderScrollbar(int total_rows,
                               int viewport_rows,
                               int scroll_y,
                               bool dragging) {
  using namespace ftxui;
  const int vp = std::max(1, viewport_rows);
  Elements cells;
  cells.reserve(static_cast<size_t>(vp));
  if (total_rows <= vp) {
    for (int i = 0; i < vp; ++i) {
      cells.push_back(text(" "));
    }
    return vbox(std::move(cells)) | size(WIDTH, EQUAL, 1);
  }
  const int thumb_h = std::clamp((vp * vp) / total_rows, 1, vp);
  const int max_scroll = std::max(1, total_rows - vp);
  const int travel = vp - thumb_h;
  const int thumb_top =
      std::clamp((scroll_y * travel + max_scroll / 2) / max_scroll, 0, travel);
  const Color thumb_color = dragging ? Color::Cyan : Color::GrayDark;
  for (int i = 0; i < vp; ++i) {
    if (i >= thumb_top && i < thumb_top + thumb_h) {
      cells.push_back(text("┃") | color(thumb_color));
    } else {
      cells.push_back(text(" "));
    }
  }
  return vbox(std::move(cells)) | size(WIDTH, EQUAL, 1);
}

}  // namespace

int RunViewer(org::OrgDocument& doc, const ViewerOptions& initial_options) {
  using namespace ftxui;

  ViewerOptions options = initial_options;
  FlowControlGuard flow_guard;
  const bool kitty_active =
      options.use_kitty && TerminalSupportsKittyGraphics();

  ftxui_org::OrgViewModel org_view;
  std::vector<SourceSegment> segments;
  std::vector<std::string> marked_ids;
  std::error_code startup_cwd_ec;
  const std::filesystem::path startup_cwd =
      startup_cwd_ec ? std::filesystem::path{}
                     : std::filesystem::current_path(startup_cwd_ec);
  const auto session_dir = [&]() -> std::filesystem::path {
    return options.file_path.empty() ? std::filesystem::path{}
                                     : options.file_path.parent_path();
  };
  const auto effective_cwd = [&]() -> std::filesystem::path {
    return org::ResolveSessionCwd(
        doc, session_dir(), startup_cwd_ec ? std::filesystem::path{} : startup_cwd);
  };
  std::string last_disk_content = doc.raw_source;
  if (!startup_cwd_ec && !startup_cwd.empty() &&
      !doc.GetFileKeyword("CWD").has_value()) {
    const std::string pre = org::GetDocumentPreamble(doc);
    const std::string next_pre =
        pre.empty() ? ("#+CWD: " + startup_cwd.string())
                    : (pre + "\n#+CWD: " + startup_cwd.string());
    org::SetDocumentPreamble(doc, next_pre);
  }
  std::vector<std::string> skipped_schedule_logs;
  const size_t skipped_schedules = org::SkipOverdueSchedules(
      doc, std::chrono::system_clock::now(), &skipped_schedule_logs);
  for (const auto& entry : skipped_schedule_logs) {
    util::Log().info("schedule skipped overdue on startup: {}", entry);
  }
  const size_t recovered_stale = org::RecoverStaleRunningNodes(doc);
  if (recovered_stale > 0) {
    util::Log().info("recovered {} stale running/waiting node(s) on startup",
                     recovered_stale);
  }
  if (!options.file_path.empty()) {
    const std::string init_title(
        doc.GetFileKeyword("TITLE").value_or(options.display_name));
    RecordRecentSession(options.file_path, init_title,
                        effective_cwd().string());
  }

  bool modal_create_cwd_open = false;
  std::filesystem::path modal_create_cwd_path;
  int modal_create_cwd_choice = 0;  // 0 = create, 1 = cancel
  Box modal_cwd_box;
  Box modal_cwd_create_box;
  Box modal_cwd_cancel_box;

  uint64_t modal_approval_id = 0;
  int modal_approval_choice = 0;  // 0 = allow once, 1 = allow session, 2 = deny
  Box modal_approval_allow_box;
  Box modal_approval_always_box;
  Box modal_approval_deny_box;
  uint64_t modal_question_id = 0;
  int modal_question_cursor = 0;
  std::vector<bool> modal_question_checked;
  std::string modal_question_other;
  bool modal_question_typing_other = false;
  Box modal_question_box;
  std::vector<Box> modal_question_opt_boxes;
  Box modal_question_other_box;
  Box modal_question_submit_box;
  Box modal_question_cancel_box;

  bool thread_mode = false;
  std::string thread_root_target;
  std::string narrow_root_id;
  std::unordered_set<std::string> saved_folded_outside_narrow;
  struct JumpLocation {
    std::string node_id;
    size_t rel_byte = 0;
    int offset_in_vp = 0;
    std::string narrow_root_id;
    bool thread_mode = false;
    std::string thread_root_target;
    std::string footnote_name;
  };
  std::vector<JumpLocation> jump_history;
  org::DocHistory doc_history;
  bool checkbox_tx_pending = false;
  org::DocSnapshot checkbox_tx_before;
  bool show_properties = false;
  bool show_thinking = false;
  bool show_help = false;
  bool help_initialized = false;
  org::OrgDocument help_doc;
  ftxui_org::OrgViewModel help_view;
  Box modal_help_box;
  struct HelpJumpEntry {
    int line = 0;
    int scroll_y = 0;
    std::string footnote_name;
  };
  std::vector<HelpJumpEntry> help_jump_stack;
  bool show_agenda = false;
  ftxui_org::OrgViewModel agenda_view;
  Box modal_agenda_box;
  enum class SchedFocus {
    Calendar,
    Hour,
    Minute,
    Repeat,
    Apply,
    Clear,
    Cancel,
  };
  bool modal_sched_open = false;
  int modal_sched_kind = 0;  // 0 = SCHEDULED, 1 = DEADLINE
  std::string modal_sched_target_id;
  bool modal_sched_had_existing = false;
  int modal_sched_year = 2026;
  int modal_sched_month = 1;
  int modal_sched_day = 1;
  int modal_sched_hour = 9;
  int modal_sched_minute = 0;
  std::vector<org::OrgRepeater> modal_sched_repeaters;
  int modal_sched_rep_idx = 0;
  SchedFocus modal_sched_focus = SchedFocus::Calendar;
  int modal_sched_digit_buf = -1;
  Box modal_sched_box;
  Box modal_sched_tab_sched_box;
  Box modal_sched_tab_dead_box;
  Box modal_sched_cal_box;
  Box modal_sched_prev_month_box;
  Box modal_sched_next_month_box;
  std::array<Box, 32> modal_sched_day_boxes{};
  Box modal_sched_hour_up_box;
  Box modal_sched_hour_box;
  Box modal_sched_hour_down_box;
  Box modal_sched_min_up_box;
  Box modal_sched_min_box;
  Box modal_sched_min_down_box;
  Box modal_sched_rep_prev_box;
  Box modal_sched_rep_box;
  Box modal_sched_rep_next_box;
  Box modal_sched_apply_box;
  Box modal_sched_clear_box;
  Box modal_sched_cancel_box;
  llm::GlobalConfigCache global_config_cache;
  Lang ui_lang = [&]() {
    const auto lang_path = DefaultLangConfigPath();
    std::error_code ec;
    if (std::filesystem::exists(lang_path, ec) && !ec) {
      return LoadSavedLang(lang_path);
    }
    const auto gcfg = global_config_cache.Get();
    if (const auto raw = gcfg.GetDefault("LANG")) {
      if (const auto parsed = ParseLangCode(*raw)) {
        return *parsed;
      }
    }
    return Lang::En;
  }();
  auto tr = [&](TextKey key) -> std::string {
    return std::string(Tr(ui_lang, key));
  };
  bool modal_lang_open = false;
  int modal_lang_choice = 0;
  Box modal_lang_box;
  Box modal_lang_en_box;
  Box modal_lang_ru_box;
  bool modal_profile_open = false;
  int modal_profile_scope = 0;  // 0 = session preamble, 1 = current node/branch
  int modal_profile_choice = 0;
  std::string modal_profile_target_id;
  llm::GlobalConfig modal_profile_cfg;
  Box modal_profile_box;
  Box modal_profile_scope_session_box;
  Box modal_profile_scope_branch_box;
  std::vector<Box> modal_profile_row_boxes;
  struct ActiveCompactionInfo {
    std::string after_node_id;
    std::string drop_user_node_id;
  };
  bool plan_mode = false;
  bool modal_revert_open = false;
  int modal_revert_choice = 1;  // 0 = overwrite, 1 = cancel (safe default)
  std::string modal_revert_conflict_path;
  std::vector<std::string> modal_revert_pending_ids;
  Box modal_revert_box;
  Box modal_revert_ok_box;
  Box modal_revert_cancel_box;
  bool modal_sessions_open = false;
  int modal_sessions_tab = 0;  // 0 = Recent/Sessions, 1 = Templates, 2 = Search
  int modal_sessions_choice = 0;
  std::string modal_sessions_query;
  std::vector<RecentSessionEntry> modal_sessions_list;
  std::vector<SessionTemplate> modal_sessions_templates;
  std::vector<CrossSessionHit> modal_sessions_hits;
  Box modal_sessions_box;
  Box modal_sessions_tab0_box;
  Box modal_sessions_tab1_box;
  Box modal_sessions_tab2_box;
  std::vector<Box> modal_sessions_row_boxes;
  std::unordered_map<std::string, ActiveCompactionInfo> active_compactions;
  std::unordered_map<std::string, std::string> active_run_targets;
  std::unordered_map<std::string, uint64_t> active_subagent_calls;
  bool dirty = (recovered_stale > 0);
  bool external_conflict = false;
  bool dragging_scrollbar = false;
  CapturedMouse scroll_capture;

  PromptMode prompt_mode = PromptMode::None;
  bool prompt_open = false;
  std::string prompt_buf;
  int prompt_cursor = 0;
  std::string prompt_target_id;
  std::vector<std::string> prompt_merge_ids;
  std::string search_query;
  std::vector<uint32_t> search_hits;
  int search_idx = -1;
  bool filter_active = false;
  std::string filter_query;
  bool filter_was_active = false;
  std::string filter_prev_query;
  std::unordered_set<std::string> saved_folded_before_filter;
  std::unordered_set<std::string> saved_body_folded_before_filter;
  std::vector<std::string> filter_match_ids;
  int filter_idx = -1;
  std::string transient_note = [&]() -> std::string {
    if (skipped_schedules > 0) {
      return tr(TextKey::NoteSkippedOverduePrefix) +
             std::to_string(skipped_schedules) +
             tr(TextKey::NoteSkippedOverdueSuffix);
    }
    if (recovered_stale > 0) {
      return tr(TextKey::NoteRecoveredStalePrefix) +
             std::to_string(recovered_stale) +
             tr(TextKey::NoteRecoveredStaleSuffix);
    }
    return {};
  }();
  std::string last_key_debug;
  auto build_schedule_footer_badge = [&]() -> std::string {
    const auto now = std::chrono::system_clock::now();
    std::optional<org::OrgTimestamp> earliest;
    size_t urgent_deadlines = 0;
    const auto soon = now + std::chrono::hours(24);
    std::unordered_set<std::string> visited;
    std::function<void(const std::string&)> dfs = [&](const std::string& id) {
      if (!visited.insert(id).second) {
        return;
      }
      const org::OrgNode* n = doc.Find(id);
      if (!n) {
        return;
      }
      const org::NodePlanning plan = org::ExtractNodePlanning(doc, *n);
      if (org::IsNodeScheduleEligible(doc, *n) && plan.scheduled &&
          plan.scheduled->active) {
        if (!earliest || plan.scheduled->time_point < earliest->time_point) {
          earliest = *plan.scheduled;
        }
      }
      if (!org::IsNodeClosedHeading(*n) && plan.deadline &&
          plan.deadline->active && plan.deadline->time_point <= soon) {
        ++urgent_deadlines;
      }
      for (const auto& cid : n->children) {
        dfs(cid);
      }
    };
    for (const auto& rid : doc.root_ids) {
      dfs(rid);
    }
    std::string out;
    if (earliest) {
      const auto delta = std::chrono::duration_cast<std::chrono::seconds>(
          earliest->time_point - now);
      out = tr(TextKey::FooterSchedPrefix) +
            FormatShortScheduleClock(*earliest, now);
      if (delta.count() > 0 && delta < std::chrono::hours(24)) {
        out += " (" + FormatRelativeDurationLocalized(ui_lang, delta) + ")";
      } else if (delta.count() <= 0) {
        out += " (" + tr(TextKey::FooterSchedDue) + ")";
      }
    }
    if (urgent_deadlines > 0) {
      if (!out.empty()) {
        out += "  ";
      }
      out += tr(TextKey::FooterDeadlineUrgent) + " (" +
             std::to_string(urgent_deadlines) + ")";
    }
    return out;
  };

  Box scrollbar_box;
  Box modal_media_box;
  auto screen = ScreenInteractive::Fullscreen();
  screen.ForceHandleCtrlC(false);
  // Route background wakeups through FTXUI's mutex-protected TaskQueue instead
  // of App::PostEvent (which appends to an unlocked MultiReceiverBuffer) and
  // coalesce pending wakes to at most one queued Event::Custom per frame.
  std::atomic<bool> wakeup_pending{false};
  auto post_wakeup = [&]() {
    if (!wakeup_pending.exchange(true, std::memory_order_acq_rel)) {
      screen.Post(Event::Custom);
    }
  };
  llm::RunManager llm_runner([&] { post_wakeup(); });
  llm_runner.SetGlobalConfigGetter([&]() { return global_config_cache.Get(); });
  std::string draft_new_node_id;
  std::optional<org::DocSnapshot> draft_undo_before;
  screen.ForceHandleCtrlZ(false);

  std::mutex scheduler_mu;
  std::condition_variable scheduler_cv;
  bool scheduler_stop = false;
  bool scheduler_dirty = false;
  bool scheduler_notified = false;
  std::optional<std::chrono::system_clock::time_point> scheduler_next_wakeup;
  std::thread scheduler_thread([&] {
    std::unique_lock<std::mutex> lock(scheduler_mu);
    while (!scheduler_stop) {
      scheduler_dirty = false;
      if (!scheduler_next_wakeup.has_value()) {
        scheduler_cv.wait(lock, [&] { return scheduler_stop || scheduler_dirty; });
        continue;
      }
      if (scheduler_notified) {
        // Wait for resync_scheduler() or re-poke gently while deferred (e.g.
        // edit mode, open modal, or overlapping run on the same target).
        const bool interrupted = scheduler_cv.wait_for(
            lock, std::chrono::seconds(1),
            [&] { return scheduler_stop || scheduler_dirty; });
        if (scheduler_stop || interrupted) {
          continue;
        }
        lock.unlock();
        post_wakeup();
        lock.lock();
        continue;
      }
      const auto now = std::chrono::system_clock::now();
      const auto target = *scheduler_next_wakeup;
      const auto wake = std::min(target, now + std::chrono::seconds(30));
      if (wake > now) {
        const bool interrupted = scheduler_cv.wait_until(
            lock, wake, [&] { return scheduler_stop || scheduler_dirty; });
        if (scheduler_stop || interrupted) {
          continue;
        }
      }
      const auto after = std::chrono::system_clock::now();
      if (after < wake) {
        continue;
      }
      if (after >= target) {
        scheduler_notified = true;
      }
      lock.unlock();
      post_wakeup();
      lock.lock();
    }
  });
  auto resync_scheduler = [&]() {
    const auto next =
        org::NextScheduledWakeup(doc, std::chrono::system_clock::now());
    {
      const std::lock_guard<std::mutex> lock(scheduler_mu);
      scheduler_next_wakeup = next;
      scheduler_dirty = true;
      scheduler_notified = false;
    }
    scheduler_cv.notify_one();
  };

  // Software 1 Hz (500 ms on / 500 ms off) block-caret blink timer so the
  // hardware terminal cursor stays hidden and cannot flicker when FTXUI emits
  // \x1b[?25l / \x1b[?25h around redraws (e.g. animated GIF/video frames).
  constexpr auto kBlinkHalfPeriod = std::chrono::milliseconds(500);
  std::mutex blink_mu;
  std::condition_variable blink_cv;
  bool blink_stop = false;
  bool blink_active = false;
  auto blink_epoch = std::chrono::steady_clock::now();
  std::thread blink_thread([&] {
    std::unique_lock<std::mutex> lock(blink_mu);
    while (!blink_stop) {
      if (!blink_active) {
        blink_cv.wait(lock, [&] { return blink_stop || blink_active; });
        continue;
      }
      const auto now = std::chrono::steady_clock::now();
      const auto elapsed =
          std::max(std::chrono::steady_clock::duration::zero(), now - blink_epoch);
      const auto next_half = (elapsed / kBlinkHalfPeriod) + 1;
      const auto deadline = blink_epoch + next_half * kBlinkHalfPeriod;
      if (blink_cv.wait_until(lock, deadline) == std::cv_status::timeout &&
          !blink_stop && blink_active) {
        lock.unlock();
        post_wakeup();
        lock.lock();
      }
    }
  });
  auto update_caret_blink = [&](bool active, bool reset_phase) {
    bool notify = false;
    {
      const std::lock_guard<std::mutex> lock(blink_mu);
      if (blink_active != active) {
        blink_active = active;
        if (active) {
          blink_epoch = std::chrono::steady_clock::now();
          notify = true;
        }
      } else if (active && reset_phase) {
        blink_epoch = std::chrono::steady_clock::now();
        notify = true;
      }
    }
    if (notify) {
      blink_cv.notify_one();
    }
  };
  auto is_caret_on = [&]() -> bool {
    const std::lock_guard<std::mutex> lock(blink_mu);
    if (!blink_active) {
      return true;
    }
    const auto elapsed = std::max(
        std::chrono::steady_clock::duration::zero(),
        std::chrono::steady_clock::now() - blink_epoch);
    return ((elapsed / kBlinkHalfPeriod) % 2) == 0;
  };

  auto editor_slot = Container::Vertical({});
  Component editor_terminal;
  bool editor_exit_pending = false;
  bool editor_is_preamble = false;
  std::string editor_node_id;
  size_t editor_consumed_children = 0;
  std::filesystem::path editor_temp_path;
  std::string editor_initial_text;
  uint64_t editor_temp_seq = 0;

  std::mutex babel_mu;
  std::thread babel_thread;
  std::atomic<bool> babel_cancel{false};
  bool babel_running = false;
  bool babel_done = false;
  std::string babel_lang;
  std::string babel_node_id;
  size_t babel_block_index = 0;
  std::string babel_code;
  std::optional<util::BabelOutcome> babel_pending_outcome;

  bool edit_mode = false;
  int edit_mode_col = 0;
  bool dragging_edit_selection = false;
  CapturedMouse edit_drag_capture;
  std::string internal_clipboard;
  bool inline_edit_preamble = false;
  std::string inline_edit_node_id;
  size_t inline_edit_consumed_children = 0;
  using InnerFoldState = org::InnerFoldState;
  std::string inline_edit_initial_text;
  uint32_t inline_edit_start = 0;
  uint32_t inline_edit_sep_pos = 0;
  bool inline_inserted_nl = false;
  std::unordered_set<std::string> inline_edit_folded;
  std::unordered_set<std::string> inline_edit_body_folded;
  std::vector<InnerFoldState> inline_edit_inner_folds;

  std::unique_ptr<ftxui_org::MediaManager> modal_media;
  ftxui_org::LinkSpan modal_link;
  std::string modal_mime;
  bool modal_media_animated = false;

  std::unique_ptr<ftxui_org::MediaManager> media_manager;
  if (kitty_active) {
    media_manager = std::make_unique<ftxui_org::MediaManager>(
        options.file_path.parent_path(),
        [&] { post_wakeup(); });
    org_view.SetMediaHooks(media_manager->MakeHooks());
  }

  auto close_media_modal = [&]() {
    if (!modal_media) {
      return;
    }
    modal_media->Shutdown();
    modal_media.reset();
    modal_mime.clear();
    modal_media_animated = false;
    modal_media_box = Box{};
    if (media_manager && !editor_terminal) {
      media_manager->SetPausedAll(false);
    }
  };

  auto reap_editor_if_done = [&]() {
    if (!editor_exit_pending) {
      return;
    }
    editor_exit_pending = false;
    editor_slot->DetachAllChildren();
    editor_terminal.reset();
    if (media_manager && !modal_media) {
      media_manager->SetPausedAll(false);
    }
  };

  auto remove_editor_temp = [&]() {
    if (!editor_temp_path.empty()) {
      std::error_code ec;
      std::filesystem::remove(editor_temp_path, ec);
      editor_temp_path.clear();
    }
    editor_is_preamble = false;
    editor_node_id.clear();
    editor_consumed_children = 0;
    editor_initial_text.clear();
  };

  auto open_media_modal = [&](const std::filesystem::path& path,
                              const std::string& mime) {
    close_media_modal();
    std::error_code ec;
    const std::filesystem::path abs = std::filesystem::absolute(path, ec);
    modal_link = {};
    modal_link.kind = ftxui_org::LinkKind::File;
    modal_link.target = "file:" + (ec ? path.string() : abs.string());
    modal_mime = mime;
    modal_media_animated = false;
    modal_media_box = Box{};
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
    modal_media = std::make_unique<ftxui_org::MediaManager>(
        std::filesystem::path{},
        [&] { post_wakeup(); });
    modal_media->SetAllowUpscale(true);
    modal_media->OnVisibleChanged({modal_link.target});
  };

  auto open_editor_modal = [&](const std::filesystem::path& path,
                               int line = 0,
                               int column = 0) {
    close_media_modal();
    editor_exit_pending = false;
    editor_slot->DetachAllChildren();
    editor_terminal.reset();
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
    TerminalOptions term_opt;
    term_opt.command = util::BuildEditorCommand(path, line, column);
    term_opt.on_exit = [&]() {
      editor_exit_pending = true;
      post_wakeup();
    };
    editor_terminal = EmbeddedTerminal(std::move(term_opt));
    editor_slot->Add(editor_terminal);
    editor_terminal->TakeFocus();
  };

  auto term_size = [&]() -> Dimensions {
    const Dimensions sz = Terminal::Size();
    return {
        sz.dimx > 0 ? sz.dimx : std::max(1, screen.dimx()),
        sz.dimy > 0 ? sz.dimy : std::max(1, screen.dimy()),
    };
  };

  auto show_filter_footer = [&]() -> bool {
    return filter_active && !(prompt_open && prompt_mode == PromptMode::Filter);
  };

  auto active_node_id = [&]() -> std::string {
    if (segments.empty()) {
      return {};
    }
    const auto& snap = org_view.Snapshot();
    const int line = std::clamp(org_view.CursorSourceLine(), 0,
                                std::max(0, snap.LineCount() - 1));
    const size_t byte = snap.line_starts[static_cast<size_t>(line)];
    std::string matched;
    for (const auto& seg : segments) {
      if (byte >= seg.view_start) {
        matched = seg.node_id;
      } else {
        break;
      }
    }
    return matched.empty() ? segments.front().node_id : matched;
  };

  auto format_compact_tokens = [](int64_t n) -> std::string {
    char buf[32];
    if (n >= 1'000'000) {
      std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(n) / 1e6);
      return buf;
    }
    if (n >= 100'000) {
      std::snprintf(buf, sizeof(buf), "%lldk", static_cast<long long>((n + 500) / 1000));
      return buf;
    }
    if (n >= 1'000) {
      std::snprintf(buf, sizeof(buf), "%.1fk", static_cast<double>(n) / 1e3);
      return buf;
    }
    return std::to_string(n);
  };
  auto build_context_footer_badge = [&]() -> std::string {
    const std::string cur_id = active_node_id();
    if (cur_id.empty() || !doc.Find(cur_id)) {
      return {};
    }
    const auto gcfg = global_config_cache.Get();
    const auto cfg_res = llm::ResolveConfig(doc, cur_id, &gcfg);
    const auto m = llm::ComputeBranchContextMetrics(
        doc, cur_id, cfg_res.Ok() ? &cfg_res.config : nullptr);
    const int64_t eff = m.EffectiveContextTokens();
    const bool show_cost = m.cost_usd.has_value() && *m.cost_usd >= 0.0001;
    if (eff <= 0 && !show_cost) {
      return {};
    }
    std::string out;
    if (m.context_window > 0 && eff > 0) {
      const int pct = static_cast<int>(
          std::min<int64_t>(999, (eff * 100) / m.context_window));
      out = "ctx " + format_compact_tokens(eff) + "/" +
            format_compact_tokens(m.context_window) + " (" +
            std::to_string(pct) + "%)";
    } else if (m.last_input_tokens > 0) {
      out = "ctx " + format_compact_tokens(eff);
    }
    if (show_cost) {
      char cbuf[32];
      if (*m.cost_usd < 0.01) {
        std::snprintf(cbuf, sizeof(cbuf), "$%.4f", *m.cost_usd);
      } else {
        std::snprintf(cbuf, sizeof(cbuf), "$%.2f", *m.cost_usd);
      }
      if (!out.empty()) {
        out += " · ";
      }
      out += cbuf;
    }
    return out;
  };

  auto show_footer_note = [&]() -> bool {
    return edit_mode || org_view.IsEditing() || external_conflict ||
           babel_running || llm_runner.ActiveCount() > 0 || plan_mode ||
           !transient_note.empty() || !narrow_root_id.empty() ||
           show_filter_footer() || !build_schedule_footer_badge().empty() ||
           !build_context_footer_badge().empty() ||
           (options.debug_keys && !last_key_debug.empty());
  };

  auto pane_rows = [&]() -> int {
    const int reserved = (prompt_open ? 1 : 0) + (show_footer_note() ? 1 : 0);
    return std::max(1, term_size().dimy - reserved);
  };

  auto content_width = [&]() -> int {
    // Reserve 1 left blank margin, 1 right blank margin, and 1 scrollbar column.
    return std::max(1, term_size().dimx - 3);
  };

  auto find_segment = [&](std::string_view id) -> const SourceSegment* {
    for (const auto& seg : segments) {
      if (seg.node_id == id) {
        return &seg;
      }
    }
    return nullptr;
  };

  auto snapshot_folded_node_ids = [&]() -> std::unordered_set<std::string> {
    std::unordered_set<std::string> out;
    for (const auto& seg : segments) {
      const int line =
          org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
      if (org_view.IsLineFolded(line)) {
        out.insert(seg.node_id);
      }
    }
    return out;
  };

  auto snapshot_body_folded_node_ids = [&]() -> std::unordered_set<std::string> {
    std::unordered_set<std::string> out;
    for (const auto& seg : segments) {
      const int line =
          org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
      if (org_view.IsLineBodyFolded(line)) {
        out.insert(seg.node_id);
      }
    }
    return out;
  };

  auto snapshot_inner_folds = [&]() -> std::vector<InnerFoldState> {
    std::vector<InnerFoldState> out;
    const auto& snap = org_view.Snapshot();
    for (const auto& f : snap.folds) {
      if (f.kind == ftxui_org::FoldKind::Section || f.start_line < 0 ||
          f.start_line >= snap.LineCount()) {
        continue;
      }
      const size_t b = snap.line_starts[static_cast<size_t>(f.start_line)];
      for (const auto& seg : segments) {
        if (b >= seg.view_start && b < seg.view_start + seg.length) {
          const int head_line =
              org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
          if (f.start_line > head_line) {
            out.push_back({seg.node_id, f.start_line - head_line,
                           org_view.IsLineFolded(f.start_line)});
          }
          break;
        }
      }
    }
    return out;
  };

  auto restore_inner_folds = [&](const std::vector<InnerFoldState>& states,
                                 std::string_view skip_node_id) {
    if (states.empty()) {
      return;
    }
    const auto& snap = org_view.Snapshot();
    std::unordered_set<int> non_section_starts;
    non_section_starts.reserve(snap.folds.size());
    for (const auto& f : snap.folds) {
      if (f.kind != ftxui_org::FoldKind::Section) {
        non_section_starts.insert(f.start_line);
      }
    }
    for (const auto& st : states) {
      if (!skip_node_id.empty() && st.node_id == skip_node_id) {
        continue;
      }
      const auto* seg = find_segment(st.node_id);
      if (!seg) {
        continue;
      }
      const int head_line =
          org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
      const int target_line = head_line + st.rel_line;
      if (non_section_starts.contains(target_line)) {
        org_view.SetLineFolded(target_line, st.folded);
      }
    }
  };

  auto current_scope_roots = [&]() -> std::vector<std::string> {
    if (!narrow_root_id.empty() && doc.Find(narrow_root_id)) {
      return {narrow_root_id};
    }
    return doc.root_ids;
  };

  auto apply_fold_sets =
      [&](const std::unordered_set<std::string>& folded_ids,
          const std::unordered_set<std::string>& body_folded_ids) {
        std::unordered_set<int> body_lines;
        for (const auto& seg : segments) {
          const int line =
              org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
          const bool fold = folded_ids.contains(seg.node_id);
          org_view.SetLineFolded(line, fold);
          if (!fold && body_folded_ids.contains(seg.node_id)) {
            body_lines.insert(line);
          }
        }
        org_view.SetBodyFoldedLines(std::move(body_lines));
      };

  auto refresh_sparse_matches = [&]() {
    if (!filter_active || thread_mode) {
      return;
    }
    const std::string prev_match =
        (filter_idx >= 0 &&
         filter_idx < static_cast<int>(filter_match_ids.size()))
            ? filter_match_ids[static_cast<size_t>(filter_idx)]
            : std::string{};
    const auto parsed = org::ParseSparseQuery(filter_query);
    if (parsed.Empty()) {
      filter_match_ids.clear();
      filter_idx = -1;
      org_view.ClearHighlightedLines();
      return;
    }
    const auto res =
        org::EvaluateSparseTree(doc, parsed, current_scope_roots());
    filter_match_ids = res.matched_ids;
    std::unordered_set<int> hl_lines;
    for (const auto& seg : segments) {
      if (res.matched_set.contains(seg.node_id)) {
        hl_lines.insert(
            org_view.LineForByte(static_cast<uint32_t>(seg.view_start)));
      }
    }
    org_view.SetHighlightedLines(std::move(hl_lines));
    if (filter_match_ids.empty()) {
      filter_idx = -1;
    } else if (!prev_match.empty()) {
      auto it = std::find(filter_match_ids.begin(), filter_match_ids.end(),
                          prev_match);
      filter_idx = (it != filter_match_ids.end())
                       ? static_cast<int>(it - filter_match_ids.begin())
                       : std::clamp(filter_idx, 0,
                                    static_cast<int>(filter_match_ids.size()) - 1);
    } else {
      filter_idx = 0;
    }
  };

  auto merge_folded_for_widen = [&]() {
    std::unordered_set<std::string> merged = saved_folded_outside_narrow;
    for (const auto& seg : segments) {
      merged.erase(seg.node_id);
    }
    for (const auto& id : snapshot_folded_node_ids()) {
      merged.insert(id);
    }
    saved_folded_outside_narrow.clear();
    return merged;
  };

  auto refresh_readonly_headlines = [&]() {
    std::unordered_set<int> readonly_heads;
    const auto& snap = org_view.Snapshot();
    const auto& hl_lines = snap.headline_lines;
    for (const auto& seg : segments) {
      if (!org::IsNodeReadOnly(doc, seg.node_id)) {
        continue;
      }
      const size_t seg_end = seg.view_start + seg.length;
      const int start_ln =
          org_view.LineForByte(static_cast<uint32_t>(seg.view_start));
      readonly_heads.insert(start_ln);
      auto it = std::lower_bound(hl_lines.begin(), hl_lines.end(), start_ln);
      for (; it != hl_lines.end(); ++it) {
        const uint32_t lb = snap.line_starts[static_cast<size_t>(*it)];
        if (lb >= seg_end) {
          break;
        }
        if (lb >= seg.view_start) {
          readonly_heads.insert(*it);
        }
      }
    }
    org_view.SetReadonlyHeadlineLines(std::move(readonly_heads));
  };

  bool last_loaded_thread_mode = false;
  std::string last_loaded_narrow_root_id;
  auto load_document_into_view =
      [&](bool use_initial_collapsed,
          const std::unordered_set<std::string>& preserve_folded) {
        const int prev_cw = content_width();
        const int prev_vp = pane_rows();
        const int prev_scroll = org_view.ScrollY();
        std::string prev_anchor_id;
        int prev_anchor_offset = -1;
        const bool in_preamble =
            segments.empty() ||
            org_view.CursorSourceLine() <
                org_view.LineForByte(
                    static_cast<uint32_t>(segments.front().view_start));
        if (!use_initial_collapsed && !in_preamble) {
          prev_anchor_id = active_node_id();
          if (const auto* seg = find_segment(prev_anchor_id)) {
            const int old_line =
                org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
            if (const auto hit =
                    org_view.FindVisibleRowForLine(old_line, prev_cw)) {
              const int off = hit->visual_row - prev_scroll;
              if (off >= 0 && off < prev_vp) {
                prev_anchor_offset = off;
              }
            }
          }
        }
        const auto prev_body_folded =
            (filter_active && !thread_mode) ? snapshot_body_folded_node_ids()
                                            : std::unordered_set<std::string>{};
        segments.clear();
        std::string text_source;
        int base_level = 1;

        if (!narrow_root_id.empty() && !doc.Find(narrow_root_id)) {
          narrow_root_id.clear();
          saved_folded_outside_narrow.clear();
        }
        const bool same_view_mode =
            (thread_mode == last_loaded_thread_mode &&
             narrow_root_id == last_loaded_narrow_root_id);
        last_loaded_thread_mode = thread_mode;
        last_loaded_narrow_root_id = narrow_root_id;

        if (thread_mode && !thread_root_target.empty()) {
          TreeState helper(doc);
          for (const auto& id : helper.BuildThreadPath(thread_root_target)) {
            const auto* n = doc.Find(id);
            if (!n) continue;
            const std::string_view slice = doc.NodeRawSlice(*n);
            if (slice.empty()) continue;
            if (!text_source.empty()) {
              text_source += "\n\n";
            }
            segments.push_back(
                {n->id, text_source.size(), n->own_start_byte, slice.size()});
            text_source.append(slice);
          }
        } else if (!narrow_root_id.empty()) {
          if (const auto* root = doc.Find(narrow_root_id)) {
            base_level = root->level;
          }
          std::unordered_set<std::string> visited;
          std::function<void(const std::string&)> collect =
              [&](const std::string& id) {
                if (!visited.insert(id).second) return;
                const auto* n = doc.Find(id);
                if (!n) return;
                const std::string_view slice = doc.NodeRawSlice(*n);
                if (!text_source.empty()) {
                  text_source += "\n\n";
                }
                segments.push_back(
                    {n->id, text_source.size(), n->own_start_byte, slice.size()});
                text_source.append(slice);
                for (const auto& cid : n->children) {
                  collect(cid);
                }
              };
          collect(narrow_root_id);
        } else {
          text_source = doc.raw_source;
          std::unordered_set<std::string> visited;
          std::function<void(const std::string&)> collect =
              [&](const std::string& id) {
                if (!visited.insert(id).second) return;
                const auto* n = doc.Find(id);
                if (!n) return;
                const std::string_view slice = doc.NodeRawSlice(*n);
                segments.push_back(
                    {n->id, n->own_start_byte, n->own_start_byte, slice.size()});
                for (const auto& cid : n->children) {
                  collect(cid);
                }
              };
          for (const auto& rid : doc.root_ids) {
            collect(rid);
          }
        }

        org_view.SetSource(std::move(text_source), /*apply_default_folds=*/true);
        org_view.SetIndentBaseLevel(base_level);
        refresh_readonly_headlines();
        org_view.SetPropertiesFolded(!show_properties);
        org_view.SetDrawerFolded("THINKING", !show_thinking);
        if (!thread_mode) {
          for (const auto& seg : segments) {
            const auto* n = doc.Find(seg.node_id);
            if (!n) continue;
            const bool should_fold = use_initial_collapsed
                                         ? n->collapsed
                                         : preserve_folded.contains(seg.node_id);
            if (should_fold) {
              org_view.SetLineFolded(
                  org_view.LineForByte(static_cast<uint32_t>(seg.view_start)),
                  true);
            }
          }
          if (filter_active && !prev_body_folded.empty()) {
            std::unordered_set<int> body_lines;
            for (const auto& seg : segments) {
              if (!preserve_folded.contains(seg.node_id) &&
                  prev_body_folded.contains(seg.node_id)) {
                body_lines.insert(
                    org_view.LineForByte(static_cast<uint32_t>(seg.view_start)));
              }
            }
            org_view.SetBodyFoldedLines(std::move(body_lines));
          }
          refresh_sparse_matches();
        }
        if (!use_initial_collapsed && same_view_mode) {
          int target_scroll = prev_scroll;
          if (!prev_anchor_id.empty() && prev_anchor_offset >= 0) {
            if (const auto* seg = find_segment(prev_anchor_id)) {
              const int new_line =
                  org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
              if (const auto hit =
                      org_view.FindVisibleRowForLine(new_line, prev_cw)) {
                target_scroll = hit->visual_row - prev_anchor_offset;
              }
            }
          }
          org_view.SetScrollY(target_scroll, prev_cw, prev_vp);
        }
        resync_scheduler();
      };

  auto jump_to_node = [&](std::string_view id) -> bool {
    const auto* seg = find_segment(id);
    if (!seg) return false;
    return org_view.RevealAndJumpToByte(static_cast<uint32_t>(seg->view_start),
                                        content_width(), pane_rows());
  };

  auto jump_to_node_top = [&](std::string_view id) -> bool {
    if (!jump_to_node(id)) {
      return false;
    }
    org_view.SetScrollY(org_view.CursorVisualRow(), content_width(),
                        pane_rows());
    return true;
  };

  auto capture_doc_snapshot = [&]() -> org::DocSnapshot {
    org::DocSnapshot snap;
    snap.doc = doc;
    snap.cursor_node_id = active_node_id();
    if (const auto* seg = find_segment(snap.cursor_node_id)) {
      const int head_line =
          org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
      snap.cursor_rel_line = std::max(0, org_view.CursorSourceLine() - head_line);
    }
    snap.scroll_y = org_view.ScrollY();
    snap.offset_in_vp = org_view.CursorVisualRow() - snap.scroll_y;
    snap.folded_ids = snapshot_folded_node_ids();
    snap.body_folded_ids = snapshot_body_folded_node_ids();
    snap.inner_folds = snapshot_inner_folds();
    snap.marked_ids = marked_ids;
    snap.narrow_root_id = narrow_root_id;
    snap.saved_folded_outside_narrow = saved_folded_outside_narrow;
    snap.thread_mode = thread_mode;
    snap.thread_root_target = thread_root_target;
    return snap;
  };

  auto restore_doc_snapshot = [&](org::DocSnapshot target) {
    const auto folded = target.folded_ids;
    const auto body_folded = target.body_folded_ids;
    const auto inner_folds = target.inner_folds;
    doc = std::move(target.doc);
    marked_ids = std::move(target.marked_ids);
    narrow_root_id = std::move(target.narrow_root_id);
    saved_folded_outside_narrow = std::move(target.saved_folded_outside_narrow);
    thread_mode = target.thread_mode;
    thread_root_target = std::move(target.thread_root_target);
    dirty = (doc.raw_source != last_disk_content);
    search_query.clear();
    search_hits.clear();
    search_idx = -1;
    if (filter_active) {
      saved_folded_before_filter.clear();
      saved_body_folded_before_filter.clear();
      filter_active = false;
      filter_query.clear();
      filter_was_active = false;
      filter_prev_query.clear();
      filter_match_ids.clear();
      filter_idx = -1;
      org_view.ClearHighlightedLines();
    }
    const int cw = content_width();
    const int vp = pane_rows();
    load_document_into_view(/*use_initial_collapsed=*/false, folded);
    if (!thread_mode) {
      apply_fold_sets(folded, body_folded);
      restore_inner_folds(inner_folds, {});
    }
    if (const auto* seg = find_segment(target.cursor_node_id)) {
      const auto& view_snap = org_view.Snapshot();
      const int head_line =
          org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
      const size_t last_byte =
          seg->view_start + (seg->length > 0 ? seg->length - 1 : 0);
      const int last_line = org_view.LineForByte(static_cast<uint32_t>(last_byte));
      const int target_line = std::clamp(head_line + target.cursor_rel_line,
                                         head_line, last_line);
      org_view.RevealAndJumpToByte(
          view_snap.line_starts[static_cast<size_t>(target_line)], cw, vp);
      const int cur_vrow = org_view.CursorVisualRow();
      int scroll = target.scroll_y;
      if (cur_vrow < scroll) {
        scroll = cur_vrow;
      } else if (cur_vrow >= scroll + vp) {
        const int off = std::clamp(target.offset_in_vp, 0, vp - 1);
        scroll = cur_vrow - off;
      }
      org_view.SetScrollY(scroll, cw, vp);
    } else {
      org_view.SetScrollY(target.scroll_y, cw, vp);
    }
  };

  auto undo_document = [&]() {
    if (llm_runner.ActiveCount() > 0) {
      transient_note = tr(TextKey::NoteCancelRunningLlm);
      return;
    }
    if (auto prev = doc_history.Undo(capture_doc_snapshot())) {
      restore_doc_snapshot(std::move(*prev));
      transient_note = tr(TextKey::NoteUndo);
    } else {
      transient_note = tr(TextKey::NoteNothingToUndo);
    }
  };

  auto redo_document = [&]() {
    if (llm_runner.ActiveCount() > 0) {
      transient_note = tr(TextKey::NoteCancelRunningLlm);
      return;
    }
    if (auto next = doc_history.Redo(capture_doc_snapshot())) {
      restore_doc_snapshot(std::move(*next));
      transient_note = tr(TextKey::NoteRedo);
    } else {
      transient_note = tr(TextKey::NoteNothingToRedo);
    }
  };

  auto apply_sparse_filter = [&](std::string_view raw_query, bool jump_first) {
    if (thread_mode) {
      return;
    }
    const auto parsed = org::ParseSparseQuery(raw_query);
    if (parsed.Empty()) {
      apply_fold_sets(saved_folded_before_filter,
                      saved_body_folded_before_filter);
      filter_match_ids.clear();
      filter_idx = -1;
      org_view.ClearHighlightedLines();
      return;
    }
    const auto res =
        org::EvaluateSparseTree(doc, parsed, current_scope_roots());
    apply_fold_sets(res.folded_ids, res.body_folded_ids);
    std::unordered_set<int> hl_lines;
    for (const auto& seg : segments) {
      if (res.matched_set.contains(seg.node_id)) {
        hl_lines.insert(
            org_view.LineForByte(static_cast<uint32_t>(seg.view_start)));
      }
    }
    org_view.SetHighlightedLines(std::move(hl_lines));
    filter_match_ids = res.matched_ids;
    if (filter_match_ids.empty()) {
      filter_idx = -1;
      return;
    }
    if (jump_first) {
      filter_idx = 0;
      jump_to_node_top(filter_match_ids[0]);
    } else {
      filter_idx = std::clamp(filter_idx, 0,
                              static_cast<int>(filter_match_ids.size()) - 1);
    }
  };

  auto exit_sparse_filter = [&](bool restore_folds) {
    const std::string cur = active_node_id();
    const int prev_scroll = org_view.ScrollY();
    const int prev_offset_in_vp = org_view.CursorVisualRow() - prev_scroll;
    const auto saved_folded = std::move(saved_folded_before_filter);
    const auto saved_body_folded = std::move(saved_body_folded_before_filter);
    saved_folded_before_filter.clear();
    saved_body_folded_before_filter.clear();
    filter_active = false;
    filter_query.clear();
    filter_was_active = false;
    filter_prev_query.clear();
    filter_match_ids.clear();
    filter_idx = -1;
    org_view.ClearHighlightedLines();
    if (!restore_folds || thread_mode) {
      org_view.ClearBodyFoldedLines();
      return;
    }
    apply_fold_sets(saved_folded, saved_body_folded);
    const int cw = content_width();
    const int vp = pane_rows();
    if (!cur.empty()) {
      // Keep pre-filter folded ancestors collapsed by anchoring the cursor on
      // the outermost folded ancestor enclosing cur, if any.
      std::string anchor = cur;
      std::string walk = cur;
      std::unordered_set<std::string> seen;
      while (!walk.empty() && seen.insert(walk).second) {
        const auto* node = doc.Find(walk);
        if (!node || node->parent_id.empty()) {
          break;
        }
        const std::string& pid = node->parent_id;
        if (!find_segment(pid)) {
          break;
        }
        if (saved_folded.contains(pid)) {
          anchor = pid;
        }
        walk = pid;
      }
      if (const auto* seg = find_segment(anchor)) {
        org_view.RevealAndJumpToByte(static_cast<uint32_t>(seg->view_start), cw,
                                     vp);
        const int target_scroll =
            (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
                ? (org_view.CursorVisualRow() - prev_offset_in_vp)
                : prev_scroll;
        org_view.SetScrollY(target_scroll, cw, vp);
      }
    }
  };

  auto maybe_prompt_create_cwd = [&](const std::string& prev_cwd_raw) {
    const std::string next_cwd_raw = org::GetTrimmedCwdKeyword(doc);
    if (next_cwd_raw.empty() || next_cwd_raw == prev_cwd_raw) {
      return;
    }
    const std::filesystem::path resolved = effective_cwd();
    if (resolved.empty()) {
      return;
    }
    std::error_code ec;
    if (std::filesystem::is_directory(resolved, ec)) {
      return;
    }
    if (std::filesystem::exists(resolved, ec)) {
      transient_note = tr(TextKey::NoteCwdNotDir);
      return;
    }
    modal_create_cwd_path = resolved;
    modal_create_cwd_choice = 0;
    modal_create_cwd_open = true;
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
  };

  auto reap_editor_temp_commit = [&]() {
    if (editor_temp_path.empty()) {
      return;
    }
    const bool was_preamble = editor_is_preamble;
    const std::string target_id = editor_node_id;
    const size_t consumed = editor_consumed_children;
    const std::string initial = editor_initial_text;
    std::string updated;
    bool read_ok = false;
    {
      std::ifstream in(editor_temp_path, std::ios::binary);
      if (in) {
        updated.assign(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
        read_ok = true;
      }
    }
    remove_editor_temp();
    if (!read_ok || updated == initial) {
      return;
    }
    const auto folded = snapshot_folded_node_ids();
    org::DocSnapshot before = capture_doc_snapshot();
    if (was_preamble) {
      const std::string prev_cwd_raw = org::GetTrimmedCwdKeyword(doc);
      org::SetDocumentPreamble(doc, updated);
      doc_history.PushUndo(std::move(before));
      dirty = true;
      load_document_into_view(false, folded);
      org_view.JumpTop();
      maybe_prompt_create_cwd(prev_cwd_raw);
    } else if (org::SetNodeRawSubtreeBody(doc, target_id, consumed, updated)) {
      doc_history.PushUndo(std::move(before));
      dirty = true;
      load_document_into_view(false, folded);
      jump_to_node(target_id);
    }
  };

  auto reap_babel_if_done = [&]() {
    bool finished = false;
    {
      const std::lock_guard<std::mutex> lock(babel_mu);
      finished = babel_done;
    }
    if (finished) {
      if (babel_thread.joinable()) {
        babel_thread.join();
      }
      const std::lock_guard<std::mutex> lock(babel_mu);
      babel_running = false;
      babel_done = false;
    }
    if (babel_running || org_view.IsEditing()) {
      return;
    }
    std::optional<util::BabelOutcome> outcome_opt;
    std::string node_id;
    size_t block_index = 0;
    std::string code;
    {
      const std::lock_guard<std::mutex> lock(babel_mu);
      if (!babel_pending_outcome.has_value()) {
        return;
      }
      outcome_opt = std::move(babel_pending_outcome);
      babel_pending_outcome.reset();
      node_id = std::move(babel_node_id);
      block_index = babel_block_index;
      code = std::move(babel_code);
      babel_node_id.clear();
      babel_code.clear();
      babel_lang.clear();
    }
    const auto& outcome = *outcome_opt;
    if (outcome.modify_document) {
      if (!doc.Find(node_id)) {
        transient_note = "babel target changed";
        return;
      }
      const std::string old_body = org::GetNodeRawBody(doc, node_id);
      const auto updated = util::UpsertBabelResultInBody(
          old_body, block_index, code, outcome.formatted_result);
      if (!updated.has_value()) {
        transient_note = "babel target changed";
        return;
      }
      if (*updated != old_body) {
        const std::string cur_node = active_node_id();
        const auto* old_seg = find_segment(cur_node);
        const int old_head_line =
            old_seg
                ? org_view.LineForByte(static_cast<uint32_t>(old_seg->view_start))
                : 0;
        const int rel_line =
            std::max(0, org_view.CursorSourceLine() - old_head_line);
        const int prev_scroll = org_view.ScrollY();
        const auto folded = snapshot_folded_node_ids();
        const int cw = content_width();
        const int vp = pane_rows();
        org::DocSnapshot before = capture_doc_snapshot();
        if (org::SetNodeRawBody(doc, node_id, *updated)) {
          doc_history.PushUndo(std::move(before));
          dirty = true;
          load_document_into_view(false, folded);
          if (const auto* new_seg = find_segment(cur_node)) {
            const auto& snap = org_view.Snapshot();
            const int new_head_line =
                org_view.LineForByte(static_cast<uint32_t>(new_seg->view_start));
            const size_t last_byte =
                new_seg->view_start +
                (new_seg->length > 0 ? new_seg->length - 1 : 0);
            const int new_last_line =
                org_view.LineForByte(static_cast<uint32_t>(last_byte));
            const int target_line =
                std::clamp(new_head_line + rel_line, new_head_line, new_last_line);
            org_view.RevealAndJumpToByte(
                snap.line_starts[static_cast<size_t>(target_line)], cw, vp);
          }
          org_view.SetScrollY(prev_scroll, cw, vp);
        }
      }
    }
    if (!outcome.notice.empty()) {
      transient_note = outcome.notice;
    }
  };

  auto trigger_babel_run_or_cancel = [&]() {
    reap_babel_if_done();
    if (babel_running) {
      babel_cancel.store(true, std::memory_order_relaxed);
      transient_note = tr(TextKey::NoteCancelling);
      return;
    }
    const auto blk = org_view.CodeBlockAtLine(org_view.CursorSourceLine());
    if (!blk.has_value() || blk->block_type != "src") {
      transient_note = tr(TextKey::NoteNoSrcBlock);
      return;
    }
    const std::string cur = active_node_id();
    const auto* node = doc.Find(cur);
    const auto* seg = find_segment(cur);
    if (!node || !seg) {
      return;
    }
    if (org::IsNodeReadOnly(doc, node->id)) {
      transient_note = tr(TextKey::NoteReadOnly);
      return;
    }
    if (!util::IsBabelLanguageSupported(blk->language)) {
      transient_note = blk->language.empty()
                           ? "missing src language"
                           : "unsupported lang: " + blk->language;
      return;
    }
    const auto& snap = org_view.Snapshot();
    const int seg_start_line =
        org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
    const size_t seg_end_byte =
        seg->view_start + (seg->length > 0 ? seg->length - 1 : 0);
    const int seg_end_line =
        org_view.LineForByte(static_cast<uint32_t>(seg_end_byte));
    if (blk->start_line < seg_start_line || blk->end_line > seg_end_line) {
      return;
    }
    size_t block_idx = 0;
    for (const auto& other : snap.blocks) {
      if (other.block_type == "src" && other.start_line >= seg_start_line &&
          other.end_line <= seg_end_line && other.start_line < blk->start_line) {
        ++block_idx;
      }
    }
    std::string code;
    for (int ln = blk->content_start_line; ln <= blk->content_end_line; ++ln) {
      if (ln > blk->content_start_line) {
        code.push_back('\n');
      }
      code += org::UnescapeOrgLine(snap.LineText(ln), /*block_mode=*/true);
    }

    util::BabelRequest req;
    req.language = blk->language;
    req.header_args = blk->header_args;
    req.code = code;
    req.session_path = options.file_path;
    req.working_dir = effective_cwd();

    babel_cancel.store(false, std::memory_order_relaxed);
    {
      const std::lock_guard<std::mutex> lock(babel_mu);
      babel_running = true;
      babel_done = false;
      babel_lang = req.language;
      babel_node_id = cur;
      babel_block_index = block_idx;
      babel_code = std::move(code);
      babel_pending_outcome.reset();
    }
    if (babel_thread.joinable()) {
      babel_thread.join();
    }
    babel_thread = std::thread([&, req = std::move(req)]() {
      util::BabelOutcome res = util::RunBabelBlock(req, babel_cancel);
      {
        const std::lock_guard<std::mutex> lock(babel_mu);
        babel_pending_outcome = std::move(res);
        babel_done = true;
      }
      post_wakeup();
    });
  };

  struct EditableRegion {
    bool valid = false;
    std::string root_id;
    size_t consumed = 0;
    uint32_t edit_start = 0;
    uint32_t edit_end = 0;
    bool inserted_nl = false;
    uint32_t sep_pos = 0;
  };

  auto unfold_consumed_raw_children =
      [&](const std::string& root_id, size_t consumed,
          std::unordered_set<std::string>* drop_folded = nullptr,
          std::unordered_set<std::string>* drop_body_folded = nullptr,
          uint32_t shift_after = std::numeric_limits<uint32_t>::max(),
          uint32_t shift_bytes = 0) {
        const auto* root = doc.Find(root_id);
        if (!root || consumed == 0) {
          return;
        }
        const size_t limit = std::min(consumed, root->children.size());
        std::unordered_set<std::string> visited;
        std::function<void(const std::string&)> unfold_sub =
            [&](const std::string& id) {
              if (!visited.insert(id).second) return;
              if (drop_folded) drop_folded->erase(id);
              if (drop_body_folded) drop_body_folded->erase(id);
              const auto* seg = find_segment(id);
              if (seg) {
                uint32_t view_start = static_cast<uint32_t>(seg->view_start);
                if (shift_bytes > 0 && view_start >= shift_after) {
                  view_start += shift_bytes;
                }
                const int head_line = org_view.LineForByte(view_start);
                if (org_view.IsLineFolded(head_line) ||
                    org_view.IsLineBodyFolded(head_line)) {
                  org_view.SetLineFolded(head_line, false);
                }
            const auto& snap = org_view.Snapshot();
            if (head_line + 1 < snap.LineCount() &&
                snap.line_starts[static_cast<size_t>(head_line + 1)] <
                    seg->view_start + seg->length &&
                org_view.IsLineFolded(head_line + 1)) {
              std::string_view next_line = snap.LineText(head_line + 1);
              while (!next_line.empty() &&
                     (next_line.front() == ' ' || next_line.front() == '\t')) {
                next_line.remove_prefix(1);
              }
              while (!next_line.empty() &&
                     (next_line.back() == ' ' || next_line.back() == '\t' ||
                      next_line.back() == '\r')) {
                next_line.remove_suffix(1);
              }
              if (org::EqualsIgnoreCaseAscii(next_line, ":PROPERTIES:")) {
                org_view.SetLineFolded(head_line + 1, false);
              }
            }
          }
          if (const auto* node = doc.Find(id)) {
            for (const auto& cid : node->children) {
              unfold_sub(cid);
            }
          }
        };
    for (size_t i = 0; i < limit; ++i) {
      unfold_sub(root->children[i]);
    }
  };

  auto resolve_editable_region = [&](const std::string& cur_id,
                                     bool insert_nl_if_empty) -> EditableRegion {
    EditableRegion out;
    const auto* cur_node = doc.Find(cur_id);
    if (!cur_node || org::IsNodeReadOnly(doc, cur_node->id)) {
      return out;
    }
    const std::string root_id = cur_node->id;
    const auto* root = cur_node;
    const auto* root_seg = find_segment(root_id);
    if (!root || !root_seg) {
      return out;
    }
    size_t consumed =
        thread_mode ? 0 : org::LeadingEditableRawChildCount(doc, root_id);
    const SourceSegment* last_seg = nullptr;
    if (consumed > 0) {
      std::string last_id = root->children[consumed - 1];
      std::unordered_set<std::string> visited;
      visited.insert(last_id);
      while (const auto* dn = doc.Find(last_id)) {
        if (dn->children.empty() || !visited.insert(dn->children.back()).second) {
          break;
        }
        last_id = dn->children.back();
      }
      last_seg = find_segment(last_id);
      if (!last_seg) {
        consumed = 0;
      }
    }
    const std::string& view_src = org_view.Snapshot().source;
    const size_t root_len =
        root_seg->view_start <= view_src.size()
            ? std::min(root_seg->length, view_src.size() - root_seg->view_start)
            : 0;
    const std::string_view root_slice(view_src.data() + root_seg->view_start,
                                      root_len);
    const size_t hdr = org::NodeHeaderEndOffset(root_slice);
    const size_t abs_hdr = root_seg->view_start + hdr;
    if (consumed > 0) {
      const size_t last_len =
          last_seg->view_start <= view_src.size()
              ? std::min(last_seg->length, view_src.size() - last_seg->view_start)
              : 0;
      const size_t last_end = last_seg->view_start + last_len;
      if (abs_hdr >= last_end || view_src[abs_hdr] != '\n') {
        return out;
      }
      out.valid = true;
      out.root_id = root_id;
      out.consumed = consumed;
      out.edit_start = static_cast<uint32_t>(abs_hdr + 1);
      out.edit_end = static_cast<uint32_t>(last_end);
      return out;
    }
    if (hdr < root_slice.size() && root_slice[hdr] == '\n') {
      out.valid = true;
      out.root_id = root_id;
      out.consumed = 0;
      out.edit_start = static_cast<uint32_t>(abs_hdr + 1);
      out.edit_end = static_cast<uint32_t>(root_seg->view_start + root_slice.size());
      return out;
    }
    if (!insert_nl_if_empty) {
      return out;
    }
    const uint32_t ins = static_cast<uint32_t>(abs_hdr);
    org_view.ReplaceRange(ins, ins, "\n");
    out.valid = true;
    out.root_id = root_id;
    out.consumed = 0;
    out.edit_start = ins + 1;
    out.edit_end = ins + 1;
    out.inserted_nl = true;
    out.sep_pos = ins;
    return out;
  };

  auto cursor_in_preamble = [&]() -> bool {
    if (thread_mode || !narrow_root_id.empty()) {
      return false;
    }
    if (segments.empty()) {
      return true;
    }
    const auto& snap = org_view.Snapshot();
    const int line = std::clamp(org_view.CursorSourceLine(), 0,
                                std::max(0, snap.LineCount() - 1));
    return snap.line_starts[static_cast<size_t>(line)] <
           segments.front().view_start;
  };

  auto resolve_preamble_region = [&]() -> EditableRegion {
    EditableRegion out;
    if (thread_mode || !narrow_root_id.empty()) {
      return out;
    }
    const std::string& view_src = org_view.Snapshot().source;
    size_t end = segments.empty()
                     ? view_src.size()
                     : std::min(segments.front().view_start, view_src.size());
    while (end > 0 &&
           (view_src[end - 1] == '\n' || view_src[end - 1] == '\r')) {
      const size_t nl = view_src.rfind('\n', end - 1);
      const size_t ls = (nl == std::string::npos) ? 0 : nl + 1;
      bool blank = true;
      for (size_t i = ls; i < end; ++i) {
        if (view_src[i] != ' ' && view_src[i] != '\t' && view_src[i] != '\r' &&
            view_src[i] != '\n') {
          blank = false;
          break;
        }
      }
      if (!blank) {
        break;
      }
      end = (nl == std::string::npos) ? 0 : nl;
    }
    while (end > 0 &&
           (view_src[end - 1] == '\r' || view_src[end - 1] == '\n')) {
      --end;
    }
    out.valid = true;
    out.edit_start = 0;
    out.edit_end = static_cast<uint32_t>(end);
    return out;
  };

  auto begin_inline_edit = [&]() {
    auto pre_folded = snapshot_folded_node_ids();
    auto pre_body_folded = snapshot_body_folded_node_ids();
    auto pre_inner_folds = snapshot_inner_folds();
    const bool in_preamble = cursor_in_preamble();
    EditableRegion region;
    if (in_preamble) {
      region = resolve_preamble_region();
    } else {
      const std::string cur = active_node_id();
      const auto* n = doc.Find(cur);
      if (!n) {
        return;
      }
      if (org::IsNodeReadOnly(doc, n->id)) {
        transient_note = tr(TextKey::NoteReadOnly);
        return;
      }
      region = resolve_editable_region(cur, /*insert_nl_if_empty=*/true);
    }
    if (!region.valid) {
      return;
    }
    const int cur_line = org_view.CursorSourceLine();
    if (!in_preamble) {
      if (const auto* root_seg = find_segment(region.root_id)) {
        const int head_line =
            org_view.LineForByte(static_cast<uint32_t>(root_seg->view_start));
        if (org_view.IsLineFolded(head_line) ||
            org_view.IsLineBodyFolded(head_line)) {
          org_view.SetLineFolded(head_line, false);
        }
      }
      pre_folded.erase(region.root_id);
      pre_body_folded.erase(region.root_id);
      unfold_consumed_raw_children(
          region.root_id, region.consumed, &pre_folded, &pre_body_folded,
          region.inserted_nl ? region.sep_pos
                             : std::numeric_limits<uint32_t>::max(),
          region.inserted_nl ? 1u : 0u);
    }
    const auto& snap = org_view.Snapshot();
    const int clamped_line =
        std::clamp(cur_line, 0, std::max(0, snap.LineCount() - 1));
    const uint32_t line_end = snap.line_ends[static_cast<size_t>(clamped_line)];
    const uint32_t caret =
        in_preamble
            ? std::clamp(line_end, region.edit_start, region.edit_end)
            : ((!region.inserted_nl && line_end >= region.edit_start &&
                line_end <= region.edit_end)
                   ? line_end
                   : region.edit_start);
    inline_edit_preamble = in_preamble;
    inline_edit_node_id = region.root_id;
    inline_edit_consumed_children = region.consumed;
    inline_edit_start = region.edit_start;
    inline_inserted_nl = region.inserted_nl;
    inline_edit_sep_pos = region.sep_pos;
    inline_edit_initial_text = snap.source.substr(
        region.edit_start, region.edit_end - region.edit_start);
    const int vp = edit_mode ? pane_rows() : std::max(1, pane_rows() - 1);
    if (org_view.BeginInlineEdit(region.edit_start, region.edit_end, caret,
                                 content_width(), vp)) {
      inline_edit_folded = std::move(pre_folded);
      inline_edit_body_folded = std::move(pre_body_folded);
      inline_edit_inner_folds = std::move(pre_inner_folds);
      edit_mode = true;
      edit_mode_col = org_view.CaretVisualColumn();
    } else {
      inline_edit_preamble = false;
    }
  };

  auto sync_inline_edit_to_cursor = [&](int preferred_col) {
    if (!edit_mode || org_view.IsEditing()) {
      return;
    }
    const bool in_preamble = cursor_in_preamble();
    const std::string cur = in_preamble ? std::string{} : active_node_id();
    const int cw = content_width();
    const int vp = pane_rows();
    const auto& rows = org_view.Rows(cw);
    const int vrow = org_view.CursorVisualRow();
    if (vrow < 0 || vrow >= static_cast<int>(rows.size())) {
      return;
    }
    const auto row = rows[static_cast<size_t>(vrow)];
    if (row.media_row >= 0 || org_view.IsLineFolded(row.source_line)) {
      return;
    }
    const EditableRegion region =
        in_preamble ? resolve_preamble_region()
                    : resolve_editable_region(cur, /*insert_nl_if_empty=*/false);
    if (!region.valid) {
      return;
    }
    if (row.byte_end < region.edit_start || row.byte_start > region.edit_end) {
      return;
    }
    if (!in_preamble) {
      unfold_consumed_raw_children(region.root_id, region.consumed);
    }
    const std::string& view_src = org_view.Snapshot().source;
    inline_edit_preamble = in_preamble;
    inline_edit_node_id = region.root_id;
    inline_edit_consumed_children = region.consumed;
    inline_edit_start = region.edit_start;
    inline_inserted_nl = false;
    inline_edit_sep_pos = 0;
    inline_edit_initial_text = view_src.substr(
        region.edit_start, region.edit_end - region.edit_start);
    const int indent = row.indent_cols;
    if (org_view.BeginInlineEdit(region.edit_start, region.edit_end,
                                 std::max(region.edit_start, row.byte_start), cw,
                                 vp)) {
      inline_edit_folded = snapshot_folded_node_ids();
      inline_edit_body_folded = snapshot_body_folded_node_ids();
      inline_edit_inner_folds = snapshot_inner_folds();
      org_view.MoveCaretToVisualPos(org_view.CursorVisualRow(),
                                    indent + std::max(0, preferred_col), cw);
    }
  };

  auto commit_inline_edit = [&]() -> bool {
    if (!org_view.IsEditing()) {
      return false;
    }
    const int prev_scroll = org_view.ScrollY();
    const int prev_offset_in_vp = org_view.CursorVisualRow() - prev_scroll;
    const bool was_preamble = inline_edit_preamble;
    inline_edit_preamble = false;
    const std::string node_id = std::move(inline_edit_node_id);
    const size_t consumed = inline_edit_consumed_children;
    inline_edit_node_id.clear();
    inline_edit_consumed_children = 0;
    const uint32_t caret = org_view.CaretByte();
    const size_t rel_caret = (caret >= inline_edit_start)
                                 ? static_cast<size_t>(caret - inline_edit_start)
                                 : 0;
    const std::string edited(org_view.EditedText());
    auto folded = std::move(inline_edit_folded);
    auto body_folded = std::move(inline_edit_body_folded);
    auto inner_folds = std::move(inline_edit_inner_folds);
    inline_edit_folded.clear();
    inline_edit_body_folded.clear();
    inline_edit_inner_folds.clear();
    auto reload_preserving_folds = [&]() {
      load_document_into_view(false, folded);
      if (filter_active && !thread_mode) {
        apply_fold_sets(folded, body_folded);
      }
      restore_inner_folds(inner_folds, was_preamble ? std::string_view{}
                                                    : std::string_view(node_id));
    };
    org_view.EndInlineEdit();
    const bool is_draft =
        (!draft_new_node_id.empty() && draft_new_node_id == node_id);
    std::optional<org::DocSnapshot> pending_draft_undo;
    if (is_draft) {
      pending_draft_undo = std::move(draft_undo_before);
      draft_undo_before.reset();
      draft_new_node_id.clear();
    }
    if (is_draft) {
      inline_inserted_nl = false;
      inline_edit_initial_text.clear();
      const int cw = content_width();
      const int vp = pane_rows();
      if (!HasNonWhitespace(edited)) {
        org::DeleteSubtree(doc, node_id);
        std::string restore_id;
        if (pending_draft_undo.has_value()) {
          restore_id = pending_draft_undo->cursor_node_id;
          thread_mode = pending_draft_undo->thread_mode;
          thread_root_target = pending_draft_undo->thread_root_target;
          narrow_root_id = pending_draft_undo->narrow_root_id;
        }
        dirty = (doc.raw_source != last_disk_content);
        reload_preserving_folds();
        if (!restore_id.empty()) {
          jump_to_node(restore_id);
        }
        return false;
      }
      auto [new_title, new_body] = SplitDraftTitleAndBody(edited);
      if (const auto* n = doc.Find(node_id); n && n->title.empty() &&
                                             !new_title.empty()) {
        org::RenameNode(doc, node_id, new_title);
        org::SetNodeRawSubtreeBody(doc, node_id, consumed, new_body);
      } else {
        org::SetNodeRawSubtreeBody(doc, node_id, consumed, edited);
      }
      if (pending_draft_undo.has_value()) {
        doc_history.PushUndo(std::move(*pending_draft_undo));
      }
      dirty = true;
      reload_preserving_folds();
      jump_to_node(node_id);
      org_view.SetScrollY(org_view.ScrollY(), cw, vp);
      return true;
    }
    if (edited == inline_edit_initial_text) {
      if (inline_inserted_nl) {
        org_view.ReplaceRange(inline_edit_sep_pos, inline_edit_sep_pos + 1, "");
        inline_inserted_nl = false;
      }
      inline_edit_initial_text.clear();
      return false;
    }
    inline_inserted_nl = false;
    inline_edit_initial_text.clear();
    const int cw = content_width();
    const int vp = pane_rows();
    org::DocSnapshot before = capture_doc_snapshot();
    before.folded_ids = folded;
    before.body_folded_ids = body_folded;
    before.cursor_node_id = node_id;
    before.scroll_y = prev_scroll;
    before.offset_in_vp = prev_offset_in_vp;
    if (was_preamble) {
      const std::string prev_cwd_raw = org::GetTrimmedCwdKeyword(doc);
      org::SetDocumentPreamble(doc, edited);
      doc_history.PushUndo(std::move(before));
      dirty = true;
      reload_preserving_folds();
      const size_t new_sz = org_view.Snapshot().source.size();
      const uint32_t target =
          static_cast<uint32_t>(std::min(rel_caret, new_sz));
      org_view.RevealAndJumpToByte(target, cw, vp);
      const int target_scroll =
          (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
              ? (org_view.CursorVisualRow() - prev_offset_in_vp)
              : prev_scroll;
      org_view.SetScrollY(target_scroll, cw, vp);
      maybe_prompt_create_cwd(prev_cwd_raw);
      return true;
    }
    if (!org::SetNodeRawSubtreeBody(doc, node_id, consumed, edited)) {
      reload_preserving_folds();
      org_view.SetScrollY(prev_scroll, cw, vp);
      return false;
    }
    doc_history.PushUndo(std::move(before));
    dirty = true;
    reload_preserving_folds();
    if (const auto* seg = find_segment(node_id)) {
      const auto* n = doc.Find(node_id);
      const std::string_view new_slice = n ? doc.NodeRawSlice(*n) : std::string_view{};
      const size_t new_hdr = org::NodeHeaderEndOffset(new_slice);
      const size_t body_off =
          (new_hdr < new_slice.size() && new_slice[new_hdr] == '\n')
              ? new_hdr + 1
              : new_hdr;
      const size_t non_nl_before = static_cast<size_t>(std::count_if(
          edited.begin(),
          edited.begin() + static_cast<std::ptrdiff_t>(
                               std::min(rel_caret, edited.size())),
          [](char c) { return c != '\n' && c != '\r'; }));
      const std::string& new_src = org_view.Snapshot().source;
      size_t target = (non_nl_before == 0 && new_hdr == new_slice.size())
                          ? seg->view_start
                          : std::min(seg->view_start + body_off, new_src.size());
      size_t seen = 0;
      while (target < new_src.size() && seen < non_nl_before) {
        if (new_src[target] != '\n' && new_src[target] != '\r') {
          ++seen;
        }
        ++target;
      }
      org_view.RevealAndJumpToByte(static_cast<uint32_t>(target), cw, vp);
      const int target_scroll =
          (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
              ? (org_view.CursorVisualRow() - prev_offset_in_vp)
              : prev_scroll;
      org_view.SetScrollY(target_scroll, cw, vp);
    } else {
      org_view.SetScrollY(prev_scroll, cw, vp);
    }
    return true;
  };

  auto open_node_external_editor = [&](const std::string& node_id,
                                       bool as_preamble = false) {
    std::string root_id;
    size_t consumed = 0;
    std::string initial;
    if (as_preamble) {
      initial = org::GetDocumentPreamble(doc);
    } else {
      const auto* n = doc.Find(node_id);
      if (!n) {
        return;
      }
      if (org::IsNodeReadOnly(doc, n->id)) {
        transient_note = tr(TextKey::NoteReadOnly);
        return;
      }
      root_id = n->id;
      consumed =
          thread_mode ? 0 : org::LeadingEditableRawChildCount(doc, root_id);
      initial = org::GetNodeRawSubtreeBody(doc, root_id, consumed);
    }
    if (!initial.empty() && initial.back() != '\n') {
      initial.push_back('\n');
    }
    std::error_code ec;
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
      transient_note = "temp dir error";
      return;
    }
    std::filesystem::path tmp_path;
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
      tmp_path = tmp_dir / ("orgness-node-" + std::to_string(::getpid()) + "-" +
                            std::to_string(++editor_temp_seq) + ".org");
      fd = ::open(tmp_path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                  0600);
      if (fd >= 0 || errno != EEXIST) {
        break;
      }
    }
    if (fd < 0) {
      transient_note = "cannot create temp file";
      return;
    }
    size_t written = 0;
    while (written < initial.size()) {
      const ssize_t w =
          ::write(fd, initial.data() + written, initial.size() - written);
      if (w < 0) {
        if (errno == EINTR) continue;
        break;
      }
      written += static_cast<size_t>(w);
    }
    const int close_rc = ::close(fd);
    const bool ok = (written == initial.size()) && (close_rc == 0);
    if (!ok) {
      std::filesystem::remove(tmp_path, ec);
      transient_note = "cannot write temp file";
      return;
    }
    remove_editor_temp();
    editor_is_preamble = as_preamble;
    editor_node_id = root_id;
    editor_consumed_children = consumed;
    editor_temp_path = tmp_path;
    editor_initial_text = std::move(initial);
    open_editor_modal(tmp_path);
  };

  auto scroll_from_mouse_y = [&](int mouse_y) {
    const int vp = pane_rows();
    const int total = org_view.TotalVisualRows(content_width());
    if (total <= vp) {
      org_view.SetScrollY(0, content_width(), vp);
      return;
    }
    const int rel = std::clamp(mouse_y - scrollbar_box.y_min, 0, vp - 1);
    const int max_scroll = total - vp;
    const int target = (vp > 1) ? (rel * max_scroll) / (vp - 1) : 0;
    org_view.SetScrollY(target, content_width(), vp);
  };

  auto capture_jump_location =
      [&](std::string footnote_name = {},
          std::optional<uint32_t> explicit_byte = std::nullopt) -> JumpLocation {
    JumpLocation loc;
    loc.node_id = active_node_id();
    loc.offset_in_vp = org_view.CursorVisualRow() - org_view.ScrollY();
    loc.narrow_root_id = narrow_root_id;
    loc.thread_mode = thread_mode;
    loc.thread_root_target = thread_root_target;
    loc.footnote_name = std::move(footnote_name);
    if (const auto* seg = find_segment(loc.node_id)) {
      const auto& snap = org_view.Snapshot();
      const int line = std::clamp(org_view.CursorSourceLine(), 0,
                                  std::max(0, snap.LineCount() - 1));
      const size_t byte =
          explicit_byte.has_value()
              ? static_cast<size_t>(*explicit_byte)
              : (snap.line_starts.empty()
                     ? 0
                     : static_cast<size_t>(
                           snap.line_starts[static_cast<size_t>(line)]));
      loc.rel_byte = (byte >= seg->view_start) ? (byte - seg->view_start) : 0;
    }
    return loc;
  };

  auto push_jump_location = [&](JumpLocation loc) {
    if (loc.node_id.empty()) {
      return;
    }
    constexpr size_t kMaxJumpHistory = 64;
    if (jump_history.size() >= kMaxJumpHistory) {
      jump_history.erase(jump_history.begin());
    }
    jump_history.push_back(std::move(loc));
  };

  auto widen_to_full_document = [&]() {
    const auto restored = !narrow_root_id.empty()
                              ? merge_folded_for_widen()
                              : std::unordered_set<std::string>{};
    thread_mode = false;
    narrow_root_id.clear();
    load_document_into_view(/*use_initial_collapsed=*/false, restored);
  };

  auto restore_jump_location = [&](const JumpLocation& loc) -> bool {
    if (!doc.Find(loc.node_id)) {
      return false;
    }
    if (loc.thread_mode && !loc.thread_root_target.empty() &&
        doc.Find(loc.thread_root_target)) {
      if (!thread_mode || thread_root_target != loc.thread_root_target) {
        thread_mode = true;
        thread_root_target = loc.thread_root_target;
        narrow_root_id.clear();
        saved_folded_outside_narrow.clear();
        load_document_into_view(false, {});
      }
    } else if (!loc.narrow_root_id.empty() && doc.Find(loc.narrow_root_id)) {
      if (thread_mode || narrow_root_id != loc.narrow_root_id) {
        auto current_folded = thread_mode ? std::unordered_set<std::string>{}
                                          : snapshot_folded_node_ids();
        thread_mode = false;
        if (narrow_root_id.empty()) {
          saved_folded_outside_narrow = current_folded;
        }
        current_folded.erase(loc.narrow_root_id);
        narrow_root_id = loc.narrow_root_id;
        load_document_into_view(false, current_folded);
      }
    } else if (thread_mode || !narrow_root_id.empty()) {
      widen_to_full_document();
    }
    const auto* seg = find_segment(loc.node_id);
    if (!seg) {
      return false;
    }
    const int cw = content_width();
    const int vp = pane_rows();
    const uint32_t target_byte = static_cast<uint32_t>(
        seg->view_start + std::min(loc.rel_byte, seg->length));
    if (!org_view.RevealAndJumpToByte(target_byte, cw, vp)) {
      return false;
    }
    if (loc.offset_in_vp >= 0 && loc.offset_in_vp < vp) {
      org_view.SetScrollY(org_view.CursorVisualRow() - loc.offset_in_vp, cw, vp);
    }
    const int line = org_view.LineForByte(target_byte);
    for (const auto& l : org_view.LinksAtLine(line)) {
      if (target_byte >= l.start_byte && target_byte < l.end_byte) {
        org_view.SelectLinkAt(line, l.start_byte);
        break;
      }
    }
    return true;
  };

  auto pop_jump_history = [&]() -> bool {
    while (!jump_history.empty()) {
      const JumpLocation loc = std::move(jump_history.back());
      jump_history.pop_back();
      if (restore_jump_location(loc)) {
        return true;
      }
    }
    return false;
  };

  auto jump_to_internal_node = [&](const std::string& target_id,
                                   uint32_t origin_byte) {
    JumpLocation origin = capture_jump_location({}, origin_byte);
    if ((thread_mode || !narrow_root_id.empty()) && !find_segment(target_id)) {
      widen_to_full_document();
    }
    if (jump_to_node_top(target_id)) {
      push_jump_location(std::move(origin));
    }
  };

  auto follow_footnote = [&](const ftxui_org::LinkSpan& link) {
    if (link.kind == ftxui_org::LinkKind::FootnoteDef && !jump_history.empty() &&
        jump_history.back().footnote_name == link.target) {
      const JumpLocation loc = std::move(jump_history.back());
      jump_history.pop_back();
      if (restore_jump_location(loc)) {
        return;
      }
    }
    const auto want_kind = (link.kind == ftxui_org::LinkKind::FootnoteRef)
                               ? ftxui_org::LinkKind::FootnoteDef
                               : ftxui_org::LinkKind::FootnoteRef;
    auto find_in = [&](const ftxui_org::OrgSnapshot& snap)
        -> std::optional<ftxui_org::LinkSpan> {
      for (const auto& candidate : snap.links) {
        if (candidate.kind == want_kind && candidate.target == link.target) {
          return candidate;
        }
      }
      return std::nullopt;
    };
    JumpLocation origin = capture_jump_location(
        link.kind == ftxui_org::LinkKind::FootnoteRef ? link.target
                                                      : std::string{},
        link.start_byte);
    auto found = find_in(org_view.Snapshot());
    if (!found && (thread_mode || !narrow_root_id.empty())) {
      ftxui_org::OrgSyntax full_syntax;
      full_syntax.Parse(doc.raw_source);
      if (find_in(full_syntax.Snapshot()).has_value()) {
        widen_to_full_document();
        found = find_in(org_view.Snapshot());
      }
    }
    if (!found) {
      transient_note = "missing: fn:" + link.target;
      return;
    }
    const int cw = content_width();
    const int vp = pane_rows();
    if (org_view.RevealAndJumpToByte(found->start_byte, cw, vp)) {
      org_view.SetScrollY(org_view.CursorVisualRow(), cw, vp);
      org_view.SelectLinkAt(found->line, found->start_byte);
      push_jump_location(std::move(origin));
    }
  };

  auto try_copy_selected_url = [&]() -> bool {
    const auto link = org_view.SelectedLinkAtCursor();
    if (!link || link->kind != ftxui_org::LinkKind::Url) {
      return false;
    }
    internal_clipboard = link->target;
    WriteClipboardText(link->target);
    transient_note = tr(TextKey::NoteCopied);
    return true;
  };

  ftxui_org::OrgViewCallbacks org_callbacks;
  org_callbacks.on_follow_link = [&](const ftxui_org::LinkSpan& link) {
    if (link.kind == ftxui_org::LinkKind::Id) {
      const std::string target_id(std::string_view(link.target).substr(3));
      if (!doc.Find(target_id)) {
        transient_note = "missing: " + target_id;
        return;
      }
      jump_to_internal_node(target_id, link.start_byte);
    } else if (link.kind == ftxui_org::LinkKind::Heading) {
      const std::string target_id =
          org::FindHeadingByLinkTarget(doc, link.target);
      if (target_id.empty()) {
        std::string_view label(link.target);
        while (!label.empty() && (label.front() == '*' || label.front() == ' ')) {
          label.remove_prefix(1);
        }
        transient_note = "missing: " + std::string(label);
        return;
      }
      jump_to_internal_node(target_id, link.start_byte);
    } else if (link.kind == ftxui_org::LinkKind::FootnoteRef ||
               link.kind == ftxui_org::LinkKind::FootnoteDef) {
      follow_footnote(link);
    } else if (link.kind == ftxui_org::LinkKind::File) {
      const auto probe =
          util::ProbeFileLink(link.target, session_dir(), effective_cwd());
      switch (probe.kind) {
        case util::FileKind::Text: {
          int line = probe.line;
          const int col = probe.column;
          if (line == 0 && !probe.search.empty()) {
            line = util::FindTextAnchorLine(probe.path, probe.search);
            if (line == 0) {
              transient_note = tr(TextKey::NoteAnchorNotFound);
            }
          }
          open_editor_modal(probe.path, line, col);
          break;
        }
        case util::FileKind::Image:
        case util::FileKind::Video:
          if (!kitty_active) {
            transient_note = tr(TextKey::NoteKittyRequired);
          } else {
            open_media_modal(probe.path, probe.mime);
          }
          break;
        case util::FileKind::Missing:
          transient_note = "missing: " + probe.path.filename().string();
          break;
        case util::FileKind::Directory:
          transient_note = "directory: " + probe.path.filename().string();
          break;
        case util::FileKind::Other:
          transient_note = probe.mime.empty() ? "unsupported file" : probe.mime;
          break;
      }
    } else if (link.kind == ftxui_org::LinkKind::Url) {
      std::string err;
      if (LaunchExternalUrl(link.target, err)) {
        transient_note = tr(TextKey::NoteOpened);
      } else {
        transient_note = std::move(err);
      }
    }
  };
  org_callbacks.on_toggle_checkbox = [&](const ftxui_org::CheckboxSpan& cb,
                                         char next_state) {
    for (const auto& seg : segments) {
      if (cb.state_byte >= seg.view_start &&
          cb.state_byte < seg.view_start + seg.length) {
        const size_t doc_pos = seg.doc_start + (cb.state_byte - seg.view_start);
        if (doc_pos < doc.raw_source.size() &&
            doc.raw_source[doc_pos] != next_state) {
          if (!checkbox_tx_pending) {
            checkbox_tx_before = capture_doc_snapshot();
            checkbox_tx_pending = true;
          }
          doc.raw_source[doc_pos] = next_state;
          dirty = true;
        }
        break;
      }
    }
    const char buf[1] = {next_state};
    org_view.ReplaceRange(cb.state_byte, cb.state_byte + 1,
                          std::string_view(buf, 1));
  };
  org_callbacks.on_replace_text = [&](uint32_t start_byte,
                                      uint32_t old_end_byte,
                                      std::string_view replacement) {
    for (size_t si = 0; si < segments.size(); ++si) {
      const auto seg = segments[si];
      if (start_byte >= seg.view_start &&
          old_end_byte <= seg.view_start + seg.length) {
        const size_t doc_pos = seg.doc_start + (start_byte - seg.view_start);
        const size_t old_len = old_end_byte - start_byte;
        if (doc_pos + old_len <= doc.raw_source.size() &&
            std::string_view(doc.raw_source).substr(doc_pos, old_len) !=
                replacement) {
          if (!checkbox_tx_pending) {
            checkbox_tx_before = capture_doc_snapshot();
            checkbox_tx_pending = true;
          }
          const std::string prev_text =
              doc.raw_source.substr(doc_pos, old_len);
          org::OrgNode* edited_node = doc.Find(seg.node_id);
          std::optional<size_t> title_rel_pos;
          if (edited_node && doc_pos >= edited_node->own_start_byte) {
            const size_t nl =
                doc.raw_source.find('\n', edited_node->own_start_byte);
            if (nl == std::string::npos || doc_pos + old_len <= nl) {
              const size_t line_len =
                  (nl == std::string::npos ? doc.raw_source.size() : nl) -
                  edited_node->own_start_byte;
              const std::string_view raw_line(
                  doc.raw_source.data() + edited_node->own_start_byte,
                  line_len);
              const size_t rel_in_line = doc_pos - edited_node->own_start_byte;
              if (!edited_node->title.empty()) {
                const size_t t_off = raw_line.find(edited_node->title);
                if (t_off != std::string_view::npos && rel_in_line >= t_off &&
                    rel_in_line + old_len <=
                        t_off + edited_node->title.size()) {
                  title_rel_pos = rel_in_line - t_off;
                }
              }
            }
          }
          doc.raw_source.replace(doc_pos, old_len, replacement);
          const std::ptrdiff_t delta =
              static_cast<std::ptrdiff_t>(replacement.size()) -
              static_cast<std::ptrdiff_t>(old_len);
          const size_t old_doc_end = doc_pos + old_len;
          const size_t old_view_end = seg.view_start + seg.length;
          if (delta != 0) {
            for (auto& [nid, node] : doc.nodes) {
              (void)nid;
              if (node.own_start_byte >= old_doc_end) {
                node.own_start_byte = static_cast<size_t>(
                    static_cast<std::ptrdiff_t>(node.own_start_byte) + delta);
              }
              if (node.own_end_byte >= old_doc_end) {
                node.own_end_byte = static_cast<size_t>(
                    static_cast<std::ptrdiff_t>(node.own_end_byte) + delta);
              }
            }
            using LenT = decltype(segments[si].length);
            using ViewT = decltype(segments[si].view_start);
            using DocT = decltype(segments[si].doc_start);
            segments[si].length = static_cast<LenT>(
                static_cast<std::ptrdiff_t>(segments[si].length) + delta);
            for (size_t sj = 0; sj < segments.size(); ++sj) {
              if (sj == si) continue;
              if (segments[sj].view_start >= old_view_end) {
                segments[sj].view_start = static_cast<ViewT>(
                    static_cast<std::ptrdiff_t>(segments[sj].view_start) +
                    delta);
              }
              if (segments[sj].doc_start >= old_doc_end) {
                segments[sj].doc_start = static_cast<DocT>(
                    static_cast<std::ptrdiff_t>(segments[sj].doc_start) +
                    delta);
              }
            }
          }
          if (edited_node && title_rel_pos.has_value()) {
            edited_node->title.replace(*title_rel_pos, prev_text.size(),
                                       replacement);
          }
          dirty = true;
        }
        break;
      }
    }
    org_view.ReplaceRange(start_byte, old_end_byte, replacement);
  };
  org_callbacks.on_copy_block = [&](const ftxui_org::CodeBlockSpan&,
                                    const std::string& content) {
    CopyToClipboardOsc52(content);
    transient_note = tr(TextKey::NoteCopied);
  };

  // Workspace file cache for @path autocomplete (refreshed every 3 seconds).
  std::filesystem::path completion_cached_cwd;
  std::chrono::steady_clock::time_point completion_cache_ts{};
  std::vector<std::string> completion_cached_files;
  org_view.SetCompletionProvider(
      [&](const ftxui_org::CompletionQuery& q)
          -> std::vector<ftxui_org::CompletionItem> {
        std::vector<ftxui_org::CompletionItem> out;
        const std::string q_low = org::ToUpperAscii(q.prefix);
        const std::filesystem::path ws =
            effective_cwd().empty() ? session_dir() : effective_cwd();
        if (q.trigger == '/') {
          const auto skills = llm::DiscoverSkills(ws);
          for (const auto& sk : skills) {
            const std::string name_up = org::ToUpperAscii(sk.name);
            if (!q_low.empty() && name_up.find(q_low) == std::string::npos) {
              continue;
            }
            ftxui_org::CompletionItem item;
            item.label = "/" + sk.name;
            item.detail = TruncateDisplayCols(sk.description, 34);
            item.insert_text = "/" + sk.name + " ";
            out.push_back(std::move(item));
            if (out.size() >= 8) break;
          }
          return out;
        }
        if (q.trigger == '@' && !ws.empty()) {
          const auto now = std::chrono::steady_clock::now();
          if (ws != completion_cached_cwd ||
              (now - completion_cache_ts) > std::chrono::seconds(3)) {
            completion_cached_cwd = ws;
            completion_cache_ts = now;
            completion_cached_files.clear();
            std::error_code ec;
            auto it = std::filesystem::recursive_directory_iterator(
                ws, std::filesystem::directory_options::skip_permission_denied,
                ec);
            for (const auto end = std::filesystem::recursive_directory_iterator();
                 it != end && !ec && completion_cached_files.size() < 4000;
                 it.increment(ec)) {
              const auto& p = it->path();
              const std::string fname = p.filename().string();
              std::error_code tec;
              if (it->is_directory(tec) && !tec) {
                if (fname == ".git" || fname == "build" ||
                    fname == "node_modules" || fname.ends_with(".artifacts")) {
                  it.disable_recursion_pending();
                }
                continue;
              }
              if (it->is_regular_file(tec) && !tec &&
                  !llm::PolicyEngine::IsHardDeniedPath(p)) {
                const auto rel = p.lexically_relative(ws);
                if (!rel.empty()) {
                  completion_cached_files.push_back(rel.generic_string());
                }
              }
            }
            std::sort(completion_cached_files.begin(),
                      completion_cached_files.end());
          }
          for (const auto& rel : completion_cached_files) {
            if (!q_low.empty() &&
                org::ToUpperAscii(rel).find(q_low) == std::string::npos) {
              continue;
            }
            ftxui_org::CompletionItem item;
            item.label = rel;
            item.detail = "@file";
            item.insert_text = "[[file:" + rel + "]]";
            out.push_back(std::move(item));
            if (out.size() >= 8) break;
          }
        }
        return out;
      });

  auto org_component = ftxui_org::MakeOrgView({
      .model = &org_view,
      .callbacks = org_callbacks,
      .width = content_width,
      .height = pane_rows,
      .focused = [&] {
        return !prompt_open && !editor_terminal && !modal_media &&
               !modal_create_cwd_open && !modal_sched_open &&
               !modal_lang_open && !modal_profile_open &&
               !modal_revert_open && !modal_sessions_open &&
               !llm_runner.PendingApproval().has_value() &&
               !llm_runner.PendingQuestion().has_value() && !show_help &&
               !show_agenda;
      },
  });

  auto help_modal_dims = [&]() -> std::pair<int, int> {
    const Dimensions sz = term_size();
    const int modal_w = std::clamp(sz.dimx - 6, 20, 108);
    const int modal_h = std::max(5, sz.dimy - 4);
    return {modal_w, modal_h};
  };
  auto help_content_width = [&]() {
    return std::max(1, help_modal_dims().first - 5);
  };
  auto help_pane_rows = [&]() {
    return std::max(1, help_modal_dims().second - 2);
  };
  auto find_help_node_at = [&](uint32_t byte_off) -> const org::OrgNode* {
    const org::OrgNode* best = nullptr;
    size_t best_start = 0;
    for (const auto& [nid, node] : help_doc.nodes) {
      if (byte_off >= node.own_start_byte && byte_off < node.own_end_byte) {
        if (!best || node.own_start_byte >= best_start) {
          best = &node;
          best_start = node.own_start_byte;
        }
      }
    }
    return best;
  };
  auto push_help_jump = [&](std::string fn_name = {}) {
    if (help_jump_stack.size() >= 64) {
      help_jump_stack.erase(help_jump_stack.begin());
    }
    help_jump_stack.push_back(
        {help_view.CursorSourceLine(), help_view.ScrollY(), std::move(fn_name)});
  };
  auto pop_help_jump = [&]() {
    if (help_jump_stack.empty()) {
      return;
    }
    const HelpJumpEntry entry = std::move(help_jump_stack.back());
    help_jump_stack.pop_back();
    const auto& hsnap = help_view.Snapshot();
    if (hsnap.LineCount() <= 0) {
      return;
    }
    const int clamped = std::clamp(entry.line, 0, hsnap.LineCount() - 1);
    const int hw = help_content_width();
    const int hh = help_pane_rows();
    help_view.RevealAndJumpToByte(
        hsnap.line_starts[static_cast<size_t>(clamped)], hw, hh);
    help_view.SetScrollY(entry.scroll_y, hw, hh);
  };
  auto open_help_modal = [&]() {
    if (!help_initialized) {
      help_doc = org::ParseOrg(BuildHelpOrgSource(ui_lang));
      help_view.SetInlineMediaEnabled(false);
      help_view.SetSource(help_doc.raw_source, /*apply_default_folds=*/true);
      const auto& hl = help_view.Snapshot().headline_lines;
      help_view.SetReadonlyHeadlineLines(
          std::unordered_set<int>(hl.begin(), hl.end()));
      help_initialized = true;
    }
    help_jump_stack.clear();
    help_view.ClearHoveredLink();
    help_view.JumpTop();
    show_help = true;
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
  };
  auto close_help_modal = [&]() {
    show_help = false;
    help_view.ClearHoveredLink();
    if (media_manager && !modal_media && !editor_terminal && !show_agenda &&
        !modal_sched_open && !modal_lang_open && !modal_profile_open) {
      media_manager->SetPausedAll(false);
    }
  };
  auto open_agenda_modal = [&]() {
    show_help = false;
    const auto gcfg = global_config_cache.Get();
    agenda_view.SetInlineMediaEnabled(false);
    agenda_view.SetSource(
        BuildAgendaOrgSource(doc, std::chrono::system_clock::now(), ui_lang,
                             &gcfg),
        /*apply_default_folds=*/false);
    const auto& al = agenda_view.Snapshot().headline_lines;
    agenda_view.SetReadonlyHeadlineLines(
        std::unordered_set<int>(al.begin(), al.end()));
    agenda_view.ClearHoveredLink();
    agenda_view.JumpTop();
    show_agenda = true;
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
  };
  auto close_agenda_modal = [&]() {
    show_agenda = false;
    agenda_view.ClearHoveredLink();
    if (media_manager && !modal_media && !editor_terminal && !show_help &&
        !modal_sched_open && !modal_lang_open && !modal_profile_open) {
      media_manager->SetPausedAll(false);
    }
  };
  auto sched_days_in_month = [](int y, int m) {
    static constexpr std::array<int, 12> kDays = {31, 28, 31, 30, 31, 30,
                                                  31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    if (m == 2 && leap) {
      return 29;
    }
    return kDays[static_cast<size_t>(std::clamp(m, 1, 12) - 1)];
  };
  auto sched_shift_days = [&](int delta_days) {
    std::tm tm{};
    tm.tm_year = modal_sched_year - 1900;
    tm.tm_mon = modal_sched_month - 1;
    tm.tm_mday = modal_sched_day + delta_days;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    const std::time_t tt = std::mktime(&tm);
    std::tm out{};
    if (tt != static_cast<std::time_t>(-1) && ::localtime_r(&tt, &out)) {
      const int y = out.tm_year + 1900;
      if (y >= 1970 && y <= 9999) {
        modal_sched_year = y;
        modal_sched_month = out.tm_mon + 1;
        modal_sched_day = out.tm_mday;
      }
    }
  };
  auto sched_shift_months = [&](int delta_months) {
    int zero = modal_sched_year * 12 + (modal_sched_month - 1) + delta_months;
    zero = std::clamp(zero, 1970 * 12, 9999 * 12 + 11);
    modal_sched_year = zero / 12;
    modal_sched_month = (zero % 12) + 1;
    modal_sched_day =
        std::min(modal_sched_day,
                 sched_days_in_month(modal_sched_year, modal_sched_month));
  };
  auto sched_build_timestamp = [&]() -> org::OrgTimestamp {
    org::OrgTimestamp ts;
    ts.active = true;
    ts.year = modal_sched_year;
    ts.month = modal_sched_month;
    ts.day = std::clamp(modal_sched_day, 1,
                        sched_days_in_month(modal_sched_year, modal_sched_month));
    ts.hour = std::clamp(modal_sched_hour, 0, 23);
    ts.minute = std::clamp(modal_sched_minute, 0, 59);
    ts.has_time = true;
    if (modal_sched_rep_idx >= 0 &&
        modal_sched_rep_idx < static_cast<int>(modal_sched_repeaters.size())) {
      ts.repeater =
          modal_sched_repeaters[static_cast<size_t>(modal_sched_rep_idx)];
    }
    ts.raw = org::FormatOrgTimestamp(ts);
    if (const auto validated = org::ParseOrgTimestamp(ts.raw)) {
      return *validated;
    }
    return ts;
  };
  auto load_sched_modal_field = [&](int kind) {
    modal_sched_kind = (kind == 1) ? 1 : 0;
    modal_sched_rep_idx = 0;
    const auto* n = doc.Find(modal_sched_target_id);
    const std::optional<org::OrgTimestamp> existing_ts =
        n ? (modal_sched_kind == 1 ? org::ExtractNodePlanning(doc, *n).deadline
                                   : org::ExtractNodePlanning(doc, *n).scheduled)
          : std::nullopt;
    if (existing_ts.has_value()) {
      modal_sched_had_existing = true;
      modal_sched_year = existing_ts->year;
      modal_sched_month = existing_ts->month;
      modal_sched_day = existing_ts->day;
      modal_sched_hour = existing_ts->has_time ? existing_ts->hour : 0;
      modal_sched_minute = existing_ts->has_time ? existing_ts->minute : 0;
      if (existing_ts->repeater.Valid()) {
        const auto& rep = existing_ts->repeater;
        int found = -1;
        for (size_t i = 0; i < modal_sched_repeaters.size(); ++i) {
          const auto& r = modal_sched_repeaters[i];
          if (r.kind == rep.kind && r.amount == rep.amount &&
              r.unit == rep.unit) {
            found = static_cast<int>(i);
            break;
          }
        }
        if (found < 0) {
          found = static_cast<int>(modal_sched_repeaters.size());
          modal_sched_repeaters.push_back(rep);
        }
        modal_sched_rep_idx = found;
      }
    } else {
      modal_sched_had_existing = false;
      const auto def_ts = org::MakeLocalTimestamp(
          std::chrono::system_clock::now() + std::chrono::minutes(15),
          /*active=*/true, /*has_time=*/true);
      modal_sched_year = def_ts.year;
      modal_sched_month = def_ts.month;
      modal_sched_day = def_ts.day;
      modal_sched_hour = def_ts.hour;
      modal_sched_minute = def_ts.minute;
    }
    modal_sched_digit_buf = -1;
  };
  auto open_sched_modal = [&](const std::string& node_id) {
    const auto* n = doc.Find(node_id);
    if (!n) {
      return;
    }
    modal_sched_repeaters = {
        org::OrgRepeater{},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 15,
                         org::RepeaterUnit::Minute},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 30,
                         org::RepeaterUnit::Minute},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Hour},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Day},
        org::OrgRepeater{org::RepeaterKind::CatchUp, 1, org::RepeaterUnit::Day},
        org::OrgRepeater{org::RepeaterKind::Restart, 1, org::RepeaterUnit::Day},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Week},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Month},
        org::OrgRepeater{org::RepeaterKind::Cumulative, 1,
                         org::RepeaterUnit::Year},
    };
    modal_sched_target_id = node_id;
    load_sched_modal_field(0);
    modal_sched_focus = SchedFocus::Calendar;
    show_help = false;
    show_agenda = false;
    modal_sched_open = true;
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
  };
  auto close_sched_modal = [&]() {
    modal_sched_open = false;
    modal_sched_target_id.clear();
    modal_sched_digit_buf = -1;
    modal_sched_box = Box{};
    modal_sched_tab_sched_box = Box{};
    modal_sched_tab_dead_box = Box{};
    if (media_manager && !modal_media && !editor_terminal && !show_help &&
        !show_agenda && !modal_lang_open && !modal_profile_open) {
      media_manager->SetPausedAll(false);
    }
  };
  auto open_lang_modal = [&]() {
    show_help = false;
    show_agenda = false;
    modal_profile_open = false;
    modal_lang_choice = (ui_lang == Lang::Ru) ? 1 : 0;
    modal_lang_open = true;
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
  };
  auto close_lang_modal = [&]() {
    modal_lang_open = false;
    modal_lang_box = Box{};
    modal_lang_en_box = Box{};
    modal_lang_ru_box = Box{};
    if (media_manager && !modal_media && !editor_terminal && !show_help &&
        !show_agenda && !modal_sched_open && !modal_profile_open) {
      media_manager->SetPausedAll(false);
    }
  };
  auto apply_lang = [&](Lang next) {
    close_lang_modal();
    ui_lang = next;
    help_initialized = false;
    std::string err;
    if (!SaveLang(ui_lang, DefaultLangConfigPath(), &err)) {
      util::Log().warn("failed to save UI language: {}", err);
    }
    transient_note = tr(TextKey::NoteLangChanged);
  };
  auto active_profile_for_scope = [&](int scope) -> std::string {
    if (scope == 1 && !modal_profile_target_id.empty()) {
      if (const auto* n = doc.Find(modal_profile_target_id)) {
        if (const auto p = org::GetProperty(*n, "PROFILE")) {
          return std::string(*p);
        }
      }
      return {};
    }
    if (const auto p = doc.GetFileKeyword("PROFILE")) {
      return std::string(*p);
    }
    return {};
  };
  auto open_profile_modal = [&]() {
    show_help = false;
    show_agenda = false;
    modal_lang_open = false;
    modal_profile_cfg = global_config_cache.Get();
    modal_profile_target_id = cursor_in_preamble() ? std::string{} : active_node_id();
    const bool can_branch = !modal_profile_target_id.empty() &&
                            doc.Find(modal_profile_target_id) != nullptr &&
                            !org::IsNodeReadOnly(doc, modal_profile_target_id);
    if (!can_branch) {
      modal_profile_target_id.clear();
    }
    modal_profile_scope = 0;
    if (can_branch) {
      if (const auto* n = doc.Find(modal_profile_target_id);
          n && org::GetProperty(*n, "PROFILE").has_value()) {
        modal_profile_scope = 1;
      }
    }
    const std::string cur_prof = active_profile_for_scope(modal_profile_scope);
    modal_profile_choice = 0;
    for (size_t i = 0; i < modal_profile_cfg.profiles.size(); ++i) {
      if (org::EqualsIgnoreCaseAscii(modal_profile_cfg.profiles[i].name, cur_prof)) {
        modal_profile_choice = static_cast<int>(i);
        break;
      }
    }
    modal_profile_open = true;
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
  };
  auto close_profile_modal = [&]() {
    modal_profile_open = false;
    modal_profile_box = Box{};
    modal_profile_scope_session_box = Box{};
    modal_profile_scope_branch_box = Box{};
    modal_profile_row_boxes.clear();
    if (media_manager && !modal_media && !editor_terminal && !show_help &&
        !show_agenda && !modal_sched_open && !modal_lang_open) {
      media_manager->SetPausedAll(false);
    }
  };
  auto apply_profile_selection = [&](std::string_view profile_name) {
    const int scope = modal_profile_scope;
    const std::string target_id = modal_profile_target_id;
    close_profile_modal();
    const bool prev_preamble = cursor_in_preamble();
    const std::string prev_node = active_node_id();
    const int prev_scroll = org_view.ScrollY();
    const auto folded = snapshot_folded_node_ids();
    const auto body_folded = snapshot_body_folded_node_ids();
    const auto inner_folds = snapshot_inner_folds();
    org::DocSnapshot before = capture_doc_snapshot();
    bool changed = false;
    if (scope == 1 && !target_id.empty() && doc.Find(target_id)) {
      if (profile_name.empty()) {
        changed = org::RemoveNodeProperty(doc, target_id, "PROFILE");
      } else {
        changed = org::UpsertNodeProperties(
            doc, target_id, {{"PROFILE", std::string(profile_name)}});
      }
    } else {
      changed = org::UpsertFileKeyword(doc, "PROFILE", profile_name);
    }
    if (changed) {
      doc_history.PushUndo(std::move(before));
      dirty = true;
      load_document_into_view(false, folded);
      if (!thread_mode) {
        apply_fold_sets(folded, body_folded);
        restore_inner_folds(inner_folds, {});
      }
      if (prev_preamble) {
        org_view.JumpTop();
      } else if (!prev_node.empty() && doc.Find(prev_node)) {
        jump_to_node(prev_node);
      }
      org_view.SetScrollY(prev_scroll, content_width(), pane_rows());
    }
    if (profile_name.empty()) {
      transient_note = tr(TextKey::NoteProfileCleared);
    } else {
      transient_note =
          tr(TextKey::NoteProfileSetPrefix) + std::string(profile_name);
    }
  };
  auto commit_sched_modal = [&](const std::optional<org::OrgTimestamp>& ts) {
    const std::string target = modal_sched_target_id;
    const int kind = modal_sched_kind;
    close_sched_modal();
    if (target.empty() || !doc.Find(target)) {
      return;
    }
    const auto folded = snapshot_folded_node_ids();
    const auto body_folded = snapshot_body_folded_node_ids();
    const auto inner_folds = snapshot_inner_folds();
    org::DocSnapshot before = capture_doc_snapshot();
    const bool updated = (kind == 1) ? org::SetNodeDeadline(doc, target, ts)
                                     : org::SetNodeScheduled(doc, target, ts);
    if (updated) {
      doc_history.PushUndo(std::move(before));
      dirty = true;
      load_document_into_view(false, folded);
      if (!thread_mode) {
        apply_fold_sets(folded, body_folded);
        restore_inner_folds(inner_folds, target);
      }
      jump_to_node(target);
      const org::OrgNode* tn = doc.Find(target);
      if (kind == 1) {
        transient_note = ts.has_value()
                             ? (tr(TextKey::NoteDeadlinePrefix) +
                                org::FormatOrgTimestamp(*ts))
                             : tr(TextKey::NoteDeadlineCleared);
      } else if (!ts.has_value()) {
        transient_note = tr(TextKey::NoteScheduleCleared);
      } else if (tn && tn->kind != org::NodeKind::User &&
                 tn->kind != org::NodeKind::Merge) {
        transient_note = tr(TextKey::NoteScheduleAutoRunHint);
      } else {
        transient_note = tr(TextKey::NoteScheduledPrefix) + org::FormatOrgTimestamp(*ts);
      }
    } else if (!ts.has_value()) {
      transient_note = tr(kind == 1 ? TextKey::NoteNoDeadlineToClear
                                    : TextKey::NoteNoScheduleToClear);
    }
  };
  ftxui_org::OrgViewCallbacks agenda_callbacks;
  agenda_callbacks.on_follow_link = [&](const ftxui_org::LinkSpan& link) {
    if (!link.target.starts_with("id:")) {
      return;
    }
    const std::string target_id = link.target.substr(3);
    close_agenda_modal();
    if (!doc.Find(target_id)) {
      return;
    }
    if (!find_segment(target_id)) {
      if (filter_active) {
        exit_sparse_filter(/*restore_folds=*/false);
      }
      thread_mode = false;
      thread_root_target.clear();
      if (!narrow_root_id.empty()) {
        const auto restored = merge_folded_for_widen();
        narrow_root_id.clear();
        saved_folded_outside_narrow.clear();
        load_document_into_view(false, restored);
      } else {
        load_document_into_view(false, snapshot_folded_node_ids());
      }
    }
    jump_to_node_top(target_id);
  };
  auto agenda_component = ftxui_org::MakeOrgView({
      .model = &agenda_view,
      .callbacks = agenda_callbacks,
      .width = help_content_width,
      .height = help_pane_rows,
      .focused = [&] { return show_agenda; },
  });
  ftxui_org::OrgViewCallbacks help_callbacks;
  help_callbacks.on_follow_link = [&](const ftxui_org::LinkSpan& link) {
    const int hw = help_content_width();
    const int hh = help_pane_rows();
    const auto& hsnap = help_view.Snapshot();
    if (link.kind == ftxui_org::LinkKind::Heading) {
      const std::string target_id =
          org::FindHeadingByLinkTarget(help_doc, link.target);
      if (const org::OrgNode* node = help_doc.Find(target_id)) {
        push_help_jump();
        help_view.RevealAndJumpToByte(static_cast<uint32_t>(node->own_start_byte),
                                      hw, hh);
        help_view.SetScrollY(help_view.CursorVisualRow(), hw, hh);
      }
      return;
    }
    if (link.kind == ftxui_org::LinkKind::FootnoteRef) {
      for (const auto& candidate : hsnap.links) {
        if (candidate.kind == ftxui_org::LinkKind::FootnoteDef &&
            candidate.target == link.target) {
          push_help_jump(link.target);
          help_view.RevealAndJumpToByte(candidate.start_byte, hw, hh);
          return;
        }
      }
      return;
    }
    if (link.kind == ftxui_org::LinkKind::FootnoteDef) {
      if (!help_jump_stack.empty() &&
          help_jump_stack.back().footnote_name == link.target) {
        pop_help_jump();
        return;
      }
      for (const auto& candidate : hsnap.links) {
        if (candidate.kind == ftxui_org::LinkKind::FootnoteRef &&
            candidate.target == link.target) {
          push_help_jump();
          help_view.RevealAndJumpToByte(candidate.start_byte, hw, hh);
          return;
        }
      }
    }
  };
  help_callbacks.on_copy_block = [&](const ftxui_org::CodeBlockSpan&,
                                     const std::string& content) {
    CopyToClipboardOsc52(content);
  };
  auto help_component = ftxui_org::MakeOrgView({
      .model = &help_view,
      .callbacks = help_callbacks,
      .width = help_content_width,
      .height = help_pane_rows,
      .focused = [&] { return show_help; },
  });

  load_document_into_view(/*use_initial_collapsed=*/true, {});
  if (!segments.empty()) {
    jump_to_node(segments.front().node_id);
  }

  InputOption prompt_opt;
  prompt_opt.multiline = false;
  prompt_opt.placeholder = "";
  prompt_opt.cursor_position = &prompt_cursor;
  prompt_opt.transform = [](InputState s) { return s.element; };
  prompt_opt.on_change = [&] {
    if (prompt_mode == PromptMode::Filter) {
      apply_sparse_filter(prompt_buf, /*jump_first=*/true);
      return;
    }
    if (prompt_mode != PromptMode::Search) {
      return;
    }
    search_query = prompt_buf;
    search_hits = FindMatches(org_view.Snapshot().source, search_query);
    if (search_hits.empty()) {
      search_idx = -1;
      return;
    }
    search_idx = 0;
    org_view.RevealAndJumpToByte(search_hits[0], content_width(), pane_rows());
  };
  auto prompt_input = Input(&prompt_buf, std::move(prompt_opt));
  auto prompt_maybe = Maybe(prompt_input, &prompt_open);

  auto open_prompt = [&](PromptMode mode, std::string initial = {}) {
    prompt_mode = mode;
    prompt_open = true;
    prompt_buf = std::move(initial);
    prompt_cursor = static_cast<int>(prompt_buf.size());
    prompt_input->TakeFocus();
    update_caret_blink(/*active=*/true, /*reset_phase=*/true);
  };

  auto close_prompt = [&]() {
    prompt_mode = PromptMode::None;
    prompt_open = false;
    prompt_buf.clear();
    prompt_cursor = 0;
    prompt_target_id.clear();
    prompt_merge_ids.clear();
  };

  auto save_document = [&](bool force) {
    if (options.file_path.empty()) {
      transient_note = tr(TextKey::NoteNoFilePath);
      return;
    }
    const auto res = org::SaveOrgAtomic(options.file_path, doc.raw_source,
                                        last_disk_content, force);
    if (res.status == org::SaveStatus::Ok) {
      last_disk_content = doc.raw_source;
      dirty = false;
      external_conflict = false;
      transient_note = tr(TextKey::NoteSaved);
    } else if (res.status == org::SaveStatus::ExternalConflict) {
      external_conflict = true;
      transient_note.clear();
    } else {
      transient_note = res.error;
    }
  };

  auto refresh_sessions_search = [&]() {
    modal_sessions_hits.clear();
    if (modal_sessions_tab != 2 || modal_sessions_query.empty()) {
      return;
    }
    std::vector<std::filesystem::path> files;
    files.reserve(modal_sessions_list.size() + 1);
    if (!options.file_path.empty()) {
      files.push_back(options.file_path);
    }
    for (const auto& s : modal_sessions_list) {
      files.push_back(s.path);
    }
    modal_sessions_hits =
        SearchAcrossSessions(modal_sessions_query, files, /*max_hits=*/40);
  };
  auto filtered_sessions = [&]() -> std::vector<const RecentSessionEntry*> {
    std::vector<const RecentSessionEntry*> out;
    std::string qlow = modal_sessions_query;
    std::transform(qlow.begin(), qlow.end(), qlow.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const auto& s : modal_sessions_list) {
      if (qlow.empty()) {
        out.push_back(&s);
        continue;
      }
      std::string hay = s.title + " " + s.path.string() + " " + s.cwd;
      std::transform(hay.begin(), hay.end(), hay.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (hay.find(qlow) != std::string::npos) {
        out.push_back(&s);
      }
    }
    return out;
  };
  auto close_sessions_modal = [&]() {
    modal_sessions_open = false;
    modal_sessions_box = Box{};
    modal_sessions_tab0_box = Box{};
    modal_sessions_tab1_box = Box{};
    modal_sessions_tab2_box = Box{};
    modal_sessions_row_boxes.clear();
    if (media_manager && !modal_media && !editor_terminal && !show_help &&
        !show_agenda && !modal_sched_open && !modal_lang_open &&
        !modal_profile_open && !modal_revert_open) {
      media_manager->SetPausedAll(false);
    }
  };
  auto open_sessions_modal = [&]() {
    show_help = false;
    show_agenda = false;
    modal_lang_open = false;
    modal_profile_open = false;
    const auto gcfg = global_config_cache.Get();
    const auto sdir = ResolveSessionsDir(gcfg);
    modal_sessions_list = ListAllSessions(sdir);
    modal_sessions_templates = DiscoverSessionTemplates();
    modal_sessions_hits.clear();
    modal_sessions_tab = 0;
    modal_sessions_choice = 0;
    modal_sessions_query.clear();
    modal_sessions_open = true;
    if (media_manager) {
      media_manager->SetPausedAll(true);
    }
  };
  auto switch_session_file = [&](const std::filesystem::path& next_path,
                                 const std::string& jump_id) -> bool {
    if (llm_runner.ActiveCount() > 0 || babel_running) {
      transient_note = tr(TextKey::NoteCancelRunningLlm);
      return false;
    }
    commit_inline_edit();
    edit_mode = false;
    if (dirty && !options.file_path.empty()) {
      save_document(/*force=*/false);
    }
    auto parsed = org::ParseOrgFile(next_path);
    if (!parsed.document.has_value()) {
      transient_note = TruncateDisplayCols(parsed.error, 80);
      return false;
    }
    doc = std::move(*parsed.document);
    options.file_path = next_path;
    options.display_name = next_path.filename().string();
    if (options.display_name.empty()) {
      options.display_name = next_path.string();
    }
    last_disk_content = doc.raw_source;
    dirty = false;
    external_conflict = false;
    doc_history = org::DocHistory{};
    marked_ids.clear();
    thread_mode = false;
    thread_root_target.clear();
    narrow_root_id.clear();
    saved_folded_outside_narrow.clear();
    filter_active = false;
    search_query.clear();
    search_hits.clear();
    search_idx = -1;
    (void)org::SkipOverdueSchedules(doc, std::chrono::system_clock::now());
    const size_t rec = org::RecoverStaleRunningNodes(doc);
    if (rec > 0) {
      dirty = true;
    }
    load_document_into_view(/*reset_folds=*/true, {});
    if (!jump_id.empty() && doc.Find(jump_id)) {
      jump_to_node_top(jump_id);
    } else {
      org_view.JumpTop();
    }
    resync_scheduler();
    const std::string title(
        doc.GetFileKeyword("TITLE").value_or(options.display_name));
    RecordRecentSession(options.file_path, title, effective_cwd().string());
    transient_note =
        tr(TextKey::NoteSessionSwitchedPrefix) + options.display_name;
    return true;
  };

  auto start_new_user_draft = [&](bool as_branch) {
    std::string target = active_node_id();
    if (const org::OrgNode* t = doc.Find(target);
        t && t->kind == org::NodeKind::Raw && org::IsNodeReadOnly(doc, target)) {
      std::unordered_set<std::string> seen;
      while (t && t->kind == org::NodeKind::Raw && !t->parent_id.empty() &&
             seen.insert(t->id).second) {
        t = doc.Find(t->parent_id);
      }
      if (t) {
        target = t->id;
      }
    }
    const auto folded = snapshot_folded_node_ids();
    org::DocSnapshot before = capture_doc_snapshot();
    const org::OrgNode* cur = doc.Find(target);
    bool inserted_as_sibling = false;
    std::string id;
    if (!cur) {
      id = org::AddChildNode(doc, "", org::NodeKind::User, "");
    } else if (!as_branch && !org::HasFollowingDialogueSibling(doc, target)) {
      inserted_as_sibling = true;
      id = org::AddSiblingNode(doc, target, org::NodeKind::User, "");
    } else {
      std::vector<std::pair<std::string, std::string>> props;
      if (org::HasDialogueChild(doc, target)) {
        props.emplace_back("THREAD", "new");
      }
      id = org::AddChildNode(doc, target, org::NodeKind::User, "", {}, props);
    }
    if (id.empty()) {
      return;
    }
    auto next_folded = folded;
    if (thread_mode) {
      thread_root_target = id;
    }
    if (inserted_as_sibling && !narrow_root_id.empty() &&
        target == narrow_root_id) {
      next_folded = merge_folded_for_widen();
      narrow_root_id.clear();
    }
    load_document_into_view(false, next_folded);
    jump_to_node(id);
    draft_new_node_id = id;
    draft_undo_before = std::move(before);
    begin_inline_edit();
    if (!org_view.IsEditing()) {
      draft_new_node_id.clear();
      if (draft_undo_before.has_value()) {
        doc_history.PushUndo(std::move(*draft_undo_before));
        draft_undo_before.reset();
      }
      dirty = true;
    }
  };

  struct LlmLaunchOptions {
    bool force_child = false;
    bool preserve_cursor = false;
    llm::ToolApprovalMode tool_mode = llm::ToolApprovalMode::Ask;
    std::string scheduled_run_stamp;
  };

  auto launch_compaction = [&](const std::string& after_node_id,
                               std::string_view focus_instruction,
                               const std::string& drop_user_node_id) -> bool {
    const org::OrgNode* anchor_node = doc.Find(after_node_id);
    if (!anchor_node) {
      transient_note = tr(TextKey::NoteNothingToCompact);
      return false;
    }
    const auto gcfg = global_config_cache.Get();
    const auto cfg_res = llm::ResolveConfig(doc, after_node_id, &gcfg);
    if (!cfg_res.Ok()) {
      transient_note = cfg_res.error;
      return false;
    }
    const std::filesystem::path sdir = session_dir();
    const std::filesystem::path cwd = effective_cwd();
    const llm::ContextResult conv_ctx = llm::BuildContext(
        doc, after_node_id, sdir, cwd, cfg_res.config.merge_leaf_only,
        /*include_org_tools_hint=*/false);
    if (conv_ctx.messages.empty()) {
      transient_note = tr(TextKey::NoteNothingToCompact);
      return false;
    }
    llm::ContextResult compact_ctx =
        llm::BuildCompactionRequest(conv_ctx, focus_instruction);

    auto next_folded = snapshot_folded_node_ids();
    auto next_body_folded = snapshot_body_folded_node_ids();
    auto next_inner_folds = snapshot_inner_folds();
    std::vector<std::pair<std::string, std::string>> props = {
        {"STATUS", "running"},
        {"COMPACTED_UP_TO", after_node_id},
        {"PROVIDER", cfg_res.config.provider_name},
        {"MODEL", cfg_res.config.model},
    };
    const bool as_sibling = !anchor_node->parent_id.empty();
    const std::string summary_id =
        as_sibling ? org::AddSiblingNode(doc, after_node_id,
                                         org::NodeKind::Summary, "THINKING", {},
                                         props)
                   : org::AddChildNode(doc, after_node_id,
                                       org::NodeKind::Summary, "THINKING", {},
                                       props);
    if (summary_id.empty()) {
      return false;
    }
    dirty = true;
    load_document_into_view(false, next_folded);
    if (!thread_mode) {
      apply_fold_sets(next_folded, next_body_folded);
      restore_inner_folds(next_inner_folds, {});
    }
    jump_to_node(summary_id);

    llm::RunRequest req;
    req.assistant_node_id = summary_id;
    req.target_node_id = after_node_id;
    req.config = cfg_res.config;
    req.context = std::move(compact_ctx);
    req.doc_snapshot = std::make_shared<const org::OrgDocument>(doc);
    req.session_path = options.file_path;
    req.workspace_dir = cwd.empty() ? sdir : cwd;
    req.generate_title = false;
    req.disable_tools = true;
    req.record_tool_artifacts = false;
    req.require_tool_approval = false;
    if (llm_runner.StartRun(std::move(req))) {
      active_run_targets[summary_id] = after_node_id;
      active_compactions[summary_id] = {after_node_id, drop_user_node_id};
      transient_note = tr(TextKey::NoteCompacting);
      return true;
    }
    org::DeleteSubtree(doc, summary_id);
    load_document_into_view(false, next_folded);
    return false;
  };

  auto launch_llm_from = [&](const std::string& start_id,
                             const LlmLaunchOptions& lopt) {
    const org::OrgNode* cur = doc.Find(start_id);
    std::unordered_set<std::string> seen;
    while (cur && cur->kind == org::NodeKind::Raw && !cur->parent_id.empty() &&
           seen.insert(cur->id).second) {
      cur = doc.Find(cur->parent_id);
    }
    if (!cur ||
        (cur->kind != org::NodeKind::User && cur->kind != org::NodeKind::Merge)) {
      util::Log().debug("llm launch rejected start_id='{}' kind={}", start_id,
                        cur ? static_cast<int>(cur->kind) : -1);
      transient_note = tr(TextKey::NoteSelectUserOrMerge);
      return;
    }
    bool turn_plan_mode = plan_mode;
    if (!turn_plan_mode) {
      if (const auto fm = doc.GetFileKeyword("MODE");
          fm && org::EqualsIgnoreCaseAscii(*fm, "plan")) {
        turn_plan_mode = true;
      }
      const org::OrgNode* pwalk = cur;
      std::unordered_set<std::string> pseen;
      while (pwalk && pseen.insert(pwalk->id).second) {
        if (const auto nm = org::GetProperty(*pwalk, "MODE")) {
          turn_plan_mode = org::EqualsIgnoreCaseAscii(*nm, "plan");
          break;
        }
        pwalk = pwalk->parent_id.empty() ? nullptr : doc.Find(pwalk->parent_id);
      }
    }
    std::string triggered_skill_prompt;
    std::string skill_profile_override;
    if (cur->kind == org::NodeKind::User && lopt.scheduled_run_stamp.empty()) {
      const std::string_view raw_prompt =
          cur->body.empty() ? std::string_view(cur->title)
                            : std::string_view(cur->body);
      if (const auto cmd = llm::ParseLeadingSlashCommand(raw_prompt)) {
        const std::string& cname = cmd->first;
        const std::string& crest = cmd->second;
        if (org::EqualsIgnoreCaseAscii(cname, "compact")) {
          const std::string prev_id = org::ContextParentId(doc, cur->id);
          launch_compaction(prev_id, crest, cur->id);
          return;
        }
        if (org::EqualsIgnoreCaseAscii(cname, "clear-thread")) {
          org::UpsertNodeProperties(doc, cur->id, {{"THREAD", "new"}});
          dirty = true;
          cur = doc.Find(cur->id);
        }
        const std::filesystem::path ws_for_skills =
            effective_cwd().empty() ? session_dir() : effective_cwd();
        for (const auto& sk : llm::DiscoverSkills(ws_for_skills)) {
          if (org::EqualsIgnoreCaseAscii(sk.name, cname)) {
            if (org::EqualsIgnoreCaseAscii(sk.mode, "plan")) {
              turn_plan_mode = true;
            }
            if (!sk.profile.empty()) {
              skill_profile_override = sk.profile;
            }
            if (!sk.body.empty()) {
              triggered_skill_prompt =
                  "<skill name=\"" + sk.name + "\">\n" + sk.body + "\n</skill>";
            }
            break;
          }
        }
      }
    }
    const std::string target_id = cur->id;
    const auto gcfg = global_config_cache.Get();
    llm_runner.SyncMcpTools(gcfg);
    if (!skill_profile_override.empty() && gcfg.FindProfile(skill_profile_override)) {
      org::UpsertNodeProperties(doc, target_id,
                                {{"PROFILE", skill_profile_override}});
    }
    const auto cfg_res = llm::ResolveConfig(doc, target_id, &gcfg);
    if (!cfg_res.Ok()) {
      util::Log().warn("llm config error target_id='{}' err='{}'", target_id,
                       cfg_res.error);
      transient_note = cfg_res.error;
      return;
    }
    const std::filesystem::path sdir = session_dir();
    const std::filesystem::path cwd = effective_cwd();
    const std::filesystem::path ws_dir = cwd.empty() ? sdir : cwd;
    std::string extra_sys;
    if (const std::string agents_txt = llm::LoadAgentsInstructions(ws_dir);
        !agents_txt.empty()) {
      extra_sys += agents_txt;
    }
    if (const std::string mem_txt = llm::LoadMemoryContextSnippet();
        !mem_txt.empty()) {
      if (!extra_sys.empty()) extra_sys += "\n\n";
      extra_sys += mem_txt;
    }
    if (!triggered_skill_prompt.empty()) {
      if (!extra_sys.empty()) extra_sys += "\n\n";
      extra_sys += triggered_skill_prompt;
    }
    llm::ContextResult ctx = llm::BuildContext(
        doc, target_id, sdir, cwd, cfg_res.config.merge_leaf_only,
        /*include_org_tools_hint=*/true, extra_sys);
    if (ctx.messages.empty()) {
      util::Log().warn("llm launch rejected target_id='{}': empty prompt",
                       target_id);
      transient_note = tr(TextKey::NoteEmptyPrompt);
      return;
    }
    util::Log().info(
        "llm launch target_id='{}' provider='{}' model='{}' base_url='{}' "
        "has_key_cmd={} msgs={} sys_bytes={} scheduled={}",
        target_id, cfg_res.config.provider_name, cfg_res.config.model,
        cfg_res.config.base_url, !cfg_res.config.read_api_key_command.empty(),
        ctx.messages.size(), ctx.system_prompt.size(),
        !lopt.scheduled_run_stamp.empty());
    auto doc_snapshot = std::make_shared<const org::OrgDocument>(doc);

    const std::string prev_node = active_node_id();
    const int prev_scroll = org_view.ScrollY();
    int prev_rel_line = 0;
    if (const auto* seg = find_segment(prev_node)) {
      prev_rel_line = std::max(
          0, org_view.CursorSourceLine() -
                 org_view.LineForByte(static_cast<uint32_t>(seg->view_start)));
    }
    auto next_folded = snapshot_folded_node_ids();
    auto next_body_folded = snapshot_body_folded_node_ids();
    auto next_inner_folds = snapshot_inner_folds();
    const org::OrgNode* target_node = doc.Find(target_id);
    const bool insert_as_sibling =
        !lopt.force_child && target_node && !target_node->parent_id.empty() &&
        !org::HasFollowingDialogueSibling(doc, target_id);
    std::vector<std::pair<std::string, std::string>> props = {
        {"STATUS", "running"},
        {"PROVIDER", cfg_res.config.provider_name},
        {"MODEL", cfg_res.config.model},
    };
    if (!lopt.scheduled_run_stamp.empty()) {
      props.emplace_back("SCHEDULED_RUN", lopt.scheduled_run_stamp);
    }
    std::string assistant_id;
    if (insert_as_sibling) {
      assistant_id = org::AddSiblingNode(
          doc, target_id, org::NodeKind::Assistant, "THINKING", {}, props);
    } else {
      if (org::HasDialogueChild(doc, target_id)) {
        props.emplace_back("THREAD", "new");
      }
      assistant_id = org::AddChildNode(
          doc, target_id, org::NodeKind::Assistant, "THINKING", {}, props);
    }
    if (assistant_id.empty()) {
      transient_note = "failed to create assistant node";
      return;
    }
    if (!lopt.preserve_cursor && thread_mode) {
      thread_root_target = assistant_id;
    }
    if (!lopt.preserve_cursor && insert_as_sibling && !narrow_root_id.empty() &&
        target_id == narrow_root_id) {
      next_folded = merge_folded_for_widen();
      narrow_root_id.clear();
    }
    dirty = true;
    load_document_into_view(false, next_folded);
    if (lopt.preserve_cursor) {
      if (!thread_mode) {
        apply_fold_sets(next_folded, next_body_folded);
        restore_inner_folds(next_inner_folds, {});
      }
      if (const auto* seg = find_segment(prev_node)) {
        const auto& snap = org_view.Snapshot();
        const int hl =
            org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
        const size_t lb =
            seg->view_start + (seg->length > 0 ? seg->length - 1 : 0);
        const int ll = org_view.LineForByte(static_cast<uint32_t>(lb));
        const int tl = std::clamp(hl + prev_rel_line, hl, ll);
        org_view.RevealAndJumpToByte(snap.line_starts[static_cast<size_t>(tl)],
                                     content_width(), pane_rows());
      }
      org_view.SetScrollY(prev_scroll, content_width(), pane_rows());
    } else {
      jump_to_node(assistant_id);
    }

    llm::RunRequest req;
    req.assistant_node_id = assistant_id;
    req.target_node_id = target_id;
    req.config = cfg_res.config;
    req.context = std::move(ctx);
    req.doc_snapshot = std::move(doc_snapshot);
    req.session_path = options.file_path;
    req.workspace_dir = cwd.empty() ? sdir : cwd;
    req.generate_title = true;
    req.plan_mode = turn_plan_mode;
    req.record_tool_artifacts = false;
    req.require_tool_approval = true;
    req.tool_approval_mode = lopt.tool_mode;
    req.policy = llm::PolicyEngine::FromGlobalConfig(gcfg);
    req.hooks = util::ParseHooksFromConfig(gcfg);
    if (llm_runner.StartRun(std::move(req))) {
      active_run_targets[assistant_id] = target_id;
    } else {
      transient_note = "failed to start llm run";
    }
  };

  auto cancel_llm_at_cursor = [&]() -> bool {
    const std::string cur_id = active_node_id();
    const org::OrgNode* cur = doc.Find(cur_id);
    if (!cur) {
      return false;
    }
    if (llm_runner.Cancel(cur->id)) {
      transient_note = tr(TextKey::NoteCancelling);
      return true;
    }
    // From STEP/TOOL walk up to owning ASSISTANT.
    std::unordered_set<std::string> seen;
    const org::OrgNode* p = cur;
    while (p && (p->kind == org::NodeKind::Step || p->kind == org::NodeKind::Tool) &&
           !p->parent_id.empty() && seen.insert(p->id).second) {
      p = doc.Find(p->parent_id);
      if (p && llm_runner.Cancel(p->id)) {
        transient_note = tr(TextKey::NoteCancelling);
        return true;
      }
    }
    // From USER/MERGE cancel the newest active ASSISTANT child.
    for (auto it = cur->children.rbegin(); it != cur->children.rend(); ++it) {
      if (llm_runner.Cancel(*it)) {
        transient_note = tr(TextKey::NoteCancelling);
        return true;
      }
    }
    return false;
  };

  struct CursorAnchor {
    std::string node_id;
    size_t rel_byte = 0;
    int offset_in_vp = 0;
    int scroll_y = 0;
  };
  auto capture_cursor_anchor = [&]() -> CursorAnchor {
    CursorAnchor a;
    a.scroll_y = org_view.ScrollY();
    a.offset_in_vp = org_view.CursorVisualRow() - a.scroll_y;
    const int cw = content_width();
    const auto& rows = org_view.Rows(cw);
    const int vr = org_view.CursorVisualRow();
    const size_t byte =
        (vr >= 0 && vr < static_cast<int>(rows.size()))
            ? static_cast<size_t>(rows[static_cast<size_t>(vr)].byte_start)
            : 0;
    a.node_id = active_node_id();
    if (const auto* seg = find_segment(a.node_id); seg && byte >= seg->view_start) {
      a.rel_byte = std::min(byte - seg->view_start, seg->length);
    }
    return a;
  };
  auto restore_cursor_anchor = [&](const CursorAnchor& a) {
    const int cw = content_width();
    const int vp = pane_rows();
    if (const auto* seg = find_segment(a.node_id)) {
      const size_t target = seg->view_start + std::min(a.rel_byte, seg->length);
      const int line = org_view.LineForByte(static_cast<uint32_t>(target));
      if (const auto hit = org_view.FindVisibleRowForLine(line, cw)) {
        org_view.SelectVisualRow(hit->visual_row, cw);
        const int target_scroll =
            (a.offset_in_vp >= 0 && a.offset_in_vp < vp)
                ? (hit->visual_row - a.offset_in_vp)
                : a.scroll_y;
        org_view.SetScrollY(target_scroll, cw, vp);
        return;
      }
    }
    org_view.SetScrollY(a.scroll_y, cw, vp);
  };

  auto drain_llm_updates = [&]() {
    if (org_view.IsEditing() || editor_terminal || llm_runner.ActiveCount() == 0) {
      return;
    }
    const auto updates = llm_runner.DrainUpdates();
    if (updates.empty()) {
      return;
    }
    const int cw = content_width();
    const int vp = pane_rows();
    auto has_persisted_tools = [](const std::vector<llm::CompletedStep>& steps) {
      for (const auto& step : steps) {
        for (const auto& rec : step.tools) {
          if (rec.persist_node) {
            return true;
          }
        }
      }
      return false;
    };
    auto append_persisted_tools =
        [&](const std::string& assistant_id,
            const std::vector<llm::CompletedStep>& steps,
            std::unordered_set<std::string>& folded_set) {
          std::string group_id;
          bool added_any = false;
          for (const auto& step : steps) {
            for (const auto& rec : step.tools) {
              if (!rec.persist_node) {
                continue;
              }
              if (group_id.empty()) {
                bool created_group = false;
                group_id = org::EnsureToolGroupNode(doc, assistant_id,
                                                    &created_group);
                if (group_id.empty()) {
                  return;
                }
                if (created_group) {
                  folded_set.insert(group_id);
                }
              }
              org::ToolNodeRecord copy = rec;
              copy.collapsed = true;
              const std::string tid =
                  org::AddToolNode(doc, group_id, step.step_number, copy);
              if (!tid.empty()) {
                folded_set.insert(tid);
                added_any = true;
              }
            }
          }
          if (added_any && !group_id.empty()) {
            size_t count = 0;
            if (org::OrgNode* grp = doc.Find(group_id)) {
              for (const auto& cid : grp->children) {
                if (const auto* c = doc.Find(cid);
                    c && c->kind == org::NodeKind::Tool) {
                  ++count;
                }
              }
              grp->collapsed = folded_set.contains(group_id);
            }
            org::RenameNode(doc, group_id,
                            "tools (" + std::to_string(count) + ")");
          }
        };
    for (const auto& u : updates) {
      const org::OrgNode* existing = doc.Find(u.assistant_node_id);
      if (!existing) {
        active_run_targets.erase(u.assistant_node_id);
        llm_runner.Cancel(u.assistant_node_id);
        continue;
      }
      if (!u.final_state.has_value()) {
        const bool persisted_tools = has_persisted_tools(u.completed_steps);
        if (!u.has_live && !persisted_tools) {
          continue;
        }
        const auto pre_anchor =
            persisted_tools ? std::optional(capture_cursor_anchor())
                            : std::nullopt;
        auto pre_folded = persisted_tools ? snapshot_folded_node_ids()
                                          : std::unordered_set<std::string>{};
        auto pre_body_folded =
            persisted_tools ? snapshot_body_folded_node_ids()
                            : std::unordered_set<std::string>{};
        auto pre_inner_folds = persisted_tools ? snapshot_inner_folds()
                                               : std::vector<InnerFoldState>{};
        const std::string live_title =
            u.waiting_approval
                ? "WAITING"
                : (!u.live_tool_output.empty()
                       ? "RUNNING"
                       : (u.live_text.empty() ? "THINKING" : "STREAMING"));
        std::string live_body = u.live_text;
        if (!u.live_tool_output.empty()) {
          if (!live_body.empty() && live_body.back() != '\n') {
            live_body.push_back('\n');
          }
          live_body += "#+begin_example\n" + u.live_tool_output;
          if (!live_body.empty() && live_body.back() != '\n') {
            live_body.push_back('\n');
          }
          live_body += "#+end_example";
        }
        size_t old_len = 0;
        std::string formatted;
        std::ptrdiff_t delta = 0;
        if (u.has_live &&
            !org::UpdateAssistantNodeInPlace(doc, u.assistant_node_id, live_title,
                                             u.live_thinking, live_body, {},
                                             old_len, formatted, delta)) {
          continue;
        }
        if (persisted_tools) {
          append_persisted_tools(u.assistant_node_id, u.completed_steps,
                                 pre_folded);
          dirty = true;
          load_document_into_view(false, pre_folded);
          if (!thread_mode) {
            apply_fold_sets(pre_folded, pre_body_folded);
            restore_inner_folds(pre_inner_folds, {});
          }
          if (pre_anchor.has_value()) {
            restore_cursor_anchor(*pre_anchor);
          }
          continue;
        }
        dirty = true;
        size_t seg_idx = segments.size();
        for (size_t si = 0; si < segments.size(); ++si) {
          if (segments[si].node_id == u.assistant_node_id) {
            seg_idx = si;
            break;
          }
        }
        if (!thread_mode && !filter_active && seg_idx < segments.size()) {
          const size_t view_start = segments[seg_idx].view_start;
          const size_t old_doc_end = segments[seg_idx].doc_start + old_len;
          const size_t old_view_end = view_start + segments[seg_idx].length;
          const int head_line =
              org_view.LineForByte(static_cast<uint32_t>(view_start));
          const auto vis_before = org_view.FindVisibleRowForLine(head_line, cw);
          const int old_scroll = org_view.ScrollY();
          const int old_total = org_view.TotalVisualRows(cw);
          using LenT = decltype(segments[seg_idx].length);
          using ViewT = decltype(segments[seg_idx].view_start);
          using DocT = decltype(segments[seg_idx].doc_start);
          segments[seg_idx].length = static_cast<LenT>(formatted.size());
          if (delta != 0) {
            for (size_t sj = 0; sj < segments.size(); ++sj) {
              if (sj == seg_idx) continue;
              if (segments[sj].view_start >= old_view_end) {
                segments[sj].view_start = static_cast<ViewT>(
                    static_cast<std::ptrdiff_t>(segments[sj].view_start) + delta);
              }
              if (segments[sj].doc_start >= old_doc_end) {
                segments[sj].doc_start = static_cast<DocT>(
                    static_cast<std::ptrdiff_t>(segments[sj].doc_start) + delta);
              }
            }
          }
          bool props_folded = !show_properties;
          bool thinking_folded = !show_thinking;
          {
            const auto& before_snap = org_view.Snapshot();
            for (const auto& f : before_snap.folds) {
              if (f.start_line < 0 || f.start_line >= before_snap.LineCount()) {
                continue;
              }
              const size_t b =
                  before_snap.line_starts[static_cast<size_t>(f.start_line)];
              if (b < view_start || b >= view_start + old_len) {
                continue;
              }
              if (f.kind == ftxui_org::FoldKind::PropertyDrawer) {
                props_folded = org_view.IsLineFolded(f.start_line);
              } else if (f.kind == ftxui_org::FoldKind::Drawer &&
                         org::EqualsIgnoreCaseAscii(f.name, "THINKING")) {
                thinking_folded = org_view.IsLineFolded(f.start_line);
              }
            }
          }
          org_view.ReplaceRange(static_cast<uint32_t>(view_start),
                                static_cast<uint32_t>(view_start + old_len),
                                formatted);
          refresh_readonly_headlines();
          {
            const auto& snap = org_view.Snapshot();
            for (const auto& f : snap.folds) {
              if (f.start_line < 0 || f.start_line >= snap.LineCount()) {
                continue;
              }
              const size_t b =
                  snap.line_starts[static_cast<size_t>(f.start_line)];
              if (b < view_start || b >= view_start + formatted.size()) {
                continue;
              }
              if (f.kind == ftxui_org::FoldKind::PropertyDrawer) {
                org_view.SetLineFolded(f.start_line, props_folded);
              } else if (f.kind == ftxui_org::FoldKind::Drawer &&
                         org::EqualsIgnoreCaseAscii(f.name, "THINKING")) {
                org_view.SetLineFolded(f.start_line, thinking_folded);
              }
            }
          }
          if (vis_before && vis_before->visual_row < old_scroll) {
            const int new_total = org_view.TotalVisualRows(cw);
            org_view.SetScrollY(old_scroll + (new_total - old_total), cw, vp);
          }
        } else {
          const auto anchor = capture_cursor_anchor();
          const auto folded = snapshot_folded_node_ids();
          load_document_into_view(false, folded);
          restore_cursor_anchor(anchor);
        }
        continue;
      }

      const auto comp_it = active_compactions.find(u.assistant_node_id);
      const bool is_compaction = (comp_it != active_compactions.end());
      ActiveCompactionInfo comp_info;
      if (is_compaction) {
        comp_info = comp_it->second;
        active_compactions.erase(comp_it);
      }
      const auto sub_it = active_subagent_calls.find(u.assistant_node_id);
      const bool is_subagent = (sub_it != active_subagent_calls.end());
      uint64_t subagent_req_id = 0;
      if (is_subagent) {
        subagent_req_id = sub_it->second;
        active_subagent_calls.erase(sub_it);
      }
      active_run_targets.erase(u.assistant_node_id);
      const auto anchor = capture_cursor_anchor();
      auto folded = snapshot_folded_node_ids();
      const auto& fin = *u.final_state;
      auto notify_subagent_parent = [&]() {
        if (!is_subagent) {
          return;
        }
        if (fin.status == org::NodeStatus::Done) {
          llm_runner.ResolveSubagent(
              subagent_req_id,
              llm::ToolOutput{
                  fin.text.empty() ? std::string("(subagent produced no text)")
                                   : fin.text,
                  false, u.assistant_node_id, "", true});
        } else {
          const std::string msg =
              fin.error.empty()
                  ? ("subagent ended with status: " +
                     std::string(org::NodeStatusLabel(fin.status)))
                  : fin.error;
          llm_runner.ResolveSubagent(
              subagent_req_id,
              llm::ToolOutput{msg, true, u.assistant_node_id, "", true});
        }
      };
      const std::string ctx_parent =
          org::ContextParentId(doc, u.assistant_node_id);
      const std::string parent_fallback =
          ctx_parent.empty() ? existing->parent_id : ctx_parent;

      // Drop empty failed/cancelled runs so transport/auth errors do not clutter
      // the .org file, but keep the node once it has text or persisted TOOL
      // children (e.g. "max tool steps exceeded" after real file/shell actions).
      const bool has_recorded_work =
          !fin.text.empty() || !existing->children.empty() ||
          has_persisted_tools(u.completed_steps);
      if ((fin.status == org::NodeStatus::Error ||
           fin.status == org::NodeStatus::Cancelled) &&
          !has_recorded_work) {
        org::DeleteSubtree(doc, u.assistant_node_id);
        if (thread_mode && thread_root_target == u.assistant_node_id) {
          thread_root_target = parent_fallback;
        }
        dirty = (doc.raw_source != last_disk_content);
        load_document_into_view(false, folded);
        if ((anchor.node_id == u.assistant_node_id ||
             !doc.Find(anchor.node_id)) &&
            !parent_fallback.empty()) {
          jump_to_node(parent_fallback);
        } else {
          restore_cursor_anchor(anchor);
        }
        if (fin.status == org::NodeStatus::Error && !fin.error.empty()) {
          transient_note = TruncateDisplayCols(fin.error, 80);
        } else if (fin.status == org::NodeStatus::Error) {
          transient_note = tr(TextKey::NoteLlmError);
        } else {
          transient_note = tr(TextKey::NoteCancelled);
        }
        notify_subagent_parent();
        continue;
      }

      org::DocSnapshot before_turn = capture_doc_snapshot();
      org::DeleteSubtree(before_turn.doc, u.assistant_node_id);
      if (before_turn.cursor_node_id == u.assistant_node_id) {
        before_turn.cursor_node_id = parent_fallback;
      }
      if (before_turn.thread_root_target == u.assistant_node_id) {
        before_turn.thread_root_target = parent_fallback;
      }
      doc_history.PushUndo(std::move(before_turn));

      const std::string& final_body = fin.text;
      std::string final_title = existing->title;
      const bool is_placeholder =
          final_title.empty() || final_title == "..." ||
          final_title == "THINKING" || final_title == "STREAMING" ||
          final_title == "RUNNING" || final_title == "WAITING";
      if (is_placeholder) {
        if (!fin.title.empty()) {
          final_title = TruncateDisplayCols(fin.title, 80);
        } else if (fin.status == org::NodeStatus::Error && final_body.empty() &&
                   !fin.error.empty()) {
          final_title = TruncateDisplayCols(fin.error, 80);
        } else {
          final_title = DeriveAssistantTitle(final_body, fin.status);
        }
      }
      std::vector<std::pair<std::string, std::string>> props = {
          {"STATUS", std::string(org::NodeStatusLabel(fin.status))},
      };
      if (fin.usage.input_tokens > 0) {
        props.emplace_back("INPUT_TOKENS",
                           std::to_string(fin.usage.input_tokens));
      }
      if (fin.usage.output_tokens > 0) {
        props.emplace_back("OUTPUT_TOKENS",
                           std::to_string(fin.usage.output_tokens));
      }
      if (fin.usage.cache_read_tokens > 0) {
        props.emplace_back("CACHE_READ_TOKENS",
                           std::to_string(fin.usage.cache_read_tokens));
      }
      if (fin.usage.cache_write_tokens > 0) {
        props.emplace_back("CACHE_WRITE_TOKENS",
                           std::to_string(fin.usage.cache_write_tokens));
      }
      if (is_compaction && fin.status == org::NodeStatus::Done) {
        final_title = tr(TextKey::SummaryDefaultTitle);
        props.emplace_back("COLLAPSED", "t");
      }
      size_t old_len = 0;
      std::string formatted;
      std::ptrdiff_t delta = 0;
      org::UpdateAssistantNodeInPlace(doc, u.assistant_node_id, final_title,
                                      fin.thinking, final_body, props, old_len,
                                      formatted, delta);
      append_persisted_tools(u.assistant_node_id, u.completed_steps, folded);
      if (is_compaction && fin.status == org::NodeStatus::Done) {
        folded.insert(u.assistant_node_id);
        if (const auto* sn = doc.Find(u.assistant_node_id);
            sn && !sn->parent_id.empty()) {
          if (const auto* par = doc.Find(sn->parent_id)) {
            for (const auto& cid : par->children) {
              if (cid == u.assistant_node_id) {
                break;
              }
              if (const auto* sib = doc.Find(cid);
                  sib && org::IsDialogueNode(*sib) &&
                  sib->kind != org::NodeKind::System) {
                folded.insert(cid);
              }
            }
          }
        }
        if (!comp_info.drop_user_node_id.empty()) {
          if (const auto* du = doc.Find(comp_info.drop_user_node_id);
              du && du->children.empty()) {
            org::DeleteSubtree(doc, du->id);
          }
        }
      }
      dirty = true;
      load_document_into_view(false, folded);
      if (is_compaction && fin.status == org::NodeStatus::Done) {
        jump_to_node(u.assistant_node_id);
      } else {
        restore_cursor_anchor(anchor);
      }
      if (!options.file_path.empty()) {
        save_document(/*force=*/false);
      }
      if (!external_conflict) {
        if (is_compaction && fin.status == org::NodeStatus::Done) {
          transient_note = tr(TextKey::NoteCompacted);
        } else if (fin.status == org::NodeStatus::Cancelled) {
          transient_note = tr(TextKey::NoteCancelled);
        } else if (fin.status == org::NodeStatus::Error) {
          transient_note = fin.error.empty()
                               ? tr(TextKey::NoteLlmError)
                               : TruncateDisplayCols(fin.error, 80);
        }
      }
      notify_subagent_parent();
      // Auto-compact when a completed assistant turn crosses context_window * compact_threshold.
      if (!is_compaction && !is_subagent && fin.status == org::NodeStatus::Done &&
          !final_body.empty()) {
        const auto gcfg = global_config_cache.Get();
        const auto cfg_res =
            llm::ResolveConfig(doc, u.assistant_node_id, &gcfg);
        if (cfg_res.Ok() && cfg_res.config.context_window > 0) {
          const int64_t used_in =
              fin.usage.input_tokens +
              ((cfg_res.config.protocol == llm::WireProtocol::AnthropicMessages)
                   ? (fin.usage.cache_read_tokens +
                      fin.usage.cache_write_tokens)
                   : 0);
          const int64_t threshold_tokens = static_cast<int64_t>(
              static_cast<double>(cfg_res.config.context_window) *
              cfg_res.config.compact_threshold);
          if (used_in >= threshold_tokens && threshold_tokens > 0) {
            util::Log().info(
                "auto-compacting after node='{}' used_in={} threshold={}",
                u.assistant_node_id, used_in, threshold_tokens);
            launch_compaction(u.assistant_node_id, {}, {});
          }
        }
      }
    }
  };

  auto drain_due_schedules = [&]() {
    if (edit_mode || org_view.IsEditing() || editor_terminal || prompt_open ||
        modal_create_cwd_open || modal_sched_open || modal_lang_open ||
        modal_profile_open || modal_revert_open || modal_sessions_open ||
        external_conflict) {
      return;
    }
    const auto now = std::chrono::system_clock::now();
    const auto due_ids = org::CollectDueScheduledNodeIds(doc, now);
    if (due_ids.empty()) {
      return;
    }
    auto target_is_running = [&](std::string_view tid) {
      for (const auto& [aid, target] : active_run_targets) {
        if (target == tid && llm_runner.IsRunning(aid)) {
          return true;
        }
      }
      return false;
    };
    const std::string stamp = org::FormatOrgTimestamp(
        org::MakeLocalTimestamp(now, /*active=*/false, /*has_time=*/true));
    for (const auto& id : due_ids) {
      if (target_is_running(id)) {
        continue;
      }
      const auto gcfg = global_config_cache.Get();
      const auto cfg_res = llm::ResolveConfig(doc, id, &gcfg);
      bool was_repeating = false;
      if (!org::MarkScheduledNodeTriggered(doc, id, now, was_repeating)) {
        continue;
      }
      dirty = true;
      util::Log().info("schedule triggered node='{}' repeating={} cfg_ok={}",
                       id, was_repeating, cfg_res.Ok());
      {
        const auto hooks = util::ParseHooksFromConfig(gcfg);
        if (!hooks.empty()) {
          const auto* triggered_node = doc.Find(id);
          const std::string ws_str =
              (effective_cwd().empty() ? session_dir() : effective_cwd()).string();
          const nlohmann::json payload = {
              {"event", "on_schedule"},
              {"node_id", id},
              {"title", triggered_node ? triggered_node->title : ""},
              {"scheduled_stamp", stamp},
              {"repeating", was_repeating},
              {"workspace", ws_str},
              {"session", options.file_path.string()},
          };
          (void)util::RunHooks(hooks, "on_schedule", payload,
                               {{"ORGNESS_NODE_ID", id},
                                {"ORGNESS_WORKSPACE", ws_str},
                                {"ORGNESS_SESSION", options.file_path.string()}});
        }
      }
      if (!cfg_res.Ok()) {
        const auto anchor = capture_cursor_anchor();
        const auto folded = snapshot_folded_node_ids();
        const auto body_folded = snapshot_body_folded_node_ids();
        const auto inner_folds = snapshot_inner_folds();
        load_document_into_view(false, folded);
        if (!thread_mode) {
          apply_fold_sets(folded, body_folded);
          restore_inner_folds(inner_folds, {});
        }
        restore_cursor_anchor(anchor);
        if (!options.file_path.empty()) {
          save_document(/*force=*/false);
        }
        transient_note = "schedule: " + TruncateDisplayCols(cfg_res.error, 70);
        continue;
      }
      if (!options.file_path.empty()) {
        save_document(/*force=*/false);
      }
      LlmLaunchOptions lopt;
      lopt.force_child = was_repeating;
      lopt.preserve_cursor = true;
      lopt.tool_mode = cfg_res.config.schedule_tools;
      lopt.scheduled_run_stamp = stamp;
      launch_llm_from(id, lopt);
    }
    resync_scheduler();
  };

  auto drain_org_mutations = [&]() {
    if (org_view.IsEditing() || editor_terminal) {
      return;
    }
    const auto muts = llm_runner.DrainOrgMutations();
    if (muts.empty()) {
      return;
    }
    const auto anchor = capture_cursor_anchor();
    const auto folded = snapshot_folded_node_ids();
    const auto body_folded = snapshot_body_folded_node_ids();
    const auto inner_folds = snapshot_inner_folds();
    bool changed = false;
    for (const auto& m : muts) {
      org::DocSnapshot before = capture_doc_snapshot();
      llm::ToolOutput res = llm::ApplyOrgMutation(doc, m);
      if (!res.is_error && before.doc.raw_source != doc.raw_source) {
        doc_history.PushUndo(std::move(before));
        dirty = true;
        changed = true;
      }
      llm_runner.ResolveOrgMutation(m.id, std::move(res));
    }
    if (changed) {
      load_document_into_view(false, folded);
      if (!thread_mode) {
        apply_fold_sets(folded, body_folded);
        restore_inner_folds(inner_folds, {});
      }
      restore_cursor_anchor(anchor);
      resync_scheduler();
      if (!options.file_path.empty()) {
        save_document(/*force=*/false);
      }
    }
  };

  auto drain_subagent_spawns = [&]() {
    if (org_view.IsEditing() || editor_terminal) {
      return;
    }
    const auto spawns = llm_runner.DrainSubagentSpawns();
    if (spawns.empty()) {
      return;
    }
    const auto anchor = capture_cursor_anchor();
    auto folded = snapshot_folded_node_ids();
    const auto body_folded = snapshot_body_folded_node_ids();
    const auto inner_folds = snapshot_inner_folds();
    bool tree_changed = false;
    const auto gcfg = global_config_cache.Get();
    const std::filesystem::path sdir = session_dir();
    const std::filesystem::path cwd = effective_cwd();
    const std::filesystem::path ws_dir = cwd.empty() ? sdir : cwd;

    for (const auto& s : spawns) {
      std::string child_user_id;
      std::string child_asst_id;
      std::string spawn_err;
      if (!llm::SpawnSubagentBranch(doc, s, child_user_id, child_asst_id,
                                    &spawn_err)) {
        llm_runner.ResolveSubagent(
            s.id, llm::ToolOutput{spawn_err, true, s.role, "", true});
        continue;
      }
      folded.insert(child_user_id);
      tree_changed = true;
      dirty = true;

      const auto cfg_res = llm::ResolveConfig(doc, child_user_id, &gcfg);
      if (!cfg_res.Ok()) {
        org::DeleteSubtree(doc, child_user_id);
        llm_runner.ResolveSubagent(
            s.id, llm::ToolOutput{"subagent config error: " + cfg_res.error,
                                  true, s.role, "", true});
        continue;
      }
      std::string extra_sys =
          "You are a focused subagent with role: " + s.role +
          ". Answer concisely and thoroughly for the delegating parent agent.";
      if (const std::string agents_txt = llm::LoadAgentsInstructions(ws_dir);
          !agents_txt.empty()) {
        extra_sys += "\n\n" + agents_txt;
      }
      llm::ContextResult ctx = llm::BuildContext(
          doc, child_user_id, sdir, cwd, cfg_res.config.merge_leaf_only,
          /*include_org_tools_hint=*/true, extra_sys);
      auto doc_snapshot = std::make_shared<org::OrgDocument>(doc);

      llm::RunRequest req;
      req.assistant_node_id = child_asst_id;
      req.target_node_id = child_user_id;
      req.config = cfg_res.config;
      req.context = std::move(ctx);
      req.doc_snapshot = std::move(doc_snapshot);
      req.session_path = options.file_path;
      req.workspace_dir = ws_dir;
      req.generate_title = true;
      req.plan_mode = (s.readonly || plan_mode);
      req.record_tool_artifacts = false;
      req.require_tool_approval = true;
      req.tool_approval_mode = llm::ToolApprovalMode::Ask;
      req.policy = llm::PolicyEngine::FromGlobalConfig(gcfg);
      req.hooks = util::ParseHooksFromConfig(gcfg);
      req.subagent_depth = s.depth;
      req.parent_run_id = s.parent_assistant_id;
      if (llm_runner.StartRun(std::move(req))) {
        active_run_targets[child_asst_id] = child_user_id;
        active_subagent_calls[child_asst_id] = s.id;
      } else {
        org::DeleteSubtree(doc, child_user_id);
        llm_runner.ResolveSubagent(
            s.id,
            llm::ToolOutput{"failed to start subagent run", true, s.role, "",
                            true});
      }
    }
    if (tree_changed) {
      load_document_into_view(false, folded);
      if (!thread_mode) {
        apply_fold_sets(folded, body_folded);
        restore_inner_folds(inner_folds, {});
      }
      restore_cursor_anchor(anchor);
    }
  };

  auto root_children = Container::Vertical({prompt_maybe, editor_slot});
  auto root_renderer = Renderer(root_children, [&]() {
    wakeup_pending.exchange(false, std::memory_order_acq_rel);
    if (editor_exit_pending) {
      reap_editor_if_done();
      reap_editor_temp_commit();
    }
    reap_babel_if_done();
    drain_llm_updates();
    drain_org_mutations();
    drain_subagent_spawns();
    drain_due_schedules();
    if (media_manager && media_manager->PumpPendingFrames()) {
      org_view.InvalidateLayout();
    }
    if (modal_media) {
      modal_media->PumpPendingFrames();
    }
    const auto pending_approval = llm_runner.PendingApproval();
    if (pending_approval.has_value() &&
        pending_approval->id != modal_approval_id) {
      modal_approval_id = pending_approval->id;
      modal_approval_choice = 0;
    } else if (!pending_approval.has_value()) {
      modal_approval_id = 0;
    }
    const auto pending_question = llm_runner.PendingQuestion();
    if (pending_question.has_value() &&
        pending_question->id != modal_question_id) {
      modal_question_id = pending_question->id;
      modal_question_cursor = 0;
      modal_question_checked.assign(pending_question->options.size(), false);
      modal_question_other.clear();
      modal_question_typing_other = pending_question->options.empty();
    } else if (!pending_question.has_value()) {
      modal_question_id = 0;
    }
    const bool need_blink =
        !editor_terminal && !modal_media && !modal_create_cwd_open &&
        !modal_sched_open && !modal_lang_open && !modal_profile_open &&
        !modal_revert_open && !modal_sessions_open &&
        !pending_approval.has_value() && !pending_question.has_value() &&
        !show_help && !show_agenda &&
        (prompt_open || (edit_mode && org_view.IsEditing()));
    update_caret_blink(need_blink, /*reset_phase=*/false);
    const bool caret_on = !need_blink || is_caret_on();
    org_view.SetCaretVisible(caret_on);

    const int cw = content_width();
    const int vp = pane_rows();

    Element body = org_component->Render() | xflex | yflex_grow;
    const int total_rows = org_view.TotalVisualRows(cw);

    Element scrollbar =
        RenderScrollbar(total_rows, vp, org_view.ScrollY(), dragging_scrollbar) |
        yflex_grow | reflect(scrollbar_box);

    Element main_area = hbox({
        text(" "),
        std::move(body),
        text(" "),
        std::move(scrollbar),
    });

    Elements stack = {std::move(main_area) | flex};
    if (prompt_open) {
      const std::string prefix = " " + std::string(PromptPrefix(prompt_mode));
      std::string count;
      if (prompt_mode == PromptMode::Search && !search_query.empty()) {
        count = std::to_string(search_idx >= 0 ? search_idx + 1 : 0) + "/" +
                std::to_string(search_hits.size()) + " ";
      } else if (prompt_mode == PromptMode::Filter &&
                 !org::ParseSparseQuery(prompt_buf).Empty()) {
        count = std::to_string(filter_idx >= 0 ? filter_idx + 1 : 0) + "/" +
                std::to_string(filter_match_ids.size()) + " ";
      }
      const int avail = std::max(
          1, term_size().dimx - string_width(prefix) - string_width(count));
      Elements row = {
          text(prefix) | dim,
          RenderPromptLine(prompt_buf, prompt_cursor, avail, caret_on) | flex,
      };
      if (!count.empty()) {
        row.push_back(text(count) | dim);
      }
      stack.push_back(hbox(std::move(row)));
    }
    if (show_footer_note()) {
      std::string note;
      if (edit_mode) {
        note = tr(org_view.IsEditing() ? TextKey::FooterEdit
                                       : TextKey::FooterEditReadOnly);
      } else if (external_conflict) {
        note = tr(TextKey::FooterDiskChanged);
      } else if (babel_running) {
        note = tr(TextKey::FooterRunningWord) + " " + babel_lang +
               "  Ctrl+R " + tr(TextKey::FooterCancelWord);
      } else if (llm_runner.ActiveCount() > 0) {
        note = tr(TextKey::FooterRunningWord) + " (" +
               std::to_string(llm_runner.ActiveCount()) + ")  Ctrl+G " +
               tr(TextKey::FooterCancelWord);
      } else if (!transient_note.empty()) {
        note = transient_note;
      } else {
        if (!narrow_root_id.empty()) {
          note = tr(show_filter_footer() ? TextKey::FooterNarrow
                                         : TextKey::FooterNarrowHint);
        }
        if (show_filter_footer()) {
          if (!note.empty()) {
            note += "  ";
          }
          note += tr(TextKey::FooterFilter) + " " + filter_query + "  " +
                  std::to_string(filter_idx >= 0 ? filter_idx + 1 : 0) + "/" +
                  std::to_string(filter_match_ids.size());
        }
      }
      Elements footer;
      if (!note.empty()) {
        footer.push_back(text(" " + note) | dim);
      }
      const std::string ctx_badge = build_context_footer_badge();
      const std::string sched_badge = build_schedule_footer_badge();
      std::string right_note;
      if (plan_mode) {
        right_note = tr(TextKey::FooterPlanMode);
      }
      if (!ctx_badge.empty()) {
        if (!right_note.empty()) {
          right_note += "  ";
        }
        right_note += ctx_badge;
      }
      if (!sched_badge.empty()) {
        if (!right_note.empty()) {
          right_note += "  ";
        }
        right_note += sched_badge;
      }
      if (options.debug_keys && !last_key_debug.empty()) {
        if (!right_note.empty()) {
          right_note += "  ";
        }
        right_note += last_key_debug;
      }
      if (!right_note.empty()) {
        footer.push_back(filler());
        footer.push_back(text(right_note + " ") | dim);
      }
      stack.push_back(hbox(std::move(footer)));
    }

    Element view = vbox(std::move(stack));
    if (editor_terminal) {
      const Dimensions sz = term_size();
      const int modal_w = std::max(10, sz.dimx - 6);
      const int modal_h = std::max(5, sz.dimy - 4);
      Element pane = editor_terminal->Render() |
                     size(WIDTH, EQUAL, modal_w) |
                     size(HEIGHT, EQUAL, modal_h);
      Element modal = vbox({
                          text(""),
                          hbox({text(" "), std::move(pane), text(" ")}),
                          text(""),
                      }) |
                      bgcolor(Color::RGB(18, 20, 26)) | clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (modal_media) {
      const Dimensions sz = term_size();
      const int max_w = std::max(4, sz.dimx - 8);
      const int max_h = std::max(4, sz.dimy - 6);
      const auto res = modal_media->Resolve(modal_link, max_w, max_h);
      modal_media_animated = res.is_animated;
      Element content;
      if (res.image && res.cols > 0 && res.rows > 0) {
        Elements inner;
        inner.push_back(kittyImage(res.image) |
                        size(WIDTH, EQUAL, res.cols) |
                        size(HEIGHT, EQUAL, res.rows));
        if (res.is_animated && !res.status_suffix.empty()) {
          inner.push_back(text(res.status_suffix) | dim | center);
        }
        content = vbox(std::move(inner));
      } else if (res.missing) {
        const std::string label =
            "cannot decode: " + (modal_mime.empty() ? "unknown" : modal_mime);
        content = text(label) | dim;
      }
      if (content) {
        Element modal = vbox({
                            text(""),
                            hbox({text(" "), std::move(content), text(" ")}),
                            text(""),
                        }) |
                        bgcolor(Color::RGB(16, 18, 24)) |
                        reflect(modal_media_box) | clear_under | center;
        view = dbox({std::move(view), std::move(modal)});
      }
    } else if (modal_create_cwd_open) {
      const Dimensions sz = term_size();
      const int max_w = std::clamp(sz.dimx - 8, 28, 84);
      const std::string path_label =
          TruncateDisplayCols(modal_create_cwd_path.string(),
                              std::max(10, max_w - 4));
      Element create_btn = text(" " + tr(TextKey::BtnCreate) + " ") | bold;
      Element cancel_btn = text(" " + tr(TextKey::BtnCancel) + " ");
      if (modal_create_cwd_choice == 0) {
        create_btn = std::move(create_btn) | inverted;
      } else {
        cancel_btn = std::move(cancel_btn) | bold | inverted;
      }
      Element modal =
          vbox({
              text(""),
              text("  " + tr(TextKey::CwdMissingTitle) + "  ") | bold,
              text("  " + path_label + "  ") | color(Color::CyanLight),
              text(""),
              text("  " + tr(TextKey::CwdCreatePrompt) + "  ") | dim,
              text(""),
              hbox({
                  text("  "),
                  std::move(create_btn) | reflect(modal_cwd_create_box),
                  text("  "),
                  std::move(cancel_btn) | reflect(modal_cwd_cancel_box),
                  text("  "),
              }),
              text(""),
          }) |
          bgcolor(Color::RGB(22, 24, 30)) | reflect(modal_cwd_box) |
          clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (pending_approval.has_value()) {
      const auto& ar = *pending_approval;
      const Dimensions sz = term_size();
      const int max_w = std::clamp(sz.dimx - 8, 34, 96);
      const int inner_w = std::max(12, max_w - 4);
      Elements rows;
      rows.push_back(text(""));
      rows.push_back(text("  " + tr(TextKey::ApprovalTitlePrefix) +
                          ar.tool_name + "  ") |
                     bold | color(Color::RGB(251, 191, 36)));
      if (!ar.summary.empty()) {
        rows.push_back(text("  " + TruncateDisplayCols(ar.summary, inner_w) +
                            "  ") |
                       color(Color::CyanLight));
      }
      if (!ar.workspace_dir.empty()) {
        rows.push_back(
            text("  cwd: " + TruncateDisplayCols(ar.workspace_dir,
                                                 std::max(8, inner_w - 5)) +
                 "  ") |
            dim);
      }
      if (!ar.preview_lines.empty()) {
        rows.push_back(text(""));
        for (const auto& pl : ar.preview_lines) {
          Element line_el =
              text("  " + TruncateDisplayCols(pl, inner_w) + "  ");
          if (pl.starts_with("- ")) {
            line_el = std::move(line_el) | color(Color::RGB(248, 113, 113));
          } else if (pl.starts_with("+ ")) {
            line_el = std::move(line_el) | color(Color::RGB(134, 239, 172));
          } else if (pl.starts_with("$ ")) {
            line_el = std::move(line_el) | color(Color::YellowLight);
          } else {
            line_el = std::move(line_el) | color(Color::GrayLight);
          }
          rows.push_back(std::move(line_el));
        }
      }
      rows.push_back(text(""));
      Element allow_btn = text(" " + tr(TextKey::BtnAllow) + " ");
      const std::string always_label =
          ar.suggested_pattern.empty() ? ar.tool_name : ar.suggested_pattern;
      Element always_btn = text(" " + tr(TextKey::BtnAlwaysPrefix) + " (" +
                                TruncateDisplayCols(always_label, 34) + ") ");
      Element deny_btn = text(" " + tr(TextKey::BtnDeny) + " ");
      if (modal_approval_choice == 0) {
        allow_btn = std::move(allow_btn) | bold | inverted;
      } else if (modal_approval_choice == 1) {
        always_btn = std::move(always_btn) | bold | inverted;
      } else {
        deny_btn = std::move(deny_btn) | bold | inverted;
      }
      rows.push_back(hbox({
          text("  "),
          std::move(allow_btn) | reflect(modal_approval_allow_box),
          text("  "),
          std::move(always_btn) | reflect(modal_approval_always_box),
          text("  "),
          std::move(deny_btn) | reflect(modal_approval_deny_box),
          text("  "),
      }));
      rows.push_back(text(""));
      Element modal = vbox(std::move(rows)) |
                      bgcolor(Color::RGB(22, 24, 30)) | clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (pending_question.has_value()) {
      const auto& pq = *pending_question;
      const Dimensions sz = term_size();
      const int max_w = std::clamp(sz.dimx - 8, 38, 92);
      const int inner_w = std::max(16, max_w - 4);
      Elements rows;
      rows.push_back(text(""));
      rows.push_back(text("  " + tr(TextKey::QuestionTitle) + "  ") | bold |
                     color(Color::CyanLight));
      rows.push_back(text("  " + TruncateDisplayCols(pq.question, inner_w) +
                          "  ") |
                     bold);
      rows.push_back(text(""));
      const int opt_count = static_cast<int>(pq.options.size());
      modal_question_opt_boxes.assign(static_cast<size_t>(opt_count), Box{});
      for (int i = 0; i < opt_count; ++i) {
        const bool cur = (!modal_question_typing_other && modal_question_cursor == i);
        const bool checked =
            i < static_cast<int>(modal_question_checked.size()) &&
            modal_question_checked[static_cast<size_t>(i)];
        std::string prefix = pq.multi_select ? (checked ? "[x] " : "[ ] ")
                                             : (cur ? "(●) " : "(○) ");
        std::string label =
            "  " + prefix + std::to_string(i + 1) + ". " +
            TruncateDisplayCols(pq.options[static_cast<size_t>(i)],
                                std::max(8, inner_w - 10)) +
            "  ";
        Element row_el = hbox({text(label), filler()});
        if (cur) {
          row_el = std::move(row_el) | bold | inverted;
        } else if (checked) {
          row_el = std::move(row_el) | color(Color::RGB(134, 239, 172));
        }
        rows.push_back(std::move(row_el) |
                       reflect(modal_question_opt_boxes[static_cast<size_t>(i)]));
      }
      {
        const bool on_other =
            modal_question_typing_other || modal_question_cursor == opt_count;
        const std::string other_val =
            modal_question_other + (modal_question_typing_other ? "▏" : "");
        Element other_el =
            hbox({text("  " + tr(TextKey::QuestionOtherLabel) +
                       TruncateDisplayCols(other_val, std::max(8, inner_w - 12)) +
                       "  "),
                  filler()});
        if (modal_question_typing_other) {
          other_el = std::move(other_el) | bold |
                     bgcolor(Color::RGB(38, 46, 62)) | color(Color::White);
        } else if (on_other) {
          other_el = std::move(other_el) | bold | inverted;
        } else {
          other_el = std::move(other_el) | dim;
        }
        rows.push_back(std::move(other_el) | reflect(modal_question_other_box));
      }
      rows.push_back(text(""));
      Element submit_btn =
          text(" " + tr(TextKey::BtnSubmit) + " ") | bold |
          color(Color::RGB(134, 239, 172));
      Element cancel_btn = text(" " + tr(TextKey::BtnCancel) + " ");
      rows.push_back(hbox({
          text("  "),
          std::move(submit_btn) | reflect(modal_question_submit_box),
          text("  "),
          std::move(cancel_btn) | reflect(modal_question_cancel_box),
          text("  "),
      }));
      rows.push_back(
          text("  " +
               tr(pq.multi_select ? TextKey::QuestionHintMulti
                                  : TextKey::QuestionHintSingle) +
               "  ") |
          dim);
      rows.push_back(text(""));
      Element modal = vbox(std::move(rows)) |
                      bgcolor(Color::RGB(22, 24, 30)) |
                      reflect(modal_question_box) | clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (show_help) {
      const auto [modal_w, modal_h] = help_modal_dims();
      const int hw = help_content_width();
      const int hh = help_pane_rows();
      const int total_rows = help_view.TotalVisualRows(hw);
      Element body = hbox({
          text("  "),
          help_component->Render() | size(WIDTH, EQUAL, hw) |
              size(HEIGHT, EQUAL, hh),
          text(" "),
          RenderScrollbar(total_rows, hh, help_view.ScrollY(), false),
          text(" "),
      });
      Element modal = vbox({
                          text(""),
                          std::move(body),
                          text(""),
                      }) |
                      size(WIDTH, EQUAL, modal_w) |
                      size(HEIGHT, EQUAL, modal_h) |
                      bgcolor(Color::RGB(22, 24, 30)) |
                      reflect(modal_help_box) | clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (show_agenda) {
      const auto [modal_w, modal_h] = help_modal_dims();
      const int aw = help_content_width();
      const int ah = help_pane_rows();
      const int total_rows = agenda_view.TotalVisualRows(aw);
      Element body = hbox({
          text("  "),
          agenda_component->Render() | size(WIDTH, EQUAL, aw) |
              size(HEIGHT, EQUAL, ah),
          text(" "),
          RenderScrollbar(total_rows, ah, agenda_view.ScrollY(), false),
          text(" "),
      });
      Element modal = vbox({
                          text(""),
                          std::move(body),
                          text(""),
                      }) |
                      size(WIDTH, EQUAL, modal_w) |
                      size(HEIGHT, EQUAL, modal_h) |
                      bgcolor(Color::RGB(22, 24, 30)) |
                      reflect(modal_agenda_box) | clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (modal_sched_open) {
      const auto& month_names = MonthNames(ui_lang);
      modal_sched_day_boxes.fill(Box{});
      const auto now_tt =
          std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
      std::tm today_tm{};
      const bool have_today = (::localtime_r(&now_tt, &today_tm) != nullptr);
      const int today_y = today_tm.tm_year + 1900;
      const int today_m = today_tm.tm_mon + 1;
      const int today_d = today_tm.tm_mday;

      std::tm first_tm{};
      first_tm.tm_year = modal_sched_year - 1900;
      first_tm.tm_mon = modal_sched_month - 1;
      first_tm.tm_mday = 1;
      first_tm.tm_hour = 12;
      first_tm.tm_isdst = -1;
      int lead_blanks = 0;
      const std::time_t first_tt = std::mktime(&first_tm);
      std::tm first_out{};
      if (first_tt != static_cast<std::time_t>(-1) &&
          ::localtime_r(&first_tt, &first_out)) {
        lead_blanks = (first_out.tm_wday + 6) % 7;
      }
      const int days_count =
          sched_days_in_month(modal_sched_year, modal_sched_month);
      const std::string month_title =
          std::string(month_names[static_cast<size_t>(
              std::clamp(modal_sched_month, 1, 12) - 1)]) +
          " " + std::to_string(modal_sched_year);
      const bool cal_focused = (modal_sched_focus == SchedFocus::Calendar);

      Elements cal_rows;
      cal_rows.push_back(hbox({
          text("‹") | dim | reflect(modal_sched_prev_month_box),
          filler(),
          text(month_title) | bold |
              color(cal_focused ? Color::White : Color::GrayLight),
          filler(),
          text("›") | dim | reflect(modal_sched_next_month_box),
      }));
      cal_rows.push_back(text(tr(TextKey::SchedWeekdays)) | dim);
      int day_num = 1;
      for (int week = 0; week < 6; ++week) {
        Elements cols;
        for (int wd = 0; wd < 7; ++wd) {
          if (wd > 0) {
            cols.push_back(text(" "));
          }
          const int cell = week * 7 + wd;
          if (cell < lead_blanks || day_num > days_count) {
            cols.push_back(text("  "));
            continue;
          }
          char dbuf[8];
          std::snprintf(dbuf, sizeof(dbuf), "%2d", day_num);
          Element cell_el = text(dbuf);
          const bool is_sel = (day_num == modal_sched_day);
          const bool is_today = have_today && (modal_sched_year == today_y) &&
                                (modal_sched_month == today_m) &&
                                (day_num == today_d);
          if (is_sel && cal_focused) {
            cell_el = std::move(cell_el) | bold | inverted;
          } else if (is_sel) {
            cell_el = std::move(cell_el) | bold | color(Color::RGB(56, 189, 248));
          } else if (is_today) {
            cell_el = std::move(cell_el) | color(Color::CyanLight) | underlined;
          } else if (wd >= 5) {
            cell_el = std::move(cell_el) | dim;
          }
          cols.push_back(std::move(cell_el) |
                         reflect(modal_sched_day_boxes[static_cast<size_t>(day_num)]));
          ++day_num;
        }
        cal_rows.push_back(hbox(std::move(cols)));
      }
      Element cal_col = vbox(std::move(cal_rows)) | size(WIDTH, EQUAL, 20) |
                        reflect(modal_sched_cal_box);

      char hbuf[8];
      char mbuf[8];
      std::snprintf(hbuf, sizeof(hbuf), " %02d ", modal_sched_hour);
      std::snprintf(mbuf, sizeof(mbuf), " %02d ", modal_sched_minute);
      const bool h_focused = (modal_sched_focus == SchedFocus::Hour);
      const bool m_focused = (modal_sched_focus == SchedFocus::Minute);
      const bool r_focused = (modal_sched_focus == SchedFocus::Repeat);
      Element hour_el = text(hbuf) | bold;
      Element min_el = text(mbuf) | bold;
      if (h_focused) {
        hour_el = std::move(hour_el) | inverted;
      } else {
        hour_el = std::move(hour_el) | color(Color::RGB(56, 189, 248));
      }
      if (m_focused) {
        min_el = std::move(min_el) | inverted;
      } else {
        min_el = std::move(min_el) | color(Color::RGB(56, 189, 248));
      }
      const std::string rep_none = tr(TextKey::SchedRepeatNone);
      std::string rep_label = rep_none;
      bool has_repeater = false;
      if (modal_sched_rep_idx >= 0 &&
          modal_sched_rep_idx < static_cast<int>(modal_sched_repeaters.size()) &&
          modal_sched_repeaters[static_cast<size_t>(modal_sched_rep_idx)].Valid()) {
        rep_label = FormatRepeaterSuffix(
            modal_sched_repeaters[static_cast<size_t>(modal_sched_rep_idx)]);
        has_repeater = true;
      }
      Element rep_val = text(" " + rep_label + " ");
      if (r_focused) {
        rep_val = std::move(rep_val) | bold | inverted;
      } else if (has_repeater) {
        rep_val = std::move(rep_val) | color(Color::RGB(192, 132, 252));
      }

      Element time_col =
          vbox({
              text(tr(TextKey::SchedTime)) | dim,
              text(""),
              hbox({
                  text(" ▲  ") | dim | reflect(modal_sched_hour_up_box),
                  text(" "),
                  text(" ▲  ") | dim | reflect(modal_sched_min_up_box),
              }),
              hbox({
                  std::move(hour_el) | reflect(modal_sched_hour_box),
                  text(":") | bold,
                  std::move(min_el) | reflect(modal_sched_min_box),
              }),
              hbox({
                  text(" ▼  ") | dim | reflect(modal_sched_hour_down_box),
                  text(" "),
                  text(" ▼  ") | dim | reflect(modal_sched_min_down_box),
              }),
              text(""),
              text(tr(TextKey::SchedRepeat)) | dim,
              hbox({
                  text("‹") | dim | reflect(modal_sched_rep_prev_box),
                  std::move(rep_val) | reflect(modal_sched_rep_box),
                  text("›") | dim | reflect(modal_sched_rep_next_box),
              }),
          }) |
          size(WIDTH, GREATER_THAN, 13);

      Element apply_btn = text(" " + tr(TextKey::BtnApply) + " ") | bold;
      if (modal_sched_focus == SchedFocus::Apply) {
        apply_btn = std::move(apply_btn) | inverted;
      } else {
        apply_btn = std::move(apply_btn) | color(Color::RGB(134, 239, 172));
      }
      Element cancel_btn = text(" " + tr(TextKey::BtnCancel) + " ");
      if (modal_sched_focus == SchedFocus::Cancel) {
        cancel_btn = std::move(cancel_btn) | bold | inverted;
      }
      Elements btn_row = {
          text("  "),
          std::move(apply_btn) | reflect(modal_sched_apply_box),
      };
      if (modal_sched_had_existing) {
        Element clear_btn = text(" " + tr(TextKey::BtnClear) + " ");
        if (modal_sched_focus == SchedFocus::Clear) {
          clear_btn = std::move(clear_btn) | bold | inverted;
        } else {
          clear_btn = std::move(clear_btn) | color(Color::RGB(248, 113, 113));
        }
        btn_row.push_back(text("  "));
        btn_row.push_back(std::move(clear_btn) | reflect(modal_sched_clear_box));
      } else {
        modal_sched_clear_box = Box{};
      }
      btn_row.push_back(text("  "));
      btn_row.push_back(std::move(cancel_btn) | reflect(modal_sched_cancel_box));
      btn_row.push_back(text("  "));

      const std::string preview = org::FormatOrgTimestamp(sched_build_timestamp());
      Element sched_tab = text(" " + tr(TextKey::SchedTabScheduled) + " ");
      Element dead_tab = text(" " + tr(TextKey::SchedTabDeadline) + " ");
      if (modal_sched_kind == 0) {
        sched_tab = std::move(sched_tab) | bold | color(Color::CyanLight) | underlined;
        dead_tab = std::move(dead_tab) | dim;
      } else {
        sched_tab = std::move(sched_tab) | dim;
        dead_tab = std::move(dead_tab) | bold | color(Color::RGB(248, 113, 113)) | underlined;
      }
      Element modal =
          vbox({
              text(""),
              hbox({
                  text("  "),
                  std::move(sched_tab) | reflect(modal_sched_tab_sched_box),
                  text("  "),
                  std::move(dead_tab) | reflect(modal_sched_tab_dead_box),
                  text("  "),
              }),
              text("  " + preview + "  ") |
                  color(modal_sched_kind == 1 ? Color::RGB(248, 113, 113)
                                              : Color::CyanLight),
              text(""),
              hbox({
                  text("  "),
                  std::move(cal_col),
                  text("    "),
                  std::move(time_col),
                  text("  "),
              }),
              text(""),
              hbox(std::move(btn_row)),
              text(""),
          }) |
          bgcolor(Color::RGB(22, 24, 30)) | reflect(modal_sched_box) |
          clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (modal_lang_open) {
      auto make_lang_row = [&](int idx, TextKey key) {
        const bool active = (idx == (ui_lang == Lang::Ru ? 1 : 0));
        const bool selected = (idx == modal_lang_choice);
        const std::string label =
            std::string(active ? " ● " : "   ") + tr(key) + " ";
        Element el = hbox({text(label), filler()}) |
                     size(WIDTH, GREATER_THAN, 18);
        if (selected) {
          el = std::move(el) | bold | inverted;
        } else if (active) {
          el = std::move(el) | color(Color::CyanLight);
        }
        return el;
      };
      Element modal =
          vbox({
              text(""),
              text("  " + tr(TextKey::LangTitle) + "  ") | bold,
              text(""),
              hbox({
                  text("  "),
                  make_lang_row(0, TextKey::LangEnglish) |
                      reflect(modal_lang_en_box),
                  text("  "),
              }),
              hbox({
                  text("  "),
                  make_lang_row(1, TextKey::LangRussian) |
                      reflect(modal_lang_ru_box),
                  text("  "),
              }),
              text(""),
          }) |
          bgcolor(Color::RGB(22, 24, 30)) | reflect(modal_lang_box) |
          clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (modal_profile_open) {
      const bool can_branch = !modal_profile_target_id.empty();
      const std::string cur_prof = active_profile_for_scope(modal_profile_scope);
      const bool has_clear = !cur_prof.empty();
      const size_t n_prof = modal_profile_cfg.profiles.size();
      const size_t total_rows = n_prof + (has_clear ? 1 : 0);
      modal_profile_row_boxes.assign(total_rows, Box{});

      Element sess_tab = text(" " + tr(TextKey::ProfileScopeSession) + " ");
      if (modal_profile_scope == 0) {
        sess_tab = std::move(sess_tab) | bold | color(Color::CyanLight) | underlined;
      } else {
        sess_tab = std::move(sess_tab) | dim;
      }
      Elements scope_row = {
          text("  "),
          std::move(sess_tab) | reflect(modal_profile_scope_session_box),
      };
      if (can_branch) {
        Element br_tab = text(" " + tr(TextKey::ProfileScopeBranch) + " ");
        if (modal_profile_scope == 1) {
          br_tab = std::move(br_tab) | bold | color(Color::CyanLight) | underlined;
        } else {
          br_tab = std::move(br_tab) | dim;
        }
        scope_row.push_back(text("  "));
        scope_row.push_back(std::move(br_tab) |
                            reflect(modal_profile_scope_branch_box));
      } else {
        modal_profile_scope_branch_box = Box{};
      }
      scope_row.push_back(text("  "));

      Elements rows;
      rows.push_back(text(""));
      rows.push_back(text("  " + tr(TextKey::ProfileTitle) + "  ") | bold);
      rows.push_back(hbox(std::move(scope_row)));
      rows.push_back(text(""));

      if (total_rows == 0) {
        rows.push_back(text("  " + tr(TextKey::ProfileEmptyHint) + "  ") | dim);
        rows.push_back(
            text("  " + modal_profile_cfg.source_path.string() + "  ") |
            color(Color::CyanLight));
      } else {
        for (size_t i = 0; i < n_prof; ++i) {
          const auto& p = modal_profile_cfg.profiles[i];
          const bool active = org::EqualsIgnoreCaseAscii(p.name, cur_prof);
          const bool selected = (static_cast<int>(i) == modal_profile_choice);
          std::string subtitle;
          if (const auto prov = p.Get("PROVIDER")) {
            subtitle += std::string(*prov);
          }
          if (const auto mod = p.Get("MODEL")) {
            if (!subtitle.empty()) {
              subtitle += "/";
            }
            subtitle += std::string(*mod);
          }
          const std::string left =
              std::string(active ? " ● " : "   ") + p.name + "  ";
          Element row_el = hbox({
                               text(left),
                               filler(),
                               text(subtitle + " ") | dim,
                           }) |
                           size(WIDTH, GREATER_THAN, 42);
          if (selected) {
            row_el = std::move(row_el) | bold | inverted;
          } else if (active) {
            row_el = std::move(row_el) | color(Color::CyanLight);
          }
          rows.push_back(hbox({
              text("  "),
              std::move(row_el) | reflect(modal_profile_row_boxes[i]),
              text("  "),
          }));
        }
        if (has_clear) {
          const size_t idx = n_prof;
          const bool selected = (static_cast<int>(idx) == modal_profile_choice);
          Element row_el =
              hbox({text("   " + tr(TextKey::ProfileClearOption) + " "),
                    filler()}) |
              size(WIDTH, GREATER_THAN, 42);
          if (selected) {
            row_el = std::move(row_el) | bold | inverted;
          } else {
            row_el = std::move(row_el) | color(Color::RGB(248, 113, 113));
          }
          rows.push_back(hbox({
              text("  "),
              std::move(row_el) | reflect(modal_profile_row_boxes[idx]),
              text("  "),
          }));
        }
      }
      rows.push_back(text(""));
      Element modal = vbox(std::move(rows)) |
                      bgcolor(Color::RGB(22, 24, 30)) |
                      reflect(modal_profile_box) | clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (modal_revert_open) {
      Element ok_btn = text(" " + tr(TextKey::BtnOverwrite) + " ") | bold;
      Element cancel_btn = text(" " + tr(TextKey::BtnCancel) + " ");
      if (modal_revert_choice == 0) {
        ok_btn = std::move(ok_btn) | inverted;
      } else {
        cancel_btn = std::move(cancel_btn) | bold | inverted;
      }
      Element modal =
          vbox({
              text(""),
              text("  " + tr(TextKey::RevertConflictTitle) + "  ") | bold |
                  color(Color::RGB(251, 191, 36)),
              text("  " + TruncateDisplayCols(modal_revert_conflict_path, 64) +
                   "  ") |
                  color(Color::CyanLight),
              text(""),
              text("  " + tr(TextKey::RevertConflictPrompt) + "  ") | dim,
              text(""),
              hbox({
                  text("  "),
                  std::move(ok_btn) | reflect(modal_revert_ok_box),
                  text("  "),
                  std::move(cancel_btn) | reflect(modal_revert_cancel_box),
                  text("  "),
              }),
              text(""),
          }) |
          bgcolor(Color::RGB(22, 24, 30)) | reflect(modal_revert_box) |
          clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    } else if (modal_sessions_open) {
      const Dimensions sz = term_size();
      const int max_w = std::clamp(sz.dimx - 8, 46, 98);
      const int inner_w = std::max(20, max_w - 4);
      auto make_tab = [&](int idx, TextKey tk) {
        Element el = text(" " + tr(tk) + " ");
        if (modal_sessions_tab == idx) {
          el = std::move(el) | bold | color(Color::CyanLight) | underlined;
        } else {
          el = std::move(el) | dim;
        }
        return el;
      };
      Elements rows;
      rows.push_back(text(""));
      rows.push_back(hbox({
          text("  " + tr(TextKey::SessionsTitle) + "   ") | bold,
          make_tab(0, TextKey::SessionsTabRecent) |
              reflect(modal_sessions_tab0_box),
          text("  "),
          make_tab(1, TextKey::SessionsTabTemplates) |
              reflect(modal_sessions_tab1_box),
          text("  "),
          make_tab(2, TextKey::SessionsTabSearch) |
              reflect(modal_sessions_tab2_box),
          text("  "),
      }));
      const TextKey qlabel =
          (modal_sessions_tab == 0)
              ? TextKey::SessionsFilterLabel
              : ((modal_sessions_tab == 1) ? TextKey::SessionsNewTitleLabel
                                           : TextKey::SessionsSearchLabel);
      rows.push_back(
          hbox({text("  " + tr(qlabel)) | dim,
                text(TruncateDisplayCols(modal_sessions_query,
                                         std::max(10, inner_w - 14)) +
                     "▏") |
                    bold | color(Color::White),
                filler()}) |
          bgcolor(Color::RGB(34, 40, 52)));
      rows.push_back(text(""));

      constexpr int kMaxRows = 12;
      if (modal_sessions_tab == 0) {
        const auto items = filtered_sessions();
        const int n = static_cast<int>(items.size());
        if (n == 0) {
          modal_sessions_row_boxes.clear();
          rows.push_back(text("  " + tr(TextKey::SessionsEmpty) + "  ") | dim);
        } else {
          modal_sessions_choice = std::clamp(modal_sessions_choice, 0, n - 1);
          const int start = std::max(0, modal_sessions_choice - kMaxRows + 1);
          const int end = std::min(n, start + kMaxRows);
          modal_sessions_row_boxes.assign(static_cast<size_t>(end - start),
                                          Box{});
          for (int i = start; i < end; ++i) {
            const auto* e = items[static_cast<size_t>(i)];
            const bool sel = (i == modal_sessions_choice);
            std::string line =
                "  " + TruncateDisplayCols(e->title, 28) + "  " +
                TruncateDisplayCols(e->path.filename().string(),
                                    std::max(12, inner_w - 34));
            Element el = hbox({text(line), filler()}) |
                         size(WIDTH, GREATER_THAN, inner_w);
            if (sel) {
              el = std::move(el) | bold | inverted;
            }
            rows.push_back(
                std::move(el) |
                reflect(modal_sessions_row_boxes[static_cast<size_t>(i - start)]));
          }
        }
      } else if (modal_sessions_tab == 1) {
        const int n = static_cast<int>(modal_sessions_templates.size());
        if (n == 0) {
          modal_sessions_row_boxes.clear();
          rows.push_back(text("  " + tr(TextKey::SessionsEmpty) + "  ") | dim);
        } else {
          modal_sessions_choice = std::clamp(modal_sessions_choice, 0, n - 1);
          const int start = std::max(0, modal_sessions_choice - kMaxRows + 1);
          const int end = std::min(n, start + kMaxRows);
          modal_sessions_row_boxes.assign(static_cast<size_t>(end - start),
                                          Box{});
          for (int i = start; i < end; ++i) {
            const auto& t = modal_sessions_templates[static_cast<size_t>(i)];
            const bool sel = (i == modal_sessions_choice);
            std::string line =
                "  " + t.name +
                (t.description.empty()
                     ? ""
                     : (" — " + TruncateDisplayCols(t.description,
                                                    std::max(12, inner_w - 20))));
            Element el = hbox({text(line), filler()}) |
                         size(WIDTH, GREATER_THAN, inner_w);
            if (sel) {
              el = std::move(el) | bold | inverted;
            }
            rows.push_back(
                std::move(el) |
                reflect(modal_sessions_row_boxes[static_cast<size_t>(i - start)]));
          }
        }
      } else {
        const int n = static_cast<int>(modal_sessions_hits.size());
        if (n == 0) {
          modal_sessions_row_boxes.clear();
          rows.push_back(text("  " + tr(TextKey::SessionsEmpty) + "  ") | dim);
        } else {
          modal_sessions_choice = std::clamp(modal_sessions_choice, 0, n - 1);
          const int start = std::max(0, modal_sessions_choice - kMaxRows + 1);
          const int end = std::min(n, start + kMaxRows);
          modal_sessions_row_boxes.assign(static_cast<size_t>(end - start),
                                          Box{});
          for (int i = start; i < end; ++i) {
            const auto& h = modal_sessions_hits[static_cast<size_t>(i)];
            const bool sel = (i == modal_sessions_choice);
            std::string line =
                "  [" + TruncateDisplayCols(h.file_title, 18) + "] " +
                TruncateDisplayCols(h.snippet, std::max(16, inner_w - 26));
            Element el = hbox({text(line), filler()}) |
                         size(WIDTH, GREATER_THAN, inner_w);
            if (sel) {
              el = std::move(el) | bold | inverted;
            }
            rows.push_back(
                std::move(el) |
                reflect(modal_sessions_row_boxes[static_cast<size_t>(i - start)]));
          }
        }
      }
      rows.push_back(text(""));
      rows.push_back(text("  " + tr(TextKey::SessionsHint) + "  ") | dim);
      rows.push_back(text(""));
      Element modal = vbox(std::move(rows)) |
                      bgcolor(Color::RGB(22, 24, 30)) |
                      reflect(modal_sessions_box) | clear_under | center;
      view = dbox({std::move(view), std::move(modal)});
    }
    return view;
  });

  auto app = CatchEvent(root_renderer, [&](Event event) {
    struct CheckboxTxFlusher {
      bool& pending;
      org::DocSnapshot& before;
      const org::OrgDocument& current;
      org::DocHistory& history;
      ~CheckboxTxFlusher() {
        if (pending) {
          pending = false;
          if (before.doc.raw_source != current.raw_source) {
            history.PushUndo(std::move(before));
          }
          before = {};
        }
      }
    } checkbox_tx_flusher{checkbox_tx_pending, checkbox_tx_before, doc,
                          doc_history};
    reap_babel_if_done();
    if (editor_terminal) {
      const bool handled = editor_terminal->OnEvent(event);
      if (editor_exit_pending) {
        reap_editor_if_done();
        reap_editor_temp_commit();
      }
      return handled || event != Event::Custom;
    }

    if (IsDebuggableKeyEvent(event)) {
      util::Log().debug(
          "key {} edit_mode={} editing={} prompt={} line={} node='{}' preamble={}",
          FormatKeyDebug(event), edit_mode, org_view.IsEditing(),
          static_cast<int>(prompt_mode), org_view.CursorSourceLine(),
          active_node_id(), cursor_in_preamble());
      transient_note.clear();
      if (prompt_open || (edit_mode && org_view.IsEditing())) {
        update_caret_blink(/*active=*/true, /*reset_phase=*/true);
      }
      if (options.debug_keys) {
        last_key_debug = FormatKeyDebug(event);
        post_wakeup();
      }
    } else if (event.is_mouse() && event.mouse().motion == Mouse::Pressed &&
               (prompt_open || (edit_mode && org_view.IsEditing()))) {
      update_caret_blink(/*active=*/true, /*reset_phase=*/true);
    }

    if (event == Event::CtrlQ || event == Event::F10 ||
        (event == Event::CtrlC && !edit_mode)) {
      commit_inline_edit();
      edit_mode = false;
      screen.Exit();
      return true;
    }

    if (modal_media) {
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
            modal_media_box.x_max >= modal_media_box.x_min) {
          if (!modal_media_box.Contain(m.x, m.y)) {
            close_media_modal();
          } else if (modal_media_animated) {
            modal_media->TogglePlay(modal_link);
          }
        }
        return true;
      }
      if (event == Event::Escape || event == Event::Return ||
          event == Event::Character('q')) {
        close_media_modal();
        return true;
      }
      if (event == Event::Character(' ')) {
        modal_media->TogglePlay(modal_link);
        return true;
      }
      if (event == Event::Character('m')) {
        modal_media->ToggleMute(modal_link);
        return true;
      }
      if (event == Event::Character('[')) {
        modal_media->Seek(modal_link, -5.0);
        return true;
      }
      if (event == Event::Character(']')) {
        modal_media->Seek(modal_link, 5.0);
        return true;
      }
      return event != Event::Custom;
    }

    if (modal_create_cwd_open) {
      auto finish_cwd_modal = [&](bool do_create) {
        const std::filesystem::path target_path = modal_create_cwd_path;
        modal_create_cwd_open = false;
        modal_create_cwd_path.clear();
        modal_cwd_box = Box{};
        modal_cwd_create_box = Box{};
        modal_cwd_cancel_box = Box{};
        if (media_manager && !modal_media && !editor_terminal && !show_help &&
            !show_agenda && !modal_sched_open && !modal_lang_open &&
            !modal_profile_open) {
          media_manager->SetPausedAll(false);
        }
        if (!do_create) {
          transient_note = tr(TextKey::NoteCwdNotCreated);
          return;
        }
        std::error_code mk_ec;
        std::filesystem::create_directories(target_path, mk_ec);
        if (mk_ec) {
          util::Log().warn("cwd mkdir failed path='{}' err='{}'",
                           target_path.string(), mk_ec.message());
          transient_note =
              TruncateDisplayCols("mkdir failed: " + mk_ec.message(), 80);
        } else {
          util::Log().info("cwd created path='{}'", target_path.string());
          transient_note =
              TruncateDisplayCols("created: " + target_path.string(), 80);
        }
      };
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          if (modal_cwd_create_box.x_max >= modal_cwd_create_box.x_min &&
              modal_cwd_create_box.Contain(m.x, m.y)) {
            finish_cwd_modal(true);
          } else if ((modal_cwd_cancel_box.x_max >= modal_cwd_cancel_box.x_min &&
                      modal_cwd_cancel_box.Contain(m.x, m.y)) ||
                     (modal_cwd_box.x_max >= modal_cwd_box.x_min &&
                      !modal_cwd_box.Contain(m.x, m.y))) {
            finish_cwd_modal(false);
          }
        }
        return true;
      }
      if (event == Event::ArrowLeft || event == Event::ArrowRight ||
          event == Event::Tab || event == Event::TabReverse) {
        modal_create_cwd_choice = 1 - modal_create_cwd_choice;
        return true;
      }
      if (event == Event::Return) {
        finish_cwd_modal(modal_create_cwd_choice == 0);
        return true;
      }
      if (event == Event::Character('y') || event == Event::Character('Y') ||
          event == Event::Character("д") || event == Event::Character("Д")) {
        finish_cwd_modal(true);
        return true;
      }
      if (event == Event::Escape || event == Event::Character('n') ||
          event == Event::Character('N') || event == Event::Character("н") ||
          event == Event::Character("Н")) {
        finish_cwd_modal(false);
        return true;
      }
      return event != Event::Custom;
    }

    if (const auto pending = llm_runner.PendingApproval();
        pending.has_value()) {
      if (pending->id != modal_approval_id) {
        modal_approval_id = pending->id;
        modal_approval_choice = 0;
      }
      auto decide = [&](llm::ApprovalDecision d) {
        llm_runner.ResolveApproval(pending->id, d);
        modal_approval_id = 0;
        modal_approval_choice = 0;
        modal_approval_allow_box = Box{};
        modal_approval_always_box = Box{};
        modal_approval_deny_box = Box{};
      };
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          if (modal_approval_allow_box.x_max >= modal_approval_allow_box.x_min &&
              modal_approval_allow_box.Contain(m.x, m.y)) {
            decide(llm::ApprovalDecision::AllowOnce);
          } else if (modal_approval_always_box.x_max >=
                         modal_approval_always_box.x_min &&
                     modal_approval_always_box.Contain(m.x, m.y)) {
            decide(llm::ApprovalDecision::AllowSession);
          } else if (modal_approval_deny_box.x_max >=
                         modal_approval_deny_box.x_min &&
                     modal_approval_deny_box.Contain(m.x, m.y)) {
            decide(llm::ApprovalDecision::Deny);
          }
        }
        return true;
      }
      if (event == Event::CtrlG) {
        llm_runner.Cancel(pending->assistant_node_id);
        transient_note = tr(TextKey::NoteCancelling);
        return true;
      }
      if (event == Event::ArrowLeft || event == Event::TabReverse) {
        modal_approval_choice = (modal_approval_choice + 2) % 3;
        return true;
      }
      if (event == Event::ArrowRight || event == Event::Tab) {
        modal_approval_choice = (modal_approval_choice + 1) % 3;
        return true;
      }
      if (event == Event::Return) {
        if (modal_approval_choice == 0) {
          decide(llm::ApprovalDecision::AllowOnce);
        } else if (modal_approval_choice == 1) {
          decide(llm::ApprovalDecision::AllowSession);
        } else {
          decide(llm::ApprovalDecision::Deny);
        }
        return true;
      }
      if (event == Event::Character('y') || event == Event::Character('Y') ||
          event == Event::Character("д") || event == Event::Character("Д")) {
        decide(llm::ApprovalDecision::AllowOnce);
        return true;
      }
      if (event == Event::Character('a') || event == Event::Character('A') ||
          event == Event::Character("в") || event == Event::Character("В")) {
        decide(llm::ApprovalDecision::AllowSession);
        return true;
      }
      if (event == Event::Escape || event == Event::Character('n') ||
          event == Event::Character('N') || event == Event::Character("н") ||
          event == Event::Character("Н")) {
        decide(llm::ApprovalDecision::Deny);
        return true;
      }
      return event != Event::Custom;
    }

    if (const auto pq = llm_runner.PendingQuestion(); pq.has_value()) {
      const int opt_count = static_cast<int>(pq->options.size());
      if (pq->id != modal_question_id) {
        modal_question_id = pq->id;
        modal_question_cursor = 0;
        modal_question_checked.assign(static_cast<size_t>(opt_count), false);
        modal_question_other.clear();
        modal_question_typing_other = (opt_count == 0);
      }
      auto submit_question = [&](bool cancelled) {
        llm::QuestionAnswer ans;
        ans.cancelled = cancelled;
        if (!cancelled) {
          if (pq->multi_select) {
            for (int i = 0; i < opt_count; ++i) {
              if (i < static_cast<int>(modal_question_checked.size()) &&
                  modal_question_checked[static_cast<size_t>(i)]) {
                ans.selected_options.push_back(
                    pq->options[static_cast<size_t>(i)]);
              }
            }
            if (ans.selected_options.empty() && modal_question_other.empty() &&
                !modal_question_typing_other && modal_question_cursor >= 0 &&
                modal_question_cursor < opt_count) {
              ans.selected_options.push_back(
                  pq->options[static_cast<size_t>(modal_question_cursor)]);
            }
          } else if (!modal_question_typing_other &&
                     modal_question_cursor >= 0 &&
                     modal_question_cursor < opt_count) {
            ans.selected_options.push_back(
                pq->options[static_cast<size_t>(modal_question_cursor)]);
          }
          ans.custom_text = modal_question_other;
        }
        llm_runner.ResolveQuestion(pq->id, std::move(ans));
        modal_question_id = 0;
        modal_question_cursor = 0;
        modal_question_checked.clear();
        modal_question_other.clear();
        modal_question_typing_other = false;
        modal_question_box = Box{};
        modal_question_opt_boxes.clear();
        modal_question_other_box = Box{};
        modal_question_submit_box = Box{};
        modal_question_cancel_box = Box{};
      };
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          if (modal_question_submit_box.Contain(m.x, m.y)) {
            submit_question(false);
            return true;
          }
          if (modal_question_cancel_box.Contain(m.x, m.y)) {
            submit_question(true);
            return true;
          }
          if (modal_question_other_box.Contain(m.x, m.y)) {
            modal_question_cursor = opt_count;
            modal_question_typing_other = true;
            return true;
          }
          for (int i = 0; i < static_cast<int>(modal_question_opt_boxes.size());
               ++i) {
            if (modal_question_opt_boxes[static_cast<size_t>(i)].Contain(m.x,
                                                                         m.y)) {
              modal_question_cursor = i;
              modal_question_typing_other = false;
              if (pq->multi_select &&
                  i < static_cast<int>(modal_question_checked.size())) {
                modal_question_checked[static_cast<size_t>(i)] =
                    !modal_question_checked[static_cast<size_t>(i)];
              } else if (!pq->multi_select) {
                submit_question(false);
              }
              return true;
            }
          }
        }
        return true;
      }
      if (event == Event::CtrlG) {
        llm_runner.Cancel(pq->assistant_node_id);
        transient_note = tr(TextKey::NoteCancelling);
        return true;
      }
      if (modal_question_typing_other) {
        if (event == Event::Escape) {
          if (opt_count > 0) {
            modal_question_typing_other = false;
          } else {
            submit_question(true);
          }
          return true;
        }
        if (event == Event::Return) {
          submit_question(false);
          return true;
        }
        if (event == Event::ArrowUp && opt_count > 0) {
          modal_question_typing_other = false;
          modal_question_cursor = opt_count - 1;
          return true;
        }
        if (event == Event::Backspace) {
          while (!modal_question_other.empty()) {
            const unsigned char b =
                static_cast<unsigned char>(modal_question_other.back());
            modal_question_other.pop_back();
            if ((b & 0xC0) != 0x80) break;
          }
          return true;
        }
        if (event.is_character()) {
          modal_question_other += event.character();
          return true;
        }
        return event != Event::Custom;
      }
      if (event == Event::Escape) {
        submit_question(true);
        return true;
      }
      if (event == Event::ArrowUp || event == Event::Character('k')) {
        modal_question_cursor =
            (modal_question_cursor + opt_count) % (opt_count + 1);
        return true;
      }
      if (event == Event::ArrowDown || event == Event::Character('j') ||
          event == Event::Tab) {
        modal_question_cursor = (modal_question_cursor + 1) % (opt_count + 1);
        return true;
      }
      if (event == Event::Character(' ')) {
        if (modal_question_cursor == opt_count) {
          modal_question_typing_other = true;
        } else if (pq->multi_select && modal_question_cursor >= 0 &&
                   modal_question_cursor <
                       static_cast<int>(modal_question_checked.size())) {
          modal_question_checked[static_cast<size_t>(modal_question_cursor)] =
              !modal_question_checked[static_cast<size_t>(
                  modal_question_cursor)];
        }
        return true;
      }
      if (event == Event::Return) {
        if (modal_question_cursor == opt_count &&
            modal_question_other.empty()) {
          modal_question_typing_other = true;
        } else {
          submit_question(false);
        }
        return true;
      }
      if (event.is_character() && event.character().size() == 1) {
        const char ch = event.character()[0];
        if (ch >= '1' && ch <= '9') {
          const int idx = ch - '1';
          if (idx < opt_count) {
            modal_question_cursor = idx;
            if (pq->multi_select &&
                idx < static_cast<int>(modal_question_checked.size())) {
              modal_question_checked[static_cast<size_t>(idx)] =
                  !modal_question_checked[static_cast<size_t>(idx)];
            }
            return true;
          }
        }
        if (modal_question_cursor == opt_count &&
            static_cast<unsigned char>(ch) >= 0x20) {
          modal_question_typing_other = true;
          modal_question_other.push_back(ch);
          return true;
        }
      }
      return event != Event::Custom;
    }

    if (modal_sched_open) {
      std::vector<SchedFocus> order = {
          SchedFocus::Calendar, SchedFocus::Hour, SchedFocus::Minute,
          SchedFocus::Repeat,   SchedFocus::Apply};
      if (modal_sched_had_existing) {
        order.push_back(SchedFocus::Clear);
      }
      order.push_back(SchedFocus::Cancel);
      auto step_focus = [&](int delta) {
        modal_sched_digit_buf = -1;
        const auto it = std::find(order.begin(), order.end(), modal_sched_focus);
        const int idx =
            (it == order.end()) ? 0 : static_cast<int>(it - order.begin());
        const int n = static_cast<int>(order.size());
        modal_sched_focus = order[static_cast<size_t>((idx + delta % n + n) % n)];
      };
      auto step_repeat = [&](int delta) {
        if (modal_sched_repeaters.empty()) {
          return;
        }
        const int n = static_cast<int>(modal_sched_repeaters.size());
        modal_sched_rep_idx = (modal_sched_rep_idx + delta % n + n) % n;
      };
      auto hit = [](const Box& b, int x, int y) {
        return b.x_max >= b.x_min && b.y_max >= b.y_min && b.Contain(x, y);
      };
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::WheelUp || m.button == Mouse::WheelDown) {
          const int dir = (m.button == Mouse::WheelUp) ? 1 : -1;
          modal_sched_digit_buf = -1;
          if (hit(modal_sched_hour_box, m.x, m.y)) {
            modal_sched_hour = (modal_sched_hour + dir + 24) % 24;
          } else if (hit(modal_sched_min_box, m.x, m.y)) {
            modal_sched_minute = (modal_sched_minute + dir + 60) % 60;
          } else if (hit(modal_sched_rep_box, m.x, m.y)) {
            step_repeat(-dir);
          } else if (hit(modal_sched_cal_box, m.x, m.y)) {
            sched_shift_months(-dir);
          }
          return true;
        }
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          modal_sched_digit_buf = -1;
          if (hit(modal_sched_tab_sched_box, m.x, m.y)) {
            if (modal_sched_kind != 0) {
              load_sched_modal_field(0);
            }
          } else if (hit(modal_sched_tab_dead_box, m.x, m.y)) {
            if (modal_sched_kind != 1) {
              load_sched_modal_field(1);
            }
          } else if (hit(modal_sched_apply_box, m.x, m.y)) {
            commit_sched_modal(sched_build_timestamp());
          } else if (modal_sched_had_existing &&
                     hit(modal_sched_clear_box, m.x, m.y)) {
            commit_sched_modal(std::nullopt);
          } else if (hit(modal_sched_cancel_box, m.x, m.y) ||
                     (modal_sched_box.x_max >= modal_sched_box.x_min &&
                      !modal_sched_box.Contain(m.x, m.y))) {
            close_sched_modal();
          } else if (hit(modal_sched_prev_month_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Calendar;
            sched_shift_months(-1);
          } else if (hit(modal_sched_next_month_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Calendar;
            sched_shift_months(1);
          } else if (hit(modal_sched_hour_up_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Hour;
            modal_sched_hour = (modal_sched_hour + 1) % 24;
          } else if (hit(modal_sched_hour_down_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Hour;
            modal_sched_hour = (modal_sched_hour + 23) % 24;
          } else if (hit(modal_sched_hour_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Hour;
          } else if (hit(modal_sched_min_up_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Minute;
            modal_sched_minute = (modal_sched_minute + 1) % 60;
          } else if (hit(modal_sched_min_down_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Minute;
            modal_sched_minute = (modal_sched_minute + 59) % 60;
          } else if (hit(modal_sched_min_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Minute;
          } else if (hit(modal_sched_rep_prev_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Repeat;
            step_repeat(-1);
          } else if (hit(modal_sched_rep_next_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Repeat;
            step_repeat(1);
          } else if (hit(modal_sched_rep_box, m.x, m.y)) {
            modal_sched_focus = SchedFocus::Repeat;
            step_repeat(1);
          } else {
            for (int d = 1; d <= 31; ++d) {
              if (hit(modal_sched_day_boxes[static_cast<size_t>(d)], m.x, m.y)) {
                modal_sched_focus = SchedFocus::Calendar;
                modal_sched_day = d;
                break;
              }
            }
          }
        }
        return true;
      }
      if (event == Event::Escape || IsAltSEvent(event)) {
        close_sched_modal();
        return true;
      }
      if (event == Event::Character('s') || event == Event::Character('S')) {
        if (modal_sched_kind != 0) {
          load_sched_modal_field(0);
        }
        return true;
      }
      if (event == Event::Character('d') || event == Event::Character('D')) {
        if (modal_sched_kind != 1) {
          load_sched_modal_field(1);
        }
        return true;
      }
      if (event == Event::Tab) {
        step_focus(1);
        return true;
      }
      if (event == Event::TabReverse) {
        step_focus(-1);
        return true;
      }
      if (event == Event::Return) {
        if (modal_sched_focus == SchedFocus::Clear && modal_sched_had_existing) {
          commit_sched_modal(std::nullopt);
        } else if (modal_sched_focus == SchedFocus::Cancel) {
          close_sched_modal();
        } else {
          commit_sched_modal(sched_build_timestamp());
        }
        return true;
      }
      if (event.is_character() && event.character().size() == 1) {
        const char ch = event.character()[0];
        if (ch >= '0' && ch <= '9' &&
            (modal_sched_focus == SchedFocus::Hour ||
             modal_sched_focus == SchedFocus::Minute)) {
          const int d = ch - '0';
          if (modal_sched_focus == SchedFocus::Hour) {
            if (modal_sched_digit_buf < 0) {
              modal_sched_hour = d;
              if (d >= 3) {
                modal_sched_digit_buf = -1;
                modal_sched_focus = SchedFocus::Minute;
              } else {
                modal_sched_digit_buf = d;
              }
            } else {
              const int v = modal_sched_digit_buf * 10 + d;
              if (v <= 23) {
                modal_sched_hour = v;
                modal_sched_digit_buf = -1;
                modal_sched_focus = SchedFocus::Minute;
              } else {
                modal_sched_hour = d;
                modal_sched_digit_buf = (d <= 2) ? d : -1;
              }
            }
          } else {
            if (modal_sched_digit_buf < 0) {
              modal_sched_minute = d;
              modal_sched_digit_buf = (d <= 5) ? d : -1;
            } else {
              modal_sched_minute = modal_sched_digit_buf * 10 + d;
              modal_sched_digit_buf = -1;
            }
          }
          return true;
        }
        if (ch == '[') {
          modal_sched_digit_buf = -1;
          sched_shift_months(-1);
          return true;
        }
        if (ch == ']') {
          modal_sched_digit_buf = -1;
          sched_shift_months(1);
          return true;
        }
        if (ch == 't' || ch == 'T') {
          modal_sched_digit_buf = -1;
          const auto t = org::MakeLocalTimestamp(
              std::chrono::system_clock::now(), true, true);
          modal_sched_year = t.year;
          modal_sched_month = t.month;
          modal_sched_day = t.day;
          return true;
        }
        if (ch == 'q') {
          close_sched_modal();
          return true;
        }
      }
      modal_sched_digit_buf = -1;
      switch (modal_sched_focus) {
        case SchedFocus::Calendar:
          if (event == Event::ArrowLeft) sched_shift_days(-1);
          else if (event == Event::ArrowRight) sched_shift_days(1);
          else if (event == Event::ArrowUp) sched_shift_days(-7);
          else if (event == Event::ArrowDown) sched_shift_days(7);
          else if (event == Event::PageUp) sched_shift_months(-1);
          else if (event == Event::PageDown) sched_shift_months(1);
          break;
        case SchedFocus::Hour:
          if (event == Event::ArrowUp) modal_sched_hour = (modal_sched_hour + 1) % 24;
          else if (event == Event::ArrowDown) modal_sched_hour = (modal_sched_hour + 23) % 24;
          else if (event == Event::ArrowRight) modal_sched_focus = SchedFocus::Minute;
          else if (event == Event::ArrowLeft) modal_sched_focus = SchedFocus::Calendar;
          break;
        case SchedFocus::Minute:
          if (event == Event::ArrowUp) modal_sched_minute = (modal_sched_minute + 1) % 60;
          else if (event == Event::ArrowDown) modal_sched_minute = (modal_sched_minute + 59) % 60;
          else if (event == Event::PageUp) modal_sched_minute = (modal_sched_minute + 5) % 60;
          else if (event == Event::PageDown) modal_sched_minute = (modal_sched_minute + 55) % 60;
          else if (event == Event::ArrowLeft) modal_sched_focus = SchedFocus::Hour;
          else if (event == Event::ArrowRight) modal_sched_focus = SchedFocus::Repeat;
          break;
        case SchedFocus::Repeat:
          if (event == Event::ArrowLeft || event == Event::ArrowUp) step_repeat(-1);
          else if (event == Event::ArrowRight || event == Event::ArrowDown ||
                   event == Event::Character(' ')) step_repeat(1);
          break;
        case SchedFocus::Apply:
        case SchedFocus::Clear:
        case SchedFocus::Cancel:
          if (event == Event::ArrowLeft || event == Event::ArrowUp) step_focus(-1);
          else if (event == Event::ArrowRight || event == Event::ArrowDown) step_focus(1);
          break;
      }
      return true;
    }

    if (event == Event::F1) {
      if (show_agenda) {
        close_agenda_modal();
      }
      if (modal_lang_open) {
        close_lang_modal();
      }
      if (modal_revert_open) {
        modal_revert_open = false;
        modal_revert_conflict_path.clear();
        modal_revert_pending_ids.clear();
      }
      if (modal_profile_open) {
        close_profile_modal();
      }
      if (modal_sessions_open) {
        close_sessions_modal();
      }
      if (show_help) {
        close_help_modal();
      } else {
        open_help_modal();
      }
      return true;
    }

    if (modal_sessions_open) {
      auto activate_choice = [&]() {
        if (modal_sessions_tab == 0) {
          const auto items = filtered_sessions();
          if (modal_sessions_choice >= 0 &&
              modal_sessions_choice < static_cast<int>(items.size())) {
            const auto target_path =
                items[static_cast<size_t>(modal_sessions_choice)]->path;
            close_sessions_modal();
            switch_session_file(target_path, {});
          }
          return;
        }
        if (modal_sessions_tab == 1) {
          if (modal_sessions_choice >= 0 &&
              modal_sessions_choice <
                  static_cast<int>(modal_sessions_templates.size())) {
            const auto tpl = modal_sessions_templates[static_cast<size_t>(
                modal_sessions_choice)];
            const auto gcfg = global_config_cache.Get();
            std::filesystem::path dest = ResolveSessionsDir(gcfg);
            if (dest.empty()) {
              dest = session_dir().empty() ? effective_cwd() : session_dir();
            }
            const std::string def_prof(gcfg.GetDefault("PROFILE").value_or(""));
            std::filesystem::path created_path;
            std::string err;
            if (CreateSessionFromTemplate(tpl, dest, modal_sessions_query,
                                          effective_cwd().string(), def_prof,
                                          created_path, &err)) {
              close_sessions_modal();
              switch_session_file(created_path, {});
            } else {
              close_sessions_modal();
              transient_note = TruncateDisplayCols(err, 80);
            }
          }
          return;
        }
        if (modal_sessions_choice >= 0 &&
            modal_sessions_choice <
                static_cast<int>(modal_sessions_hits.size())) {
          const auto hit =
              modal_sessions_hits[static_cast<size_t>(modal_sessions_choice)];
          close_sessions_modal();
          switch_session_file(hit.file_path, hit.node_id);
        }
      };

      const int cur_count =
          (modal_sessions_tab == 0)
              ? static_cast<int>(filtered_sessions().size())
              : ((modal_sessions_tab == 1)
                     ? static_cast<int>(modal_sessions_templates.size())
                     : static_cast<int>(modal_sessions_hits.size()));

      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          if (modal_sessions_tab0_box.Contain(m.x, m.y)) {
            modal_sessions_tab = 0;
            modal_sessions_choice = 0;
            return true;
          }
          if (modal_sessions_tab1_box.Contain(m.x, m.y)) {
            modal_sessions_tab = 1;
            modal_sessions_choice = 0;
            return true;
          }
          if (modal_sessions_tab2_box.Contain(m.x, m.y)) {
            modal_sessions_tab = 2;
            modal_sessions_choice = 0;
            refresh_sessions_search();
            return true;
          }
          if (modal_sessions_box.x_max >= modal_sessions_box.x_min &&
              !modal_sessions_box.Contain(m.x, m.y)) {
            close_sessions_modal();
            return true;
          }
          const int start = std::max(0, modal_sessions_choice - 11);
          for (int i = 0;
               i < static_cast<int>(modal_sessions_row_boxes.size()); ++i) {
            if (modal_sessions_row_boxes[static_cast<size_t>(i)].Contain(m.x,
                                                                         m.y)) {
              modal_sessions_choice = start + i;
              activate_choice();
              return true;
            }
          }
        }
        return true;
      }
      if (event == Event::Escape || IsAltHEvent(event)) {
        close_sessions_modal();
        return true;
      }
      if (event == Event::Tab || event == Event::ArrowRight) {
        modal_sessions_tab = (modal_sessions_tab + 1) % 3;
        modal_sessions_choice = 0;
        if (modal_sessions_tab == 2) {
          refresh_sessions_search();
        }
        return true;
      }
      if (event == Event::TabReverse || event == Event::ArrowLeft) {
        modal_sessions_tab = (modal_sessions_tab + 2) % 3;
        modal_sessions_choice = 0;
        if (modal_sessions_tab == 2) {
          refresh_sessions_search();
        }
        return true;
      }
      if (event == Event::ArrowUp) {
        if (cur_count > 0) {
          modal_sessions_choice =
              (modal_sessions_choice + cur_count - 1) % cur_count;
        }
        return true;
      }
      if (event == Event::ArrowDown) {
        if (cur_count > 0) {
          modal_sessions_choice = (modal_sessions_choice + 1) % cur_count;
        }
        return true;
      }
      if (event == Event::Return) {
        activate_choice();
        return true;
      }
      if (event == Event::Backspace) {
        while (!modal_sessions_query.empty()) {
          const unsigned char b =
              static_cast<unsigned char>(modal_sessions_query.back());
          modal_sessions_query.pop_back();
          if ((b & 0xC0) != 0x80) break;
        }
        modal_sessions_choice = 0;
        if (modal_sessions_tab == 2) {
          refresh_sessions_search();
        }
        return true;
      }
      if (event.is_character()) {
        modal_sessions_query += event.character();
        modal_sessions_choice = 0;
        if (modal_sessions_tab == 2) {
          refresh_sessions_search();
        }
        return true;
      }
      return event != Event::Custom;
    }

    if (modal_revert_open) {
      auto finish_revert_modal = [&](bool force_overwrite) {
        const auto ids = std::move(modal_revert_pending_ids);
        modal_revert_open = false;
        modal_revert_conflict_path.clear();
        modal_revert_pending_ids.clear();
        modal_revert_box = Box{};
        modal_revert_ok_box = Box{};
        modal_revert_cancel_box = Box{};
        if (!force_overwrite) {
          transient_note = tr(TextKey::NoteCancelled);
          return;
        }
        const std::filesystem::path ws =
            effective_cwd().empty() ? session_dir() : effective_cwd();
        size_t ok_count = 0;
        std::string last_err;
        for (const auto& cid : ids) {
          const auto res = util::RevertFileCheckpoint(options.file_path, ws,
                                                      cid, /*force=*/true);
          if (res.status == util::RevertResult::Status::Ok) {
            ++ok_count;
          } else {
            last_err = res.message;
          }
        }
        if (ok_count > 0) {
          transient_note =
              tr(TextKey::NoteRevertedPrefix) + std::to_string(ok_count);
        } else if (!last_err.empty()) {
          transient_note = TruncateDisplayCols(last_err, 80);
        }
      };
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          if (modal_revert_ok_box.Contain(m.x, m.y)) {
            finish_revert_modal(true);
          } else if (modal_revert_cancel_box.Contain(m.x, m.y) ||
                     (modal_revert_box.x_max >= modal_revert_box.x_min &&
                      !modal_revert_box.Contain(m.x, m.y))) {
            finish_revert_modal(false);
          }
        }
        return true;
      }
      if (event == Event::ArrowLeft || event == Event::ArrowRight ||
          event == Event::Tab || event == Event::TabReverse) {
        modal_revert_choice = 1 - modal_revert_choice;
        return true;
      }
      if (event == Event::Return) {
        finish_revert_modal(modal_revert_choice == 0);
        return true;
      }
      if (event == Event::Character('y') || event == Event::Character('Y') ||
          event == Event::Character("д") || event == Event::Character("Д")) {
        finish_revert_modal(true);
        return true;
      }
      if (event == Event::Escape || event == Event::Character('n') ||
          event == Event::Character('N') || event == Event::Character("н") ||
          event == Event::Character("Н")) {
        finish_revert_modal(false);
        return true;
      }
      return event != Event::Custom;
    }

    if (modal_profile_open) {
      const bool can_branch = !modal_profile_target_id.empty();
      const std::string cur_prof = active_profile_for_scope(modal_profile_scope);
      const bool has_clear = !cur_prof.empty();
      const int n_prof = static_cast<int>(modal_profile_cfg.profiles.size());
      const int total = n_prof + (has_clear ? 1 : 0);
      auto select_row = [&](int idx) {
        if (idx >= 0 && idx < n_prof) {
          apply_profile_selection(
              modal_profile_cfg.profiles[static_cast<size_t>(idx)].name);
        } else if (has_clear && idx == n_prof) {
          apply_profile_selection({});
        }
      };
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.motion == Mouse::Moved) {
          for (size_t i = 0; i < modal_profile_row_boxes.size(); ++i) {
            if (modal_profile_row_boxes[i].Contain(m.x, m.y)) {
              modal_profile_choice = static_cast<int>(i);
              break;
            }
          }
          return true;
        }
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          if (modal_profile_scope_session_box.Contain(m.x, m.y)) {
            modal_profile_scope = 0;
            modal_profile_choice = 0;
          } else if (can_branch &&
                     modal_profile_scope_branch_box.Contain(m.x, m.y)) {
            modal_profile_scope = 1;
            modal_profile_choice = 0;
          } else {
            bool hit = false;
            for (size_t i = 0; i < modal_profile_row_boxes.size(); ++i) {
              if (modal_profile_row_boxes[i].Contain(m.x, m.y)) {
                select_row(static_cast<int>(i));
                hit = true;
                break;
              }
            }
            if (!hit && modal_profile_box.x_max >= modal_profile_box.x_min &&
                !modal_profile_box.Contain(m.x, m.y)) {
              close_profile_modal();
            }
          }
          return true;
        }
        return true;
      }
      if (event == Event::Escape || event == Event::Character('q') ||
          IsAltGEvent(event)) {
        close_profile_modal();
        return true;
      }
      if (can_branch &&
          (event == Event::Tab || event == Event::TabReverse ||
           event == Event::ArrowLeft || event == Event::ArrowRight)) {
        modal_profile_scope = 1 - modal_profile_scope;
        const std::string next_cur =
            active_profile_for_scope(modal_profile_scope);
        modal_profile_choice = 0;
        for (int i = 0; i < n_prof; ++i) {
          if (org::EqualsIgnoreCaseAscii(
                  modal_profile_cfg.profiles[static_cast<size_t>(i)].name,
                  next_cur)) {
            modal_profile_choice = i;
            break;
          }
        }
        return true;
      }
      if (total > 0 &&
          (event == Event::ArrowUp || event == Event::Character('k'))) {
        modal_profile_choice = (modal_profile_choice + total - 1) % total;
        return true;
      }
      if (total > 0 &&
          (event == Event::ArrowDown || event == Event::Character('j'))) {
        modal_profile_choice = (modal_profile_choice + 1) % total;
        return true;
      }
      if (event == Event::Return && total > 0) {
        select_row(std::clamp(modal_profile_choice, 0, total - 1));
        return true;
      }
      return event != Event::Custom;
    }

    if (modal_lang_open) {
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.motion == Mouse::Moved) {
          if (modal_lang_en_box.Contain(m.x, m.y)) {
            modal_lang_choice = 0;
          } else if (modal_lang_ru_box.Contain(m.x, m.y)) {
            modal_lang_choice = 1;
          }
          return true;
        }
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
          if (modal_lang_en_box.Contain(m.x, m.y)) {
            apply_lang(Lang::En);
          } else if (modal_lang_ru_box.Contain(m.x, m.y)) {
            apply_lang(Lang::Ru);
          } else if (modal_lang_box.x_max >= modal_lang_box.x_min &&
                     !modal_lang_box.Contain(m.x, m.y)) {
            close_lang_modal();
          }
          return true;
        }
        return true;
      }
      if (event == Event::Escape || event == Event::Character('q') ||
          IsAltTEvent(event)) {
        close_lang_modal();
        return true;
      }
      if (event == Event::ArrowUp || event == Event::ArrowDown ||
          event == Event::ArrowLeft || event == Event::ArrowRight ||
          event == Event::Tab || event == Event::TabReverse ||
          event == Event::Character('j') || event == Event::Character('k')) {
        modal_lang_choice = 1 - modal_lang_choice;
        return true;
      }
      if (event == Event::Return) {
        apply_lang(modal_lang_choice == 1 ? Lang::Ru : Lang::En);
        return true;
      }
      return event != Event::Custom;
    }

    if (show_agenda) {
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
            modal_agenda_box.x_max >= modal_agenda_box.x_min &&
            !modal_agenda_box.Contain(m.x, m.y)) {
          close_agenda_modal();
          return true;
        }
        agenda_component->OnEvent(event);
        return true;
      }
      if (event == Event::Escape || event == Event::Character('q') ||
          IsAltOEvent(event)) {
        close_agenda_modal();
        return true;
      }
      const int aw = help_content_width();
      const int ah = help_pane_rows();
      const int apage = std::max(1, ah - 2);
      if (event == Event::PageUp) {
        agenda_view.PageMove(-apage, aw, ah);
        return true;
      }
      if (event == Event::PageDown) {
        agenda_view.PageMove(apage, aw, ah);
        return true;
      }
      if (event == Event::Home) {
        agenda_view.JumpTop();
        return true;
      }
      if (event == Event::End) {
        agenda_view.JumpBottom(aw, ah);
        return true;
      }
      agenda_component->OnEvent(event);
      return true;
    }

    if (show_help) {
      if (event.is_mouse()) {
        const auto& m = event.mouse();
        if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
            modal_help_box.x_max >= modal_help_box.x_min &&
            !modal_help_box.Contain(m.x, m.y)) {
          close_help_modal();
          return true;
        }
        help_component->OnEvent(event);
        return true;
      }
      if (event == Event::Escape || event == Event::Character('?') ||
          event == Event::Character('q')) {
        close_help_modal();
        return true;
      }
      const int hw = help_content_width();
      const int hh = help_pane_rows();
      const int hpage = std::max(1, hh - 2);
      if (event == Event::PageUp) {
        help_view.PageMove(-hpage, hw, hh);
        return true;
      }
      if (event == Event::PageDown) {
        help_view.PageMove(hpage, hw, hh);
        return true;
      }
      if (event == Event::Home) {
        help_view.JumpTop();
        return true;
      }
      if (event == Event::End) {
        help_view.JumpBottom(hw, hh);
        return true;
      }
      if (event == Event::CtrlO) {
        pop_help_jump();
        return true;
      }
      if (event == Event::ArrowLeft) {
        if (help_view.CycleLinkAtCursor(-1, hw, hh)) {
          return true;
        }
        const int cur_line = help_view.CursorSourceLine();
        if (!help_view.IsLineFolded(cur_line) &&
            help_view.ToggleFoldAtLine(cur_line)) {
          return true;
        }
        const auto& hsnap = help_view.Snapshot();
        if (cur_line >= 0 && cur_line < hsnap.LineCount()) {
          const uint32_t cur_byte =
              hsnap.line_starts[static_cast<size_t>(cur_line)];
          if (const org::OrgNode* hn = find_help_node_at(cur_byte)) {
            const int head_line =
                help_view.LineForByte(static_cast<uint32_t>(hn->own_start_byte));
            if (cur_line > head_line) {
              help_view.RevealAndJumpToByte(
                  static_cast<uint32_t>(hn->own_start_byte), hw, hh);
            } else if (!hn->parent_id.empty()) {
              if (const org::OrgNode* hp = help_doc.Find(hn->parent_id)) {
                help_view.RevealAndJumpToByte(
                    static_cast<uint32_t>(hp->own_start_byte), hw, hh);
              }
            }
          }
        }
        return true;
      }
      if (event == Event::ArrowRight) {
        if (help_view.CycleLinkAtCursor(1, hw, hh)) {
          return true;
        }
        const int cur_line = help_view.CursorSourceLine();
        if (help_view.IsLineFolded(cur_line) &&
            help_view.ToggleFoldAtLine(cur_line)) {
          return true;
        }
        const auto& hsnap = help_view.Snapshot();
        if (cur_line >= 0 && cur_line < hsnap.LineCount()) {
          const uint32_t cur_byte =
              hsnap.line_starts[static_cast<size_t>(cur_line)];
          if (const org::OrgNode* hn = find_help_node_at(cur_byte);
              hn && !hn->children.empty()) {
            if (const org::OrgNode* hc = help_doc.Find(hn->children.front())) {
              help_view.RevealAndJumpToByte(
                  static_cast<uint32_t>(hc->own_start_byte), hw, hh);
            }
          }
        }
        return true;
      }
      help_component->OnEvent(event);
      return event != Event::Custom;
    }

    if (prompt_open) {
      if (event == Event::Escape) {
        if (prompt_mode == PromptMode::Filter) {
          const bool was_active = filter_was_active;
          const std::string prev_q = filter_prev_query;
          close_prompt();
          if (was_active) {
            filter_active = true;
            filter_query = prev_q;
            apply_sparse_filter(filter_query, /*jump_first=*/false);
          } else {
            exit_sparse_filter(/*restore_folds=*/true);
          }
          return true;
        }
        if (prompt_mode == PromptMode::Search) {
          search_query.clear();
          search_hits.clear();
          search_idx = -1;
        }
        close_prompt();
        return true;
      }
      if (prompt_mode == PromptMode::Filter) {
        if (event == Event::Return) {
          const std::string q = prompt_buf;
          close_prompt();
          if (org::ParseSparseQuery(q).Empty()) {
            exit_sparse_filter(/*restore_folds=*/true);
          } else {
            filter_active = true;
            filter_query = q;
            apply_sparse_filter(filter_query, /*jump_first=*/filter_idx < 0);
          }
          return true;
        }
        return prompt_input->OnEvent(event);
      }
      if (prompt_mode == PromptMode::Search) {
        if ((event == Event::Return || IsAltReturn(event)) &&
            !search_hits.empty()) {
          const int n = static_cast<int>(search_hits.size());
          const int delta = IsAltReturn(event) ? -1 : 1;
          search_idx = ((search_idx + delta) % n + n) % n;
          org_view.RevealAndJumpToByte(
              search_hits[static_cast<size_t>(search_idx)], content_width(),
              pane_rows());
          return true;
        }
        return prompt_input->OnEvent(event);
      }
      if (event == Event::Return) {
        const std::string value = prompt_buf;
        const PromptMode mode = prompt_mode;
        const std::string target = prompt_target_id;
        const auto merge_ids = prompt_merge_ids;
        close_prompt();
        if (!HasNonWhitespace(value)) {
          return true;
        }
        const auto folded = snapshot_folded_node_ids();
        org::DocSnapshot before = capture_doc_snapshot();
        if (mode == PromptMode::Child) {
          const std::string id =
              org::AddChildNode(doc, target, org::NodeKind::User, value);
          if (!id.empty()) {
            doc_history.PushUndo(std::move(before));
            dirty = true;
            if (thread_mode) thread_root_target = id;
            load_document_into_view(false, folded);
            jump_to_node(id);
          }
        } else if (mode == PromptMode::Branch) {
          const std::string id =
              org::AddSiblingNode(doc, target, org::NodeKind::User, value);
          if (!id.empty()) {
            doc_history.PushUndo(std::move(before));
            dirty = true;
            auto next_folded = folded;
            if (thread_mode) thread_root_target = id;
            if (!narrow_root_id.empty() && target == narrow_root_id) {
              next_folded = merge_folded_for_widen();
              narrow_root_id.clear();
            }
            load_document_into_view(false, next_folded);
            jump_to_node(id);
          }
        } else if (mode == PromptMode::Merge) {
          const std::string id = org::AddMergeNode(doc, merge_ids, value);
          if (!id.empty()) {
            doc_history.PushUndo(std::move(before));
            dirty = true;
            marked_ids.clear();
            auto next_folded = folded;
            thread_mode = false;
            if (!narrow_root_id.empty()) {
              next_folded = merge_folded_for_widen();
              narrow_root_id.clear();
            }
            load_document_into_view(false, next_folded);
            jump_to_node(id);
          }
        } else if (mode == PromptMode::Rename) {
          if (org::RenameNode(doc, target, value)) {
            doc_history.PushUndo(std::move(before));
            dirty = true;
            load_document_into_view(false, folded);
            jump_to_node(target);
          }
        } else if (mode == PromptMode::Attach) {
          const auto attached =
              org::AttachFileToArtifacts(options.file_path, value);
          if (!attached.error.empty()) {
            transient_note = attached.error;
          } else {
            const std::string link_line = "[[" + attached.relative_link + "]]";
            const std::string nid = org::AppendNodeLine(doc, target, link_line);
            if (!nid.empty()) {
              doc_history.PushUndo(std::move(before));
              dirty = true;
              if (thread_mode) thread_root_target = nid;
              load_document_into_view(false, folded);
              if (const auto* seg = find_segment(nid)) {
                const uint32_t end_byte = static_cast<uint32_t>(
                    seg->view_start + (seg->length > 0 ? seg->length - 1 : 0));
                org_view.RevealAndJumpToByte(end_byte, content_width(),
                                             pane_rows());
              }
            }
          }
        } else if (mode == PromptMode::Property) {
          const size_t eq = value.find('=');
          if (eq == std::string::npos) {
            transient_note = tr(TextKey::NotePropertyHint);
          } else {
            auto trim = [](std::string_view sv) {
              while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
                sv.remove_prefix(1);
              }
              while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
                sv.remove_suffix(1);
              }
              return std::string(sv);
            };
            const std::string key = trim(std::string_view(value).substr(0, eq));
            const std::string val = trim(std::string_view(value).substr(eq + 1));
            if (key.empty() || org::EqualsIgnoreCaseAscii(key, "ID")) {
              transient_note = tr(TextKey::NoteInvalidPropertyKey);
            } else {
              const bool changed =
                  val.empty()
                      ? org::RemoveNodeProperty(doc, target, key)
                      : org::UpsertNodeProperties(doc, target, {{key, val}});
              if (changed) {
                doc_history.PushUndo(std::move(before));
                dirty = true;
                load_document_into_view(false, folded);
                jump_to_node(target);
              }
            }
          }
        }
        return true;
      }
      return prompt_input->OnEvent(event);
    }

    if (event.is_mouse()) {
      const auto& m = event.mouse();
      if (dragging_edit_selection) {
        if (m.motion == Mouse::Released || !org_view.IsEditing()) {
          dragging_edit_selection = false;
          edit_drag_capture.reset();
        } else {
          const int cw = content_width();
          org_view.MoveCaretToVisualPos(org_view.ScrollY() + m.y, m.x - 1, cw,
                                        /*extend_selection=*/true,
                                        /*clamp_to_edit=*/true);
          edit_mode_col = org_view.CaretVisualColumn();
        }
        return true;
      }
      if (dragging_scrollbar) {
        if (m.motion == Mouse::Released) {
          dragging_scrollbar = false;
          scroll_capture.reset();
        } else {
          scroll_from_mouse_y(m.y);
        }
        return true;
      }
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed &&
          scrollbar_box.Contain(m.x, m.y)) {
        dragging_scrollbar = true;
        scroll_capture = screen.CaptureMouse();
        scroll_from_mouse_y(m.y);
        return true;
      }
      if (m.button == Mouse::WheelUp) {
        org_view.ScrollBy(-3, content_width(), pane_rows());
        return true;
      }
      if (m.button == Mouse::WheelDown) {
        org_view.ScrollBy(3, content_width(), pane_rows());
        return true;
      }
      if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
        transient_note.clear();
        if (edit_mode) {
          if (org_view.IsEditing()) {
            if (org_component->OnEvent(event)) {
              edit_mode_col = org_view.CaretVisualColumn();
              dragging_edit_selection = true;
              edit_drag_capture = screen.CaptureMouse();
              return true;
            }
            commit_inline_edit();
          }
          const bool handled = org_component->OnEvent(event);
          if (!editor_terminal && !modal_media) {
            const int cw = content_width();
            const auto& rows = org_view.Rows(cw);
            const int vrow = org_view.CursorVisualRow();
            const int indent =
                (vrow >= 0 && vrow < static_cast<int>(rows.size()))
                    ? rows[static_cast<size_t>(vrow)].indent_cols
                    : 0;
            const int local_col = std::max(0, m.x - 1 - indent);
            edit_mode_col = local_col;
            sync_inline_edit_to_cursor(local_col);
            if (org_view.IsEditing()) {
              dragging_edit_selection = true;
              edit_drag_capture = screen.CaptureMouse();
            }
          }
          return handled;
        }
      }
      return org_component->OnEvent(event);
    }

    if (edit_mode) {
      const int cw = content_width();
      const int vp = pane_rows();
      if (event == Event::Escape) {
        if (org_view.HasCompletionPopup()) {
          org_view.DismissCompletion();
          return true;
        }
        if (org_view.HasSelection()) {
          org_view.ClearSelection();
          return true;
        }
        dragging_edit_selection = false;
        edit_drag_capture.reset();
        edit_mode = false;
        commit_inline_edit();
        return true;
      }
      if (IsSendPromptEvent(event)) {
        const std::string nid =
            org_view.IsEditing() ? inline_edit_node_id : active_node_id();
        util::Log().debug("send key in edit_mode nid='{}' preamble={}", nid,
                          inline_edit_preamble);
        dragging_edit_selection = false;
        edit_drag_capture.reset();
        edit_mode = false;
        commit_inline_edit();
        if (!nid.empty() && doc.Find(nid)) {
          launch_llm_from(nid, {});
        }
        return true;
      }
      if (event == Event::CtrlS) {
        dragging_edit_selection = false;
        edit_drag_capture.reset();
        edit_mode = false;
        commit_inline_edit();
        save_document(/*force=*/false);
        return true;
      }
      if (event == Event::CtrlC || (event == Event::AltC && org_view.IsEditing())) {
        const std::string copied =
            org_view.IsEditing()
                ? org_view.CopySelectionOrLine()
                : std::string(org_view.Snapshot().LineText(
                      org_view.CursorSourceLine()));
        if (!copied.empty()) {
          internal_clipboard = copied;
          WriteClipboardText(copied);
        }
        return true;
      }
      if (event == Event::CtrlX && org_view.IsEditing()) {
        const std::string cut = org_view.CutSelectionOrLine(cw, vp);
        if (!cut.empty()) {
          internal_clipboard = cut;
          WriteClipboardText(cut);
        }
        edit_mode_col = org_view.CaretVisualColumn();
        return true;
      }
      if (event == Event::CtrlV && org_view.IsEditing()) {
        const std::string clip = ReadClipboardText(internal_clipboard);
        if (!clip.empty()) {
          org_view.InsertTextAtCaret(clip, cw, vp);
          edit_mode_col = org_view.CaretVisualColumn();
        }
        return true;
      }
      if (event == Event::AltE) {
        const bool was_pre =
            org_view.IsEditing() ? inline_edit_preamble : cursor_in_preamble();
        const std::string nid =
            org_view.IsEditing() ? inline_edit_node_id : active_node_id();
        commit_inline_edit();
        open_node_external_editor(nid, was_pre);
        return true;
      }
      if (org_view.IsEditing()) {
        if (org_view.HandleEditEvent(event, cw, vp) &&
            event != Event::ArrowUp && event != Event::ArrowDown &&
            event != Event::PageUp && event != Event::PageDown) {
          edit_mode_col = org_view.CaretVisualColumn();
        }
        return event != Event::Custom;
      }

      // Suspended in edit_mode over a read-only section, header, or gap:
      // keep navigation & interactivity without showing an editing caret, and
      // resume editing automatically once the cursor re-enters an editable body.
      const int page = std::max(1, vp - 2);
      if (event == Event::ArrowUp) {
        org_view.MoveCursor(-1, cw, vp);
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (event == Event::ArrowDown) {
        org_view.MoveCursor(1, cw, vp);
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (event == Event::ArrowUpCtrl) {
        org_view.MoveToAdjacentBlankLine(-1, cw, vp);
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (event == Event::ArrowDownCtrl) {
        org_view.MoveToAdjacentBlankLine(1, cw, vp);
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (event == Event::PageUp) {
        org_view.PageMove(-page, cw, vp);
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (event == Event::PageDown) {
        org_view.PageMove(page, cw, vp);
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (event == Event::Home) {
        org_view.JumpTop();
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (event == Event::End) {
        org_view.JumpBottom(cw, vp);
        sync_inline_edit_to_cursor(edit_mode_col);
        return true;
      }
      if (IsCtrlZEvent(event)) {
        undo_document();
        return true;
      }
      if (IsCtrlUEvent(event)) {
        redo_document();
        return true;
      }
      if (event == Event::Character('i') || event == Event::Character('e')) {
        begin_inline_edit();
        return true;
      }
      if (event == Event::Character(' ')) {
        const int line = org_view.CursorSourceLine();
        if (org_view.CheckboxAtLine(line).has_value()) {
          org_view.ToggleCheckboxAtCursor(org_callbacks);
        } else if (org_view.IsAnimatedMediaAtLine(line, cw)) {
          org_view.TogglePlayMediaAtCursor();
        }
        return true;
      }
      if (event == Event::ArrowLeft) {
        if (!org_view.CycleLinkAtCursor(-1, cw, vp)) {
          const int cur_line = org_view.CursorSourceLine();
          if (org_view.IsLineBodyFolded(cur_line)) {
            org_view.SetLineFolded(cur_line, true);
          } else if (org_view.IsLineFolded(cur_line) ||
                     !org_view.ToggleFoldAtLine(cur_line)) {
            const std::string cur = active_node_id();
            if (const auto* n = doc.Find(cur)) {
              const auto* seg = find_segment(cur);
              const int head_line =
                  seg ? org_view.LineForByte(static_cast<uint32_t>(seg->view_start))
                      : cur_line;
              if (cur_line > head_line) {
                jump_to_node(cur);
              } else if (!n->parent_id.empty()) {
                jump_to_node(n->parent_id);
              }
            }
          }
        }
        return true;
      }
      if (event == Event::ArrowRight) {
        if (!org_view.CycleLinkAtCursor(1, cw, vp)) {
          const int cur_line = org_view.CursorSourceLine();
          if ((!org_view.IsLineFolded(cur_line) &&
               !org_view.IsLineBodyFolded(cur_line)) ||
              !org_view.ToggleFoldAtLine(cur_line)) {
            const std::string cur = active_node_id();
            if (const auto* n = doc.Find(cur); n && !n->children.empty()) {
              jump_to_node(n->children.front());
            }
          }
        }
        return true;
      }
      if ((event == Event::AltC || event == Event::Character('y')) &&
          try_copy_selected_url()) {
        return true;
      }
      if (event == Event::Tab || event == Event::Return ||
          event == Event::AltC || event == Event::Character('y') ||
          event == Event::Character('m') || event == Event::Character('[') ||
          event == Event::Character(']')) {
        org_component->OnEvent(event);
        return true;
      }
      return event != Event::Custom;
    }

    if (event == Event::Character('?')) {
      open_help_modal();
      return true;
    }
    if (event == Event::CtrlF) {
      open_prompt(PromptMode::Search);
      return true;
    }
    if (event == Event::AltF) {
      if (thread_mode) {
        transient_note = tr(TextKey::NoteExitThreadView);
        return true;
      }
      filter_was_active = filter_active;
      filter_prev_query = filter_query;
      if (!filter_active) {
        saved_folded_before_filter = snapshot_folded_node_ids();
        saved_body_folded_before_filter = snapshot_body_folded_node_ids();
      }
      open_prompt(PromptMode::Filter, filter_query);
      return true;
    }
    if (filter_active) {
      if (event == Event::Escape) {
        exit_sparse_filter(/*restore_folds=*/true);
        return true;
      }
      if ((event == Event::Character('n') || event == Event::Character('N')) &&
          !filter_match_ids.empty()) {
        const int count = static_cast<int>(filter_match_ids.size());
        const int delta = (event == Event::Character('N')) ? -1 : 1;
        filter_idx = ((filter_idx + delta) % count + count) % count;
        jump_to_node_top(filter_match_ids[static_cast<size_t>(filter_idx)]);
        return true;
      }
    }
    if (IsSendPromptEvent(event)) {
      util::Log().debug("send key in view_mode nid='{}' preamble={}",
                        active_node_id(), cursor_in_preamble());
      launch_llm_from(active_node_id(), {});
      return true;
    }
    if (event == Event::CtrlG) {
      if (cancel_llm_at_cursor()) {
        return true;
      }
      return false;
    }
    if (event == Event::AltL) {
      const std::string cur = active_node_id();
      const auto* n = doc.Find(cur);
      if (!n || org::IsNodeReadOnly(doc, n->id)) {
        transient_note = tr(TextKey::NoteReadOnly);
        return true;
      }
      prompt_target_id = cur;
      open_prompt(PromptMode::Property);
      return true;
    }
    if (IsAltSEvent(event)) {
      if (cursor_in_preamble()) {
        return true;
      }
      const std::string cur = active_node_id();
      const auto* n = doc.Find(cur);
      if (!n || org::IsNodeReadOnly(doc, n->id)) {
        transient_note = tr(TextKey::NoteReadOnly);
        return true;
      }
      open_sched_modal(n->id);
      return true;
    }
    if (IsAltOEvent(event)) {
      open_agenda_modal();
      return true;
    }
    if (IsAltTEvent(event)) {
      open_lang_modal();
      return true;
    }
    if (IsAltGEvent(event)) {
      open_profile_modal();
      return true;
    }
    if (IsAltHEvent(event)) {
      open_sessions_modal();
      return true;
    }
    if (IsAltUEvent(event)) {
      plan_mode = !plan_mode;
      transient_note =
          tr(plan_mode ? TextKey::NotePlanModeOn : TextKey::NotePlanModeOff);
      return true;
    }
    if (IsAltREvent(event)) {
      if (cursor_in_preamble() || options.file_path.empty()) {
        transient_note = tr(TextKey::NoteNoCheckpoint);
        return true;
      }
      const std::string cur = active_node_id();
      std::vector<std::string> cp_ids;
      std::unordered_set<std::string> vis;
      std::function<void(const std::string&)> collect_cps =
          [&](const std::string& nid) {
            if (!vis.insert(nid).second) return;
            const auto* n = doc.Find(nid);
            if (!n) return;
            if (const auto cp = org::GetProperty(*n, "CHECKPOINT");
                cp && !cp->empty()) {
              cp_ids.emplace_back(*cp);
            }
            for (const auto& cid : n->children) {
              if (const auto* ch = doc.Find(cid);
                  ch && ch->kind == org::NodeKind::Tool) {
                collect_cps(cid);
              }
            }
          };
      collect_cps(cur);
      if (cp_ids.empty()) {
        transient_note = tr(TextKey::NoteNoCheckpoint);
        return true;
      }
      std::reverse(cp_ids.begin(), cp_ids.end());
      const std::filesystem::path ws =
          effective_cwd().empty() ? session_dir() : effective_cwd();
      size_t ok_count = 0;
      for (size_t i = 0; i < cp_ids.size(); ++i) {
        const auto res = util::RevertFileCheckpoint(
            options.file_path, ws, cp_ids[i], /*force=*/false);
        if (res.status == util::RevertResult::Status::Ok) {
          ++ok_count;
        } else if (res.status == util::RevertResult::Status::Conflict) {
          modal_revert_conflict_path = res.rel_path;
          modal_revert_pending_ids.assign(
              cp_ids.begin() + static_cast<ptrdiff_t>(i), cp_ids.end());
          modal_revert_choice = 1;
          modal_revert_open = true;
          return true;
        } else {
          transient_note = TruncateDisplayCols(res.message, 80);
          return true;
        }
      }
      transient_note =
          tr(TextKey::NoteRevertedPrefix) + std::to_string(ok_count);
      return true;
    }
    if (event == Event::CtrlN) {
      start_new_user_draft(/*as_branch=*/false);
      return true;
    }
    if (event == Event::CtrlB) {
      start_new_user_draft(/*as_branch=*/true);
      return true;
    }
    if (event == Event::AltM) {
      std::vector<std::string> sources = marked_ids;
      const std::string cur = active_node_id();
      if (sources.size() == 1 && !cur.empty() && sources.front() != cur) {
        sources.push_back(cur);
      }
      if (sources.size() < 2) {
        transient_note = tr(TextKey::NoteMarkTwoNodes);
        return true;
      }
      prompt_merge_ids = std::move(sources);
      open_prompt(PromptMode::Merge);
      return true;
    }
    if (event == Event::AltA) {
      if (options.file_path.empty()) {
        transient_note = tr(TextKey::NoteNoFilePath);
        return true;
      }
      prompt_target_id = active_node_id();
      open_prompt(PromptMode::Attach);
      return true;
    }
    if (event == Event::AltP) {
      if (options.file_path.empty()) {
        transient_note = tr(TextKey::NoteNoFilePath);
        return true;
      }
      const std::string png = ReadClipboardPng();
      const auto attached =
          org::WriteClipboardPngToArtifacts(options.file_path, png);
      if (!attached.error.empty()) {
        transient_note = attached.error;
        return true;
      }
      const auto folded = snapshot_folded_node_ids();
      org::DocSnapshot before = capture_doc_snapshot();
      const std::string target = active_node_id();
      const std::string link_line = "[[" + attached.relative_link + "]]";
      const std::string nid = org::AppendNodeLine(doc, target, link_line);
      if (!nid.empty()) {
        doc_history.PushUndo(std::move(before));
        dirty = true;
        if (thread_mode) thread_root_target = nid;
        load_document_into_view(false, folded);
        if (const auto* seg = find_segment(nid)) {
          const uint32_t end_byte = static_cast<uint32_t>(
              seg->view_start + (seg->length > 0 ? seg->length - 1 : 0));
          org_view.RevealAndJumpToByte(end_byte, content_width(), pane_rows());
        }
      }
      return true;
    }
    if (event == Event::AltI) {
      const bool next = !org_view.InlineMediaEnabled();
      org_view.SetInlineMediaEnabled(next);
      if (media_manager) {
        media_manager->SetEnabled(next);
      }
      transient_note = tr(next ? TextKey::NoteMediaOn : TextKey::NoteMediaOff);
      return true;
    }
    if (event == Event::Character('i') || event == Event::Character('e')) {
      begin_inline_edit();
      return true;
    }
    if (event == Event::AltE) {
      const bool in_pre = cursor_in_preamble();
      open_node_external_editor(in_pre ? std::string{} : active_node_id(),
                                in_pre);
      return true;
    }
    if (event == Event::CtrlR) {
      trigger_babel_run_or_cancel();
      return true;
    }
    if (event == Event::Character('t')) {
      if (cursor_in_preamble()) {
        return true;
      }
      const std::string cur = active_node_id();
      const auto* n = doc.Find(cur);
      if (!n || org::IsNodeReadOnly(doc, n->id)) {
        transient_note = tr(TextKey::NoteReadOnly);
        return true;
      }
      const auto folded = snapshot_folded_node_ids();
      const auto body_folded = snapshot_body_folded_node_ids();
      const auto inner_folds = snapshot_inner_folds();
      const int prev_scroll = org_view.ScrollY();
      org::DocSnapshot before = capture_doc_snapshot();
      std::string next_kw;
      if (org::CycleNodeTodoKeyword(doc, n->id, &next_kw)) {
        doc_history.PushUndo(std::move(before));
        dirty = true;
        load_document_into_view(false, folded);
        if (!thread_mode) {
          apply_fold_sets(folded, body_folded);
          restore_inner_folds(inner_folds, {});
        }
        jump_to_node(cur);
        org_view.SetScrollY(prev_scroll, content_width(), pane_rows());
      }
      return true;
    }
    if (event == Event::F2) {
      const std::string cur = active_node_id();
      if (const auto* n = doc.Find(cur)) {
        if (org::IsNodeReadOnly(doc, n->id)) {
          transient_note = tr(TextKey::NoteReadOnly);
          return true;
        }
        prompt_target_id = cur;
        open_prompt(PromptMode::Rename, n->title);
      }
      return true;
    }
    if (event == Event::AltX) {
      const std::string cur = active_node_id();
      org::DocSnapshot before = capture_doc_snapshot();
      if (!cur.empty() && org::ToggleNodeTag(doc, cur, "noexport")) {
        doc_history.PushUndo(std::move(before));
        dirty = true;
        const auto folded = snapshot_folded_node_ids();
        load_document_into_view(false, folded);
        jump_to_node(cur);
      }
      return true;
    }
    if (event == Event::AltK) {
      const std::string cur = active_node_id();
      org::DocSnapshot before = capture_doc_snapshot();
      if (!cur.empty() && org::ToggleNodeTag(doc, cur, "pin")) {
        doc_history.PushUndo(std::move(before));
        dirty = true;
        const auto folded = snapshot_folded_node_ids();
        load_document_into_view(false, folded);
        jump_to_node(cur);
      }
      return true;
    }
    if (IsAltDEvent(event)) {
      if (cursor_in_preamble()) {
        return true;
      }
      const std::string cur = active_node_id();
      const auto* node = doc.Find(cur);
      if (!node) {
        return true;
      }
      if (node->kind == org::NodeKind::System) {
        transient_note = tr(TextKey::NoteCannotDeleteSystem);
        return true;
      }
      auto subtree_contains_system = [&](const std::string& root_id) {
        std::vector<std::string> stack = {root_id};
        std::unordered_set<std::string> visited;
        while (!stack.empty()) {
          std::string id = std::move(stack.back());
          stack.pop_back();
          if (!visited.insert(id).second) {
            continue;
          }
          const auto* n = doc.Find(id);
          if (!n) {
            continue;
          }
          if (n->kind == org::NodeKind::System) {
            return true;
          }
          for (const auto& cid : n->children) {
            stack.push_back(cid);
          }
        }
        return false;
      };
      if (subtree_contains_system(cur)) {
        transient_note = tr(TextKey::NoteSubtreeContainsSystem);
        return true;
      }
      auto subtree_has_running = [&](const std::string& root_id) {
        if (llm_runner.ActiveCount() == 0) {
          return false;
        }
        std::vector<std::string> stack = {root_id};
        std::unordered_set<std::string> visited;
        while (!stack.empty()) {
          std::string id = std::move(stack.back());
          stack.pop_back();
          if (!visited.insert(id).second) {
            continue;
          }
          if (llm_runner.IsRunning(id)) {
            return true;
          }
          const auto* n = doc.Find(id);
          if (!n) {
            continue;
          }
          for (const auto& cid : n->children) {
            stack.push_back(cid);
          }
        }
        return false;
      };
      if (subtree_has_running(cur)) {
        transient_note = tr(TextKey::NoteCancelRunningLlm);
        return true;
      }
      std::string fallback_id;
      const std::vector<std::string>* siblings = nullptr;
      if (node->parent_id.empty()) {
        siblings = &doc.root_ids;
      } else if (const auto* parent = doc.Find(node->parent_id)) {
        siblings = &parent->children;
      }
      if (siblings) {
        const auto it = std::find(siblings->begin(), siblings->end(), cur);
        if (it != siblings->end()) {
          if (std::next(it) != siblings->end()) {
            fallback_id = *std::next(it);
          } else if (it != siblings->begin()) {
            fallback_id = *std::prev(it);
          }
        }
      }
      if (fallback_id.empty() && !node->parent_id.empty()) {
        fallback_id = node->parent_id;
      }
      const int prev_scroll = org_view.ScrollY();
      const int vp_now = pane_rows();
      const int cw_now = content_width();
      org_view.Rows(cw_now);
      auto node_head_vrow = [&](const std::string& id) -> std::optional<int> {
        const auto* seg = find_segment(id);
        if (!seg) {
          return std::nullopt;
        }
        const int line =
            org_view.LineForByte(static_cast<uint32_t>(seg->view_start));
        const auto& rows = org_view.Rows(cw_now);
        for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
          if (rows[static_cast<size_t>(i)].source_line == line) {
            return i;
          }
        }
        return std::nullopt;
      };
      std::optional<int> target_offset_in_vp;
      const bool fallback_is_after =
          siblings && !fallback_id.empty() &&
          std::find(siblings->begin(), siblings->end(), fallback_id) >
              std::find(siblings->begin(), siblings->end(), cur);
      if (const auto ref_vrow =
              node_head_vrow(fallback_is_after ? cur : fallback_id)) {
        const int off = *ref_vrow - prev_scroll;
        if (off >= 0 && off < vp_now) {
          target_offset_in_vp = off;
        } else if (fallback_is_after && off < 0) {
          target_offset_in_vp = 0;
        }
      }
      const bool deleting_narrow_root =
          (!narrow_root_id.empty() && cur == narrow_root_id);
      auto folded = deleting_narrow_root ? merge_folded_for_widen()
                                         : snapshot_folded_node_ids();
      const auto body_folded = snapshot_body_folded_node_ids();
      const auto inner_folds = snapshot_inner_folds();
      org::DocSnapshot before = capture_doc_snapshot();
      const size_t removed_count = org::SubtreeNodeCount(doc, cur);
      if (!org::DeleteSubtree(doc, cur)) {
        return true;
      }
      doc_history.PushUndo(std::move(before));
      dirty = true;
      if (deleting_narrow_root) {
        narrow_root_id.clear();
        saved_folded_outside_narrow.clear();
      }
      auto prune_missing = [&](std::unordered_set<std::string>& ids) {
        for (auto it = ids.begin(); it != ids.end();) {
          if (!doc.Find(*it)) {
            it = ids.erase(it);
          } else {
            ++it;
          }
        }
      };
      prune_missing(folded);
      prune_missing(saved_folded_outside_narrow);
      prune_missing(saved_folded_before_filter);
      prune_missing(saved_body_folded_before_filter);
      std::erase_if(marked_ids,
                    [&](const std::string& id) { return !doc.Find(id); });
      search_query.clear();
      search_hits.clear();
      search_idx = -1;
      if (thread_mode) {
        if (!fallback_id.empty() && doc.Find(fallback_id)) {
          thread_root_target = fallback_id;
        } else {
          thread_mode = false;
          thread_root_target.clear();
        }
      }
      const int cw = content_width();
      const int vp = pane_rows();
      load_document_into_view(/*use_initial_collapsed=*/false, folded);
      if (!thread_mode) {
        apply_fold_sets(folded, body_folded);
        restore_inner_folds(inner_folds, {});
      }
      if (filter_active) {
        apply_sparse_filter(filter_query, /*jump_first=*/false);
      }
      if (const auto* seg = find_segment(fallback_id)) {
        org_view.RevealAndJumpToByte(static_cast<uint32_t>(seg->view_start), cw,
                                     vp);
        const int cur_vrow = org_view.CursorVisualRow();
        if (target_offset_in_vp.has_value()) {
          org_view.SetScrollY(cur_vrow - *target_offset_in_vp, cw, vp);
        } else {
          org_view.SetScrollY(prev_scroll, cw, vp);
          const int clamped_scroll = org_view.ScrollY();
          if (cur_vrow < clamped_scroll) {
            org_view.SetScrollY(cur_vrow, cw, vp);
          } else if (cur_vrow >= clamped_scroll + vp) {
            org_view.SetScrollY(cur_vrow - vp + 1, cw, vp);
          }
        }
      } else {
        org_view.SetScrollY(prev_scroll, cw, vp);
      }
      transient_note =
          (removed_count > 1)
              ? (tr(TextKey::NoteDeletedPrefix) +
                 std::to_string(removed_count) +
                 tr(TextKey::NoteDeletedSuffix))
              : tr(TextKey::NoteDeletedSingle);
      return true;
    }
    if (IsCtrlZEvent(event)) {
      undo_document();
      return true;
    }
    if (IsCtrlUEvent(event)) {
      redo_document();
      return true;
    }
    if (event == Event::CtrlS) {
      save_document(/*force=*/false);
      return true;
    }
    if (event == Event::AltW && external_conflict) {
      save_document(/*force=*/true);
      return true;
    }
    if (event == Event::AltV) {
      const std::string cur = active_node_id();
      if (filter_active) {
        exit_sparse_filter(/*restore_folds=*/false);
      }
      thread_mode = !thread_mode;
      thread_root_target = cur;
      narrow_root_id.clear();
      saved_folded_outside_narrow.clear();
      search_query.clear();
      search_hits.clear();
      search_idx = -1;
      load_document_into_view(false, {});
      jump_to_node(cur);
      return true;
    }
    if (event == Event::AltN) {
      const std::string cur = active_node_id();
      search_query.clear();
      search_hits.clear();
      search_idx = -1;
      if (!narrow_root_id.empty()) {
        if (filter_active) {
          std::unordered_set<std::string> in_narrow;
          for (const auto& seg : segments) {
            in_narrow.insert(seg.node_id);
          }
          for (const auto& id : saved_folded_outside_narrow) {
            if (!in_narrow.contains(id)) {
              saved_folded_before_filter.insert(id);
            }
          }
          saved_folded_outside_narrow.clear();
          narrow_root_id.clear();
          load_document_into_view(false, saved_folded_before_filter);
          apply_sparse_filter(filter_query, /*jump_first=*/false);
        } else {
          const auto restored = merge_folded_for_widen();
          narrow_root_id.clear();
          load_document_into_view(false, restored);
        }
        if (!cur.empty()) {
          jump_to_node(cur);
        }
      } else if (!cur.empty() && doc.Find(cur)) {
        auto current_folded =
            thread_mode ? std::unordered_set<std::string>{}
                        : (filter_active ? saved_folded_before_filter
                                         : snapshot_folded_node_ids());
        thread_mode = false;
        saved_folded_outside_narrow = current_folded;
        current_folded.erase(cur);
        narrow_root_id = cur;
        load_document_into_view(false, current_folded);
        if (filter_active) {
          apply_sparse_filter(filter_query, /*jump_first=*/false);
        }
        jump_to_node(cur);
      }
      return true;
    }
    if (event == Event::CtrlT) {
      show_thinking = !show_thinking;
      org_view.SetDrawerFolded("THINKING", !show_thinking);
      return true;
    }
    if (event == Event::CtrlP) {
      show_properties = !show_properties;
      org_view.SetPropertiesFolded(!show_properties);
      return true;
    }

    const int cw = content_width();
    const int vp = pane_rows();
    const int page = std::max(1, vp - 2);
    if (event == Event::PageUp) {
      org_view.PageMove(-page, cw, vp);
      return true;
    }
    if (event == Event::PageDown) {
      org_view.PageMove(page, cw, vp);
      return true;
    }
    if (event == Event::Home) {
      org_view.JumpTop();
      return true;
    }
    if (event == Event::End) {
      org_view.JumpBottom(cw, vp);
      return true;
    }

    const std::string& raw_in = event.input();
    const bool alt_up = (raw_in == "\x1b[1;3A" || raw_in == "\x1b\x1b[A");
    const bool alt_down = (raw_in == "\x1b[1;3B" || raw_in == "\x1b\x1b[B");
    const bool alt_left = (raw_in == "\x1b[1;3D" || raw_in == "\x1b\x1b[D");
    const bool alt_right = (raw_in == "\x1b[1;3C" || raw_in == "\x1b\x1b[C");
    if (alt_up || alt_down || alt_left || alt_right) {
      if (thread_mode) {
        transient_note = tr(TextKey::NoteExitThreadView);
        return true;
      }
      const std::string cur = active_node_id();
      if (cur.empty()) {
        return true;
      }
      if (!narrow_root_id.empty()) {
        if (cur == narrow_root_id) {
          return true;
        }
        if (alt_left) {
          const auto* n = doc.Find(cur);
          const auto* nr = doc.Find(narrow_root_id);
          if (n && nr && n->parent_id == narrow_root_id &&
              n->level - 1 <= nr->level) {
            return true;
          }
        }
      }
      const auto* old_seg = find_segment(cur);
      const int old_head_line =
          old_seg
              ? org_view.LineForByte(static_cast<uint32_t>(old_seg->view_start))
              : 0;
      const int rel_line =
          std::max(0, org_view.CursorSourceLine() - old_head_line);
      const int prev_scroll = org_view.ScrollY();
      const int prev_offset_in_vp = org_view.CursorVisualRow() - prev_scroll;
      auto folded = snapshot_folded_node_ids();
      org::DocSnapshot before = capture_doc_snapshot();
      bool changed = false;
      if (alt_up) {
        changed = org::MoveSubtree(doc, cur, -1);
      } else if (alt_down) {
        changed = org::MoveSubtree(doc, cur, 1);
      } else if (alt_left) {
        changed = org::PromoteSubtree(doc, cur);
      } else {
        changed = org::DemoteSubtree(doc, cur);
      }
      if (!changed) {
        return true;
      }
      doc_history.PushUndo(std::move(before));
      dirty = true;
      if (const auto* moved = doc.Find(cur); moved && !moved->parent_id.empty()) {
        folded.erase(moved->parent_id);
      }
      load_document_into_view(false, folded);
      if (const auto* new_seg = find_segment(cur)) {
        const auto& snap = org_view.Snapshot();
        const int new_head_line =
            org_view.LineForByte(static_cast<uint32_t>(new_seg->view_start));
        const size_t last_byte =
            new_seg->view_start + (new_seg->length > 0 ? new_seg->length - 1 : 0);
        const int new_last_line =
            org_view.LineForByte(static_cast<uint32_t>(last_byte));
        const int target_line =
            std::clamp(new_head_line + rel_line, new_head_line, new_last_line);
        org_view.RevealAndJumpToByte(
            snap.line_starts[static_cast<size_t>(target_line)], cw, vp);
        const int target_scroll =
            (prev_offset_in_vp >= 0 && prev_offset_in_vp < vp)
                ? (org_view.CursorVisualRow() - prev_offset_in_vp)
                : prev_scroll;
        org_view.SetScrollY(target_scroll, cw, vp);
      }
      return true;
    }

    if (event == Event::ArrowLeft) {
      if (org_view.CycleLinkAtCursor(-1, cw, vp)) {
        return true;
      }
      const int cur_line = org_view.CursorSourceLine();
      if (org_view.IsLineBodyFolded(cur_line)) {
        org_view.SetLineFolded(cur_line, true);
        return true;
      }
      if (!org_view.IsLineFolded(cur_line) && org_view.ToggleFoldAtLine(cur_line)) {
        return true;
      }
      const std::string cur = active_node_id();
      if (const auto* n = doc.Find(cur)) {
        const auto* seg = find_segment(cur);
        const int head_line =
            seg ? org_view.LineForByte(static_cast<uint32_t>(seg->view_start))
                : cur_line;
        if (cur_line > head_line) {
          jump_to_node(cur);
        } else if (!n->parent_id.empty()) {
          jump_to_node(n->parent_id);
        }
      }
      return true;
    }
    if (event == Event::ArrowRight) {
      if (org_view.CycleLinkAtCursor(1, cw, vp)) {
        return true;
      }
      const int cur_line = org_view.CursorSourceLine();
      if ((org_view.IsLineFolded(cur_line) ||
           org_view.IsLineBodyFolded(cur_line)) &&
          org_view.ToggleFoldAtLine(cur_line)) {
        return true;
      }
      const std::string cur = active_node_id();
      if (const auto* n = doc.Find(cur); n && !n->children.empty()) {
        jump_to_node(n->children.front());
      }
      return true;
    }
    if (event == Event::Character(' ')) {
      const int line = org_view.CursorSourceLine();
      if (org_view.CheckboxAtLine(line).has_value()) {
        return org_view.ToggleCheckboxAtCursor(org_callbacks);
      }
      if (org_view.IsAnimatedMediaAtLine(line, cw)) {
        return org_view.TogglePlayMediaAtCursor();
      }
      const std::string cur = active_node_id();
      if (!cur.empty()) {
        auto it = std::find(marked_ids.begin(), marked_ids.end(), cur);
        if (it != marked_ids.end()) {
          marked_ids.erase(it);
        } else {
          marked_ids.push_back(cur);
        }
      }
      return true;
    }

    if (event == Event::CtrlO) {
      pop_jump_history();
      return true;
    }
    if ((event == Event::AltC || event == Event::Character('y')) &&
        try_copy_selected_url()) {
      return true;
    }

    return org_component->OnEvent(event);
  });

  if (::isatty(STDOUT_FILENO)) {
    screen.Post([] {
      constexpr const char kEnableModifyOtherKeys[] = "\x1b[>4;1m";
      (void)::write(STDOUT_FILENO, kEnableModifyOtherKeys,
                    sizeof(kEnableModifyOtherKeys) - 1);
    });
  }
  screen.Loop(app);
  if (::isatty(STDOUT_FILENO)) {
    constexpr const char kDisableModifyOtherKeys[] = "\x1b[>4m";
    (void)::write(STDOUT_FILENO, kDisableModifyOtherKeys,
                  sizeof(kDisableModifyOtherKeys) - 1);
  }
  llm_runner.CancelAllAndJoin();
  {
    const std::lock_guard<std::mutex> lock(scheduler_mu);
    scheduler_stop = true;
  }
  scheduler_cv.notify_one();
  if (scheduler_thread.joinable()) {
    scheduler_thread.join();
  }
  babel_cancel.store(true, std::memory_order_relaxed);
  if (babel_thread.joinable()) {
    babel_thread.join();
  }
  {
    const std::lock_guard<std::mutex> lock(blink_mu);
    blink_stop = true;
  }
  blink_cv.notify_one();
  blink_thread.join();
  editor_slot->DetachAllChildren();
  editor_terminal.reset();
  remove_editor_temp();
  if (modal_media) {
    modal_media->Shutdown();
    modal_media.reset();
  }
  if (media_manager) {
    media_manager->Shutdown();
  }
  if (kitty_active) {
    KittyDeleteAllImages();
  }
  return 0;
}

}  // namespace orgness::ui
