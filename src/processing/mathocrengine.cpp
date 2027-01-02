#include "mathocrengine.h"
#include "pagesymbols.h"
#include "recognitionrecorder.h"

#include <algorithm>
#include <QDir>
#include <QMap>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QRegularExpression>
#include <QScopeGuard>

namespace yagf::processing {

namespace {
bool hasImageProfile(const QDir &profiles, const QString &source)
{
    const auto files = profiles.entryList({QStringLiteral("images-*.json")}, QDir::Files, QDir::NoSort);
    for (const auto &name : files) {
        QFile file(profiles.filePath(name));
        if (file.size() > 8 * 1024 * 1024 || !file.open(QIODevice::ReadOnly)) continue;
        const auto data = QJsonDocument::fromJson(file.readAll()).object();
        if (data.value("version").toInt() == 2 && data.value("images").toArray().contains(source))
            return true;
    }
    return false;
}

// An explicit directory takes precedence, including an empty value to
// disable installed profiles. Only the matching helper inherits a default.
bool useBookProfile(QProcess &process, const QString &source)
{
    if (qEnvironmentVariableIsSet("YAGF_FASTIMR_BOOK_DIR"))
        return !qEnvironmentVariableIsEmpty("YAGF_FASTIMR_BOOK_DIR");

    static const QRegularExpression fingerprint(QStringLiteral("\\A[0-9a-f]{64}\\z"));
    if (!fingerprint.match(source).hasMatch()) return false;
    const auto data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (data.isEmpty()) return false;
    const QDir profiles(QDir(data).filePath(QStringLiteral("yagf2/fastimr-books")));
    if (!QFileInfo(profiles.filePath(source + ".json")).isFile() && !hasImageProfile(profiles, source))
        return false;
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("YAGF_FASTIMR_BOOK_DIR"), profiles.absolutePath());
    process.setProcessEnvironment(environment);
    return true;
}

QString unwrapFormula(QString text)
{
    text = text.trimmed();
    if (text.startsWith("```")) {
        const auto newline = text.indexOf('\n');
        if (newline >= 0 && text.endsWith("```")) text = text.mid(newline+1, text.size()-newline-4).trimmed();
    }
    if ((text.startsWith("\\[") && text.endsWith("\\]")) ||
        (text.startsWith("\\(") && text.endsWith("\\)")) ||
        (text.startsWith("$$") && text.endsWith("$$"))) text = text.mid(2, text.size()-4).trimmed();
    else if (text.startsWith('$') && text.endsWith('$')) text = text.mid(1, text.size()-2).trimmed();
    return text;
}

bool validFormula(const QString &text)
{
    if (text.isEmpty() || text.size() > 65536) return false;
    int braces = 0;
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text[i] == '\\') { ++i; continue; }
        if (text[i] == '{') ++braces;
        if (text[i] == '}' && --braces < 0) return false;
    }
    return braces == 0;
}
}

QString formulaRowLatex(const core::RecognitionResult &row, const QVector<core::OcrWord> &pageWords)
{
    QMap<int, QString> parts;
    for (const auto &formula : row.formulas) {
        const QString latex = unwrapFormula(formula.latex);
        if (!validFormula(latex)) return {};
        parts.insert(formula.order, latex);
    }
    for (const auto &region : row.text) {
        QString text = region.text;
        if (region.inputArea && !pageWords.isEmpty()) {
            const QRect area = region.inputArea->translated(row.provenance.inputArea.topLeft());
            QVector<const core::OcrWord *> words;
            QRect covered;
            for (const auto &word : pageWords) {
                if (!area.contains(word.bounds.center()) || word.layoutBlock) continue;
                words.append(&word);
                covered |= word.bounds;
            }
            std::ranges::stable_sort(words, {}, [](const auto *word) { return word->bounds.left(); });
            QStringList native;
            for (const auto *word : words) native.append(word->text);
            const QString candidate = native.join(' ');
            static const QRegularExpression prose(QStringLiteral(R"(^(?=.*\p{L}.*\p{L})[\p{L}\s.,;:!?()–—-]+$)"));
            if (covered.intersected(area).width() * 4 >= area.width() * 3 && prose.match(candidate).hasMatch())
                text = candidate;
        }
        parts.insert(region.order, QStringLiteral("\\text{") + text + '}');
    }
    return parts.values().join(QStringLiteral("\\quad "));
}

std::expected<core::OcrPage, OcrError> recognizeFormulaBoxes(
    IOcrEngine *provider, const QImage &image, const OcrOptions &options, std::stop_token stop,
    const QList<QRect> &boxes, QStringList *warnings, int timeBudgetMs)
{
    if (!provider) {
        MathOcrEngine local;
        return local.recognizeBoxes(image, options, stop, boxes, warnings, timeBudgetMs);
    }
    if (auto *local = dynamic_cast<MathOcrEngine *>(provider))
        return local->recognizeBoxes(image, options, stop, boxes, warnings, timeBudgetMs);
    core::OcrPage page;
    page.number = options.pageNumber;
    page.id = QStringLiteral("page-%1").arg(page.number);
    page.width = page.sourceWidth = image.width();
    page.height = page.sourceHeight = image.height();
    page.engineId = provider->id(); page.language = "auto";
    QElapsedTimer timer; timer.start();
    for (int i = 0; i < boxes.size(); ++i) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
        const auto &box = boxes[i];
        if (box.isEmpty() || !image.rect().contains(box))
            return std::unexpected(OcrError{QStringLiteral("Invalid formula crop.")});
        const int remaining = timeBudgetMs - int(timer.elapsed());
        if (remaining <= 0) {
            const QString message = QStringLiteral("Formula time budget exhausted; kept native OCR for remaining crops.");
            if (!warnings) return std::unexpected(OcrError{message});
            warnings->append(message); break;
        }
        auto settings = croppedOcrOptions(options, box);
        settings.formula = true;
        settings.historyRole = "formula";
        settings.language = "auto";
        settings.timeoutMs = std::min(remaining, 30000);
        if (options.progress) options.progress(QStringLiteral("Recognizing formulas"), i, boxes.size());
        auto reading = provider->recognize(image.copy(box), settings, stop);
        QString error, text;
        if (!reading) {
            if (reading.error().cancelled || stop.stop_requested()) return std::unexpected(reading.error());
            error = reading.error().message;
        } else {
            const auto &evidence = reading->recognitionEvidence;
            if (evidence.size() == 1 && evidence.first().structuredOutput.contains("formula_row_sections")) {
                text = formulaRowLatex(evidence.first());
            } else {
                QStringList parts;
                for (const auto &word : reading->words) parts.append(word.text);
                text = unwrapFormula(parts.join('\n'));
            }
            if (!validFormula(text))
                error = QStringLiteral("Empty or unbalanced formula reading.");
        }
        if (!error.isEmpty()) {
            if (!warnings) return std::unexpected(OcrError{error});
            warnings->append(QStringLiteral("Equation at %1,%2: %3").arg(box.x()).arg(box.y()).arg(error));
            continue;
        }
        core::OcrWord word;
        word.page = page.number; word.block = page.words.size()+1; word.line = word.paragraph = 1;
        word.bounds = box; word.layoutBlock = true; word.text = word.originalText = text;
        word.geometryInferred = true; // The selected crop is an editing extent, not a formula-model word box.
        word.readingEngine = provider->id();
        if (reading->words.size() == 1) {
            word.confidence = reading->words.first().confidence;
            word.formulaConfidence = reading->words.first().formulaConfidence;
        }
        page.words.append(std::move(word));
        appendRecognitionEvidence(page, *reading, box.topLeft());
    }
    page.rebuildHierarchy();
    for (auto &region : page.regions) region.type = "equation";
    if (options.progress) options.progress(QStringLiteral("Recognizing formulas"), boxes.size(), boxes.size());
    return page;
}

bool MathOcrEngine::useUniMERNet()
{
    return !qEnvironmentVariableIsEmpty("YAGF_UNIMERNET_PYTHON");
}

QString MathOcrEngine::modelIdentifier() const
{
    if (fastImr) {
        const auto version = structuredOutput["model_version"].toString();
        const auto name = version.isEmpty() ? fastImrName() : QStringLiteral("FastIMR ") + version;
        return inlineOnly ? name + QStringLiteral(" (inline)") : name;
    }
    return MathOcrEngine::useUniMERNet() ? QStringLiteral("UniMERNet") : QStringLiteral("Rapid LaTeX OCR");
}

QString MathOcrEngine::fastImrPythonPath()
{
    if (qEnvironmentVariableIsSet("YAGF_FASTIMR_PYTHON"))
        return qEnvironmentVariable("YAGF_FASTIMR_PYTHON");
    const auto executable = QStandardPaths::locate(QStandardPaths::GenericDataLocation,
        QStringLiteral("yagf2/math-ocr/venv/bin/fastimr"));
    if (executable.isEmpty()) return {};
    return QFileInfo(executable).absolutePath() + "/python";
}

QString MathOcrEngine::fastImrName()
{
    // Read wheel metadata without launching Python on the UI thread. A
    // custom interpreter can report its actual version during recognition.
    const auto python = fastImrPythonPath();
    if (!QFileInfo(python).isExecutable()) return QStringLiteral("FastIMR 0.7.0");
    const auto bin = QFileInfo(python).absoluteDir();
    const QDir lib(bin.filePath("../lib"));
    for (const auto &folder : lib.entryList({"python3.*"}, QDir::Dirs)) {
        const QDir packages(lib.filePath(folder + "/site-packages"));
        for (const auto &entry : packages.entryList({"fastimr-*.dist-info"}, QDir::Dirs)) {
            QFile metadata(packages.filePath(entry + "/METADATA"));
            if (!metadata.open(QIODevice::ReadOnly)) continue;
            for (const auto &line : metadata.read(1024).split('\n'))
                if (line.startsWith("Version: "))
                    return QStringLiteral("FastIMR ") + QString::fromUtf8(line.mid(9).trimmed());
        }
    }
    return QStringLiteral("FastIMR");
}

QString MathOcrEngine::pythonPath()
{
    if (useUniMERNet()) return qEnvironmentVariable("YAGF_UNIMERNET_PYTHON");
    return QStandardPaths::locate(QStandardPaths::GenericDataLocation,
        QStringLiteral("yagf2/math-ocr/venv/bin/python"));
}

std::expected<RecognitionResult, OcrError> MathOcrEngine::recognizeResult(
    const QImage &image, const OcrOptions &options, std::stop_token stop)
{
    auto page = recognizeBoxes(image, options, stop, {});
    if (!page) return std::unexpected(page.error());
    auto result = recognitionFromPage(*page);
    result.structuredOutput = structuredOutput;
    result.modelVersion = structuredOutput["model_version"].toString();
    result.provenance.model = modelIdentifier();
    result.provenance.task = "formula";
    return result;
}

std::expected<core::OcrPage, OcrError> MathOcrEngine::recognizeBoxes(
    const QImage &image, const OcrOptions &options, std::stop_token stop, const QList<QRect> &boxes,
    QStringList *warnings, int timeBudgetMs, const QHash<QRect,QRegion> &masks, Pass pass,
    const QSet<int> &symbolCrops)
{
    const bool record=options.history && !options.historyNativeCall;
    core::RecognitionRun run;if(record)run=options.history->begin(id(),modelIdentifier(),image,options);
    QElapsedTimer elapsed;elapsed.start();
    auto perform=[&]() -> std::expected<core::OcrPage,OcrError> {
    if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
    QJsonArray requested;for(const auto &box:boxes)requested.append(QJsonArray{box.x(),box.y(),box.width(),box.height()});
    const bool uniMERNet = !fastImr && useUniMERNet();
    const int cropTimeout = uniMERNet ? 40 : (timeBudgetMs <= 30000 ? 5 : 15);
    structuredOutput={{"requested_crops",requested},{"time_budget_ms",timeBudgetMs}};
    if (pass==Pass::DisplayScan) {
        if (!supportsDisplayScan()) return std::unexpected(OcrError{QStringLiteral("Display scanning requires the standalone FastIMR reader.")});
        structuredOutput["display_scan"]=true;
    }
    if (!fastImr) structuredOutput["crop_timeout_seconds"] = cropTimeout;
    const QString python = fastImr ? fastImrPythonPath() : pythonPath();
    if (fastImr && !QFileInfo(python).isExecutable())
        return std::unexpected(OcrError{QStringLiteral("Install FastIMR 0.7.0 or set YAGF_FASTIMR_PYTHON to its Python executable.")});
    if (!QFileInfo(python).isExecutable())
        return std::unexpected(OcrError{QStringLiteral("Local math OCR is not installed. See Local math OCR in the YAGF README.")});
    QTemporaryDir temporary;
    const QString input = temporary.filePath("page.png");
    const QString helper = fastImr ? "fastimr_ocr.py" : uniMERNet ? "unimernet_ocr.py" : "math_ocr.py";
    const QString script = temporary.filePath(helper);
    if (!temporary.isValid()) return std::unexpected(OcrError{temporary.errorString()});
    if (!image.save(input, "PNG")) return std::unexpected(OcrError{QStringLiteral("Could not save the formula page image.")});
    const auto prepareScript = [&temporary](const QString &name) -> std::expected<void,OcrError> {
        QFile resource(":/math/" + name);
        QFile scriptFile(temporary.filePath(name));
        if (!resource.open(QIODevice::ReadOnly)) return std::unexpected(OcrError{resource.errorString()});
        const QByteArray source = resource.readAll();
        if (!scriptFile.open(QIODevice::WriteOnly) || scriptFile.write(source) != source.size() || !scriptFile.flush())
            return std::unexpected(OcrError{scriptFile.errorString()});
        return {};
    };
    if (auto result = prepareScript(helper); !result) return std::unexpected(result.error());

    QProcess process;
    QStringList arguments{script, input};
    // Exclusions are local to a single crop. The very same pixels can
    // belong to a neighbour in an overlapping rectangle on this page.
    const auto exclusions=[&](QRect box) {
        return masks.contains(box) ? (QRegion(box)-masks.value(box)).translated(-box.topLeft()) : QRegion{};
    };
    if (!boxes.isEmpty()) {
        QJsonArray crops;
        for (const auto &box : boxes)
            crops.append(QJsonArray{box.x(), box.y(), box.x() + box.width(), box.y() + box.height()});
        QFile file(temporary.filePath("boxes.json"));
        const auto data = QJsonDocument(crops).toJson(QJsonDocument::Compact);
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.flush())
            return std::unexpected(OcrError{QStringLiteral("Could not prepare equation crops.")});
        arguments.append(file.fileName());
        if (!masks.isEmpty()) {
            if (!supportsCropMasks()) return std::unexpected(OcrError{QStringLiteral("This reader requires separate masked images.")});
            QJsonObject excluded;
            for (qsizetype i=0;i<boxes.size();++i) {
                QJsonArray parts;
                for (const auto &part : exclusions(boxes[i]))
                    parts.append(QJsonArray{part.x(),part.y(),part.right()+1,part.bottom()+1});
                if (!parts.isEmpty()) excluded.insert(QString::number(i),parts);
            }
            if (!excluded.isEmpty()) {
                QFile masksFile(temporary.filePath("masks.json"));
                const auto json=QJsonDocument(excluded).toJson(QJsonDocument::Compact);
                if (!masksFile.open(QIODevice::WriteOnly) || masksFile.write(json)!=json.size() || !masksFile.flush())
                    return std::unexpected(OcrError{QStringLiteral("Could not prepare equation crop masks.")});
                arguments << "--masks" << masksFile.fileName();
                structuredOutput["crop_exclusions"]=excluded;
            }
        }
    }
    arguments << "--time-budget" << QString::number(std::max(1,timeBudgetMs)/1000.0);
    if (inlineOnly) arguments << "--inline";
    if (fastImr && options.historyRole != "spelling-formula" && options.history
            && !options.history->sourceHash.isEmpty() && useBookProfile(process, options.history->sourceHash)) {
        arguments << "--book-source" << options.history->sourceHash
                  << "--book-page" << QString::number(options.pageNumber);
        const int physical = options.history->sourcePage;
        if (physical > 0 && physical != options.pageNumber)
            arguments << "--book-source-page" << QString::number(physical);
    }
    if (fastImr && pass==Pass::Full && options.historyRole == "spelling-formula") {
        arguments << "--spelling";
        if (inlineOnly && !symbolCrops.isEmpty()) {
            QStringList indices;
            for (int i=0;i<boxes.size();++i)
                if (symbolCrops.contains(i)) indices.append(QString::number(i));
            arguments << "--symbol-crops" << indices.join(',');
        }
    }
    else if (fastImr) {
        const bool display=pass==Pass::DisplayScan;
        if (display) arguments << "--display-only";
        else {
            if (auto result = prepareScript("math_ocr.py"); !result) return std::unexpected(result.error());
            arguments << "--local-fallback";
        }
        if ((inlineOnly || display) && options.inlineDetail && options.inlineOriginal.size()==image.size() &&
            timeBudgetMs>=10000) {
            QElapsedTimer preparing;
            preparing.start();
            QImage detail;
            bool saved=false;
            for (qsizetype i=0; i<boxes.size(); ++i) {
                const auto box=boxes[i];
                if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
                if (!image.rect().contains(box) || box.isEmpty()) continue;
                // Include tall limits and both floors of an inline fraction.
                // Bound the extra image even for a malformed page proposal.
                if (display ? (box.height()>160 || box.width()>2048) :
                    (box.height()>64 || box.width()>std::min(640,14*box.height()))) continue;
                if (detail.isNull()) {
                    detail=options.inlineDetail(stop);
                    if (detail.size()!=image.size()*2) break;
                }
                auto crop=detail.copy(QRect(box.topLeft()*2,box.size()*2)).convertToFormat(QImage::Format_Grayscale8);
                if (crop.isNull()) continue;
                // Preserve exclusions from polygonal blocks and neighboring
                // words. Never put masked ink back into the larger view.
                if (image.cacheKey()!=options.inlineOriginal.cacheKey()) {
                    for (int y=0; y<box.height(); ++y)
                        for (int x=0; x<box.width(); ++x) {
                            const auto p=box.topLeft()+QPoint(x,y);
                            if (image.pixel(p)==options.inlineOriginal.pixel(p)) continue;
                            for (int dy=0; dy<2; ++dy)
                                crop.scanLine(2*y+dy)[2*x]=crop.scanLine(2*y+dy)[2*x+1]=255;
                        }
                }
                if (const auto erase=exclusions(box); !erase.isEmpty()) {
                    QPainter painter(&crop);
                    for (auto part : erase)
                        painter.fillRect(QRect(part.topLeft()*2,part.size()*2),Qt::white);
                }
                saved |= crop.save(temporary.filePath(QStringLiteral("detail-%1.png").arg(i)));
            }
            if (saved) arguments << "--detail" << temporary.path();
            timeBudgetMs=std::max(1,timeBudgetMs-int(preparing.elapsed()));
            arguments[arguments.indexOf("--time-budget")+1]=QString::number(timeBudgetMs/1000.);
        }
        if (inlineOnly && options.inlineBook && !boxes.isEmpty()) {
            const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
            QJsonObject hints;
            for (qsizetype i = 0; i < boxes.size(); ++i) {
                if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
                auto box = boxes[i];
                if (box.width() > 3 * box.height()) continue;
                auto sample=gray;
                if (const auto erase=exclusions(box); !erase.isEmpty()) {
                    sample=gray.copy(box);
                    box=sample.rect();
                    QPainter painter(&sample);
                    for (auto part : erase) painter.fillRect(part,Qt::white);
                }
                const auto pair = bookPairCandidate(sample, box, {}, options.pageNumber, *options.inlineBook);
                if (!pair.isEmpty()) hints.insert(QString::number(i), pair);
                else {
                    const auto glyph=options.inlineBook->glyphs.match(sample,box,options.pageNumber,{});
                    if (glyph && glyph.strong)
                        hints.insert(QString::number(i),QJsonObject{{"mark",QString(glyph.role)+glyph.index}});
                }
            }
            if (!hints.isEmpty()) {
                QFile file(temporary.filePath("pairs.json"));
                const auto data = QJsonDocument(hints).toJson(QJsonDocument::Compact);
                if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.flush())
                    return std::unexpected(OcrError{QStringLiteral("Could not prepare book script hints.")});
                arguments << "--book-pairs" << file.fileName();
            }
        }
    }
    if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    if (!fastImr) arguments << "--crop-timeout" << QString::number(cropTimeout);
    QByteArray diagnostics,progressBytes;
    const auto report=[&] {
        const auto data=process.readAllStandardError(); diagnostics+=data; progressBytes+=data;
        while (progressBytes.contains('\n')) {
            const int end=progressBytes.indexOf('\n'); const auto line=progressBytes.left(end); progressBytes.remove(0,end+1);
            if (!line.startsWith("YAGF_PROGRESS ")) continue;
            const auto value=QJsonDocument::fromJson(line.mid(14)).object();
            if (fastImr && value["model_version"].isString())
                structuredOutput["model_version"] = value["model_version"].toString().left(64);
            if (options.progress && value["total"].toInt()>0) options.progress(QStringLiteral("Recognizing formulas"),value["done"].toInt(),value["total"].toInt());
        }
        if (!options.history && diagnostics.size()>16384) diagnostics=diagnostics.right(16384);
        if (progressBytes.size()>16384) progressBytes=progressBytes.right(16384);
    };
    const auto capture=qScopeGuard([&] {
        report();structuredOutput["stderr"]=QString::fromUtf8(diagnostics);
        if(!structuredOutput.contains("results") && !structuredOutput.contains("raw_output_base64"))
            structuredOutput["raw_output_base64"]=QString::fromLatin1(process.readAllStandardOutput().toBase64());
    });
    if (options.progress) options.progress(QStringLiteral("Loading formula recognizer"),0,boxes.size());
    process.start(python, arguments);
    if (!process.waitForStarted())
        return std::unexpected(OcrError{process.errorString()});
    QElapsedTimer timer;
    timer.start();
    while (!process.waitForFinished(100) && process.state() != QProcess::NotRunning) {
        report();
        if (stop.stop_requested() || timer.elapsed() > timeBudgetMs+10000) {
            process.kill();
            process.waitForFinished();
            return std::unexpected(OcrError{QStringLiteral("Local math OCR timed out."), stop.stop_requested()});
        }
    }
    report();
    structuredOutput["stderr"]=QString::fromUtf8(diagnostics);
    if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        return std::unexpected(OcrError{QStringLiteral("Local math OCR failed: %1")
            .arg(QString::fromUtf8(diagnostics).trimmed().section('\n', -1))});
    structuredOutput["stderr"]=QString::fromUtf8(diagnostics);
    const auto bytes=process.readAllStandardOutput();
    const auto json = QJsonDocument::fromJson(bytes);
    structuredOutput["stderr"]=QString::fromUtf8(diagnostics);
    if(json.isArray())structuredOutput["results"]=json.array();
    else structuredOutput["raw_output_base64"]=QString::fromLatin1(bytes.toBase64());
    if (!json.isArray()) return std::unexpected(OcrError{QStringLiteral("Invalid local math OCR output.")});

    core::OcrPage page;
    page.number = options.pageNumber;
    page.id = QStringLiteral("page-%1").arg(page.number);
    page.width = page.sourceWidth = image.width();
    page.height = page.sourceHeight = image.height();
    page.language = QStringLiteral("auto");
    page.engineId = id();
    QStringList failures;
    int deferred=0;
    QList<QRect> seen;
    for (const auto &item : json.array()) {
        const auto entry = item.toObject();
        const auto box = entry.value("box").toArray();
        const QString text = entry.value("text").toString().trimmed();
        if (box.size() != 4)
            return std::unexpected(OcrError{QStringLiteral("Invalid local math OCR crop.")});
        const QRect bounds(box.at(0).toInt(-1), box.at(1).toInt(-1),
                           box.at(2).toInt(), box.at(3).toInt());
        if (bounds.isEmpty() || !image.rect().contains(bounds) || seen.contains(bounds) ||
            (!boxes.isEmpty() && !boxes.contains(bounds)))
            return std::unexpected(OcrError{QStringLiteral("Invalid local math OCR reading.")});
        seen.append(bounds);
        // A single-symbol check can only accept an explicit result from
        // the glyph verifier. Older readers abstain on these crops.
        const bool symbol=!symbolCrops.isEmpty() && symbolCrops.contains(boxes.indexOf(bounds));
        if (symbol && (entry["mode"].toString()!="symbol" || entry["confidence"].toDouble()<.97)) continue;
        // A tentative display is only a positive detection when the
        // layout reader recognized it. Abstaining keeps the native text.
        if (pass==Pass::DisplayScan && (entry["mode"].toString()!="display" ||
            entry["confidence"].toDouble()<.80)) continue;
        if (!entry.value("error").toString().isEmpty()) {
            if (entry["error"].toString()=="Formula time budget exhausted") {++deferred; continue;}
            failures.append(QStringLiteral("Equation at %1,%2: %3")
                .arg(bounds.x()).arg(bounds.y()).arg(entry.value("error").toString()));
            continue;
        }
        if ((uniMERNet || fastImr) && !validFormula(text)) {
            failures.append(QStringLiteral("Incomplete formula at %1,%2").arg(bounds.x()).arg(bounds.y()));
            continue;
        }
        if (text.isEmpty()) return std::unexpected(OcrError{QStringLiteral("Empty local math OCR reading.")});
        core::OcrWord word;
        word.page = page.number;
        word.block = page.words.size() + 1;
        word.line = word.paragraph = 1;
        word.layoutBlock = true;
        word.bounds = bounds;
        word.text = word.originalText = text;
        word.readingEngine = uniMERNet ? QStringLiteral("unimernet") : id();
        if (fastImr && entry["mode"].toString()=="rapid-latex-ocr") {
            word.readingEngine = "rapid-latex-ocr";
            word.geometryInferred = true;
        } else if (fastImr) {
            const double score = entry["confidence"].toDouble(-1);
            if (!(score >= 0 && score <= 1))
                return std::unexpected(OcrError{QStringLiteral("Invalid FastIMR confidence.")});
            word.confidence = 100 * score;
            if (inlineOnly && !symbol && entry.contains("review_confidence")) {
                const double review=entry["review_confidence"].toDouble(-1);
                if (!(review>=0 && review<=1))
                    return std::unexpected(OcrError{QStringLiteral("Invalid FastIMR review confidence.")});
                word.formulaConfidence=100*review;
            }
            if (entry["mode"].toString()=="inline-book") word.readingEngine = "fastimr-book";
            if (symbol) word.readingEngine = "fastimr-symbol";
            word.geometryInferred = true;
        }
        page.words.append(std::move(word));
    }
    if (!boxes.isEmpty() && seen.size() != boxes.size())
        return std::unexpected(OcrError{QStringLiteral("Local math OCR returned an incomplete set of crops.")});
    if (deferred) failures.append(QStringLiteral("Kept native OCR for %1 formula candidate(s) after the formula time budget was reached. Select a smaller block to retry.").arg(deferred));
    if (!failures.isEmpty()) {
        if (!warnings) return std::unexpected(OcrError{failures.join('\n')});
        *warnings += failures;
    }
    page.rebuildHierarchy();
    for (auto &region : page.regions) region.type = QStringLiteral("equation");
    auto evidence = recognitionFromPage(page);
    evidence.structuredOutput=structuredOutput;
    evidence.modelVersion = structuredOutput["model_version"].toString();
    evidence.provenance.model = modelIdentifier(); evidence.provenance.task = "formula";
    page.recognitionEvidence.append(std::move(evidence));
    return page;
    };
    auto result=perform();
    if(record) {
        if (fastImr) run.model = modelIdentifier();
        QJsonArray crops;for(const auto &box:boxes)crops.append(QJsonArray{box.x(),box.y(),box.width(),box.height()});
        auto output=structuredOutput;output["requested_crops"]=crops;
        auto evidence=options.history->finish(std::move(run),elapsed.elapsed(),result?"succeeded":result.error().cancelled?"cancelled":"failed",
            result?QString():result.error().message,output,{},warnings?*warnings:QStringList{});
        if(result)result->recognitionHistory.runs.append(std::move(evidence));
    }
    return result;
}

} // namespace yagf::processing
