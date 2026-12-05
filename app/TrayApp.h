#pragma once

#include <QObject>
#include <QSettings>
#include <memory>

#include "Engine.h"

class QAction;
class QActionGroup;
class QMenu;
class QSystemTrayIcon;
class QTimer;

// Menu-bar (macOS) / system-tray (Windows) controller around the engine.
class TrayApp : public QObject {
    Q_OBJECT
public:
    TrayApp();
    ~TrayApp() override;
    bool ensurePermission();
    bool attachToApp(const QString& app); // largest on-screen window whose app name contains `app`
    void setLogStats(bool on) { logStats_ = on; }

private:
    void chooseWindow();
    void startOn(uint64_t windowId);
    void stop();
    void toggleInterpolation();
    void setQuality(sixtyfps::MotionQuality q);
    void updateStatus();
    void updateIcon();
    sixtyfps::EngineOptions options() const;

    std::unique_ptr<sixtyfps::Engine> engine_;
    std::unique_ptr<sixtyfps::GlobalHotkey> hotkey_;
    QSettings settings_;
    sixtyfps::EngineStats lastStats_;
    bool logStats_ = false;

    QSystemTrayIcon* tray_;
    QMenu* menu_;
    QAction* status_;
    QAction* detail_;
    QAction* interp_;
    QAction* stop_;
    QActionGroup* quality_;
    QTimer* statsTimer_;
};
