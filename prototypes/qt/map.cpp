#include "widgets.hpp"

#include <QPainter>
#include <QPainterPath>
#include <QScrollArea>
#include <algorithm>

namespace orgness::preview {
namespace {

class Graph : public QWidget {
 public:
  explicit Graph(const View& view) : view_(view) {
    setMinimumSize(508, 472);
    for (int i = 0; i < Count; ++i) {
      const auto id = static_cast<NodeId>(i);
      const auto& node = Get(id);
      const bool current = id == view.selected;
      const auto& c = view.colors;
      const auto tone = Ink(c, node.role);
      auto* button = Button("", current ? "active" : "vertex",
                            [select = view.select, id] { select(id); });
      button->setParent(this);
      button->setAccessibleName(node.title);
      button->setProperty("target", i);
      button->setStyleSheet(QString(
          "QPushButton {background: %1; border: 2px solid %2; border-radius: 12px;}"
          "QPushButton:hover, QPushButton:focus {border: 2px solid %3;}")
                                .arg(current ? c.tint : c.panel, current ? c.accent : c.line, tone));
      auto* card = Column(button, 3);
      card->setContentsMargins(15, 7, 15, 7);
      auto* top = Row(nullptr, 7);
      auto* icon = Text("");
      icon->setPixmap(Draw(Symbol(node.role), tone).pixmap(16));
      top->addWidget(icon);
      auto* role = Text(RoleName(node.role), "small");
      role->setStyleSheet("color: " + tone + "; font-weight: bold;");
      top->addWidget(role);
      top->addStretch();
      top->addWidget(Text(node.time, "small"));
      card->addLayout(top);
      card->addWidget(Text(node.title, "title"));
      for (auto* label : button->findChildren<QLabel*>()) {
        label->setAttribute(Qt::WA_TransparentForMouseEvents);
      }
      cards_[i] = button;
    }
  }

 private:
  void resizeEvent(QResizeEvent*) override {
    const int w = std::clamp((width() - 70) / 2, 214, 254);
    const int h = std::clamp((height() - 120) / 5, 65, 78);
    const int gap = std::min(70, (height() - 5 * h - 26) / 4);
    const int top = (height() - 5 * h - 4 * gap) / 2;
    const int split = std::min(width() / 4, 192);
    const auto place = [&](NodeId id, int column, int row) {
      cards_[id]->setGeometry((width() - w) / 2 + column * split,
                              top + row * (h + gap), w, h);
    };
    place(Brief, 0, 0);
    place(AskA, -1, 1);
    place(AnswerA, -1, 2);
    place(AskB, 1, 1);
    place(AnswerB, 1, 2);
    place(Merge, 0, 3);
    place(Result, 0, 4);
  }

  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.fillRect(rect(), QColor(view_.colors.canvas));
    painter.setPen(QPen(QColor(view_.colors.line), 1.6, Qt::SolidLine, Qt::RoundCap));
    for (int y = 10; y < height(); y += 20) {
      for (int x = 10; x < width(); x += 20) painter.drawPoint(x, y);
    }
    for (int i = 0; i < Count; ++i) {
      const auto id = static_cast<NodeId>(i);
      const auto dest = cards_[i]->geometry();
      for (auto parent : Get(id).inputs) {
        const auto src = cards_[parent]->geometry();
        const QPointF a(src.center().x(), src.bottom());
        const QPointF b(dest.center().x(), dest.top());
        const qreal middle = (b.y() - a.y()) * 0.6;
        QPainterPath edge(a);
        edge.cubicTo(a + QPointF(0, middle), b - QPointF(0, middle), b);
        const bool current = view_.selected == id || view_.selected == parent;
        const QColor color = current ? QColor(view_.colors.accent) : QColor("#637197");
        painter.setPen(QPen(color, current ? 2.7 : 1.8));
        painter.drawPath(edge);
        painter.setBrush(color);
        painter.drawEllipse(a, 3, 3);
        painter.drawPolygon(QPolygonF{b, b - QPointF(4, 6), b + QPointF(4, -6)});
        painter.setBrush(Qt::NoBrush);
      }
    }
  }

  View view_;
  std::array<QPushButton*, Count> cards_{};
};

QWidget* Inspector(const View& view, QString& draft) {
  const auto& node = Get(view.selected);
  auto* sidebar = Panel("panel");
  sidebar->setMinimumWidth(355);
  sidebar->setMaximumWidth(464);
  auto* column = Column(sidebar, 14);
  column->setContentsMargins(22, 23, 22, 16);
  auto* top = Row(nullptr, 8);
  top->addWidget(Text("УЗЕЛ  0" + QString::number(view.selected + 1), "caption"));
  top->addStretch();
  top->addWidget(Text(node.time, "small"));
  column->addLayout(top);
  auto* scroll = new QScrollArea;
  scroll->setWidgetResizable(true);
  auto* details = Panel("panel");
  auto* body = Column(details, 14);
  body->setContentsMargins(0, 4, 6, 8);
  auto* title = Text(node.title, "heading");
  title->setWordWrap(true);
  body->addWidget(title);
  auto* description = Text(node.body, "prose");
  description->setWordWrap(true);
  description->setTextInteractionFlags(Qt::TextSelectableByMouse);
  body->addWidget(description);
  if (!node.code.isEmpty()) body->addWidget(Code(node));
  if (!node.inputs.empty()) {
    body->addSpacing(6);
    body->addWidget(Text(view.selected == Merge ? "ИСТОЧНИКИ СЛИЯНИЯ" : "КОНТЕКСТ", "caption"));
    for (auto id : node.inputs) body->addWidget(NodeLink(view, id));
  }
  bool has_children = false;
  for (int i = 0; i < Count; ++i) {
    const auto id = static_cast<NodeId>(i);
    const auto& inputs = Get(id).inputs;
    if (std::find(inputs.begin(), inputs.end(), view.selected) == inputs.end()) continue;
    if (!has_children) body->addWidget(Text("ПРОДОЛЖЕНИЕ", "caption"));
    body->addWidget(NodeLink(view, id));
    has_children = true;
  }
  body->addStretch();
  scroll->setWidget(details);
  column->addWidget(scroll, 1);
  column->addWidget(Draft(view.selected, draft, view.colors));
  return sidebar;
}

}  // namespace

QWidget* Map(const View& view, QString& draft) {
  auto* page = Panel("canvas");
  auto* row = Row(page);
  auto* left = Column(nullptr);
  auto* heading = Row(nullptr, 12);
  heading->setContentsMargins(26, 18, 26, 10);
  heading->addWidget(Text("Поиск по заметкам", "title"));
  heading->addStretch();
  heading->addWidget(Text("2 ветки   /   1 слияние", "muted"));
  left->addLayout(heading);
  left->addWidget(new Graph(view), 1);
  row->addLayout(left, 2);
  auto* line = Panel("divider");
  line->setFixedWidth(1);
  row->addWidget(line);
  row->addWidget(Inspector(view, draft), 1);
  return page;
}

}  // namespace orgness::preview
