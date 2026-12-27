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

// A raised mark must be to the right of the letter. A hat, dot or bar
// centered above the body belongs to that letter, even next to an exponent.
QVector<Pair> raisedPairs(const QImage &gray, QRect bounds)
{
    if (!gray.rect().contains(bounds) || bounds.height()<9 || bounds.height()>300 ||
        bounds.width()>4096) return {};
    auto parts = inkComponents(gray,bounds);
    if (parts.size()>160) return {};
    std::ranges::sort(parts,{},&QRect::left);
    QVector<Pair> pairs;
    for (QRect base : parts) {
        const double h = base.height();
        if (h<8 || h<.40*bounds.height() || base.width()<.32*h || base.width()>1.55*h) continue;
        for (QRect mark : parts) {
            const int gap = mark.left()-base.right()-1;
            if (gap>.38*h) break;
            const double lift = (base.bottom()-mark.bottom())/h;
            if (gap<-.12*h || lift<.36 || lift>1.05 || mark.top()>base.top()+.06*h ||
                mark.height()<.20*h || mark.height()>.83*h || mark.width()<.15*h ||
                mark.width()>1.10*h || mark.width()>2.2*mark.height()) continue;
            pairs.append({base,mark,mark,false});
            break;
        }
    }
    return pairs;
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

// Only learn from unambiguous single-glyph powers. Reject an entire
// formula if its exponents cannot be paired with the ink in reading order.
void learnPowers(const QImage &gray, const OcrWord &word, QString source, Examples &powers)
{
    if (!source.contains('^') || source.contains("\\frac") || source.contains("\\\\") ||
        source.contains('\n') || (word.confidence>=0 && word.confidence<65 && !word.reviewed)) return;
    const auto pairs = raisedPairs(gray,word.bounds);
    if (pairs.isEmpty() || pairs.size()!=source.count('^')) return;
    // Both \mathcal{D} and the older {\cal D} denote one printed base.
    static const QRegularExpression decorated(R"(\\(?:hat|bar|tilde|mathcal|mathit|mathrm|mathbf|mathbb)\{(\p{L})\})");
    static const QRegularExpression styled(R"(\{\\(?:cal|it|rm|bf)\s+(\p{L})\})");
    static const QRegularExpression power(
        R"((?<![\\a-zA-Z])(\\[a-zA-Z]+|\p{L})\s*\^\s*(?:\{\s*(\\[a-zA-Z]+|[\p{L}\d*])\s*\}|([\p{L}\d*])))");
    // Keep the letter separate from an adjacent command such as \times.
    source.replace(decorated," \\1").replace(styled," \\1");
    auto matches = power.globalMatch(source);
    QVector<QPair<QChar,QChar>> labels;
    while (matches.hasNext()) {
        const auto m = matches.next();
        auto base = core::unicodeMath(m.captured(1));
        auto raw = m.captured(2)+m.captured(3);
        auto value = core::unicodeMath(raw=="\\ast" || raw=="\\star" ? QStringLiteral("*") : raw);
        if (!base || base->size()!=1 || !base->front().isLetter() || !value || value->size()!=1 ||
            !(value->front().isLetterOrNumber() || value->front()=='*')) return;
        labels.append({base->front(),value->front()});
    }
    if (labels.size()!=pairs.size()) return;
    for (int i=0; i<pairs.size(); ++i) {
        const auto [base,value] = labels[i];
        auto &list = powers[base];
        if (list.size()<48) list.append(sample(gray,pairs[i],value));
    }
}

void learnNativePower(const QImage &gray, const OcrWord &word, Examples &powers)
{
    if (word.scripts.size()!=1 || word.text.size()<2 || word.text.size()>3 ||
        !word.text.front().isLetter() || !word.text[1].isDigit() ||
        (word.text.size()==3 && !QStringLiteral(".,)").contains(word.text.back())) ||
        (!word.reviewed && (word.text!=word.originalText || word.confidence<65))) return;
    const auto &script = word.scripts.first();
    if (script.start!=1 || script.length!=1 || script.position!=ScriptPosition::Superscript) return;
    const auto pairs = raisedPairs(gray,word.bounds);
    if (pairs.size()!=1 || !script.imageBox(word.bounds).contains(pairs[0].index.center())) return;
    auto &list = powers[word.text.front()];
    if (list.size()<48) list.append(sample(gray,pairs.front(),word.text[1]));
}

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

void applyIndex(OcrWord &word, int pos, QChar value, QRect index, bool insert,
                ScriptPosition position = ScriptPosition::Subscript)
{
    for (const auto &glyph : std::as_const(word.scripts)) {
        if (glyph.start>pos || glyph.start+glyph.length<=pos) continue;
        if (glyph.length!=1 || glyph.position!=position || insert) return;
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
    word.scripts.append({pos,1,{index.x()/w,index.y()/h,index.width()/w,index.height()/h},position});
    std::ranges::sort(word.scripts,{},&core::ScriptGlyph::start);
}

void refinePower(const QImage &gray, OcrWord &word, const Examples &powers)
{
    // Restrict edits to one isolated operand. Quotes in prose and real
    // primes survive unless both printed glyphs match a page example.
    static const QRegularExpression token(
        QStringLiteral(R"(^([\p{L}$])(\$?)([0-9lI'’”"?*]?)([.,;:)]|[x×])?$)"));
    if (word.text.isEmpty() || word.text.size()>4 || word.scripts.size()>1) return;
    const auto match = token.match(word.text);
    if (!match.hasMatch()) return;
    const auto base = word.text.front();
    const auto tail = match.captured(3);
    const auto suffix = match.captured(4);
    const bool extra = !match.captured(2).isEmpty();
    const bool ambiguous = base=='$' || base=='A' || (tail=="*" && word.confidence<60);
    if (!ambiguous && !powers.contains(base)) return;
    if (extra && (tail.isEmpty() || !tail.front().isDigit())) return;
    if (!word.scripts.isEmpty()) {
        const auto &s = word.scripts.front();
        if (s.start!=1+int(extra) || s.length!=1 || s.position!=ScriptPosition::Superscript) return;
    }
    const auto pairs = raisedPairs(gray,word.bounds);
    if (pairs.size()!=1) return;
    const auto &pair = pairs.first();
    if (pair.base.left()-word.bounds.left()>.16*pair.base.height() ||
        (suffix.isEmpty() && word.bounds.right()-pair.index.right()>.18*pair.base.height())) return;
    const auto target = sample(gray,pair);
    QChar letter = base;
    QChar value = closestIndex(target,powers.value(base));
    if (value.isNull() && ambiguous) {
        for (auto it=powers.cbegin(); it!=powers.cend(); ++it) {
            if ((base=='$' && it.key()!='S') || (base=='A' && it.key()!=QChar(0x039b))) continue;
            const auto candidate = closestIndex(target,it.value());
            if (candidate.isNull()) continue;
            if (!value.isNull()) return;
            letter = it.key();
            value = candidate;
        }
    }
    if (value.isNull() || (tail=="*" && value!='*') ||
        (!tail.isEmpty() && tail.front().isDigit() && value!=tail.front()) ||
        ((tail=="l" || tail=="I") && value!='1')) return;
    if (extra) {
        if (inkComponents(gray,word.bounds).size()!=2) return;
        word.text.remove(1,1);
        word.scripts.clear();
    }
    word.text[0] = letter;
    applyIndex(word,1,value,pair.index,tail.isEmpty(),ScriptPosition::Superscript);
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

bool keepNativePower(const QImage &gray, const OcrWord &word, const OcrWord &formula)
{
    if (word.scripts.size()!=1 || word.text.size()<2 || word.text.size()>3 ||
        !word.text.front().isLetter() || (word.text.size()==3 && !QStringLiteral(".,").contains(word.text.back())) ||
        (word.text[1]!='*' && !word.text[1].isDigit() && !word.text[1].isLetter())) return false;
    if (word.reviewed || word.text!=word.originalText) return true;
    const auto &s = word.scripts.front();
    if (s.start!=1 || s.length!=1 || s.position!=ScriptPosition::Superscript ||
        (formula.bounds & word.bounds)!=word.bounds || formula.bounds.width()>word.bounds.width()*1.5 ||
        formula.bounds.height()>word.bounds.height()*1.5) return false;
    const auto pairs = raisedPairs(gray,formula.bounds);
    if (pairs.size()!=1 || !s.imageBox(word.bounds).contains(pairs[0].index.center()) ||
        inkComponents(gray,formula.bounds).size()!=word.text.size()) return false;
    auto reading = core::formulaSourceText(formula);
    reading.remove("\\(").remove("\\)").remove(' ');
    if (word.text[1]=='*' && !reading.contains('*') && !reading.contains("\\ast") && !reading.contains("\\star"))
        return true;
    if (word.confidence<85 || formula.confidence>word.confidence) return false;
    return !reading.startsWith(word.text.left(1)+"^") ||
        !reading.mid(2).contains(word.text[1]);
}

void refinePageSymbols(core::OcrPage &page, const QImage &image, std::stop_token stop)
{
    if (page.words.isEmpty() || image.isNull()) return;
    const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    Examples examples;
    Examples powers;
    QVector<QImage> stems;
    QSet<QChar> inverseBases;
    bool congruence = false;
    for (const auto &word : std::as_const(page.words)) {
        if (stop.stop_requested()) return;
        if (!word.layoutBlock && word.latexText.isEmpty()) {
            learnNativePower(gray,word,powers);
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
        auto inverses = inverse.globalMatch(source);
        while (inverses.hasNext()) inverseBases.insert(inverses.next().captured(1).front());
        congruence |= source.contains("\\cong") || source.contains(QChar(0x2245));
        learnFormula(gray,word,source,examples);
        learnPowers(gray,word,source,powers);
    }
    for (int i=0; i<page.words.size(); ++i) {
        if (stop.stop_requested()) return;
        auto &word = page.words[i];
        if (word.reviewed || word.layoutBlock || word.geometryInferred || word.text!=word.originalText ||
            !word.latexText.isEmpty() || !word.alternative.text.isEmpty() || word.bounds.isEmpty() ||
            !gray.rect().contains(word.bounds) || !core::mathTextSpans(word.text).isEmpty()) continue;
        if (!examples.isEmpty()) refineIndices(gray,word,examples,stems);
        if (!powers.isEmpty()) refinePower(gray,word,powers);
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
