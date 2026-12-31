#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QDir>
#include <QString>

#include <functional>

namespace yagf::core {

// The producer can stop on validation or I/O failure. Only a complete, flushed
// stream replaces the destination.
using WriteChunk = std::function<bool(QByteArrayView)>;
bool writeAtomicStream(const QString &path, QString *error,
                       const std::function<bool(const WriteChunk &)> &produce);
using WriteProgress = std::function<void(qint64 written, qint64 total)>;
bool writeAtomicFile(const QString &path, const QByteArray &contents, QString *error,
                     const WriteProgress &progress = {});
bool syncDirectory(const QDir &directory);

} // namespace yagf::core
