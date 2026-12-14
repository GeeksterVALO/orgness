#pragma once
#include "blocks.hpp"

namespace desktop {
class OrgSyntax final : public CodeSyntax {
 public:
  using CodeSyntax::CodeSyntax;

 protected:
  void highlightBlock(const S& line) override {
    auto style = [&](int from, int length, S color, bool bold = false) {
      QTextCharFormat format;
      format.setForeground(QColor(color));
      if (bold) format.setFontWeight(QFont::Bold);
      setFormat(from, length, format);
    };
    setCurrentBlockState(0);
    const auto text = line.trimmed();
    if (previousBlockState() == 1) {
      if (text.startsWith("#+end_", Qt::CaseInsensitive))
        style(0, line.size(), c.blue);
      else {
        setCurrentBlockState(1);
        style(0, line.size(), c.soft);
        CodeSyntax::highlightBlock(line);
      }
      return;
    }
    if (text.startsWith("#+")) {
      if (text.startsWith("#+begin_", Qt::CaseInsensitive)) setCurrentBlockState(1);
      style(0, line.size(), c.blue);
    } else if (text.startsWith(':') || text.startsWith('#')) {
      style(0, line.size(), c.muted);
    } else if (text.startsWith("SCHEDULED:") || text.startsWith("DEADLINE:")) {
      style(0, line.size(), c.gold);
    } else if (line.startsWith('*')) {
      static const QRegularExpression heading(
          R"(^\*+ +(?:(USER|ASSISTANT|SYSTEM|MERGE|STEP|TOOL|SUMMARY)\b)?)",
          QRegularExpression::CaseInsensitiveOption);
      const auto match = heading.match(line);
      if (!match.hasMatch()) return;
      auto role = match.captured(1).toUpper();
      auto tone = role == "USER"        ? c.mint
                  : role == "ASSISTANT" ? c.violet
                  : role == "MERGE"     ? c.gold
                                        : c.blue;
      style(0, line.size(), c.text, true);
      style(0, match.capturedLength(), tone, true);
    }
  }
};

class OrgEditor final : public QPlainTextEdit {
 public:
  OrgEditor() : gutter_(new QWidget(this)), syntax_(new OrgSyntax(document())) {
    gutter_->installEventFilter(this);
    connect(this, &QPlainTextEdit::blockCountChanged, this, [this] { Layout(); });
    connect(this, &QPlainTextEdit::updateRequest, this, [this] { gutter_->update(); });
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, [this] { HighlightLine(); });
    setLineWrapMode(QPlainTextEdit::WidgetWidth);
    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    setTabStopDistance(32);
  }
  void ApplyTheme(int size) {
    setStyleSheet("font-family:Consolas,'DejaVu Sans Mono',monospace;font-size:" + Number(size) +
                  "px;color:" + c.text + ";padding:10px 6px;");
    syntax_->rehighlight();
    HighlightLine();
    Layout();
  }

 protected:
  void resizeEvent(QResizeEvent* event) override {
    QPlainTextEdit::resizeEvent(event);
    Layout();
  }
  bool eventFilter(QObject* obj, QEvent* event) override {
    if (obj != gutter_ || event->type() != QEvent::Paint)
      return QPlainTextEdit::eventFilter(obj, event);
    QPainter painter(gutter_);
    painter.fillRect(gutter_->rect(), QColor(c.bg));
    painter.setPen(QColor(c.edge));
    painter.drawLine(width_ - 1, 0, width_ - 1, gutter_->height());
    for (auto b = firstVisibleBlock(); b.isValid(); b = b.next()) {
      int y = qRound(blockBoundingGeometry(b).translated(contentOffset()).top());
      if (y > gutter_->height()) break;
      if (!b.isVisible()) continue;
      painter.setPen(QColor(b == textCursor().block() ? c.mint : c.muted));
      painter.drawText(0, y, width_ - 10, fontMetrics().height(), Qt::AlignRight,
                       Number(b.blockNumber() + 1));
    }
    return true;
  }

 private:
  QWidget* gutter_;
  OrgSyntax* syntax_;
  int width_ = 0;
  void Layout() {
    int width =
        fontMetrics().horizontalAdvance('8') * qMax(2, int(Number(blockCount()).size())) + 22;
    if (width != width_) {
      width_ = width;
      setViewportMargins(width_, 0, 0, 0);
    }
    const auto r = viewport()->geometry();
    gutter_->setGeometry(0, r.top(), width_, r.height());
  }
  void HighlightLine() {
    QTextEdit::ExtraSelection line;
    line.cursor = textCursor();
    line.cursor.clearSelection();
    line.format.setBackground(QColor(c.wash));
    line.format.setProperty(QTextFormat::FullWidthSelection, true);
    setExtraSelections({line});
    gutter_->update();
  }
};
}  // namespace desktop
