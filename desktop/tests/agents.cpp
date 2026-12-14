#include "agent.hpp"
#include "llm/runner.hpp"
#include <iostream>

using namespace desktop;
namespace {
// Run as the child process so this exercises real argument and pipe handling.
int Child(const std::string& command, int argc, char** argv) {
  std::string line;
  if (command == "-p") {
    if (argc != 6 || std::string(argv[4]) != "--tools" || *argv[5]) return 10;
    std::getline(std::cin, line);
    if (line != "test input") return 11;
    std::cout << "Answer\n";
    return 0;
  }
  bool acp = command == "acp";
  if (!acp && command != "app-server") return 12;
  while (std::getline(std::cin, line)) {
    auto obj = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
    const auto method = obj["method"].toString();
    if (method == "initialize") std::cout << R"({"id":1,"result":{}})" << std::endl;
    if (method == "thread/start" && !acp) {
      if (obj["params"].toObject()["sandbox"] != "read-only") return 13;
      std::cout << R"({"id":2,"result":{"thread":{"id":"branch"}}})" << std::endl;
    }
    if (method == "session/new" && acp)
      std::cout << R"({"id":2,"result":{"sessionId":"branch"}})" << std::endl;
    if (method == (acp ? "session/prompt" : "turn/start")) {
      auto params = obj["params"].toObject();
      if (params[acp ? "sessionId" : "threadId"] != "branch" ||
          params[acp ? "prompt" : "input"].toArray().at(0).toObject()["text"] != "test input")
        return 14;
      if (acp) {
        std::cout << R"({"method":"session/request_permission","params":{},"id":18})" << std::endl;
        if (!std::getline(std::cin, line) || line.find("cancelled") == Id::npos) return 15;
        std::cout
            << R"({"method":"session/update","params":{"update":{"sessionUpdate":"agent_message_chunk","content":{"text":"Answer"}}}})"
            << std::endl;
        std::cout << R"({"id":3,"result":{"stopReason":"end_turn"}})" << std::endl;
      } else {
        std::cout << R"({"id":3,"result":{"turn":{"id":"t"}}})" << std::endl;
        std::cout << R"({"method":"item/agentMessage/delta","params":{"delta":"Answer"}})"
                  << std::endl;
        std::cout << R"({"method":"turn/completed","params":{"turn":{"status":"completed"}}})"
                  << std::endl;
      }
      return 0;
    }
  }
  return 16;
}
}  // namespace
int main(int argc, char** argv) {
  if (argc > 1) return Child(argv[1], argc, argv);
  QCoreApplication app(argc, argv);
  QTemporaryDir tmp;
  if (!tmp.isValid()) return 1;
  llm::RunManager manager([] {});
  for (int agent = 0; agent < 3; agent++) {
    Launch cmd{agent, app.applicationFilePath(), tmp.path(), "test input"};
    llm::RunRequest request;
    request.target_node_id = "user";
    request.assistant_node_id = "agent-reply";
    request.generate_title = false;
    request.disable_tools = true;
    request.provider_override = [cmd](llm::WireProtocol) {
      return std::make_unique<CliProvider>(cmd);
    };
    if (!manager.StartRun(std::move(request))) return 2;
    QElapsedTimer timer;
    timer.start();
    bool answered = false;
    while (manager.ActiveCount() && timer.elapsed() < 8000) {
      for (auto& update : manager.DrainUpdates()) {
        if (!update.final_state) continue;
        const auto& result = *update.final_state;
        answered = result.status == org::NodeStatus::Done && Q(result.text).trimmed() == "Answer";
        if (!answered) qCritical() << commands[agent] << Q(result.error) << Q(result.text);
      }
      QThread::msleep(5);
    }
    if (!answered) return 3;
  }
  return 0;
}
