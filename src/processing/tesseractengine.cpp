#include "tesseractengine.h"
#include "imageprocessor.h"
#include "recognitionrecorder.h"
#include "tesseractscripts.h"
#include <QScopeGuard>
#include <QJsonDocument>
#include <QDir>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>

#include <QElapsedTimer>
#include <QFile>
#include <QLocale>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTemporaryDir>
#ifdef Q_OS_UNIX
#include <csignal>
#include <unistd.h>
#endif

namespace yagf::processing {

namespace {
enum class ScriptSupport { None, Boxes, Native };

ScriptSupport scriptSupport(const QString &executable, std::stop_token stop,
                            const std::atomic_bool *cancelled)
{
    static std::mutex mutex;
    static QHash<QString, ScriptSupport> cache;
    const QFileInfo file(executable);
    const QString key = executable + ':' + QString::number(file.lastModified().toMSecsSinceEpoch());
    {
        std::lock_guard guard(mutex);
        if (cache.contains(key)) return cache.value(key);
    }
    QProcess probe;
    probe.start(executable, {"--print-parameters"});
    QElapsedTimer timer;
    timer.start();
    while (!probe.waitForFinished(50) && probe.state() != QProcess::NotRunning) {
        if (stop.stop_requested() || (cancelled && cancelled->load()) || timer.elapsed() >= 2000) {
            probe.kill();
            probe.waitForFinished();
            return ScriptSupport::None;
        }
    }
    auto available = ScriptSupport::None;
    if (probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) {
        const auto parameters = probe.readAllStandardOutput();
        if (parameters.contains("lstm_reread_subscripts\t")) available = ScriptSupport::Native;
        else if (parameters.contains("hocr_char_boxes\t")) available = ScriptSupport::Boxes;
    }
    std::lock_guard guard(mutex);
    cache.insert(key, available);
    return available;
}

// Language probes never run the script refiner or record a page reading.
// Keep both discovery and sampling interruptible during batch OCR.
std::expected<QByteArray,QString> languageProbe(const QStringList &arguments, int timeout,
    std::stop_token stop, const std::atomic_bool *cancelled)
{
    QProcess process;
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("OMP_THREAD_LIMIT", "1");
    process.setProcessEnvironment(env);
    QElapsedTimer timer;
    timer.start();
    process.start("tesseract", arguments);
    while (process.state() != QProcess::NotRunning) {
        if (stop.stop_requested() || (cancelled && cancelled->load()) || timer.elapsed() >= timeout) {
            process.kill();
            process.waitForFinished(1000);
            return std::unexpected(QStringLiteral("Language check cancelled or timed out."));
        }
        process.waitForFinished(50);
    }
    if (process.error() == QProcess::FailedToStart) return std::unexpected(process.errorString());
    const auto diagnostics = process.readAllStandardError();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        return std::unexpected(QString::fromUtf8(diagnostics).trimmed());
    auto output = process.readAllStandardOutput();
    if (arguments.first() == "--list-langs") output += diagnostics;
    return output;
}

std::expected<TesseractLanguages,QString> availableLanguages(std::stop_token stop, const std::atomic_bool *cancelled)
{
    const auto response = languageProbe({"--list-langs"}, 5000, stop, cancelled);
    if (!response) return std::unexpected(response.error());
    const QString output = QString::fromUtf8(*response);
    static const QRegularExpression location(QStringLiteral("List of available languages in \"([^\"]+)\""));
    static const QRegularExpression code(QStringLiteral("^[A-Za-z][A-Za-z0-9_/-]*$"));
    TesseractLanguages languages;
    languages.directory = location.match(output).captured(1);
    for (const auto &line : output.split('\n')) {
        const auto name = line.trimmed();
        if (name != "osd" && code.match(name).hasMatch()) languages.codes.append(name);
    }
    languages.codes.removeDuplicates();
    languages.codes.sort(Qt::CaseInsensitive);
    return languages;
}

QImage languageSample(const QImage &image)
{
    // Sample a band with several lines of ink, avoiding blank margins and
    // solid illustrations. The original image is used for recognition.
    const auto reduced = image.width() > 1400 || image.height() > 2400
        ? image.scaled(1400,2400,Qt::KeepAspectRatio,Qt::SmoothTransformation) : image;
    const auto gray = reduced.convertToFormat(QImage::Format_Grayscale8);
    const int height = std::min(180,gray.height());
    QVector<int> ink(gray.height()+1);
    int start = 0, best = 0;
    for (int y=0; y<gray.height(); ++y) {
        const auto *line = gray.constScanLine(y);
        int changes = 0;
        for (int x=1; x<gray.width(); ++x)
            changes += (line[x-1]<160) != (line[x]<160);
        ink[y+1] = ink[y] + std::min(changes,80);
        if (y+1 >= height && ink[y+1]-ink[y+1-height] > best) {
            best = ink[y+1]-ink[y+1-height];
            start = y+1-height;
        }
    }
    if (!best) return {};
    return gray.copy(0,start,gray.width(),height);
}

struct LanguageScore {
    QString code;
    double confidence = 0;
    int letters = 0;
};

LanguageScore scoreLanguage(const QString &code, const QByteArray &tsv)
{
    // Short, common words help separate models that share the same alphabet
    // and can read each other's text with very similar confidence.
    static const QHash<QString,QSet<QString>> words{
        {"eng", {"the","and","is","of","for","with","that","this","are","from","to","in"}},
        {"deu", {"der","die","das","und","ist","den","von","mit","für","ein","eine","auf"}},
        {"fra", {"le","la","les","des","du","une","et","est","pour","dans","que","avec"}},
        {"spa", {"la","el","los","las","del","que","es","con","por","una","para","en"}},
        {"ita", {"il","la","del","di","che","per","con","una","della","nel","sono"}},
        {"por", {"os","as","para","que","com","uma","por","em","do","da","não"}},
        {"rus", {"это","для","что","как","на","из","по","от","при","или","не"}},
        {"ukr", {"це","для","що","як","на","із","до","від","або","та","не"}}
    };
    const auto common = words.constFind(code);
    LanguageScore result{code};
    for (const auto &row : tsv.split('\n')) {
        if (!row.startsWith("5\t")) continue;
        const auto fields = row.split('\t');
        if (fields.size() < 12) continue;
        const auto confidence = fields[10].toDouble();
        if (!(confidence >= 0 && confidence <= 100)) continue;
        const QString text = QString::fromUtf8(fields[11]).trimmed().toLower();
        int letters = 0;
        for (auto c : text) letters += c.isLetter();
        if (!letters || letters*2 < text.size()) continue;
        const bool familiar = common != words.cend() && common->contains(text);
        result.letters += letters;
        result.confidence += letters*confidence + (familiar ? 120 : 0);
    }
    return result;
}
} // namespace

std::expected<TesseractLanguages,QString> installedTesseractLanguages()
{
    return availableLanguages({},nullptr);
}

QString TesseractEngine::modelLanguage(const QString &language)
{
    // Region settings and imported projects can carry the short provider codes.
    const auto selected = language.trimmed();
    if (selected.isEmpty()) return QStringLiteral("eng");
    QStringList languages = selected.split('+',Qt::SkipEmptyParts);
    for (QString &code : languages) {
        code = code.trimmed();
        if (code.compare("auto",Qt::CaseInsensitive) == 0) code = "auto";
        if (code == QStringLiteral("en")) code = QStringLiteral("eng");
        else if (code == QStringLiteral("ru")) code = QStringLiteral("rus");
        else if (code == QStringLiteral("de")) code = QStringLiteral("deu");
    }
    // Never pass "auto" to Tesseract as a traineddata file.
    languages.removeAll("auto");
    if (languages.isEmpty()) return QStringLiteral("auto");
    languages.removeDuplicates();
    return languages.join('+');
}

QString TesseractEngine::resolveLanguage(const QImage &image, const QString &language,
                                        std::stop_token stop, const std::atomic_bool *cancelled)
{
    const auto requested = modelLanguage(language);
    if (requested != "auto") return requested;
    const auto interrupted = [&] { return stop.stop_requested() || (cancelled && cancelled->load()); };
    if (interrupted() || image.isNull()) return QStringLiteral("eng");
    const auto available = availableLanguages(stop,cancelled);
    if (!available || interrupted()) return QStringLiteral("eng");
    QStringList codes = available->codes;
    codes.removeIf([](const QString &code) {
        return code == "equ" || code == "auto" || code.contains('/') || code.endsWith("_vert");
    });
    if (codes.isEmpty()) return QStringLiteral("eng");
    // Prefer English for inconclusive or empty samples when installed.
    const auto prioritize = [&](const QString &code) {
        if (codes.removeOne(code)) codes.prepend(code);
    };
#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
    prioritize(QLocale::languageToCode(QLocale::system().language(),QLocale::ISO639Part3));
#endif
    prioritize("eng");
    const QString fallback = codes.first();
    if (codes.size() == 1) return fallback;
    const auto sample = languageSample(image);
    if (sample.isNull() || interrupted()) return fallback;
    QTemporaryDir directory;
    const auto path = directory.filePath("sample.png");
    if (!directory.isValid() || !sample.save(path)) return fallback;
    QElapsedTimer timer;
    timer.start();
    QVector<LanguageScore> scores;
    int mostLetters = 0;
    for (const auto &code : codes) {
        const int remaining = 5000 - timer.elapsed();
        if (remaining <= 0 || interrupted()) break;
        auto tsv = languageProbe({path,"stdout","-l",code,"--psm","6","tsv"},
                                 std::min(remaining,2000),stop,cancelled);
        if (!tsv) continue;
        scores.append(scoreLanguage(code,*tsv));
        mostLetters = std::max(mostLetters,scores.last().letters);
    }
    QString best = fallback;
    double bestScore = 40;
    for (const auto &score : scores) {
        // A single confident word must not beat a well-read paragraph.
        if (score.letters < 4) continue;
        const double quality = score.confidence / std::max(score.letters, mostLetters*3/4);
        if (quality > bestScore) {
            bestScore = quality;
            best = score.code;
        }
    }
    return best;
}

std::expected<RecognitionResult, OcrError> TesseractEngine::recognizeResult(
    const QImage &image, const OcrOptions &options, std::stop_token stop)
{
    auto page = recognize(image, options, stop, nullptr);
    if (!page) return std::unexpected(page.error());
    auto result = recognitionFromPage(*page);
    result.provenance.model = page->language;
    result.provenance.task = "ocr";
    result.structuredOutput=structuredOutput;
    result.modelVersion=structuredOutput["model_version"].toString();
    return result;
}

std::expected<core::OcrPage, OcrError> TesseractEngine::recognize(
    const QImage &image, const OcrOptions &options, std::stop_token stop, const std::atomic_bool *cancelled)
{
    runDetails = {}; structuredOutput={};
    const auto interrupted = [&] { return stop.stop_requested() || (cancelled && cancelled->load()); };
    if (interrupted()) return std::unexpected(OcrError{{}, true});
    if (image.isNull() || options.pageNumber < 1)
        return std::unexpected(OcrError{QStringLiteral("Invalid OCR image or options.")});
    const auto executable = QStandardPaths::findExecutable(QStringLiteral("tesseract"));
    if (executable.isEmpty())
        return std::unexpected(OcrError{QStringLiteral("tesseract is not installed or is not on PATH.")});
    QTemporaryDir temporary;
    if (!temporary.isValid())
        return std::unexpected(OcrError{QStringLiteral("Could not create OCR temporary files.")});
    const QString imagePath = temporary.filePath(QStringLiteral("input.png"));
    const auto input=options.singleTextLine ? ImageProcessor::descreenTextLine(image) : image;
    if (!input.save(imagePath, "PNG"))
        return std::unexpected(OcrError{QStringLiteral("Could not prepare the OCR image.")});
    if (interrupted()) return std::unexpected(OcrError{{}, true});
    OcrOptions resolved = options;
    resolved.language = resolveLanguage(image,options.language,stop,cancelled);
    if (interrupted()) return std::unexpected(OcrError{{}, true});
    if (options.progress) options.progress(QStringLiteral("Reading text with Tesseract"),0,0);
    QStringList arguments{imagePath, QStringLiteral("stdout"), QStringLiteral("-l"), resolved.language};
    if (options.singleTextLine) arguments << QStringLiteral("--psm") << QStringLiteral("7");
    if (!options.userWords.isEmpty()) {
        QFile vocabulary(temporary.filePath(QStringLiteral("book-words.txt")));
        const QByteArray data = options.userWords.join('\n').toUtf8() + '\n';
        if (!vocabulary.open(QIODevice::WriteOnly) || vocabulary.write(data) != data.size() || !vocabulary.flush())
            return std::unexpected(OcrError{QStringLiteral("Could not prepare the book vocabulary.")});
        arguments << QStringLiteral("--user-words") << vocabulary.fileName();
    }
    const auto support = scriptSupport(executable, stop, cancelled);
    const bool native = support == ScriptSupport::Native;
    const bool scripts = native || (support == ScriptSupport::Boxes && options.refineInlineScripts);
    if (interrupted()) return std::unexpected(OcrError{{}, true});
    const QString outputBase = temporary.filePath("recognition");
    if (scripts) {
        arguments[1] = outputBase;
        if (native)
            arguments << "-c" << "lstm_detect_subscripts=1" << "-c" << "lstm_recover_subscripts=1"
                      << "-c" << "lstm_reread_subscripts=1";
        arguments << "-c" << "hocr_char_boxes=1"
                  << "-c" << "tessedit_create_tsv=1" << "-c" << "tessedit_create_hocr=1";
    } else {
        arguments << QStringLiteral("tsv");
    }
    QProcess process;
    const auto capture=qScopeGuard([&]{
        if(!structuredOutput.contains("tsv")) {
            structuredOutput["format"]="tesseract-tsv";
            structuredOutput["tsv"]=QString::fromUtf8(process.readAllStandardOutput());
            structuredOutput["stderr"]=QString::fromUtf8(process.readAllStandardError());
            structuredOutput["exit_code"]=process.exitCode();
        }
    });
    QJsonObject modelEvidence{{"inline_subscripts", scripts}};
    if (input.cacheKey()!=image.cacheKey()) modelEvidence["descreened_line"]=true;
    if(options.history) {
        // Resolve version and data location once per executable/environment.
        // Recheck traineddata fingerprints independently, using file identity.
        static std::mutex metadataMutex;static QHash<QString,QPair<QString,QString>> metadataCache;
        const auto key=executable+':'+QString::number(QFileInfo(executable).lastModified().toMSecsSinceEpoch())+':'+qEnvironmentVariable("TESSDATA_PREFIX");
        QPair<QString,QString> metadataValue;
        {
            std::lock_guard lock(metadataMutex);
            if(!metadataCache.contains(key)) {
                QPair<QString,QString> found;QProcess metadata;metadata.start(executable,{"--version"});
                if(metadata.waitForFinished(2000))found.first=QString::fromUtf8(metadata.readAllStandardOutput()).section('\n',0,0).trimmed();
                if(metadata.state()!=QProcess::NotRunning){metadata.kill();metadata.waitForFinished();}
                metadata.start(executable,{"--list-langs"});
                if(metadata.waitForFinished(2000)) {
                    const auto message=QString::fromUtf8(metadata.readAllStandardOutput()+metadata.readAllStandardError());
                    const auto location=QRegularExpression(QStringLiteral("List of available languages in \"([^\"]+)\"")).match(message);
                    if(location.hasMatch())found.second=location.captured(1);
                }
                if(metadata.state()!=QProcess::NotRunning){metadata.kill();metadata.waitForFinished();}
                if(metadataCache.size()>32)metadataCache.clear();metadataCache.insert(key,found);
            }
            metadataValue=metadataCache[key];
        }
        modelEvidence["model_version"]=metadataValue.first;
        if(!metadataValue.second.isEmpty()) {
            {
                QJsonArray models;bool complete=true;
                for(const auto &language:resolved.language.split('+')) {
                    const auto hash=recognitionSourceHash(QDir(metadataValue.second).filePath(language+".traineddata"),stop);
                    if(hash.isEmpty()){complete=false;break;}
                    models.append(QJsonObject{{"language",language},{"sha256",hash}});
                }
                if(complete && !models.isEmpty()) {
                    modelEvidence["traineddata"]=models;
                    modelEvidence["model_hash"]=models.size()==1?models.first().toObject()["sha256"]:QJsonValue(core::sha256(QJsonDocument(models).toJson(QJsonDocument::Compact)));
                    modelEvidence["model_hash_kind"]=models.size()==1?"traineddata-sha256":"traineddata-manifest-sha256";
                }
            }
        }
    }
    structuredOutput=modelEvidence;
    auto environment = QProcessEnvironment::systemEnvironment();
    // Avoid excessive OpenMP workers on document/region queues; honor user overrides.
    if (!environment.contains("OMP_THREAD_LIMIT")) environment.insert("OMP_THREAD_LIMIT", "2");
    process.setProcessEnvironment(environment);
    runDetails["omp_thread_limit"]=environment.value("OMP_THREAD_LIMIT");
    const QString memoryFile = temporary.filePath(QStringLiteral("peak-rss.txt"));
    const bool measureMemory=options.collectBenchmarkMetrics && QFile::exists(QStringLiteral("/usr/bin/time"));
    if(measureMemory) {
#ifdef Q_OS_UNIX
        // Cancel GNU time and its recognition child together.
        process.setChildProcessModifier([]{::setsid();});
#endif
        QStringList measured{"-f","%M","-o",memoryFile,"--",executable};
        measured+=arguments;process.start(QStringLiteral("/usr/bin/time"),measured);
    } else process.start(executable, arguments);
    if (!process.waitForStarted(10'000))
        return std::unexpected(OcrError{QStringLiteral("Could not start tesseract: %1")
            .arg(process.errorString())});
    QElapsedTimer timer;
    timer.start();
    while (process.state() != QProcess::NotRunning) {
        if (interrupted() || timer.elapsed() > 300'000) {
#ifdef Q_OS_UNIX
            if(measureMemory && process.processId()>0)::kill(-process.processId(),SIGKILL);
#endif
            process.kill();
            process.waitForFinished(2000);
            if (interrupted()) return std::unexpected(OcrError{{}, true});
            return std::unexpected(OcrError{QStringLiteral("Tesseract timed out.")});
        }
        process.waitForFinished(100);
    }
    QByteArray tsv = process.readAllStandardOutput();
    if (scripts) {
        QFile file(outputBase + ".tsv");
        if (file.open(QIODevice::ReadOnly)) tsv = file.readAll();
    }
    const auto diagnostics=process.readAllStandardError();
    structuredOutput["format"]="tesseract-tsv";structuredOutput["tsv"]=QString::fromUtf8(tsv);
    structuredOutput["stderr"]=QString::fromUtf8(diagnostics);structuredOutput["exit_code"]=process.exitCode();
    if (interrupted()) return std::unexpected(OcrError{{}, true});
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        return std::unexpected(OcrError{QStringLiteral("Tesseract failed: %1")
            .arg(QString::fromUtf8(diagnostics).trimmed())});
    if(measureMemory) {
        QFile memory(memoryFile);
        if(memory.open(QIODevice::ReadOnly)) {
            bool ok=false;const auto kib=memory.readAll().trimmed().toLongLong(&ok);
            if(ok && kib>0){runDetails["peak_rss_bytes"]=kib*1024;runDetails["peak_rss_scope"]="Recognition child process";}
        }
    }
    auto page = parseTsv(tsv, image.size(), resolved);
    if (scripts && page) {
        QFile hocr(outputBase + ".hocr");
        if (!hocr.open(QIODevice::ReadOnly) || !applyHocrScripts(*page, hocr, options.refineInlineScripts, &input)) {
            structuredOutput["warnings"] = QJsonArray{QStringLiteral("Tesseract's hOCR output could not be read for script positions.")};
        } else if (options.refineInlineScripts &&
                   !rereadScripts(*page, input, executable, temporary.path(), environment, interrupted)) {
            structuredOutput["warnings"] = QJsonArray{QStringLiteral("Inline script rereading failed. Kept the original characters.")};
        }
        if (interrupted()) return std::unexpected(OcrError{{}, true});
    }
    return page;
}

std::expected<core::OcrPage, OcrError> TesseractEngine::parseTsv(
    const QByteArray &tsv, const QSize &imageSize, const OcrOptions &options)
{
    const QStringList rows = QString::fromUtf8(tsv).split(QLatin1Char('\n'));
    if (rows.isEmpty() || !rows.first().startsWith(QStringLiteral("level\t")))
        return std::unexpected(OcrError{QStringLiteral("Tesseract returned invalid TSV output.")});
    core::OcrPage page;
    page.id = QStringLiteral("page-%1").arg(options.pageNumber);
    page.number = options.pageNumber;
    page.width = page.sourceWidth = imageSize.width();
    page.height = page.sourceHeight = imageSize.height();
    page.engineId = QStringLiteral("tesseract");
    page.language = options.language;
    for (int i = 1; i < rows.size(); ++i) {
        const QStringList fields = rows.at(i).split(QLatin1Char('\t'));
        if (fields.size() < 12 || fields.at(0) != QStringLiteral("5")) continue;
        bool ok[8] = {};
        core::OcrWord word;
        word.page = options.pageNumber;
        word.block = fields.at(2).toInt(&ok[0]);
        word.paragraph = fields.at(3).toInt(&ok[1]);
        word.line = fields.at(4).toInt(&ok[2]);
        const int x = fields.at(6).toInt(&ok[3]);
        const int y = fields.at(7).toInt(&ok[4]);
        const int width = fields.at(8).toInt(&ok[5]);
        const int height = fields.at(9).toInt(&ok[6]);
        word.confidence = fields.at(10).toDouble(&ok[7]);
        word.originalText = fields.mid(11).join(QLatin1Char('\t')).trimmed();
        word.text = word.originalText;
        bool valid = x >= 0 && y >= 0 && width > 0 && height > 0 &&
            static_cast<qint64>(x) + width <= imageSize.width() &&
            static_cast<qint64>(y) + height <= imageSize.height();
        for (bool value : ok) valid = valid && value;
        if (!valid) continue;
        word.bounds = QRect(x, y, width, height);
        if (word.text.isEmpty()) {
            // Tesseract represents image blocks, including unread display
            // equations, as word rows whose transcription is whitespace.
            if (word.confidence >= 0)
                page.imageRegions.append({QStringLiteral("%1/image-%2").arg(page.id).arg(i),
                    word.bounds, {}, false, {}, true});
            continue;
        }
        page.words.append(std::move(word));
    }
    page.rebuildHierarchy();
    return page;
}

} // namespace yagf::processing
