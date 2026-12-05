#include "TrayApp.h"

#include <QActionGroup>
#include <QApplication>
#include <QDesktopServices>
#include <QImage>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QUrl>

#include "WindowPicker.h"

using sixtyfps::MotionQuality;

namespace {

// macOS: monochrome "60" badge as a template image, so the menu bar tints it for light/dark mode.
// Filled = interpolating, outlined = idle/passthrough.
// Windows: the colour app icon (the taskbar isn't tinted), greyed out when idle.
QIcon makeIcon(bool active)
{
#ifndef Q_OS_MACOS
    QImage img = QImage(QStringLiteral(":/icon.png"))
                     .scaled(64, 64, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                     .convertToFormat(QImage::Format_ARGB32);
    if (!active)
        for (int y = 0; y < img.height(); y++) {
            QRgb* row = reinterpret_cast<QRgb*>(img.scanLine(y));
            for (int x = 0; x < img.width(); x++) {
                const int g = qGray(row[x]);
                row[x] = qRgba(g, g, g, qAlpha(row[x]) * 3 / 4);
            }
        }
    return QIcon(QPixmap::fromImage(img));
#else
    QIcon icon;
    for (int scale : {1, 2}) {
        QPixmap pm(22 * scale, 22 * scale);
        pm.setDevicePixelRatio(scale);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        p.setRenderHint(QPainter::Antialiasing);
        QRectF box(1.5, 4.5, 19, 13);
        QFont f = p.font();
        f.setPixelSize(10);
        f.setBold(true);
        p.setFont(f);
        if (active) {
            QPainterPath path;
            path.addRoundedRect(box, 3, 3);
            QPainterPath text;
            text.addText(0, 0, f, QStringLiteral("60"));
            const QRectF tb = text.boundingRect();
            text.translate(box.center() - tb.center());
            p.fillPath(path.subtracted(text), Qt::black); // knocked-out digits
        } else {
            p.setPen(QPen(Qt::black, 1.2));
            p.drawRoundedRect(box, 3, 3);
            p.drawText(box, Qt::AlignCenter, QStringLiteral("60"));
        }
        p.end();
        icon.addPixmap(pm);
    }
    icon.setIsMask(true);
    return icon;
#endif
}

} // namespace

TrayApp::TrayApp()
    : engine_(sixtyfps::Engine::Create()), hotkey_(sixtyfps::GlobalHotkey::Create())
{
    tray_ = new QSystemTrayIcon(this);
    menu_ = new QMenu;

    status_ = menu_->addAction(tr("Not running"));
    status_->setEnabled(false);
    detail_ = menu_->addAction(QString());
    detail_->setEnabled(false);
    detail_->setVisible(false);
    menu_->addSeparator();

    menu_->addAction(tr("Choose Window…"), this, &TrayApp::chooseWindow);
    interp_ = menu_->addAction(tr("Interpolation (%1)").arg(QString::fromStdString(hotkey_->description())));
    interp_->setCheckable(true);
    interp_->setChecked(settings_.value("interpolate", true).toBool());
    connect(interp_, &QAction::triggered, this, [this](bool on) {
        engine_->setInterpolation(on);
        settings_.setValue("interpolate", on);
        updateStatus();
        updateIcon();
    });

    QMenu* qualityMenu = menu_->addMenu(tr("Motion Quality"));
    quality_ = new QActionGroup(this);
    const struct { const char* label; MotionQuality q; } presets[] = {
        {QT_TR_NOOP("Auto (by window size)"), MotionQuality::Auto},
        {QT_TR_NOOP("Balanced — sharper motion"), MotionQuality::Balanced},
        {QT_TR_NOOP("Performance — lighter on the GPU"), MotionQuality::Performance},
    };
    const int savedQuality = settings_.value("quality", int(MotionQuality::Auto)).toInt();
    for (const auto& p : presets) {
        QAction* a = qualityMenu->addAction(tr(p.label));
        a->setCheckable(true);
        a->setData(int(p.q));
        a->setChecked(int(p.q) == savedQuality);
        quality_->addAction(a);
        const MotionQuality q = p.q;
        connect(a, &QAction::triggered, this, [this, q] { setQuality(q); });
    }

    stop_ = menu_->addAction(tr("Stop"), this, &TrayApp::stop);
    stop_->setEnabled(false);
    menu_->addSeparator();
    menu_->addAction(tr("Quit 60FPS"), qApp, &QApplication::quit);

    tray_->setContextMenu(menu_);
    tray_->setToolTip(tr("60FPS"));
    updateIcon();
    tray_->show();

    engine_->setOnTargetClosed([this] {
        tray_->showMessage(tr("60FPS"), tr("The video window was closed."));
        updateStatus();
        updateIcon();
    });

    if (!hotkey_->registerToggle([this] { toggleInterpolation(); }))
        qWarning("Could not register the global hotkey");

    statsTimer_ = new QTimer(this);
    connect(statsTimer_, &QTimer::timeout, this, [this] {
        lastStats_ = engine_->takeStats(); // per-second counters
        updateStatus();
    });
    statsTimer_->start(1000);
    updateStatus();
}

TrayApp::~TrayApp()
{
    engine_->stop();
    delete menu_;
}

bool TrayApp::ensurePermission()
{
    if (sixtyfps::HasCapturePermission())
        return true;
#ifdef Q_OS_WIN
    QMessageBox::critical(nullptr, tr("60FPS"),
                          tr("60FPS needs Windows 10 version 1903 or later to capture the video player's window."));
    return false;
#else
    sixtyfps::RequestCapturePermission();
    QMessageBox box;
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle(tr("60FPS needs Screen Recording access"));
    box.setText(tr("60FPS needs permission to see the video player's window so it can generate the in-between frames."));
    box.setInformativeText(tr("Turn on 60FPS in System Settings › Privacy & Security › Screen Recording, then reopen 60FPS. "
                              "Nothing is recorded or sent anywhere; frames stay on this Mac."));
    QPushButton* open = box.addButton(tr("Open System Settings"), QMessageBox::AcceptRole);
    box.addButton(tr("Quit"), QMessageBox::RejectRole);
    box.exec();
    if (box.clickedButton() == open)
        QDesktopServices::openUrl(QUrl("x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"));
    return false;
#endif
}

bool TrayApp::attachToApp(const QString& app)
{
    uint64_t best = 0;
    int bestArea = 0;
    for (const auto& w : sixtyfps::ListWindows())
        if (QString::fromStdString(w.app).contains(app, Qt::CaseInsensitive) && w.width * w.height > bestArea) {
            bestArea = w.width * w.height;
            best = w.id;
        }
    if (!best) {
        qWarning("No window found for app \"%s\"", qPrintable(app));
        return false;
    }
    startOn(best);
    return engine_->running();
}

sixtyfps::EngineOptions TrayApp::options() const
{
    sixtyfps::EngineOptions o;
    o.interpolate = interp_->isChecked();
    o.quality = MotionQuality(quality_->checkedAction() ? quality_->checkedAction()->data().toInt() : 0);
    return o;
}

void TrayApp::chooseWindow()
{
    WindowPicker picker(settings_.value("lastApp").toString());
    picker.raise();
    picker.activateWindow();
    if (picker.exec() != QDialog::Accepted || !picker.selectedWindow())
        return;
    settings_.setValue("lastApp", picker.selectedApp());
    startOn(picker.selectedWindow());
}

void TrayApp::startOn(uint64_t windowId)
{
    std::string err;
    if (!engine_->start(windowId, options(), &err))
        QMessageBox::warning(nullptr, tr("60FPS"), tr("Could not start: %1").arg(QString::fromStdString(err)));
    engine_->takeStats(); // reset counters
    lastStats_ = {};
    updateStatus();
    updateIcon();
}

void TrayApp::stop()
{
    engine_->stop();
    updateStatus();
    updateIcon();
}

void TrayApp::toggleInterpolation()
{
    interp_->trigger(); // keeps menu check, engine and settings in sync
}

void TrayApp::setQuality(MotionQuality q)
{
    settings_.setValue("quality", int(q));
    if (engine_->running()) // the motion model is chosen at start, so restart on the same window
        startOn(engine_->target().id);
}

void TrayApp::updateStatus()
{
    stop_->setEnabled(engine_->running());
    if (!engine_->running()) {
        status_->setText(tr("Not running — choose a video window"));
        detail_->setVisible(false);
        return;
    }
    const auto t = engine_->target();
    const auto& s = lastStats_;
    QString state;
    if (!s.overlayVisible)
        state = tr("paused (window covered or hidden)");
    else if (s.interpolating)
        state = tr("%1 → %2 fps").arg(qRound(s.detectedFps)).arg(s.distinctFrames);
    else
        state = tr("passthrough");
    status_->setText(tr("%1: %2").arg(QString::fromStdString(t.app), state));
    detail_->setText(s.interpolating && s.overlayVisible
                         ? tr("Motion %1 ms per frame · %2").arg(s.motionMs, 0, 'f', 1).arg(QString::fromStdString(engine_->description()))
                         : QString::fromStdString(engine_->description()));
    detail_->setVisible(true);
    if (logStats_)
        printf("%s | %s\n", qPrintable(status_->text()), qPrintable(detail_->text())), fflush(stdout);
}

void TrayApp::updateIcon()
{
    tray_->setIcon(makeIcon(engine_->running() && interp_->isChecked()));
}
