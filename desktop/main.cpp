#include "window.hpp"

int main(int argc, char** argv) {
  QApplication app(argc, argv);
#ifdef Q_OS_WIN
  if (qEnvironmentVariableIsEmpty("HOME")) qputenv("HOME", QDir::homePath().toUtf8());
  if (qEnvironmentVariableIsEmpty("XDG_CONFIG_HOME"))
    qputenv("XDG_CONFIG_HOME",
            QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation).toUtf8());
#endif
  app.setStyle("Fusion");
  app.setApplicationName("Orgness");
  QCommandLineParser parser;
  parser.addHelpOption();
  parser.addPositionalArgument("file", "Открыть файл Org", "[file]");
  QCommandLineOption smoke("smoke", "Проверить запуск окна с временными настройками и выйти.");
  parser.addOption(smoke);
  parser.process(app);
  if (parser.isSet(smoke)) {
    QStandardPaths::setTestModeEnabled(true);
    QTemporaryDir tmp;
    if (!tmp.isValid()) return 2;
    QSettings test(tmp.filePath("smoke.ini"), QSettings::IniFormat);
    desktop::Window window(test);
    window.show();
    QTimer::singleShot(100, &window, &QWidget::close);
    return app.exec();
  }
  QSettings store(QSettings::IniFormat, QSettings::UserScope, "Orgness", "Desktop");
  desktop::Window window(store);
  window.show();
  if (!parser.positionalArguments().isEmpty()) window.Open(parser.positionalArguments().first());
  return app.exec();
}
