#pragma once

#include <QBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <functional>

#include "session.hpp"

namespace orgness::preview {

enum class Icon { Outline, Thread, Map, Find, User, Star, Merge, Copy, Edit };

struct Colors {
  QString canvas, panel, surface, line, text, muted, accent, tint, user, reply, merge;
};

Colors Theme(Mode mode);
QString Style(const Colors& colors);
QString Ink(const Colors& colors, Role role);
QIcon Draw(Icon icon, const QString& color);
Icon Symbol(Role role);
QLabel* Text(const QString& text, const QString& kind = {});
QPushButton* Button(const QString& text, const QString& name, std::function<void()> action);
QWidget* Panel(const QString& name);
QHBoxLayout* Row(QWidget* parent, int gap = 0);
QVBoxLayout* Column(QWidget* parent, int gap = 0);

using Select = std::function<void(NodeId)>;
struct View {
  NodeId selected;
  Colors colors;
  Select select;
};

QWidget* NodeLink(const View& view, NodeId id, const QString& prefix = {});
QWidget* Code(const Node& node);
QWidget* Draft(NodeId id, QString& draft, const Colors& colors);
QWidget* Outline(const View& view, QString& draft);
QWidget* Thread(const View& view, QString& draft);
QWidget* Map(const View& view, QString& draft);

}  // namespace orgness::preview
