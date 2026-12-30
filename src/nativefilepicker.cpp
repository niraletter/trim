#include "nativefilepicker.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QStandardPaths>

namespace {
QString openDirectory() {
    const QString videos = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    return QDir(videos).exists() ? videos : QDir::homePath();
}
}

NativeFilePicker::NativeFilePicker(QObject *parent) : FilePicker(parent) {}

void NativeFilePicker::openVideo() {
    const QString filter = tr("Video files")
        + QStringLiteral(" (*.mp4 *.mkv *.mov *.webm *.avi *.mpeg *.mpg *.m4v *.ts *.mts *.flv *.wmv *.ogv);;")
        + tr("All files") + QStringLiteral(" (*)");
    const QUrl url = QFileDialog::getOpenFileUrl(
        nullptr, tr("Open Video File"), QUrl::fromLocalFile(openDirectory()), filter);
    if (url.isValid())
        emit openSelected(url);
}

void NativeFilePicker::exportVideo(const QUrl &suggestedUrl, const QList<int> &scaleHeights) {
    int chosenHeight = 0;
    if (!scaleHeights.isEmpty()) {
        QStringList items;
        items << tr("Original");
        for (int h : scaleHeights)
            items << QStringLiteral("%1p").arg(h);
        bool ok = false;
        const QString picked = QInputDialog::getItem(
            nullptr, tr("Export"), tr("Quality"), items, 0, false, &ok);
        if (!ok)
            return;
        const int idx = items.indexOf(picked);
        if (idx > 0 && idx - 1 < scaleHeights.size())
            chosenHeight = scaleHeights.at(idx - 1);
    }

    const QString filter = tr("MP4 video") + QStringLiteral(" (*.mp4)");
    const QUrl url = QFileDialog::getSaveFileUrl(
        nullptr, tr("Save Video File"), suggestedUrl, filter);
    if (url.isValid())
        emit exportSelected(url, chosenHeight);
}
