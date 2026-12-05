#pragma once

#include <QDialog>

#include "Engine.h"

class QListWidget;
class QPushButton;

// Lists on-screen windows so the user can pick the video player to smooth.
class WindowPicker : public QDialog {
    Q_OBJECT
public:
    explicit WindowPicker(const QString& preferredApp, QWidget* parent = nullptr);
    uint64_t selectedWindow() const { return selected_; }
    QString selectedApp() const { return selectedApp_; }

private:
    void refresh();
    void accept() override;

    QListWidget* list_;
    QPushButton* start_;
    QString preferredApp_;
    uint64_t selected_ = 0;
    QString selectedApp_;
};
