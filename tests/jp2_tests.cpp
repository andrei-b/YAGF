#include "documentprocessor.h"
#include "exportpage.h"
#include "jp2book.h"
#include "projectfile.h"

#include <QBuffer>
#include <QImageReader>
#include <QImageWriter>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>
#include <zip.h>

using namespace yagf;
using namespace yagf::processing;

namespace {
QByteArray encoded(const QImage &image)
{
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    if (!image.save(&buffer, "JP2")) return {};
    return buffer.data();
}

bool writeZip(const QString &path, const QList<QPair<QByteArray, QByteArray>> &files)
{
    auto *zip = zip_open(QFile::encodeName(path).constData(), ZIP_CREATE | ZIP_TRUNCATE, nullptr);
    if (!zip) return false;
    for (const auto &[name, bytes] : files) {
        auto *source = zip_source_buffer(zip, bytes.constData(), bytes.size(), 0);
        if (!source || zip_file_add(zip, name.constData(), source, ZIP_FL_ENC_UTF_8) < 0) {
            if (source) zip_source_free(source);
            zip_discard(zip);
            return false;
        }
    }
    if (zip_close(zip) == 0) return true;
    zip_discard(zip);
    return false;
}

class ColorReader final : public IOcrEngine {
public:
    QString id() const override { return "fixture"; }
    EngineCapabilities capabilities() const override { return {.supportsWordBoxes = true}; }
    std::expected<core::RecognitionResult, OcrError> recognizeResult(
        const QImage &image, const OcrOptions &options, std::stop_token) override
    {
        core::OcrPage page;
        page.number = options.pageNumber;
        page.width = page.sourceWidth = image.width();
        page.height = page.sourceHeight = image.height();
        page.language = options.language;
        const QString text = image.pixelColor(10, 10).name();
        core::OcrWord word;
        word.page = page.number;
        word.block = word.paragraph = word.line = 1;
        word.bounds = {10, 10, 60, 25};
        word.text = word.originalText = text;
        word.confidence = 97;
        page.words.append(word);
        return recognitionFromPage(page);
    }
};
} // namespace

class Jp2Tests final : public QObject {
    Q_OBJECT
private slots:
    void codec()
    {
        QVERIFY(QImageReader::supportedImageFormats().contains("jp2"));
        QVERIFY(QImageWriter::supportedImageFormats().contains("jp2"));
        QVERIFY(QImageReader::supportedMimeTypes().contains("image/jp2"));
        for (auto format : {QImage::Format_Grayscale8, QImage::Format_Grayscale16, QImage::Format_RGBX8888,
                            QImage::Format_RGBA8888, QImage::Format_RGBA64}) {
            QImage original(103, 67, format);
            original.fill(Qt::white);
            for (int y = 0; y < original.height(); ++y)
                for (int x = 0; x < original.width(); ++x)
                    original.setPixelColor(x, y, QColor(x, y, (x * y) % 256, (x + y) % 256));
            original.setDotsPerMeterX(11'811);
            original.setDotsPerMeterY(15'748);
            auto bytes = encoded(original);
            QVERIFY(bytes.startsWith(QByteArray::fromHex("0000000c6a5020200d0a870a")));
            QBuffer input(&bytes);
            QVERIFY(input.open(QIODevice::ReadOnly));
            QImageReader reader(&input);
            QVERIFY(reader.canRead());
            QCOMPARE(reader.size(), original.size());
            QCOMPARE(input.pos(), 0);
            const auto result = reader.read();
            QCOMPARE(result, original);
            QCOMPARE(result.dotsPerMeterX(), original.dotsPerMeterX());
            QCOMPARE(result.dotsPerMeterY(), original.dotsPerMeterY());
            QVERIFY(input.seek(0));
            QImageReader reduced(&input);
            reduced.setScaledSize({17, 11});
            QCOMPARE(reduced.read().size(), QSize(17, 11));
        }
    }

    void codestream()
    {
        // Independent, losslessly encoded 2x2 16-bit grayscale J2K fixture.
        const auto bytes = QByteArray::fromBase64(
            "/0//UQApAAAAAAACAAAAAgAAAAAAAAAAAAAAAgAAAAIAAAAAAAAAAAABDwEB/1IADAAAAAEAAQQEAAH/XAAHQICIiJD/"
            "ZAAlAAFDcmVhdGVkIGJ5IE9wZW5KUEVHIHZlcnNpb24gMi41LjD/kAAKAAAAAAAmAAH/k8P/AAEACj/D/wMAz/xICh/4YBAAAn8A9//Z");
        const auto image = QImage::fromData(bytes);
        QCOMPARE(image.format(), QImage::Format_Grayscale16);
        QCOMPARE(image.size(), QSize(2, 2));
        QCOMPARE(image.pixelColor(0, 0).rgba64().red(), 0);
        QCOMPARE(image.pixelColor(1, 0).rgba64().red(), 1);
        QCOMPARE(image.pixelColor(0, 1).rgba64().red(), 32769);
        QCOMPARE(image.pixelColor(1, 1).rgba64().red(), 65535);
        QCOMPARE(QImage::fromData(encoded(image)), image);
    }

    void scanResolution()
    {
        QImage original(64, 32, QImage::Format_Grayscale8);
        original.fill(Qt::white);
        auto bytes = encoded(original);
        // Replace the JP2 capture resolution with a top-level EXIF UUID box.
        // TIFF tags describe horizontal 300 dpi and vertical 400 dpi.
        const auto exif = QByteArray::fromHex("0000005a75756964") + "JpgTiffExif->JP2" +
            QByteArray::fromHex("4d4d002a000000080003"
                                "011a00050000000100000032"
                                "011b0005000000010000003a"
                                "012800030000000100020000"
                                "000000000000012c000000010000019000000001");
        const auto header = bytes.indexOf("jp2h") - 4;
        const auto resolution = bytes.indexOf("res ") - 4;
        QVERIFY(header > 0 && resolution > header);
        qToBigEndian<quint32>(resolution - header, bytes.data() + header);
        bytes.replace(resolution, 26, exif);
        const auto restored = QImage::fromData(bytes);
        QCOMPARE(restored, original);
        QCOMPARE(restored.dotsPerMeterX(), 11'811);
        QCOMPARE(restored.dotsPerMeterY(), 15'748);
    }

    void invalidInput()
    {
        QImage original(200, 320, QImage::Format_Grayscale8);
        original.fill(Qt::black);
        const auto bytes = encoded(original);
        QVERIFY(!bytes.isEmpty());
        QVERIFY(QImage::fromData(bytes.first(12)).isNull());
        QVERIFY(QImage::fromData(bytes.chopped(20)).isNull());
        QTemporaryDir directory;
        const auto path = directory.filePath("invalid.zip");
        QVERIFY(writeZip(path, {{"file.txt", "unrelated"}}));
        QVERIFY(!jp2ArchivePageCount(path));
        QVERIFY(writeZip(path, {{"bad.jp2", "not a JPEG 2000 image"}}));
        QVERIFY(!jp2ArchivePageCount(path));
        QVERIFY(!readImagePage(path, 1));
    }

    void allocationLimit()
    {
        QImage large(1024, 1024, QImage::Format_RGB32);
        large.fill(Qt::green);
        auto bytes = encoded(large);
        QVERIFY(!bytes.isEmpty());
        const auto limit = QImageReader::allocationLimit();
        const auto restore = qScopeGuard([limit] { QImageReader::setAllocationLimit(limit); });
        QImageReader::setAllocationLimit(1);
        QVERIFY(QImage::fromData(bytes).isNull());
        QBuffer input(&bytes);
        QVERIFY(input.open(QIODevice::ReadOnly));
        QImageReader thumbnail(&input);
        QCOMPARE(thumbnail.size(), large.size());
        thumbnail.setScaledSize({128, 128});
        QCOMPARE(thumbnail.read().size(), QSize(128, 128));
    }

    void archive()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QImage first(321, 211, QImage::Format_RGBX8888), last(255, 701, QImage::Format_RGBX8888);
        first.fill(Qt::red);
        last.fill(Qt::blue);
        const auto path = directory.filePath("book scans.ZIP");
        QVERIFY(writeZip(path, {{"book/page10.jp2", encoded(last)}, {"book/page2.JP2", encoded(first)},
                                {"__MACOSX/._page2.JP2", "irrelevant"}, {"notes.txt", "test"}}));
        QCOMPARE(jp2ArchivePageCount(path).value_or(0), 2);
        QCOMPARE(readImagePage(path, 1).value_or(QImage{}), first);
        QCOMPARE(readImagePage(path, 2).value_or(QImage{}), last);
        QVERIFY(!jp2ArchivePage(path, 0));
        QVERIFY(!jp2ArchivePage(path, 3));

        core::OcrDocument document;
        document.sourcePath = path;
        document.totalPages = 2;
        DocumentProcessor processor(nullptr, &document);
        processor.setEngine(std::make_unique<ColorReader>());
        QSignalSpy opened(&processor, &DocumentProcessor::documentOpened);
        QSignalSpy failed(&processor, &DocumentProcessor::failed);
        QSignalSpy thumbnails(&processor, &DocumentProcessor::thumbnailReady);
        QImage shown;
        connect(&processor, &DocumentProcessor::pageRendered, this,
                [&](int, const QString &file) { shown = QImage(file); });
        processor.openDocument(path);
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first().first().toInt(), 2);
        processor.startThumbnails(2);
        processor.renderDocumentPage(2);
        QCOMPARE(shown, last);
        processor.renderDocumentPage(1);
        QCOMPARE(shown, first);
        QTRY_COMPARE(thumbnails.size(), 2);
        QCOMPARE(thumbnails.at(0).at(1).value<QImage>().size(), first.size().scaled(160, 160, Qt::KeepAspectRatio));
        QCOMPARE(thumbnails.at(1).at(1).value<QImage>().pixelColor(1, 1), QColor(Qt::blue));

        connect(&processor, &DocumentProcessor::batchPageRecognized, this,
                [&](core::OcrPage page, QSize size) {
                    QCOMPARE(size, page.number == 1 ? first.size() : last.size());
                    document.replacePage(std::move(page));
                });
        QSignalSpy finished(&processor, &DocumentProcessor::batchFinished);
        processor.recognizePages({{1, "eng", {}}, {2, "eng", {}}});
        QTRY_VERIFY(!finished.isEmpty() || !failed.isEmpty());
        if (!failed.isEmpty()) QFAIL(qPrintable(failed.first().first().toString()));
        QCOMPARE(document.wordCount(), 2);
        QCOMPARE(document.page(1)->words.first().text, "#ff0000");
        QCOMPARE(document.page(2)->words.first().text, "#0000ff");

        QString error;
        const auto portable = directory.filePath("book.yagfproj");
        document.materializePageSources();
        QVERIFY2(core::ProjectFile::savePortable(portable, document, &error), qPrintable(error));
        QVERIFY(QFile::remove(path));
        core::OcrDocument reopened;
        QVERIFY2(core::ProjectFile::loadPortable(portable, &reopened, &error), qPrintable(error));
        QCOMPARE(reopened.plainText(), document.plainText());
        QCOMPARE(reopened.sourceForPage(1).path, reopened.sourcePath);
        QCOMPARE(reopened.sourceForPage(2).path, reopened.sourcePath);
        QCOMPARE(reopened.sourceForPage(2).page, 2);
        const auto out = directory.filePath("copy.jp2");
        const std::atomic_bool cancelled{false};
        const auto exported = writeScanPage(reopened, 2, out, "JP2", cancelled);
        QVERIFY2(exported.status == ExportResult::Status::Success, qPrintable(exported.error));
        QCOMPARE(QImage(out), last);

        // After removing the first page, logical page one still refers to
        // the second member of the archive.
        reopened.pages.clear();
        reopened.pageSources.removeFirst();
        reopened.totalPages = 1;
        QCOMPARE(readExportPage(reopened, 1, directory, cancelled).value_or(QImage{}), last);
    }
};

QTEST_GUILESS_MAIN(Jp2Tests)
#include "jp2_tests.moc"
