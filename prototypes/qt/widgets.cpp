#include "widgets.hpp"

#include <QApplication>
#include <QClipboard>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>

namespace orgness::preview {

Colors Theme(Mode mode) {
  switch (mode) {
    case Mode::Outline:
      return {"#16191e", "#1c2026", "#242a32", "#303740", "#e7ebf1", "#a0abbc",
              "#7adfc4", "#1c3836", "#83baff", "#7adfc4", "#e6b2ff"};
    case Mode::Thread:
      return {"#fbfaf7", "#ffffff", "#f0eee8", "#dfddd5", "#242a2a", "#646863",
              "#14604c", "#e1eee7", "#8b5026", "#14604c", "#75509b"};
    case Mode::Map:
      return {"#101321", "#181c2e", "#222840", "#323954", "#f2f1ff", "#a7b0cb",
              "#c3aeff", "#342c52", "#81c1ff", "#6ce3ce", "#c3aeff"};
  }
  return {};
}

QString Ink(const Colors& c, Role role) {
  if (role == Role::User) return c.user;
  return role == Role::Merge ? c.merge : c.reply;
}

QString Style(const Colors& c) {
  return QString(R"(
    QWidget { color: %1; font-family: "Open Sans", "DejaVu Sans"; font-size: 14px; }
    QWidget#window, QWidget#canvas, QScrollArea { background: %2; }
    QWidget#panel, QWidget#header, QWidget#status { background: %3; }
    QWidget#header { border-bottom: 1px solid %4; }
    QWidget#status { border-top: 1px solid %4; }
    QWidget#divider { background: %4; }
    QWidget#draft { background: %3; border: 1px solid %4; border-radius: 12px; }
    QWidget#code { background: %5; border-radius: 8px; }
    QLabel { background: transparent; }
    QLabel#brand { font-size: 19px; font-weight: 700; }
    QLabel#heading { font-size: 23px; font-weight: 700; }
    QLabel#title { font-size: 16px; font-weight: 600; }
    QLabel#prose { font-size: 16px; }
    QLabel#muted { color: %7; font-size: 13px; }
    QLabel#caption { font-size: 12px; color: %7; font-weight: 700; letter-spacing: 1px; }
    QLabel#mono, QLabel#small { font-family: "DejaVu Sans Mono"; font-size: 13px; }
    QLabel#small { color: %7; font-size: 12px; }
    QPushButton { text-align: left; border: 1px solid transparent; background: transparent;
                  border-radius: 7px; padding: 7px 10px; color: %7; }
    QPushButton:hover { background: %5; color: %1; }
    QPushButton:checked, QPushButton#active { background: %8; color: %6; font-weight: 600; }
    QPushButton#link { background: %5; color: %1; padding: 9px 10px; }
    QPushButton#link:hover, QPushButton#action:hover { border-color: %6; color: %6; }
    QPushButton#action { border-color: %4; color: %1; }
    QPushButton:focus, QPushButton#link:focus, QPushButton#active:focus,
    QPushButton#action:focus { border-color: %6; }
    QPushButton:disabled { color: %7; }
    QPushButton#icon { padding: 5px; }
    QLineEdit { background: %2; border: 1px solid %4; padding: 7px 6px; border-radius: 7px; }
    QLineEdit:focus, QPlainTextEdit:focus { border: 1px solid %6; }
    QPlainTextEdit { background: transparent; border: 1px solid transparent; border-radius: 6px; }
    QScrollArea { border: none; }
    QScrollBar:vertical { width: 9px; background: transparent; }
    QScrollBar::handle:vertical { background: %4; min-height: 36px; border-radius: 4px; }
    QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }
    QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
  )").arg(c.text, c.canvas, c.panel, c.line, c.surface, c.accent, c.muted, c.tint);
}

Icon Symbol(Role role) {
  if (role == Role::User) return Icon::User;
  return role == Role::Merge ? Icon::Merge : Icon::Star;
}

QIcon Draw(Icon icon, const QString& color) {
  QPixmap pix(72, 72);
  pix.fill(Qt::transparent);
  QPainter p(&pix);
  p.setRenderHint(QPainter::Antialiasing);
  p.scale(3, 3);
  p.setPen(QPen(QColor(color), 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  const auto dot = [&](int x, int y) { p.drawEllipse(QPointF(x, y), 2.4, 2.4); };
  const auto line = [&](int a, int b, int c, int d) { p.drawLine(a, b, c, d); };
  switch (icon) {
    case Icon::Merge: {
      dot(5, 5);
      dot(19, 5);
      dot(12, 19);
      QPainterPath path;
      path.moveTo(5, 8);
      path.cubicTo(5, 14, 12, 10, 12, 16);
      path.moveTo(19, 8);
      path.cubicTo(19, 14, 12, 10, 12, 16);
      p.drawPath(path);
      break;
    }
    case Icon::Outline:
      for (int y : {5, 12, 19}) {
        line(3, y, 4, y);
        line(9, y, 21, y);
      }
      break;
    case Icon::Thread:
      p.drawRoundedRect(3, 4, 18, 14, 4, 4);
      line(7, 18, 7, 21);
      line(7, 21, 11, 18);
      line(8, 10, 16, 10);
      break;
    case Icon::Map:
      dot(12, 5);
      dot(5, 19);
      dot(19, 19);
      line(12, 8, 12, 12);
      line(5, 12, 19, 12);
      line(5, 12, 5, 16);
      line(19, 12, 19, 16);
      break;
    case Icon::Find:
      p.drawEllipse(QPoint(10, 10), 6, 6);
      line(15, 15, 21, 21);
      break;
    case Icon::User:
      p.drawEllipse(QPoint(12, 7), 4, 4);
      p.drawArc(4, 14, 16, 12, 0, 180 * 16);
      break;
    case Icon::Star:
      for (int i = 0; i < 4; ++i) {
        line(12, 3, 12, 21);
        p.translate(12, 12);
        p.rotate(45);
        p.translate(-12, -12);
      }
      break;
    case Icon::Copy:
      p.drawRoundedRect(8, 8, 12, 13, 2, 2);
      line(4, 15, 4, 4);
      line(4, 4, 15, 4);
      break;
    case Icon::Edit:
      line(4, 20, 9, 19);
      line(4, 20, 5, 15);
      line(5, 15, 17, 3);
      line(17, 3, 21, 7);
      line(21, 7, 9, 19);
      line(14, 6, 18, 10);
      break;
  }
  return QIcon(pix);
}

QLabel* Text(const QString& text, const QString& kind) {
  auto* label = new QLabel;
  label->setTextFormat(Qt::PlainText);
  label->setObjectName(kind);
  label->setText(text);
  return label;
}

QPushButton* Button(const QString& text, const QString& name, std::function<void()> action) {
  auto* button = new QPushButton(text);
  button->setObjectName(name);
  button->setCursor(Qt::PointingHandCursor);
  button->setIconSize({18, 18});
  button->setAutoDefault(false);
  QObject::connect(button, &QPushButton::clicked, button, std::move(action));
  return button;
}

QWidget* Panel(const QString& name) {
  auto* widget = new QWidget;
  widget->setObjectName(name);
  return widget;
}

QHBoxLayout* Row(QWidget* parent, int gap) {
  auto* layout = new QHBoxLayout(parent);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(gap);
  return layout;
}

QVBoxLayout* Column(QWidget* parent, int gap) {
  auto* layout = new QVBoxLayout(parent);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(gap);
  return layout;
}

QWidget* NodeLink(const View& view, NodeId id, const QString& prefix) {
  const auto& node = Get(id);
  auto* button = Button(prefix + node.title, "link", [select = view.select, id] { select(id); });
  button->setIcon(Draw(Symbol(node.role), Ink(view.colors, node.role)));
  button->setProperty("target", int(id));
  return button;
}

QWidget* Code(const Node& node) {
  auto* box = Panel("code");
  auto* content = Column(box, 9);
  content->setContentsMargins(16, 12, 16, 15);
  content->addWidget(Text(node.code.startsWith("CREATE") ? "SQL" : "C++", "caption"));
  auto* code = Text(node.code, "mono");
  code->setTextInteractionFlags(Qt::TextSelectableByMouse);
  code->setWordWrap(true);
  content->addWidget(code);
  return box;
}

QWidget* Draft(NodeId id, QString& draft, const Colors& colors) {
  auto* box = Panel("draft");
  auto* layout = Column(box, 4);
  layout->setContentsMargins(14, 10, 12, 8);
  auto* line = Row(nullptr, 8);
  auto* icon = Text("");
  icon->setPixmap(Draw(Icon::Edit, colors.accent).pixmap(16));
  line->addWidget(icon);
  line->addWidget(Text("Черновик", "caption"));
  line->addStretch();
  auto* hint = Text("В памяти окна", "muted");
  line->addWidget(hint);
  layout->addLayout(line);
  auto* edit = new QPlainTextEdit;
  edit->setObjectName("note");
  edit->setAccessibleName("Черновик к узлу " + Get(id).title);
  edit->setPlaceholderText("Напишите продолжение…");
  edit->setPlainText(draft);
  edit->setFixedHeight(56);
  edit->setTabChangesFocus(true);
  auto* copy = Button("", "icon", [edit, hint] {
    QApplication::clipboard()->setText(edit->toPlainText());
    hint->setText("Скопировано");
  });
  copy->setToolTip("Скопировать черновик");
  copy->setAccessibleName(copy->toolTip());
  copy->setIcon(Draw(Icon::Copy, colors.muted));
  copy->setEnabled(!draft.isEmpty());
  line->addWidget(copy);
  QObject::connect(edit, &QPlainTextEdit::textChanged, edit, [edit, copy, hint, &draft] {
    draft = edit->toPlainText();
    copy->setEnabled(!draft.isEmpty());
    hint->setText("В памяти окна");
  });
  layout->addWidget(edit);
  return box;
}

}  // namespace orgness::preview
