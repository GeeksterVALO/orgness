#include "runtime.hpp"
#include "window.hpp"
#include "llm/instructions.hpp"
#include "util/checkpoints.hpp"

namespace desktop {
namespace {
using Status = org::NodeStatus;

void Finalize(Doc& doc, const Id& id, const llm::RunFinal& final, bool summary) {
  const auto& usage = final.usage;
  auto status = final.status;
  Id text = final.text;
  if (!final.error.empty()) text += "\n" + final.error;
  if (text.empty() && status == Status::Done) {
    text = Ui("Пустой ответ");
    status = Status::Error;
  }
  Id title = status == Status::Error       ? Ui("Ошибка")
             : status == Status::Cancelled ? Ui("Остановлено")
             : summary                     ? Ui("Итог ветки")
             : final.title.empty()         ? Ui("Ответ")
                                           : final.title;
  if (auto* n = doc.Find(id)) {
    if (summary && status != Status::Done) n->kind = Kind::Assistant;
    n->status = status;
  }
  size_t previous = 0;
  std::ptrdiff_t offset = 0;
  Id formatted;
  org::UpdateAssistantNodeInPlace(
      doc, id, title, final.thinking, text,
      {{"STATUS", Id(org::NodeStatusLabel(status))},
       {"INPUT_TOKENS", std::to_string(usage.input_tokens)},
       {"OUTPUT_TOKENS", std::to_string(usage.output_tokens)},
       {"CACHE_READ_TOKENS", std::to_string(usage.cache_read_tokens)},
       {"CACHE_WRITE_TOKENS", std::to_string(usage.cache_write_tokens)}},
      previous, formatted, offset);
}

Id Placeholder(Session& session, const Request& request) {
  std::vector<std::pair<Id, Id>> props{{"STATUS", "running"},
                                       {"MODEL", request.config.model},
                                       {"PROVIDER", request.config.provider_name}};
  if (request.compact) props.emplace_back("COMPACTED_UP_TO", request.target);
  if (request.scheduled) props.emplace_back("SCHEDULED_RUN", "t");
  return session.AddReply(request.target, request.compact ? Kind::Summary : Kind::Assistant,
                          Ui("Выполняется…"), std::move(props),
                          request.compact || request.scheduled);
}
}  // namespace

Runtime::Runtime(Window& w) : manager(std::function<void()>{}), window_(w), session_(w.session) {
  manager.SetGlobalConfigGetter([] { return llm::GlobalConfig{}; });
  auto dir = Path(QFileInfo(Catalog::SharedFile()).absolutePath());
  llm::RegisterMemoryTools(manager.Tools(), dir / "memory.org");
  QObject::connect(&timer_, &QTimer::timeout, &w, [this] {
    if (processing_ || QApplication::activeModalWidget()) return;
    if (Busy()) Poll();
    if (++ticks_ >= 20) {
      ticks_ = 0;
      if (!alarms.empty()) TriggerDue();
    }
  });
  timer_.start(60);
}
Runtime::~Runtime() {
  timer_.stop();
  manager.CancelAllAndJoin();
}
void Runtime::Cancel(const Id& id) {
  if (manager.Cancel(id)) return;
  Id selected;
  for (auto& [key, job] : jobs)
    if (job.target == id) {
      if (!selected.empty()) {
        window_.ShowActivities();
        return;
      }
      selected = key;
    }
  if (!selected.empty())
    manager.Cancel(selected);
  else if (Busy())
    window_.ShowActivities();
}

bool Runtime::Start(Request request, const Id& child, const llm::SubagentRequest* sub) {
  auto& doc = session_.doc;
  if (!doc.Find(request.target)) return false;
  llm::RunRequest run;
  run.doc_snapshot = std::make_shared<const Doc>(doc);
  run.config = request.config;
  run.session_path = Path(session_.filename);
  run.workspace_dir = request.workspace;
  run.target_node_id = request.target;
  run.generate_title = request.auto_title;
  run.request_key = request.key.toStdString();
  run.context = std::move(request.context);
  run.plan_mode = request.plan;
  run.disable_tools = !request.tools;
  run.require_tool_approval = true;
  run.tool_approval_mode =
      request.scheduled && request.config.schedule_tools != llm::ToolApprovalMode::Auto
          ? request.config.schedule_tools
          : llm::ToolApprovalMode::Ask;
  run.policy = llm::PolicyEngine::FromGlobalConfig(request.global);
  run.hooks = orgness::util::ParseHooksFromConfig(request.global);
  if (sub) {
    run.subagent_depth = sub->depth;
    run.parent_run_id = sub->parent_assistant_id;
  }
  if (request.cli.agent >= 0) {
    run.provider_override = [launch = std::move(request.cli)](llm::WireProtocol) {
      return std::make_unique<CliProvider>(launch);
    };
  }
  if (!Busy()) {
    manager.SetGlobalConfigGetter([config = request.global] { return config; });
  }
  Id id = child;
  if (id.empty()) {
    session_.Modify([&] {
      if (request.compact) {
        request.target = session_.Anchor(request.target);
        if (request.target.empty()) return;
        run.target_node_id = request.target;
      }
      id = Placeholder(session_, request);
      if (!request.scheduled)
        session_.Select(id, org::HasFollowingDialogueSibling(doc, request.target) && doc.Find(id) &&
                                doc.Find(id)->parent_id == request.target);
    });
  }
  run.assistant_node_id = id;
  if (id.empty() || !manager.StartRun(std::move(run))) return false;
  jobs.emplace(id, Job{request.target,
                       request.config,
                       request.key,
                       {},
                       sub ? sub->id : 0,
                       request.scheduled,
                       request.compact,
                       request.auto_summary,
                       request.plan,
                       request.tools,
                       request.workspace,
                       std::move(request.global),
                       session_.revision,
                       session_.filename});
  if (!sub) window_.Refresh();
  return true;
}

void Runtime::Spawn(const llm::SubagentRequest& sub) {
  auto& doc = session_.doc;
  auto fail = [&](Id msg) { manager.ResolveSubagent(sub.id, {msg, true, sub.role, "", true}); };
  auto parent = jobs.find(sub.parent_assistant_id);
  if (parent == jobs.end()) {
    fail("No active parent");
    return;
  }
  auto& job = parent->second;
  Id user, assistant, error;
  if (!llm::SpawnSubagentBranch(doc, sub, user, assistant, &error)) {
    fail(error);
    return;
  }
  Request request;
  request.global = job.global;
  request.workspace = job.workspace;
  request.target = user;
  request.plan = job.plan || sub.readonly;
  request.tools = job.tools;
  request.scheduled = job.scheduled;
  auto cfg = llm::ResolveConfig(doc, user, &job.global);
  request.config = sub.profile.empty() ? job.config : cfg.config;
  request.config.read_api_key_command.clear();
  request.context = Context(user, request.config.merge_leaf_only, true,
                            "You are a focused subagent. Role: " + sub.role);
  auto reject = [&](Id reason) {
    org::DeleteSubtree(doc, user);
    fail(reason);
  };
  if (!sub.profile.empty() && !cfg.Ok()) {
    reject(cfg.error);
    return;
  }
  if (!request.Problem().isEmpty()) {
    reject(request.Problem().toStdString());
    return;
  }
  if (request.config.base_url == job.config.base_url &&
      request.config.provider_name == job.config.provider_name &&
      request.config.profile_name == job.config.profile_name) {
    request.key = job.key;
    request.config.read_api_key_command = job.config.read_api_key_command;
  } else {
    request.cli.input = Transcript(request.context);
    request.ask = window_.profiles.AskKey(request.config);
    RequestDialog review(&window_, std::move(request), true);
    if (review.exec() != QDialog::Accepted) {
      reject("Subagent request declined");
      return;
    }
    request = std::move(review.request);
  }
  if (!Start(std::move(request), assistant, &sub)) reject("Cannot start subagent");
}

void Runtime::Finish(const Id& id, const llm::RunFinal& result) {
  auto it = jobs.find(id);
  if (it == jobs.end()) return;
  auto job = std::move(it->second);
  jobs.erase(it);
  auto& doc = session_.doc;
  auto* node = doc.Find(id);
  if (node && result.status == Status::Cancelled && result.text.empty() && node->children.empty() &&
      !job.parent_call && !job.scheduled) {
    if (session_.current == id) session_.Select(job.target);
    org::DeleteSubtree(doc, id);
  } else if (node)
    Finalize(doc, id, result, job.compact);
  session_.Normalize();
  if (job.parent_call) {
    bool failed = result.status != Status::Done;
    manager.ResolveSubagent(job.parent_call,
                            {failed ? result.error : result.text, failed, "subagent", "", true});
    return;
  }
  if (job.scheduled && job.filename == session_.filename && job.revision == session_.revision &&
      !job.filename.isEmpty()) {
    auto saved = session_.Save(session_.filename);
    if (saved.status != org::SaveStatus::Ok) {
      alarms.erase(job.target);
      QMessageBox::warning(&window_, Ui("Расписание"),
                           Ui("Автосохранение остановлено. Проверьте изменения на диске."));
      return;
    }
  }
  if (job.scheduled && (job.revision != session_.revision || job.filename != session_.filename))
    return;
  if (result.status == Status::Done && job.auto_summary && !job.compact &&
      job.config.context_window > 0 &&
      double(result.usage.input_tokens) >=
          job.config.context_window * job.config.compact_threshold) {
    Request compact;
    compact.target = id;
    compact.workspace = job.workspace;
    compact.global = job.global;
    compact.config = job.config;
    compact.key = job.key;
    compact.compact = true;
    compact.scheduled = job.scheduled;
    compact.context = llm::BuildCompactionRequest(Context(id, job.config.merge_leaf_only, false));
    auto previous = session_.current;
    Start(std::move(compact));
    if (previous != id) session_.Select(previous);
  }
}

void Runtime::Poll() {
  if (processing_) return;
  QScopedValueRollback<bool> lock(processing_, true);
  auto& doc = session_.doc;
  bool changed = false;
  auto flush = [&] {
    if (!changed) {
      window_.Flush();
      changed = true;
    }
  };
  for (auto& mutation : manager.DrainOrgMutations()) {
    flush();
    manager.ResolveOrgMutation(mutation.id, llm::ApplyOrgMutation(doc, mutation));
  }
  for (auto& child : manager.DrainSubagentSpawns()) {
    flush();
    Spawn(child);
  }
  for (auto& update : manager.DrainUpdates()) {
    auto id = update.assistant_node_id;
    auto it = jobs.find(id);
    if (it == jobs.end()) continue;
    if (update.has_live) {
      auto& live = it->second.live;
      live = Q(update.live_text);
      if (!update.live_tool_output.empty()) live += "\n" + Q(update.live_tool_output);
      if (live.isEmpty() && !update.live_thinking.empty()) live = Ui("Обдумываю…");
      if (id == session_.current) {
        if (auto* output = window_.history_->findChild<QPlainTextEdit*>("live")) {
          output->setPlainText(live);
          output->moveCursor(QTextCursor::End);
        }
      }
    }
    for (auto& step : update.completed_steps) {
      flush();
      for (auto& tool : step.tools) {
        if (!tool.persist_node && !tool.is_error) continue;
        auto group = org::EnsureToolGroupNode(doc, id);
        if (group.empty()) continue;
        tool.collapsed = true;
        org::AddToolNode(doc, group, step.step_number, tool);
        org::RenameNode(doc, group,
                        "tools (" + std::to_string(doc.Find(group)->children.size()) + ")");
        window_.folded_.insert(Q(group));
      }
    }
    if (update.final_state) {
      flush();
      Finish(id, *update.final_state);
    }
  }
  if (changed) {
    session_.Normalize();
    window_.Refresh();
  }
  if (auto pending = manager.PendingApproval()) Approve(*pending);
  if (auto question = manager.PendingQuestion()) Ask(*question);
}

void Runtime::Approve(const llm::ApprovalRequest& request) {
  QDialog box(&window_);
  box.setWindowTitle(Ui("Разрешение на действие"));
  auto* layout = Col(&box, 18, 16, 12);
  layout->addWidget(Label(Q(request.tool_name), 18, c.text, true));
  layout->addWidget(Paragraph(Q(request.workspace_dir)));
  S action = Q(request.summary);
  for (auto& line : request.preview_lines) action += "\n" + Q(line);
  auto* preview = new QPlainTextEdit(action);
  preview->setReadOnly(true);
  layout->addWidget(preview, 1);
  layout->addWidget(
      Paragraph(Ui("Правило на сессию   ") + Q(request.suggested_pattern), 13, c.gold));
  auto* row = RowIn(layout);
  row->addWidget(Btn(Ui("Запретить"), "deny", [&] { box.reject(); }, "secondary"));
  row->addWidget(Btn(Ui("На сессию"), "allowSession", [&] { box.done(2); }, "secondary"));
  row->addWidget(Btn(Ui("Разрешить один раз"), "allowOnce", [&] { box.accept(); }, "primary"));
  Shortcut(&box, "Ctrl+G", [&] {
    Cancel(request.assistant_node_id);
    box.reject();
  });
  LimitDialog(&box, &window_, {740, 510});
  int choice = box.exec();
  manager.ResolveApproval(request.id, choice == 1   ? llm::ApprovalDecision::AllowOnce
                                      : choice == 2 ? llm::ApprovalDecision::AllowSession
                                                    : llm::ApprovalDecision::Deny);
}
void Runtime::Ask(const llm::QuestionRequest& request) {
  QDialog box(&window_);
  box.setWindowTitle(Ui("Уточнение"));
  auto* layout = Col(&box, 18, 16, 12);
  layout->addWidget(Paragraph(Q(request.question), 16, c.text));
  auto* list = new QListWidget;
  list->setSelectionMode(request.multi_select ? QAbstractItemView::MultiSelection
                                              : QAbstractItemView::SingleSelection);
  for (auto& option : request.options) list->addItem(Q(option));
  layout->addWidget(list, 1);
  auto* text = Named(new QLineEdit, "answer");
  text->setPlaceholderText(Ui("Свой ответ"));
  layout->addWidget(text);
  auto* row = RowIn(layout);
  row->addStretch();
  row->addWidget(Btn(Ui("Пропустить"), "skip", [&] { box.reject(); }));
  row->addWidget(Btn(Ui("Ответить"), "answer", [&] { box.accept(); }, "primary"));
  Shortcut(&box, "Ctrl+G", [&] {
    Cancel(request.assistant_node_id);
    box.reject();
  });
  LimitDialog(&box, &window_, {690, 470});
  llm::QuestionAnswer answer;
  answer.cancelled = box.exec() != QDialog::Accepted;
  if (!answer.cancelled) {
    answer.custom_text = text->text().toStdString();
    for (auto* item : list->selectedItems())
      answer.selected_options.push_back(item->text().toStdString());
  }
  manager.ResolveQuestion(request.id, std::move(answer));
}
}  // namespace desktop
