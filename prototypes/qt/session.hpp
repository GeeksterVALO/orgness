#pragma once

#include <QString>
#include <array>
#include <vector>

namespace orgness::preview {

enum class Mode { Outline, Thread, Map };
enum class Role { User, Assistant, Merge };

enum NodeId { Brief, AskA, AnswerA, AskB, AnswerB, Merge, Result, Count };

struct Node {
  Role role;
  QString title;
  QString body;
  QString code;
  QString time;
  std::vector<NodeId> inputs;
};

const Node& Get(NodeId id);
QString RoleName(Role role);
std::vector<NodeId> Search(const QString& query);

}  // namespace orgness::preview
