#include "WindowPicker.h"

#include <QDialogButtonBox>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>

WindowPicker::WindowPicker(const QString& preferredApp, QWidget* parent)
    : QDialog(parent), preferredApp_(preferredApp)
{
    setWindowTitle(tr("Choose a Video Window"));
    setMinimumSize(520, 380);

    auto* layout = new QVBoxLayout(this);
    auto* hint = new QLabel(tr("Pick the window that is playing video. 60FPS will show a smoothed copy on top of it; "
                               "clicks still go to the player."));
    hint->setWordWrap(true);
    layout->addWidget(hint);

    list_ = new QListWidget;
    list_->setAlternatingRowColors(true);
    layout->addWidget(list_, 1);

    auto* buttons = new QDialogButtonBox;
    auto* refreshBtn = buttons->addButton(tr("Refresh"), QDialogButtonBox::ResetRole);
    buttons->addButton(QDialogButtonBox::Cancel);
    start_ = buttons->addButton(tr("Start"), QDialogButtonBox::AcceptRole);
    start_->setDefault(true);
    layout->addWidget(buttons);

    connect(refreshBtn, &QPushButton::clicked, this, &WindowPicker::refresh);
    connect(buttons, &QDialogButtonBox::accepted, this, &WindowPicker::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &WindowPicker::reject);
    connect(list_, &QListWidget::itemDoubleClicked, this, &WindowPicker::accept);
    connect(list_, &QListWidget::currentRowChanged, this, [this](int row) { start_->setEnabled(row >= 0); });

    refresh();
}

void WindowPicker::refresh()
{
    list_->clear();
    int preferredRow = -1, bestArea = 0;
    for (const auto& w : sixtyfps::ListWindows()) {
        const QString app = QString::fromStdString(w.app);
        const QString title = QString::fromStdString(w.title);
        auto* item = new QListWidgetItem(QStringLiteral("%1 — %2   (%3×%4)")
                                             .arg(app, title.isEmpty() ? tr("untitled") : title)
                                             .arg(w.width)
                                             .arg(w.height));
        item->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(w.id));
        item->setData(Qt::UserRole + 1, app);
        list_->addItem(item);
        // Preselect the largest window of the app used last time.
        if (!preferredApp_.isEmpty() && app == preferredApp_ && w.width * w.height > bestArea) {
            bestArea = w.width * w.height;
            preferredRow = list_->count() - 1;
        }
    }
    list_->setCurrentRow(preferredRow >= 0 ? preferredRow : (list_->count() ? 0 : -1));
    start_->setEnabled(list_->currentRow() >= 0);
}

void WindowPicker::accept()
{
    auto* item = list_->currentItem();
    if (!item)
        return;
    selected_ = item->data(Qt::UserRole).toULongLong();
    selectedApp_ = item->data(Qt::UserRole + 1).toString();
    QDialog::accept();
}
