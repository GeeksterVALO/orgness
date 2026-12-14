#include "llm/bg_process.hpp"

#include "llm/sandbox.hpp"

#include <cerrno>
#include <chrono>
#ifdef _WIN32
#include "util/windows_process.hpp"
#include <future>
#else
#include <csignal>
#include <fcntl.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace orgness::llm {

namespace {

namespace fs = std::filesystem;
constexpr size_t kBgRingMaxBytes = 64 * 1024;

void AppendBounded(std::string& buf, std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  buf.append(chunk);
  if (buf.size() > kBgRingMaxBytes) {
    buf.erase(0, buf.size() - kBgRingMaxBytes);
  }
}

#ifndef _WIN32
void TerminateEntry(BgProcessManager* /*unused*/, pid_t pid) {
  if (pid <= 0) {
    return;
  }
  (void)::kill(-pid, SIGTERM);
  for (int i = 0; i < 10; ++i) {
    int st = 0;
    const pid_t w = ::waitpid(pid, &st, WNOHANG);
    if (w == pid || (w < 0 && errno == ECHILD)) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  (void)::kill(-pid, SIGKILL);
}
#endif

}  // namespace

BgProcessManager::~BgProcessManager() {
  StopAll();
}

std::string BgProcessManager::Start(const fs::path& workspace_dir,
                                    const std::string& command,
                                    std::string_view sandbox_mode,
                                    std::string* error_out) {
  std::error_code ec;
  const fs::path ws = fs::weakly_canonical(workspace_dir, ec);
  const fs::path cwd = ec ? workspace_dir : ws;

  const SandboxMode sb_mode = ParseSandboxMode(sandbox_mode);
  std::vector<std::string> argv;
  if (sb_mode != SandboxMode::None) {
    fs::path bwrap_bin;
    if (!IsBubblewrapAvailable(&bwrap_bin)) {
      if (error_out) {
        *error_out = "bubblewrap (bwrap) not found for background sandbox";
      }
      return {};
    }
    argv = BuildBwrapArgv(sb_mode, cwd, command, bwrap_bin);
  } else {
    argv = {"/bin/sh", "-c", command};
  }
#ifdef _WIN32
  auto entry = std::make_shared<Entry>();
  entry->command = command;
  std::promise<int> started;
  auto ready = started.get_future();
  entry->reader = std::thread([entry, cwd, started = std::move(started)]() mutable {
    win::Command cmd;
    cmd.argv = {entry->command};
    cmd.cwd = cwd;
    cmd.merge = true;
    cmd.stop = [&] { return entry->stop.load(); };
    cmd.started = [&](int pid) { started.set_value(pid); };
    cmd.progress = [&](std::string_view text) {
      std::lock_guard lock(entry->mu);
      AppendBounded(entry->ring_buf, text);
    };
    entry->running = true;
    auto result = win::Execute(cmd);
    entry->exit_code = result.code;
    entry->running = false;
  });
  entry->pid = ready.get();
  if (entry->pid <= 0) {
    entry->reader.join();
    if (error_out) *error_out = "Failed to start process";
    return {};
  }
  std::lock_guard lock(mu_);
  entry->id = "bg-" + std::to_string(next_id_++);
  procs_.emplace(entry->id, entry);
#else
  std::vector<char*> c_argv;
  c_argv.reserve(argv.size() + 1);
  for (auto& a : argv) c_argv.push_back(a.data());
  c_argv.push_back(nullptr);

  int pipe_fds[2] = {-1, -1};
  if (::pipe(pipe_fds) != 0) {
    if (error_out) *error_out = "pipe() failed";
    return {};
  }
  (void)::fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC);
  (void)::fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC);

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    if (error_out) *error_out = "fork() failed";
    return {};
  }
  if (pid == 0) {
    (void)::setpgid(0, 0);
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    (void)::dup2(pipe_fds[1], STDOUT_FILENO);
    (void)::dup2(pipe_fds[1], STDERR_FILENO);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    if (::chdir(cwd.c_str()) != 0) _exit(126);
    ::execv(c_argv[0], c_argv.data());
    _exit(127);
  }
  ::close(pipe_fds[1]);
  (void)::setpgid(pid, pid);

  auto entry = std::make_shared<Entry>();
  {
    const std::lock_guard<std::mutex> lock(mu_);
    entry->id = "bg-" + std::to_string(next_id_++);
    entry->command = command;
    entry->pid = pid;
    entry->running.store(true, std::memory_order_release);
    procs_.emplace(entry->id, entry);
  }

  const int read_fd = pipe_fds[0];
  entry->reader = std::thread([entry, read_fd]() {
    char buf[4096];
    while (true) {
      const ssize_t n = ::read(read_fd, buf, sizeof(buf));
      if (n > 0) {
        const std::lock_guard<std::mutex> lock(entry->mu);
        AppendBounded(entry->ring_buf,
                      std::string_view(buf, static_cast<size_t>(n)));
      } else if (n == 0) {
        break;
      } else if (errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
    ::close(read_fd);
    int st = 0;
    while (::waitpid(entry->pid, &st, 0) < 0 && errno == EINTR) {
    }
    const int code = WIFEXITED(st)
                         ? WEXITSTATUS(st)
                         : (WIFSIGNALED(st) ? (128 + WTERMSIG(st)) : -1);
    entry->exit_code.store(code, std::memory_order_release);
    entry->running.store(false, std::memory_order_release);
  });

#endif
  return entry->id;
}

bool BgProcessManager::GetStatus(std::string_view id, BgProcessInfo& out) const {
  std::shared_ptr<Entry> entry;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = procs_.find(std::string(id));
    if (it == procs_.end()) {
      return false;
    }
    entry = it->second;
  }
  out.id = entry->id;
  out.command = entry->command;
  out.pid = static_cast<int>(entry->pid);
  out.running = entry->running.load(std::memory_order_acquire);
  out.exit_code = entry->exit_code.load(std::memory_order_acquire);
  const std::lock_guard<std::mutex> lock(entry->mu);
  out.output = entry->ring_buf;
  return true;
}

std::vector<BgProcessInfo> BgProcessManager::List() const {
  std::vector<std::shared_ptr<Entry>> items;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [id, e] : procs_) {
      (void)id;
      items.push_back(e);
    }
  }
  std::vector<BgProcessInfo> out;
  out.reserve(items.size());
  for (const auto& e : items) {
    BgProcessInfo info;
    info.id = e->id;
    info.command = e->command;
    info.pid = static_cast<int>(e->pid);
    info.running = e->running.load(std::memory_order_acquire);
    info.exit_code = e->exit_code.load(std::memory_order_acquire);
    out.push_back(std::move(info));
  }
  return out;
}

bool BgProcessManager::Stop(std::string_view id) {
  std::shared_ptr<Entry> entry;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = procs_.find(std::string(id));
    if (it == procs_.end()) {
      return false;
    }
    entry = it->second;
  }
  if (entry->running.load(std::memory_order_acquire)) {
#ifdef _WIN32
    entry->stop = true;
#else
    TerminateEntry(this, entry->pid);
#endif
  }
  if (entry->reader.joinable()) {
    entry->reader.join();
  }
  return true;
}

void BgProcessManager::StopAll() {
  std::vector<std::shared_ptr<Entry>> items;
  {
    const std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [id, e] : procs_) {
      (void)id;
      items.push_back(e);
    }
    procs_.clear();
  }
  for (const auto& e : items) {
    if (e->running.load(std::memory_order_acquire)) {
#ifdef _WIN32
      e->stop = true;
#else
      TerminateEntry(this, e->pid);
#endif
    }
  }
  for (const auto& e : items) {
    if (e->reader.joinable()) {
      e->reader.join();
    }
  }
}

void RegisterBgProcessTools(ToolRegistry& registry, BgProcessManager* mgr) {
  if (!mgr) {
    return;
  }
  registry.Register(
      ToolSpec{
          .name = "bg_output",
          .description =
              "Inspect status and recent stdout/stderr of a background process "
              "started via run_command(background=true), or list all when id is omitted.",
          .input_schema =
              {
                  {"type", "object"},
                  {"properties",
                   {{"id",
                     {{"type", "string"},
                      {"description", "Background process id (e.g. bg-1)"}}}}},
              },
          .requires_approval = false,
      },
      [mgr](const nlohmann::json& args, const ToolContext&) -> ToolOutput {
        const std::string id = args.value("id", std::string{});
        if (id.empty()) {
          const auto list = mgr->List();
          if (list.empty()) {
            return {"no background processes", false, "bg_output", "", false};
          }
          std::ostringstream ss;
          for (const auto& p : list) {
            ss << p.id << " pid=" << p.pid
               << (p.running ? " running" : (" exited=" + std::to_string(p.exit_code)))
               << " cmd=" << p.command << "\n";
          }
          return {ss.str(), false, "bg_output", "", false};
        }
        BgProcessInfo info;
        if (!mgr->GetStatus(id, info)) {
          return {"unknown background process: " + id, true, id, "", false};
        }
        std::ostringstream ss;
        ss << "id: " << info.id << " pid: " << info.pid
           << " status: "
           << (info.running ? "running"
                            : ("exited(" + std::to_string(info.exit_code) + ")"))
           << "\n---\n"
           << info.output;
        return {ss.str(), false, info.id, "", false};
      });

  registry.Register(
      ToolSpec{
          .name = "bg_stop",
          .description = "Terminate a running background process by id.",
          .input_schema =
              {
                  {"type", "object"},
                  {"required", {"id"}},
                  {"properties",
                   {{"id",
                     {{"type", "string"},
                      {"description", "Background process id (e.g. bg-1)"}}}}},
              },
          .requires_approval = true,
      },
      [mgr](const nlohmann::json& args, const ToolContext&) -> ToolOutput {
        const std::string id = args.value("id", std::string{});
        if (id.empty() || !mgr->Stop(id)) {
          return {"background process not found: " + id, true, id, "", true};
        }
        return {"stopped background process " + id, false, id, "", true};
      });
}

}  // namespace orgness::llm
