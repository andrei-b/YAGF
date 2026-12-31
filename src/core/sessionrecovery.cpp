#include "sessionrecovery.h"
#include "atomicfile.h"
#include "coordinateframes.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <new>

namespace yagf::core {
namespace {
const QString snapshotSuffix = QStringLiteral(".yagf.json");

QString companionPath(const QString &snapshot, const QString &suffix)
{
    return snapshot.left(snapshot.size() - snapshotSuffix.size()) + suffix;
}

QString lockPathFor(const QString &snapshot)
{
    return companionPath(snapshot, QStringLiteral(".lock"));
}

QString originPathFor(const QString &snapshot)
{
    return companionPath(snapshot, QStringLiteral(".origin"));
}

QDir pagesFor(const QString &snapshot)
{
    return QDir(snapshot + QStringLiteral(".pages"));
}

QString readOrigin(const QString &snapshot)
{
    QFile origin(originPathFor(snapshot));
    if (!origin.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(origin.readAll()).trimmed();
}

bool fail(QString *error, const QString &message)
{
    if (error) *error = message;
    return false;
}

void removeCheckpointFiles(const QString &snapshot)
{
    QFile::remove(snapshot);
    QFile::remove(originPathFor(snapshot));
    const QDir pages = pagesFor(snapshot);
    if (!QFileInfo(pages.absolutePath()).isSymLink())
        QDir(pages).removeRecursively();
}
}

SessionRecovery::SessionRecovery(QString recoveryDirectory)
    : directory(std::move(recoveryDirectory)), id(QUuid::createUuid().toString(QUuid::WithoutBraces))
{
}

SessionRecovery::~SessionRecovery()
{
    discard();
}

QString SessionRecovery::defaultDirectory()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/recovery");
}

std::optional<SessionRecovery::Snapshot> SessionRecovery::orphanedSnapshot(const QString &directory)
{
    const auto snapshots = QDir(directory).entryInfoList({QLatin1Char('*') + snapshotSuffix},
                                                        QDir::Files, QDir::Time);
    for (const QFileInfo &snapshot : snapshots) {
        // A live session keeps its lock; tryLock succeeds only when the owner is gone.
        // Time-based staleness is disabled so long sessions are never mistaken for dead ones.
        QLockFile probe(lockPathFor(snapshot.absoluteFilePath()));
        probe.setStaleLockTime(0);
        if (!probe.tryLock(0)) continue;
        probe.unlock();
        if (snapshot.size() > 0) return Snapshot{snapshot.absoluteFilePath(), readOrigin(snapshot.absoluteFilePath())};
        removeSnapshot(snapshot.absoluteFilePath());
    }
    return std::nullopt;
}

void SessionRecovery::removeSnapshot(const QString &snapshot)
{
    removeCheckpointFiles(snapshot);
    QFile::remove(lockPathFor(snapshot));
}

std::expected<OcrDocument, QString> SessionRecovery::readCheckpoint(const QString &snapshot,
                                                                  const QJsonObject &manifest)
{
    auto document = manifest.value("document").toObject();
    const auto files = manifest.value("page_files");
    const auto references = files.toArray();
    const int total = document.value("total_pages").toInt(-1);
    if (manifest.value("recovery_checkpoint_version").toInt() != 1 || document.value("schema_version").toInt() != 2 ||
        total < 0 || !files.isArray() || references.size() > total)
        return std::unexpected(QStringLiteral("Invalid recovery checkpoint."));

    QSet<int> pageNumbers;
    const QDir pages = pagesFor(snapshot);
    if (QFileInfo(pages.absolutePath()).isSymLink())
        return std::unexpected(QStringLiteral("Invalid recovery page directory."));
    const auto readPage = [&](qsizetype index) -> std::expected<QJsonObject, QString> {
        const auto entry = references.at(index).toObject();
        const int number = entry.value("number").toInt();
        const QString fileId = entry.value("id").toString();
        const QUuid uuid = QUuid::fromString(fileId);
        if (number < 1 || number > total || pageNumbers.contains(number) ||
            uuid.isNull() || fileId != uuid.toString(QUuid::WithoutBraces))
            return std::unexpected(QStringLiteral("Invalid recovery page reference."));

        const QString path = pages.filePath(fileId + QStringLiteral(".json"));
        const QFileInfo info(path);
        QFile file(path);
        if (!info.isFile() || info.isSymLink() || !file.open(QIODevice::ReadOnly))
            return std::unexpected(QStringLiteral("Cannot read recovery page %1.").arg(number));
        const auto page = QJsonDocument::fromJson(file.readAll()).object();
        if (page.value("number").toInt() != number)
            return std::unexpected(QStringLiteral("Invalid recovery page %1.").arg(number));
        pageNumbers.insert(number);
        return page;
    };
    document.insert("pages", QJsonArray{});
    OcrDocument parsed;
    QString error;
    if (!OcrDocument::fromJsonPages(document, references.size(), readPage, &parsed, &error))
        return std::unexpected(error);
    return parsed;
}

QString SessionRecovery::snapshotPath() const
{
    return QDir(directory).filePath(id + snapshotSuffix);
}

bool SessionRecovery::ensureLocked(QString *error)
{
    if (lock) return true;
    if (!QDir().mkpath(directory)) {
        if (error) *error = QStringLiteral("Cannot create the recovery folder %1").arg(directory);
        return false;
    }
    auto candidate = std::make_unique<QLockFile>(lockPathFor(snapshotPath()));
    candidate->setStaleLockTime(0);
    if (!candidate->tryLock(0)) {
        if (error) *error = QStringLiteral("Cannot lock the recovery copy %1").arg(snapshotPath());
        return false;
    }
    lock = std::move(candidate);
    return true;
}

bool SessionRecovery::save(const OcrDocument &document, const QString &originalProject, QString *error) try
{
    if (!ensureLocked(error)) return false;
    const QString snapshot = snapshotPath();
    const QDir pages = pagesFor(snapshot);
    if (QFileInfo(pages.absolutePath()).isSymLink() || !QDir().mkpath(pages.absolutePath()))
        return fail(error, QStringLiteral("Cannot create the recovery page directory."));

    QHash<int, SavedPage> nextPages;
    nextPages.reserve(document.pages.size());
    QStringList newFiles;
    auto rollback = qScopeGuard([&] {
        for (const auto &file : newFiles) QFile::remove(pages.filePath(file));
    });
    QJsonArray references;
    for (qsizetype index = 0; index < document.pages.size(); ++index) {
        const auto &page = document.pages[index];
        const auto previous = savedPages.constFind(page.number);
        QString fileId;
        if (previous != savedPages.cend() && page.sharesSavedStateWith(savedPageData.at(previous->index))) {
            fileId = previous->fileId;
        } else {
            if (const auto valid = validateRecognitionHistory(page.recognitionHistory); !valid)
                return fail(error, valid.error());
            const auto json = OcrDocument::pageToJson(page);
            CoordinateFrames frames;
            if (const auto valid = frames.load(json.value("recognition_frames").toObject()); !valid)
                return fail(error, valid.error());

            fileId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const QString fileName = fileId + QStringLiteral(".json");
            if (!writeAtomicFile(pages.filePath(fileName), QJsonDocument(json).toJson(QJsonDocument::Compact), error))
                return false;
            newFiles.append(fileName);
        }
        nextPages.insert(page.number, {index, fileId});
        references.append(QJsonObject{{"number", page.number}, {"id", fileId}});
    }

    // Keep the previous manifest and all its pages until the new files are durable.
    if (!newFiles.isEmpty() && !syncDirectory(pages))
        return fail(error, QStringLiteral("Cannot sync the recovery page directory."));
    const QJsonObject manifest{
        {"recovery_checkpoint_version", 1},
        {"document", document.toJson(true, false)},
        {"page_files", references}
    };
    if (!writeAtomicFile(snapshot, QJsonDocument(manifest).toJson(QJsonDocument::Compact), error))
        return false;
    rollback.dismiss();
    if (syncDirectory(QDir(directory))) {
        for (auto previous = savedPages.cbegin(); previous != savedPages.cend(); ++previous) {
            const auto next = nextPages.constFind(previous.key());
            if (next == nextPages.cend() || next->fileId != previous->fileId)
                QFile::remove(pages.filePath(previous->fileId + QStringLiteral(".json")));
        }
    }
    savedPages = std::move(nextPages);
    savedPageData = document.pages;

    const QString origin = originalProject.isEmpty() ? QString() : QFileInfo(originalProject).absoluteFilePath();
    if (origin != savedOrigin) {
        const QString path = originPathFor(snapshot);
        if (origin.isEmpty()) {
            if (QFile::exists(path) && !QFile::remove(path))
                return fail(error, QStringLiteral("Cannot remove the recovery origin."));
        } else if (!writeAtomicFile(path, origin.toUtf8(), error)) {
            return false;
        }
        syncDirectory(QDir(directory));
        savedOrigin = origin;
    }
    return true;
} catch (const std::bad_alloc &) {
    return fail(error, QStringLiteral("Not enough memory to write the recovery copy."));
}

void SessionRecovery::discard()
{
    if (!lock) return;
    removeCheckpointFiles(snapshotPath());
    lock->unlock();
    lock.reset();
    savedPageData.clear();
    savedPages.clear();
    savedOrigin.clear();
}

} // namespace yagf::core
