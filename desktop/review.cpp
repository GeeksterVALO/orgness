#include "runtime.hpp"
#include "window.hpp"
#include "llm/instructions.hpp"
#include "util/file_kind.hpp"

namespace desktop {
namespace {
S ConfigDir() {
  return QFileInfo(Catalog::SharedFile()).absolutePath();
}

void Append(Id& text, const Id& part) {
  if (part.empty()) return;
  if (!text.empty()) text += "\n\n";
  text += part;
}

// A document can choose a profile but cannot provide a program to run for credentials.
S TrustedKey(const Request& req) {
  const auto& cfg = req.config;
  if (cfg.read_api_key_command.empty()) return {};
  auto ref = org::ParseOrg("");
  if (!cfg.profile_name.empty()) org::UpsertFileKeyword(ref, "PROFILE", cfg.profile_name);
  auto trusted = llm::ResolveConfig(ref, {}, &req.global);
  if (!trusted.Ok() || cfg.base_url != trusted.config.base_url ||
      cfg.provider_name != trusted.config.provider_name ||
      cfg.read_api_key_command != trusted.config.read_api_key_command)
    return {};
  return Q(trusted.config.read_api_key_command);
}
}  // namespace

std::filesystem::path Window::Workspace() const {
  auto dir =
      session.filename.isEmpty() ? prefs_.folder : QFileInfo(session.filename).absolutePath();
  return org::ResolveSessionCwd(session.doc, Path(dir), Path(dir));
}

llm::ContextResult Runtime::Context(const Id& id, bool leaf, bool tools, const Id& skill) const {
  Id notes;
  if (window_.prefs_.notes) {
    auto base = Path(ConfigDir());
    notes = llm::LoadAgentsInstructions(window_.Workspace(), base / "AGENTS.org");
    Append(notes, llm::LoadMemoryContextSnippet(base / "memory.org"));
  }
  Append(notes, skill);
  return llm::AssembleContext(session_.doc, id, leaf, tools, notes);
}

void Runtime::CollectAttachments(Request& req) {
  if (req.cli.agent >= 0 || req.compact || session_.filename.isEmpty()) return;
  auto dir = Path(session_.filename).parent_path();
  static const QRegularExpression link(R"(\[\[(file:[^\]\r\n]+)\](?:\[[^\]\r\n]*\])?\])");
  for (auto& message : req.context.messages) {
    if (message.role != llm::Role::User) continue;
    const auto text = Q(message.text);
    auto links = link.globalMatch(text);
    QSet<S> included;
    while (links.hasNext() && message.images.size() < 4) {
      auto token = links.next().captured(1);
      auto path = orgness::util::ResolveFileLinkPath(token.toStdString(), dir);
      auto name = DisplayPath(path.lexically_normal());
      if (!attachments.contains(name) || included.contains(name)) continue;
      QFile file(name);
      QFileInfo meta(name);
      if (!meta.isFile() || meta.isSymLink() || meta.size() > 10 * 1024 * 1024 ||
          !file.open(QIODevice::ReadOnly))
        continue;
      auto bytes = file.read(10 * 1024 * 1024 + 1);
      if (bytes.size() > 10 * 1024 * 1024) continue;
      auto mime = QMimeDatabase().mimeTypeForData(bytes).name();
      if (!QStringList{"image/png", "image/jpeg", "image/gif", "image/webp"}.contains(mime))
        continue;
      message.images.push_back({mime.toStdString(), bytes.toBase64().toStdString()});
      included.insert(name);
      req.files.append(meta.fileName());
    }
  }
}

void Runtime::Review(bool send, bool compact, bool schedule) {
  auto& w = window_;
  w.Flush();
  if (!session_.Node()) return;
  auto alert = [&](S error) { QMessageBox::warning(&w, Ui("Запрос"), error); };
  auto target = session_.current;
  auto slash = llm::ParseLeadingSlashCommand(session_.Node()->body);
  Id extra, profile, focus;
  bool use_plan = plan;
  if (auto mode = org::GetProperty(*session_.Node(), "MODE");
      mode && org::EqualsIgnoreCaseAscii(*mode, "plan"))
    use_plan = true;
  if (slash && session_.Prompt() && !compact) {
    if (slash->first == "clear-thread" && send) {
      w.Change([&] {
        org::UpsertNodeProperties(session_.doc, target, {{"THREAD", "new"}});
        org::SetNodeRawBody(session_.doc, target, slash->second);
      });
      return;
    }
    if (slash->first == "compact") {
      compact = true;
      focus = slash->second;
    } else
      for (const auto& skill : llm::DiscoverSkills(w.Workspace(), Path(ConfigDir()) / "skills")) {
        if (!org::EqualsIgnoreCaseAscii(skill.name, slash->first)) continue;
        extra = skill.body;
        profile = skill.profile;
        use_plan |= skill.mode == "plan";
        break;
      }
  }
  if (send && !compact &&
      (!session_.Prompt() || org::HasTag(*session_.Node(), "noexport") ||
       (session_.RawBody().trimmed().isEmpty() && session_.Node()->title.empty()))) {
    alert(Ui("Выберите непустой узел USER или MERGE без тега noexport."));
    return;
  }
  Request req;
  req.target = target;
  req.compact = compact;
  req.scheduled = schedule;
  req.workspace = w.Workspace();
  req.global = w.profiles.Config();
  auto cfg = llm::ResolveConfig(session_.doc, target, &req.global);
  if (!profile.empty()) {
    auto temp = session_.doc;
    org::UpsertNodeProperties(temp, target, {{"PROFILE", profile}});
    cfg = llm::ResolveConfig(temp, target, &req.global);
  }
  req.config = cfg.config;
  req.cli.agent = w.profiles.agent;
  if (req.cli.agent >= 0) {
    req.cli.executable = w.profiles.Executable(req.cli.agent);
    req.cli.folder = DisplayPath(req.workspace);
    req.config.model = commands[req.cli.agent].toStdString();
    req.config.provider_name = req.config.model;
  } else {
    if (send && !cfg.Ok()) {
      if (!cfg.error.starts_with("MODEL is not set")) alert(Q(cfg.error));
      w.SettingsPage(req.global.profiles.empty() ? 0 : 1);
      return;
    }
    if (w.prefs_.trusted) req.command = TrustedKey(req);
    req.ask = req.command.isEmpty() && w.profiles.AskKey(cfg.config);
    req.auto_title = !compact && w.prefs_.auto_title;
    req.auto_summary = !compact && w.prefs_.auto_summary && req.config.context_window > 0;
    req.tools = w.prefs_.tools && !compact;
  }
  req.plan = use_plan && !compact;
  if (!w.prefs_.trusted) {
    req.global.mcp_servers.clear();
    req.global.web_search_props.clear();
    req.global.hooks.clear();
  }
  req.config.read_api_key_command = req.command.toStdString();
  if (req.tools && session_.filename.isEmpty() && send) {
    alert(
        Ui("Сначала сохраните сессию. Для инструментов нужны рабочая папка и контрольные точки."));
    return;
  }
  if (req.tools && send && w.prefs_.trusted && !req.global.mcp_servers.empty()) ConnectTools();
  if (req.tools)
    for (auto spec : manager.Tools().Specs())
      if (!(req.plan && spec.requires_approval)) req.specs.push_back(std::move(spec));
  req.context = Context(target, cfg.config.merge_leaf_only, req.tools, extra);
  if (compact) {
    if (req.context.messages.empty()) {
      alert(Ui("В этой ветке нет сообщений для сжатия."));
      return;
    }
    req.context = llm::BuildCompactionRequest(req.context, focus);
  }
  if (req.plan) Append(req.context.system_prompt, Id(llm::kPlanInstruction));
  CollectAttachments(req);
  req.cli.input = Transcript(req.context);
  if (send && !req.Problem().isEmpty()) {
    alert(req.Problem());
    return;
  }
  if (send && (req.tools || req.cli.agent >= 0) && !QFileInfo(DisplayPath(req.workspace)).isDir()) {
    alert(Ui("Рабочая папка недоступна."));
    return;
  }
  RequestDialog dialog(&w, std::move(req), send);
  if (dialog.exec() != QDialog::Accepted || !send) return;
  if (schedule) {
    auto fingerprint = Fingerprint(dialog.request);
    alarms[target] = {std::move(dialog.request), fingerprint};
    w.RefreshActivity();
    return;
  }
  if (!Start(std::move(dialog.request))) alert(Ui("Не удалось запустить запрос."));
}

void Runtime::ConnectTools() {
  if (!window_.prefs_.trusted || Busy()) return;
  auto config = window_.profiles.Config();
  std::vector<Id> errors;
  QProgressDialog wait(Ui("Подключение MCP…"), {}, 0, 0, &window_);
  wait.setCancelButton(nullptr);
  wait.setWindowModality(Qt::WindowModal);
  wait.setAutoClose(false);
  auto* worker = QThread::create([&] { manager.SyncMcpTools(config, &errors); });
  QObject::connect(worker, &QThread::finished, &wait, &QDialog::accept);
  worker->start();
  wait.exec();
  worker->wait();
  delete worker;
  if (!errors.empty()) QMessageBox::warning(&window_, "MCP", Q(errors.front()));
}
}  // namespace desktop
