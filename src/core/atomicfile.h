#pragma once

#include <QByteArray>
#include <QDir>
#include <QString>

#include <functional>

namespace yagf::core {

// Reports bytes written so far out of the total; called on the writing thread.
using WriteProgress = std::function<void(qint64 written, qint64 total)>;

bool writeAtomicFile(const QString &path, const QByteArray &contents, QString *error,
                     const WriteProgress &progress = {});
bool syncDirectory(const QDir &directory);

} // namespace yagf::core
