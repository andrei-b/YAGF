#include "atomicfile.h"

#include <QFile>
#include <QScopeGuard>
#include <QUuid>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace yagf::core {

bool writeAtomicFile(const QString &path, const QByteArray &contents, QString *error,
                     const WriteProgress &progress)
{
    const auto fail = [error](const QString &message) {
        if (error) *error = message;
        return false;
    };
    const auto systemError = [] { return QString::fromLocal8Bit(std::strerror(errno)); };
    const QByteArray targetName = QFile::encodeName(path);
    struct stat existing {};
    const bool replacing = ::stat(targetName.constData(), &existing) == 0;
    const QString temporaryPath = path + QLatin1Char('.') +
        QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".tmp");
    QFile file(temporaryPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
        return fail(QStringLiteral("Could not save the file: %1").arg(path));
    auto cleanup = qScopeGuard([&] {
        file.close();
        QFile::remove(temporaryPath);
    });

    if (replacing && ::fchmod(file.handle(), existing.st_mode & 07777) != 0) return fail(systemError());
    // Write in slices so a large project can report how far it got.
    constexpr qint64 slice = 4 * 1024 * 1024;
    for (qint64 offset = 0; offset < contents.size(); offset += slice) {
        const qint64 length = std::min<qint64>(slice, contents.size() - offset);
        if (file.write(contents.constData() + offset, length) != length)
            return fail(QStringLiteral("Could not save the file: %1").arg(path));
        if (progress) progress(offset + length, contents.size());
    }
    if (!file.flush()) return fail(QStringLiteral("Could not save the file: %1").arg(path));
    if (::fsync(file.handle()) != 0) return fail(systemError());
    file.close();
    const QByteArray temporaryName = QFile::encodeName(temporaryPath);
    if (::rename(temporaryName.constData(), targetName.constData()) != 0) return fail(systemError());
    cleanup.dismiss();
    return true;
}

bool syncDirectory(const QDir &directory)
{
    const QByteArray name = QFile::encodeName(directory.absolutePath());
    const int fd = ::open(name.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    return synced;
}

} // namespace yagf::core
