#include "util/hooks.hpp"

#include "org/document.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#ifdef _WIN32
#include "util/windows_process.hpp"
#else
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace orgness::util {

namespace {

#ifndef _WIN32
std::once_flag g_sigpipe_once;
constexpr size_t kMaxHookOutputBytes = 4096;

void EnsureIgnoreSigpipe() {
  std::call_once(g_sigpipe_once, [] { std::signal(SIGPIPE, SIG_IGN); });
}

void CloseFd(int& fd) {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

#endif
std::string TrimOutput(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
    s.pop_back();
  }
  return s;
}

#ifdef _WIN32
HookOutcome RunSyncHook(const HookSpec& hook, const std::string& payload,
                        const win::Env& env) {
  win::Command cmd;
  cmd.argv = {hook.command};
  cmd.input = payload;
  cmd.environment = env;
  cmd.deadline = win::Clock::now() + std::chrono::seconds(hook.timeout_sec);
  cmd.output_limit = 4096;
  auto result = win::Execute(cmd);
  return {result.code == 2, TrimOutput(std::move(result.out))};
}

void SpawnAsyncHook(const HookSpec& hook, const std::string& payload,
                    const win::Env& env) {
  win::RunAsync([hook, payload, env] { RunSyncHook(hook, payload, env); });
}
#else
void SpawnAsyncHook(const HookSpec& hook,
                    const std::string& stdin_payload,
                    const std::vector<std::pair<std::string, std::string>>& env) {
  int in_pipe[2] = {-1, -1};
  if (::pipe(in_pipe) != 0) {
    return;
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    CloseFd(in_pipe[0]);
    CloseFd(in_pipe[1]);
    return;
  }
  if (pid == 0) {
    // Double-fork so the hook is reparented to init/subreaper (no zombies).
    const pid_t grand = ::fork();
    if (grand != 0) {
      ::_exit(0);
    }
    (void)::setsid();
    (void)::dup2(in_pipe[0], STDIN_FILENO);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDOUT_FILENO);
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    for (const auto& [k, v] : env) {
      (void)::setenv(k.c_str(), v.c_str(), 1);
    }
    ::execl("/bin/sh", "sh", "-c", hook.command.c_str(),
            static_cast<char*>(nullptr));
    ::_exit(127);
  }
  CloseFd(in_pipe[0]);
  size_t off = 0;
  while (off < stdin_payload.size()) {
    const ssize_t n =
        ::write(in_pipe[1], stdin_payload.data() + off, stdin_payload.size() - off);
    if (n <= 0) {
      if (errno == EINTR) continue;
      break;
    }
    off += static_cast<size_t>(n);
  }
  CloseFd(in_pipe[1]);
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

HookOutcome RunSyncHook(
    const HookSpec& hook,
    const std::string& stdin_payload,
    const std::vector<std::pair<std::string, std::string>>& env) {
  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  if (::pipe(in_pipe) != 0) {
    return {};
  }
  if (::pipe(out_pipe) != 0) {
    CloseFd(in_pipe[0]);
    CloseFd(in_pipe[1]);
    return {};
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    CloseFd(in_pipe[0]);
    CloseFd(in_pipe[1]);
    CloseFd(out_pipe[0]);
    CloseFd(out_pipe[1]);
    return {};
  }
  if (pid == 0) {
    (void)::setpgid(0, 0);
    (void)::dup2(in_pipe[0], STDIN_FILENO);
    (void)::dup2(out_pipe[1], STDOUT_FILENO);
    (void)::dup2(out_pipe[1], STDERR_FILENO);
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    for (const auto& [k, v] : env) {
      (void)::setenv(k.c_str(), v.c_str(), 1);
    }
    ::execl("/bin/sh", "sh", "-c", hook.command.c_str(),
            static_cast<char*>(nullptr));
    ::_exit(127);
  }
  (void)::setpgid(pid, pid);
  CloseFd(in_pipe[0]);
  CloseFd(out_pipe[1]);

  size_t off = 0;
  while (off < stdin_payload.size()) {
    const ssize_t n =
        ::write(in_pipe[1], stdin_payload.data() + off, stdin_payload.size() - off);
    if (n <= 0) {
      if (errno == EINTR) continue;
      break;
    }
    off += static_cast<size_t>(n);
  }
  CloseFd(in_pipe[1]);

  const int fl = ::fcntl(out_pipe[0], F_GETFL, 0);
  if (fl >= 0) {
    (void)::fcntl(out_pipe[0], F_SETFL, fl | O_NONBLOCK);
  }
  std::string output;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(std::clamp(hook.timeout_sec, 1, 60));
  bool eof = false;
  char buf[1024];
  while (!eof) {
    if (std::chrono::steady_clock::now() >= deadline) {
      ::kill(-pid, SIGKILL);
      util::Log().warn("hook '{}' timed out after {}s", hook.name,
                       hook.timeout_sec);
      break;
    }
    struct pollfd pfd{out_pipe[0], POLLIN | POLLHUP | POLLERR, 0};
    const int pr = ::poll(&pfd, 1, 50);
    if (pr <= 0) {
      continue;
    }
    while (true) {
      const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
      if (n > 0) {
        if (output.size() < kMaxHookOutputBytes) {
          output.append(buf, std::min(kMaxHookOutputBytes - output.size(),
                                      static_cast<size_t>(n)));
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
  CloseFd(out_pipe[0]);
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  HookOutcome res;
  if (code == 2) {
    res.blocked = true;
    res.message = TrimOutput(std::move(output));
    if (res.message.empty()) {
      res.message = "blocked by hook '" + hook.name + "'";
    }
  } else if (code != 0) {
    util::Log().warn("hook '{}' exited status={} msg='{}'", hook.name, code,
                     TrimOutput(output));
  }
  return res;
}
#endif

}  // namespace

std::vector<HookSpec> ParseHooksFromConfig(const llm::GlobalConfig& cfg) {
  std::vector<HookSpec> out;
  for (const auto& entry : cfg.hooks) {
    const auto ev = entry.Get("EVENT");
    const auto cmd = entry.Get("COMMAND");
    if (!ev || !cmd || ev->empty() || cmd->empty()) {
      continue;
    }
    HookSpec spec;
    spec.name = entry.name;
    spec.event = std::string(*ev);
    spec.command = std::string(*cmd);
    if (const auto a = entry.Get("ASYNC")) {
      spec.async = org::EqualsIgnoreCaseAscii(*a, "true") || *a == "1" ||
                   org::EqualsIgnoreCaseAscii(*a, "t");
    }
    if (const auto t = entry.Get("TIMEOUT")) {
      const int v = std::atoi(std::string(*t).c_str());
      if (v > 0) {
        spec.timeout_sec = std::clamp(v, 1, 60);
      }
    }
    out.push_back(std::move(spec));
  }
  return out;
}

HookOutcome RunHooks(
    const std::vector<HookSpec>& hooks,
    std::string_view event,
    const nlohmann::json& payload,
    const std::vector<std::pair<std::string, std::string>>& extra_env) {
  if (hooks.empty()) {
    return {};
  }
#ifndef _WIN32
  EnsureIgnoreSigpipe();
#endif
  const std::string json_str = payload.dump();
  std::vector<std::pair<std::string, std::string>> env = extra_env;
  env.emplace_back("ORGNESS_EVENT", std::string(event));
  for (const auto& h : hooks) {
    if (!org::EqualsIgnoreCaseAscii(h.event, event)) {
      continue;
    }
    if (h.async) {
      SpawnAsyncHook(h, json_str, env);
      continue;
    }
    HookOutcome res = RunSyncHook(h, json_str, env);
    if (res.blocked && org::EqualsIgnoreCaseAscii(event, "pre_tool")) {
      return res;
    }
  }
  return {};
}

}  // namespace orgness::util
