#include "llm/http_stream.hpp"
#include "llm/sse.hpp"
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>
#include <QUrl>

namespace orgness::llm {
// Called by StreamTurn on its worker thread. Keep Qt sockets on that thread.
HttpResponse HttpPostSse(const HttpRequest& req, const std::function<bool()>& cancelled,
                         const std::function<void(std::string_view, std::string_view)>& callback) {
  HttpResponse out;
  if (cancelled()) {
    out.cancelled = true;
    return out;
  }
  QNetworkAccessManager network;
  QNetworkRequest post(QUrl(QString::fromStdString(req.url), QUrl::StrictMode));
  post.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                    QNetworkRequest::ManualRedirectPolicy);
  post.setTransferTimeout(120000);
  for (const auto& header : req.headers) {
    auto line = QByteArray::fromStdString(header);
    int colon = line.indexOf(':');
    if (colon > 0) post.setRawHeader(line.left(colon), line.mid(colon + 1).trimmed());
  }
  auto* reply = network.post(post, QByteArray::fromStdString(req.body));
  QEventLoop loop;
  QTimer stop;
  SseParser parser(callback);
  bool failed = false;
  auto drain = [&] {
    if (!reply->isOpen()) return;
    out.status_code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    auto data = reply->readAll();
    if (out.status_code >= 200 && out.status_code < 300) {
      try {
        parser.Feed({data.constData(), size_t(data.size())});
      } catch (...) {
        failed = true;
        reply->abort();
      }
    } else if (out.error_body.size() < 16384) {
      out.error_body.append(data.constData(),
                            std::min(size_t(data.size()), 16384 - out.error_body.size()));
    }
  };
  QObject::connect(&stop, &QTimer::timeout, &loop, [&] {
    if (cancelled()) {
      out.cancelled = true;
      reply->abort();
    }
  });
  QObject::connect(reply, &QIODevice::readyRead, &loop, drain);
  QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
  stop.start(80);
  if (!reply->isFinished()) loop.exec();
  stop.stop();
  drain();
  if (!failed && !out.cancelled) parser.Finish();
  out.attempts = 1;
  if (failed)
    out.transport_err = "Некорректное событие потока";
  else if (reply->error() != QNetworkReply::NoError && !out.cancelled && out.status_code < 400)
    out.transport_err = reply->errorString().toStdString();
  return out;
}

std::string ExtractHttpErrorMessage(const HttpResponse& r) {
  if (!r.transport_err.empty()) return r.transport_err;
  if (r.status_code == 401 || r.status_code == 403) return "Проверьте доступ и ключ API";
  return "HTTP " + std::to_string(r.status_code);
}
}  // namespace orgness::llm
