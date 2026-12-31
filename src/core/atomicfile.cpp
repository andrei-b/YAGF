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
    return writeAtomicStream(path, error, [&](const WriteChunk &write) {
        constexpr qsizetype slice = 4 * 1024 * 1024;
        const QByteArrayView data(contents);
        for (qsizetype offset = 0; offset < data.size(); offset += slice) {
            const auto length = std::min(slice, data.size() - offset);
            if (!write(data.sliced(offset, length))) return false;
            if (progress) progress(offset + length, data.size());
        }
        return true;
    });
}

bool writeAtomicStream(const QString &path, QString *error,
                       const std::function<bool(const WriteChunk &)> &produce)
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
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return fail(file.errorString());
    auto cleanup = qScopeGuard([&] {
        file.close();
        QFile::remove(temporaryPath);
    });

    if (replacing && ::fchmod(file.handle(), existing.st_mode & 07777) != 0) return fail(systemError());
    bool complete = true;
    const WriteChunk write = [&](QByteArrayView bytes) {
        if (complete && file.write(bytes.data(), bytes.size()) != bytes.size()) {
            complete = false;
            return fail(file.errorString());
        }
        return complete;
    };
    if (!produce(write) || !complete) return false;
    if (!file.flush()) return fail(file.errorString());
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
