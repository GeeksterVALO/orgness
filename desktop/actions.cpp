#include "window.hpp"
#include "source.hpp"
#include "runtime.hpp"

namespace desktop {
namespace {
S FileTypes() {
  return Ui("Org (*.org);;Все файлы (*)");
}
void Recent(QSettings& store, const S& path) {
  auto list = store.value("recent").toStringList();
  list.removeAll(path);
  list.prepend(path);
  store.setValue("recent", list.mid(0, 10));
}
}  // namespace

void Window::Store() {
  if (!isMaximized() && !isMinimized() && !isFullScreen()) prefs_.window = size();
  prefs_.Save(store_);
}
void Window::ResetState() {
  ResetRuntime();
  offsets_.clear();
  positions_.clear();
  folded_.clear();
  search_->clear();
  HideDrawer();
  inspector_ = 0;
  loading_ = true;
  source_->clear();
  editor_->clear();
  loading_ = false;
  Refresh();
}
bool Window::CanLeave() {
  Flush();
  if (Busy()) {
    if (QMessageBox::question(this, Ui("Активные запросы"), Ui("Остановить запросы и подагентов?"),
                              QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) != QMessageBox::Yes)
      return false;
    runtime_->manager.CancelAllAndJoin();
    runtime_->Poll();
    if (Busy()) {
      org::RecoverStaleRunningNodes(session.doc);
      runtime_->jobs.clear();
      Refresh();
    }
  }
  if (!session.Dirty()) {
    RememberTabs();
    return true;
  }
  auto answer = QMessageBox::question(
      this, Ui("Несохранённые изменения"), Ui("Сохранить изменения в ") + session.Name() + "?",
      QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
  return answer == QMessageBox::Discard || (answer == QMessageBox::Save && SaveFile());
}
void Window::closeEvent(QCloseEvent* event) {
  if (!CanLeave()) {
    event->ignore();
    return;
  }
  Store();
  event->accept();
}
void Window::dragEnterEvent(QDragEnterEvent* ev) {
  auto paths = ev->mimeData()->urls();
  if (paths.size() == 1 && paths.first().isLocalFile()) ev->acceptProposedAction();
}
void Window::dropEvent(QDropEvent* ev) {
  auto paths = ev->mimeData()->urls();
  if (paths.size() == 1 && paths.first().isLocalFile() && Open(paths.first().toLocalFile()))
    ev->acceptProposedAction();
}
bool Window::Open(const S& path) {
  if (path.isEmpty() || !CanLeave()) return false;
  auto error = session.Open(path);
  if (!error.isEmpty()) {
    QMessageBox::warning(this, Ui("Ошибка открытия"), error);
    return false;
  }
  Recent(store_, session.filename);
  RestoreTabs();
  ResetState();
  return true;
}
void Window::OpenDialog() {
  Open(QFileDialog::getOpenFileName(this, Ui("Открыть сессию"), prefs_.folder, FileTypes()));
}
bool Window::SaveFile(bool as) {
  Flush();
  S path = session.filename;
  for (;;) {
    if (as || path.isEmpty()) {
      QFileDialog dialog(this, Ui("Сохранить сессию"), path.isEmpty() ? prefs_.folder : path,
                         FileTypes());
      dialog.setAcceptMode(QFileDialog::AcceptSave);
      dialog.setDefaultSuffix("org");
      if (dialog.exec() != QDialog::Accepted) return false;
      path = dialog.selectedFiles().value(0);
      if (path.isEmpty()) return false;
    }
    auto result = session.Save(path);
    if (result.status == org::SaveStatus::ExternalConflict) {
      QMessageBox box(
          QMessageBox::Warning, Ui("Конфликт сохранения"),
          Ui("Файл изменён или перемещён. Перезапись заменит содержимое файла на диске.\n") + path,
          QMessageBox::NoButton, this);
      auto* copy = box.addButton(Ui("Сохранить копию…"), QMessageBox::AcceptRole);
      auto* replace = box.addButton(Ui("Перезаписать"), QMessageBox::DestructiveRole);
      box.setDefaultButton(box.addButton(Ui("Отмена"), QMessageBox::RejectRole));
      box.exec();
      if (box.clickedButton() == copy) {
        as = true;
        continue;
      }
      if (box.clickedButton() != replace) return false;
      result = session.Save(path, true);
    }
    if (result.status != org::SaveStatus::Ok) {
      QMessageBox::warning(this, Ui("Ошибка записи"), Q(result.error));
      return false;
    }
    Recent(store_, session.filename);
    RememberTabs();
    SyncTitle();
    SyncInspector();
    return true;
  }
}
void Window::SettingsPage(int page) {
  Flush();
  HideDrawer();
  Settings dialog(this, prefs_, profiles, page);
  if (dialog.exec() != QDialog::Accepted) return;
  bool reset = profiles != dialog.catalog || prefs_.trusted != dialog.prefs.trusted ||
               prefs_.tools != dialog.prefs.tools || prefs_.notes != dialog.prefs.notes;
  if (reset && Busy()) {
    QMessageBox::information(this, Ui("Настройки"),
                             Ui("Дождитесь окончания запросов перед сменой провайдера."));
    return;
  }
  prefs_ = dialog.prefs;
  if (reset) ResetRuntime();
  profiles = dialog.catalog;
  profiles.Save(store_);
  Store();
  Refresh();
}
void Window::PickProfile() {
  Flush();
  QStringList names{Ui("Наследовать")};
  const auto config = profiles.Config();
  for (auto& p : config.profiles) names << Q(p.name);
  if (names.size() == 1) {
    SettingsPage();
    return;
  }
  QDialog dialog(this);
  dialog.setWindowTitle(Ui("Профиль API"));
  auto* layout = Col(&dialog, 18, 17, 14);
  QStringList scopes{Ui("Этот файл")};
  if (session.Editable()) scopes << Ui("Этот узел и потомки");
  auto* scope = Combo("scope", scopes);
  auto* name = Combo("profileName", names);
  auto sync = [&] {
    auto value = scope->currentIndex() ? org::GetProperty(*session.Node(), "PROFILE")
                                       : session.doc.GetFileKeyword("PROFILE");
    name->setCurrentIndex(value ? qMax(0, int(names.indexOf(Q(*value)))) : 0);
  };
  connect(scope, &QComboBox::currentIndexChanged, &dialog, sync);
  sync();
  Field(layout, Ui("Область действия"), scope);
  Field(layout, Ui("Профиль"), name, Ui("Явные настройки узла имеют приоритет."));
  auto* row = RowIn(layout);
  row->addWidget(Btn(Ui("Настройки"), "configure", [&] { dialog.done(2); }));
  row->addStretch();
  row->addWidget(Btn(Ui("Отмена"), "cancel", [&] { dialog.reject(); }));
  row->addWidget(Btn(Ui("Применить"), "apply", [&] { dialog.accept(); }, "primary"));
  LimitDialog(&dialog, this, {450, 275});
  int choice = dialog.exec();
  if (choice == 2) {
    SettingsPage(1);
    return;
  }
  if (choice != QDialog::Accepted) return;
  profiles.agent = -1;
  profiles.Save(store_);
  auto value = name->currentIndex() ? name->currentText().toStdString() : Id();
  Change([&] {
    if (!scope->currentIndex())
      org::UpsertFileKeyword(session.doc, "PROFILE", value);
    else if (value.empty())
      org::RemoveNodeProperty(session.doc, session.current, "PROFILE");
    else
      org::UpsertNodeProperties(session.doc, session.current, {{"PROFILE", value}});
  });
}

void Window::RequestTurn(bool send, bool compact) {
  runtime_->Review(send, compact);
}
void Window::Change(std::function<void()> action) {
  Flush();
  session.Modify(std::move(action));
  Refresh();
}
void Window::NewTurn(bool branch) {
  Flush();
  session.NewTurn(branch);
  SetMode(false);
  editor_->setFocus();
}
void Window::Undo(bool redo) {
  if (Busy()) return;
  Flush();
  session.Restore(redo);
  org::RecoverStaleRunningNodes(session.doc);
  Refresh();
}
void Window::EditTag(S tag) {
  Change([&] { org::ToggleNodeTag(session.doc, session.current, tag.toStdString()); });
}
void Window::Rename() {
  Flush();
  if (!session.Node()) return;
  bool ok = false;
  auto title = QInputDialog::getText(this, Ui("Заголовок"), Ui("Название узла"), QLineEdit::Normal,
                                     Q(session.Node()->title), &ok);
  if (ok) Change([&] { org::RenameNode(session.doc, session.current, title.toStdString()); });
}

void Window::Agenda() {
  Flush();
  QDialog dialog(this);
  dialog.setWindowTitle(Ui("Расписание"));
  auto* layout = Col(&dialog, 17, 16, 12);
  layout->addWidget(Label(Ui("Расписание файла"), 18, c.text, true));
  auto* list = new QListWidget;
  layout->addWidget(list, 1);
  for (auto& [id, node] : session.doc.nodes) {
    auto dates = org::ExtractNodePlanning(session.doc, node);
    auto append = [&](const std::optional<org::OrgTimestamp>& date, S name) {
      if (!date) return;
      auto* item = new QListWidgetItem(
          Q(org::FormatOrgTimestamp(*date)) + "   " + name + "   " + Caption(node), list);
      item->setData(Qt::UserRole, Q(id));
    };
    append(dates.scheduled, Ui("План"));
    append(dates.deadline, Ui("Срок"));
  }
  list->sortItems();
  list->setCurrentRow(0);
  if (!list->count())
    layout->addWidget(
        Paragraph(Ui("Дат пока нет. Откройте меню узла и выберите «Запланировать».")));
  connect(list, &QListWidget::itemActivated, &dialog, &QDialog::accept);
  auto* row = RowIn(layout);
  row->addWidget(Paragraph(Ui("Для автозапуска включите запрос в меню узла."), 13, c.muted), 1);
  row->addWidget(Btn(Ui("Закрыть"), "cancel", [&] { dialog.reject(); }));
  auto* go = Btn(Ui("Перейти"), "go", [&] { dialog.accept(); }, "primary");
  go->setEnabled(list->count() > 0);
  row->addWidget(go);
  LimitDialog(&dialog, this, {760, 540});
  if (dialog.exec() == QDialog::Accepted && list->currentItem())
    Select(list->currentItem()->data(Qt::UserRole).toString().toStdString(), true);
}
void Window::Menu() {
  QMenu menu(this);
  menu.addAction(Ui("Новая сессия\tCtrl+Shift+N"), this, [this] {
    if (CanLeave()) {
      session.Reset();
      ResetState();
    }
  });
  menu.addAction(Ui("Открыть…\tCtrl+O"), this, [this] { OpenDialog(); });
  menu.addAction(Ui("Сессии…\tCtrl+P"), this, [this] { Sessions(); });
  menu.addAction(Ui("Из шаблона…"), this, [this] { NewFromTemplate(); });
  menu.addAction(Ui("Поиск по сессиям…"), this, [this] { FindInSessions(); });
  auto* recent = menu.addMenu(Ui("Недавние"));
  for (auto path : store_.value("recent").toStringList())
    recent->addAction(QDir::toNativeSeparators(path), this, [this, path] { Open(path); });
  recent->setEnabled(!recent->isEmpty());
  menu.addAction(Ui("Сохранить\tCtrl+S"), this, [this] { SaveFile(); });
  menu.addAction(Ui("Сохранить как…\tCtrl+Shift+S"), this, [this] { SaveFile(true); });
  menu.addSeparator();
  menu.addAction(Ui("Отменить в документе\tAlt+Z"), this, [this] { Undo(false); });
  menu.addAction(Ui("Повторить\tAlt+Shift+Z"), this, [this] { Undo(true); });
  menu.addAction(Ui("Запуски и процессы"), this, [this] { ShowActivities(); });
  menu.addAction(Ui("Настройки инструментов…"), this, [this] { SettingsPage(5); });
  menu.addAction(Ui("Контрольные точки…\tAlt+R"), this, [this] { Revert(); });
  menu.addAction(Ui("Расписание"), this, [this] { Agenda(); });
  menu.addAction(Ui("Настройки…\tCtrl+,"), this, [this] { SettingsPage(); });
  menu.addAction(Ui("Справка и клавиши…\tF1"), this, [this] { ShowHelp(); });
  menu.addAction(English() ? "Русский\tAlt+T" : "English\tAlt+T", this, [this] { Language(); });
  menu.addAction(Ui("Выход"), this, &QWidget::close);
  menu.exec(mapToGlobal(QPoint(8, 46)));
}
void Window::NodeMenu() {
  Flush();
  QMenu menu(this);
  menu.addAction(Ui("Новый ход\tCtrl+N"), this, [this] { NewTurn(false); });
  menu.addAction(Ui("Ответвить\tCtrl+B"), this, [this] { NewTurn(true); });
  auto add = [&](const S& label, Kind kind) {
    menu.addAction(label, this, [this, kind] {
      Change(
          [&] { session.Select(org::AddChildNode(session.doc, session.current, kind, ""), true); });
      SetMode(false);
    });
  };
  add(Ui("Добавить раздел"), Kind::Raw);
  add(Ui("Добавить SYSTEM"), Kind::System);
  if (session.Node()) {
    menu.addSeparator();
    if (session.Editable()) {
      auto* edit = menu.addMenu(Ui("Редактирование"));
      edit->addAction(Ui("Свойство…\tAlt+L"), this, [this] { EditProperty(); });
      edit->addAction(Ui("Открыть в редакторе…\tAlt+E"), this, [this] { ExternalEditor(); });
      edit->addAction(Ui("Выполнить блок…\tCtrl+R"), this, [this] { RunBlock(); });
      edit->addAction(Ui("Прикрепить файл…\tAlt+A"), this, [this] { Attach(false); });
      edit->addAction(Ui("Вставить PNG\tAlt+P"), this, [this] { Attach(true); });
      edit->addAction(Ui("Отметить пункт\tCtrl+Shift+X"), this, [this] { ToggleCheck(); });
    }
    menu.addAction(Ui("Заголовок…"), this, [this] { Rename(); });
    menu.addAction(Ui("Сменить статус TODO"), this, [this] {
      Change([&] { org::CycleNodeTodoKeyword(session.doc, session.current); });
    });
    menu.addAction(Ui("Запланировать…"), this, [this] { Schedule(); });
    if (session.Prompt())
      menu.addAction(runtime_->alarms.contains(session.current) ? Ui("Отключить запуск")
                                                                : Ui("Запускать по расписанию…"),
                     this, [this] { Arm(); });
    menu.addAction(Ui("Срок…"), this, [this] { Schedule(true); });
    menu.addAction(Ui("Закрепить / открепить"), this, [this] { EditTag("pin"); });
    menu.addAction(Ui("Переключить noexport"), this, [this] { EditTag("noexport"); });
    menu.addAction(Ui("Слияние…"), this, [this] {
      inspector_ = 2;
      SyncInspector();
      if (!SideVisible(1)) Toggle(1);
    });
    menu.addAction(Ui("Сжать контекст в SUMMARY…"), this, [this] { RequestTurn(true, true); });
    menu.addSeparator();
    auto* moves = menu.addMenu(Ui("Переместить"));
    for (int dir : {-1, 1})
      moves->addAction(dir < 0 ? Ui("Вверх") : Ui("Вниз"), this, [this, dir] {
        Change([&] { org::MoveSubtree(session.doc, session.current, dir); });
      });
    moves->addAction(Ui("На уровень выше"), this, [this] {
      Change([&] { org::PromoteSubtree(session.doc, session.current); });
    });
    moves->addAction(Ui("Вложить"), this,
                     [this] { Change([&] { org::DemoteSubtree(session.doc, session.current); }); });
    menu.addAction(Ui("Удалить поддерево…"), this, [this] {
      if (Busy()) return;
      if (QMessageBox::question(this, Ui("Удаление"), Ui("Удалить узел и всех его потомков?"),
                                QMessageBox::Yes | QMessageBox::No,
                                QMessageBox::No) == QMessageBox::Yes)
        Change([&] { org::DeleteSubtree(session.doc, session.current); });
    });
  }
  menu.exec(QCursor::pos());
}
}  // namespace desktop
