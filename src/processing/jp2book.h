#pragma once

#include <QImage>
#include <QStringList>
#include <expected>

namespace yagf::processing {

bool isJp2Archive(const QString &path);
bool isJp2Image(const QString &path);
void sortImagePages(QStringList &paths);
QStringList jp2FolderPages(const QString &directory);

// Page numbers are one-based, in the same order as an unpacked book.
std::expected<int, QString> jp2ArchivePageCount(const QString &path);
std::expected<QByteArray, QString> jp2ArchivePage(const QString &path, int page);
std::expected<QImage, QString> readImagePage(const QString &path, int page, QSize thumbnail = {});

} // namespace yagf::processing
