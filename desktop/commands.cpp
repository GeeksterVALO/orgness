#include "window.hpp"
#include "source.hpp"
#include "runtime.hpp"
#include "ui/session_manager.hpp"

namespace desktop {
namespace ui = orgness::ui;

void Window::WireCommands() {
  Shortcut(this, "Alt+T", [this] { Language(); });
  Shortcut(this, "Alt+L", [this] { EditProperty(); });
  Shortcut(this, "Alt+E", [this] { ExternalEditor(); });
  Shortcut(this, "Ctrl+R", [this] { RunBlock(); });
  Shortcut(this, "Alt+A", [this] { Attach(false); });
  Shortcut(this, "Alt+P", [this] { Attach(true); });
  Shortcut(this, "Alt+I", [this] {
    Flush();
    prefs_.media = !prefs_.media;
    Store();
    Refresh();
  });
  Shortcut(this, "Ctrl+Space", [this] { Complete(); });
  Shortcut(this, "Ctrl+Shift+X", [this] { ToggleCheck(); });
  Shortcut(this, "Ctrl+Shift+F", [this] { FindInSessions(); });
  Shortcut(this, "F1", [this] { ShowHelp(); });
  Shortcut(this, "Ctrl+Shift+M", [this] { ToggleMark(); });
  Shortcut(this, "Ctrl+U", [this] { Undo(true); });
  auto* edit = new QShortcut(QKeySequence(Qt::Key_I), tree_);
  edit->setContext(Qt::WidgetShortcut);
  connect(edit, &QShortcut::activated, this, [this] {
    if (session.Editable()) {
      SetMode(false);
      editor_->setFocus();
    }
  });
  auto* mark = new QShortcut(QKeySequence(Qt::Key_Space), tree_);
  mark->setContext(Qt::WidgetShortcut);
  connect(mark, &QShortcut::activated, this, [this] { ToggleMark(); });
  auto* todo = new QShortcut(QKeySequence(Qt::Key_T), tree_);
  todo->setContext(Qt::WidgetShortcut);
  connect(todo, &QShortcut::activated, this,
          [this] { Change([&] { org::CycleNodeTodoKeyword(session.doc, session.current); }); });
  auto* global = new QShortcut(QKeySequence("Shift+Tab"), tree_);
  global->setContext(Qt::WidgetShortcut);
  connect(global, &QShortcut::activated, this, [this] {
    if (!folded_.isEmpty())
      tree_->expandAll();
    else
      tree_->collapseAll();
  });
  auto* fold = new QShortcut(QKeySequence(Qt::Key_Tab), tree_);
  fold->setContext(Qt::WidgetShortcut);
  connect(fold, &QShortcut::activated, this, [this] {
    if (auto* item = tree_->currentItem()) item->setExpanded(!item->isExpanded());
  });
  connect(editor_, &QPlainTextEdit::textChanged, this, [this] {
    if (loading_ || !editor_->hasFocus()) return;
    auto c = editor_->textCursor();
    auto text = c.block().text().left(c.positionInBlock());
    if (text == "/" || text == "@" || text.endsWith(" @"))
      QTimer::singleShot(0, this, [this] { Complete(); });
  });
}

void Window::ShowHelp() {
  QDialog box(this);
  box.setWindowTitle("Orgness");
  auto* layout = Col(&box, 18, 16, 12);
  layout->addWidget(Label(Ui("Клавиши и команды"), 20, c.text, true));
  auto* list = new QListWidget;
  layout->addWidget(list, 1);
  for (auto* row : {Ui("Ctrl+O   Открыть документ"),
                    Ui("Ctrl+S   Сохранить"),
                    Ui("Ctrl+Shift+N   Новая сессия"),
                    Ui("Ctrl+P / Alt+H   Сессии и шаблоны"),
                    Ui("Ctrl+Shift+F   Поиск по сессиям"),
                    Ui("Ctrl+1 / Ctrl+2   Чтение и Org"),
                    Ui("Ctrl+N / Ctrl+B   Продолжить или создать ветку"),
                    Ui("Ctrl+Tab   Следующая вкладка"),
                    Ui("Ctrl+F / Alt+F   Поиск в дереве, :tag, r:merge, s:todo"),
                    Ui("Пробел в дереве / Ctrl+Shift+M   Отметить ветку"),
                    Ui("Alt+M   Слияние"),
                    Ui("Alt+K / Alt+X   pin и noexport"),
                    Ui("Alt+S / Alt+O   Запланировать или открыть расписание"),
                    Ui("Alt+G / Alt+L   Профиль или свойство"),
                    Ui("Ctrl+Space   Дополнение /навык или @файл"),
                    Ui("Alt+U   Режим плана"),
                    Ui("Alt+Enter / Ctrl+Enter   Проверить и отправить"),
                    Ui("Ctrl+G   Остановить запрос и подагентов"),
                    Ui("Alt+R   Вернуть контрольную точку"),
                    Ui("Ctrl+R   Выполнить блок кода"),
                    Ui("Alt+E   Внешний редактор"),
                    Ui("Ctrl+Shift+X   Переключить флажок"),
                    Ui("Alt+A / Alt+P   Прикрепить файл или PNG"),
                    Ui("Alt+I   Показывать изображения"),
                    Ui("Alt+Z / Alt+Shift+Z   Отменить или повторить изменение документа"),
                    Ui("Ctrl+,   Настройки"),
                    Ui("Alt+T   Сменить язык"),
                    "/plan    /compact    /clear-thread    /grill-me"})
    list->addItem(row);
  layout->addWidget(Btn(Ui("Закрыть"), "closeHelp", [&] { box.accept(); }));
  LimitDialog(&box, this, {670, 660});
  box.exec();
}

void Window::NewFromTemplate() {
  auto dir = Path(QFileInfo(Catalog::SharedFile()).absolutePath()) / "templates";
  auto templates = ui::DiscoverSessionTemplates(dir);
  QDialog box(this);
  box.setWindowTitle(Ui("Сессия из шаблона"));
  auto* layout = Col(&box, 17, 15, 12);
  QStringList labels;
  for (auto& t : templates) labels << Q(t.name);
  auto* type = Combo("template", labels);
  Field(layout, Ui("Шаблон"), type);
  auto* title = Named(new QLineEdit, "sessionTitle");
  Field(layout, Ui("Название"), title);
  auto* folder = new QLineEdit(prefs_.folder);
  Field(layout, Ui("Папка сессии"), folder);
  auto* cwd = new QLineEdit(DisplayPath(Workspace()));
  Field(layout, Ui("Рабочая папка"), cwd);
  auto* preview = new QPlainTextEdit;
  preview->setReadOnly(true);
  layout->addWidget(preview, 1);
  auto update = [&] {
    preview->setPlainText(Q(ui::ExpandSessionTemplate(
        templates[type->currentIndex()].content, title->text().toStdString(),
        cwd->text().toStdString(), QDate::currentDate().toString(Qt::ISODate).toStdString())));
  };
  connect(type, &QComboBox::currentIndexChanged, &box, update);
  connect(title, &QLineEdit::textChanged, &box, update);
  connect(cwd, &QLineEdit::textChanged, &box, update);
  update();
  auto* actions = RowIn(layout);
  actions->addStretch();
  actions->addWidget(Btn(Ui("Отмена"), "cancel", [&] { box.reject(); }));
  actions->addWidget(Btn(Ui("Создать"), "createSession", [&] { box.accept(); }, "primary"));
  LimitDialog(&box, this, {630, 600});
  if (box.exec() != QDialog::Accepted || folder->text().trimmed().isEmpty()) return;
  std::filesystem::path path;
  Id error;
  if (!ui::CreateSessionFromTemplate(templates[type->currentIndex()], Path(folder->text()),
                                     title->text().trimmed().toStdString(),
                                     cwd->text().toStdString(), profiles.fallback.toStdString(),
                                     path, &error)) {
    QMessageBox::warning(this, Ui("Ошибка"), Q(error));
    return;
  }
  Open(DisplayPath(path));
}

void Window::FindInSessions() {
  QDialog box(this);
  box.setWindowTitle(Ui("Поиск по сессиям"));
  auto* layout = Col(&box, 15, 15, 12);
  auto* search = Named(new QLineEdit, "across");
  search->setPlaceholderText(Ui("Текст или название узла"));
  auto* row = RowIn(layout);
  row->addWidget(search, 1);
  auto* list = new QListWidget;
  layout->addWidget(list, 1);
  auto* hint = Paragraph(Ui("Поиск в текущей папке, папке сессий и недавних файлах."), 13, c.muted);
  layout->addWidget(hint);
  auto run = [&] {
    if (search->text().trimmed().isEmpty()) return;
    list->clear();
    QStringList paths = store_.value("recent").toStringList();
    QStringList dirs{prefs_.folder};
    if (!session.filename.isEmpty()) dirs << QFileInfo(session.filename).absolutePath();
    auto config = profiles.Config();
    if (config.GetDefault("SESSIONS_DIR")) dirs << DisplayPath(ui::ResolveSessionsDir(config));
    dirs.removeDuplicates();
    for (auto& folder : dirs)
      for (auto& info : QDir(folder).entryInfoList({"*.org"}, QDir::Files | QDir::NoSymLinks))
        paths << info.absoluteFilePath();
    paths.removeDuplicates();
    std::vector<std::filesystem::path> files;
    for (auto& p : paths)
      if (QFileInfo(p).isFile()) files.push_back(Path(p));
    auto hits = ui::SearchAcrossSessions(search->text().trimmed().toStdString(), files, 200);
    for (auto& hit : hits) {
      auto* entry = new QListWidgetItem(
          Q(hit.file_title) + "    ·    " + Q(hit.heading) + "\n" + Q(hit.snippet), list);
      entry->setData(Qt::UserRole, DisplayPath(hit.file_path));
      entry->setData(Qt::UserRole + 1, Q(hit.node_id));
    }
    hint->setText(Ui("Совпадений   ") + Number(list->count()));
    list->setCurrentRow(0);
  };
  row->addWidget(Btn(Ui("Найти"), "find", run, "primary"));
  connect(search, &QLineEdit::returnPressed, &box, run);
  connect(list, &QListWidget::itemActivated, &box, &QDialog::accept);
  layout->addWidget(Btn(Ui("Перейти"), "openHit", [&] {
    if (list->currentItem()) box.accept();
  }));
  LimitDialog(&box, this, {760, 550});
  if (box.exec() != QDialog::Accepted || !list->currentItem()) return;
  auto path = list->currentItem()->data(Qt::UserRole).toString();
  auto id = list->currentItem()->data(Qt::UserRole + 1).toString().toStdString();
  if ((session.filename == path || Open(path)) && session.doc.Find(id)) Select(id, true);
}
}  // namespace desktop
