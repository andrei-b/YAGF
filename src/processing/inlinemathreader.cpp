#include "inlinemathreader.h"
#include "formulagrowth.h"
#include "formulatext.h"
#include "mathocrengine.h"
#include "pagesymbols.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QPainter>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <algorithm>

namespace yagf::processing {
namespace {
constexpr double reviewThreshold = .55;

struct Reading {
    QString text;
    int support = -1;
    double confidence = 0;
    bool strong = false;
};

bool likelyMath(const QJsonObject &output)
{
    const auto math = output["math"].toDouble();
    return math >= .90 && math <= 1;
}

QString pairLabel(const QString &latex)
{
    static const QRegularExpression pair(R"(^([a-zA-Z0-9]|\\[a-zA-Z]+)\s*([_^])\{([a-zA-Z0-9]|\\[a-zA-Z]+)\}$)");
    const auto match=pair.match(latex);
    if (!match.hasMatch()) return {};
    const auto base=core::unicodeMath(match.captured(1));
    const auto mark=core::unicodeMath(match.captured(3));
    if (!base || base->size()!=1 || !base->front().isLetterOrNumber() ||
        !mark || mark->size()!=1 || !mark->front().isLetterOrNumber()) return {};
    return *base+match.captured(2)+*mark;
}

// The conditional score assumes an independent match for the *changed*
// glyph. An unchanged base alone cannot support a new index or vice versa.
QString requiredBookGlyph(const QJsonObject &first, const QJsonObject &choice, const QString &label)
{
    const double score=choice["book_confidence"].toDouble();
    if (score<reviewThreshold || score>1 || label.size()!=3 ||
        first["stem"].toBool() || choice["stem"].toBool()) return {};
    const auto text=first["text"].toString();
    const auto original=pairLabel(text);
    if (original.isEmpty()) {
        if (text!=label.left(1)) return {};
    } else {
        if (original[1]!=label[1] || original==label) return {};
        if (original[0]!=label[0]) {
            if (original[2]!=label[2]) return {};
            return label.left(2)+'?';
        }
    }
    return QString("?")+label.mid(1);
}

void rememberPair(const core::OcrWord &word, const QJsonObject &output, QVector<PendingInlinePair> &pending)
{
    if (word.reviewed || word.layoutBlock || word.geometryInferred || word.text!=word.originalText ||
        !word.scripts.isEmpty() || word.text.size()<2 || word.text.size()>3 ||
        !word.text[0].isLetter() || !word.text[1].isLetterOrNumber() ||
        (word.text.size()==3 && !QStringLiteral(".,").contains(word.text[2])) ||
        (!word.alternative.text.isEmpty() && word.alternative.engine!=inlineMathEngine) ||
        !likelyMath(output) || output["math"].toDouble()<.98) return;
    PendingInlinePair saved{word.id,word.text,word.alternative.text,word.bounds,{}};
    const auto choices=output["readings"].toArray();
    for (int j=0; j<choices.size() && j<5; ++j) {
        const auto choice=choices[j].toObject();
        const auto latex=choice["text"].toString();
        const auto confidence=choice["confidence"].toDouble(-1);
        if (confidence<0 || confidence>1 || latex.size()>48 || choice["stem"].toBool()) continue;
        const auto label=pairLabel(latex);
        if (label.isEmpty() || label.front()!=word.text.front()) continue;
        // Deferred review checks the mark against the completed dictionary
        // and keeps the native base. It cannot certify an alternate base.
        if (confidence<reviewThreshold &&
            (!j || !requiredBookGlyph(choices.first().toObject(),choice,label).startsWith('?'))) continue;
        const bool strong=j==0 && !choice["corroborated"].toBool() && confidence>=.95 &&
            std::ranges::none_of(choices,[&](const auto &other) {
            return other.toObject()["text"].toString()!=latex &&
                   other.toObject()["confidence"].toDouble()>confidence-.10;
        });
        saved.choices.append({label,latex,strong});
    }
    if (!saved.choices.isEmpty()) pending.append(std::move(saved));
}

Reading selectReading(const QJsonObject &output, const QRect &box, const QImage &gray,
                      const BookSubscripts *book, const core::OcrWord &anchor, const QString &hint={})
{
    // The decoder emits only one level of scripts and a restricted alphabet.
    static const QRegularExpression notation(
        R"(^(?:[a-zA-Z0-9()+.,=/\[\] -]|\\[a-zA-Z]+|[_^]\{(?:[a-zA-Z0-9+ -]|\\[a-zA-Z]+)+\})+$)");
    static const QRegularExpression structure(R"([_^=+*/]|\\[a-zA-Z]+)");
    // A script cannot be attached to a missing operand, as in (_{t}).
    static const QRegularExpression orphan(R"((?:^|[\(\[=,+./-])[_^])");
    const auto hypotheses = output["readings"].toArray();
    Reading best;
    if (!likelyMath(output)) return best;
    for (int i=0; i<hypotheses.size() && i<5; ++i) {
        const auto result = hypotheses[i].toObject();
        const auto text = result["text"].toString();
        double confidence = result["confidence"].toDouble(-1);
        if (text.isEmpty() || text.size()>160 || confidence<0 || confidence>1 ||
            text.contains("()") || text.contains("[]") ||
            !notation.match(text).hasMatch() || !text.contains(structure) || text.contains(orphan) ||
            text.count('(')!=text.count(')') || text.count('[')!=text.count(']')) continue;
        bool confirmed=false;
        if (i>0 && book && !hint.isEmpty()) {
            const auto label=pairLabel(text);
            const auto required=requiredBookGlyph(hypotheses.first().toObject(),result,label);
            confirmed=!required.isEmpty() && (hint==label || hint==required);
        }
        if (confidence<reviewThreshold) {
            if (!confirmed) continue;
            // This evidence is strictly for review. Keep it below all
            // thresholds for changing native text or formula structure.
            confidence=std::min(.74,result["book_confidence"].toDouble());
        }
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
        if (confirmed) {
            support=std::max(1,support);
        } else if (i>0 && result["alternate"].toString()=="base") {
            if (!book || !matchesBookBase(word,gray,*book)) continue;
            ++support;
        }
        // Multiple views of one crop can justify a suggestion, but cannot
        // stand in for independent book evidence or change formula structure.
        const bool corroborated = result["corroborated"].toBool();
        if (corroborated) {
            if (i || output["math"].toDouble()<.97 || (!text.contains("_{") && !text.contains("^{"))) continue;
            confidence=std::min(.74,confidence);
        }
        if (support<=best.support || (i>0 && !support) || (!support && !corroborated && confidence<.75)) continue;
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

// A bracket can touch an italic descender at the normal segmentation
// threshold. Find the darker cores, then read the unmodified ink between
// the brackets. Only inspect complete, low-confidence single words.
struct Argument {
    QRect body, mark, prefixMark;
    int inside=-1, prefix=-1;
};

Argument argumentViews(const QImage &gray, const core::OcrWord &word,
                       const InlineMathCrop &crop, QVector<QRegion> &views)
{
    static const QRegularExpression bracketed(R"(^\(\p{L}{2,4}\)[.,\p{L}]?$)");
    if (crop.words.size()!=1 || word.layoutBlock || word.geometryInferred || word.reviewed ||
        !word.scripts.isEmpty() || word.text!=word.originalText || !word.alternative.text.isEmpty() ||
        word.confidence<0 || word.confidence>=65 || !bracketed.match(word.text).hasMatch() ||
        !(QRegion(word.bounds)-crop.shape).isEmpty()) return {};
    const auto box=word.bounds;
    auto parts=inkComponents(gray,box,145);
    if (parts.size()<4 || parts.size()>8) return {};
    std::ranges::sort(parts,{},&QRect::left);
    QVector<int> brackets;
    for (int i=0;i<parts.size();++i)
        if (parts[i].height()>=.8*box.height() && parts[i].width()<=.35*box.height())
            brackets.append(i);
    if (brackets.size()!=2) return {};
    const int left=brackets[0], right=brackets[1];
    if ((left!=0 && left!=2) || right-left<3 || right-left>5 ||
        parts.size()-right>(left ? 1 : 2)) return {};
    const QRect inside(QPoint(parts[left].right()+1,box.top()),QPoint(parts[right].left()-1,box.bottom()));
    QVector<QRect> letters;
    // Merge detached dots above the stems. A tall bracket locates the
    // line's middle even when the base descends below that line.
    for (int i=left+1;i<right;++i) {
        const auto part=parts[i];
        if (!inside.contains(part)) return {};
        if (!letters.isEmpty() && part.height()<=.22*box.height() && part.bottom()<letters.last().top() &&
            part.center().x()<=letters.last().right()+1)
            letters.last() |= part;
        else letters.append(part);
    }
    if (letters.size()!=2) return {};
    const auto body=letters[0], mark=letters[1];
    if (body.height()<.55*box.height() || mark.height()>.75*body.height() ||
        mark.top()<box.top()+.3*box.height() || mark.bottom()<box.top()+.78*box.height() ||
        mark.center().y()<body.center().y()+.09*box.height()) return {};
    Argument result{body,mark,{},int(views.size())};
    views.append(inside);
    if (left==2) {
        result.prefixMark=parts[1];
        result.prefix=views.size();
        views.append(parts[0]|parts[1]);
    }
    return result;
}

void markSubscript(core::OcrWord &word, int pos, QRect mark)
{
    mark.translate(-word.bounds.topLeft());
    const double w=word.bounds.width(), h=word.bounds.height();
    word.scripts.append({pos,1,{mark.x()/w,mark.y()/h,mark.width()/w,mark.height()/h},
                         core::ScriptPosition::Subscript});
    word.readingEngine=inlineMathEngine;
}

// Match a repeated operand in two independent places, e.g. a variable
// printed on its own and then again as the argument of a function.
bool sameInk(const QImage &gray, QRect a, QRect b)
{
    if (std::abs(a.height()-b.height())>.2*a.height()+1 ||
        std::abs(a.width()-b.width())>.2*a.width()+1) return false;
    const auto shape=[&](QRect rect) {
        return gray.copy(rect).scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    };
    const auto first=shape(a), second=shape(b);
    int total=0;
    for (int y=0;y<12;++y)
        for (int x=0;x<12;++x)
            total+=std::abs(first.constScanLine(y)[x]-second.constScanLine(y)[x]);
    return total<40*144;
}

QString pairText(const QString &latex)
{
    static const QRegularExpression pair(R"(^(\\[a-zA-Z]+|\p{L})\s*_\{(\\[a-zA-Z]+|[\p{L}\d])\}$)");
    const auto m=pair.match(latex);
    if (!m.hasMatch()) return {};
    const auto base=core::unicodeMath(m.captured(1)), mark=core::unicodeMath(m.captured(2));
    if (!base || base->size()!=1 || !base->front().isLetter() || !mark || mark->size()!=1) return {};
    return *base+*mark;
}

// Check the proposed letter against two distinct printed instances.
// Each reference must agree in the original text, standard formula OCR,
// inner neural reading and measured position. Never use a repaired sign
// as a reference for another correction.
bool repeatedBracketPair(const core::OcrPage &page, const QVector<InlineMathCrop> &crops,
    const QVector<Argument> &arguments, const QJsonArray &outputs, const QImage &gray,
    const core::OcrWord &target, QRect pair, const QString &latex)
{
    const auto letters=pairText(latex);
    if (letters.size()!=2 || !letters[1].isLetter()) return false;
    QRect seen;
    for (int j=0; j<arguments.size(); ++j) {
        const auto &arg=arguments[j];
        if (arg.inside<0 || arg.prefix>=0 || crops[j].words.size()!=1 ||
            !crops[j].standardReading.text.startsWith("("+latex+")")) continue;
        const auto &word=page.words[crops[j].words.first()];
        if (word.layoutBlock || word.reviewed || !word.originalText.startsWith("("+letters+")") ||
            word.bounds.intersects(target.bounds) || word.bounds.intersects(seen) ||
            word.bold!=target.bold || word.italic!=target.italic) continue;
        const auto check=outputs[arg.inside].toObject();
        const auto readings=check["readings"].toArray();
        if (readings.isEmpty()) continue;
        const auto best=readings.first().toObject();
        if (check["math"].toDouble()<.98 || best["confidence"].toDouble()<.8 ||
            best["text"].toString()!=latex) continue;
        const auto ref=arg.body | arg.mark;
        if (!sameInk(gray,pair,{ref.left(),word.bounds.top(),ref.width(),word.bounds.height()})) continue;
        if (!seen.isEmpty()) return true;
        seen=word.bounds;
    }
    return false;
}

void correctFormulaIndex(core::OcrWord &word, int pos, QChar letter)
{
    auto corrected=word.text;
    corrected[pos]=letter;
    word.alternative={word.readingEngine,word.text,{corrected},true,{}};
    word.text=word.originalText=corrected;
    word.readingEngine=inlineMathEngine;
}

void checkRepeatedArguments(core::OcrPage &page, const QVector<InlineMathCrop> &crops,
    const QVector<Argument> &arguments, const QVector<QRegion> &views, const QJsonArray &outputs,
    const QImage &gray, const BookSubscripts &book)
{
    for (int i=0;i<arguments.size();++i) {
        const auto &arg=arguments[i];
        if (arg.prefix<0 || !crops[i].standardReading.text.isEmpty()) continue;
        auto &word=page.words[crops[i].words.first()];
        if (word.confidence>=40 || word.alternative.engine!=inlineMathEngine ||
            !word.text.endsWith(')') || outputs[i].toObject()["math"].toDouble()<.98) continue;
        const auto head=outputs[arg.prefix].toObject(), inner=outputs[arg.inside].toObject();
        const auto prefix=selectReading(head,views[arg.prefix].boundingRect(),gray,&book,word);
        const auto operand=selectReading(inner,views[arg.inside].boundingRect(),gray,&book,word);
        if (head["math"].toDouble()<.98 || prefix.confidence<.8 || prefix.support<1 || !operand.strong ||
            word.alternative.text!=prefix.text+"("+operand.text+")") continue;
        const auto start=pairText(prefix.text), end=pairText(operand.text);
        if (start.isEmpty() || end.isEmpty()) continue;
        for (int j=0;j<crops.size();++j) {
            const auto &crop=crops[j];
            if (crop.words.size()!=1 || crop.standardReading.text!=operand.text || !crop.originalBox.isEmpty()) continue;
            auto &other=page.words[crop.words.first()];
            if (other.layoutBlock || other.reviewed || other.geometryInferred || other.text!=other.originalText ||
                !other.scripts.isEmpty() ||
                other.confidence<0 || other.confidence>=65 || other.bounds.intersects(word.bounds) ||
                crop.shape!=QRegion(other.bounds) || other.alternative.engine!=inlineMathEngine ||
                other.alternative.text!=operand.text || !other.text.startsWith(end[0])) continue;
            // Text OCR can split a single wide symbol such as infinity
            // into two letters. Never remove digits or punctuation.
            if ((other.text.size()!=2 && (other.text.size()!=3 || !end[1].isSymbol() ||
                    arg.mark.width()<1.5*arg.mark.height() || !other.text[2].isLetter())) ||
                !other.text[1].isLetter()) continue;
            const auto standalone=selectReading(outputs[j].toObject(),other.bounds,gray,&book,other);
            if (!standalone.strong || standalone.text!=operand.text) continue;
            auto parts=inkComponents(gray,other.bounds);
            std::ranges::sort(parts,{},&QRect::left);
            if (parts.size()!=2 || parts[1].bottom()<=parts[0].bottom() ||
                parts[1].center().y()<=parts[0].center().y()+.2*parts[0].height() ||
                !sameInk(gray,parts[0],arg.body) || !sameInk(gray,parts[1],arg.mark)) continue;
            other.text=other.originalText=end;
            other.alternative={};
            markSubscript(other,1,parts[1]);
            word.text=word.originalText=start+"("+end+")";
            word.alternative={};
            markSubscript(word,1,arg.prefixMark);
            markSubscript(word,4,arg.mark);
            break;
        }
    }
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
    const QImage &image, const QVector<InlineMathCrop> &crops, const BookSubscripts *book, std::stop_token stop,
    QVector<PendingInlinePair> *pending)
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
    QVector<Argument> arguments(crops.size());
    QImage gray;
    for (const auto &crop : crops) views.append(crop.shape);
    for (int i=0; i<crops.size(); ++i) {
        const auto &word=page.words[crops[i].words.first()];
        if (word.text.startsWith('(')) {
            if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
            arguments[i]=argumentViews(gray,word,crops[i],views);
        }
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
    QJsonObject hints;
    if (book && (!book->examples.isEmpty() || !book->powers.isEmpty())) {
        if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
        for (int i=0;i<crops.size();++i) {
            const auto &crop=crops[i];
            if (crop.formulaIndex>=0 || crop.words.size()!=1) continue;
            const auto &word=page.words[crop.words.first()];
            for (int view : {i,originals[i]}) {
                if (view<0 || views[view].rectCount()!=1) continue;
                const auto hint=bookPairCandidate(gray,views[view].boundingRect(),word,page.number,*book,true);
                if (!hint.isEmpty()) hints.insert(QString::number(view),hint);
            }
        }
    }
    auto env=QProcessEnvironment::systemEnvironment();
    env.insert("YAGF_INLINE_PAIR_HINTS",QString::fromUtf8(QJsonDocument(hints).toJson(QJsonDocument::Compact)));
    process.setProcessEnvironment(env);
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
    for (int i=0; i<crops.size(); ++i) {
        const auto &crop=crops[i];
        auto &anchor=page.words[crop.words.first()];
        if (anchor.reviewed || anchor.text!=anchor.originalText || !anchor.alternative.text.isEmpty()) continue;
        // The inline alphabet cannot encode accents. Keep a decorated reading
        // from the formula pass for review, even with a strong plain book match.
        static const QRegularExpression accent(
            R"(\\(?:hat|widehat|bar|overline|underline|vec|dot|ddot|tilde|widetilde)(?![a-zA-Z]))");
        const auto &standard=crop.standardReading;
        if (crop.words.size()==1 && !anchor.layoutBlock && standard.formula &&
            standard.sourceTokens==QStringList{anchor.text} && standard.text.contains(accent)) {
            anchor.alternative=standard;
            continue;
        }
        const auto output=outputs[i].toObject();
        if (crop.formulaIndex>=0) {
            // Only a single index can change. Keep the rest of the formula
            // byte-for-byte, with the original available for review.
            const int pos=crop.formulaIndex;
            if (!anchor.layoutBlock || pos<3 || pos+1>=anchor.text.size() ||
                !likelyMath(output) || output["math"].toDouble()<.98) continue;
            const auto part=selectReading(output,crop.shape.boundingRect(),gray,nullptr,anchor);
            const auto readings=output["readings"].toArray();
            const bool clear=output["math"].toDouble()>=.99 &&
                std::ranges::none_of(readings,[&](const auto &entry) {
                    const auto other=entry.toObject();
                    return other["text"].toString()!=part.text &&
                        other["confidence"].toDouble()>part.confidence-.10;
                });
            if (anchor.text[pos]=='+' || anchor.text[pos]=='-') {
                if (clear && part.confidence>=.75 && part.text.size()==5 &&
                    part.text.startsWith(anchor.text.mid(pos-3,3)) &&
                    repeatedBracketPair(page,crops,arguments,outputs,gray,anchor,
                                        crop.shape.boundingRect(),part.text))
                    correctFormulaIndex(anchor,pos,part.text[3]);
                continue;
            }
            if (anchor.text.mid(pos-2,4)!="_{1}" || part.confidence<.8 ||
                part.text!=anchor.text.mid(pos-3,1)+"_{i}") continue;
            if (clear && book && !gray.isNull() && readings.first().toObject()["stem"].toBool() &&
                confirmsMissingDot(page,anchor,gray,crop.shape.boundingRect(),anchor.text[pos-3],*book)) {
                correctFormulaIndex(anchor,pos,'i');
                continue;
            }
            auto alternative=anchor.text.mid(2,anchor.text.size()-4);
            alternative[pos-2]='i';
            anchor.alternative={inlineMathEngine,alternative,{anchor.text},true,{}};
            continue;
        }
        auto &arg=arguments[i];
        if (arg.inside>=0 && arg.prefix<0 && anchor.text.size()>=4 && anchor.text[3]==')') {
            const auto inner=outputs[arg.inside].toObject();
            const auto pair=selectReading(inner,views[arg.inside].boundingRect(),gray,book,anchor);
            const auto expected=anchor.text.mid(1,1)+"_{"+anchor.text.mid(2,1)+"}";
            // All three transcriptions agree on the characters. Only the
            // formatting of the inner index can change. Keep the uncertain
            // suffix and the full standard alternative for the reviewer.
            if (inner["math"].toDouble()>=.98 && pair.confidence>=.8 && pair.text==expected &&
                crop.standardReading.text.startsWith("("+expected+")")) {
                markSubscript(anchor,2,arg.mark);
                anchor.alternative=crop.standardReading;
                continue;
            }
        }
        if (!likelyMath(output) && originals[i]<0) continue;
        auto best=selectReading(output,crop.shape.boundingRect(),gray,book,anchor,
                                hints.value(QString::number(i)).toString());
        if (originals[i]>=0) {
            // Recovering a stroke cannot turn rejected prose into a formula.
            // Compare the two views against their own book evidence.
            const auto original=outputs[originals[i]].toObject();
            if (!likelyMath(original)) continue;
            const auto before=selectReading(original,crop.originalBox,gray,book,anchor,
                                            hints.value(QString::number(originals[i])).toString());
            if (before.text!=best.text || original["math"].toDouble()<.98) arg.prefix=-1;
            const bool agree=best.strong && before.strong && best.text==before.text;
            if (before.support>best.support ||
                (before.support==best.support && before.confidence>best.confidence))
                best=before;
            best.strong=agree;
        }
        auto text=best.text;
        if (text.isEmpty()) continue;
        // A genuine prime is easily mistaken for a tiny raised letter.
        // Keep confident native primes out of the queue on weak evidence.
        static const QRegularExpression prime(R"(^\p{L}['’′]{1,2}[.,]?$)");
        if (crop.words.size()==1 && anchor.confidence>=80 && !best.strong &&
            text.contains("^{") && prime.match(anchor.text).hasMatch()) continue;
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
    if (book && !gray.isNull())
        checkRepeatedArguments(page,crops,arguments,views,outputs,gray,*book);
    if (pending) for (int i=0; i<crops.size() && pending->size()<128; ++i) {
        const auto &crop=crops[i];
        if (crop.words.size()!=1 || crop.formulaIndex>=0 || !crop.measured.run.isEmpty()) continue;
        const auto &word=page.words.at(crop.words.first());
        // Only replay readings of exactly the same, unmasked ink.
        if (crop.shape==QRegion(word.bounds))
            rememberPair(word,outputs[i].toObject(),*pending);
    }
    return {};
}
}
