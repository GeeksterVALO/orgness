#pragma once
#include "visual.hpp"
namespace desktop {
void Body(QBoxLayout* layout, const S& text, int px);
class CodeSyntax : public QSyntaxHighlighter {
 public:
  using QSyntaxHighlighter::QSyntaxHighlighter;

 protected:
  void highlightBlock(const S& line) override;
};
}  // namespace desktop
