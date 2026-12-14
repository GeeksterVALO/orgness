#pragma once
#include "preferences.hpp"
#include "llm/provider.hpp"

namespace desktop {
using Output = std::function<void(S)>;
struct Result {
  S text, error, thinking;
};
struct Launch {
  int agent = -1;
  S executable, folder, input;
};
inline S Transcript(const llm::ContextResult& context) {
  S text;
  if (!context.system_prompt.empty()) text = "SYSTEM\n" + Q(context.system_prompt) + "\n\n";
  for (const auto& m : context.messages) {
    text += m.role == llm::Role::User        ? "USER\n"
            : m.role == llm::Role::Assistant ? "ASSISTANT\n"
                                             : "TOOL\n";
    text += Q(m.text) + "\n\n";
  }
  return text;
}

// One isolated request per Org turn. Orgness owns the branch history.
class AgentTurn {
 public:
  AgentTurn(Launch request, const std::atomic_bool& stop, Output output)
      : AgentTurn(std::move(request), [&stop] { return stop.load(); }, std::move(output)) {}
  AgentTurn(Launch request, std::function<bool()> stop, Output output)
      : req_(std::move(request)), stop_(stop), output_(std::move(output)), acp_(req_.agent == 2) {}
  Result Run() {
    if (!QFileInfo(req_.executable).isAbsolute() || !QFileInfo(req_.executable).isExecutable())
      return {{}, Ui("Исполняемый файл недоступен"), {}};
    proc_.setWorkingDirectory(req_.folder);
    QStringList args;
    if (req_.agent == 0)
      args = {"app-server"};
    else if (req_.agent == 1)
      args = {"-p", "--output-format", "text", "--tools", ""};
    else
      args = {"acp"};
    proc_.setStandardErrorFile(QProcess::nullDevice());
    proc_.start(req_.executable, args);
    if (!proc_.waitForStarted(5000)) return {{}, proc_.errorString(), {}};
    if (req_.agent == 1) {
      proc_.write(req_.input.toUtf8());
      proc_.closeWriteChannel();
    } else {
      QJsonObject client{{"name", "orgness"}, {"version", "0.1.0"}};
      if (acp_)
        Call(1, "initialize",
             {{"protocolVersion", 1},
              {"clientCapabilities", QJsonObject{}},
              {"clientInfo", client}});
      else
        Call(1, "initialize", {{"clientInfo", client}, {"capabilities", QJsonObject{}}});
    }
    QElapsedTimer timer;
    timer.start();
    while (!done_ && !stop_() && timer.elapsed() < 600000) {
      proc_.waitForReadyRead(80);
      buffer_.append(proc_.readAllStandardOutput());
      if (buffer_.size() > 16 * 1024 * 1024) {
        result_.error = Ui("Превышен размер ответа");
        break;
      }
      if (req_.agent != 1) {
        while (!done_) {
          auto nl = buffer_.indexOf('\n');
          if (nl < 0) break;
          auto line = buffer_.left(nl);
          buffer_.remove(0, nl + 1);
          Handle(QJsonDocument::fromJson(line).object());
        }
      }
      if (proc_.state() == QProcess::NotRunning) {
        if (req_.agent == 1 && proc_.exitStatus() == QProcess::NormalExit &&
            proc_.exitCode() == 0) {
          result_.text = S::fromUtf8(buffer_).trimmed();
          done_ = true;
        }
        break;
      }
    }
    if (proc_.state() != QProcess::NotRunning) {
      proc_.closeWriteChannel();
      if (!proc_.waitForFinished(350)) {
        proc_.kill();
        proc_.waitForFinished(1500);
      }
    }
    if (stop_())
      result_.error = Ui("Отменено");
    else if (result_.error.isEmpty() && (!done_ || result_.text.trimmed().isEmpty()))
      result_.error =
          Ui("Агент не завершил ответ. Проверьте версию и вход в ") + agents[req_.agent] + ".";
    return result_;
  }

 private:
  Launch req_;
  std::function<bool()> stop_;
  Output output_;
  bool acp_, done_ = false;
  QProcess proc_;
  QByteArray buffer_;
  Result result_;
  void Write(QJsonObject message) {
    if (acp_) message["jsonrpc"] = "2.0";
    proc_.write(QJsonDocument(message).toJson(QJsonDocument::Compact) + "\n");
  }
  void Call(int id, S method, QJsonObject params) {
    Write({{"id", id}, {"method", method}, {"params", params}});
  }
  void Handle(const QJsonObject& msg) {
    auto id = msg.value("id");
    const auto method = msg.value("method").toString();
    const auto args = msg.value("params").toObject();
    const auto result = msg.value("result").toObject();
    if (!method.isEmpty() && !id.isUndefined()) {
      // The desktop transcript doesn't grant permissions or implement client tools.
      if (method == "session/request_permission")
        Write({{"id", id},
               {"result", QJsonObject{{"outcome", QJsonObject{{"outcome", "cancelled"}}}}}});
      else
        Write(
            {{"id", id},
             {"error", QJsonObject{{"code", -32601}, {"message", "Unsupported client request"}}}});
      return;
    }
    if (msg.value("error").isObject()) {
      result_.error = msg.value("error").toObject().value("message").toString().left(450);
      done_ = true;
      return;
    }
    if (id.toInt() == 1 && msg.contains("result")) {
      if (acp_)
        Call(2, "session/new", {{"cwd", req_.folder}, {"mcpServers", QJsonArray{}}});
      else {
        Write({{"method", "initialized"}, {"params", QJsonObject{}}});
        Call(2, "thread/start",
             {{"cwd", req_.folder},
              {"approvalPolicy", "never"},
              {"sandbox", "read-only"},
              {"ephemeral", true}});
      }
    } else if (id.toInt() == 2 && msg.contains("result")) {
      auto token = acp_ ? result.value("sessionId") : result.value("thread").toObject().value("id");
      if (token.toString().isEmpty()) {
        result_.error = Ui("Нет идентификатора сессии");
        done_ = true;
        return;
      }
      QJsonArray prompt{QJsonObject{{"type", "text"}, {"text", req_.input}}};
      if (acp_)
        Call(3, "session/prompt", {{"sessionId", token}, {"prompt", prompt}});
      else
        Call(3, "turn/start", {{"threadId", token}, {"input", prompt}});
    } else if (acp_ && id.toInt() == 3) {
      done_ = true;
      if (result.value("stopReason").toString() != "end_turn")
        result_.error = Ui("Antigravity прервал запрос.");
    } else if (method == "turn/completed") {
      done_ = true;
      if (args.value("turn").toObject().value("status").toString() != "completed")
        result_.error = Ui("Codex не завершил запрос. Проверьте вход или ограничения доступа.");
    } else {
      S delta;
      if (method == "item/agentMessage/delta") delta = args.value("delta").toString();
      if (method == "session/update") {
        auto update = args.value("update").toObject();
        if (update.value("sessionUpdate").toString() == "agent_message_chunk")
          delta = update.value("content").toObject().value("text").toString();
      }
      if (!delta.isEmpty()) {
        result_.text += delta;
        output_(delta);
      }
    }
  }
};
class CliProvider final : public llm::LlmProvider {
 public:
  explicit CliProvider(Launch launch) : launch_(std::move(launch)) {}
  llm::TurnResult StreamTurn(const llm::ResolvedConfig&, std::string_view, std::string_view,
                             const std::vector<llm::Message>&, const std::vector<llm::ToolSpec>&,
                             const std::function<bool()>& cancelled,
                             const std::function<void(const llm::StreamEvent&)>& event) override {
    auto output = AgentTurn(launch_, cancelled, [&](S text) {
                    llm::StreamEvent update;
                    update.kind = llm::StreamEvent::Kind::TextDelta;
                    update.text = text.toStdString();
                    if (event) event(update);
                  }).Run();
    llm::TurnResult result;
    result.text = output.text.toStdString();
    result.error = output.error.toStdString();
    if (cancelled())
      result.stop_reason = llm::StopReason::Cancelled;
    else if (!result.error.empty())
      result.stop_reason = llm::StopReason::Error;
    return result;
  }

 private:
  Launch launch_;
};
}  // namespace desktop
