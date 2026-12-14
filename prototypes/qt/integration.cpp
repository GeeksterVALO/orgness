#include <QApplication>
#include <QPlainTextEdit>
#include <QTest>

#include "workspace.hpp"

namespace {
using namespace orgness::preview;

void Check(bool ok, const char* message) {
  if (!ok) qFatal("%s", message);
}

void Settle() {
  QApplication::processEvents();
  QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  QApplication::processEvents();
}

void Navigate(Workspace& window, NodeId id) {
  for (auto* button : window.findChildren<QPushButton*>()) {
    if (button->isVisible() && button->property("target") == QVariant(int(id))) {
      QTest::mouseClick(button, Qt::LeftButton);
      Settle();
      Check(window.Selected() == id, "Navigation lost target");
      return;
    }
  }
  qFatal("Missing navigation control for node %d", int(id));
}

void Exercise(Mode start) {
  Workspace window(start);
  window.resize(920, 660);
  window.show();
  window.activateWindow();
  Check(QTest::qWaitForWindowActive(&window), "Test window did not receive focus");
  Settle();
  Check(window.width() <= 920, "Layout overflows the compact window");
  Navigate(window, AnswerB);
  auto* edit = window.findChild<QPlainTextEdit*>("note");
  edit->setFocus();
  QTest::keyClicks(edit, "keep this draft");
  QTest::keyClick(edit, Qt::Key_3, Qt::ControlModifier);
  Settle();
  Check(window.CurrentMode() == Mode::Map, "Map shortcut did not work");
  Check(window.Selected() == AnswerB, "Selection changed between views");
  Navigate(window, Merge);
  Check(window.findChild<QPlainTextEdit*>("note")->toPlainText().isEmpty(),
        "Draft leaked to another node");
  Navigate(window, AnswerB);
  Check(window.findChild<QPlainTextEdit*>("note")->toPlainText() == "keep this draft",
        "Draft lost after navigating the graph");
  QTest::keyClick(&window, Qt::Key_F, Qt::ControlModifier);
  auto* search = window.findChild<QLineEdit*>();
  Check(search->hasFocus(), "Search shortcut did not focus the field");
  search->setText("ОБРАТНЫЙ");
  Settle();
  Check(window.Selected() == AnswerB, "Cyrillic search failed");
  search->setText("no match in session");
  QTest::keyClick(search, Qt::Key_Return);
  Settle();
  Check(window.Selected() == AnswerB, "Empty results displaced selection");
  search->setText("SQLite");
  Settle();
  Check(window.Selected() == AnswerA, "Search did not reveal first hit");
  QTest::keyClick(search, Qt::Key_Return);
  Settle();
  Check(window.Selected() == Result, "Search did not advance to the next hit");
  QTest::keyClick(search, Qt::Key_Escape);
  QTest::keyClick(&window, Qt::Key_2, Qt::ControlModifier);
  Settle();
  Check(search->text().isEmpty() && window.CurrentMode() == Mode::Thread,
        "Search reset or mode change failed");
  Navigate(window, AnswerA);
  QTest::keyClick(&window, Qt::Key_1, Qt::ControlModifier);
  Settle();
  Check(window.CurrentMode() == Mode::Outline, "Outline shortcut did not work");
  Navigate(window, Result);
}

}  // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  for (auto mode : {Mode::Outline, Mode::Thread, Mode::Map}) Exercise(mode);
}
