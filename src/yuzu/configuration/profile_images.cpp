// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "yuzu/configuration/profile_images.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPixmap>

#include <fmt/format.h>

#include "common/fs/path_util.h"

namespace ProfileImages {

QString Path(const Common::UUID& uuid) {
    const auto path =
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
        fmt::format("system/save/8000000000000010/su/avators/{}.jpg", uuid.FormattedString());
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

bool Save(const Common::UUID& uuid, const QPixmap& pixmap, QString* error) {
    const QString image_path = Path(uuid);
    if (QFile::exists(image_path) && !QFile::remove(image_path)) {
        if (error != nullptr) {
            *error = QStringLiteral("Error occurred attempting to overwrite previous image at: %1.")
                         .arg(image_path);
        }
        return false;
    }

    const QString raw_path = QString::fromStdString(Common::FS::PathToUTF8String(
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) / "system/save/8000000000000010"));
    const QFileInfo raw_info{raw_path};
    if (raw_info.exists() && !raw_info.isDir() && !QFile::remove(raw_path)) {
        if (error != nullptr) {
            *error = QStringLiteral("Unable to delete existing file: %1.").arg(raw_path);
        }
        return false;
    }

    const QString absolute_dst_path = QFileInfo{image_path}.absolutePath();
    if (!QDir{raw_path}.mkpath(absolute_dst_path)) {
        if (error != nullptr) {
            *error = QStringLiteral("Unable to create directory %1 for storing user images.")
                         .arg(absolute_dst_path);
        }
        return false;
    }


    QPixmap stored = pixmap;
    if (stored.width() > 256 || stored.height() > 256) {
        stored = stored.scaled(256, 256, Qt::KeepAspectRatioByExpanding,
                               Qt::SmoothTransformation);
    }

    if (!stored.save(image_path, "JPEG", 100)) {
        if (error != nullptr) {
            *error = QStringLiteral("Unable to save image to file");
        }
        return false;
    }
    return true;
}

}
