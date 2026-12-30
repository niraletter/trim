#pragma once

#include "filepicker.h"

// Native file picker backed by QFileDialog (used on Windows where
// xdg-desktop-portal is unavailable).
class NativeFilePicker : public FilePicker {
    Q_OBJECT

public:
    explicit NativeFilePicker(QObject *parent = nullptr);
    ~NativeFilePicker() override = default;

    void openVideo() override;
    void exportVideo(const QUrl &suggestedUrl, const QList<int> &scaleHeights) override;
};
