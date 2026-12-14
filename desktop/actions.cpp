#include "window.hpp"
#include "source.hpp"
#include "request.hpp"

namespace desktop {
namespace {
const S fileTypes = "Org (*.org);;Все файлы (*)";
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
  if (!session.Dirty()) {
    RememberTabs();
    return true;
  }
  auto answer = QMessageBox::question(
      this, "Несохранённые изменения", "Сохранить изменения в " + session.Name() + "?",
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
    QMessageBox::warning(this, "Ошибка открытия", error);
    return false;
  }
  Recent(store_, session.filename);
  RestoreTabs();
  ResetState();
  return true;
}
void Window::OpenDialog() {
  Open(QFileDialog::getOpenFileName(this, "Открыть сессию", prefs_.folder, fileTypes));
}
bool Window::SaveFile(bool as) {
  Flush();
  S path = session.filename;
  for (;;) {
    if (as || path.isEmpty()) {
      QFileDialog dialog(this, "Сохранить сессию", path.isEmpty() ? prefs_.folder : path,
                         fileTypes);
      dialog.setAcceptMode(QFileDialog::AcceptSave);
      dialog.setDefaultSuffix("org");
      if (dialog.exec() != QDialog::Accepted) return false;
      path = dialog.selectedFiles().value(0);
      if (path.isEmpty()) return false;
    }
    auto result = session.Save(path);
    if (result.status == org::SaveStatus::ExternalConflict) {
      QMessageBox box(
          QMessageBox::Warning, "Конфликт сохранения",
          "Файл изменён или перемещён. Перезапись заменит содержимое файла на диске.\n" + path,
          QMessageBox::NoButton, this);
      auto* copy = box.addButton("Сохранить копию…", QMessageBox::AcceptRole);
      auto* replace = box.addButton("Перезаписать", QMessageBox::DestructiveRole);
      box.setDefaultButton(box.addButton("Отмена", QMessageBox::RejectRole));
      box.exec();
      if (box.clickedButton() == copy) {
        as = true;
        continue;
      }
      if (box.clickedButton() != replace) return false;
      result = session.Save(path, true);
    }
    if (result.status != org::SaveStatus::Ok) {
      QMessageBox::warning(this, "Ошибка записи", Q(result.error));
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
  prefs_ = dialog.prefs;
  profiles = dialog.catalog;
  profiles.Save(store_);
  Store();
  Refresh();
}
void Window::PickProfile() {
  Flush();
  QStringList names{"Наследовать"};
  const auto config = profiles.Config();
  for (auto& p : config.profiles) names << Q(p.name);
  if (names.size() == 1) {
    SettingsPage();
    return;
  }
  QDialog dialog(this);
  dialog.setWindowTitle("Профиль API");
  auto* layout = Col(&dialog, 18, 17, 14);
  QStringList scopes{"Этот файл"};
  if (session.Editable()) scopes << "Этот узел и потомки";
  auto* scope = Combo("scope", scopes);
  auto* name = Combo("profileName", names);
  auto sync = [&] {
    auto value = scope->currentIndex() ? org::GetProperty(*session.Node(), "PROFILE")
                                       : session.doc.GetFileKeyword("PROFILE");
    name->setCurrentIndex(value ? qMax(0, int(names.indexOf(Q(*value)))) : 0);
  };
  connect(scope, &QComboBox::currentIndexChanged, &dialog, sync);
  sync();
  Field(layout, "Область действия", scope);
  Field(layout, "Профиль", name, "Явные настройки узла имеют приоритет.");
  auto* row = RowIn(layout);
  row->addWidget(Btn("Настройки", "configure", [&] { dialog.done(2); }));
  row->addStretch();
  row->addWidget(Btn("Отмена", "cancel", [&] { dialog.reject(); }));
  row->addWidget(Btn("Применить", "apply", [&] { dialog.accept(); }, "primary"));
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
  Flush();
  if (!session.Node()) return;
  if (send && !compact &&
      (!session.Prompt() || org::HasTag(*session.Node(), "noexport") ||
       (session.Node()->kind == Kind::User && session.RawBody().trimmed().isEmpty() &&
        session.Node()->title.empty()))) {
    QMessageBox::information(this, "Запрос",
                             "Выберите непустой узел USER или MERGE без тега noexport.");
    return;
  }
  auto cfg = profiles.Resolve(session);
  Request request;
  request.config = cfg.config;
  request.context = session.Context(cfg.config.merge_leaf_only);
  if (compact) {
    if (request.context.messages.empty()) {
      QMessageBox::information(this, "Сжатие", "В этой ветке нет сообщений для сжатия.");
      return;
    }
    request.context = llm::BuildCompactionRequest(request.context);
  }
  request.cli.input = Transcript(request.context);
  request.cli.agent = profiles.agent;
  if (profiles.agent >= 0) {
    request.cli.executable = profiles.Executable(profiles.agent);
    request.cli.folder =
        session.filename.isEmpty() ? QDir::homePath() : QFileInfo(session.filename).absolutePath();
  } else {
    if (send && !cfg.Ok()) {
      if (!cfg.error.starts_with("MODEL is not set"))
        QMessageBox::warning(this, "Профиль API", Q(cfg.error));
      SettingsPage(profiles.Config().profiles.empty() ? 0 : 1);
      return;
    }
    request.ask = profiles.AskKey(cfg.config);
  }
  if (send) {
    auto error = request.Problem();
    if (!error.isEmpty()) {
      QMessageBox::warning(this, "Запрос", error);
      return;
    }
  }
  RequestDialog dialog(this, std::move(request), send);
  if (dialog.exec() != QDialog::Accepted || !send) return;
  auto model = profiles.agent >= 0 ? commands[profiles.agent] : Q(cfg.config.model);
  if (compact)
    session.Summarize(dialog.result.text, model);
  else
    session.Respond(dialog.result.text, model, dialog.result.thinking);
  Refresh();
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
  Flush();
  session.Restore(redo);
  Refresh();
}
void Window::EditTag(S tag) {
  Change([&] { org::ToggleNodeTag(session.doc, session.current, tag.toStdString()); });
}
void Window::Rename() {
  Flush();
  if (!session.Node()) return;
  bool ok = false;
  auto title = QInputDialog::getText(this, "Заголовок", "Название узла", QLineEdit::Normal,
                                     Q(session.Node()->title), &ok);
  if (ok) Change([&] { org::RenameNode(session.doc, session.current, title.toStdString()); });
}
void Window::Schedule(bool deadline) {
  Flush();
  if (!session.Node()) return;
  const auto planning = org::ExtractNodePlanning(session.doc, *session.Node());
  auto stamp = deadline ? planning.deadline : planning.scheduled;
  S value = stamp ? Q(org::FormatOrgTimestamp(*stamp)) : QDate::currentDate().toString(Qt::ISODate);
  bool ok = false;
  value = QInputDialog::getText(this, deadline ? "Срок" : "Запланировать",
                                "ГГГГ-ММ-ДД ЧЧ:ММ. Оставьте поле пустым для удаления.",
                                QLineEdit::Normal, value, &ok)
              .trimmed();
  if (!ok) return;
  stamp = org::ParseUserScheduleInput(value.toStdString(), std::chrono::system_clock::now());
  if (!stamp && !value.isEmpty()) {
    QMessageBox::warning(this, "Дата", "Не удалось разобрать дату.");
    return;
  }
  Change([&] {
    if (deadline)
      org::SetNodeDeadline(session.doc, session.current, stamp);
    else
      org::SetNodeScheduled(session.doc, session.current, stamp);
  });
}
void Window::Agenda() {
  Flush();
  QDialog dialog(this);
  dialog.setWindowTitle("Расписание");
  auto* layout = Col(&dialog, 17, 16, 12);
  layout->addWidget(Label("Расписание файла", 18, c.text, true));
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
    append(dates.scheduled, "План");
    append(dates.deadline, "Срок");
  }
  list->sortItems();
  list->setCurrentRow(0);
  if (!list->count())
    layout->addWidget(Paragraph("Дат пока нет. Откройте меню узла и выберите «Запланировать»."));
  connect(list, &QListWidget::itemActivated, &dialog, &QDialog::accept);
  auto* row = RowIn(layout);
  row->addWidget(Paragraph("Переход к узлу без автоматического запуска.", 13, c.muted), 1);
  row->addWidget(Btn("Закрыть", "cancel", [&] { dialog.reject(); }));
  auto* go = Btn("Перейти", "go", [&] { dialog.accept(); }, "primary");
  go->setEnabled(list->count() > 0);
  row->addWidget(go);
  LimitDialog(&dialog, this, {760, 540});
  if (dialog.exec() == QDialog::Accepted && list->currentItem())
    Select(list->currentItem()->data(Qt::UserRole).toString().toStdString(), true);
}
void Window::Menu() {
  QMenu menu(this);
  menu.addAction("Новая сессия\tCtrl+Shift+N", this, [this] {
    if (CanLeave()) {
      session.Reset();
      ResetState();
    }
  });
  menu.addAction("Открыть…\tCtrl+O", this, [this] { OpenDialog(); });
  menu.addAction("Сессии…\tCtrl+P", this, [this] { Sessions(); });
  auto* recent = menu.addMenu("Недавние");
  for (auto path : store_.value("recent").toStringList())
    recent->addAction(QDir::toNativeSeparators(path), this, [this, path] { Open(path); });
  recent->setEnabled(!recent->isEmpty());
  menu.addAction("Сохранить\tCtrl+S", this, [this] { SaveFile(); });
  menu.addAction("Сохранить как…\tCtrl+Shift+S", this, [this] { SaveFile(true); });
  menu.addSeparator();
  menu.addAction("Отменить в документе\tAlt+Z", this, [this] { Undo(false); });
  menu.addAction("Повторить\tAlt+Shift+Z", this, [this] { Undo(true); });
  menu.addAction("Расписание", this, [this] { Agenda(); });
  menu.addAction("Настройки…\tCtrl+,", this, [this] { SettingsPage(); });
  menu.addAction("Выход", this, &QWidget::close);
  menu.exec(mapToGlobal(QPoint(8, 46)));
}
void Window::NodeMenu() {
  Flush();
  QMenu menu(this);
  menu.addAction("Новый ход\tCtrl+N", this, [this] { NewTurn(false); });
  menu.addAction("Ответвить\tCtrl+B", this, [this] { NewTurn(true); });
  auto add = [&](const S& label, Kind kind) {
    menu.addAction(label, this, [this, kind] {
      Change(
          [&] { session.Select(org::AddChildNode(session.doc, session.current, kind, ""), true); });
      SetMode(false);
    });
  };
  add("Добавить раздел", Kind::Raw);
  add("Добавить SYSTEM", Kind::System);
  if (session.Node()) {
    menu.addSeparator();
    menu.addAction("Заголовок…", this, [this] { Rename(); });
    menu.addAction("Сменить статус TODO", this, [this] {
      Change([&] { org::CycleNodeTodoKeyword(session.doc, session.current); });
    });
    menu.addAction("Запланировать…", this, [this] { Schedule(); });
    menu.addAction("Срок…", this, [this] { Schedule(true); });
    menu.addAction("Закрепить / открепить", this, [this] { EditTag("pin"); });
    menu.addAction("Переключить noexport", this, [this] { EditTag("noexport"); });
    menu.addAction("Слияние…", this, [this] {
      inspector_ = 2;
      SyncInspector();
      if (!SideVisible(1)) Toggle(1);
    });
    menu.addAction("Сжать контекст в SUMMARY…", this, [this] { RequestTurn(true, true); });
    menu.addSeparator();
    auto* moves = menu.addMenu("Переместить");
    for (int dir : {-1, 1})
      moves->addAction(dir < 0 ? "Вверх" : "Вниз", this, [this, dir] {
        Change([&] { org::MoveSubtree(session.doc, session.current, dir); });
      });
    moves->addAction("На уровень выше", this, [this] {
      Change([&] { org::PromoteSubtree(session.doc, session.current); });
    });
    moves->addAction("Вложить", this,
                     [this] { Change([&] { org::DemoteSubtree(session.doc, session.current); }); });
    menu.addAction("Удалить поддерево…", this, [this] {
      if (QMessageBox::question(this, "Удаление", "Удалить узел и всех его потомков?",
                                QMessageBox::Yes | QMessageBox::No,
                                QMessageBox::No) == QMessageBox::Yes)
        Change([&] { org::DeleteSubtree(session.doc, session.current); });
    });
  }
  menu.exec(QCursor::pos());
}
}  // namespace desktop
