#include "storage.hpp"
#include "llm/runner.hpp"
#include "util/babel.hpp"
#include "util/checkpoints.hpp"
#include "util/hooks.hpp"
#include <QCoreApplication>
#include <QTemporaryDir>
#include <QDir>
#include <QElapsedTimer>
#include <QThread>
#include <iostream>
#include <future>

using namespace orgness;
using Json = nlohmann::json;

namespace {
void Check(bool ok, const char* msg) {
  if (!ok) qFatal("%s", msg);
}
int LocalMcp() {
  std::string line;
  while (std::getline(std::cin, line)) {
    auto req = Json::parse(line);
    if (!req.contains("id")) continue;
    Json value = Json::object();
    const auto method = req.at("method").get<std::string>();
    if (method == "initialize") value["protocolVersion"] = "2024-11-05";
    if (method == "tools/list")
      value["tools"] = Json::array({{{"name", "echo"}, {"description", "local echo"}}});
    if (method == "tools/call")
      value["content"] =
          Json::array({{{"type", "text"}, {"text", req.at("params").at("arguments").at("value")}}});
    std::cout << Json{{"jsonrpc", "2.0"}, {"id", req["id"]}, {"result", value}}.dump() << std::endl;
  }
  return 0;
}
}  // namespace
int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  if (argc > 1) {
    if (std::string(argv[1]) == "mcp") return LocalMcp();
    if (std::string(argv[1]) == "hook") {
      Json req;
      std::cin >> req;
      if (req.value("tool", "") == "test" && qEnvironmentVariable("ORGNESS_EVENT") == "pre_tool") {
        std::cout << "stopped";
        return 2;
      }
      return 0;
    }
    std::cout << "process marker" << std::endl;
    if (std::string(argv[1]) == "sleep") QThread::sleep(10);
    return 0;
  }
  QTemporaryDir tmp;
  Check(tmp.isValid() && QDir(tmp.path()).mkdir("Проверка 1"), "temporary workspace");
  auto folder = desktop::Path(tmp.filePath("Проверка 1"));
  auto file = folder / "sample.org";
  auto exe = "\"" + QDir::toNativeSeparators(app.applicationFilePath()).toStdString() + "\"";
  std::atomic_bool stop{false};
  util::BabelRequest babel("python", ":results replace", "print(6 * 7)", file, folder);
  auto reply = util::RunBabelBlock(babel, stop);
  Check(reply.exit_code == 0 && reply.formatted_result.find("42") != std::string::npos,
        "Babel output");
  auto hook = util::RunHooks({{"local", "pre_tool", exe + " hook", false, 4}}, "pre_tool",
                             {{"tool", "test"}});
  Check(hook.blocked && hook.message.find("stopped") != std::string::npos,
        "blocking hook and JSON stdin");
  llm::RunManager manager([] {});
  auto& tools = manager.Tools();
  llm::ToolContext ctx{nullptr, "", file, folder, [] { return false; }};
  auto run = tools.Execute("run_command", Json{{"command", exe + " probe"}}.dump(), ctx);
  Check(!run.is_error && run.content.find("process marker") != std::string::npos,
        "command cwd and pipes");
#ifdef _WIN32
  auto isolated = ctx;
  isolated.sandbox_mode = "workspace-offline";
  auto denied = tools.Execute("run_command", Json{{"command", exe + " probe"}}.dump(), isolated);
  Check(denied.is_error && denied.content.find("bubblewrap") != std::string::npos,
        "sandbox fallback");
#endif
  auto write = tools.Execute("write_file", R"({"path":"note.txt","content":"first"})", ctx);
  Check(!write.is_error && !write.checkpoint_id.empty(), "checkpoint created");
  auto edit = tools.Execute(
      "edit_file", R"({"path":"note.txt","old_string":"first","new_string":"second"})", ctx);
  Check(!edit.is_error && !edit.checkpoint_id.empty(), "checkpoint on edit");
  auto revert = util::RevertFileCheckpoint(file, folder, edit.checkpoint_id, false);
  auto read = tools.Execute("read_file", R"({"path":"note.txt"})", ctx);
  Check(revert.status == util::RevertResult::Status::Ok &&
            read.content.find("first") != std::string::npos,
        "revert edited file");
  auto& bg = manager.BgProcesses();
  auto id = bg.Start(folder, exe + " sleep", "none");
  llm::BgProcessInfo info;
  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < 3000 && bg.GetStatus(id, info) && info.output.empty())
    QThread::msleep(25);
  Check(info.running && info.output.find("process marker") != std::string::npos,
        "background output");
  Check(bg.Stop(id) && bg.GetStatus(id, info) && !info.running && timer.elapsed() < 6500,
        "stop process tree");
  llm::GlobalConfig config;
  config.mcp_servers.push_back({"demo", {{"COMMAND", exe + " mcp"}, {"TIMEOUT", "5"}}, {}});
  std::vector<std::string> errors;
  manager.SyncMcpTools(config, &errors);
  Check(errors.empty(), "stdio MCP discovery");
  auto worker = std::async(std::launch::async, [&] {
    return tools.Execute("mcp__demo__echo", R"({"value":"echo-confirmed"})", ctx);
  });
  auto result = worker.get();
  Check(!result.is_error && result.content.find("echo-confirmed") != std::string::npos,
        "MCP call across threads");
  manager.SyncMcpTools({});
  Check(tools.Execute("mcp__demo__echo", "{}", ctx).is_error, "MCP shutdown");
  return 0;
}
