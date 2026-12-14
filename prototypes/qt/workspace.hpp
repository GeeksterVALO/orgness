#pragma once

#include <QLineEdit>
#include "widgets.hpp"

namespace orgness::preview {

class Workspace : public QWidget {
 public:
  explicit Workspace(Mode mode);
  NodeId Selected() const { return selected_; }
  Mode CurrentMode() const { return mode_; }

 private:
  void SetMode(Mode mode);
  void SelectNode(NodeId id);
  void Move(int step);
  void Render();
  void UpdateSearch();

  Mode mode_;
  NodeId selected_ = AnswerA;
  std::array<QString, Count> drafts_;
  std::array<QPushButton*, 3> tabs_{};
  std::vector<NodeId> matches_;
  QVBoxLayout* page_;
  QWidget* view_ = nullptr;
  QLabel* logo_;
  QLineEdit* search_;
  QLabel* results_;
  QLabel* position_;
  QAction* magnifier_;
};

}  // namespace orgness::preview
