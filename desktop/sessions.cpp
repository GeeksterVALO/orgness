#include "window.hpp"

namespace desktop {
namespace {
S SessionKey(const S& path) {
  // Paths may contain settings separators. Avoid putting the document body in preferences.
  return "views/" +
         S::fromLatin1(
             QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex()) +
         "/";
}
}  // namespace

void Window::RememberTabs() {
  if (session.filename.isEmpty() || session.Dirty()) return;
  auto prefix = SessionKey(session.filename);
  QStringList ids;
  for (auto& id : session.tabs) {
    auto* node = session.doc.Find(id);
    if (node && org::GetProperty(*node, "ID")) ids.append(Q(id));
  }
  store_.setValue(prefix + "tabs", ids);
  store_.setValue(prefix + "current", ids.contains(Q(session.current)) ? Q(session.current) : S());
}
void Window::RestoreTabs() {
  auto prefix = SessionKey(session.filename);
  auto ids = store_.value(prefix + "tabs").toStringList();
  auto active = store_.value(prefix + "current").toString().toStdString();
  if (ids.isEmpty()) return;
  auto fallback = session.current;
  session.tabs.clear();
  for (auto& id : ids) session.Select(id.toStdString(), true);
  session.Select(session.doc.Find(active) ? active : fallback, true);
}
void Window::Sessions() {
  QDialog dialog(this);
  dialog.setWindowTitle("Сессии");
  auto* layout = Col(&dialog, 18, 17, 14);
  auto* top = RowIn(layout);
  top->addWidget(Label("Сессии", 20, c.text, true), 1);
  top->addWidget(Btn("Другая папка…", "browse", [&] { dialog.done(2); }, "secondary"));
  auto dir =
      session.filename.isEmpty() ? prefs_.folder : QFileInfo(session.filename).absolutePath();
  layout->addWidget(
      Paragraph("Недавние файлы и документы в " + QDir::toNativeSeparators(dir), 14, c.muted));
  auto* filter = Named(new QLineEdit, "sessionFilter");
  filter->setPlaceholderText("Найти по имени или пути");
  filter->setClearButtonEnabled(true);
  layout->addWidget(filter);
  auto* list = new QListWidget;
  list->setTextElideMode(Qt::ElideMiddle);
  layout->addWidget(list, 1);
  auto paths = store_.value("recent").toStringList();
  for (auto file : QDir(dir).entryInfoList({"*.org"}, QDir::Files | QDir::Readable, QDir::Time))
    paths.append(file.absoluteFilePath());
  paths.removeDuplicates();
  for (auto path : paths) {
    QFileInfo file(path);
    auto* item = new QListWidgetItem(
        file.fileName() + "\n" + QDir::toNativeSeparators(file.absolutePath()), list);
    item->setData(Qt::UserRole, path);
    if (path == session.filename) item->setForeground(QColor(c.mint));
  }
  auto* actions = RowIn(layout);
  auto* count = Label("", 13, c.muted);
  actions->addWidget(count, 1);
  actions->addWidget(Btn("Отмена", "cancel", [&] { dialog.reject(); }));
  auto* accept = Btn("Открыть", "loadSession", [&] { dialog.accept(); }, "primary");
  actions->addWidget(accept);
  auto update = [&] {
    int matches = 0, first = -1;
    auto needle = QDir::fromNativeSeparators(filter->text().trimmed());
    for (int i = 0; i < list->count(); i++) {
      auto* item = list->item(i);
      bool match = item->data(Qt::UserRole).toString().contains(needle, Qt::CaseInsensitive);
      item->setHidden(!match);
      if (match) {
        if (matches == 0) first = i;
        ++matches;
      }
    }
    count->setText(matches ? "Файлов  " + Number(matches) : "Совпадений нет");
    list->setCurrentRow(first);
    accept->setEnabled(matches != 0);
  };
  connect(filter, &QLineEdit::textChanged, &dialog, update);
  connect(filter, &QLineEdit::returnPressed, accept, &QPushButton::click);
  connect(list, &QListWidget::itemActivated, &dialog, &QDialog::accept);
  update();
  filter->setFocus();
  LimitDialog(&dialog, this, {730, 620});
  int choice = dialog.exec();
  if (choice == 2) {
    OpenDialog();
    return;
  }
  if (choice != QDialog::Accepted || !list->currentItem()) return;
  auto path = list->currentItem()->data(Qt::UserRole).toString();
  if (path != session.filename) Open(path);
}
}  // namespace desktop
