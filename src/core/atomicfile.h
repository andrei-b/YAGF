#pragma once

#include <QByteArray>
#include <QDir>
#include <QString>

namespace yagf::core {

bool writeAtomicFile(const QString &path, const QByteArray &contents, QString *error);
bool syncDirectory(const QDir &directory);

} // namespace yagf::core
