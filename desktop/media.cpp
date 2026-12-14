#include "window.hpp"
#include "source.hpp"
#include "runtime.hpp"
#include "util/file_kind.hpp"
#include <QAudioOutput>
#include <QMediaPlayer>
#include <QVideoWidget>

namespace desktop {
namespace {
namespace util = orgness::util;
S LocalName(const Session& session, const S& target) {
  return DisplayPath(
      util::ResolveFileLinkPath(target.toStdString(), Path(session.filename).parent_path())
          .lexically_normal());
}
bool InFolder(const S& dir, const S& filename) {
  auto base = QFileInfo(dir).canonicalFilePath();
  auto path = QFileInfo(filename).canonicalFilePath();
  if (base.isEmpty() || path.isEmpty()) return false;
  auto rel = QDir(base).relativeFilePath(path);
  return !QDir::isAbsolutePath(rel) && rel != ".." && !rel.startsWith("../");
}
QPixmap Picture(const S& file, QSize bound) {
  QImageReader reader(file);
  reader.setAutoTransform(true);
  auto size = reader.size();
  if (!size.isValid() || size.width() > 32000 || size.height() > 32000) return {};
  if (size.width() > bound.width() || size.height() > bound.height())
    reader.setScaledSize(size.scaled(bound, Qt::KeepAspectRatio));
  return QPixmap::fromImage(reader.read());
}
void Player(QDialog& dialog, QBoxLayout* layout, const S& file) {
  auto* player = new QMediaPlayer(&dialog);
  auto* audio = new QAudioOutput(&dialog);
  auto* screen = new QVideoWidget;
  player->setAudioOutput(audio);
  player->setVideoOutput(screen);
  layout->addWidget(screen, 1);
  auto* status = Paragraph("", 13, c.muted);
  layout->addWidget(status);
  auto* controls = RowIn(layout);
  auto toggle = [player] {
    if (player->playbackState() == QMediaPlayer::PlayingState)
      player->pause();
    else
      player->play();
  };
  auto full = [screen] { screen->setFullScreen(!screen->isFullScreen()); };
  auto mute = [audio] { audio->setMuted(!audio->isMuted()); };
  auto seek = [player](int delta) {
    player->setPosition(qBound<qint64>(0, player->position() + delta, player->duration()));
  };
  controls->addWidget(Btn(Ui("Пуск / пауза"), "play", toggle));
  auto* slider = new QSlider(Qt::Horizontal);
  controls->addWidget(slider, 1);
  controls->addWidget(Btn(Ui("Звук"), "mute", mute));
  controls->addWidget(Btn(Ui("На весь экран"), "fullscreen", full));
  QObject::connect(slider, &QSlider::sliderMoved, player, &QMediaPlayer::setPosition);
  QObject::connect(player, &QMediaPlayer::durationChanged, slider,
                   [slider](qint64 n) { slider->setRange(0, int(n)); });
  QObject::connect(
      player, &QMediaPlayer::positionChanged, slider, [slider, status, player](qint64 n) {
        if (!slider->isSliderDown()) slider->setValue(int(n));
        status->setText(Number(n / 1000) + " / " + Number(player->duration() / 1000) + Ui(" с"));
      });
  QObject::connect(player, &QMediaPlayer::errorOccurred, status,
                   [status](auto, const S& msg) { status->setText(msg); });
  {
    auto* target = &dialog;
    Shortcut(target, "Space", toggle);
    Shortcut(target, "M", mute);
    Shortcut(target, "[", [seek] { seek(-5000); });
    Shortcut(target, "]", [seek] { seek(5000); });
    Shortcut(target, "Return", full);
  }
  auto* exit = new QShortcut(QKeySequence(Qt::Key_Escape), screen);
  exit->setContext(Qt::WidgetShortcut);
  QObject::connect(exit, &QShortcut::activated, screen, [screen] { screen->setFullScreen(false); });
  player->setSource(QUrl::fromLocalFile(file));
  player->play();
}
}  // namespace

void Window::Attach(bool clipboard) {
  Flush();
  if (!session.Editable()) {
    QMessageBox::information(this, Ui("Вложение"), Ui("Выберите редактируемый узел."));
    return;
  }
  if (session.filename.isEmpty() && !SaveFile()) return;
  org::AttachResult result;
  auto path = Path(session.filename);
  if (clipboard) {
    auto picture = QApplication::clipboard()->image();
    if (picture.isNull()) {
      QMessageBox::information(this, Ui("Буфер обмена"), Ui("В буфере нет изображения."));
      return;
    }
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (!picture.save(&buffer, "PNG")) return;
    result = org::WriteClipboardPngToArtifacts(path, png.toStdString());
  } else {
    auto file = QFileDialog::getOpenFileName(this, Ui("Прикрепить файл"), DisplayPath(Workspace()));
    if (file.isEmpty()) return;
    result = org::AttachFileToArtifacts(path, file.toStdString());
  }
  if (!result.error.empty()) {
    QMessageBox::warning(this, Ui("Вложение"), Q(result.error));
    return;
  }
  auto link = Q(result.relative_link);
  runtime_->attachments.insert(LocalName(session, link));
  if (prefs_.org_mode) SetMode(false);
  auto cursor = editor_->textCursor();
  cursor.insertText((cursor.atBlockStart() ? S() : "\n") + "[[" + link + "]]\n");
  editor_->setTextCursor(cursor);
  Flush();
  Refresh();
}

void Window::PreviewBody(QBoxLayout* items, const org::OrgNode& node) {
  static const QRegularExpression link(R"(\[\[(file:[^\]\r\n]+)\](?:\[[^\]\r\n]*\])?\])");
  const auto text = Q(node.body);
  auto matches = link.globalMatch(text);
  while (matches.hasNext()) {
    auto target = matches.next().captured(1);
    auto file = LocalName(session, target);
    auto info = QFileInfo(file);
    auto* row = RowIn(items);
    auto* open = Btn(info.fileName(), "media", [this, target] { ShowMedia(target); }, "secondary");
    open->setToolTip(file);
    open->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    row->addWidget(open, 1);
    if (profiles.agent < 0 && node.kind == Kind::User && !session.filename.isEmpty()) {
      auto* send = Named(new QCheckBox(Ui("В API")), "includeImage");
      send->setToolTip(
          Ui("Включить это изображение в запросы открытой сессии. PNG, JPEG, GIF, WebP до 10 МБ."));
      send->setChecked(runtime_->attachments.contains(file));
      row->addWidget(send);
      connect(send, &QCheckBox::clicked, this, [this, file, send](bool enabled) {
        if (!enabled)
          runtime_->attachments.remove(file);
        else if (QMessageBox::question(
                     this, Ui("Вложение"),
                     Ui("Добавлять в запросы API изображение из файла\n") + file + "?",
                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
          runtime_->attachments.insert(file);
        else
          send->setChecked(false);
      });
    }
    if (!prefs_.media || session.filename.isEmpty() ||
        !InFolder(QFileInfo(session.filename).absolutePath(), file) || !info.isFile() ||
        info.size() > 32 * 1024 * 1024)
      continue;
    auto thumb = Picture(file, {280, 170});
    if (!thumb.isNull()) {
      auto* label = Named(new QLabel, "thumbnail");
      label->setPixmap(thumb);
      items->addWidget(label);
    }
  }
}

void Window::ShowMedia(const S& link) {
  auto name = LocalName(session, link);
  if (!QFileInfo(name).isFile()) {
    QMessageBox::information(this, Ui("Файл"), Ui("Файл не найден."));
    return;
  }
  auto probe = util::ProbeFileLink(link.toStdString(), Path(session.filename).parent_path());
  QDialog box(this);
  box.setWindowTitle(QFileInfo(name).fileName());
  auto* layout = Col(&box, 14, 12, 10);
  auto* bar = RowIn(layout);
  bar->addWidget(Paragraph(name, 13, c.muted), 1);
  bar->addWidget(Btn(Ui("Закрыть"), "closeMedia", [&] { box.reject(); }));
  if (probe.kind == util::FileKind::Video || probe.mime.starts_with("audio/")) {
    Player(box, layout, name);
  } else if (probe.kind == util::FileKind::Image) {
    auto* picture = new QLabel;
    picture->setAlignment(Qt::AlignCenter);
    if (probe.mime == "image/gif") {
      auto* movie = new QMovie(name, {}, picture);
      picture->setMovie(movie);
      movie->start();
      Shortcut(&box, "Space", [movie] { movie->setPaused(movie->state() == QMovie::Running); });
    } else
      picture->setPixmap(Picture(name, {3200, 2400}));
    auto* scroll = new QScrollArea;
    scroll->setWidget(picture);
    scroll->setWidgetResizable(true);
    layout->addWidget(scroll, 1);
  } else if (probe.kind == util::FileKind::Text) {
    QFile file(name);
    if (!file.open(QIODevice::ReadOnly)) return;
    auto* text = new QPlainTextEdit(S::fromUtf8(file.read(8 * 1024 * 1024)));
    text->setReadOnly(true);
    layout->addWidget(text, 1);
    int line =
        probe.search.empty() ? probe.line : util::FindTextAnchorLine(probe.path, probe.search);
    if (line > 0) {
      auto block = text->document()->findBlockByNumber(line - 1);
      if (block.isValid()) {
        QTextCursor caret(block);
        caret.setPosition(block.position() + qBound(0, probe.column - 1, block.length() - 1));
        text->setTextCursor(caret);
        text->centerCursor();
      }
    }
    bar->addWidget(Btn(Ui("В редакторе"), "external", [this, name, line, probe] {
      auto cmd = util::BuildEditorCommand(Path(name), line, probe.column);
      if (cmd.empty()) return;
      QStringList args;
      for (size_t i = 1; i < cmd.size(); i++) args << Q(cmd[i]);
      if (!QProcess::startDetached(Q(cmd[0]), args, DisplayPath(Workspace())))
        QMessageBox::warning(this, Ui("Редактор"), Ui("Укажите графический редактор в VISUAL."));
    }));
  } else
    layout->addWidget(Paragraph(Ui("Формат без предварительного просмотра   ") + Q(probe.mime)));
  LimitDialog(&box, this, {940, 710});
  box.exec();
}
}  // namespace desktop
