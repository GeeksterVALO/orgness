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
  bool ask = false;
  S Problem() const {
    if (context.messages.empty())
      return "В запрос не попали сообщения. Проверьте содержимое и тег noexport.";
    if (cli.agent >= 0) {
      if (!QFileInfo(cli.executable).isExecutable() || !QFileInfo(cli.executable).isFile())
        return "Выберите исполняемый файл агента в настройках.";
      if (!QFileInfo(cli.folder).isDir()) return "Рабочая папка недоступна.";
      return {};
    }
    const QUrl endpoint(Q(config.base_url), QUrl::StrictMode);
    if (!endpoint.isValid() || endpoint.host().isEmpty() || !endpoint.userInfo().isEmpty() ||
        endpoint.hasFragment() || endpoint.hasQuery())
      return "Недопустимый адрес API.";
    if (endpoint.scheme() != "https" &&
        !(endpoint.scheme() == "http" &&
          QStringList{"localhost", "127.0.0.1", "::1"}.contains(endpoint.host())))
      return "Для внешнего API необходим HTTPS.";
    if (config.model.empty()) return "Выберите модель.";
    return {};
  }
  Result Run(const std::atomic_bool& cancelled, Output output) const {
    try {
      if (cli.agent >= 0) return AgentTurn(cli, cancelled, output).Run();
      auto provider = llm::MakeProvider(config.protocol);
      auto turn = provider->StreamTurn(
          config, key.toStdString(), context.system_prompt, context.messages, {},
          [&] { return cancelled.load(); },
          [&](const llm::StreamEvent& ev) {
            if (ev.kind == llm::StreamEvent::Kind::TextDelta) output(Q(ev.text));
          });
      if (cancelled) return {{}, "Отменено", {}};
      if (!turn.error.empty()) return {{}, Q(turn.error), {}};
      if (turn.stop_reason == llm::StopReason::ToolUse)
        return {{}, "Модель запросила недоступный инструмент.", {}};
      if (turn.text.empty()) return {{}, "Получен пустой ответ", {}};
      return {Q(turn.text), {}, Q(turn.thinking)};
    } catch (const std::exception& e) {
      return {{}, S::fromUtf8(e.what()), {}};
    }
  }
};

// Only the visible confirmation can start a request. Keys are never persisted.
class RequestDialog : public QDialog {
 public:
  Result result;
  RequestDialog(QWidget* owner, Request request, bool send)
      : QDialog(owner), request_(std::move(request)) {
    setWindowTitle(send ? "Подтверждение отправки" : "Контекст запроса");
    auto* layout = Col(this, 19, 17, 13);
    const auto& cli = request_.cli;
    S destination = cli.agent >= 0
                        ? agents[cli.agent] + "   ·   " + cli.executable
                        : Q(request_.config.model) + "   ·   " + Q(request_.config.base_url);
    layout->addWidget(Label(send ? destination : "Сообщения Orgness", 16, c.text, true, true));
    if (cli.agent >= 0 && send)
      layout->addWidget(Paragraph(
          "Папка агента: " + cli.folder +
              "\nПрименятся настройки установленного агента. Убедитесь, что доверяете папке.",
          13, c.gold));
    layout->addWidget(
        Paragraph("Текстовый контекст. Ссылки на вложения не загружаются.", 13, c.muted));
    view_ = Named(new QPlainTextEdit(cli.input), "transcript");
    view_->setReadOnly(true);
    view_->setStyleSheet("font-size:15px;");
    layout->addWidget(view_, 1);
    if (cli.agent < 0 && !request_.config.model.empty()) {
      auto* show = new QCheckBox("Показать тело запроса API в JSON");
      layout->addWidget(show);
      connect(show, &QCheckBox::toggled, this, [this](bool json) {
        if (!json) {
          view_->setPlainText(request_.cli.input);
          return;
        }
        const auto& ctx = request_.context;
        const auto& cfg = request_.config;
        auto body = cfg.protocol == llm::WireProtocol::AnthropicMessages
                        ? llm::BuildAnthropicRequestJson(cfg, ctx.system_prompt, ctx.messages, {})
                        : llm::BuildOpenAiRequestJson(cfg, ctx.system_prompt, ctx.messages, {});
        view_->setPlainText(Q(body.dump(2, ' ', false, nlohmann::json::error_handler_t::replace)));
      });
    }
    if (send && cli.agent < 0 && request_.ask) {
      key_ = new QLineEdit;
      key_->setEchoMode(QLineEdit::Password);
      key_->setPlaceholderText("Ключ API для этого запроса");
      layout->addWidget(key_);
    }
    status_ = Paragraph("", 14, c.warning);
    layout->addWidget(status_);
    auto* row = RowIn(layout);
    row->addStretch();
    cancel_ = Btn(send ? "Отмена" : "Закрыть", "cancel", [this] { reject(); }, "secondary");
    row->addWidget(cancel_);
    if (send) {
      send_ = Btn("Отправить", "confirmSend", [this] { Start(); }, "primary");
      row->addWidget(send_);
    }
    LimitDialog(this, owner, {760, 690});
  }
  ~RequestDialog() override {
    cancelled_ = true;
    if (worker_) worker_->wait();
  }

 protected:
  void reject() override {
    if (worker_ && worker_->isRunning()) {
      cancelled_ = true;
      cancel_->setEnabled(false);
      status_->setText("Остановка…");
    } else
      QDialog::reject();
  }

 private:
  Request request_;
  std::atomic_bool cancelled_{false};
  QThread* worker_ = nullptr;
  QPlainTextEdit* view_;
  QLineEdit* key_ = nullptr;
  QLabel* status_;
  QPushButton *cancel_, *send_ = nullptr;
  void Start() {
    if (worker_) return;
    if (key_) {
      request_.key = key_->text().trimmed();
      if (request_.key.isEmpty()) {
        key_->setFocus();
        return;
      }
      key_->clear();
      key_->hide();
    }
    send_->hide();
    cancel_->setText("Остановить");
    if (auto* show = findChild<QCheckBox*>()) show->hide();
    view_->clear();
    status_->setText("Ожидаем ответ…");
    worker_ = QThread::create([this] {
      result = request_.Run(cancelled_, [this](S delta) {
        QMetaObject::invokeMethod(
            this,
            [this, delta] {
              view_->moveCursor(QTextCursor::End);
              view_->insertPlainText(delta);
            },
            Qt::QueuedConnection);
      });
    });
    worker_->setParent(this);
    connect(worker_, &QThread::finished, this, [this] {
      request_.key.clear();
      if (cancelled_) {
        QDialog::reject();
        return;
      }
      if (!result.error.isEmpty()) {
        status_->setText(result.error);
        cancel_->setText("Закрыть");
        return;
      }
      accept();
    });
    worker_->start();
  }
};
}  // namespace desktop
