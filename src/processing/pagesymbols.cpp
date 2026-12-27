#include "pagesymbols.h"
#include "formulagrowth.h"
#include "formulatext.h"

#include <QRegularExpression>
#include <algorithm>
#include <cmath>

namespace yagf::processing {
namespace {
using core::OcrWord;
using core::ScriptPosition;

bool mathOperand(const OcrWord &word)
{
    if (!word.inlineScripts().empty() || !core::mathTextSpans(word.text).isEmpty()) return true;
    static const QRegularExpression notation(
        QStringLiteral(R"(^[\p{L}]\p{N}*[,.;]?$|[\p{L}\d][,;]?\(|\)|[_^=∑∫])"));
    return notation.match(word.text).hasMatch();
}

bool betweenOperands(const core::OcrPage &page, int i)
{
    if (i<=0 || i+1>=page.words.size()) return false;
    const auto &word = page.words[i];
    for (int j : {i-1,i+1}) {
        const auto &other = page.words[j];
        if (other.block!=word.block || other.paragraph!=word.paragraph || other.line!=word.line ||
            !mathOperand(other)) return false;
        const int gap = j<i ? word.bounds.left()-other.bounds.right() : other.bounds.left()-word.bounds.right();
        if (gap<0 || gap>2*word.bounds.height()) return false;
    }
    return true;
}

// The wave above an equals sign forms a taller top band. A real currency
// symbol has a vertical stroke joining the bands.
bool congruenceSign(const QImage &gray, QRect box)
{
    auto parts = inkComponents(gray,box);
    if (parts.size()!=3) return false;
    std::ranges::sort(parts,{},&QRect::top);
    const auto &wave = parts[0], &upper = parts[1], &lower = parts[2];
    if (wave.width()<8 || wave.width()<.8*box.width() || wave.height()<.22*wave.width() ||
        wave.height()>.55*wave.width() || wave.bottom()>=upper.top() || upper.bottom()>=lower.top()) return false;
    for (auto bar : {upper,lower})
        if (bar.width()<.8*wave.width() || bar.height()>.2*bar.width() ||
            std::abs(bar.center().x()-wave.center().x())>.14*wave.width()) return false;
    return lower.bottom()-wave.top()>=.55*wave.width();
}

struct Pair {
    QRect base, index, stem;
    bool dotted;
};

QVector<Pair> loweredPairs(const QImage &gray, QRect bounds)
{
    if (!gray.rect().contains(bounds) || bounds.height()<9 || bounds.height()>300 ||
        bounds.width()>4096) return {};
    auto parts = inkComponents(gray,bounds);
    if (parts.size()>160) return {};
    std::ranges::sort(parts,{},&QRect::left);
    QVector<Pair> result;
    for (QRect base : parts) {
        const double h = base.height();
        if (h<9 || h<.35*bounds.height() || base.width()<.34*h || base.width()>1.55*h) continue;
        for (QRect index : parts) {
            const int gap = index.left()-base.right()-1;
            if (gap>.31*h) break;
            const double shift = (index.bottom()-base.bottom())/h;
            if (gap<-.20*h || shift<.10 || shift>.54 || index.height()<.32*h || index.height()>.82*h ||
                index.width()<.15*h || index.width()>.9*h || index.top()<base.top()+.35*h ||
                index.center().y()<base.center().y()+.2*h) continue;
            const auto stem = index;
            bool dotted = false;
            if (index.height()<=.55*h && index.width()<=.45*h) {
                for (QRect dot : parts) {
                    if (dot.width()>.22*h || dot.height()>.21*h || dot.bottom()>=index.top()-1 ||
                        index.top()-dot.bottom()>.32*h || dot.center().x()<index.left() ||
                        dot.center().x()>index.right()) continue;
                    dotted = true;
                    index |= dot;
                    break;
                }
            }
            result.append({base,index,stem,dotted});
            break;
        }
    }
    return result;
}

// Compare both the shape and the vertical placement. Two different indices
// can share the same bounding box, and an italic i can be narrower than a 1.
struct Sample {
    QChar value;
    QImage base, index;
    double aspect, shift;
    bool dotted;
};

Sample sample(const QImage &gray, const Pair &pair, QChar value = {})
{
    const auto normalized = [&](QRect box) {
        return gray.copy(box).scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    };
    return {value,normalized(pair.base),normalized(pair.index),
            pair.index.width()/double(pair.index.height()),
            (pair.index.bottom()-pair.base.bottom())/double(pair.base.height()),pair.dotted};
}

double difference(const QImage &left, const QImage &right)
{
    int sum=0;
    for (int y=0; y<left.height(); ++y)
        for (int x=0; x<left.width(); ++x)
            sum += std::abs(left.constScanLine(y)[x]-right.constScanLine(y)[x]);
    return sum/double(left.width()*left.height());
}

using Examples = QHash<QChar,QVector<Sample>>;
void learnFormula(const QImage &gray, const OcrWord &word, const QString &source, Examples &examples)
{
    // Require one-to-one left-to-right correspondence. Multi-character indices,
    // fractions and multiple rows cannot be aligned safely by this method.
    static const QRegularExpression subscript(
        QStringLiteral(R"((?<![\\a-zA-Z])([a-zA-Z])\s*_\s*(?:\{\s*(\\[a-zA-Z]+|[\p{L}\d])\s*\}|(\\[a-zA-Z]+|[\p{L}\d])))"));
    if (!source.contains('_') || source.contains("\\frac") || source.contains("\\\\") ||
        source.contains('\n') || (word.confidence>=0 && word.confidence<65 && !word.reviewed)) return;
    const auto pairs = loweredPairs(gray,word.bounds);
    if (pairs.isEmpty() || pairs.size()!=source.count('_')) return;
    QVector<QPair<QChar,QChar>> labels;
    auto matches = subscript.globalMatch(source);
    while (matches.hasNext()) {
        const auto match = matches.next();
        auto value = core::unicodeMath(match.captured(2)+match.captured(3));
        if (!value || value->size()!=1 || !value->front().isLetterOrNumber()) return;
        labels.append({match.captured(1).front(),value->front()});
    }
    if (labels.size()!=pairs.size()) return;
    for (int i=0; i<pairs.size(); ++i) {
        const auto [base,value] = labels[i];
        auto &list = examples[base];
        if (list.size()<48) list.append(sample(gray,pairs[i],value));
    }
}

QChar closestIndex(const Sample &target, const QVector<Sample> &examples)
{
    QHash<QChar,double> scores;
    for (const auto &other : examples) {
        if (target.dotted!=other.dotted || std::abs(target.shift-other.shift)>.115 ||
            std::abs(target.aspect-other.aspect)>.34*other.aspect) continue;
        const double baseError = difference(target.base,other.base);
        const double indexError = difference(target.index,other.index);
        if (baseError>49 || indexError>48) continue;
        const double score = indexError + .35*baseError + 90*std::abs(target.shift-other.shift);
        scores[other.value] = std::min(score,scores.value(other.value,100.));
    }
    if (scores.isEmpty()) return {};
    const auto best = std::min_element(scores.cbegin(),scores.cend());
    for (auto it=scores.cbegin(); it!=scores.cend(); ++it)
        if (it!=best && it.value()<best.value()+8) return {};
    return best.key();
}

void applyIndex(OcrWord &word, int pos, QChar value, QRect index, bool insert)
{
    for (const auto &glyph : std::as_const(word.scripts)) {
        if (glyph.start>pos || glyph.start+glyph.length<=pos) continue;
        if (glyph.length!=1 || glyph.position!=ScriptPosition::Subscript || insert) return;
    }
    if (insert) {
        word.text.insert(pos,value);
        for (auto &glyph : word.scripts) if (glyph.start>=pos) ++glyph.start;
    } else {
        word.text[pos]=value;
        word.scripts.removeIf([&](const auto &g){return g.start==pos;});
    }
    word.originalText = word.text;
    const double w=word.bounds.width(), h=word.bounds.height();
    index.translate(-word.bounds.topLeft());
    word.scripts.append({pos,1,{index.x()/w,index.y()/h,index.width()/w,index.height()/h},ScriptPosition::Subscript});
    std::ranges::sort(word.scripts,{},&core::ScriptGlyph::start);
}

// At low resolution an i may lose its dot altogether. Only compare short
// stems in an index slot with dotted examples independently found on the page.
bool matchesDottedIndex(const QImage &gray, const Pair &pair, const Sample &target,
                        const QVector<Sample> &bases, const QVector<QImage> &stems)
{
    const double height = pair.base.height();
    if (stems.isEmpty() || pair.stem.height()>.55*height || pair.stem.width()>.42*height ||
        pair.stem.width()<.45*pair.stem.height() || target.shift>.32 ||
        std::ranges::none_of(bases,[&](const auto &b){return difference(target.base,b.base)<42;})) return false;
    const auto shape = gray.copy(pair.stem).scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
    return std::ranges::any_of(stems,[&](const auto &s){return difference(shape,s)<(pair.dotted ? 46 : 36);});
}

void refineIndices(const QImage &gray, OcrWord &word, const Examples &examples, const QVector<QImage> &stems)
{
    if (word.text.size()<2 || word.text.size()>48 ||
        std::ranges::none_of(word.text,[&](QChar c){return examples.contains(c);})) return;
    const auto pairs = loweredPairs(gray,word.bounds);
    if (pairs.isEmpty()) return;
    // Work from right to left so recovering a missing index before a
    // parenthesis does not invalidate later script offsets.
    int right = word.bounds.right()+1;
    for (int i=word.text.size()-2; i>=0; --i) {
        const auto base = word.text[i];
        const auto found = examples.constFind(base);
        if (found==examples.cend()) continue;
        const QChar native = word.text[i+1];
        const bool insert = native=='(';
        if (!insert && !native.isLetterOrNumber() && native!=',' && native!=';') continue;
        if (!insert && i+2<word.text.size() && word.text[i+2].isLetterOrNumber()) continue;
        if (i && word.text[i-1].isLetter() && !(base.isUpper() && word.text[i-1].isUpper())) continue;
        const auto expected = word.bounds.left()+double(i)*word.bounds.width()/word.text.size();
        for (const auto &pair : pairs) {
            if (pair.index.right()>=right || std::abs(pair.base.left()-expected)>.75*pair.base.height()) continue;
            const auto target = sample(gray,pair);
            auto value = closestIndex(target,found.value());
            if (value.isNull() && QStringLiteral("i,;").contains(native) &&
                (pair.dotted || (i+2<word.text.size() && word.text[i+2]=='(')) &&
                matchesDottedIndex(gray,pair,target,found.value(),stems)) value='i';
            if (value.isNull()) continue;
            // Keep distinct numeric indices such as H_0 and H_2. An ambiguous
            // digit can still be a Greek letter if the printed shape agrees.
            if (native.isDigit() && native!=value && value.isDigit()) continue;
            if (insert && !std::ranges::any_of(inkComponents(gray,word.bounds),[&](QRect b) {
                    const int gap=b.left()-pair.index.right()-1;
                    return gap>=0 && gap<.5*pair.base.height() && b.height()>pair.base.height();
                })) continue;
            applyIndex(word,i+1,value,pair.index,insert);
            right=pair.base.left();
            break;
        }
    }
}

// A raised minus and its digit are sometimes split into a baseline tilde
// and a superscript. Require a horizontal stroke at the digit's midline.
void refineNegativePower(const QImage &gray, OcrWord &word, const QSet<QChar> &inverseBases)
{
    if (!word.text.contains('~')) return;
    for (auto &glyph : word.scripts) {
        const int pos = glyph.start;
        if (pos<2 || glyph.length!=1 || glyph.position!=ScriptPosition::Superscript ||
            word.text[pos-1]!='~' || !word.text[pos-2].isLetter() ||
            std::ranges::any_of(word.scripts,[&](const auto &g){return g.start<pos && g.start+g.length>=pos;})) continue;
        const auto digit = glyph.imageBox(word.bounds).toRect();
        const double h = digit.height();
        if (h<6 || digit.bottom()>word.bounds.center().y()+.16*h) continue;
        if (!word.text[pos].isDigit() && !(word.text[pos]=='\'' && digit.width()<=.6*h &&
            inverseBases.contains(word.text[pos-2]))) continue;
        const QRect area = QRect(digit.left()-qRound(2*h),digit.top(),qRound(2*h),digit.height()) & word.bounds;
        for (const auto &bar : inkComponents(gray,area)) {
            if (bar.width()<.6*h || bar.width()>1.5*h || bar.width()<4*bar.height() ||
                digit.left()-bar.right()-1>.55*h || std::abs(bar.center().y()-digit.center().y())>.25*h) continue;
            word.text[pos-1] = QChar(0x2212);
            if (word.text[pos]=='\'') word.text[pos]='1';
            word.originalText = word.text;
            const auto ink = (bar|digit).translated(-word.bounds.topLeft());
            const double w=word.bounds.width(), height=word.bounds.height();
            glyph = {pos-1,2,{ink.x()/w,ink.y()/height,ink.width()/w,ink.height()/height},ScriptPosition::Superscript};
            break;
        }
    }
}
}

bool suspiciousRelation(const core::OcrPage &page, int index)
{
    const auto &text = page.words[index].text;
    return text.size()==1 && text.front().category()==QChar::Symbol_Currency &&
        betweenOperands(page,index);
}

void refinePageSymbols(core::OcrPage &page, const QImage &image, std::stop_token stop)
{
    if (page.words.isEmpty() || image.isNull()) return;
    const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    Examples examples;
    QVector<QImage> stems;
    QSet<QChar> inverseBases;
    bool congruence = false;
    for (const auto &word : std::as_const(page.words)) {
        if (stop.stop_requested()) return;
        if (!word.layoutBlock && word.latexText.isEmpty()) {
            const auto scripts = word.inlineScripts();
            for (const auto &glyph : scripts)
                if (glyph.position==ScriptPosition::Superscript && glyph.start>=2 &&
                    word.text.mid(glyph.start-1,2)=="~1") inverseBases.insert(word.text[glyph.start-2]);
            if (stems.size()<24 && scripts.size()==1 && scripts.front().position==ScriptPosition::Subscript &&
                scripts.front().length==1 && word.text[scripts.front().start]=='i') {
                const auto box = scripts.front().imageBox(word.bounds);
                for (const auto &pair : loweredPairs(gray,word.bounds)) {
                    if (pair.dotted && box.contains(pair.stem.center()))
                        stems.append(gray.copy(pair.stem).scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation));
                }
            }
            continue;
        }
        const auto source = core::formulaSourceText(word);
        static const QRegularExpression inverse(R"(([a-zA-Z])\s*\^\s*\{\s*[-−]\s*1\s*\})");
        auto powers = inverse.globalMatch(source);
        while (powers.hasNext()) inverseBases.insert(powers.next().captured(1).front());
        congruence |= source.contains("\\cong") || source.contains(QChar(0x2245));
        learnFormula(gray,word,source,examples);
    }
    for (int i=0; i<page.words.size(); ++i) {
        if (stop.stop_requested()) return;
        auto &word = page.words[i];
        if (word.reviewed || word.layoutBlock || word.geometryInferred || word.text!=word.originalText ||
            !word.latexText.isEmpty() || !word.alternative.text.isEmpty() || word.bounds.isEmpty() ||
            !gray.rect().contains(word.bounds) || !core::mathTextSpans(word.text).isEmpty()) continue;
        if (!examples.isEmpty()) refineIndices(gray,word,examples,stems);
        refineNegativePower(gray,word,inverseBases);
        const bool candidate = suspiciousRelation(page,i) ||
            (congruence && (word.text=="=" || word.text=="&" || word.text=="12") && betweenOperands(page,i));
        if (candidate && congruenceSign(gray,word.bounds)) {
            word.text = word.originalText = QStringLiteral("≅");
            word.scripts.clear();
        }
    }
}
}
