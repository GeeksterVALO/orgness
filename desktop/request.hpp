#pragma once
#include "agent.hpp"
#include "settings.hpp"
#include "llm/provider.hpp"

namespace desktop {
struct Request {
  llm::ContextResult context;
  llm::ResolvedConfig config;
  Launch cli;
  S key;
  bool ask = false, tools = false, plan = false, compact = false, scheduled = false,
       auto_summary = false, auto_title = false;
  Id target;
  std::filesystem::path workspace;
  llm::GlobalConfig global;
  std::vector<llm::ToolSpec> specs;
  QStringList files;
  S command;
  S Problem() const {
    if (context.messages.empty())
      return Ui("В запрос не попали сообщения. Проверьте содержимое и тег noexport.");
    if (cli.agent >= 0) {
      if (!QFileInfo(cli.executable).isExecutable() || !QFileInfo(cli.executable).isFile())
        return Ui("Выберите исполняемый файл агента в настройках.");
      if (!QFileInfo(cli.folder).isDir()) return Ui("Рабочая папка недоступна.");
      return {};
    }
    const QUrl endpoint(Q(config.base_url), QUrl::StrictMode);
    if (!endpoint.isValid() || endpoint.host().isEmpty() || !endpoint.userInfo().isEmpty() ||
        endpoint.hasFragment() || endpoint.hasQuery())
      return Ui("Недопустимый адрес API.");
    if (endpoint.scheme() != "https" &&
        !(endpoint.scheme() == "http" &&
          QStringList{"localhost", "127.0.0.1", "::1"}.contains(endpoint.host())))
      return Ui("Для внешнего API необходим HTTPS.");
    if (config.model.empty()) return Ui("Выберите модель.");
    return {};
  }
};

class RequestDialog : public QDialog {
 public:
  Request request;
  RequestDialog(QWidget* owner, Request initial, bool send)
      : QDialog(owner), request(std::move(initial)) {
    setWindowTitle(!send               ? Ui("Контекст запроса")
                   : request.scheduled ? Ui("Подтверждение расписания")
                                       : Ui("Подтверждение отправки"));
    auto* layout = Col(this, 19, 17, 12);
    const auto& cli = request.cli;
    S destination = cli.agent >= 0
                        ? agents[cli.agent] + "   ·   " + cli.executable
                        : Q(request.config.model) + "   ·   " + Q(request.config.base_url);
    layout->addWidget(Label(send ? destination : Ui("Сообщения Orgness"), 16, c.text, true, true));
    if (request.scheduled)
      layout->addWidget(
          Paragraph(Ui("Пока документ открыт, этот запрос будет отправляться в указанное время, "
                       "включая повторы. Изменение запроса остановит расписание."),
                    14, c.gold));
    if (cli.agent >= 0 || request.tools) {
      auto info = cli.agent >= 0 ? S(Ui("Установленный агент"))
                  : request.plan ? S(Ui("План · только чтение"))
                                 : S(Ui("Инструменты Orgness · правила config.org"));
      layout->addWidget(Paragraph(info + "    ·    " + DisplayPath(request.workspace), 13, c.gold));
    }
    if (!request.files.isEmpty())
      layout->addWidget(Paragraph(Ui("Изображения   ") + request.files.join(", "), 13, c.gold));
    if (request.auto_title)
      layout->addWidget(Paragraph(
          Ui("Для заголовка каждого ответа будет отправлен отдельный запрос к API."), 13, c.muted));
    if (request.auto_summary)
      layout->addWidget(Paragraph(
          Ui("При заполнении контекста будет выполнен дополнительный запрос для SUMMARY."), 13,
          c.muted));
    auto* view = Named(new QPlainTextEdit(cli.input), "transcript");
    view->setReadOnly(true);
    view->setStyleSheet("font-size:15px;");
    layout->addWidget(view, 1);
    if (cli.agent < 0 && !request.config.model.empty()) {
      auto* show = Named(new QCheckBox(Ui("Показать тело запроса API в JSON")), "json");
      layout->addWidget(show);
      connect(show, &QCheckBox::toggled, this, [this, view](bool json) {
        if (!json) {
          view->setPlainText(request.cli.input);
          return;
        }
        const auto& ctx = request.context;
        const auto& cfg = request.config;
        auto body =
            cfg.protocol == llm::WireProtocol::AnthropicMessages
                ? llm::BuildAnthropicRequestJson(cfg, ctx.system_prompt, ctx.messages,
                                                 request.specs)
                : llm::BuildOpenAiRequestJson(cfg, ctx.system_prompt, ctx.messages, request.specs);
        view->setPlainText(Q(body.dump(2, ' ', false, nlohmann::json::error_handler_t::replace)));
      });
    }
    if (!request.command.isEmpty())
      layout->addWidget(
          Paragraph(Ui("Ключ запрашивается через доверенный профиль config.org."), 13, c.gold));
    QLineEdit* key = nullptr;
    if (send && request.ask) {
      key = new QLineEdit;
      key->setEchoMode(QLineEdit::Password);
      key->setPlaceholderText(request.scheduled ? Ui("Ключ API до отключения расписания")
                                                : Ui("Ключ API для этого запуска"));
      layout->addWidget(key);
    }
    auto* row = RowIn(layout);
    row->addStretch();
    row->addWidget(
        Btn(send ? Ui("Отмена") : Ui("Закрыть"), "cancel", [this] { reject(); }, "secondary"));
    if (send)
      row->addWidget(Btn(
          request.scheduled ? Ui("Включить") : Ui("Отправить"), "confirmSend",
          [this, key] {
            if (key) {
              request.key = key->text().trimmed();
              if (request.key.isEmpty()) {
                key->setFocus();
                return;
              }
              key->clear();
            }
            accept();
          },
          "primary"));
    LimitDialog(this, owner, {760, 690});
  }
};
}  // namespace desktop
