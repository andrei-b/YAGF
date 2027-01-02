#include "exportpage.h"
#include "documentprocessor.h"
#include "imageprocessor.h"
#include "pdfexporter.h"
#include "mathocrengine.h"
#include "pagesymbols.h"
#include "recognitionrecorder.h"
#include "formulasamples.h"
#include "smartblocks.h"
#include "projectfile.h"
#include "remoteocrengine.h"
#include "scientificbookexporter.h"
#include "tesseractengine.h"
#include "wordeditor.h"

#include <QFile>
#include <QPainter>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

using namespace yagf;

namespace {
core::OcrDocument referenceBook()
{
    core::OcrDocument book;
    book.sourcePath = QStringLiteral(MATH_FIXTURE_DIR "/equations.pdf");
    book.totalPages = 8;
    book.rendering.dpi = 300;
    return book;
}

QRect inkBounds(const QImage &image)
{
    QRect bounds;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
            if (qGray(image.pixel(x, y)) < 100) bounds |= QRect(x, y, 1, 1);
    return bounds;
}

// Poppler can shift an antialiased edge slightly when rendering an exported scan.
// Count ink pixels in one image with no nearby ink in the other.
double unmatchedInk(const QImage &from, const QImage &to)
{
    int ink = 0, missed = 0;
    for (int y = 0; y < from.height(); ++y) {
        for (int x = 0; x < from.width(); ++x) {
            if (qGray(from.pixel(x, y)) >= 100) continue;
            ++ink;
            const auto nearby = QRect(x-2, y-2, 5, 5).intersected(to.rect());
            bool found = false;
            for (int j = nearby.top(); !found && j <= nearby.bottom(); ++j)
                for (int i = nearby.left(); !found && i <= nearby.right(); ++i)
                    found = qGray(to.pixel(i, j)) < 150;
            if (!found) ++missed;
        }
    }
    return ink ? double(missed)/ink : 1.0;
}
}

class MathRecognitionTests : public QObject {
    Q_OBJECT
    QTemporaryDir temporary;
    QStringList references;
    QList<QImage> scans;

private slots:
    void initTestCase()
    {
        QVERIFY(temporary.isValid());
        if (QStandardPaths::findExecutable("pdftoppm").isEmpty()) QSKIP("Requires pdftoppm");
        QFile tex(QStringLiteral(MATH_FIXTURE_DIR "/equations.tex"));
        QVERIFY(tex.open(QIODevice::ReadOnly));
        // The typesetter input is also the ground truth.
        for (const auto &line : tex.readAll().split('\n'))
            if (line.startsWith("\\sample{") && line.endsWith('}'))
                references.append(QString::fromUtf8(line.mid(8, line.size()-9)));
        const auto book = referenceBook();
        QCOMPARE(references.size(), book.totalPages);
        for (int page = 1; page <= book.totalPages; ++page) {
            auto image = processing::readExportPage(book, page, temporary, false);
            QVERIFY2(image, qPrintable(image ? QString() : image.error().error));
            QVERIFY(!inkBounds(*image).isEmpty());
            scans.append(std::move(*image));
        }
    }

    void uniMERNetKeepsCompletedFormulas_data()
    {
        QTest::addColumn<bool>("explicitBoxes");
        QTest::newRow("selected crops") << true;
        QTest::newRow("page detection") << false;
    }

    void uniMERNetKeepsCompletedFormulas()
    {
        QFETCH(bool, explicitBoxes);
        QFile runner(temporary.filePath("formula-test-runner"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write("#!/bin/sh\n"
                     "case \"$1\" in */unimernet_ocr.py) ;; *) exit 1 ;; esac\n"
                     "test -s \"$2\" || exit 1\n");
        if (explicitBoxes) runner.write("test -s \"$3\" || exit 1\n");
        runner.write("echo '[{\"box\":[1,2,20,10],\"text\":\"x_{i}\",\"label\":\"embedding\"},"
                     "{\"box\":[40,2,20,10],\"text\":\"y^{\",\"label\":\"isolated\"}]'\n");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto original = qgetenv("YAGF_UNIMERNET_PYTHON");
        const auto restore = qScopeGuard([&] {
            if (original.isNull()) qunsetenv("YAGF_UNIMERNET_PYTHON");
            else qputenv("YAGF_UNIMERNET_PYTHON", original);
        });
        qputenv("YAGF_UNIMERNET_PYTHON", QFile::encodeName(runner.fileName()));
        processing::MathOcrEngine engine;
        QImage input(80, 20, QImage::Format_Grayscale8);
        input.fill(Qt::white);
        QStringList warnings;
        QVector<QRect> boxes;
        if (explicitBoxes) boxes = {QRect(1, 2, 20, 10), QRect(40, 2, 20, 10)};
        auto page = engine.recognizeBoxes(input, {}, {}, boxes, &warnings);
        QVERIFY2(page, qPrintable(page ? QString() : page.error().message));
        QCOMPARE(warnings.size(), 1);
        QCOMPARE(page->words.size(), 1);
        const auto &word = page->words.front();
        QCOMPARE(word.bounds, QRect(1, 2, 20, 10));
        QCOMPARE(word.text, QString("x_{i}"));
        QCOMPARE(word.readingEngine, QString("unimernet"));
        QCOMPARE(page->recognitionEvidence.front().provenance.model, QString("UniMERNet"));
    }

    void correctedFormulaSamplesStayLocal()
    {
        const auto folder=temporary.filePath("corrections");
        QVERIFY(!processing::saveFormulaSample(folder,{},"x","test"));
        QVERIFY(!processing::saveFormulaSample(folder,scans[0],"","test"));
        auto first=processing::saveFormulaSample(folder,scans[0],"x=3","test");
        QVERIFY2(first, qPrintable(first ? QString() : first.error()));
        auto second=processing::saveFormulaSample(folder,scans[0],"x=4","test");
        QVERIFY(second);
        QCOMPARE(*first,*second);
        QFile input(*first);
        QVERIFY(input.open(QIODevice::ReadOnly));
        const auto sample=QJsonDocument::fromJson(input.readAll()).object();
        QCOMPARE(sample["text"].toString(),"x=4");
        QVERIFY(sample["verified"].toBool());
        const auto png=QByteArray::fromBase64(sample["png_base64"].toString().toLatin1());
        QCOMPARE(QImage::fromData(png).size(),scans[0].size());
    }

    void fastImrUsesIndependentBookPairsOnce()
    {
        const auto oldPython = qgetenv("YAGF_FASTIMR_PYTHON");
        const auto oldProfiles = qgetenv("YAGF_FASTIMR_BOOK_DIR");
        const auto restore = qScopeGuard([&] {
            if (oldPython.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON", oldPython);
            if (oldProfiles.isNull()) qunsetenv("YAGF_FASTIMR_BOOK_DIR");
            else qputenv("YAGF_FASTIMR_BOOK_DIR", oldProfiles);
        });
        QFile runner(temporary.filePath("book-reader"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write("#!/bin/sh\n"
                     "case \" $* \" in\n"
                     "  *' --book-source test-source --book-page 2 --book-source-page 12 '*) ;;\n"
                     "  *) exit 3 ;;\n"
                     "esac\n"
                     "while [ \"$#\" -gt 1 ]; do\n"
                     "    if [ \"$1\" = \"--book-pairs\" ]; then\n"
                     "        grep -Fq '\"0\":\"S^3\"' \"$2\" || exit 2\n"
                     "        echo '[{\"box\":[10,10,23,20],\"text\":\"S^{3}\",\"confidence\":0.62,"
                     "\"review_confidence\":0.87,\"mode\":\"inline-book\"}]'\n"
                     "        exit 0\n"
                     "    fi\n"
                     "    shift\n"
                     "done\n"
                     "exit 1\n");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON", QFile::encodeName(runner.fileName()));
        qputenv("YAGF_FASTIMR_BOOK_DIR", QFile::encodeName(temporary.path()));
        QImage scan(48, 40, QImage::Format_Grayscale8);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        ink.fillRect(10,14,15,16,Qt::black);
        ink.fillRect(27,10,6,10,Qt::black);
        ink.end();
        const QRect bounds(10,10,23,20);
        core::OcrWord word;
        word.layoutBlock = word.reviewed = true;
        word.bounds = bounds;
        word.text = word.originalText = "S^{3}";
        auto dictionary = std::make_shared<processing::BookSubscripts>();
        processing::learnReviewedPairs(*dictionary, 1, scan, {word});
        QCOMPARE(dictionary->powers.size(), 1);
        processing::OcrOptions settings;
        settings.pageNumber = 2;
        settings.history = std::make_shared<processing::RecognitionRecorder>("test-source", QJsonObject{}, 12);
        settings.inlineBook = dictionary;
        processing::MathOcrEngine engine(processing::MathOcrEngine::Backend::FastIMRInline);
        auto result = engine.recognizeBoxes(scan, settings, {}, {bounds});
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(result->words.size(), 1);
        QCOMPARE(result->words.first().readingEngine, "fastimr-book");
        QCOMPARE(result->words.first().confidence, 62.);
        QCOMPARE(result->words.first().reviewConfidence(), 87.);
        processing::refinePageSymbols(*result, scan, {}, dictionary.get());
        QCOMPARE(dictionary->powers.size(), 1);
    }

    void installedBookProfileRequiresMatchingSource()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto previous = QProcessEnvironment::systemEnvironment();
        const auto restore = qScopeGuard([&] {
            for (const auto *name : {"XDG_DATA_HOME", "YAGF_FASTIMR_PYTHON", "YAGF_FASTIMR_BOOK_DIR"}) {
                if (previous.contains(name)) qputenv(name, previous.value(name).toLocal8Bit());
                else qunsetenv(name);
            }
        });
        qputenv("XDG_DATA_HOME", QFile::encodeName(home.path()));
        qunsetenv("YAGF_FASTIMR_BOOK_DIR");
        const auto folder = home.filePath("yagf2/fastimr-books");
        QVERIFY(QDir().mkpath(folder));
        const QString fingerprint(64, 'a');
        QFile profile(QDir(folder).filePath(fingerprint + ".json"));
        QVERIFY(profile.open(QIODevice::WriteOnly));
        profile.close();
        QFile runner(home.filePath("reader"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write(R"SH(#!/bin/sh
mode=inline
case " $* " in
    *" --book-source "*)
        [ "$YAGF_FASTIMR_BOOK_DIR" = "$XDG_DATA_HOME/yagf2/fastimr-books" ] || exit 3
        mode=inline-book ;;
    *) [ -z "$YAGF_FASTIMR_BOOK_DIR" ] || exit 4 ;;
esac
power=2
[ "$mode" = inline-book ] && power=3
case " $* " in
    *" --inline "*) ;;
    *) mode=display ;;
esac
printf '[{"box":[10,10,23,20],"text":"S^{%d}","confidence":0.95,"mode":"%s"}]\n' "$power" "$mode"
)SH");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON", QFile::encodeName(runner.fileName()));
        processing::MathOcrEngine engine(processing::MathOcrEngine::Backend::FastIMRInline);
        QImage scan(48, 40, QImage::Format_Grayscale8);
        scan.fill(Qt::white);
        const auto check = [&](const QString &source, bool expected) {
            processing::OcrOptions settings;
            settings.pageNumber = 2;
            settings.history = std::make_shared<processing::RecognitionRecorder>(source, QJsonObject{});
            auto result = engine.recognizeBoxes(scan, settings, {}, {QRect(10,10,23,20)});
            QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
            QCOMPARE(result->words.size(), 1);
            QCOMPARE(result->words.first().readingEngine == "fastimr-book", expected);
        };
        check(fingerprint, true);
        QVERIFY(!qEnvironmentVariableIsSet("YAGF_FASTIMR_BOOK_DIR"));
        check(QString(64, 'b'), false);
        QFile collection(QDir(folder).filePath("images-test.json"));
        QVERIFY(collection.open(QIODevice::WriteOnly));
        collection.write("{\"version\":2,\"images\":[\"" + QByteArray(64, 'b') + "\"]}");
        collection.close();
        check(QString(64, 'b'), true);
        check(QString(64, 'c'), false);
        processing::MathOcrEngine standalone(processing::MathOcrEngine::Backend::FastIMR);
        using Pass = processing::MathOcrEngine::Pass;
        const auto checkStandalone = [&](Pass pass, bool expected) {
            processing::OcrOptions settings;
            settings.pageNumber = 2;
            settings.history = std::make_shared<processing::RecognitionRecorder>(QString(64, 'b'), QJsonObject{});
            auto result = standalone.recognizeBoxes(scan, settings, {}, {QRect(10,10,23,20)},
                                                     nullptr, 10000, {}, pass);
            QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
            QCOMPARE(result->words.size(), 1);
            QCOMPARE(result->words.first().text, expected ? QStringLiteral("S^{3}") : QStringLiteral("S^{2}"));
        };
        checkStandalone(Pass::Full, true);
        checkStandalone(Pass::DisplayScan, true);
        qputenv("YAGF_FASTIMR_BOOK_DIR", "");
        check(fingerprint, false);
        check(QString(64, 'b'), false);
        checkStandalone(Pass::DisplayScan, false);
    }

    void sourceDetailFollowsPageRotationAndDeskew()
    {
        const auto book = referenceBook();
        const auto &original = scans.first();
        for (const int turns : {0, 1}) {
            core::PreprocessSettings settings;
            settings.deskewDegrees = turns ? -.65 : 1.9;
            settings.quarterTurns = turns;
            const auto page = processing::ImageProcessor::apply(original, settings);
            QVERIFY(page);
            const auto geometry = processing::ImageProcessor::coordinatePipeline(
                original.size(), settings, turns ? 0 : book.rendering.dpi);
            QVERIFY(geometry);
            processing::OcrOptions options;
            options.historyCoordinates = *geometry;
            processing::prepareInlineDetail(options, *page, book.sourcePath, 1, settings);
            QVERIFY(options.inlineDetail);
            QCOMPARE(options.inlineOriginal.size(), page->size());
            const auto detail = options.inlineDetail({});
            QCOMPARE(detail.size(), page->size()*2);
            QCOMPARE(options.inlineDetail({}).cacheKey(), detail.cacheKey());
            auto small = detail.scaled(page->size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            QVERIFY(unmatchedInk(small, *page) < .02);
            QVERIFY(unmatchedInk(*page, small) < .02);
        }
    }

    void sourceDetailRequiresMatchingGeometryAndUnmodifiedInk()
    {
        const auto book = referenceBook();
        const auto &original = scans.first();
        core::PreprocessSettings settings;
        settings.deskewDegrees = 1.3;
        const auto page = processing::ImageProcessor::apply(original, settings);
        const auto geometry = processing::ImageProcessor::coordinatePipeline(original.size(), settings);
        QVERIFY(page && geometry);
        processing::OcrOptions options;
        processing::prepareInlineDetail(options, *page, book.sourcePath, 1, settings);
        QVERIFY(!options.inlineDetail);
        options.historyCoordinates = *geometry;
        settings.denoise = true;
        processing::prepareInlineDetail(options, *page, book.sourcePath, 1, settings);
        QVERIFY(!options.inlineDetail);
        settings.denoise = false;
        settings.deskewDegrees *= -1.;
        processing::prepareInlineDetail(options, *page, book.sourcePath, 1, settings);
        QVERIFY(!options.inlineDetail);
    }

    void inlineDetailIsClippedAndKeepsMaskedInkOut()
    {
        const auto oldPython=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (oldPython.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",oldPython);
        });
        QFile runner(temporary.filePath("detail-reader"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write("#!/bin/sh\n"
                     "while [ \"$#\" -gt 1 ]; do\n"
                     "  if [ \"$1\" = \"--masks\" ]; then\n"
                     "    grep -Fq '\"0\":[[10,0,18,16]]' \"$2\" || exit 3\n"
                     "    grep -Fq '\"1\":[[0,0,2,16]]' \"$2\" || exit 4\n"
                     "  fi\n"
                     "  if [ \"$1\" = \"--detail\" ]; then\n"
                     "    cp \"$2/detail-0.png\" \"$0.png\" || exit 2\n"
                     "    if [ -f \"$2/detail-1.png\" ]; then\n"
                     "      cp \"$2/detail-1.png\" \"$0-1.png\" || exit 2\n"
                     "      echo '[{\"box\":[4,3,18,16],\"text\":\"x^{2}\",\"confidence\":0.96,\"mode\":\"expression\"},"
                     "{\"box\":[12,3,18,16],\"text\":\"y^{2}\",\"confidence\":0.95,\"mode\":\"expression\"}]'\n"
                     "      exit 0\n"
                     "    fi\n"
                     "    echo '[{\"box\":[4,3,18,16],\"text\":\"x^{2}\",\"confidence\":0.96,\"mode\":\"expression\"}]'\n"
                     "    exit 0\n"
                     "  fi\n"
                     "  shift\n"
                     "done\nexit 1\n");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(runner.fileName()));
        processing::MathOcrEngine engine(processing::MathOcrEngine::Backend::FastIMRInline);
        QImage scan(30,25,QImage::Format_Grayscale8);
        scan.fill(Qt::black);
        processing::OcrOptions settings;
        settings.inlineOriginal=scan;
        settings.inlineDetail=[](std::stop_token) {
            QImage source(60,50,QImage::Format_Grayscale8);
            source.fill(qRgb(75,75,75));
            return source;
        };
        scan.setPixelColor(5,6,Qt::white);
        const QRect bounds(4,3,18,16);
        auto result=engine.recognizeBoxes(scan,settings,{},{bounds});
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QCOMPARE(result->words.first().bounds,bounds);
        const QImage crop(runner.fileName()+".png");
        QCOMPARE(crop.size(),bounds.size()*2);
        QCOMPARE(crop.pixelColor(2,6),QColor(Qt::white));
        QCOMPARE(crop.pixelColor(3,7),QColor(Qt::white));
        QCOMPARE(crop.pixelColor(4,7).red(),75);
        const QRect right(12,3,18,16);
        const QHash<QRect,QRegion> masks{{bounds,QRect(4,3,10,16)},{right,QRect(14,3,16,16)}};
        result=engine.recognizeBoxes(scan,settings,{},{bounds,right},nullptr,30000,masks);
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QCOMPARE(result->words.size(),2);
        QCOMPARE(engine.lastStructuredOutput()["crop_exclusions"].toObject().size(),2);
        const QImage a(runner.fileName()+".png"), b(runner.fileName()+"-1.png");
        QCOMPARE(a.pixelColor(19,5).red(),75);
        QCOMPARE(a.pixelColor(20,5),QColor(Qt::white));
        QCOMPARE(b.pixelColor(3,5),QColor(Qt::white));
        QCOMPARE(b.pixelColor(4,5).red(),75);
    }

    void fastImrReadsInlineScripts()
    {
        if (processing::MathOcrEngine::fastImrPythonPath().isEmpty()) QSKIP("Requires FastIMR");
        processing::MathOcrEngine engine(processing::MathOcrEngine::Backend::FastIMRInline);
        QImage crop(QStringLiteral(MATH_FIXTURE_DIR "/fastimr-inline.png"));
        QVERIFY(!crop.isNull());
        const auto result=engine.recognizeResult(crop,{},{});
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QCOMPARE(result->provenance.model,processing::MathOcrEngine::fastImrName()+" (inline)");
        QCOMPARE(result->modelVersion,result->structuredOutput["model_version"].toString());
        QCOMPARE(result->formulas.size(),1);
        QCOMPARE(result->formulas.first().latex,"x^{2}");
        QCOMPARE(result->structuredOutput["results"].toArray().first().toObject()["mode"].toString(),"inline");
        QImage arrow(QStringLiteral(MATH_FIXTURE_DIR "/fastimr-arrow.png"));
        QVERIFY(!arrow.isNull());
        const auto relation=engine.recognizeResult(arrow,{},{});
        QVERIFY2(relation,qPrintable(relation ? QString() : relation.error().message));
        QCOMPARE(relation->formulas.size(),1);
        QCOMPARE(relation->formulas.first().latex,R"(A\longrightarrow B)");
        if (result->modelVersion!="0.5.0")
            QCOMPARE(relation->structuredOutput["results"].toArray().first().toObject()["mode"].toString(),"expression");
    }

    void fastImrExpressionRetainsBlackboardBoldInBothReaders()
    {
        if (processing::MathOcrEngine::fastImrPythonPath().isEmpty()) QSKIP("Requires FastIMR 0.5.1");
        const QImage crop(QStringLiteral(MATH_FIXTURE_DIR "/fastimr-blackboard.png"));
        QVERIFY(!crop.isNull());
        using Engine = processing::MathOcrEngine;
        for (auto backend : {Engine::Backend::FastIMRInline, Engine::Backend::FastIMR}) {
            Engine engine(backend);
            processing::OcrOptions options;
            options.history = std::make_shared<processing::RecognitionRecorder>("", QJsonObject{});
            const auto page=engine.recognizeBoxes(crop,options,{},{crop.rect()});
            QVERIFY2(page,qPrintable(page ? QString() : page.error().message));
            const auto &evidence=page->recognitionEvidence.first();
            if (evidence.modelVersion=="0.5.0") QSKIP("Expression mode requires FastIMR 0.5.1");
            QVERIFY(!evidence.modelVersion.isEmpty());
            QCOMPARE(Engine::fastImrName(),"FastIMR "+evidence.modelVersion);
            QCOMPARE(page->recognitionHistory.runs.first().version,evidence.modelVersion);
            QCOMPARE(page->recognitionHistory.runs.first().model,evidence.provenance.model);
            QCOMPARE(evidence.structuredOutput["results"].toArray().first().toObject()["mode"].toString(),"expression");
            QCOMPARE(page->words.size(),1);
            QCOMPARE(page->words.first().text,R"(F=\mathbb{L}Y)");
        }
    }

    void fastImrReadsMixedCrops()
    {
        if (processing::MathOcrEngine::fastImrPythonPath().isEmpty()) QSKIP("Requires FastIMR 0.5");
        processing::MathOcrEngine engine(processing::MathOcrEngine::Backend::FastIMR);
        auto crops = scans;
        QStringList expected = references;
        for (auto &text : expected) text.remove(' ');
        for (const auto &name : {"nested", "matrix", "aligned", "scientific"}) {
            QImage crop(QStringLiteral(MATH_FIXTURE_DIR "/fastimr-%1.png").arg(name));
            QVERIFY(!crop.isNull());
            crops.append(crop);
        }
        expected << R"(\sqrt{\frac{x+2}{y-1}})" << R"(\begin{pmatrix}1&2\\3&4\end{pmatrix})"
                 << R"(\begin{aligned}x&=\frac{a}{b}\\y&=\sqrt{t}\end{aligned})"
                 << R"((\alpha\ltimesE)\wedgeX\cong\alpha\ltimes(E\wedgeX))";
        // Keep a blank crop between valid readings and finish with a line.
        crops.append(scans.first());
        expected.append(expected.first());
        int width=0, height=scans.first().height();
        for (const auto &crop : crops) {
            width=qMax(width,crop.width());
            height+=crop.height();
        }
        QImage strip(width,height,QImage::Format_RGB32);
        strip.fill(Qt::white);
        QPainter painter(&strip);
        QList<QRect> boxes;
        int y=0;
        for (const auto &crop : crops) {
            boxes.append(crop.rect().translated(0,y));
            painter.drawImage(0,y,crop);
            y+=crop.height();
        }
        painter.end();
        auto requested=boxes;
        requested.insert(1,QRect(0,y,width,scans.first().height()));
        QStringList warnings;
        const auto page=processing::recognizeFormulaBoxes(&engine,strip,{}, {},requested,&warnings);
        QVERIFY2(page, qPrintable(page ? QString() : page.error().message));
        QCOMPARE(page->words.size(),expected.size());
        QCOMPARE(warnings.size(),1);
        QCOMPARE(page->engineId,"fastimr");
        QCOMPARE(page->recognitionEvidence.size(),1);
        const auto &evidence=page->recognitionEvidence.first();
        QCOMPARE(evidence.provenance.model,processing::MathOcrEngine::fastImrName());
        const auto results=evidence.structuredOutput["results"].toArray();
        QCOMPARE(results.size(),requested.size());
        QCOMPARE(results.first().toObject()["mode"].toString(),"line");
        QCOMPARE(results[6].toObject()["mode"].toString(),"display");
        QCOMPARE(results[results.size()-3].toObject()["mode"].toString(),"multiline");
        QCOMPARE(results[results.size()-2].toObject()["mode"].toString(),"scientific");
        for (int i=0; i<expected.size(); ++i) {
            const auto &word=page->words[i];
            QCOMPARE(word.bounds,boxes[i]);
            QCOMPARE(QString(word.text).remove(' '),expected[i]);
            QCOMPARE(word.readingEngine,"fastimr");
            QVERIFY(word.geometryInferred && word.confidence>=80 && word.confidence<=100);
        }
        auto single=engine.recognizeResult(scans[3],{}, {});
        QVERIFY(single);
        QCOMPARE(single->formulas.size(),1);
        QCOMPARE(single->formulas.first().latex,"x^{2}+1=10");
        const core::ImageRegion region{"line",scans[4].rect(),{},false,"math"};
        auto block=processing::recognizeSmartBlocks(scans[4],{}, {region},false,{},false,
                                                    nullptr,nullptr,nullptr,&engine,false,true);
        QVERIFY2(block,qPrintable(block ? QString() : block.error().message));
        QCOMPARE(block->words.size(),1);
        QCOMPARE(block->words.first().readingEngine,"fastimr");
        QCOMPARE(block->words.first().text,"a_{1}+a_{2}=7");
    }

    void localOcr_data()
    {
        QTest::addColumn<int>("page");
        QTest::addColumn<QStringList>("otherReadings");
        QTest::addColumn<bool>("knownLimitation");
        QTest::newRow("addition") << 1 << QStringList{} << false;
        QTest::newRow("minus") << 2 << QStringList{"19−7=12"} << true;
        QTest::newRow("inequality") << 3 << QStringList{} << false;
        QTest::newRow("exponent") << 4 << QStringList{"x²+1=10", "x^2+1=10"} << true;
        QTest::newRow("subscripts") << 5 << QStringList{"a₁+a₂=7", "a_1+a_2=7"} << true;
        QTest::newRow("stacked-fractions") << 6 << QStringList{"1/2+1/4=3/4"} << true;
        QTest::newRow("radical") << 7 << QStringList{"sqrt(x+1)=3", "√(x+1)=3"} << true;
        QTest::newRow("summation") << 8 << QStringList{} << true;
    }

    void localOcr()
    {
        QFETCH(int, page);
        QFETCH(QStringList, otherReadings);
        QFETCH(bool, knownLimitation);
        if (QStandardPaths::findExecutable("tesseract").isEmpty()) QSKIP("Requires Tesseract");
        QProcess models;
        models.start("tesseract", {"--list-langs"});
        QVERIFY(models.waitForFinished());
        QCOMPARE(models.exitCode(), 0);
        if (!models.readAllStandardOutput().split('\n').contains("eng")) QSKIP("Requires the English model");
        processing::TesseractEngine engine;
        const auto recognized = engine.recognize(scans[page-1], {.language="eng", .pageNumber=page}, {});
        QVERIFY2(recognized, qPrintable(recognized ? QString() : recognized.error().message));
        core::OcrDocument result;
        result.pages = {*recognized};
        const QString actual = result.plainText().simplified().remove(' ');
        const QString expected = QString(references.at(page-1)).remove(' ');
        const bool match = actual == expected || otherReadings.contains(actual);
        const QString diagnostic = QString("Page %1: expected %2, read [%3]").arg(page).arg(expected, actual);
        if (knownLimitation && !match && !qEnvironmentVariableIntValue("YAGF_STRICT_MATH_OCR"))
            QEXPECT_FAIL("", qPrintable(diagnostic), Continue);
        QVERIFY2(match, qPrintable(diagnostic));
    }

    void localMathPage()
    {
        if (processing::MathOcrEngine::pythonPath().isEmpty()) QSKIP("Requires the local math OCR runtime");
        const QImage image(QStringLiteral(MATH_FIXTURE_DIR "/../../../examples/math-review/equations.png"));
        QVERIFY(!image.isNull());
        processing::MathOcrEngine engine;
        const auto page = engine.recognize(image, {.pageNumber = 3}, {});
        QVERIFY2(page, qPrintable(page ? QString() : page.error().message));
        QCOMPARE(page->words.size(), 2);
        QCOMPARE(page->words[0].text, QStringLiteral("x^{2}+1=10"));
        QCOMPARE(page->words[1].text, QStringLiteral(R"(\frac{1}{2}+\frac{1}{4}=\frac{3}{4})"));
        QVERIFY(page->words[0].bounds.bottom() < page->words[1].bounds.top());
        QCOMPARE(page->regions.size(), 2);
        for (const auto &region : page->regions) QCOMPARE(region.type, "equation");
    }

    void cyrillicAssignmentUsesTheSourcePixels()
    {
        if (processing::MathOcrEngine::pythonPath().isEmpty()) QSKIP("Requires the local math OCR runtime");
        const QImage image(QStringLiteral(MATH_FIXTURE_DIR "/cyrillic-assignment.png"));
        QVERIFY(!image.isNull());
        core::OcrPage raw;
        raw.id = "page-1"; raw.language = "rus"; raw.engineId = "tesseract";
        raw.width = raw.sourceWidth = image.width();
        raw.height = raw.sourceHeight = image.height();
        raw.words.append({1, 1, 1, 1, {2, 2, 66, 21}, "рз=2,", "рз=2,", 1});
        raw.rebuildHierarchy();
        const auto result = processing::recognizeSmartBlocks(image, {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(result->words.size(), 1);
        QVERIFY(result->words[0].layoutBlock);
        QCOMPARE(result->words[0].text, "p_{3}=2,");
        QCOMPARE(result->words[0].sourceWordIds, raw.words[0].sourceWordIds);
    }

    void mathInputPreparation()
    {
        const auto python = processing::MathOcrEngine::pythonPath();
        if (python.isEmpty()) QSKIP("Requires the local math OCR runtime");
        QProcess process;
        process.start(python, {QStringLiteral(MATH_FIXTURE_DIR "/../../test_math_ocr.py")});
        QVERIFY(process.waitForFinished(30000));
        QVERIFY2(process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
                 process.readAllStandardError().constData());
    }

    void russianTextAndMath()
    {
        QProcess models;
        models.start("tesseract", {"--list-langs"});
        if (!models.waitForFinished() || !models.readAllStandardOutput().split('\n').contains("rus"))
            QSKIP("Requires the Russian Tesseract model");
        const QImage image(QStringLiteral(MATH_FIXTURE_DIR "/../../../examples/math-review/russian-math.png"));
        QVERIFY(!image.isNull());
        const processing::OcrOptions options{.language = "rus", .pageNumber = 1};
        const auto split = processing::recognizeSmartBlocks(image, options, {}, true, {});
        QVERIFY2(split, qPrintable(split ? QString() : split.error().message));
        QStringList kinds;
        for (const auto &block : split->imageRegions) kinds.append(block.content);
        QCOMPARE(kinds, (QStringList{"text", "math", "mixed"}));
        QVERIFY(split->words.isEmpty());
        const auto &paragraph = split->imageRegions.first();
        QVERIFY(paragraph.autoDetected);
        const auto prose = processing::recognizeSmartBlocks(image, options, {paragraph}, false, {}, false);
        QVERIFY2(prose, qPrintable(prose ? QString() : prose.error().message));
        QCOMPARE(prose->words.size(), 6);
        for (const auto &word : prose->words) {
            QVERIFY(!word.layoutBlock);
            QVERIFY(paragraph.bounds.contains(word.bounds.center()));
        }
        core::OcrDocument book;
        book.sourcePath = "russian-math.png";
        book.replacePage(*split);
        core::OcrDocument loaded;
        QString error;
        QVERIFY2(core::OcrDocument::fromJson(book.toJson(), &loaded, &error), qPrintable(error));
        QCOMPARE(loaded.pages.first().imageRegions.last().content, "mixed");
        // Start as the Recognize button does, without any saved blocks or split step.
        core::OcrDocument fresh;
        fresh.sourcePath = QStringLiteral(MATH_FIXTURE_DIR "/../../../examples/math-review/russian-math.png");
        processing::DocumentProcessor processor(nullptr, &fresh);
        QSignalSpy success(&processor, &processing::DocumentProcessor::recognized);
        QSignalSpy failure(&processor, &processing::DocumentProcessor::failed);
        QSignalSpy warnings(&processor, &processing::DocumentProcessor::specialistWarning);
        processor.recognize(fresh.sourcePath, "rus", 1);
        QTRY_VERIFY_WITH_TIMEOUT(!success.isEmpty() || !failure.isEmpty(), 60000);
        QVERIFY2(failure.isEmpty(), qPrintable(failure.isEmpty() ? QString() : failure.first().first().toString()));
        const auto read = success.first().first().value<core::OcrPage>();
        QStringList automaticTypes;
        for (const auto &block : read.imageRegions) automaticTypes.append(block.content);
        QCOMPARE(automaticTypes, kinds);
        book.replacePage(read);
        if (processing::MathOcrEngine::pythonPath().isEmpty()) {
            QVERIFY(!warnings.isEmpty());
            QCOMPARE(read.engineId, "tesseract");
            QVERIFY(book.plainText().contains(QStringLiteral("Рассмотрим")));
            return;
        }
        QCOMPARE(book.plainText().simplified(),
            QStringLiteral(R"(Рассмотрим простой пример. Сначала запишем равенство. \frac{1}{2}+\frac{1}{4}=\frac{3}{4} Уравнение \(x^{2}+1=10\) имеет решение.)"));
        QVERIFY(std::ranges::any_of(read.regions, [](const auto &region) { return region.type == "equation"; }));
    }

    void liveSurya()
    {
        const auto endpoint = qEnvironmentVariable("YAGF_TEST_SURYA_URL");
        if (endpoint.isEmpty()) QSKIP("Set YAGF_TEST_SURYA_URL to test a running Surya model");
        processing::RemoteOcrEngine engine(QUrl(endpoint), qEnvironmentVariable("YAGF_OCR_TOKEN"),
                                            processing::RemoteOcrEngine::Provider::Surya);
        QStringList mismatches;
        for (int i = 0; i < scans.size(); ++i) {
            const auto page = engine.recognize(scans[i], {.language = "auto", .pageNumber = i + 1}, {});
            QVERIFY2(page, qPrintable(page ? QString() : page.error().message));
            core::OcrDocument result;
            result.pages = {*page};
            QString actual = result.plainText().simplified().remove(' ');
            if ((actual.startsWith("\\[") && actual.endsWith("\\]")) ||
                (actual.startsWith("\\(") && actual.endsWith("\\)")))
                actual = actual.mid(2, actual.size() - 4);
            const auto expected = QString(references[i]).remove(' ');
            if (actual != expected)
                mismatches.append(QString("Page %1: expected %2, read [%3]").arg(i + 1).arg(expected, actual));
        }
        QVERIFY2(mismatches.isEmpty(), qPrintable(mismatches.join('\n')));
    }

    void formattedMathWithoutTex()
    {
        const auto &scan = scans.first();
        core::OcrDocument book;
        book.sourcePath = temporary.filePath("source-equation.png");
        QVERIFY(scan.save(book.sourcePath));
        core::OcrPage page;
        page.width = page.sourceWidth = scan.width();
        page.height = page.sourceHeight = scan.height();
        const QString latex = references.first();
        page.words.append({1, 1, 1, 1, inkBounds(scan), latex, latex, 95});
        page.rebuildHierarchy();
        page.regions.first().type = "equation";
        book.replacePage(page);

        using Pdf = processing::PdfExporter;
        const auto path = temporary.filePath("scanned-equation-without-tex.pdf");
        const auto toolsPath = qgetenv("PATH");
        qputenv("PATH", QFile::encodeName(temporary.path()));
        const bool available = Pdf::hasPdfLatex();
        const auto result = Pdf::write(book, path, false, false, {}, Pdf::Mode::FormattedText, Pdf::FormulaStyle::Typeset);
        qputenv("PATH", toolsPath);
        QVERIFY(!available);
        QVERIFY2(result.status == processing::ExportResult::Status::Success, qPrintable(result.error));
        core::OcrDocument exported;
        exported.sourcePath = path;
        auto rendered = processing::readExportPage(exported, 1, temporary, false);
        QVERIFY2(rendered, qPrintable(rendered ? QString() : rendered.error().error));
        QVERIFY(unmatchedInk(scan, *rendered) < .01);
        QVERIFY(unmatchedInk(*rendered, scan) < .01);
        if (!QStandardPaths::findExecutable("pdftotext").isEmpty()) {
            QProcess extract;
            extract.start("pdftotext", {"-raw", path, "-"});
            QVERIFY(extract.waitForFinished());
            QCOMPARE(QString::fromUtf8(extract.readAllStandardOutput()).trimmed(), latex);
        }
    }

    void typesetEditedMath()
    {
        if (QStandardPaths::findExecutable("pdflatex").isEmpty() || QStandardPaths::findExecutable("pdftotext").isEmpty())
            QSKIP("Requires pdflatex and Poppler");
        core::OcrDocument book;
        book.sourcePath = temporary.filePath("formula-source.png");
        QImage scan(600, 300, QImage::Format_RGB32);
        scan.fill(Qt::white); // Any visible ink in the result must come from typesetting.
        QVERIFY(scan.save(book.sourcePath));
        core::OcrPage page;
        page.number = 1;
        page.width = page.sourceWidth = scan.width();
        page.height = page.sourceHeight = scan.height();
        const QString display = R"(\begin{pmatrix}x_1&\sqrt{2}\\1&\frac{1}{2}\end{pmatrix})";
        const QString inlineMath = R"(\(x^{3}+1=9\))";
        const QString prose = R"(For \(x=2\), the value is \(x^3=8\).)";
        const QStringList readings{display, inlineMath, prose};
        const QList<QRect> boxes{{40,30,180,80}, {100,145,110,28}, {18,210,480,35}};
        for (int i = 0; i < readings.size(); ++i) {
            core::OcrWord word{1, i+1, 1, 1, boxes[i], "old", readings[i], 90};
            word.layoutBlock = true;
            page.words.append(word);
        }
        page.rebuildHierarchy();
        page.regions[0].type = "equation";
        book.replacePage(page);
        using Pdf = processing::PdfExporter;
        const auto name = temporary.filePath("typeset.pdf");
        const auto written = Pdf::write(book, name, false, false, {}, Pdf::Mode::FormattedText, Pdf::FormulaStyle::Typeset);
        QVERIFY2(written.status == processing::ExportResult::Status::Success, qPrintable(written.error));
        QProcess extract;
        extract.start("pdftotext", {"-raw", name, "-"});
        QVERIFY(extract.waitForFinished());
        QCOMPARE(QString::fromUtf8(extract.readAllStandardOutput()).simplified(), readings.join(' '));
        if (!QStandardPaths::findExecutable("pdffonts").isEmpty()) {
            QProcess fonts;
            fonts.start("pdffonts", {name});
            QVERIFY(fonts.waitForFinished());
            QVERIFY(fonts.readAllStandardOutput().contains("CMMI")); // Native Computer Modern math font.
        }
        auto rendered = book;
        rendered.sourcePath = name;
        auto img = processing::readExportPage(rendered, 1, temporary, false);
        QVERIFY(img);
        for (const auto &box : boxes) QVERIFY(!inkBounds(img->copy(box)).isEmpty());
        QFile previous(name);
        QVERIFY(previous.open(QIODevice::ReadOnly));
        const auto saved = previous.readAll();
        previous.close();
        book.pages[0].words[0].text = R"(\unknownformat{x})";
        const auto failed = Pdf::write(book, name, false, false, {}, Pdf::Mode::FormattedText, Pdf::FormulaStyle::Typeset);
        QCOMPARE(failed.status, processing::ExportResult::Status::Error);
        QVERIFY(failed.error.contains("page 1") && failed.error.contains("unknownformat"));
        QVERIFY(previous.open(QIODevice::ReadOnly));
        QCOMPARE(previous.readAll(), saved);

        // The default formatted export can preserve even an unsupported formula.
        // With a blank source, both display and inline formula crops must stay blank.
        const auto scanned = temporary.filePath("scanned-formulas.pdf");
        const auto kept = Pdf::write(book, scanned, false, false, {}, Pdf::Mode::FormattedText);
        QVERIFY2(kept.status == processing::ExportResult::Status::Success, qPrintable(kept.error));
        rendered.sourcePath = scanned;
        img = processing::readExportPage(rendered, 1, temporary, false);
        QVERIFY(img);
        for (const auto &box : boxes) QVERIFY(inkBounds(img->copy(box)).isEmpty());
        extract.start("pdftotext", {"-raw", scanned, "-"});
        QVERIFY(extract.waitForFinished());
        QCOMPARE(QString::fromUtf8(extract.readAllStandardOutput()).simplified(),
                 QStringList({book.pages[0].words[0].text, inlineMath, prose}).join(' '));
    }

    void reviewedExports()
    {
        // Exercise the normal review operation independently of installed OCR models.
        auto book = referenceBook();
        QStringList expected;
        for (int i = 0; i < scans.size(); ++i) {
            core::OcrPage page;
            page.number = i+1;
            page.renderDpi = 300;
            page.width = page.sourceWidth = scans[i].width();
            page.height = page.sourceHeight = scans[i].height();
            const QString baseline = "unreadable";
            const QString latex = "\\[" + references[i] + "\\]";
            page.words.append({page.number, 1, 1, 1, inkBounds(scans[i]), baseline, baseline, 35});
            page.rebuildHierarchy();
            page.words[0].alternative = {"surya-remote", latex, {baseline}, true};
            // Correct a wrong operator in the proposed reading on the subtraction page.
            if (i == 1) page.words[0].alternative.text.replace('-', '+');
            auto accepted = core::WordEditor::acceptSpecialist(page, 0, latex);
            QVERIFY2(accepted, qPrintable(accepted ? QString() : accepted.error()));
            QCOMPARE(accepted->regions.first().type, "equation");
            QCOMPARE(accepted->words.first().readingEngine, i == 1 ? "" : "surya-remote");
            book.replacePage(std::move(*accepted));
            expected.append(latex);
        }
        const auto path = temporary.filePath("reviewed.yagf.json");
        QString error;
        QVERIFY2(core::ProjectFile::save(path, book, &error), qPrintable(error));
        core::OcrDocument restored;
        QVERIFY2(core::ProjectFile::load(path, &restored, &error), qPrintable(error));
        QCOMPARE(restored.plainText(), expected.join("\n\n\f\n\n"));
        const auto jsonPages = restored.toJson(false).value("pages").toArray();
        const QString scientific = temporary.filePath("book.html");
        const auto htmlResult = processing::ScientificBookExporter::write(restored, scientific, false);
        QVERIFY2(htmlResult.status == processing::ExportResult::Status::Success, qPrintable(htmlResult.error));
        QFile file(scientific);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString html = QString::fromUtf8(file.readAll());
        const auto layout = restored.layoutHtml();
        for (int i = 0; i < expected.size(); ++i) {
            QCOMPARE(jsonPages.at(i).toObject()["words"].toArray().first().toObject()["text"].toString(), expected[i]);
            const auto escaped = expected[i].toHtmlEscaped();
            QVERIFY(html.contains("<pre class=\"equation\">" + escaped + "</pre>"));
            QVERIFY(layout.contains(">" + escaped + "</span>"));
        }
        if (QStandardPaths::findExecutable("pdftotext").isEmpty()) QSKIP("PDF text checks require pdftotext");
        using Pdf = processing::PdfExporter;
        for (const auto &[mode, style] : {std::pair{Pdf::Mode::SearchableScan, Pdf::FormulaStyle::Scanned},
                                          std::pair{Pdf::Mode::FormattedText, Pdf::FormulaStyle::Scanned},
                                          std::pair{Pdf::Mode::FormattedText, Pdf::FormulaStyle::Typeset}}) {
            if (style == Pdf::FormulaStyle::Typeset && QStandardPaths::findExecutable("pdflatex").isEmpty())
                QSKIP("Formula typesetting requires pdflatex");
            const auto pdf = temporary.filePath("reviewed.pdf");
            const auto written = Pdf::write(restored, pdf, false, false, {}, mode, style);
            QVERIFY2(written.status == processing::ExportResult::Status::Success, qPrintable(written.error));
            QProcess extract;
            extract.start("pdftotext", {"-raw", pdf, "-"});
            QVERIFY(extract.waitForFinished());
            QCOMPARE(extract.exitCode(), 0);
            const auto pages = QString::fromUtf8(extract.readAllStandardOutput()).split('\f');
            QCOMPARE(pages.size(), expected.size()+1);
            auto exported = referenceBook();
            exported.sourcePath = pdf;
            if (style == Pdf::FormulaStyle::Typeset && !QStandardPaths::findExecutable("gs").isEmpty()) {
                // Strip every raster image. All eight equations must still be visible.
                exported.sourcePath = temporary.filePath("vector-only.pdf");
                QCOMPARE(QProcess::execute("gs", {"-q", "-dSAFER", "-dBATCH", "-dNOPAUSE", "-dFILTERIMAGE",
                    "-sDEVICE=pdfwrite", "-sOutputFile=" + exported.sourcePath, pdf}), 0);
            }
            for (int i = 0; i < expected.size(); ++i) {
                QCOMPARE(pages[i].trimmed(), expected[i]);
                const auto image = processing::readExportPage(exported, i+1, temporary, false);
                QVERIFY2(image, qPrintable(image ? QString() : image.error().error));
                if (style == Pdf::FormulaStyle::Scanned) {
                    QVERIFY(unmatchedInk(scans[i], *image) < .01);
                    QVERIFY(unmatchedInk(*image, scans[i]) < .01);
                } else {
                    const auto target = inkBounds(scans[i]);
                    const auto rendered = inkBounds(*image);
                    QVERIFY2(!rendered.isEmpty() && target.adjusted(-3,-3,3,3).contains(rendered),
                             qPrintable(QString("Misplaced typeset equation on page %1").arg(i+1)));
                    QVERIFY(rendered.width() > target.width() * 0.75);
                    QVERIFY(rendered.height() > target.height() * 0.75);
                }
            }
        }
    }
};

QTEST_MAIN(MathRecognitionTests)
#include "mathrecognition_tests.moc"
