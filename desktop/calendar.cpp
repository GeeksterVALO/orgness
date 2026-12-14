#include "runtime.hpp"
#include "window.hpp"

namespace desktop {
void Window::Schedule(bool deadline) {
  Flush();
  if (!session.Node()) return;
  auto planning = org::ExtractNodePlanning(session.doc, *session.Node());
  auto stamp = deadline ? planning.deadline : planning.scheduled;
  QDialog box(this);
  box.setWindowTitle(deadline ? Ui("Срок") : Ui("Запланировать"));
  auto* layout = Col(&box, 14, 12, 10);
  auto* cal = Named(new QCalendarWidget, "calendar");
  cal->setGridVisible(false);
  cal->setVerticalHeaderFormat(QCalendarWidget::NoVerticalHeader);
  cal->setSelectedDate(stamp ? QDate(stamp->year, stamp->month, stamp->day) : QDate::currentDate());
  layout->addWidget(cal, 1);
  auto* row = RowIn(layout);
  auto* timed = new QCheckBox(Ui("Время"));
  timed->setChecked(!stamp || stamp->has_time);
  row->addWidget(timed);
  auto* time = Named(new QTimeEdit, "time");
  time->setDisplayFormat("HH:mm");
  time->setTime(stamp ? QTime(stamp->hour, stamp->minute) : QTime::currentTime());
  time->setEnabled(timed->isChecked());
  connect(timed, &QCheckBox::toggled, time, &QTimeEdit::setEnabled);
  row->addWidget(time);
  auto* repeat = new QLineEdit;
  repeat->setPlaceholderText(Ui("Повтор   +1d, ++1w, .+1M"));
  if (stamp && stamp->repeater.Valid()) {
    auto str = Q(org::FormatOrgTimestamp(*stamp));
    repeat->setText(str.mid(str.lastIndexOf(' ') + 1).chopped(1));
  }
  row->addWidget(repeat, 1);
  auto* value = Named(new QLineEdit, "stamp");
  auto sync = [&] {
    S text = cal->selectedDate().toString(Qt::ISODate);
    if (timed->isChecked()) text += " " + time->text();
    if (!repeat->text().isEmpty()) text += " " + repeat->text().trimmed();
    value->setText("<" + text + ">");
  };
  connect(cal, &QCalendarWidget::selectionChanged, &box, sync);
  connect(timed, &QCheckBox::toggled, &box, sync);
  connect(time, &QTimeEdit::timeChanged, &box, sync);
  connect(repeat, &QLineEdit::textChanged, &box, sync);
  sync();
  layout->addWidget(value);
  auto* buttons = RowIn(layout);
  buttons->addWidget(Btn(Ui("Удалить дату"), "removeDate", [&] { box.done(2); }));
  buttons->addStretch();
  buttons->addWidget(Btn(Ui("Отмена"), "cancel", [&] { box.reject(); }));
  buttons->addWidget(Btn(
      Ui("Сохранить"), "setDate",
      [&] {
        stamp = org::ParseUserScheduleInput(value->text().trimmed().toStdString(),
                                            std::chrono::system_clock::now());
        if (!stamp) {
          QMessageBox::warning(&box, Ui("Дата"), Ui("Не удалось разобрать время или повтор."));
          return;
        }
        box.accept();
      },
      "primary"));
  LimitDialog(&box, this, {560, 510});
  int choice = box.exec();
  if (choice == QDialog::Rejected) return;
  if (choice == 2) stamp.reset();
  runtime_->alarms.erase(session.current);
  Change([&] {
    if (deadline)
      org::SetNodeDeadline(session.doc, session.current, stamp);
    else
      org::SetNodeScheduled(session.doc, session.current, stamp);
  });
}
void Window::Arm() {
  Flush();
  if (runtime_->alarms.erase(session.current)) {
    RefreshActivity();
    return;
  }
  if (!session.Prompt()) return;
  auto date = org::ExtractNodePlanning(session.doc, *session.Node()).scheduled;
  if (!date || !date->active || !org::IsNodeScheduleEligible(session.doc, *session.Node())) {
    QMessageBox::information(this, Ui("Расписание"),
                             Ui("Выберите открытый USER или MERGE с активным временем запуска."));
    return;
  }
  if ((session.filename.isEmpty() || session.Dirty()) && !SaveFile()) return;
  runtime_->Review(true, false, true);
}
bool Window::TriggerDue() {
  return runtime_->TriggerDue();
}

S Runtime::Fingerprint(const Request& req) const {
  const auto* node = session_.doc.Find(req.target);
  if (!node) return {};
  auto content = Transcript(Context(req.target, req.config.merge_leaf_only, req.tools));
  return S::fromLatin1(
      QCryptographicHash::hash((session_.filename + "\n" + DisplayPath(window_.Workspace()) + "\n" +
                                Q(session_.doc.NodeRawSlice(*node)) + "\n" + content)
                                   .toUtf8(),
                               QCryptographicHash::Sha256)
          .toHex());
}

bool Runtime::TriggerDue() {
  if (processing_ || alarms.empty() || Busy() || QApplication::activeModalWidget()) return false;
  QScopedValueRollback<bool> lock(processing_, true);
  window_.Flush();
  auto now = std::chrono::system_clock::now();
  auto& doc = session_.doc;
  for (auto id : org::CollectDueScheduledNodeIds(doc, now)) {
    auto found = alarms.find(id);
    if (found == alarms.end()) continue;
    auto& alarm = found->second;
    if (alarm.fingerprint != Fingerprint(alarm.request)) {
      alarms.erase(found);
      window_.RefreshActivity();
      window_.status_->setText(Ui("Расписание отключено после изменения запроса."));
      continue;
    }
    // Never let an unattended run overwrite changes made in another editor.
    if (session_.Dirty()) return false;
    bool repeats = false;
    auto before = doc;
    if (!org::MarkScheduledNodeTriggered(doc, id, now, repeats)) continue;
    if (session_.Save(session_.filename).status != org::SaveStatus::Ok) {
      doc = std::move(before);
      alarms.erase(found);
      window_.Refresh();
      window_.status_->setText(Ui("Конфликт сохранения. Запуск отключён."));
      return false;
    }
    auto req = alarm.request;
    if (repeats)
      alarm.fingerprint = Fingerprint(req);
    else
      alarms.erase(found);
    auto hooks = orgness::util::ParseHooksFromConfig(req.global);
    if (!hooks.empty()) {
      orgness::util::RunHooks(hooks, "on_schedule",
                              {{"event", "on_schedule"},
                               {"node_id", id},
                               {"repeating", repeats},
                               {"workspace", req.workspace.string()},
                               {"session", session_.filename.toStdString()}},
                              {{"ORGNESS_NODE_ID", id},
                               {"ORGNESS_WORKSPACE", req.workspace.string()},
                               {"ORGNESS_SESSION", session_.filename.toStdString()}});
    }
    return Start(std::move(req));
  }
  return false;
}
}  // namespace desktop
