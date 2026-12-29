#include "projectfile.h"
#include "atomicfile.h"
#include "coordinateframes.h"
#include "sessionrecovery.h"

#include <QFile>
#include <QJsonArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>

#include <algorithm>

namespace yagf::core {

namespace {
QString portableManifest(const QString &directory)
{
    return QDir(directory).filePath(QStringLiteral("project.yagf.json"));
}

// Hashes a file in slices, reporting each slice's size so callers can track progress.
QByteArray fileHash(const QString &path, const std::function<void(qint64)> &consumed = {})
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(4 * 1024 * 1024);
        if (chunk.isEmpty()) return {};
        hash.addData(chunk);
        if (consumed) consumed(chunk.size());
    }
    return hash.result().toHex();
}

// Maps progress within one step of a save onto its slice of the 0–1000 range.
void report(const ProjectFile::SaveProgress &progress, int from, int to, qint64 done, qint64 total,
            ProjectFile::SaveStage stage)
{
    if (!progress) return;
    const qint64 share = total > 0 ? std::clamp<qint64>(done, 0, total) * (to - from) / total : to - from;
    progress(from + static_cast<int>(share), stage);
}

bool fail(QString *error, const QString &message)
{
    if (error) *error = message;
    return false;
}

// Relative source paths follow the project file when it is opened via a link.
QString projectTarget(const QString &path)
{
    const QFileInfo info(path);
    if (!info.isSymLink()) return path;
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? info.symLinkTarget() : canonical;
}

}

bool ProjectFile::save(const QString &path, const OcrDocument &document, QString *error,
                       const SaveProgress &progress)
{
    using enum SaveStage;
    const qsizetype pageCount = document.pages.size();
    report(progress, 0, 100, 0, pageCount, Checking);
    for (qsizetype i = 0; i < pageCount; ++i) {
        auto valid=validateRecognitionHistory(document.pages[i].recognitionHistory);
        if(!valid) { if(error)*error=valid.error(); return false; }
        report(progress, 0, 100, i + 1, pageCount, Checking);
    }
    const QString target = projectTarget(path);
    OcrDocument stored = document;
    const auto relativePath = [&](QString &source) {
        if (!QDir::isAbsolutePath(source)) return;
        const QString relative = QDir(QFileInfo(target).absolutePath()).relativeFilePath(source);
        if (!relative.startsWith(QStringLiteral("../")) && relative != QStringLiteral("..") &&
            !QDir::isAbsolutePath(relative)) source = relative;
    };
    relativePath(stored.sourcePath);
    for (auto &source : stored.pageSources) relativePath(source.path);
    const auto documentJson=stored.toJson();
    report(progress, 100, 300, 1, 1, Preparing);
    const QJsonArray pages = documentJson["pages"].toArray();
    for (qsizetype i = 0; i < pages.size(); ++i) {
        CoordinateFrames frames;
        if(auto valid=frames.load(pages[i].toObject()["recognition_frames"].toObject());!valid) {
            return fail(error, valid.error());
        }
        report(progress, 300, 400, i + 1, pages.size(), Checking);
    }
    const QJsonObject project{{"project_version", 2}, {"document", documentJson}};
    const QByteArray bytes = QJsonDocument(project).toJson(QJsonDocument::Indented);
    report(progress, 400, 550, 1, 1, Preparing);
    const auto written = [&](qint64 done, qint64 total) { report(progress, 550, 990, done, total, Writing); };
    if (!writeAtomicFile(target, bytes, error, written)) return false;
    syncDirectory(QFileInfo(target).absoluteDir());
    report(progress, 990, 1000, 1, 1, Writing);
    return true;
}

bool ProjectFile::load(const QString &path, OcrDocument *document, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Could not open the project file: %1").arg(path);
        return false;
    }
    QJsonParseError parseError;
    const QJsonDocument json = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !json.isObject()) {
        if (error) *error = QStringLiteral("Invalid project JSON: %1").arg(parseError.errorString());
        return false;
    }
    const QJsonObject root = json.object();
    QJsonObject contents;
    if (root.contains("recovery_checkpoint_version")) {
        auto checkpoint = SessionRecovery::readCheckpoint(projectTarget(path), root);
        if (!checkpoint) return fail(error, checkpoint.error());
        contents = std::move(*checkpoint);
    } else {
        const int version = root.value("project_version").toInt();
        if ((version != 1 && version != 2) || !root.value("document").isObject())
            return fail(error, QStringLiteral("Unsupported project version or missing document."));
        contents = root.value("document").toObject();
    }
    OcrDocument parsed;
    if (!OcrDocument::fromJson(contents, &parsed, error))
        return false;
    const auto absolutePath = [&](QString &source) {
        if (QDir::isRelativePath(source))
            source = QDir(QFileInfo(projectTarget(path)).absolutePath()).absoluteFilePath(source);
    };
    absolutePath(parsed.sourcePath);
    for (auto &source : parsed.pageSources) absolutePath(source.path);
    if (!document) return fail(error, QStringLiteral("No output document."));
    *document = std::move(parsed);
    return true;
}

bool ProjectFile::savePortable(const QString &directory, const OcrDocument &document, QString *error,
                               const SaveProgress &progress)
{
    using enum SaveStage;
    if (!QFileInfo(document.sourcePath).isFile())
        return fail(error, QStringLiteral("The source document is missing: %1").arg(document.sourcePath));
    const QFileInfo bundleInfo(directory);
    if (bundleInfo.exists() && !bundleInfo.isDir())
        return fail(error, QStringLiteral("A file already exists at the portable project path."));
    QDir bundle(directory);
    if (!bundle.exists() && !QDir().mkpath(directory))
        return fail(error, QStringLiteral("Could not create the portable project directory."));
    if (!bundle.mkpath(QStringLiteral("assets")))
        return fail(error, QStringLiteral("Could not create the project assets directory."));
    // Copying assets takes the first 85% of the progress range. Each asset is budgeted
    // for four passes (hash, check the existing copy, copy, verify); skipped passes
    // are credited at once so the bar still ends at the end of the step.
    qint64 assetWork = 0;
    qint64 assetDone = 0;
    const auto budget = [&](const QString &source) { assetWork += 4 * std::max<qint64>(1, QFileInfo(source).size()); };
    budget(document.sourcePath);
    for (const auto &source : document.pageSources) budget(source.path);
    const auto advance = [&](qint64 bytes) {
        assetDone += bytes;
        report(progress, 0, 850, assetDone, assetWork, CopyingSource);
    };
    const auto copyAsset = [&](QString &source) -> bool {
        const qint64 size = std::max<qint64>(1, QFileInfo(source).size());
        const qint64 startedAt = assetDone;
        const QByteArray digest = fileHash(source, advance);
        if (digest.isEmpty()) return fail(error, QStringLiteral("Could not read the source document."));
        QString suffix = QFileInfo(source).suffix().toLower();
        if (!QRegularExpression(QStringLiteral("^[a-z0-9]{1,12}$")).match(suffix).hasMatch())
            suffix = QStringLiteral("bin");
        const QString assetName = QString::fromLatin1(digest) + QLatin1Char('.') + suffix;
        const QString assetPath = bundle.filePath(QStringLiteral("assets/") + assetName);
        if (fileHash(assetPath, advance) != digest) {
            QFile input(source);
            QSaveFile output(assetPath);
            if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly))
                return fail(error, QStringLiteral("Could not copy the source document into the project."));
            while (!input.atEnd()) {
                const QByteArray chunk = input.read(1024 * 1024);
                if (chunk.isEmpty() || output.write(chunk) != chunk.size()) {
                    output.cancelWriting();
                    return fail(error, QStringLiteral("Could not write the project source asset."));
                }
                advance(chunk.size());
            }
            if (!output.commit())
                return fail(error, QStringLiteral("Could not complete the project source asset."));
            if (fileHash(assetPath, advance) != digest) {
                QFile::remove(assetPath);
                return fail(error, QStringLiteral("The source changed while the portable project was being saved."));
            }
        }
        // Credit whatever part of this asset's budget was not needed.
        advance(std::max<qint64>(0, startedAt + 4 * size - assetDone));
        source = QFileInfo(assetPath).absoluteFilePath();
        return true;
    };
    OcrDocument portable = document;
    if (!copyAsset(portable.sourcePath)) return false;
    for (auto &source : portable.pageSources)
        if (!copyAsset(source.path)) return false;
    // The manifest takes the remaining 15%.
    const SaveProgress manifest = [&](int permille, SaveStage stage) {
        report(progress, 850, 1000, permille, 1000, stage);
    };
    return save(portableManifest(directory), portable, error, progress ? manifest : SaveProgress{});
}

bool ProjectFile::loadPortable(const QString &directory, OcrDocument *document, QString *error)
{
    if (!QFileInfo(directory).isDir())
        return fail(error, QStringLiteral("Portable project directory is missing."));
    OcrDocument loaded;
    if (!load(portableManifest(directory), &loaded, error)) return false;
    const QString assets = QFileInfo(QDir(directory).filePath(QStringLiteral("assets"))).canonicalFilePath();
    const auto validateAsset = [&](const QString &path) {
        const QString source = QFileInfo(path).canonicalFilePath();
        if (assets.isEmpty() || source.isEmpty() ||
            !source.startsWith(assets + QLatin1Char('/')))
            return fail(error, QStringLiteral("The portable project source is outside its assets directory."));
        const QByteArray expected = QFileInfo(source).completeBaseName().toLatin1();
        if (expected.size() != 64 || !QRegularExpression(QStringLiteral("^[0-9a-f]{64}$"))
                .match(QString::fromLatin1(expected)).hasMatch() || fileHash(source) != expected)
            return fail(error, QStringLiteral("The portable project source failed its integrity check."));
        return true;
    };
    if (!validateAsset(loaded.sourcePath)) return false;
    for (const auto &source : loaded.pageSources)
        if (!validateAsset(source.path)) return false;
    if (!document) return fail(error, QStringLiteral("No output document."));
    *document = std::move(loaded);
    return true;
}

} // namespace yagf::core
