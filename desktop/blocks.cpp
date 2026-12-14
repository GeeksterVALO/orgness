#include "blocks.hpp"
#include <ftxui-org/latex_unicode.hpp>

namespace desktop {
void CodeSyntax::highlightBlock(const S& line) {
  if (line.startsWith("@@") || line.startsWith("diff --git")) {
    setFormat(0, line.size(), QColor(c.blue));
    return;
  }
  if (line.startsWith('+') || line.startsWith('-')) {
    setFormat(0, line.size(), QColor(line.startsWith('+') ? c.mint : c.warning));
    return;
  }
  static const QRegularExpression tokens(
      R"rx((//.*|#.*)|("(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*')|\b(\d+(?:\.\d+)?)\b|\b(auto|let|const|var|void|bool|int|double|std|enum|class|struct|namespace|if|else|switch|case|break|continue|for|while|return|def|from|import|as|async|await|function|try|catch|except|raise|throw|true|false|True|False|None|null|new|fn|pub|use|mod|impl|match|func|package|in|do|done|then|fi)\b|(\w+)(?=\())rx");
  auto matches = tokens.globalMatch(line);
  while (matches.hasNext()) {
    auto m = matches.next();
    const auto& color = m.capturedStart(1) >= 0   ? c.muted
                        : m.capturedStart(2) >= 0 ? c.mint
                        : m.capturedStart(3) >= 0 ? c.gold
                        : m.capturedStart(4) >= 0 ? c.violet
                                                  : c.blue;
    setFormat(m.capturedStart(), m.capturedLength(), QColor(color));
  }
}
namespace {
bool MathSizeOK(const S& text) {
  return text.size() <= 2048 && text.count('{') < 64 && text.count('\\') < 96;
}
S InlineMath(const S& text) {
  static const QRegularExpression formula(
      R"((?<![\\$])\$(?![\s$])([^\n$]{1,2048})(?<!\s)\$(?!\$))");
  auto formulas = formula.globalMatch(text);
  S result;
  qsizetype start = 0;
  while (formulas.hasNext()) {
    auto m = formulas.next();
    if (!MathSizeOK(m.captured(1))) continue;
    result += text.mid(start, m.capturedStart() - start) +
              Q(ftxui_org::RenderLatexInline(m.captured(1).toStdString()));
    start = m.capturedEnd();
  }
  return result + text.mid(start);
}
void TextBlock(QBoxLayout* layout, const S& value, int px, const S& code) {
  if (value.isEmpty()) return;
  if (code.isEmpty()) {
    auto* label = Paragraph(InlineMath(value), px, c.soft);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    layout->addWidget(label);
    return;
  }
  auto* box = Frame("tile");
  auto* col = Col(box, 12, 8, 4);
  auto* head = RowIn(col);
  head->addWidget(Label(code, 13, c.blue, true), 1);
  head->addWidget(
      Btn(Ui("Копировать"), "copy", [value] { QApplication::clipboard()->setText(value); }));
  Rule(col);
  auto* text = new QPlainTextEdit(value);
  text->setReadOnly(true);
  new CodeSyntax(text->document());
  text->setLineWrapMode(QPlainTextEdit::NoWrap);
  text->setStyleSheet(
      "font-family: Consolas,'DejaVu Sans Mono',monospace;font-size:" + Number(px - 2) + "px;");
  text->setFixedHeight(text->fontMetrics().lineSpacing() * qMin(18, text->blockCount()) + 28);
  col->addWidget(text);
  layout->addWidget(box);
}

void Table(QBoxLayout* layout, const QStringList& lines, int px) {
  QList<QStringList> cells;
  qsizetype width = 0;
  int header = -1;
  static const QRegularExpression rule(R"(^\|[-+|: ]+\|$)");
  for (auto& line : lines) {
    auto value = line.trimmed();
    if (rule.match(value).hasMatch()) {
      if (header < 0) header = int(cells.size()) - 1;
      continue;
    }
    value.remove(0, 1);
    if (value.endsWith('|')) value.chop(1);
    cells << value.split('|');
    width = qMax(width, cells.last().size());
  }
  if (width == 0 || width > 48 || width * cells.size() > 5000) {
    TextBlock(layout, lines.join('\n'), px, "Org");
    return;
  }
  auto* table = Named(new QTableWidget(int(cells.size()), int(width)), "orgTable");
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->horizontalHeader()->hide();
  table->verticalHeader()->hide();
  table->setStyleSheet("gridline-color:" + c.edge + ";background:" + c.panel +
                       ";font-size:" + Number(px - 1) + "px;");
  table->setWordWrap(false);
  for (int row = 0; row < cells.size(); row++)
    for (int col = 0; col < cells[row].size(); col++) {
      auto* item = new QTableWidgetItem(InlineMath(cells[row][col].trimmed()));
      if (row <= header) {
        item->setForeground(QColor(c.mint));
        item->setBackground(QColor(c.box));
      }
      table->setItem(row, col, item);
    }
  table->resizeColumnsToContents();
  for (int col = 0; col < width; col++)
    table->setColumnWidth(col, qBound(60, table->columnWidth(col) + 22, 480));
  table->horizontalHeader()->setStretchLastSection(true);
  table->setFixedHeight(
      table->verticalHeader()->defaultSectionSize() * qMin(12, table->rowCount()) + 24);
  layout->addWidget(table);
}
}  // namespace

void Body(QBoxLayout* layout, const S& text, int px) {
  QStringList parts, rows;
  S end, language;
  auto finish = [&] {
    if (!rows.isEmpty()) {
      Table(layout, rows, px);
      rows.clear();
    }
    auto block = parts.join('\n');
    if (language == "LaTeX" && MathSizeOK(block)) {
      QStringList rendered;
      for (auto& row : ftxui_org::RenderLatexBlock(block.toStdString())) rendered << Q(row);
      if (!rendered.isEmpty()) block = rendered.join('\n');
    }
    TextBlock(layout, language.isEmpty() ? block.trimmed() : block, px, language);
    parts.clear();
    end.clear();
    language.clear();
  };
  for (auto& line : text.split('\n')) {
    auto raw = line.trimmed();
    S marker = raw.toLower();
    if (!end.isEmpty()) {
      if (marker == end)
        finish();
      else
        parts << line;
    } else if (marker.startsWith('|') && marker.count('|') > 1) {
      if (!parts.isEmpty()) finish();
      rows << raw;
    } else if (marker.startsWith("$$")) {
      finish();
      language = "LaTeX";
      end = "$$";
      if (raw.size() >= 4 && raw.endsWith("$$")) {
        parts << raw.mid(2, raw.size() - 4);
        finish();
      } else if (raw.size() > 2)
        parts << raw.mid(2);
    } else if (marker.startsWith("#+begin_src") || marker.startsWith("#+begin_example") ||
               marker.startsWith("```")) {
      finish();
      const bool org = marker.startsWith("#+");
      const bool example = marker.startsWith("#+begin_example");
      end = org ? (example ? "#+end_example" : "#+end_src") : "```";
      language = example ? "Org" : raw.mid(org ? 11 : 3).trimmed().section(' ', 0, 0);
      if (language.isEmpty()) language = Ui("Код");
    } else {
      if (!rows.isEmpty()) finish();
      parts << line;
    }
  }
  finish();
}
}  // namespace desktop
