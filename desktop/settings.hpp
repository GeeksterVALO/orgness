#pragma once
#include "preferences.hpp"

namespace desktop {
inline void Field(QBoxLayout* list, S caption, QWidget* control, S detail = {}) {
  auto* group = Col(nullptr, 0, 0, 7);
  group->addWidget(Label(caption, 14, c.text, true, true));
  group->addWidget(control);
  if (!detail.isEmpty()) group->addWidget(Paragraph(detail, 13, c.muted));
  list->addLayout(group);
}

inline QIcon TerminalIcon(S color) {
  QPixmap icon(72, 72);
  icon.fill(Qt::transparent);
  QPainter p(&icon);
  p.scale(3, 3);
  p.setRenderHint(QPainter::Antialiasing);
  p.setPen(QPen(QColor(color), 1.85, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  p.drawRoundedRect(QRectF(2, 4, 20, 16), 3, 3);
  p.drawLine(6, 9, 9, 12);
  p.drawLine(9, 12, 6, 15);
  p.drawLine(12, 15, 17, 15);
  p.end();
  return QIcon(icon);
}

inline void LimitDialog(QDialog* d, QWidget* owner, QSize desired) {
  QSize maximum = owner->size() - QSize(24, 24);
  if (owner->screen())
    maximum = maximum.boundedTo(owner->screen()->availableGeometry().size() - QSize(24, 58));
  d->resize(desired.boundedTo(maximum));
}

class ProfileDialog : public QDialog {
 public:
  Profile value;
  ProfileDialog(QWidget* owner, const Catalog& catalog, int edit, int copy = -1) : QDialog(owner) {
    setWindowTitle(edit < 0 ? Ui("Добавить профиль") : Ui("Настроить профиль"));
    auto* layout = Col(this, 20, 16, 14);
    auto* page = Frame();
    auto* form = Col(page, 2, 2, 13);
    layout->addWidget(Scroll(page), 1);
    if (edit >= 0)
      value = catalog.items[edit];
    else if (copy >= 0) {
      value = catalog.items[copy];
      value.name += "-copy";
    } else {
      value.provider = 1;
      value.url = endpoints[1];
    }
    auto* type = Combo("protocol", Protocols(), value.provider);
    Field(form, Ui("Протокол"), type);
    auto* name = Named(new QLineEdit(value.name), "name");
    name->setReadOnly(edit >= 0);
    Field(form, Ui("Имя профиля"), name);
    auto* url = Named(new QLineEdit(value.url), "url");
    Field(form, Ui("Базовый адрес API"), url, Ui("Без логина, ключа и параметров запроса."));
    auto* model = Named(new QLineEdit(value.model), "model");
    Field(form, Ui("Модель"), model);
    auto* auth = Combo("auth", {Ui("Без ключа"), Ui("Запрашивать ключ при отправке")}, value.auth);
    Field(form, Ui("Авторизация"), auth, Ui("Ключ не записывается на диск."));
    auto* limit = Named(new QSpinBox, "limit");
    limit->setRange(1024, 10000000);
    limit->setValue(value.limit);
    auto* threshold = Named(new QSpinBox, "threshold");
    threshold->setRange(11, 99);
    threshold->setSuffix(" %");
    threshold->setValue(value.threshold);
    Field(form, Ui("Окно контекста в токенах"), limit);
    Field(form, Ui("Порог сжатия"), threshold);
    auto* error = Paragraph("", 14, c.warning);
    layout->addWidget(error);
    connect(type, &QComboBox::currentIndexChanged, this, [=](int index) {
      url->setText(endpoints[index]);
      auth->setCurrentIndex(index == 2 ? 0 : 1);
    });
    auto* row = RowIn(layout);
    row->addStretch();
    row->addWidget(Btn(Ui("Отмена"), "cancel", [this] { reject(); }));
    row->addWidget(Btn(
        Ui("Готово"), "saveProfile",
        [=, this, &catalog] {
          value = {name->text().trimmed(), model->text().trimmed(),   url->text().trimmed(),
                   type->currentIndex(),   auth->currentIndex() == 1, limit->value(),
                   threshold->value()};
          S problem = catalog.Validate(value, edit);
          if (!problem.isEmpty()) {
            error->setText(problem);
            return;
          }
          accept();
        },
        "primary"));
    LimitDialog(this, owner, {590, 790});
  }
};

class Settings : public QDialog {
 public:
  Preferences prefs;
  Catalog catalog;
  Settings(QWidget* owner, const Preferences& current, const Catalog& existing, int start = 0)
      : QDialog(owner), prefs(current), catalog(existing), page_(start) {
    setWindowTitle(Ui("Настройки"));
    auto* root = Row(this, 0, 0, 0);
    root->setSizeConstraint(QLayout::SetNoConstraint);
    sidebar_ = Frame("rail");
    auto* side = Col(sidebar_, 15, 20, 14);
    auto* head = RowIn(side);
    head->addWidget(Glyph("gear", c.mint, 24));
    head->addWidget(Label(Ui("Настройки"), 20, c.text, true), 1);
    search_ = Named(new QLineEdit, "search");
    search_->setPlaceholderText(Ui("Найти настройку"));
    search_->setClearButtonEnabled(true);
    side->addWidget(search_);
    auto* nav = Frame("rail");
    auto* buttons = Col(nav, 0, 0, 6);
    for (int i = 0; i < titles_.size(); i++) {
      auto* entry = Btn("  " + titles_[i], "section" + Number(i), [this, i] { Visit(i); }, "item");
      entry->setCheckable(true);
      nav_ << entry;
      buttons->addWidget(entry);
      if (i == 1) Rule(buttons);
    }
    empty_ = Paragraph(Ui("Совпадений нет"), 14, c.muted);
    buttons->addWidget(empty_);
    empty_->hide();
    buttons->addStretch();
    side->addWidget(Scroll(nav), 1);
    side->addWidget(Label("Orgness   /   " + QSysInfo::productType(), 13, c.muted));
    root->addWidget(sidebar_);
    content_ = Frame();
    auto* right = Col(content_, 18, 17, 14);
    auto* top = RowIn(right);
    back_ = IconBtn("left", Ui("Разделы"), "menu", [this] {
      menu_ = true;
      Arrange();
    });
    top->addWidget(back_);
    title_ = Label("", 21, c.text, true, true);
    top->addWidget(title_, 1);
    top->addWidget(IconBtn("close", Ui("Закрыть"), "close", [this] { reject(); }));
    Rule(right);
    body_ = Scroll(Frame());
    right->addWidget(body_, 1);
    auto* actions = RowIn(right);
    actions->addStretch();
    actions->addWidget(Btn(Ui("Отмена"), "cancel", [this] { reject(); }, "secondary"));
    actions->addWidget(Btn(Ui("Применить"), "apply", [this] { accept(); }, "primary"));
    root->addWidget(content_, 1);
    connect(search_, &QLineEdit::textChanged, this, [this](S input) {
      int count = 0;
      for (int i = 0; i < nav_.size(); i++) {
        const bool ok =
            (titles_[i] + " " + terms_[i]).contains(input.trimmed(), Qt::CaseInsensitive);
        nav_[i]->setVisible(ok);
        if (ok) count++;
      }
      empty_->setVisible(!count);
    });
    connect(search_, &QLineEdit::returnPressed, this, [this] {
      for (int i = 0; i < nav_.size(); i++)
        if (!nav_[i]->isHidden()) {
          Visit(i);
          break;
        }
    });
    Shortcut(this, "Ctrl+F", [this] {
      menu_ = true;
      Arrange();
      search_->setFocus();
      search_->selectAll();
    });
    LimitDialog(this, owner, {1030, 752});
    Visit(page_);
  }

 protected:
  void resizeEvent(QResizeEvent* ev) override {
    QDialog::resizeEvent(ev);
    Arrange();
  }
  void reject() override {
    if (menu_ && width() < 910) {
      menu_ = false;
      Arrange();
      return;
    }
    if (!search_->text().isEmpty()) {
      search_->clear();
      return;
    }
    QDialog::reject();
  }

 private:
  const QStringList titles_{Ui("Локальные агенты"), Ui("Профили API"), Ui("Внешний вид"),
                            Ui("Сессии"),           Ui("Клавиши"),     Ui("Инструменты")};
  const QStringList terms_{Ui("codex кодекс claude клод agy antigravity acp"),
                           Ui("модель ключ адрес сервер подключение окно порог сжатие токены"),
                           Ui("тема светлая тёмная размер текст шрифт масштаб чтение org панели"),
                           Ui("файл каталог папка"),
                           Ui("горячие сочетания"),
                           Ui("MCP tools план сжатие память права хуки агенты файлы медиа")};
  const QStringList icons_{"branch", "plug", "sun", "outline", "keys", "shield"};
  int page_;
  bool menu_ = false;
  QFrame *sidebar_, *content_;
  QLineEdit* search_;
  QPushButton* back_;
  QLabel *title_, *empty_;
  QScrollArea* body_;
  QList<QPushButton*> nav_;
  void Arrange() {
    bool thin = width() < 910;
    sidebar_->setMinimumWidth(thin ? 0 : 248);
    sidebar_->setMaximumWidth(thin ? QWIDGETSIZE_MAX : 248);
    sidebar_->setVisible(!thin || menu_);
    content_->setVisible(!thin || !menu_);
    back_->setVisible(thin);
  }
  void Visit(int index) {
    menu_ = false;
    page_ = index;
    search_->clear();
    Arrange();
    title_->setText(titles_[index]);
    for (int i = 0; i < nav_.size(); i++) {
      nav_[i]->setChecked(i == index);
      nav_[i]->setIcon(Symbol(icons_[i], i == index ? c.mint : c.soft));
    }
    auto* frame = Frame();
    auto* list = Col(frame, 3, 3, 15);
    if (index == 0) Agents(list);
    if (index == 1) Profiles(list);
    if (index == 2) Appearance(list);
    if (index == 3) {
      auto* folder = new QLineEdit(prefs.folder);
      auto* row = RowIn(list);
      row->addWidget(folder);
      row->addWidget(Btn(
          Ui("Выбрать папку"), "folder",
          [this, folder] {
            auto path = QFileDialog::getExistingDirectory(this, Ui("Папка сессий"), folder->text());
            if (!path.isEmpty()) folder->setText(path);
          },
          "secondary"));
      connect(folder, &QLineEdit::textChanged, folder, [this](S path) { prefs.folder = path; });
      list->addWidget(Paragraph(Ui("Начальная папка при открытии и сохранении файлов. Изменение "
                                   "папки не переносит документы."),
                                14, c.muted));
    }
    if (index == 5) {
      auto flag = [&](S label, S id, bool& value, S detail) {
        auto* box = Named(new QCheckBox(label), id);
        box->setChecked(value);
        connect(box, &QCheckBox::toggled, box, [&value](bool checked) { value = checked; });
        list->addWidget(box);
        list->addWidget(Paragraph(detail, 13, c.muted));
      };
      flag(Ui("Инструменты Orgness для API"), "tools", prefs.tools,
           Ui("Даёт модели доступ на чтение рабочей папки. Для изменений и команд используются "
              "правила config.org и запросы разрешения. Alt+U включает режим плана."));
      flag(Ui("Инструкции и память"), "notes", prefs.notes,
           Ui("Добавлять AGENTS.org и фрагмент memory.org в контекст. Состав виден до отправки."));
      flag(Ui("Доверять интеграциям config.org"), "trusted", prefs.trusted,
           Ui("Разрешает запуск MCP и хуков, а также получение ключей через команды общих "
              "профилей. Подключайте только проверенную конфигурацию."));
      flag(Ui("Создавать заголовки ответов"), "autoTitle", prefs.auto_title,
           Ui("Для заголовка каждого ответа будет отправлен отдельный запрос к API."));
      flag(Ui("Автоматически создавать SUMMARY"), "autoSummary", prefs.auto_summary,
           Ui("Дополнительный запрос после достижения порога заполнения окна API."));
      flag(Ui("Показывать вложения"), "media", prefs.media,
           Ui("Показывает локальные изображения из папки сессии. Отправка изображений "
              "подтверждается отдельно."));
      list->addWidget(Paragraph(Ui("Общий файл   ") + Catalog::SharedFile(), 13, c.muted));
    }
    if (index == 4)
      for (S hint :
           {Ui("Ctrl+O    Открыть"), Ui("Ctrl+S    Сохранить"), Ui("Ctrl+Shift+N    Новая сессия"),
            Ui("Ctrl+P    Сессии"), Ui("Ctrl+N    Продолжить"), Ui("Ctrl+B    Новая ветка"),
            Ui("Ctrl+Tab    Сменить вкладку"), Ui("Ctrl+1 / Ctrl+2    Чтение / Org"),
            Ui("Ctrl+F    Поиск"), Ui("Alt+G    Профиль API"),
            Ui("Alt+Enter    Просмотреть и отправить"), Ui("Ctrl+,    Настройки")})
        list->addWidget(Label(hint));
    list->addStretch();
    Replace(body_, frame);
  }
  void Agents(QBoxLayout* list) {
    auto* row = RowIn(list);
    row->addWidget(Label(Ui("На этом компьютере"), 16, c.text, true, true), 1);
    row->addWidget(Btn(Ui("Обновить"), "refresh", [this] { Visit(0); }, "secondary"));
    for (int i = 0; i < 3; i++) {
      auto path = catalog.Executable(i);
      bool exists = QFileInfo(path).isFile() && QFileInfo(path).isExecutable();
      auto* card = Frame("card");
      auto* l = Col(card, 14, 13, 9);
      auto* head = RowIn(l);
      auto* symbol = new QLabel;
      symbol->setPixmap(TerminalIcon(c.Accent(i)).pixmap(24, 24));
      head->addWidget(symbol);
      head->addWidget(Label(agents[i], 16, c.text, true), 1);
      head->addWidget(
          Label(exists ? Ui("● Найден") : Ui("Не найден"), 13, exists ? c.mint : c.muted));
      auto* pick = Btn(
          catalog.agent == i ? Ui("Выбран") : Ui("Выбрать"), "agent" + Number(i),
          [this, i] {
            catalog.agent = catalog.agent == i ? -1 : i;
            Visit(0);
          },
          "mode");
      pick->setCheckable(true);
      pick->setChecked(catalog.agent == i);
      pick->setEnabled(exists || catalog.agent == i);
      head->addWidget(pick);
      auto* pathRow = RowIn(l);
      auto* location = Paragraph(path.isEmpty() ? Ui("Укажите исполняемый файл ") + commands[i]
                                                : QDir::toNativeSeparators(path),
                                 13, c.muted);
      location->setTextInteractionFlags(Qt::TextSelectableByMouse);
      pathRow->addWidget(location, 1);
      pathRow->addWidget(Btn(Ui("Путь…"), "binary", [this, i] {
        auto chosen = QFileDialog::getOpenFileName(this, Ui("Исполняемый файл ") + agents[i]);
        if (!chosen.isEmpty()) {
          catalog.paths[i] = chosen;
          Visit(0);
        }
      }));
      if (!catalog.paths[i].isEmpty())
        pathRow->addWidget(Btn(Ui("Сброс"), "resetBinary", [this, i] {
          catalog.paths[i].clear();
          Visit(0);
        }));
      list->addWidget(card);
    }
    list->addWidget(Paragraph(Ui("Программа запускается только при отправке. Выполните вход в "
                                 "самом агенте. Каждый запрос получает контекст выбранной ветки. "
                                 "Статус установки не подтверждает авторизацию."),
                              14, c.muted));
    list->addWidget(Btn(
        catalog.agent < 0 ? Ui("Используются профили API") : Ui("Переключиться на API"), "useApi",
        [this] {
          catalog.agent = -1;
          Visit(1);
        },
        "secondary"));
  }
  void EditProfile(int pos, int copy = -1) {
    ProfileDialog dialog(this, catalog, pos, copy);
    if (dialog.exec() != QDialog::Accepted) return;
    if (pos < 0)
      catalog.items.append(dialog.value);
    else
      catalog.items[pos] = dialog.value;
    if (catalog.fallback.isEmpty()) catalog.fallback = dialog.value.name;
    Visit(1);
  }
  void Profiles(QBoxLayout* list) {
    auto* row = RowIn(list);
    row->addWidget(Label(Ui("Профили"), 16, c.text, true), 1);
    row->addWidget(Btn(Ui("+  Добавить"), "add", [this] { EditProfile(-1); }, "primary"));
    auto names = catalog.Names();
    const auto global = Catalog::Shared();
    for (const auto& item : global.profiles) names << Q(item.name);
    if (!names.isEmpty()) {
      auto* select = Combo("fallback", QStringList{Ui("Из config.org")} + names,
                           int(names.indexOf(catalog.fallback)) + 1);
      connect(select, &QComboBox::currentIndexChanged, select, [this, select](int i) {
        catalog.fallback = i ? select->currentText() : S();
        catalog.agent = -1;
      });
      Field(list, Ui("По умолчанию"), select,
            Ui("Назначение для конкретной сессии или узла доступно по Alt+G."));
    }
    for (int i = 0; i < catalog.items.size(); i++) {
      const auto& p = catalog.items[i];
      auto* box = Frame("card");
      auto* col = Col(box, 13, 11, 7);
      auto* head = RowIn(col);
      head->addWidget(Label(p.name, 15, c.text, true, true), 1);
      head->addWidget(Btn(Ui("Настроить"), "edit", [this, i] { EditProfile(i); }, "secondary"));
      auto* menu = new QMenu(box);
      menu->addAction(Ui("Дублировать"), this, [this, i] { EditProfile(-1, i); });
      menu->addAction(Ui("Удалить"), this, [this, i] {
        if (QMessageBox::question(this, Ui("Удалить профиль"),
                                  Ui("Документы, использующие профиль, останутся без него."),
                                  QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No) != QMessageBox::Yes)
          return;
        if (catalog.fallback == catalog.items[i].name) catalog.fallback.clear();
        catalog.items.removeAt(i);
        Visit(1);
      });
      auto* more = IconBtn("more", Ui("Действия"), "more", {});
      more->setMenu(menu);
      head->addWidget(more);
      col->addWidget(Paragraph(p.model + "   ·   " + p.url, 13, c.muted));
      list->addWidget(box);
    }
    for (auto& profile : global.profiles)
      list->addWidget(Paragraph(Q(profile.name) + "   ·   config.org", 14, c.muted));
    list->addWidget(Paragraph(Ui("Профили GUI сохраняются отдельно. Общие профили читаются из ") +
                                  Catalog::SharedFile() +
                                  Ui(". Команды получения ключей из файлов не исполняются."),
                              13, c.muted));
  }
  void Appearance(QBoxLayout* list) {
    auto* theme = Combo("palette", {Ui("Графит"), Ui("Бумага")}, prefs.light);
    connect(theme, &QComboBox::currentIndexChanged, theme, [this](int i) { prefs.light = i; });
    Field(list, Ui("Тема"), theme);
    auto* mode = Combo("mode", {Ui("Чтение"), "Org"}, prefs.org_mode);
    connect(mode, &QComboBox::currentIndexChanged, mode, [this](int i) { prefs.org_mode = i; });
    Field(list, Ui("Режим документа"), mode);
    auto* font = Named(new QSpinBox, "font");
    font->setRange(14, 23);
    font->setSuffix(" px");
    font->setValue(prefs.text);
    Field(list, Ui("Размер текста"), font);
    auto* sample = Paragraph(Ui("Так будет выглядеть текст диалога."), prefs.text, c.text);
    connect(font, &QSpinBox::valueChanged, font, [this, sample](int n) {
      prefs.text = n;
      sample->setStyleSheet("font-size:" + Number(n) + "px;color:" + c.text);
    });
    list->addWidget(sample);
    Rule(list);
    list->addWidget(
        Paragraph(Ui("Масштаб окна задаёт система. Ширина панелей сохраняется при перезапуске."),
                  14, c.muted));
    list->addWidget(Btn(
        Ui("Восстановить панели"), "reset",
        [this] {
          prefs.tree = 304;
          prefs.context = 336;
          prefs.left = true;
          prefs.right = true;
        },
        "secondary"));
  }
};
}  // namespace desktop
