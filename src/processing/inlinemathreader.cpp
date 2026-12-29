#include "inlinemathreader.h"
#include "mathocrengine.h"
#include "pagesymbols.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QPainter>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>

namespace yagf::processing {
namespace {
struct Reading {
    QString text;
    int support = -1;
    double confidence = 0;
    bool strong = false;
};

bool likelyMath(const QJsonObject &output)
{
    const auto math = output["math"].toDouble();
    return math >= .8 && math <= 1;
}

Reading selectReading(const QJsonObject &output, const QRect &box, const QImage &gray,
                      const BookSubscripts *book, const core::OcrWord &anchor)
{
    // The decoder emits only one level of scripts and a restricted alphabet.
    static const QRegularExpression notation(
        R"(^(?:[a-zA-Z0-9()+.,=/\[\] -]|\\[a-zA-Z]+|[_^]\{(?:[a-zA-Z0-9+ -]|\\[a-zA-Z]+)+\})+$)");
    static const QRegularExpression structure(R"([_^=+*/]|\\[a-zA-Z]+)");
    // A script cannot be attached to a missing operand, as in (_{t}).
    static const QRegularExpression orphan(R"((?:^|[\(\[=,+./-])[_^])");
    const auto hypotheses = output["readings"].toArray();
    Reading best;
    for (int i=0; i<hypotheses.size() && i<3; ++i) {
        const auto result = hypotheses[i].toObject();
        const auto text = result["text"].toString();
        const double confidence = result["confidence"].toDouble();
        if (text.isEmpty() || text.size()>160 || confidence<.55 || confidence>1 ||
            text.contains("()") || text.contains("[]") ||
            !notation.match(text).hasMatch() || !text.contains(structure) || text.contains(orphan) ||
            text.count('(')!=text.count(')') || text.count('[')!=text.count(']')) continue;
        core::OcrWord word;
        word.page=anchor.page;
        word.fontFamily=anchor.fontFamily;
        word.bold=anchor.bold;
        word.italic=anchor.italic;
        word.text=word.originalText=text;
        word.layoutBlock=true;
        word.bounds=box;
        int support=book ? formulaIndexSupport(word,gray,*book) : 0;
        if (support<0) continue;
        // Each alternative needs evidence for the particular glyph it changes.
        // Never promote a new base merely because the index matches.
        if (i>0 && result["alternate"].toString()=="base") {
            if (!book || !matchesBookBase(word,gray,*book)) continue;
            ++support;
        }
        if (support<=best.support || (i>0 && !support) || (!support && confidence<.75)) continue;
        best={text,support,confidence,i==0 && output["math"].toDouble()>=.98 && confidence>=.95};
    }
    if (best.strong) {
        for (const auto &other : hypotheses) {
            const auto candidate=other.toObject();
            if (candidate["text"].toString()!=best.text &&
                candidate["confidence"].toDouble()>best.confidence-.10) best.strong=false;
        }
    }
    return best;
}
}

QString inlineMathModelPath()
{
    // An explicitly empty override disables even an installed model.
    if (qEnvironmentVariableIsSet("YAGF_INLINE_MATH_MODEL"))
        return qEnvironmentVariable("YAGF_INLINE_MATH_MODEL");
    const auto model=QCoreApplication::applicationDirPath()+"/../share/yagf2/models/inline-book-paired.onnx";
    if (!QFileInfo(model).isFile() ||
        !QFileInfo(qEnvironmentVariable("YAGF_INLINE_MATH_PYTHON",MathOcrEngine::pythonPath())).isExecutable())
        return {};
    return model;
}

std::expected<void,OcrError> suggestInlineMath(const QString &model, core::OcrPage &page,
    const QImage &image, const QVector<InlineMathCrop> &crops, const BookSubscripts *book, std::stop_token stop)
{
    if (crops.isEmpty()) return {};
    if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    const auto python=qEnvironmentVariable("YAGF_INLINE_MATH_PYTHON",MathOcrEngine::pythonPath());
    if (!QFileInfo(model).isFile() || !QFileInfo(python).isExecutable())
        return std::unexpected(OcrError{QStringLiteral("Check the inline math model and Python paths.")});
    QTemporaryDir directory;
    if (!directory.isValid()) return std::unexpected(OcrError{directory.errorString()});
    QFile source(":/math/inline_math.py");
    QFile script(directory.filePath("inline_math.py"));
    if (!source.open(QIODevice::ReadOnly) || !script.open(QIODevice::WriteOnly) ||
        script.write(source.readAll())!=source.size() || !script.flush())
        return std::unexpected(OcrError{QStringLiteral("Could not prepare the inline math reader.")});
    script.close();
    QStringList args{script.fileName(),QFileInfo(model).absoluteFilePath()};
    QVector<QRegion> views;
    QVector<int> originals(crops.size(),-1);
    for (const auto &crop : crops) views.append(crop.shape);
    for (int i=0; i<crops.size(); ++i) {
        if (crops[i].originalBox.isEmpty()) continue;
        originals[i]=views.size();
        views.append(crops[i].originalBox);
    }
    for (int i=0; i<views.size(); ++i) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        const auto &shape=views[i];
        const auto bounds=shape.boundingRect();
        auto crop=image.copy(bounds).convertToFormat(QImage::Format_RGB32);
        if (shape.rectCount()>1) {
            QPainter painter(&crop);
            for (const auto &part : QRegion(bounds)-shape)
                painter.fillRect(part.translated(-bounds.topLeft()),Qt::white);
        }
        args.append(directory.filePath(QString::number(i)+".png"));
        if (!crop.save(args.last(),"PNG"))
            return std::unexpected(OcrError{QStringLiteral("Could not save an inline math crop.")});
    }
    QProcess process;
    process.start(python,args);
    if (!process.waitForStarted(3000)) return std::unexpected(OcrError{process.errorString()});
    QElapsedTimer timer;
    timer.start();
    while (!process.waitForFinished(50) && process.state()!=QProcess::NotRunning) {
        if (stop.stop_requested() || timer.elapsed()>15000) {
            process.kill();
            process.waitForFinished();
            return std::unexpected(OcrError{QStringLiteral("Inline math reader timed out."),stop.stop_requested()});
        }
    }
    if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    if (process.exitStatus()!=QProcess::NormalExit || process.exitCode()!=0)
        return std::unexpected(OcrError{QStringLiteral("Inline math reader failed. %1")
            .arg(QString::fromUtf8(process.readAllStandardError()).trimmed().section('\n',-1).left(240))});
    const auto outputs=QJsonDocument::fromJson(process.readAllStandardOutput()).array();
    if (outputs.size()!=views.size())
        return std::unexpected(OcrError{QStringLiteral("Unexpected inline math reader output.")});
    const auto gray=book && (!book->examples.isEmpty() || !book->powers.isEmpty()) ? image.convertToFormat(QImage::Format_Grayscale8) : QImage{};
    for (int i=0; i<crops.size(); ++i) {
        const auto &crop=crops[i];
        auto &anchor=page.words[crop.words.first()];
        if (anchor.reviewed || anchor.text!=anchor.originalText || !anchor.alternative.text.isEmpty()) continue;
        const auto output=outputs[i].toObject();
        if (!likelyMath(output)) continue;
        auto best=selectReading(output,crop.shape.boundingRect(),gray,book,anchor);
        if (originals[i]>=0) {
            // Recovering a stroke cannot turn rejected prose into a formula.
            // Compare the two views against their own book evidence.
            const auto original=outputs[originals[i]].toObject();
            if (!likelyMath(original)) continue;
            const auto before=selectReading(original,crop.originalBox,gray,book,anchor);
            const bool agree=best.strong && before.strong && best.text==before.text;
            if (before.support>best.support ||
                (before.support==best.support && before.confidence>best.confidence))
                best=before;
            best.strong=agree;
        }
        auto text=best.text;
        if (text.isEmpty()) continue;
        if (!crop.measured.run.isEmpty()) {
            SymbolCrop candidate;
            candidate.words=crop.words;
            candidate.symbol=crop.measured;
            core::OcrWord reading;
            reading.text=text;
            reading.confidence=100*best.confidence;
            if (!preferSymbolReading(candidate,page,reading)) continue;
            text+=crop.measured.suffix;
        }
        if (anchor.layoutBlock) {
            // Only challenge an isolated auto-detected formula with independent
            // book evidence. Do not lose delimiters or punctuation to a partial read.
            if (!best.strong || best.support<=0) continue;
            auto current=anchor.text;
            current.remove("\\(").remove("\\)").remove(' ');
            if ((current.endsWith('.') || current.endsWith(',')) && !text.endsWith(current.back()))
                text+=current.back();
            const auto proposed=QString(text).remove(' ');
            static const QRegularExpression index(R"(_\{(?:\\[a-zA-Z]+|[\p{L}\d])\})");
            if (current==proposed || !current.contains(index) ||
                current.replace(index,"_")!=QString(proposed).replace(index,"_")) continue;
        } else if (crop.words.size()==1 && best.strong && book && !gray.isNull() &&
                   (QRegion(anchor.bounds)-crop.shape).isEmpty() &&
                   applyBookScript(anchor,text,gray,*book)) {
            anchor.readingEngine=inlineMathEngine;
            anchor.confidence=100*best.confidence;
            continue;
        }
        QStringList tokens;
        for (int j : crop.words) tokens.append(page.words[j].text);
        if (text==tokens.join(' ') || text==tokens.join("")) continue;
        const auto &last=tokens.last();
        if (last.size()>=3 && (last.endsWith('.') || last.endsWith(',')) &&
            last[last.size()-2].isLetterOrNumber() && !text.endsWith('.') && !text.endsWith(','))
            text+=last.back();
        anchor.alternative={inlineMathEngine,text,tokens,true,{}};
    }
    return {};
}
}
