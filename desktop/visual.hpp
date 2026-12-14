#pragma once
#include "session.hpp"
#include <QtWidgets>
#include <functional>
#include <numbers>
#include <cmath>

namespace desktop {
using Task = std::function<void()>;
enum class Icon { Outline, Thread, Map, Find, User, Star, Merge, Copy, Edit };
inline QIcon Draw(Icon icon, const QString& color) {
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
inline S Number(int n) {
  return S::number(n);
}

struct Palette {
  S bg, panel, box, edge, muted, text, soft, mint, blue, violet, gold, wash, field, contrast,
      warning;
  S Accent(int i) const { return i == 0 ? mint : i == 1 ? blue : gold; }
};
inline Palette Colors(bool light) {
  if (light)
    return {"#fffdf7", "#f4f1e8", "#ebe8dd", "#dcd7c9", "#65695f", "#232f2a", "#3e4b45", "#16654b",
            "#295d95", "#7451a0", "#985320", "#dcece0", "#fffefa", "#ffffff", "#b83136"};
  return {"#131619", "#1a1e22", "#252c32", "#343d43", "#a3afbc", "#ecf1f5", "#c9d1da", "#74e2b9",
          "#93beff", "#c4a4ff", "#eec383", "#193c33", "#101316", "#142620", "#ff928c"};
}
inline Palette c = Colors(false);

inline S Style() {
  S css = R"(
    QWidget { color: $soft; font-family: "Open Sans", "Segoe UI", "DejaVu Sans"; font-size: 14px; }
    QWidget#window, QTreeWidget, QTextBrowser, QFrame#base, QDialog, QScrollArea { background: $bg; }
    QFrame#bar, QFrame#rail { background: $panel; }
    QFrame#bar { border-bottom: 1px solid $edge; }
    QFrame#foot { background: $panel; border-top: 1px solid $edge; }
    QFrame#card { background: $panel; border: 1px solid $edge; border-radius: 10px; }
    QFrame#tile { background: $field; border: 1px solid $edge; border-radius: 8px; }
    QFrame#note { background: $wash; border-radius: 9px; }
    QFrame#compose { background: $panel; border: 1px solid $mint; border-radius: 11px; }
    QFrame#line, QSplitter::handle { background: $edge; }
    QSplitter::handle:hover { background: $mint; }
    QScrollArea, QPlainTextEdit { border: none; background: transparent; }
    QScrollBar { background: transparent; border: 0; width: 7px; height: 7px; }
    QScrollBar::handle { background: $edge; border-radius: 3px; min-height: 28px; min-width: 24px; }
    QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }
    QScrollBar::add-page, QScrollBar::sub-page { background: none; }
    QPushButton { border: 1px solid $edge; background: $box; border-radius: 7px;
                  font-weight: 600; padding: 7px 12px; color: $text; }
    QPushButton#flat, QPushButton#item, QPushButton#icon, QPushButton#mode {
      background: transparent; color: $soft; border: 1px solid transparent; }
    QPushButton#icon { padding: 6px; }
    QPushButton#mode { padding: 6px 12px; }
    QPushButton#item { text-align: left; padding: 8px 10px; }
    QPushButton:hover { background: $edge; }
    QPushButton#item:hover, QPushButton#flat:hover, QPushButton#icon:hover, QPushButton#mode:hover {
      background: $box; }
    QPushButton#item:checked, QPushButton#mode:checked, QPushButton#icon:checked {
      background: $wash; color: $mint; font-weight: 700; }
    QPushButton#primary { background: $mint; color: $contrast; font-weight: 700; border-color: $mint; }
    QPushButton#primary:hover { background: $text; border-color: $text; }
    QPushButton:disabled, QPushButton#primary:disabled { background: $box; color: $muted; border-color: $edge; }
    QPushButton:focus, QPushButton#item:focus, QPushButton#icon:focus, QPushButton#mode:focus,
    QComboBox:focus, QLineEdit:focus, QSpinBox:focus { border: 1px solid $mint; }
    QLineEdit, QComboBox, QSpinBox { background: $field; color: $text; border: 1px solid $edge;
      border-radius: 7px; padding: 7px 10px; selection-background-color: $wash; selection-color: $mint; }
    QComboBox QAbstractItemView, QMenu { background: $panel; color: $text; border: 1px solid $edge;
      padding: 5px; selection-background-color: $wash; selection-color: $mint; }
    QMenu::item { padding: 8px 16px; }
    QMenu::item:selected { background: $wash; color: $mint; }
    QTabBar::tab { background: $panel; color: $soft; border: none; border-right: 1px solid $edge;
      border-bottom: 1px solid $edge; border-top: 3px solid transparent; padding: 12px 12px; }
    QTabBar::tab:selected { background: $bg; color: $text; font-weight: 700;
      border-top-color: $mint; border-bottom-color: $bg; }
    QTabBar::tab:hover:!selected { background: $box; }
    QToolButton { background: $box; color: $soft; border: none; }
    QTreeWidget { border: none; outline: none; background: $panel; }
    QTreeWidget::item { padding: 8px 2px; border-radius: 5px; }
    QTreeWidget::item:selected { background: $wash; color: $mint; }
    QTreeWidget::item:hover:!selected { background: $box; }
    QTextBrowser, QListWidget { border: none; selection-background-color: $wash; }
    QListWidget { background: $panel; }
    QListWidget::item { padding: 9px; }
    QListWidget::item:selected { color: $mint; background: $wash; }
    QToolTip { color: $text; background: $panel; border: 1px solid $edge; padding: 5px; }
  )";
  for (const auto& [key, value] : std::initializer_list<std::pair<S, S>>{{"$soft", c.soft},
                                                                         {"$bg", c.bg},
                                                                         {"$panel", c.panel},
                                                                         {"$edge", c.edge},
                                                                         {"$field", c.field},
                                                                         {"$wash", c.wash},
                                                                         {"$mint", c.mint},
                                                                         {"$text", c.text},
                                                                         {"$box", c.box},
                                                                         {"$contrast", c.contrast},
                                                                         {"$muted", c.muted}})
    css.replace(key, value);
  return css;
}
template <class T>
T* Named(T* w, const S& name) {
  w->setObjectName(name);
  return w;
}
inline QFrame* Frame(S name = "base") {
  return Named(new QFrame, name);
}
template <class T>
T* Layout(QWidget* parent, int x, int y, int gap) {
  auto* l = new T(parent);
  l->setContentsMargins(x, y, x, y);
  l->setSpacing(gap);
  return l;
}
inline QHBoxLayout* Row(QWidget* p, int x = 0, int y = 0, int gap = 8) {
  return Layout<QHBoxLayout>(p, x, y, gap);
}
inline QVBoxLayout* Col(QWidget* p, int x = 0, int y = 0, int gap = 8) {
  return Layout<QVBoxLayout>(p, x, y, gap);
}
inline QHBoxLayout* RowIn(QBoxLayout* parent, int gap = 8) {
  auto* row = Row(nullptr, 0, 0, gap);
  parent->addLayout(row);
  return row;
}
inline QLabel* Label(S text, int px = 14, S color = c.soft, bool bold = false, bool wrap = false) {
  auto* l = new QLabel;
  l->setTextFormat(Qt::PlainText);
  l->setText(text);
  l->setWordWrap(wrap);
  l->setStyleSheet("color:" + color + ";font-size:" + Number(px) +
                   "px;font-weight:" + (bold ? "700" : "400") + ";");
  if (wrap) {
    l->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    l->setMinimumWidth(0);
  }
  return l;
}
inline QLabel* Paragraph(S s, int px = 14, S color = c.soft) {
  return Label(s, px, color, false, true);
}
inline void Rule(QBoxLayout* parent) {
  auto* line = Frame("line");
  line->setFixedHeight(1);
  parent->addWidget(line);
}
inline QPushButton* Btn(S title, S name, Task task = {}, S role = "flat") {
  auto* b = Named(new QPushButton(title), role);
  b->setProperty("testId", name);
  b->setAutoDefault(false);
  b->setCursor(Qt::PointingHandCursor);
  if (task) QObject::connect(b, &QPushButton::clicked, b, [task] { task(); });
  return b;
}
inline QIcon Symbol(S key, S color) {
  if (key == "person") return Draw(Icon::User, color);
  if (key == "star") return Draw(Icon::Star, color);
  if (key == "logo") return Draw(Icon::Merge, color);
  if (key == "outline") return Draw(Icon::Outline, color);
  if (key == "edit") return Draw(Icon::Edit, color);
  if (key == "copy") return Draw(Icon::Copy, color);
  if (key == "search") return Draw(Icon::Find, color);
  QPixmap pix(72, 72);
  pix.fill(Qt::transparent);
  QPainter p(&pix);
  p.scale(3, 3);
  p.setRenderHint(QPainter::Antialiasing);
  p.setPen(QPen(QColor(color), 1.75, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  auto line = [&](int a, int b, int x, int y) { p.drawLine(a, b, x, y); };
  auto circle = [&](int a, int b, int r) { p.drawEllipse(QPoint(a, b), r, r); };
  if (key == "attach") {
    QPainterPath clip(QPointF(7, 13));
    clip.lineTo(15, 5);
    clip.cubicTo(20, 0, 25, 6, 20, 11);
    clip.lineTo(11, 20);
    clip.cubicTo(5, 26, -2, 18, 4, 12);
    clip.lineTo(13, 3);
    clip.moveTo(7, 13);
    clip.cubicTo(4, 16, 7, 19, 10, 16);
    clip.lineTo(17, 9);
    p.drawPath(clip);
  } else if (key == "gear") {
    circle(12, 12, 3);
    QPolygonF ring;
    for (int i = 0; i < 32; ++i) {
      double t = (i + 0.5) * std::numbers::pi / 16, r = (i % 4 < 2 ? 10. : 7.8);
      ring << QPointF(12 + r * std::cos(t), 12 + r * std::sin(t));
    }
    p.drawPolygon(ring);
  } else if (key == "branch") {
    circle(6, 5, 2);
    circle(6, 19, 2);
    circle(18, 6, 2);
    line(6, 7, 6, 17);
    QPainterPath edge(QPointF(6, 17));
    edge.cubicTo(6, 9, 18, 14, 18, 8);
    p.drawPath(edge);
  } else if (key == "enter") {
    line(12, 20, 12, 4);
    line(5, 11, 12, 4);
    line(12, 4, 19, 11);
  } else if (key == "book") {
    QPainterPath page;
    page.moveTo(12, 6);
    page.quadTo(8, 3, 2, 5);
    page.lineTo(2, 19);
    page.quadTo(8, 17, 12, 20);
    page.quadTo(16, 17, 22, 19);
    page.lineTo(22, 5);
    page.quadTo(16, 3, 12, 6);
    page.lineTo(12, 20);
    p.drawPath(page);
  } else if (key == "sun") {
    p.translate(12, 12);
    circle(0, 0, 4);
    for (int i = 0; i < 8; i++) {
      line(0, 8, 0, 10);
      p.rotate(45);
    }
  } else if (key == "moon") {
    QPainterPath shape(QPointF(19, 16));
    shape.cubicTo(13, 25, 0, 16, 5, 7);
    shape.quadTo(7, 4, 10, 4);
    shape.cubicTo(7, 12, 13, 17, 19, 16);
    p.drawPath(shape);
  } else if (key == "close") {
    line(6, 6, 18, 18);
    line(6, 18, 18, 6);
  } else if (key == "more") {
    for (int i = 0; i < 3; i++) circle(5 + 7 * i, 12, 1);
  } else if (key == "down") {
    line(6, 9, 12, 15);
    line(12, 15, 18, 9);
  } else if (key == "plug") {
    line(9, 3, 9, 8);
    line(15, 3, 15, 8);
    line(5, 8, 19, 8);
    line(12, 17, 12, 21);
    QPainterPath s(QPointF(6, 8));
    s.cubicTo(6, 20, 18, 20, 18, 8);
    p.drawPath(s);
  } else if (key == "chat") {
    p.drawRoundedRect(3, 4, 18, 14, 4, 4);
    line(10, 18, 6, 22);
    line(6, 21, 6, 18);
    line(8, 9, 16, 9);
    line(8, 13, 13, 13);
  } else if (key == "keys") {
    p.drawRoundedRect(2, 5, 20, 14, 3, 3);
    line(8, 15, 16, 15);
    for (int i = 5; i < 21; i += 4) {
      line(i, 9, i + 1, 9);
      line(i, 12, i + 1, 12);
    }
  } else if (key == "shield") {
    QPainterPath s(QPointF(12, 2));
    s.lineTo(20, 6);
    s.quadTo(21, 17, 12, 22);
    s.quadTo(3, 17, 4, 6);
    s.closeSubpath();
    p.drawPath(s);
    line(9, 12, 11, 14);
    line(11, 14, 15, 10);
  } else {
    p.drawRoundedRect(2, 4, 20, 16, 3, 3);
    int x = key == "left" ? 9 : 15;
    line(x, 5, x, 19);
  }
  return QIcon(pix);
}
inline QPushButton* IconBtn(S key, S label, S id, Task task) {
  auto* b = Btn("", id, task, "icon");
  b->setProperty("symbol", key);
  b->setIcon(Symbol(key, c.soft));
  b->setIconSize({20, 20});
  b->setAccessibleName(label);
  b->setToolTip(label);
  return b;
}
inline QLabel* Glyph(S key, S color, int size = 18) {
  auto* l = new QLabel;
  l->setPixmap(Symbol(key, color).pixmap(size, size));
  return l;
}
inline QScrollArea* Scroll(QWidget* body) {
  auto* s = new QScrollArea;
  s->setWidgetResizable(true);
  s->setFrameShape(QFrame::NoFrame);
  s->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  s->setWidget(body);
  s->setMinimumWidth(0);
  s->setFocusPolicy(Qt::NoFocus);
  return s;
}
inline QComboBox* Combo(S name, const QStringList& entries, int index = 0) {
  auto* list = Named(new QComboBox, name);
  list->addItems(entries);
  list->setCurrentIndex(index);
  list->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
  list->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  return list;
}
inline void Shortcut(QWidget* parent, S key, Task task) {
  new QShortcut(QKeySequence(key), parent, task);
}
inline void Replace(QScrollArea* scroll, QWidget* next) {
  if (auto* old = scroll->takeWidget()) {
    old->hide();
    old->deleteLater();
  }
  scroll->setWidget(next);
}
}  // namespace desktop
