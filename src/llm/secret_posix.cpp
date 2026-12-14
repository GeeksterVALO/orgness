#include "llm/config.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#ifdef _WIN32
#include "util/windows_process.hpp"
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <unordered_set>
#include <vector>

namespace orgness::llm {

namespace {

constexpr size_t kMaxSecretStdoutBytes = 8 * 1024;
constexpr size_t kMaxSecretStderrBytes = 4 * 1024;

std::string_view TrimWs(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

#ifndef _WIN32
void DrainFd(int fd, std::string& out, size_t max_bytes, bool& eof) {
  char buf[1024];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      if (out.size() < max_bytes) {
        const size_t take = std::min(max_bytes - out.size(),
                                     static_cast<size_t>(n));
        out.append(buf, take);
      }
      continue;
    }
    if (n == 0) {
      eof = true;
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }
    eof = true;
    break;
  }
}

void SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

void CloseFd(int& fd) {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

#endif
bool ExtractFirstSecretLine(std::string_view raw,
                            std::string& out_key,
                            std::string& out_error) {
  const size_t nl = raw.find('\n');
  std::string_view line = (nl == std::string_view::npos) ? raw : raw.substr(0, nl);
  while (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    out_error = "api key command returned empty output";
    return false;
  }
  for (unsigned char c : line) {
    if (c < 0x20 || c == 0x7f) {
      out_error = "api key command output contains control characters";
      return false;
    }
  }
  out_key.assign(line);
  return true;
}

}  // namespace

bool SecretCache::Resolve(std::string_view command,
                          const std::function<bool()>& cancelled,
                          std::string& out_key,
                          std::string& out_error,
                          int timeout_ms) {
  out_key.clear();
  out_error.clear();
  const std::string cmd(TrimWs(command));
  if (cmd.empty()) {
    util::Log().debug("secret: empty command, skipping authorization");
    return true;
  }
  {
    const std::lock_guard<std::mutex> lock(mu_);
    if (const auto it = cache_.find(cmd); it != cache_.end()) {
      out_key = it->second;
      util::Log().debug("secret: cache hit cmd='{}' len={}", cmd,
                        out_key.size());
      return true;
    }
  }
  util::Log().debug("secret: exec cmd='{}'", cmd);
  if (cancelled && cancelled()) {
    out_error = "cancelled";
    return false;
  }

#ifdef _WIN32
  win::Command command_line;
  command_line.argv = {cmd};
  command_line.stop = cancelled;
  command_line.deadline = win::Clock::now() + std::chrono::milliseconds(timeout_ms);
  command_line.output_limit = kMaxSecretStdoutBytes;
  command_line.error_limit = kMaxSecretStderrBytes;
  auto result = win::Execute(command_line);
  if (result.code != 0 || result.out_cut) {
    out_error = result.cancelled ? "cancelled" : result.timeout ? "api key command timed out"
                                                              : "api key command failed";
    return false;
  }
  std::string stdout_buf = std::move(result.out);
#else
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (::pipe(out_pipe) != 0) {
    out_error = "failed to create pipe for api key command";
    return false;
  }
  if (::pipe(err_pipe) != 0) {
    CloseFd(out_pipe[0]);
    CloseFd(out_pipe[1]);
    out_error = "failed to create stderr pipe for api key command";
    return false;
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    CloseFd(out_pipe[0]);
    CloseFd(out_pipe[1]);
    CloseFd(err_pipe[0]);
    CloseFd(err_pipe[1]);
    out_error = "failed to fork api key command";
    return false;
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
    (void)::dup2(out_pipe[1], STDOUT_FILENO);
    (void)::dup2(err_pipe[1], STDERR_FILENO);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);
    char sh[] = "/bin/sh";
    char flag[] = "-c";
    std::string cmd_copy = cmd;
    char* argv[] = {sh, flag, cmd_copy.data(), nullptr};
    ::execv("/bin/sh", argv);
    ::_exit(127);
  }

  (void)::setpgid(pid, pid);
  CloseFd(out_pipe[1]);
  CloseFd(err_pipe[1]);
  SetNonBlocking(out_pipe[0]);
  SetNonBlocking(err_pipe[0]);

  std::string stdout_buf;
  std::string stderr_buf;
  bool out_eof = false;
  bool err_eof = false;
  bool waited = false;
  bool timed_out = false;
  bool was_cancelled = false;
  int status = 0;

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::max(100, timeout_ms));
  while (!out_eof || !err_eof || !waited) {
    if ((cancelled && cancelled()) && !waited) {
      was_cancelled = true;
      ::kill(-pid, SIGKILL);
      break;
    }
    if (!waited && std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      ::kill(-pid, SIGKILL);
      break;
    }
    struct pollfd pfds[2];
    nfds_t nfds = 0;
    if (!out_eof) {
      pfds[nfds++] = {out_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
    }
    if (!err_eof) {
      pfds[nfds++] = {err_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
    }
    if (nfds > 0) {
      (void)::poll(pfds, nfds, 25);
      if (!out_eof) DrainFd(out_pipe[0], stdout_buf, kMaxSecretStdoutBytes, out_eof);
      if (!err_eof) DrainFd(err_pipe[0], stderr_buf, kMaxSecretStderrBytes, err_eof);
    } else if (!waited) {
      (void)::poll(nullptr, 0, 15);
    }
    if (!waited) {
      const pid_t r = ::waitpid(pid, &status, WNOHANG);
      if (r == pid || r < 0) {
        waited = true;
      }
    }
  }
  CloseFd(out_pipe[0]);
  CloseFd(err_pipe[0]);
  if (!waited) {
    (void)::waitpid(pid, &status, 0);
  }

  if (was_cancelled) {
    out_error = "cancelled";
    util::Log().warn("secret: cancelled cmd='{}'", cmd);
    return false;
  }
  if (timed_out) {
    out_error = "api key command timed out";
    util::Log().error("secret: timed out cmd='{}' timeout_ms={}", cmd,
                      timeout_ms);
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    const std::string_view err_msg = TrimWs(stderr_buf);
    if (!err_msg.empty()) {
      const size_t nl = err_msg.find('\n');
      out_error = "api key command failed: " +
                  std::string(nl == std::string_view::npos
                                  ? err_msg
                                  : err_msg.substr(0, nl));
    } else {
      out_error = "api key command exited with status " +
                  std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
    util::Log().error("secret: failed cmd='{}' err='{}'", cmd, out_error);
    return false;
  }
#endif
  std::string key;
  if (!ExtractFirstSecretLine(stdout_buf, key, out_error)) {
    util::Log().error("secret: invalid output cmd='{}' err='{}'", cmd,
                      out_error);
    return false;
  }
  {
    const std::lock_guard<std::mutex> lock(mu_);
    cache_[cmd] = key;
  }
  util::Log().debug("secret: resolved cmd='{}' len={}", cmd, key.size());
  out_key = std::move(key);
  return true;
}

void SecretCache::Invalidate(std::string_view command) {
  const std::string cmd(TrimWs(command));
  const std::lock_guard<std::mutex> lock(mu_);
  cache_.erase(cmd);
}

void SecretCache::Clear() {
  const std::lock_guard<std::mutex> lock(mu_);
  cache_.clear();
}

}  // namespace orgness::llm
