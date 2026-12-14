#include "util/windows_process.hpp"
#include "storage.hpp"
#include <QCoreApplication>
#include <QDir>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <nlohmann/json.hpp>
#include <windows.h>

namespace orgness::win {
namespace {
QString ToQString(std::string_view value) {
  return QString::fromUtf8(value.data(), qsizetype(value.size()));
}

// A command can start grandchildren. Closing the job must stop the whole tree.
class Process final : public QProcess {
 public:
  bool Launch(const Args& argv, bool shell) {
    if (argv.empty()) return false;
    job_ = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job_ ||
        !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
      return false;
    setCreateProcessArgumentsModifier(
        [](CreateProcessArguments* a) { a->flags |= CREATE_NO_WINDOW; });
    if (shell) {
      // Only a shell command explicitly supplied to a command tool or trusted configuration.
      setNativeArguments("/d /s /c \"" + ToQString(argv.front()) + "\"");
      wchar_t system[MAX_PATH]{};
      if (!GetSystemDirectoryW(system, MAX_PATH)) return false;
      start(QString::fromWCharArray(system) + "/cmd.exe", QStringList{});
    } else {
      auto program = ToQString(argv.front());
      if (!QDir::isAbsolutePath(program)) {
        auto resolved = QStandardPaths::findExecutable(program);
        if (program == "python3" &&
            (resolved.isEmpty() || resolved.contains("WindowsApps", Qt::CaseInsensitive)))
          resolved = QStandardPaths::findExecutable("python");
        if (resolved.isEmpty()) return false;
        program = resolved;
      }
      QStringList args;
      for (size_t i = 1; i < argv.size(); ++i) args.append(ToQString(argv[i]));
      start(program, args);
    }
    if (!waitForStarted(5000)) return false;
    HANDLE child = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, DWORD(processId()));
    bool assigned = child && AssignProcessToJobObject(job_, child);
    if (child) CloseHandle(child);
    if (!assigned && state() != NotRunning && !waitForFinished(10)) return false;
    return true;
  }
  ~Process() override {
    if (job_) CloseHandle(job_);
    if (state() != NotRunning) {
      kill();
      waitForFinished(1500);
    }
  }

 private:
  HANDLE job_ = nullptr;
};

// The same MCP connection is used by discovery and later by different run threads.
// Keep its pipes on one owner thread for the entire connection.
class Channel final : public Stdio {
 public:
  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;
  Channel(const std::string& command, int seconds) : seconds_(seconds) {
    owner_ = new QObject;
    owner_->moveToThread(&thread_);
    QObject::connect(&thread_, &QThread::finished, owner_, &QObject::deleteLater);
    thread_.start();
    QMetaObject::invokeMethod(
        owner_,
        [&] {
          proc_ = new Process;
          proc_->setParent(owner_);
          proc_->setStandardErrorFile(QProcess::nullDevice());
          ready_ = proc_->Launch({command}, true);
        },
        Qt::BlockingQueuedConnection);
  }
  ~Channel() override {
    thread_.quit();
    thread_.wait();
  }
  bool Transfer(const std::string& line, std::string* response, const std::function<bool()>& stop,
                std::string* error) override {
    bool ok = false;
    QMetaObject::invokeMethod(
        owner_,
        [&] {
          if (!ready_ || proc_->state() == QProcess::NotRunning) return;
          if (proc_->write(QByteArray::fromStdString(line) + "\n") < 0) return;
          const auto limit = Clock::now() + std::chrono::seconds(seconds_);
          if (!response) {
            ok = proc_->waitForBytesWritten(1500) || !proc_->bytesToWrite();
            return;
          }
          auto id = nlohmann::json::parse(line).at("id");
          while (Clock::now() < limit && !(stop && stop())) {
            while (proc_->canReadLine()) {
              auto packet = proc_->readLine().toStdString();
              auto msg = nlohmann::json::parse(packet, nullptr, false);
              if (msg.is_object() && msg.contains("id") && msg.at("id") == id) {
                *response = std::move(packet);
                ok = true;
                return;
              }
            }
            if (proc_->bytesAvailable() > 2 * 1024 * 1024 || proc_->state() == QProcess::NotRunning)
              return;
            proc_->waitForReadyRead(60);
          }
        },
        Qt::BlockingQueuedConnection);
    if (!ok && error)
      *error = stop && stop() ? "cancelled" : "MCP process unavailable or timed out";
    return ok;
  }

 private:
  QThread thread_;
  QObject* owner_ = nullptr;
  Process* proc_ = nullptr;
  int seconds_;
  bool ready_ = false;
};
}  // namespace

std::shared_ptr<Stdio> OpenStdio(std::string command, int timeout) {
  return std::make_shared<Channel>(command, timeout);
}
void RunAsync(std::function<void()> work) {
  QThreadPool::globalInstance()->start(std::move(work));
}
std::filesystem::path TemporaryFolder() {
  QTemporaryDir tmp;
  if (!tmp.isValid()) return {};
  tmp.setAutoRemove(false);
  return desktop::Path(tmp.path());
}

Response Execute(const Command& command) {
  Response result;
  Process proc;
  if (!command.cwd.empty()) proc.setWorkingDirectory(desktop::DisplayPath(command.cwd));
  if (!command.stdin_file.empty())
    proc.setStandardInputFile(desktop::DisplayPath(command.stdin_file));
  auto env = QProcessEnvironment::systemEnvironment();
  for (auto& [key, value] : command.environment) env.insert(ToQString(key), ToQString(value));
  proc.setProcessEnvironment(env);
  if (command.merge) proc.setProcessChannelMode(QProcess::MergedChannels);
  result.failed = !proc.Launch(command.argv, command.shell);
  if (command.started) command.started(result.failed ? -1 : int(proc.processId()));
  if (result.failed) return result;
  if (command.stdin_file.empty()) {
    if (!command.input.empty()) proc.write(QByteArray::fromStdString(command.input));
    proc.closeWriteChannel();
  }
  auto append = [](std::string& dst, const QByteArray& chunk, size_t cap, bool& cut) {
    auto keep = std::min(cap - dst.size(), size_t(chunk.size()));
    dst.append(chunk.constData(), keep);
    cut |= keep < size_t(chunk.size());
  };
  for (;;) {
    result.cancelled = command.stop && command.stop();
    result.timeout = Clock::now() >= command.deadline;
    if (result.cancelled || result.timeout) break;
    if (proc.state() != QProcess::NotRunning) proc.waitForReadyRead(40);
    auto chunk = proc.readAllStandardOutput();
    if (command.progress && !chunk.isEmpty())
      command.progress({chunk.constData(), size_t(chunk.size())});
    append(result.out, chunk, command.output_limit, result.out_cut);
    if (!command.merge)
      append(result.err, proc.readAllStandardError(), command.error_limit, result.err_cut);
    if (proc.state() == QProcess::NotRunning) {
      result.code = proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
      break;
    }
  }
  return result;
}
}  // namespace orgness::win
