#include "window.hpp"
#include "source.hpp"
#include "runtime.hpp"
#include "llm/instructions.hpp"
#include "util/babel.hpp"
#include "util/file_kind.hpp"

namespace desktop {
namespace {
namespace util = orgness::util;
struct Block {
  int line, end;
  S language, args;
  Id code;
};
QList<Block> Blocks(const S& text) {
  auto lines = text.split('\n');
  static const QRegularExpression begin(R"(^\s*#\+begin_([a-z0-9_]+)(?:\s+(\S+))?(.*)$)",
                                        QRegularExpression::CaseInsensitiveOption);
  QList<Block> blocks;
  for (int i = 0; i < lines.size(); ++i) {
    auto start = begin.match(lines[i]);
    if (!start.hasMatch()) continue;
    int first = i;
    QStringList code;
    auto end = "#+end_" + start.captured(1);
    while (++i < lines.size() && lines[i].trimmed().compare(end, Qt::CaseInsensitive) != 0)
      code << Q(org::UnescapeOrgLine(lines[i].toStdString(), true));
    if (i < lines.size() && start.captured(1).compare("src", Qt::CaseInsensitive) == 0)
      blocks.append(Block{first, i, start.captured(2), start.captured(3).trimmed(),
                          code.join('\n').toStdString()});
  }
  return blocks;
}

class Running final : public QDialog {
 public:
  std::atomic_bool stop{false};
  explicit Running(QWidget* parent) : QDialog(parent) {
    auto* layout = Col(this, 20, 20);
    setWindowTitle("Org Babel");
    layout->addWidget(Label(Ui("Выполняется блок кода…")));
    layout->addWidget(Btn(Ui("Остановить"), "cancel", [this] { reject(); }));
    Shortcut(this, "Ctrl+G", [this] { reject(); });
  }

 protected:
  void reject() override { stop = true; }
};
}  // namespace

void Window::RunBlock() {
  Flush();
  if (!session.Editable() || Busy()) {
    QMessageBox::information(this, "Org Babel",
                             Ui("Запуск доступен в редактируемом узле после завершения запросов."));
    return;
  }
  auto blocks = Blocks(session.RawBody());
  if (blocks.empty()) {
    QMessageBox::information(this, "Org Babel", Ui("Добавьте блок #+begin_src … #+end_src."));
    return;
  }
  auto line = editor_->textCursor().blockNumber();
  if (prefs_.org_mode) {
    auto slice = session.doc.NodeRawSlice(*session.Node());
    auto pos = session.Node()->own_start_byte + org::NodeHeaderEndOffset(slice);
    line = source_->textCursor().blockNumber() -
           int(Q(std::string_view(session.doc.raw_source).substr(0, pos)).count('\n')) - 1;
  }
  for (int i = 0; i < blocks.size(); ++i)
    if (line >= blocks[i].line && line <= blocks[i].end) {
      RunBabel(size_t(i));
      return;
    }
  if (blocks.size() == 1) {
    RunBabel(0);
    return;
  }
  QStringList labels;
  for (auto& block : blocks)
    labels << Number(block.line + 1) + "   " + block.language + "   " +
                  Q(block.code).simplified().left(55);
  bool ok = false;
  auto selected =
      QInputDialog::getItem(this, "Org Babel", Ui("Выберите блок"), labels, 0, false, &ok);
  if (ok) RunBabel(size_t(labels.indexOf(selected)));
}
void Window::RunBabel(size_t index) {
  auto raw = session.RawBody();
  auto blocks = Blocks(raw);
  if (index >= size_t(blocks.size())) return;
  auto block = blocks[qsizetype(index)];
  if (!util::IsBabelLanguageSupported(block.language.toStdString())) {
    QMessageBox::warning(this, "Org Babel", Ui("Язык не поддерживается."));
    return;
  }
  if (session.filename.isEmpty() && !SaveFile()) return;
  auto cwd = Workspace();
  QDialog box(this);
  box.setWindowTitle("Org Babel");
  auto* layout = Col(&box, 17, 14);
  layout->addWidget(Paragraph(
      Ui("Локальное выполнение с правами вашего пользователя. Запускайте только проверенный код."),
      14, c.gold));
  layout->addWidget(Paragraph(DisplayPath(cwd) + "\n" + block.language + "  " + block.args));
  auto* code = new QPlainTextEdit(Q(block.code));
  code->setReadOnly(true);
  layout->addWidget(code, 1);
  auto* actions = RowIn(layout);
  actions->addStretch();
  actions->addWidget(Btn(Ui("Отмена"), "cancel", [&] { box.reject(); }));
  actions->addWidget(Btn(Ui("Выполнить"), "confirmBabel", [&] { box.accept(); }, "primary"));
  LimitDialog(&box, this, {730, 510});
  if (box.exec() != QDialog::Accepted) return;
  Running wait(this);
  util::BabelOutcome result;
  util::BabelRequest req(block.language.toStdString(), block.args.toStdString(), block.code,
                         Path(session.filename), cwd);
  auto* worker = QThread::create([&] { result = util::RunBabelBlock(req, wait.stop); });
  connect(worker, &QThread::finished, &wait, &QDialog::accept);
  worker->start();
  wait.exec();
  worker->wait();
  delete worker;
  if (wait.stop || result.cancelled) return;
  if (result.modify_document) {
    auto updated = util::UpsertBabelResultInBody(raw.toStdString(), index, block.code,
                                                 result.formatted_result);
    if (updated && session.RawBody() == raw) {
      session.Edit(Q(*updated), false);
      Refresh();
    } else
      QMessageBox::warning(this, "Org Babel",
                           Ui("Исходный блок изменился. Результат не вставлен."));
  }
  status_->setText(Q(result.notice));
}

void Window::ExternalEditor() {
  Flush();
  if (!session.Editable() || Busy()) return;
  QTemporaryDir tmp;
  auto name = tmp.filePath("body.org");
  auto before = session.RawBody();
  QFile file(name);
  if (!file.open(QIODevice::WriteOnly) || file.write(before.toUtf8()) != before.toUtf8().size())
    return;
  file.close();
  auto editor = qEnvironmentVariable("VISUAL", qEnvironmentVariable("EDITOR"));
  QStringList args;
  if (editor.isEmpty()) {
#ifdef Q_OS_WIN
    args = {"notepad.exe", name};
#else
    args = {"xdg-open", name};
#endif
  } else {
    auto cmd = util::BuildEditorCommand(Path(name), editor.toStdString());
    for (auto& part : cmd) args << Q(part);
  }
  if (args.isEmpty()) {
    QMessageBox::warning(this, Ui("Редактор"), Ui("Проверьте VISUAL или EDITOR."));
    return;
  }
  auto program = args.takeFirst();
  if (!QProcess::startDetached(program, args, DisplayPath(Workspace()))) {
    QMessageBox::warning(this, Ui("Редактор"), Ui("Проверьте VISUAL или EDITOR."));
    return;
  }
  if (QMessageBox::question(this, Ui("Внешний редактор"),
                            Ui("Сохраните изменения и закройте редактор. Применить новый текст?"),
                            QMessageBox::Yes | QMessageBox::No,
                            QMessageBox::No) != QMessageBox::Yes)
    return;
  if (!file.open(QIODevice::ReadOnly)) return;
  auto bytes = file.readAll();
  if (bytes.contains('\0') || S::fromUtf8(bytes).toUtf8() != bytes) {
    QMessageBox::warning(this, Ui("Редактор"), Ui("Ожидается текст UTF-8."));
    return;
  }
  session.Edit(S::fromUtf8(bytes.replace("\r\n", "\n")), false);
  Refresh();
}

void Window::EditProperty() {
  Flush();
  if (!session.Editable()) return;
  QDialog box(this);
  box.setWindowTitle(Ui("Свойство узла"));
  auto* layout = Col(&box, 18, 16, 12);
  QStringList names{"MODEL",      "PROFILE", "TEMPERATURE",    "MAX_TOKENS",       "THREAD",
                    "MERGE_MODE", "MODE",    "CONTEXT_WINDOW", "COMPACT_THRESHOLD"};
  static const QRegularExpression blocked(
      "^(ID|STATUS|MERGE_FROM|TOOL_.*|CHECKPOINT|.*(KEY|TOKEN|PASSWORD|SECRET).*)$");
  for (auto& [key, value] : session.Node()->properties)
    if (!blocked.match(Q(key).toUpper()).hasMatch()) names << Q(key);
  names.removeDuplicates();
  auto* select = Combo("property", names);
  select->setEditable(true);
  auto* value = Named(new QLineEdit, "propertyValue");
  auto update = [&] {
    auto old = org::GetProperty(*session.Node(), select->currentText().toStdString());
    value->setText(old ? Q(*old) : S());
  };
  connect(select, &QComboBox::currentTextChanged, &box, update);
  update();
  Field(layout, Ui("Свойство"), select);
  Field(layout, Ui("Значение"), value, Ui("Пустое значение удаляет свойство."));
  auto* row = RowIn(layout);
  row->addStretch();
  row->addWidget(Btn(Ui("Отмена"), "cancel", [&] { box.reject(); }));
  row->addWidget(Btn(
      Ui("Применить"), "applyProperty",
      [&] {
        static const QRegularExpression valid("^[A-Z_][A-Z_0-9-]*$");
        auto name = select->currentText().trimmed().toUpper();
        if (!valid.match(name).hasMatch() ||
            (blocked.match(name).hasMatch() && name != "MAX_TOKENS")) {
          QMessageBox::information(&box, Ui("Свойство"),
                                   Ui("Проверьте имя. Служебные поля доступны в исходнике Org."));
          return;
        }
        auto key = name.toStdString(), text = value->text().trimmed().toStdString();
        Change([&] {
          if (text.empty())
            org::RemoveNodeProperty(session.doc, session.current, key);
          else
            org::UpsertNodeProperties(session.doc, session.current, {{key, text}});
        });
        box.accept();
      },
      "primary"));
  LimitDialog(&box, this, {520, 275});
  box.exec();
}
void Window::ToggleCheck() {
  Flush();
  if (!session.Editable() || !editor_->isVisible()) return;
  const int line = editor_->textCursor().blockNumber();
  auto lines = editor_->toPlainText().split('\n');
  static const QRegularExpression check(R"(^\s*(?:[-+*]|\d+[.)])\s+\[([ xX-])\])");
  auto match = check.match(lines[line]);
  if (!match.hasMatch()) return;
  lines[line][match.capturedStart(1)] = match.captured(1).toLower() == "x" ? ' ' : 'X';
  int total = 0, done = 0;
  for (auto& l : lines) {
    auto m = check.match(l);
    if (m.hasMatch()) {
      ++total;
      if (m.captured(1).toLower() == "x") ++done;
    }
  }
  static const QRegularExpression fraction(R"(\[\d*/\d*\])"), percent(R"(\[\d*%\])");
  auto progress = [&](S& t) {
    t.replace(fraction, "[" + Number(done) + "/" + Number(total) + "]");
    t.replace(percent, "[" + Number(100 * done / total) + "%]");
  };
  auto title = Q(session.Node()->title);
  progress(title);
  for (auto& line : lines) progress(line);
  Change([&] {
    org::SetNodeRawBody(session.doc, session.current,
                        org::EscapeOrgBodyHeadings(lines.join('\n').toStdString()));
    if (title != Q(session.Node()->title))
      org::RenameNode(session.doc, session.current, title.toStdString());
  });
  editor_->setTextCursor(QTextCursor(editor_->document()->findBlockByNumber(line)));
}
void Window::ToggleMark() {
  Flush();
  if (!session.Node()) return;
  auto& marks = session.marks;
  if (!std::erase(marks, session.current)) marks.push_back(session.current);
  FillTree();
  SyncInspector();
}

void Window::Complete() {
  if (!editor_->isVisible()) return;
  auto caret = editor_->textCursor();
  S left = caret.block().text().left(caret.positionInBlock());
  static const QRegularExpression token(R"((?:^|\s)([@/])([^\s]*)$)");
  auto match = token.match(left);
  const bool files = match.captured(1) == "@";
  QStringList options;
  if (completion_) completion_->deleteLater();
  auto* choices = new QCompleter(editor_);
  completion_ = choices;
  choices->setWidget(editor_);
  choices->setCaseSensitivity(Qt::CaseInsensitive);
  choices->setFilterMode(Qt::MatchContains);
  if (files) {
    auto folder = DisplayPath(Workspace());
    QDir dir(folder);
    QDirIterator entries(folder, QDir::Files | QDir::NoSymLinks | QDir::Readable,
                         QDirIterator::Subdirectories);
    QElapsedTimer timer;
    timer.start();
    while (entries.hasNext() && options.size() < 5000 && timer.elapsed() < 400) {
      auto name = entries.next();
      if (!llm::PolicyEngine::IsHardDeniedPath(Path(name))) options << dir.relativeFilePath(name);
    }
  } else {
    auto base = Path(QFileInfo(Catalog::SharedFile()).absolutePath());
    for (auto& skill : llm::DiscoverSkills(Workspace(), base / "skills")) options << Q(skill.name);
  }
  if (options.isEmpty()) {
    choices->deleteLater();
    return;
  }
  choices->setModel(new QStringListModel(options, choices));
  choices->setCompletionPrefix(match.captured(2));
  int start =
      match.hasMatch() ? caret.block().position() + int(match.capturedStart(1)) : caret.position();
  connect(choices, qOverload<const S&>(&QCompleter::activated), editor_,
          [this, files, start](const S& text) {
            auto cursor = editor_->textCursor();
            cursor.setPosition(start, QTextCursor::KeepAnchor);
            cursor.insertText(files ? "[[file:" + text + "]] " : "/" + text + " ");
            editor_->setTextCursor(cursor);
          });
  auto rect = editor_->cursorRect();
  rect.setWidth(qMin(475, editor_->width()));
  choices->complete(rect);
}
}  // namespace desktop
