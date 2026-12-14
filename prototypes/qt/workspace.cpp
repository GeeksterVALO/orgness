#include "workspace.hpp"

#include <QAction>
#include <QShortcut>
#include <algorithm>

namespace orgness::preview {
namespace {

const std::array<QString, 3> kNames{"Структура", "Диалог", "Карта"};
constexpr std::array<Icon, 3> kIcons{Icon::Outline, Icon::Thread, Icon::Map};

}  // namespace

Workspace::Workspace(Mode mode) : mode_(mode) {
  setWindowTitle("Orgness  ·  atlas.org  —  Макеты");
  setObjectName("window");
  setMinimumSize(900, 630);
  resize(1320, 850);
  page_ = Column(this);
  auto* header = Panel("header");
  auto* bar = Row(header, 6);
  bar->setContentsMargins(22, 12, 22, 12);
  logo_ = Text("");
  bar->addWidget(logo_);
  bar->addWidget(Text("Orgness", "brand"));
  bar->addSpacing(25);
  for (int i = 0; i < 3; ++i) {
    auto change = [this, i] { SetMode(static_cast<Mode>(i)); };
    tabs_[i] = Button(" " + kNames[i], "tab", change);
    tabs_[i]->setCheckable(true);
    const auto key = QString("Ctrl+%1").arg(i + 1);
    tabs_[i]->setToolTip(key);
    new QShortcut(QKeySequence(key), this, change);
    bar->addWidget(tabs_[i]);
  }
  bar->addStretch();
  results_ = Text("", "muted");
  results_->setObjectName("results");
  bar->addWidget(results_);
  search_ = new QLineEdit;
  search_->setPlaceholderText("Найти в atlas.org     Ctrl+F");
  search_->setAccessibleName("Поиск по узлам сессии");
  search_->setMinimumWidth(210);
  search_->setMaximumWidth(260);
  search_->setClearButtonEnabled(true);
  magnifier_ = search_->addAction(QIcon(), QLineEdit::LeadingPosition);
  bar->addWidget(search_, 1);
  connect(search_, &QLineEdit::textChanged, this, &Workspace::UpdateSearch);
  connect(search_, &QLineEdit::returnPressed, this, [this] { Move(1); });
  page_->addWidget(header);

  auto* footer = Panel("status");
  auto* status = Row(footer, 18);
  status->setContentsMargins(22, 8, 22, 8);
  status->addWidget(Text("atlas.org", "mono"));
  position_ = Text("", "muted");
  status->addWidget(position_);
  status->addStretch();
  status->addWidget(Text("Alt + ← / →   Узлы", "muted"));
  status->addWidget(Text("Ctrl + 1 / 2 / 3   Виды", "muted"));
  status->addSpacing(2);
  status->addWidget(Text("ДЕМО  /  ОФЛАЙН", "caption"));
  page_->addWidget(footer);

  new QShortcut(QKeySequence::Find, this, [this] {
    search_->setFocus();
    search_->selectAll();
  });
  new QShortcut(QKeySequence(Qt::Key_Escape), this, [this] {
    search_->clear();
    tabs_[static_cast<int>(mode_)]->setFocus();
  });
  new QShortcut(QKeySequence("Alt+Right"), this, [this] { Move(1); });
  new QShortcut(QKeySequence("Alt+Left"), this, [this] { Move(-1); });
  new QShortcut(QKeySequence("F3"), this, [this] { Move(1); });
  new QShortcut(QKeySequence("Shift+F3"), this, [this] { Move(-1); });
  SetMode(mode_);
}

void Workspace::SetMode(Mode mode) {
  mode_ = mode;
  const auto c = Theme(mode_);
  setStyleSheet(Style(c));
  logo_->setPixmap(Draw(Icon::Merge, c.accent).pixmap(29));
  magnifier_->setIcon(Draw(Icon::Find, c.muted));
  for (int i = 0; i < 3; ++i) {
    const bool active = static_cast<Mode>(i) == mode_;
    tabs_[i]->setChecked(active);
    tabs_[i]->setIcon(Draw(kIcons[i], active ? c.accent : c.muted));
  }
  tabs_[static_cast<int>(mode_)]->setFocus();
  Render();
}

void Workspace::SelectNode(NodeId id) {
  selected_ = id;
  Render();
}

void Workspace::UpdateSearch() {
  matches_ = Search(search_->text());
  if (!matches_.empty()) {
    SelectNode(matches_.front());
  } else {
    results_->setText(search_->text().trimmed().isEmpty() ? "" : "Нет совпадений");
  }
}

void Workspace::Move(int step) {
  if (search_->text().trimmed().isEmpty()) {
    SelectNode(static_cast<NodeId>((selected_ + step + Count) % Count));
    return;
  }
  if (matches_.empty()) return;
  const auto it = std::find(matches_.begin(), matches_.end(), selected_);
  const auto count = static_cast<int>(matches_.size());
  const int current = it == matches_.end() ? (step > 0 ? -1 : 0) : int(it - matches_.begin());
  SelectNode(matches_[(current + step + count) % count]);
}

void Workspace::Render() {
  const bool keep_focus = view_ && view_->isAncestorOf(focusWidget());
  if (view_) {
    page_->removeWidget(view_);
    view_->hide();
    view_->deleteLater();
  }
  const View state{selected_, Theme(mode_), [this](NodeId id) { SelectNode(id); }};
  auto& draft = drafts_[selected_];
  switch (mode_) {
    case Mode::Outline: view_ = Outline(state, draft); break;
    case Mode::Thread: view_ = Thread(state, draft); break;
    case Mode::Map: view_ = Map(state, draft); break;
  }
  page_->insertWidget(1, view_, 1);
  if (keep_focus) {
    if (auto* active = view_->findChild<QPushButton*>("active")) active->setFocus();
  }
  position_->setText(QString("Узел %1 из %2   /   %3")
                         .arg(selected_ + 1).arg(int(Count)).arg(Get(selected_).title));
  if (!matches_.empty()) {
    const auto it = std::find(matches_.begin(), matches_.end(), selected_);
    const auto pos = it == matches_.end() ? 0 : int(it - matches_.begin() + 1);
    results_->setText(QString("%1 / %2").arg(pos).arg(matches_.size()));
  }
}

}  // namespace orgness::preview
