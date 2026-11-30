#pragma once

#include "ocrdocument.h"

#include <QLockFile>
#include <QString>
#include <expected>
#include <memory>
#include <optional>

namespace yagf::core {

// Crash-recovery copy of a project with unsaved changes.
//
// Each session atomically publishes <id>.yagf.json, which references immutable
// page files in a companion directory, and holds <id>.lock for its lifetime.
// A saved project keeps its original path in <id>.origin for restoration.
// A copy whose lock is no longer held was left by a session that ended without
// cleaning up (crash, kill, power loss), and the next session can restore it.
// A session that ends normally removes its copy.
class SessionRecovery {
public:
    struct Snapshot {
        QString path;
        QString originalProject; // Empty when the project had never been saved.
    };

    explicit SessionRecovery(QString directory = defaultDirectory());
    ~SessionRecovery();
    SessionRecovery(const SessionRecovery &) = delete;
    SessionRecovery &operator=(const SessionRecovery &) = delete;

    static QString defaultDirectory();

    // Newest copy left by a session that is no longer running.
    static std::optional<Snapshot> orphanedSnapshot(const QString &directory = defaultDirectory());
    static void removeSnapshot(const QString &snapshot);
    static std::expected<QJsonObject, QString> readCheckpoint(const QString &snapshot, const QJsonObject &manifest);

    QString snapshotPath() const;
    bool save(const OcrDocument &document, const QString &originalProject, QString *error);
    void discard();

private:
    bool ensureLocked(QString *error);

    struct SavedPage {
        qsizetype index;
        QString fileId;
    };
    QString directory;
    QString id;
    std::unique_ptr<QLockFile> lock;
    QVector<OcrPage> savedPageData;
    QHash<int, SavedPage> savedPages;
    QString savedOrigin;
};

} // namespace yagf::core
