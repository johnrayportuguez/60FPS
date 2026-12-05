#include <QApplication>
#include <QSystemTrayIcon>
#include <QMessageBox>

#include "TrayApp.h"

int main(int argc, char* argv[])
{
    QApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QApplication app(argc, argv);
    QApplication::setApplicationName("60FPS");
    QApplication::setOrganizationName("60FPS");
    QApplication::setOrganizationDomain("sixtyfps.app");
    QApplication::setQuitOnLastWindowClosed(false); // lives in the menu bar / tray

    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        QMessageBox::critical(nullptr, "60FPS", "No system tray is available.");
        return 1;
    }
    // Optional automation:  60FPS --attach "QuickTime"  starts on that app's largest window;
    // --log-stats prints the status line every second (for testing).
    QString attachApp;
    bool logStats = false;
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); i++) {
        if (args[i] == "--attach" && i + 1 < args.size())
            attachApp = args[++i];
        else if (args[i] == "--log-stats")
            logStats = true;
    }

    TrayApp tray;
    if (!tray.ensurePermission())
        return 0;
    tray.setLogStats(logStats);
    if (!attachApp.isEmpty())
        tray.attachToApp(attachApp);
    return app.exec();
}
