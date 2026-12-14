#include "session.hpp"

namespace orgness::preview {

const Node& Get(NodeId id) {
  static const std::array<Node, Count> nodes{{
      {Role::User, "Поиск по заметкам",
       "В архиве 12 000 файлов Org. Как искать по тексту и заголовкам без сети? "
       "Сравни два подхода и предложи, с чего начать.",
       {}, "10:24", {}},
      {Role::User, "Индекс на диске",
       "Как хранить индекс рядом с архивом и обновлять только изменённые заметки?",
       {}, "10:26", {Brief}},
      {Role::Assistant, "SQLite FTS5",
       "Вынеси индекс в один файл SQLite. Сохраняй путь, заголовок и текст отдельно. "
       "При повторном сканировании проверь время изменения и размер файла.",
       "CREATE VIRTUAL TABLE notes USING fts5(\n"
       "  path UNINDEXED, title, body\n"
       ");", "10:27", {AskA}},
      {Role::User, "Индекс в памяти",
       "Что изменится, если собрать индекс в оперативной памяти при запуске?",
       {}, "10:29", {Brief}},
      {Role::Assistant, "Обратный индекс",
       "Для каждого слова собери список заметок. По запросу пересекай списки. "
       "Результаты доступны без чтения с диска, но при каждом запуске придётся "
       "заново разобрать весь архив.",
       "using Index = std::unordered_map<\n"
       "    std::string, std::vector<NoteId>>;", "10:30", {AskB}},
      {Role::Merge, "Сравнение подходов",
       "Объедини выводы двух веток. Что выбрать, если важны быстрый запуск "
       "и возможность восстановить индекс из исходных файлов?",
       {}, "10:32", {AnswerA, AnswerB}},
      {Role::Assistant, "План реализации",
       "Начни с SQLite FTS5. База переживает перезапуск, а исходные .org остаются "
       "единственным источником данных.\n\n"
       "1. Построй индекс по заголовкам и тексту.\n"
       "2. Обновляй записи при изменении файлов.\n"
       "3. Измерь холодный старт на полном архиве.",
       {}, "10:33", {Merge}},
  }};
  return nodes.at(id);
}

QString RoleName(Role role) {
  switch (role) {
    case Role::User: return "USER";
    case Role::Assistant: return "ASSISTANT";
    case Role::Merge: return "MERGE";
  }
  return {};
}

std::vector<NodeId> Search(const QString& query) {
  std::vector<NodeId> hits;
  const auto needle = query.trimmed();
  if (needle.isEmpty()) return hits;
  for (int i = 0; i < Count; ++i) {
    const auto id = static_cast<NodeId>(i);
    const auto& node = Get(id);
    const auto text = node.title + " " + node.body + " " + node.code + " " + RoleName(node.role);
    if (text.contains(needle, Qt::CaseInsensitive)) hits.push_back(id);
  }
  return hits;
}

}  // namespace orgness::preview
