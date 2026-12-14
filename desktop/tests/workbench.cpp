#include "window.hpp"
#include <QMediaPlayer>
#include <QVideoFrame>
#include <QVideoSink>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest/QTest>
#include <nlohmann/json.hpp>

using namespace desktop;
namespace {
using Json = nlohmann::json;
void Check(bool ok, const char* message) {
  if (!ok) qFatal("%s", message);
}

void CheckVideo(Window& w, const QTemporaryDir& tmp) {
  const auto source = qEnvironmentVariable("ORGNESS_TEST_VIDEO");
  if (source.isEmpty()) return;
  auto file = "clip." + QFileInfo(source).suffix();
  Check(QFile::copy(source, tmp.filePath(file)), "video fixture");
  w.session.NewTurn(true);
  w.session.Edit("[[file:" + file + "]]", false);
  w.Refresh();
  QTimer::singleShot(0, &w, [&] {
    auto* box = qobject_cast<QDialog*>(QApplication::activeModalWidget());
    auto* player = box ? box->findChild<QMediaPlayer*>() : nullptr;
    Check(player != nullptr, "video link player");
    bool ready = QTest::qWaitFor([&] {
      return player->videoSink() && player->videoSink()->videoFrame().isValid();
    }, 5000);
    if (!ready) qFatal("Video frame unavailable: %s", qPrintable(player->errorString()));
    for (auto* b : box->findChildren<QPushButton*>()) {
      if (b->property("testId") == "play") b->click();
    }
    Check(QTest::qWaitFor([&] { return player->playbackState() == QMediaPlayer::PausedState; }),
          "pause video");
    box->accept();
  });
  for (auto* b : w.findChildren<QPushButton*>()) {
    if (b->isVisible() && b->property("testId") == "media" && b->text() == file) {
      b->click();
      return;
    }
  }
  qFatal("Video link missing");
}

struct Provider {
  QTcpServer server;
  int turns = 0;
  int titles = 0;
  bool child = false;
  bool plan = false;
  S Url() const { return "http://127.0.0.1:" + S::number(server.serverPort()) + "/v1"; }
  Provider() {
    Check(server.listen(QHostAddress::LocalHost, 0), "loopback");
    QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
      auto* socket = server.nextPendingConnection();
      QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
        QByteArray data = socket->property("request").toByteArray() + socket->readAll();
        socket->setProperty("request", data);
        auto start = data.indexOf("\r\n\r\n");
        if (start < 0 || !data.endsWith('}')) return;
        auto body = Json::parse(data.mid(start + 4).toStdString());
        auto reply = Reply(body);
        socket->write(
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: "
            "close\r\n\r\ndata: ");
        socket->write(QByteArray::fromStdString(reply.dump()));
        socket->write("\n\ndata: [DONE]\n\n");
        socket->disconnectFromHost();
      });
    });
  }
  Json Reply(const Json& body) {
    auto history = body.at("messages").dump();
    if (!body.contains("tools") && history.find("Generate a concise") != Id::npos) {
      ++titles;
      return Json::parse(
          R"({"choices":[{"delta":{"content":"Review of results"},"finish_reason":"stop"}]})");
    }
    Check(body.contains("tools"), "API request is missing tools");
    auto tools = body.at("tools").dump();
    auto hasWrite = tools.find("\"write_file\"") != Id::npos;
    Json delta;
    auto tool = [&](Id name, Json arguments) {
      Json fn = {{"name", name}, {"arguments", arguments.dump()}};
      delta["tool_calls"] = Json::array({{{"id", "tool" + std::to_string(turns)},
                                          {"type", "function"},
                                          {"index", 0},
                                          {"function", fn}}});
    };
    if (history.find("focused subagent") != Id::npos) {
      Check(!hasWrite, "read-only child has write access");
      child = true;
      delta["content"] = "reviewed";
    } else if (plan) {
      ++turns;
      Check(!hasWrite, "plan offers write_file");
      delta["content"] = "scheduled reply";
    } else {
      Check(hasWrite, "tools missing");
      switch (++turns) {
        case 1:
          Check(history.find("image_url") != Id::npos, "selected image missing");
          tool("write_file", {{"path", "out.txt"}, {"content", "checked"}});
          break;
        case 2:
          tool("ask_question", {{"question", "Which version?"}});
          break;
        case 3:
          Check(history.find("stable") != Id::npos, "answer missing");
          tool("org_add_todo", {{"title", "Inspect result"}});
          break;
        case 4:
          tool("invoke_subagent", {{"role", "reviewer"}, {"prompt", "Review completed work"}});
          break;
        default:
          Check(history.find("reviewed") != Id::npos, "child answer missing");
          delta["content"] =
              "complete\n| Item | Value |\n|------+-------|\n| Count | 42 |\n$$\\frac{3}{2}$$";
      }
    }
    Json choice = {{"index", 0},
                   {"delta", delta},
                   {"finish_reason", delta.contains("content") ? "stop" : "tool_calls"}};
    return {{"choices", Json::array({choice})}};
  }
};
}  // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  QStandardPaths::setTestModeEnabled(true);
  QTemporaryDir tmp;
  Check(tmp.isValid(), "temporary directory");
  QSettings store(tmp.filePath("local.ini"), QSettings::IniFormat);
  store.setValue("tools", true);
  store.setValue("media", true);
  store.setValue("autoTitle", true);
  store.setValue("folder", tmp.path());
  Provider mock;
  Window w(store);
  w.profiles.items.append(Profile{"local", "demo-model", mock.Url(), 2, false});
  w.profiles.fallback = "local";
  w.profiles.agent = -1;
  w.session.Reset();
  w.session.Edit("Review this\n#+begin_src python\nprint(6 * 7)\n#+end_src\n", false);
  Check(w.session.Save(tmp.filePath("demo.org")).status == org::SaveStatus::Ok, "save");
  w.show();
  w.resize(1430, 900);
  w.Refresh();
  bool approved = false, answered = false;
  QTimer driver;
  QObject::connect(&driver, &QTimer::timeout, &app, [&] {
    auto* box = app.activeModalWidget();
    if (!box) return;
    if (auto* message = qobject_cast<QMessageBox*>(box))
      qFatal("Unexpected dialog: %s", qPrintable(message->text()));
    for (auto* b : box->findChildren<QPushButton*>()) {
      auto id = b->property("testId").toString();
      if (id == "confirmSend") {
        auto* json = box->findChild<QCheckBox*>("json");
        json->setChecked(true);
        Check(box->findChild<QPlainTextEdit*>("transcript")->toPlainText().contains("\"tools\""),
              "preview missing tools");
      }
      if (id == "allowOnce")
        approved = true;
      else if (id == "answer") {
        box->findChild<QLineEdit*>("answer")->setText("stable");
        answered = true;
      } else if (id != "confirmSend" && id != "confirmBabel")
        continue;
      b->click();
      return;
    }
  });
  driver.start(25);
  QTimer::singleShot(21000, &w, [&] {
    auto* box = app.activeModalWidget();
    qFatal("Timed out at turn %d in %s", mock.turns,
           box ? qPrintable(box->windowTitle()) : "main window");
  });
  w.RunBlock();
  Check(w.session.RawBody().contains("42"), "Babel result not inserted");
  QImage png(16, 16, QImage::Format_RGB32);
  png.fill(Qt::blue);
  app.clipboard()->setImage(png);
  w.Attach(true);
  Check(w.session.RawBody().contains("[[file:"), "clipboard link");
  w.RequestTurn(true);
  Check(QTest::qWaitFor([&] { return !w.Busy(); }, 12000), "agent loop timed out");
  QFile out(tmp.filePath("out.txt"));
  Check(mock.titles == 1 && w.session.Node()->title == "Review of results", "automatic title");
  Check(approved && answered && mock.child && mock.turns == 5, "tool calls incomplete");
  Check(out.open(QIODevice::ReadOnly) && out.readAll() == "checked", "approved file edit");
  auto& doc = w.session.doc;
  Check(
      doc.raw_source.find("Inspect result") != Id::npos && w.session.RawBody().contains("complete"),
      "tool history");
  auto* table = w.findChild<QTableWidget*>("orgTable");
  Check(table && table->rowCount() == 2 && table->item(1, 1)->text() == "42", "Org table");
  bool math = false;
  for (auto* box : w.findChildren<QPlainTextEdit*>()) {
    if (!box->isVisible() || !box->isReadOnly()) continue;
    auto value = box->toPlainText();
    if (value.contains('3') && value.contains('2') && value.count('\n') >= 2 &&
        !value.contains("frac"))
      math = true;
  }
  Check(math, "2D LaTeX display");
  bool hasCall = false;
  for (auto* label : w.findChildren<QLabel*>())
    if (label->text() == "write_file" && label->isVisible()) hasCall = true;
  Check(hasCall, "inspector shows tool calls");
  auto captures = qEnvironmentVariable("ORGNESS_CAPTURE_DIR");
  if (!captures.isEmpty()) {
    QTest::qWait(100);
    Check(w.grab().save(QDir(captures).filePath("tools.png")), "screenshot");
  }
  CheckVideo(w, tmp);
  mock.plan = true;
  w.TogglePlan();
  auto schedule = [&] {
    w.session.NewTurn(true);
    w.session.Edit("Send once", false);
    auto past = org::MakeLocalTimestamp(std::chrono::system_clock::now() - std::chrono::minutes(2),
                                        true, true);
    org::SetNodeScheduled(doc, w.session.current, past);
    w.Refresh();
    Check(w.SaveFile(), "save schedule");
    w.Arm();
  };
  schedule();
  Check(w.TriggerDue(), "due run missed");
  Check(QTest::qWaitFor([&] { return !w.Busy(); }, 4000), "schedule timeout");
  Check(!w.TriggerDue() && mock.turns == 6 && doc.raw_source.find("scheduled reply") != Id::npos,
        "duplicate run");
  Session copy;
  Check(copy.Open(w.session.filename).isEmpty() && copy.doc.raw_source == doc.raw_source,
        "schedule not persisted");
  schedule();
  w.session.Edit("Changed", false);
  w.Refresh();
  Check(w.SaveFile(), "edit schedule");
  Check(!w.TriggerDue() && mock.turns == 6, "changed request sent without review");
  schedule();
  Check(w.TriggerDue(), "start before a draft");
  w.session.NewTurn(true);
  w.session.Edit("local draft", false);
  w.Refresh();
  Check(QTest::qWaitFor([&] { return !w.Busy(); }, 4000), "schedule during draft");
  Check(mock.turns == 7 && w.session.Dirty() && w.session.RawBody() == "local draft" &&
            copy.Open(w.session.filename).isEmpty() &&
            copy.doc.raw_source.find("local draft") == Id::npos,
        "scheduled run saved or replaced a concurrent draft");
  schedule();
  QFile other(w.session.filename);
  Check(other.open(QIODevice::WriteOnly | QIODevice::Truncate) && other.write("other") == 5,
        "external write");
  other.close();
  Check(!w.TriggerDue() && mock.turns == 7 && other.open(QIODevice::ReadOnly) &&
            other.readAll() == "other",
        "external edit lost");
  return 0;
}
