#include "window.hpp"
#include "request.hpp"
#include <QtTest/QTest>
#include <QTcpServer>
#include <QTcpSocket>

using namespace desktop;
namespace {
void Check(bool ok, const char* message) {
  if (!ok) qFatal("%s", message);
}
void Click(QWidget* widget, S id, bool process = true) {
  for (auto* b : widget->findChildren<QPushButton*>()) {
    if (b->property("testId").toString() == id && b->isVisible() && b->isEnabled()) {
      QTest::mouseClick(b, Qt::LeftButton);
      if (process) QCoreApplication::processEvents();
      return;
    }
  }
  qFatal("Button not available: %s", qPrintable(id));
}
void Capture(QWidget* widget, S name) {
  auto dir = qEnvironmentVariable("ORGNESS_CAPTURE_DIR");
  if (dir.isEmpty()) return;
  QTest::qWait(60);
  Check(widget->grab().save(QDir(dir).filePath(name + ".png")), "Could not save screenshot");
}
const QByteArray initial = R"(#+TITLE: Офлайн-редактор
* SYSTEM Требования
:PROPERTIES:
:ID: sys
:END:
Отвечай кратко. Приложение должно работать без сети.
** USER Хранение документов
:PROPERTIES:
:ID: start
:END:
Как сохранить историю правок и открыть документ в другом редакторе?
** ASSISTANT История изменений
:PROPERTIES:
:ID: reply
:END:
Храни основной текст в Org. Для отката изменений записывай снимок перед каждой операцией. На диск достаточно записать последнюю версию.

#+begin_src cpp
auto before = Snapshot();
ApplyChanges(document);
history.PushUndo(before);
#+end_src
*** USER Синхронизация
:PROPERTIES:
:ID: sync
:THREAD: new
:END:
Как обнаружить внешние правки?
*** USER Формат данных
:PROPERTIES:
:ID: format
:THREAD: new
:END:
Нужен ли отдельный индекс для каждой ветки?
*** USER Отмена правок
:PROPERTIES:
:ID: undo
:THREAD: new
:END:
Как ограничить размер истории, если в файле много веток?
)";
void TestApi(Window& w) {
  QTcpServer server;
  Check(server.listen(QHostAddress::LocalHost, 0), "loopback listen");
  auto url = "http://127.0.0.1:" + S::number(server.serverPort()) + "/v1";
  QTimer::singleShot(0, &w, [&] {
    auto* settings = QApplication::activeModalWidget();
    Check(settings != nullptr, "open settings");
    QTimer::singleShot(0, settings, [&] {
      auto* dialog = QApplication::activeModalWidget();
      dialog->findChild<QComboBox*>("protocol")->setCurrentIndex(2);
      dialog->findChild<QLineEdit*>("name")->setText("local");
      dialog->findChild<QLineEdit*>("model")->setText("local-test");
      dialog->findChild<QLineEdit*>("url")->setText(url);
      Click(dialog, "saveProfile");
    });
    Click(settings, "add");
    Click(settings, "apply");
  });
  w.SettingsPage(1);
  auto cfg = w.profiles.Resolve(w.session);
  Check(cfg.Ok() && Q(cfg.config.base_url) == url && cfg.config.model == "local-test",
        "API settings applied");
  QByteArray received;
  int requests = 0;
  QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
    auto* socket = server.nextPendingConnection();
    ++requests;
    received.clear();
    QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket] {
      received += socket->readAll();
      if (!received.contains("\r\n\r\n") || !received.endsWith('}')) return;
      if (requests == 2) {
        QTimer::singleShot(120, &w, [&w] { w.CancelRun(); });
        return;
      }
      if (requests == 3) {
        socket->write(
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "event: content_block_delta\ndata: "
            "{\"delta\":{\"type\":\"text_delta\",\"text\":\"Краткое содержание\"}}\n\n"
            "event: message_stop\ndata: {}\n\n");
        socket->disconnectFromHost();
        return;
      }
      socket->write(
          "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
          "data: {\"choices\":[{\"delta\":{\"content\":\"Ответ "
          "сервера\"},\"finish_reason\":\"stop\"}]}\n\n"
          "data: [DONE]\n\n");
      socket->disconnectFromHost();
    });
  });
  auto confirm = [&](bool compact = false) {
    QTimer::singleShot(0, &w, [&] {
      auto* dialog = QApplication::activeModalWidget();
      auto* text = dialog->findChild<QPlainTextEdit*>("transcript");
      Check(text && text->toPlainText().contains("Отмена правок"), "preview selected branch");
      dialog->findChild<QCheckBox*>()->click();
      Check(text->toPlainText().contains("local-test"), "API JSON preview");
      Click(dialog, "confirmSend");
    });
    w.RequestTurn(true, compact);
    Check(QTest::qWaitFor([&] { return !w.Busy(); }, 8000), "finish background request");
  };
  auto count = w.session.doc.nodes.size();
  confirm();
  Check(requests == 1 && received.startsWith("POST /v1/chat/completions") &&
            received.contains("local-test") && !received.contains("отдельный индекс"),
        "only selected context posted");
  Check(w.session.doc.nodes.size() == count + 1 && w.session.Node()->kind == Kind::Assistant &&
            Q(w.session.Node()->body).contains("Ответ сервера"),
        "SSE response appended");
  w.Select("undo");
  auto before = w.session.doc.raw_source;
  confirm();
  Check(requests == 2 && w.session.doc.raw_source == before,
        "cancel pending request without mutation");
  w.profiles.items[0].provider = 0;
  confirm(true);
  Check(requests == 3 && received.startsWith("POST /v1/messages") &&
            w.session.Node()->kind == Kind::Summary,
        "Anthropic summary");
  auto compacted = Transcript(w.session.Context());
  Check(compacted.contains("Краткое содержание") && !compacted.contains("размер истории"),
        "summary replaces history");
  w.profiles.items[0].provider = 2;
}
}  // namespace
int main(int argc, char** argv) {
  QApplication app(argc, argv);
  app.setStyle("Fusion");
  QStandardPaths::setTestModeEnabled(true);
  QTemporaryDir tmp;
  Check(tmp.isValid(), "temporary dir");
  auto path = tmp.filePath("Архитектура.org");
  QFile file(path);
  Check(file.open(QIODevice::WriteOnly), "fixture");
  auto bytes = initial;
  bytes.replace("\n", "\r\n");
  bytes.prepend("\xef\xbb\xbf");
  Check(file.write(bytes) == bytes.size(), "write complete fixture");
  file.close();
  QSettings store(tmp.filePath("local.ini"), QSettings::IniFormat);
  store.setValue("folder", tmp.path());
  Window window(store);
  QTimer watchdog;
  watchdog.setSingleShot(true);
  QObject::connect(&watchdog, &QTimer::timeout, &app, [&] {
    auto* modal = app.activeModalWidget();
    if (modal) qCritical() << modal->windowTitle();
    qFatal("Window workflow timed out at node %s", window.session.current.c_str());
  });
  watchdog.start(18000);
  window.show();
  window.resize(1460, 900);
  QTest::qWait(40);
  Check(window.Open(path), "open");
  Check(window.session.current == "undo", "open last turn");
  window.Select("sync");
  window.Select("format", true);
  window.Select("undo", true);
  Check(window.session.tabs.size() == 3, "tabs");
  QTimer::singleShot(0, &window, [&] {
    auto* picker = app.activeModalWidget();
    auto* filter = picker->findChild<QLineEdit*>("sessionFilter");
    filter->setText("no_such_session");
    Check(picker->findChild<QListWidget*>()->currentRow() == -1, "empty session filter");
    filter->setText("Архитектура");
    Click(picker, "loadSession");
  });
  Click(&window, "sessions");
  Check(window.SideVisible(0) && window.SideVisible(1), "wide layout");
  auto* edit = window.findChild<QPlainTextEdit*>("editor");
  Check(edit && edit->isVisible() && edit->toPlainText().contains("размер истории"),
        "selected editor");
  Capture(&window, "reading");
  window.activateWindow();
  Check(QTest::qWaitForWindowActive(&window), "reactivate before language shortcut");
  auto original = window.session.doc.raw_source;
  QTest::keyClick(&window, Qt::Key_T, Qt::AltModifier);
  Check(store.value("english").toBool() && edit->placeholderText() == "Write a message…" &&
            original == window.session.doc.raw_source,
        "language switch must preserve document");
  QTest::keyClick(&window, Qt::Key_T, Qt::AltModifier);
  Check(!store.value("english").toBool() && edit->placeholderText() == "Введите сообщение…",
        "restore language");
  QTimer::singleShot(80, &window, [&] {
    auto* dialog = app.activeModalWidget();
    Capture(dialog, "settings");
    Click(dialog, "cancel");
  });
  Click(&window, "settings");
  QTimer::singleShot(60, &window, [&] {
    auto* dialog = app.activeModalWidget();
    auto* tools = dialog->findChild<QCheckBox*>("tools");
    Check(tools && tools->isVisible() && !tools->isChecked(), "API tools require opt-in");
    tools->click();
    Capture(dialog, "permissions");
    Click(dialog, "cancel");
  });
  window.SettingsPage(5);
  Check(!store.value("tools", false).toBool(), "discard tool permission change");
  edit->moveCursor(QTextCursor::End);
  edit->insertPlainText(" Уточни для Windows.");
  Click(&window, "org");
  auto* source = window.findChild<QPlainTextEdit*>("source");
  Check(source->isVisible() && source->toPlainText().contains("Уточни для Windows."),
        "draft transfer");
  Check(source->find("Отмена правок"), "select heading in Org");
  source->moveCursor(QTextCursor::End);
  source->insertPlainText("\nЕщё строка.\n");
  Click(&window, "theme");
  Capture(&window, "source");
  Click(&window, "reading");
  Check(edit->toPlainText().contains("Ещё строка."), "raw edit applied");
  Click(&window, "save");
  Check(!window.session.Dirty() && file.open(QIODevice::ReadOnly), "saved");
  auto saved = file.readAll();
  file.close();
  Check(saved.startsWith("\xef\xbb\xbf") && saved.contains("\r\n") && saved.contains("Ещё строка."),
        "BOM + CRLF");
  auto* search = window.findChild<QLineEdit*>("search");
  search->setText("Синхронизация");
  QTest::keyClick(search, Qt::Key_Return);
  Check(window.session.current == "sync", "sparse navigation");
  search->clear();
  window.Select("undo");
  window.resize(650, 570);
  QTest::qWait(30);
  Check(!window.SideVisible(0) && !window.SideVisible(1), "narrow layout");
  Capture(&window, "compact");
  Click(&window, "context");
  Check(window.SideVisible(1), "context drawer");
  Click(&window, "hideContext");
  Check(!window.SideVisible(1), "close drawer");
  window.resize(1420, 860);
  QTest::qWait(30);
  TestApi(window);
  Click(&window, "inspect2");
  window.Select("sync");
  Click(&window, "mark");
  window.Select("format");
  Click(&window, "mark");
  Click(&window, "merge");
  Check(window.session.Node()->kind == Kind::Merge && window.session.marks.empty(), "merge");
  auto merged = Transcript(window.session.Context());
  Check(merged.contains("внешние правки") && merged.contains("отдельный индекс") &&
            merged.count("другом редакторе") == 1,
        "merged context");
  auto before = window.session.doc.raw_source;
  Click(&window, "branch");
  Check(window.session.Node()->kind == Kind::User, "new branch");
  window.activateWindow();
  Check(QTest::qWaitForWindowActive(&window), "reactivate editor after request");
  edit->setFocus();
  QTest::keyClick(edit, Qt::Key_Z, Qt::AltModifier);
  Check(window.session.history.CanRedo(), "undo shortcut");
  Check(window.session.doc.raw_source == before, "undo branch");
  Check(window.SaveFile(), "write merged document");
  Click(&window, "org");
  Check(source->find("Краткое содержание") || source->toPlainText().contains("Краткое содержание"),
        "saved summary");
  source->moveCursor(QTextCursor::Start);
  Check(source->find("Как обнаружить"), "jump from raw text");
  window.Flush();
  Check(window.session.current == "sync", "caret tracks active branch");
  auto tabs = window.session.tabs;
  Check(window.close(), "close");
  QSettings again(store.fileName(), QSettings::IniFormat);
  Window reopened(again);
  reopened.show();
  reopened.resize(1420, 860);
  Check(reopened.Open(path) && reopened.session.doc.raw_source == before,
        "reopen persisted document");
  Check(reopened.session.tabs == tabs && reopened.session.current == "sync",
        "restore active session tabs");
  QTimer::singleShot(0, &reopened, [&] {
    auto* picker = app.activeModalWidget();
    QTimer::singleShot(0, &reopened, [&] {
      auto* create = app.activeModalWidget();
      Check(create && create->findChild<QLineEdit*>("sessionTitle"), "open template picker");
      create->findChild<QLineEdit*>("sessionTitle")->setText("New workspace");
      Click(create, "createSession");
    });
    Click(picker, "newTemplate", false);
  });
  Click(&reopened, "sessions");
  Check(reopened.session.filename != path &&
            reopened.session.doc.raw_source.find("New workspace") != Id::npos,
        "create session from template");
  QTimer::singleShot(0, &reopened, [&] {
    auto* picker = app.activeModalWidget();
    QTimer::singleShot(0, &reopened, [&] {
      auto* search = app.activeModalWidget();
      Check(search && search->findChild<QLineEdit*>("across"), "open session search");
      search->findChild<QLineEdit*>("across")->setText("Как обнаружить");
      Click(search, "find");
      Check(search->findChild<QListWidget*>()->count() > 0, "cross-session result");
      Click(search, "openHit");
    });
    Click(picker, "findInSessions", false);
  });
  Click(&reopened, "sessions");
  Check(reopened.session.filename == path && reopened.session.current == "sync",
        "cross-session navigation");
  auto* raw = reopened.findChild<QPlainTextEdit*>("source");
  raw->moveCursor(QTextCursor::End);
  raw->insertPlainText("Локальная версия");
  Check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "external editor");
  file.write("external");
  file.close();
  QTimer::singleShot(0, &reopened, [&] {
    auto* conflict = qobject_cast<QMessageBox*>(app.activeModalWidget());
    Check(conflict != nullptr, "conflict dialog");
    conflict->reject();
  });
  Check(!reopened.SaveFile() && file.open(QIODevice::ReadOnly) && file.readAll() == "external" &&
            reopened.session.Dirty() &&
            reopened.session.doc.raw_source.ends_with("Локальная версия"),
        "preserve both versions on conflict");
  Check(again.value("light").toBool() &&
            reopened.findChild<QPlainTextEdit*>("source")->isVisible() &&
            reopened.profiles.fallback == "local",
        "restore theme, mode and profile");
  return 0;
}
