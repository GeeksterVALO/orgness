#pragma once
#include "visual.hpp"
#include <QStandardPaths>

namespace desktop {
struct Preferences {
  bool light = false, org_mode = false, left = true, right = true;
  bool tools = false, notes = false, auto_summary = false, media = false;
  bool trusted = false, auto_title = false;
  int text = 17, tree = 304, context = 336;
  QSize window{1440, 930};
  S folder;
  bool operator==(const Preferences&) const = default;
  void Load(QSettings& s) {
    folder = s.value("folder", QDir::homePath()).toString();
    trusted = s.value("trusted", false).toBool();
    tools = s.value("tools", false).toBool();
    notes = s.value("notes", false).toBool();
    auto_title = s.value("autoTitle", false).toBool();
    auto_summary = s.value("autoSummary", false).toBool();
    media = s.value("media", false).toBool();
    light = s.value("light", false).toBool();
    org_mode = s.value("org", false).toBool();
    left = s.value("left", true).toBool();
    right = s.value("right", true).toBool();
    text = qBound(14, s.value("text", 17).toInt(), 23);
    tree = qBound(270, s.value("tree", 304).toInt(), 540);
    context = qBound(294, s.value("context", 336).toInt(), 550);
    window = s.value("window", window).toSize().expandedTo({520, 420});
  }
  void Save(QSettings& s) const {
    s.setValue("folder", folder);
    s.setValue("tools", tools);
    s.setValue("trusted", trusted);
    s.setValue("notes", notes);
    s.setValue("autoTitle", auto_title);
    s.setValue("autoSummary", auto_summary);
    s.setValue("media", media);
    s.setValue("light", light);
    s.setValue("org", org_mode);
    s.setValue("left", left);
    s.setValue("right", right);
    s.setValue("text", text);
    s.setValue("tree", tree);
    s.setValue("context", context);
    s.setValue("window", window);
    s.sync();
  }
};

inline QStringList Protocols() {
  return {"Anthropic Messages", "OpenAI Chat", Ui("Совместимый с OpenAI")};
}
inline const QStringList endpoints{"https://api.anthropic.com/v1", "https://api.openai.com/v1",
                                   "http://localhost:11434/v1"};
inline const QStringList agents{"Codex", "Claude Code", "Antigravity"};
inline const QStringList commands{"codex", "claude", "agy"};

inline S FindCommand(int i) {
  QStringList dirs = qEnvironmentVariable("PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts);
  for (auto suffix : {"/.local/bin", "/.npm-global/bin", "/.agy/bin", "/.antigravity/bin"})
    dirs.append(QDir::homePath() + suffix);
#ifdef Q_OS_WIN
  dirs.prepend(qEnvironmentVariable("LOCALAPPDATA") + "/agy/bin");
  dirs.append(qEnvironmentVariable("APPDATA") + "/npm");
  if (i == 1)
    dirs.prepend(qEnvironmentVariable("APPDATA") +
                 "/npm/node_modules/@anthropic-ai/claude-code/bin");
#else
  // A Windows launcher imported into WSL is not a Linux installation.
  dirs.removeIf(
      [](const S& path) { return path.startsWith("/mnt/") && path.size() > 6 && path[6] == '/'; });
#endif
  dirs.removeIf([](const S& dir) { return !QDir::isAbsolutePath(dir); });
  if (dirs.isEmpty()) return {};
#ifdef Q_OS_WIN
  auto native = QStandardPaths::findExecutable(commands[i] + ".exe", dirs);
  if (!native.isEmpty()) return native;
#endif
#ifndef Q_OS_WIN
  return QStandardPaths::findExecutable(commands[i], dirs);
#else
  return {};
#endif
}

struct Profile {
  S name, model, url;
  int provider = 0;
  bool auth = true;
  int limit = 128000, threshold = 80;
  bool operator==(const Profile&) const = default;
  S Provider() const {
    return provider == 0 ? "anthropic" : provider == 1 ? "openai" : "compatible";
  }
  S Check() const {
    static const QRegularExpression id("^[a-zA-Z0-9][a-zA-Z0-9._-]{0,62}$");
    static const QRegularExpression model_id("^[a-zA-Z0-9][a-zA-Z0-9_./:+-]{0,158}$");
    if (!id.match(name).hasMatch() || name.compare("none", Qt::CaseInsensitive) == 0)
      return Ui("Для имени используйте латиницу, цифры, дефис, точку и подчёркивание.");
    if (!model_id.match(model).hasMatch()) return Ui("Введите идентификатор модели без пробелов.");
    const QUrl u(url, QUrl::StrictMode);
    if (!u.isValid() || u.host().isEmpty() || !u.userInfo().isEmpty() || u.hasQuery() ||
        u.hasFragment() || (u.scheme() != "https" && u.scheme() != "http") || url.contains('\n'))
      return Ui("Укажите адрес HTTP(S) без логина, ключей и параметров.");
    if (limit < 1024 || limit > 10000000 || threshold < 11 || threshold > 99 || provider < 0 ||
        provider > 2)
      return Ui("Проверьте параметры модели.");
    return {};
  }
};

struct Catalog {
  QList<Profile> items;
  S fallback;
  int agent = -1;
  QStringList paths{"", "", ""};
  bool operator==(const Catalog&) const = default;
  QStringList Names() const {
    QStringList names;
    for (const auto& item : items) names << item.name;
    return names;
  }
  S Executable(int index) const {
    return paths.at(index).isEmpty() ? FindCommand(index) : paths.at(index);
  }
  void Load(QSettings& store) {
    agent = qBound(-1, store.value("agent", -1).toInt(), 2);
    for (int i = 0; i < 3; i++) paths[i] = store.value("cli/" + commands[i]).toString();
    fallback = store.value("defaultProfile").toString();
    int count = store.beginReadArray("profiles");
    for (int i = 0; i < count; i++) {
      store.setArrayIndex(i);
      Profile p{store.value("name").toString(),      store.value("model").toString(),
                store.value("url").toString(),       store.value("provider").toInt(),
                store.value("auth", true).toBool(),  store.value("limit", 128000).toInt(),
                store.value("threshold", 80).toInt()};
      if (p.Check().isEmpty()) items << p;
    }
    store.endArray();
  }
  void Save(QSettings& store) const {
    store.setValue("agent", agent);
    for (int i = 0; i < 3; i++) store.setValue("cli/" + commands[i], paths[i]);
    store.setValue("defaultProfile", fallback);
    store.beginWriteArray("profiles", int(items.size()));
    for (int i = 0; i < items.size(); i++) {
      const auto& p = items[i];
      store.setArrayIndex(i);
      store.setValue("name", p.name);
      store.setValue("model", p.model);
      store.setValue("url", p.url);
      store.setValue("provider", p.provider);
      store.setValue("auth", p.auth);
      store.setValue("limit", p.limit);
      store.setValue("threshold", p.threshold);
    }
    store.endArray();
    store.sync();
  }
  llm::GlobalConfig Config() const {
    S text = "* Profiles\n";
    for (const auto& p : items) {
      text += "** " + p.name + "\n:PROPERTIES:\n:PROVIDER: " + p.Provider() +
              "\n:MODEL: " + p.model + "\n:BASE_URL: " + p.url +
              "\n:CONTEXT_WINDOW: " + Number(p.limit) +
              "\n:COMPACT_THRESHOLD: " + S::number(p.threshold / 100.0, 'f', 2) + "\n:END:\n";
    }
    auto result = llm::ParseGlobalConfig(text.toStdString());
    auto shared = Shared();
    result.defaults = shared.defaults;
    result.permission_lines = shared.permission_lines;
    result.mcp_servers = shared.mcp_servers;
    result.hooks = shared.hooks;
    result.web_search_props = shared.web_search_props;
    if (!fallback.isEmpty()) result.defaults.emplace_back("PROFILE", fallback.toStdString());
    result.profiles.insert(result.profiles.end(), shared.profiles.begin(), shared.profiles.end());
    return result;
  }
  static S SharedFile() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) +
           "/orgness/config.org";
  }
  static llm::GlobalConfig Shared() {
    QFile f(SharedFile());
    if (f.open(QIODevice::ReadOnly)) return llm::ParseGlobalConfig(f.readAll().toStdString());
    return {};
  }
  llm::ConfigResult Resolve(const Session& s) const {
    const auto config = Config();
    return llm::ResolveConfig(s.doc, s.current, &config);
  }
  bool AskKey(const llm::ResolvedConfig& cfg) const {
    for (const auto& p : items)
      if (p.name.compare(Q(cfg.profile_name), Qt::CaseInsensitive) == 0) return p.auth;
    return !cfg.read_api_key_command.empty() || cfg.provider_name == "anthropic" ||
           cfg.provider_name == "openai";
  }
  S Validate(const Profile& p, int edited) const {
    S error = p.Check();
    if (!error.isEmpty()) return error;
    for (int i = 0; i < items.size(); i++)
      if (i != edited && items[i].name.compare(p.name, Qt::CaseInsensitive) == 0)
        return Ui("Профиль с таким именем уже существует.");
    if (Shared().FindProfile(p.name.toStdString())) return Ui("Имя уже используется в config.org.");
    return {};
  }
};
}  // namespace desktop
