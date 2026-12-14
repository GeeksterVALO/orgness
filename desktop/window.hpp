#pragma once
#include "settings.hpp"

namespace desktop {
class OrgEditor;
class Runtime;
struct Request;
class Window final : public QWidget {
 public:
  explicit Window(QSettings& store);
  ~Window() override;
  bool Busy() const;
  void CancelRun();
  void RunBlock();
  void Arm();
  void Revert();
  void EditProperty();
  void Attach(bool clipboard);
  void TogglePlan();
  void ExternalEditor();
  void Complete();
  void ShowActivities();
  bool TriggerDue();
  std::filesystem::path Workspace() const;
  Session session;
  Catalog profiles;
  bool Open(const S& path);
  bool SaveFile(bool as = false);
  void Select(Id id, bool tab = false);
  void Flush();
  void Refresh(bool rebuildTree = true);
  void SettingsPage(int page = 0);
  void NewTurn(bool branch);
  void RequestTurn(bool send, bool compact = false);
  void SetMode(bool source);
  void Toggle(int side) {
    if (drawer_ == side) {
      HideDrawer();
      return;
    }
    HideDrawer();
    const auto space = Room();
    if (side ? space.second : space.first) {
      auto& flag = side ? prefs_.right : prefs_.left;
      flag = !flag;
      Fit();
      Store();
    } else {
      drawer_ = side;
      sides_[side]->setParent(overlay_);
      sides_[side]->show();
      PlaceDrawer();
      overlay_->show();
      overlay_->raise();
      (side ? right_ : left_)->setFocus(Qt::OtherFocusReason);
    }
  }
  void HideDrawer() {
    if (drawer_ < 0) return;
    int side = drawer_;
    drawer_ = -1;
    overlay_->hide();
    holders_[side]->layout()->addWidget(sides_[side]);
    sides_[side]->show();
    (side ? right_ : left_)->setFocus(Qt::OtherFocusReason);
  }
  bool SideVisible(int i) const { return holders_[i]->isVisible() || drawer_ == i; }

 protected:
  void closeEvent(QCloseEvent* ev) override;
  void resizeEvent(QResizeEvent* ev) override {
    QWidget::resizeEvent(ev);
    Fit();
  }
  void dragEnterEvent(QDragEnterEvent* ev) override;
  void dropEvent(QDropEvent* ev) override;
  void showEvent(QShowEvent* e) override {
    QWidget::showEvent(e);
    Fit();
    if (!attached_) {
      attached_ = true;
      connect(windowHandle(), &QWindow::screenChanged, this, [this](QScreen* next) {
        if (!next) return;
        if (!isMaximized())
          resize(size().boundedTo(next->availableGeometry().size() - QSize(18, 65)));
        Fit();
      });
    }
  }
  bool eventFilter(QObject* obj, QEvent* ev) override {
    if (obj == overlay_ && ev->type() == QEvent::MouseButtonPress) {
      HideDrawer();
      return true;
    }
    return QWidget::eventFilter(obj, ev);
  }

 private:
  friend class Runtime;
  std::unique_ptr<Runtime> runtime_;
  QSettings& store_;
  QPushButton *activity_ = nullptr, *plan_button_ = nullptr;
  QPointer<QCompleter> completion_;
  void ResetRuntime();
  void NewFromTemplate();
  void WireCommands();
  void RefreshActivity();
  void ShowMedia(const S& link);
  void ShowHelp();
  void ToggleCheck();
  void ToggleMark();
  void Language();
  void FindInSessions();
  void RunBabel(size_t index);
  void PreviewBody(QBoxLayout* items, const org::OrgNode& node);
  Preferences prefs_;
  bool attached_ = false, buffer_changed_ = false, loading_ = false;
  int drawer_ = -1, inspector_ = 0;
  QSplitter* splitter_ = nullptr;
  QFrame *holders_[2]{}, *overlay_ = nullptr, *compose_ = nullptr;
  QScrollArea *sides_[2]{}, *history_ = nullptr;
  QStackedWidget* stack_ = nullptr;
  QTreeWidget* tree_ = nullptr;
  QLineEdit* search_ = nullptr;
  QTabBar* tabs_ = nullptr;
  QPlainTextEdit* editor_ = nullptr;
  OrgEditor* source_ = nullptr;
  QLabel *status_ = nullptr, *file_ = nullptr, *draft_ = nullptr, *tokens_ = nullptr;
  QPushButton *left_ = nullptr, *right_ = nullptr, *reading_ = nullptr, *org_ = nullptr,
              *save_ = nullptr, *send_ = nullptr, *profile_ = nullptr, *theme_ = nullptr,
              *settings_ = nullptr;
  QTimer preview_, follow_;
  QSet<S> folded_;
  QHash<S, int> offsets_, positions_;
  QWidget *Header(), *Center(), *Sidebar(), *Inspector(), *Reading();
  void FillTree();
  void Filter();
  void SyncInspector();
  void SyncTabs();
  void SyncTitle();
  void Store();
  void FitEditor();
  void Changed();
  void FollowSource();
  bool CanLeave();
  void ResetState();
  void PickProfile();
  void Schedule(bool deadline = false);
  void Agenda();
  void Menu();
  void NodeMenu();
  void Change(std::function<void()> action);
  void Undo(bool redo);
  void EditTag(S tag);
  void Rename();
  void OpenDialog();
  void Sessions();
  void RememberTabs();
  void RestoreTabs();
  void Fit();
  std::pair<bool, bool> Room() const {
    int text = qMax(610, prefs_.text * 35);
    return {width() >= text + 273, width() >= text + 297 + (prefs_.left ? 273 : 0)};
  }
  void PlaceDrawer() {
    if (drawer_ < 0) return;
    overlay_->setGeometry(splitter_->geometry());
    int w = qMin(overlay_->width() - 44, qMax(324, drawer_ ? prefs_.context : prefs_.tree));
    sides_[drawer_]->setGeometry(drawer_ ? overlay_->width() - w : 0, 0, w, overlay_->height());
  }
};
}  // namespace desktop
