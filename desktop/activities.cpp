#include "runtime.hpp"
#include "window.hpp"
#include "source.hpp"
#include "util/checkpoints.hpp"
#include "util/file_kind.hpp"

namespace desktop {
namespace {
QString CheckpointLabel(const orgness::util::CheckpointMeta& m) {
  return Q(m.timestamp) + "   " + Q(m.rel_path);
}
}  // namespace
Window::~Window() = default;
void Window::ResetRuntime() {
  runtime_ = std::make_unique<Runtime>(*this);
}
bool Window::Busy() const {
  return runtime_ && runtime_->Busy();
}
void Window::CancelRun() {
  runtime_->Cancel(session.current);
}
void Window::TogglePlan() {
  runtime_->plan = !runtime_->plan;
  RefreshActivity();
  SyncInspector();
}
void Window::RefreshActivity() {
  source_->setReadOnly(Busy());
  plan_button_->setChecked(runtime_->plan);
  const int count = int(runtime_->jobs.size());
  auto wake = org::NextScheduledWakeup(session.doc, std::chrono::system_clock::now());
  S title = count ? Ui("В работе  ") + Number(count) : Ui("Запуски");
  if (!runtime_->alarms.empty()) title += "   ◷ " + Number(int(runtime_->alarms.size()));
  activity_->setText(title);
  activity_->setToolTip(
      wake ? Ui("Ближайшее время   ") +
                 QDateTime::fromSecsSinceEpoch(std::chrono::system_clock::to_time_t(*wake))
                     .toString("dd.MM hh:mm")
           : Ui("Агенты, процессы и расписание"));
  activity_->setVisible(width() >= 965 || count > 0 || !runtime_->alarms.empty());
  activity_->setMaximumWidth(width() < 720 ? 100 : 230);
}

void Window::ShowActivities() {
  QDialog box(this);
  box.setWindowTitle(Ui("Запуски и инструменты"));
  auto* layout = Col(&box, 17, 15, 12);
  auto* row = RowIn(layout);
  row->addWidget(Label(Ui("Запуски"), 19, c.text, true), 1);
  row->addWidget(Btn(Ui("Настройки"), "configureTools", [&] { box.done(3); }, "secondary"));
  auto* list = new QListWidget;
  layout->addWidget(list, 1);
  auto* preview = new QPlainTextEdit;
  preview->setReadOnly(true);
  layout->addWidget(preview, 1);
  auto item = [&](S name, S type, S id, S content) {
    auto* entry = new QListWidgetItem(name, list);
    entry->setData(Qt::UserRole, type);
    entry->setData(Qt::UserRole + 1, id);
    entry->setData(Qt::UserRole + 2, content);
  };
  for (auto& [id, job] : runtime_->jobs)
    item(Ui("Запрос    ") + Q(job.config.model) + "   ·   " + Q(id), "run", Q(id), job.live);
  for (auto& [id, alarm] : runtime_->alarms)
    item(Ui("Расписание    ") + Q(id), "schedule", Q(id), alarm.request.cli.input);
  for (auto& bg : runtime_->manager.BgProcesses().List())
    item(Q(bg.id) + (bg.running ? Ui("   Выполняется   ") : Ui("   Завершён   ")) + Q(bg.command),
         "process", Q(bg.id), Q(bg.output));
  if (!list->count())
    preview->setPlainText(
        Ui("Нет активных запросов. Ctrl+G останавливает выбранную ветку и её подагентов."));
  auto* actions = RowIn(layout);
  auto* stop = Btn(Ui("Остановить"), "stop", [&] { box.done(2); }, "secondary");
  auto* go = Btn(Ui("Перейти"), "go", [&] { box.accept(); }, "secondary");
  stop->setEnabled(false);
  go->setEnabled(false);
  actions->addWidget(stop);
  actions->addWidget(go);
  if (prefs_.trusted) actions->addWidget(Btn("MCP", "mcp", [&] { box.done(4); }));
  actions->addStretch();
  actions->addWidget(Btn(Ui("Закрыть"), "cancel", [&] { box.reject(); }));
  connect(list, &QListWidget::currentItemChanged, &box, [&](QListWidgetItem* entry) {
    if (!entry) return;
    preview->setPlainText(entry->data(Qt::UserRole + 2).toString());
    stop->setEnabled(true);
    go->setEnabled(entry->data(Qt::UserRole) != "process");
  });
  list->setCurrentRow(0);
  LimitDialog(&box, this, {780, 540});
  int choice = box.exec();
  if (choice == 3) {
    SettingsPage(5);
    return;
  }
  if (choice == 4) {
    runtime_->ConnectTools();
    QStringList names;
    for (auto& spec : runtime_->manager.Tools().Specs())
      if (spec.name.starts_with("mcp__")) names << Q(spec.name);
    QMessageBox::information(
        this, "MCP", names.isEmpty() ? Ui("Нет подключённых инструментов") : names.join('\n'));
    return;
  }
  auto* entry = list->currentItem();
  if (!entry) return;
  auto type = entry->data(Qt::UserRole).toString();
  auto id = entry->data(Qt::UserRole + 1).toString().toStdString();
  if (choice == 1) Select(id, true);
  if (choice != 2) return;
  if (type == "run") runtime_->Cancel(id);
  if (type == "process") runtime_->manager.BgProcesses().Stop(id);
  if (type == "schedule") runtime_->alarms.erase(id);
  RefreshActivity();
}

void Window::Revert() {
  if (Busy()) {
    QMessageBox::information(this, Ui("Откат"), Ui("Сначала дождитесь завершения запросов."));
    return;
  }
  auto filename = Path(session.filename);
  auto dir = orgness::util::CheckpointsDirForSession(filename);
  QStringList labels;
  std::vector<Id> ids;
  if (!session.filename.isEmpty()) {
    for (const auto& id :
         QDir(DisplayPath(dir)).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time)) {
      auto meta = orgness::util::LoadFileCheckpointMeta(filename, id.toStdString());
      if (meta) {
        labels.append(CheckpointLabel(*meta) + "   ·   " + id);
        ids.push_back(id.toStdString());
      }
    }
  }
  if (ids.empty()) {
    QMessageBox::information(this, Ui("Контрольные точки"),
                             Ui("В этом файле нет контрольных точек."));
    return;
  }
  int current = 0;
  if (session.Node())
    if (auto id = org::GetProperty(*session.Node(), "CHECKPOINT")) {
      auto it = std::find(ids.begin(), ids.end(), *id);
      if (it != ids.end()) current = int(it - ids.begin());
    }
  bool ok = false;
  auto name =
      QInputDialog::getItem(this, Ui("Откат файла"),
                            Ui("Вернуть состояние до правки в ") + DisplayPath(Workspace()) + "?",
                            labels, current, false, &ok);
  if (!ok || !labels.contains(name)) return;
  auto id = ids[size_t(labels.indexOf(name))];
  auto result = orgness::util::RevertFileCheckpoint(filename, Workspace(), id, false);
  using Status = orgness::util::RevertResult::Status;
  if (result.status == Status::Conflict &&
      QMessageBox::warning(
          this, Ui("Внешние изменения"),
          Ui("Файл изменился после записи. Перезаписать ") + Q(result.rel_path) + "?",
          QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
    result = orgness::util::RevertFileCheckpoint(filename, Workspace(), id, true);
  if (result.status != Status::Ok)
    QMessageBox::warning(this, Ui("Контрольная точка"), Q(result.message));
  else
    status_->setText(Q(result.message));
}
}  // namespace desktop
