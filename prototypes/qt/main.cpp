#include <QApplication>
#include <QCommandLineParser>
#include <QTimer>

#include "workspace.hpp"

int main(int argc, char** argv) {
  using namespace orgness::preview;
  QApplication app(argc, argv);
  QCommandLineParser parser;
  parser.setApplicationDescription("Orgness desktop design previews (local example only)");
  parser.addHelpOption();
  parser.addOption({"view", "Choose outline, thread or map.", "name", "outline"});
  parser.addOption({"capture", "Save a PNG rendering and exit.", "file"});
  parser.addOption({"compact", "Use a 920 by 660 window."});
  parser.process(app);
  const QStringList modes{"outline", "thread", "map"};
  const auto index = modes.indexOf(parser.value("view"));
  if (index < 0 || !parser.positionalArguments().isEmpty()) parser.showHelp(2);

  Workspace window(static_cast<Mode>(index));
  if (parser.isSet("compact")) window.resize(920, 660);
  window.show();
  if (parser.isSet("capture")) {
    QTimer::singleShot(200, &window, [&] {
      app.exit(window.grab().save(parser.value("capture"), "PNG") ? 0 : 1);
    });
  }
  return app.exec();
}
