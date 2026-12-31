#include "jp2book.h"

#include <QBuffer>
#include <QCollator>
#include <QDir>
#include <QFile>
#include <QImageReader>
#include <zip.h>
#include <algorithm>
#include <memory>

namespace yagf::processing {
namespace {
// Keep page numbers stable when a project is moved to a different locale.
struct PageOrder {
    QCollator collator{QLocale::English};
    PageOrder()
    {
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
    }
    bool operator()(const QString &a, const QString &b) const
    {
        const auto order = collator.compare(a, b);
        return order ? order < 0 : a < b;
    }
};

struct Entry {
    QString name;
    zip_uint64_t index;
};

struct Archive {
    std::unique_ptr<zip_t, decltype(&zip_discard)> zip;
    QList<Entry> pages;

    explicit Archive(const QString &path)
        : zip(zip_open(QFile::encodeName(path).constData(), ZIP_RDONLY, nullptr), zip_discard)
    {
        if (!zip) return;
        const auto count = zip_get_num_entries(zip.get(), 0);
        if (count < 1 || count > 100'000) return;
        for (zip_int64_t i = 0; i < count; ++i) {
            const auto name = QString::fromUtf8(zip_get_name(zip.get(), i, 0));
            if (isJp2Image(name) && !name.startsWith("__MACOSX/") &&
                !QFileInfo(name).fileName().startsWith("._"))
                pages.append({name, zip_uint64_t(i)});
        }
        std::ranges::stable_sort(pages, PageOrder{}, &Entry::name);
    }

    std::expected<QByteArray, QString> read(int page) const
    {
        if (page < 1 || page > pages.size()) return std::unexpected(
            QStringLiteral("Cannot find JPEG 2000 page %1 in the ZIP archive.").arg(page));
        const auto &entry = pages.at(page - 1);
        const auto error = QStringLiteral("Could not read JPEG 2000 page %1 from the ZIP archive.").arg(entry.name);
        // Never extract member names to disk. Limit the uncompressed size before allocating.
        zip_stat_t stat;
        zip_stat_init(&stat);
        if (zip_stat_index(zip.get(), entry.index, 0, &stat) != 0 || !(stat.valid & ZIP_STAT_SIZE) ||
            stat.size < 12 || stat.size > 256 * 1024 * 1024 || stat.encryption_method != ZIP_EM_NONE)
            return std::unexpected(error);
        std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file(zip_fopen_index(zip.get(), entry.index, 0), zip_fclose);
        if (!file) return std::unexpected(error);
        QByteArray data(qsizetype(stat.size), Qt::Uninitialized);
        for (qsizetype done = 0; done < data.size();) {
            const auto n = zip_fread(file.get(), data.data() + done, data.size() - done);
            if (n <= 0) return std::unexpected(error);
            done += n;
        }
        char extra;
        if (zip_fread(file.get(), &extra, 1) != 0) return std::unexpected(error);
        return data;
    }
};
} // namespace

bool isJp2Archive(const QString &path) { return path.endsWith(".zip", Qt::CaseInsensitive); }

bool isJp2Image(const QString &path)
{
    const auto suffix = QFileInfo(path).suffix().toLower();
    return suffix == "jp2" || suffix == "jpg2" || suffix == "j2k" || suffix == "j2c" || suffix == "jpc";
}

void sortImagePages(QStringList &paths)
{
    std::ranges::sort(paths, PageOrder{});
}

QStringList jp2FolderPages(const QString &directory)
{
    QStringList paths;
    const QDir folder(directory);
    for (const auto &file : folder.entryList(QDir::Files, QDir::NoSort))
        if (isJp2Image(file)) paths.append(folder.absoluteFilePath(file));
    sortImagePages(paths);
    return paths;
}

std::expected<int, QString> jp2ArchivePageCount(const QString &path)
{
    const Archive archive(path);
    if (archive.pages.isEmpty()) return std::unexpected(
        QStringLiteral("No JPEG 2000 pages found in the ZIP archive: %1").arg(path));
    auto first = archive.read(1);
    if (!first) return std::unexpected(first.error());
    QBuffer buffer(&*first);
    buffer.open(QIODevice::ReadOnly);
    if (!QImageReader(&buffer, "jp2").canRead())
        return std::unexpected(QStringLiteral("The first JPEG 2000 page in the ZIP archive is unreadable."));
    return archive.pages.size();
}

std::expected<QByteArray, QString> jp2ArchivePage(const QString &path, int page)
{
    return Archive(path).read(page);
}

std::expected<QImage, QString> readImagePage(const QString &path, int page, QSize thumbnail)
{
    QBuffer buffer;
    QImageReader reader;
    if (isJp2Archive(path)) {
        auto bytes = jp2ArchivePage(path, page);
        if (!bytes) return std::unexpected(bytes.error());
        buffer.setData(*bytes);
        buffer.open(QIODevice::ReadOnly);
        reader.setDevice(&buffer);
        reader.setFormat("jp2");
    } else reader.setFileName(path);
    reader.setAutoTransform(true);
    if (!thumbnail.isEmpty()) {
        const auto size = reader.size();
        if (size.width() > thumbnail.width() || size.height() > thumbnail.height())
            reader.setScaledSize(size.scaled(thumbnail, Qt::KeepAspectRatio).expandedTo({1, 1}));
    }
    auto image = reader.read();
    if (image.isNull()) return std::unexpected(reader.errorString());
    return image;
}

} // namespace yagf::processing
