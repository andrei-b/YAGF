#include "projectfile.h"
#include "atomicfile.h"
#include "coordinateframes.h"
#include "sessionrecovery.h"

#include <QFile>
#include <QJsonArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>

#include <algorithm>
#include <new>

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

struct PageRange {
    qint64 offset;
    qint64 size;
};

std::expected<QJsonObject, QString> parseObject(const QByteArray &bytes)
{
    QJsonParseError error;
    const auto json = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError)
        return std::unexpected(QStringLiteral("Invalid project JSON: %1").arg(error.errorString()));
    if (!json.isObject()) return std::unexpected(QStringLiteral("Expected a JSON object in the project."));
    return json.object();
}

// Older saves put some document fields after the pages. Locate the page
// objects first so Qt can parse the metadata before we decode any pages.
// Only find object boundaries here. Qt still parses every complete object.
std::expected<QJsonObject, QString> readProject(QFile &file, QVector<PageRange> &pages)
{
    constexpr qint64 chunkSize = 1024 * 1024;
    constexpr auto key = QByteArrayView("\"pages\":");
    // Earlier projects can have a long page_sources list before pages.
    QByteArray header;
    qsizetype opening = -1;
    while (opening < 0 && !file.atEnd()) {
        const auto start = std::max<qsizetype>(0, header.size() - key.size() + 1);
        const auto bytes = file.read(64 * 1024);
        if (bytes.isEmpty()) return std::unexpected(file.errorString());
        header.append(bytes);
        opening = header.indexOf(key, start);
    }
    if (opening < 0) return parseObject(header);
    opening += key.size();
    for (;;) {
        while (opening < header.size() && QByteArrayView(" \r\n\t").contains(header.at(opening))) ++opening;
        if (opening < header.size() || file.atEnd()) break;
        const auto bytes = file.read(64 * 1024);
        if (bytes.isEmpty()) return std::unexpected(file.errorString());
        header.append(bytes);
    }
    // Confirm this is document.pages by parsing a dummy element. Keep the
    // standard parser for other layouts rather than guessing their structure.
    if (opening == header.size() || header.at(opening) != '[')
        return parseObject(header + file.readAll());
    const auto probe = QJsonDocument::fromJson(header.first(opening + 1) + "0]}}").object();
    if (probe.value("document").toObject().value("pages").toArray() != QJsonArray{0})
        return parseObject(header + file.readAll());
    header.truncate(opening + 1);
    if (!file.seek(header.size())) return std::unexpected(file.errorString());

    qint64 start = 0;
    qint64 depth = 0;
    bool quoted = false, escaped = false, expectPage = true;
    while (!file.atEnd()) {
        const qint64 offset = file.pos();
        const auto bytes = file.read(chunkSize);
        if (bytes.isEmpty()) return std::unexpected(file.errorString());
        for (qsizetype i = 0; i < bytes.size(); ++i) {
            const char c = bytes.at(i);
            if (depth > 0) {
                if (escaped) escaped = false;
                else if (quoted && c == '\\') escaped = true;
                else if (c == '"') quoted = !quoted;
                else if (!quoted && c == '{') ++depth;
                else if (!quoted && c == '}' && --depth == 0) {
                    pages.append({start, offset + i + 1 - start});
                    expectPage = false;
                }
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
            if (c == '{' && expectPage) {
                start = offset + i;
                depth = 1;
            } else if (c == ',' && !expectPage) {
                expectPage = true;
            } else if (c == ']' && (!expectPage || pages.isEmpty())) {
                return parseObject(header + bytes.sliced(i) + file.readAll());
            } else {
                return std::unexpected(QStringLiteral("Invalid project page list."));
            }
        }
    }
    return std::unexpected(QStringLiteral("Incomplete project page list."));
}

}

bool ProjectFile::save(const QString &path, const OcrDocument &document, QString *error,
                       const SaveProgress &progress) try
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
    // Keep the version 2 JSON envelope, but never build the full book as a
    // QJsonArray or keep a second, serialized copy of it in memory.
    report(progress, 100, 150, 0, 1, Preparing);
    auto metadata = stored.toJson(true, false);
    metadata.remove("pages");
    const QByteArray fields = QJsonDocument(metadata).toJson(QJsonDocument::Compact);
    const auto stream = [&](const WriteChunk &write) {
        if (!write("{\"project_version\":2,\"document\":{\"pages\":[\n")) return false;
        report(progress, 150, 990, 0, pageCount, Writing);
        for (qsizetype i = 0; i < pageCount; ++i) {
            const auto page = OcrDocument::pageToJson(document.pages.at(i));
            CoordinateFrames frames;
            if (auto valid = frames.load(page.value("recognition_frames").toObject()); !valid)
                return fail(error, valid.error());
            if (i && !write(",\n")) return false;
            if (!write(QJsonDocument(page).toJson(QJsonDocument::Compact))) return false;
            report(progress, 150, 990, i + 1, pageCount, Writing);
        }
        // The metadata object always includes schema_version and source.
        return write("\n],") && write(QByteArrayView(fields).sliced(1)) && write("}\n");
    };
    if (!writeAtomicStream(target, error, stream)) return false;
    syncDirectory(QFileInfo(target).absoluteDir());
    report(progress, 990, 1000, 1, 1, Writing);
    return true;
} catch (const std::bad_alloc &) {
    return fail(error, QStringLiteral("Not enough memory to save the project."));
}

bool ProjectFile::load(const QString &path, OcrDocument *document, QString *error) try
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) *error = file.errorString();
        return false;
    }
    QVector<PageRange> pages;
    const auto project = readProject(file, pages);
    if (!project) return fail(error, project.error());
    const auto &root = *project;
    OcrDocument parsed;
    if (root.contains("recovery_checkpoint_version")) {
        auto checkpoint = SessionRecovery::readCheckpoint(projectTarget(path), root);
        if (!checkpoint) return fail(error, checkpoint.error());
        parsed = std::move(*checkpoint);
    } else {
        const int version = root.value("project_version").toInt();
        if ((version != 1 && version != 2) || !root.value("document").isObject())
            return fail(error, QStringLiteral("Unsupported project version or missing document."));
        const auto metadata = root.value("document").toObject();
        if (pages.isEmpty()) {
            if (!OcrDocument::fromJson(metadata, &parsed, error)) return false;
        } else {
            const auto readPage = [&](qsizetype index) -> std::expected<QJsonObject, QString> {
                const auto range = pages.at(index);
                if (!file.seek(range.offset)) return std::unexpected(file.errorString());
                const auto data = file.read(range.size);
                if (data.size() != range.size)
                    return std::unexpected(QStringLiteral("Could not read the entire project page."));
                return parseObject(data);
            };
            if (!OcrDocument::fromJsonPages(metadata, pages.size(), readPage, &parsed, error)) return false;
        }
    }
    const auto absolutePath = [&](QString &source) {
        if (QDir::isRelativePath(source))
            source = QDir(QFileInfo(projectTarget(path)).absolutePath()).absoluteFilePath(source);
    };
    absolutePath(parsed.sourcePath);
    for (auto &source : parsed.pageSources) absolutePath(source.path);
    if (!document) return fail(error, QStringLiteral("No output document."));
    *document = std::move(parsed);
    return true;
} catch (const std::bad_alloc &) {
    return fail(error, QStringLiteral("Not enough memory to open the project."));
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
    // Editing a book's page sequence can reference the same large JP2 ZIP
    // or PDF on every page. Copy and verify each distinct source just once.
    QHash<QString, QString> copies;
    const auto budget = [&](const QString &source) {
        if (copies.contains(source)) return;
        copies.insert(source, {});
        assetWork += 4 * std::max<qint64>(1, QFileInfo(source).size());
    };
    budget(document.sourcePath);
    for (const auto &source : document.pageSources) budget(source.path);
    const auto advance = [&](qint64 bytes) {
        assetDone += bytes;
        report(progress, 0, 850, assetDone, assetWork, CopyingSource);
    };
    const auto copyAsset = [&](QString &source) -> bool {
        auto &copy = copies[source];
        if (!copy.isEmpty()) {
            source = copy;
            return true;
        }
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
        copy = QFileInfo(assetPath).absoluteFilePath();
        source = copy;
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
    QSet<QString> verified;
    const auto validateAsset = [&](const QString &path) {
        const QString source = QFileInfo(path).canonicalFilePath();
        if (assets.isEmpty() || source.isEmpty() ||
            !source.startsWith(assets + QLatin1Char('/')))
            return fail(error, QStringLiteral("The portable project source is outside its assets directory."));
        if (verified.contains(source)) return true;
        const QByteArray expected = QFileInfo(source).completeBaseName().toLatin1();
        if (expected.size() != 64 || !QRegularExpression(QStringLiteral("^[0-9a-f]{64}$"))
                .match(QString::fromLatin1(expected)).hasMatch() || fileHash(source) != expected)
            return fail(error, QStringLiteral("The portable project source failed its integrity check."));
        verified.insert(source);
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
