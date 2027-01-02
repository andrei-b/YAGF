#include "pagesymbols.h"
#include "scriptanalysis.h"
#include "inlinemathreader.h"
#include "formulagrowth.h"
#include "pageformulaink.h"
#include "symbolshape.h"
#include "formulatext.h"

#include <QRegularExpression>
#include <QMap>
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

bool sameLine(const OcrWord &a, const OcrWord &b)
{
    return a.block==b.block && a.paragraph==b.paragraph && a.line==b.line;
}

// A solid square sometimes separates a section number from a heading.
// It has no inner counter, unlike either an at sign or a Greek letter.
void checkHeadingSquare(core::OcrPage &page, int i, const QImage &gray)
{
    auto &word=page.words[i];
    if (word.text!="@" || i==0 || i+1>=page.words.size() || !word.scripts.isEmpty()) return;
    const auto &number=page.words.at(i-1), &title=page.words.at(i+1);
    static const QRegularExpression section(R"(^\d+(?:\.\d+)+$)");
    if (!sameLine(word,number) || !sameLine(word,title) || !section.match(number.text).hasMatch() ||
        title.text.size()<2 || !title.text.front().isUpper() || !title.text[1].isLetter()) return;
    const auto box=pageink::suspectGlyph(gray,word);
    const int h=box.height();
    if (h<9 || std::abs(box.width()-h)>.10*h || h<.65*title.bounds.height() ||
        h>1.25*title.bounds.height() || box.left()<=number.bounds.right() ||
        box.right()>=title.bounds.left() || std::abs(box.center().y()-title.bounds.center().y())>.25*h) return;
    int dark=0;
    for (int y=box.top();y<=box.bottom();++y)
        for (int x=box.left();x<=box.right();++x) dark+=gray.constScanLine(y)[x]<165;
    if (dark<.94*box.width()*h) return;
    word.bounds|=box;
    word.symbolShape=symbolShape(gray,word.bounds);
    word.originalText=word.text=QStringLiteral("■");
}

bool betweenOperands(const core::OcrPage &page, int i, bool membership=false)
{
    if (i<=0 || i+1>=page.words.size()) return false;
    const auto &word = page.words[i];
    const bool list=membership && pageink::setEnumerationEnd(page.words,i+1)>=0;
    for (int j : {i-1,i+1}) {
        const auto &other = page.words[j];
        if (!sameLine(word,other)) return false;
        if (!mathOperand(other) && !(list && (j>i || other.text==u'§'))) {
            // A set-builder expression may end in a brace or a misread
            // single symbol. A following amount is never a set name.
            static const QRegularExpression setEnd(R"(^\p{L}\}[\.,;]?$)");
            static const QRegularExpression setStart(
                R"(^(?:[\[({/][\p{L}\d]|[A-Z][A-Z]?['"*,;.^₀-₉]|[\p{L}]\()[^\s]{0,8}$)");
            static const QRegularExpression symbol(R"(^\d[,;]$)");
            if (!membership) return false;
            if (j>i) {
                if (!setEnd.match(other.text).hasMatch() && !setStart.match(other.text).hasMatch() &&
                    !(symbol.match(other.text).hasMatch() && i>=2 &&
                      page.words[i-2].text.compare("element",Qt::CaseInsensitive)==0)) return false;
            } else if (!setEnd.match(page.words[i+1].text).hasMatch()) return false;
        }
        const int gap = j<i ? word.bounds.left()-other.bounds.right() : other.bounds.left()-word.bounds.right();
        if (gap<0 || gap>2*word.bounds.height()) return false;
    }
    return true;
}

void checkMembership(core::OcrPage &page, int i, OcrWord &word, const QImage &gray)
{
    const int pos=word.text.indexOf(QChar(0x20ac));
    if ((pos<0 && word.text!=u'∈') || !word.scripts.isEmpty()) return;
    const int end=pos==word.text.size()-1 || word.text==u'∈' ?
        pageink::setEnumerationEnd(page.words,i+1) : -1;
    if (pos<0 && end<0) return;
    auto box=word.bounds;
    bool splitOperand=false;
    if (word.text.size()==1) {
        if (!membershipContext(page,i)) return;
    } else {
        static const QRegularExpression compact(R"(^\p{L}?€(?:\p{L}|[A-Z]{2})?['"!]?[.,;]?$)");
        if (!compact.match(word.text).hasMatch()) return;
        // A space may be missing on just one side of the relation.
        // The opposite operand must still be close, on this line.
        const bool left=pos>0, right=pos+1<word.text.size() && word.text[pos+1].isLetter();
        if (!left && !right) return;
        if (!left || !right) {
            const int j=left ? i+1 : i-1;
            if (j<0 || j>=page.words.size()) return;
            const auto &other=page.words[j];
            const int gap=left ? other.bounds.left()-box.right() : box.left()-other.bounds.right();
            if (!sameLine(word,other) || (!mathOperand(other) && !(left && end>=0)) ||
                gap<0 || gap>2*box.height()) return;
            splitOperand=true;
        }
        auto parts=inkComponents(gray,box);
        if (parts.size()!=word.text.size()) return;
        std::ranges::sort(parts,{},&QRect::left);
        box=parts[pos];
    }
    if (!pageink::membershipInk(gray,box,splitOperand || end>=0)) return;
    if (pos>=0) word.text[pos]=u'∈';
    word.originalText=word.text;
    // Inside a verified enumeration these are unary signs. Preserve
    // them even when the inline reader is unavailable or abstains.
    for (int j=i+1;j<=end;++j) {
        auto &item=page.words[j];
        item.text.replace('-',u'−').replace(u'–',u'−').replace(u'—',u'−');
        item.originalText=item.text;
    }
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

QVector<Pair> loweredPairs(const QImage &gray, QRect bounds, bool includeShortBases = false,
                           bool checkBoundIndex = false)
{
    if (!gray.rect().contains(bounds) || bounds.height()<9 || bounds.height()>300 ||
        bounds.width()>4096) return {};
    auto parts = inkComponents(gray,bounds);
    if (parts.size()>160) return {};
    std::ranges::sort(parts,{},&QRect::left);
    QVector<Pair> result;
    for (QRect base : parts) {
        const double h = base.height();
        if (h<(includeShortBases ? 8 : 9) || h<(includeShortBases ? .28 : .35)*bounds.height() ||
            base.width()<.34*h || base.width()>1.55*h) continue;
        if (includeShortBases && !result.isEmpty() && result.last().stem==base) continue;
        for (QRect index : parts) {
            const int gap = index.left()-base.right()-1;
            if (gap>.31*h) break;
            const double shift = (index.bottom()-base.bottom())/h;
            // A numeral beside an italic lowercase body can be as tall as
            // the body itself. Only allow this when verifying both shapes.
            if (gap<-.20*h || shift<.10 || shift>.54 || index.height()<.32*h ||
                index.height()>(includeShortBases ? 1.12 : .82)*h ||
                index.width()<.15*h || index.width()>(includeShortBases ? 1.25 : .9)*h ||
                index.top()<base.top()+(includeShortBases ? .15 : .35)*h ||
                index.center().y()<base.center().y()+(includeShortBases ? .13 : .2)*h) continue;
            const auto stem = index;
            bool dotted = false;
            if (index.height()<=(includeShortBases ? .78 : .55)*h && index.width()<=.45*h) {
                for (QRect dot : parts) {
                    if (dot.width()>.22*h || dot.height()>.21*h || dot.bottom()>=index.top()-1 ||
                        index.top()-dot.bottom()>.32*h || dot.center().x()<index.left() ||
                        dot.center().x()>index.right()) continue;
                    dotted = true;
                    index |= dot;
                    break;
                }
            }
            // A comma can resemble a short, dotless i. Only include it
            // when the formula supplies a bound variable to check.
            if (includeShortBases && !checkBoundIndex && !dotted &&
                stem.top()>=base.top()+.68*h && stem.width()<=.32*h) continue;
            result.append({base,index,stem,dotted});
            break;
        }
    }
    return result;
}

// A printed 1 normally reaches the cap height of the script font.
// A short, undotted stem well below a capital deserves a second look.
bool shortStem(const Pair &p)
{
    return !p.dotted && p.index.height()<=.56*p.base.height() &&
        p.index.width()>=.35*p.index.height() && p.index.width()<=.85*p.index.height() &&
        p.index.top()>=p.base.top()+.58*p.base.height();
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

using Example = BookSubscripts::Example;

Example example(const QImage &gray, const Pair &pair, const OcrWord &word,
                int page, QChar base = {}, QChar index = {})
{
    const auto shape = sample(gray,pair);
    return {base,index,shape.base,shape.index,pair.base.size(),pair.index.size(),
            shape.shift,page,word.fontFamily,word.bold,word.italic,word.reviewed || word.confidence>=80,false,
            pair.base | pair.index,word.reviewed};
}

using Examples = QHash<QChar,QVector<Sample>>;

// Only learn from unambiguous single-glyph powers. Reject an entire
// formula if its exponents cannot be paired with the ink in reading order.
void learnPowers(const QImage &gray, const OcrWord &word, QString source, Examples &powers,
                 BookSubscripts *book, int page)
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
        if (list.size()>=48) continue;
        list.append(sample(gray,pairs[i],value));
        if (book) book->powers.append(example(gray,pairs[i],word,page,base,value));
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
        QStringLiteral(R"((?<![\\a-zA-Z])(\\[a-zA-Z]+|\p{L})\s*_\s*(?:\{\s*(\\[a-zA-Z]+|[\p{L}\d])\s*\}|(\\[a-zA-Z]+|[\p{L}\d])))"));
    if (!source.contains('_') || source.contains("\\frac") || source.contains("\\\\") ||
        source.contains('\n') || (word.confidence>=0 && word.confidence<65 && !word.reviewed)) return;
    const auto pairs = loweredPairs(gray,word.bounds);
    if (pairs.isEmpty() || pairs.size()!=source.count('_')) return;
    QVector<QPair<QChar,QChar>> labels;
    auto matches = subscript.globalMatch(source);
    while (matches.hasNext()) {
        const auto match = matches.next();
        auto value = core::unicodeMath(match.captured(2)+match.captured(3));
        // A newly joined right side such as (\Delta_L) must not prevent
        // learning correctly aligned Latin operands on the left.
        const auto base=core::unicodeMath(match.captured(1));
        if (!base || base->size()!=1 || !base->front().isLetter() ||
            !value || value->size()!=1 || !value->front().isLetterOrNumber()) return;
        labels.append({base->front(),value->front()});
    }
    if (labels.size()!=pairs.size()) return;
    for (int i=0; i<pairs.size(); ++i) {
        const auto [base,value] = labels[i];
        if (!word.reviewed && base.isUpper() && value=='1' && shortStem(pairs[i])) continue;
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

// Never transfer labels on the strength of the text alone. Check font metadata
// where available and compare the actual size and shape of each printed glyph.
bool compatibleBody(const Example &a, const Example &b)
{
    const double scale = double(a.bodySize.height())/b.bodySize.height();
    return a.italic==b.italic && a.bold==b.bold &&
        (a.family.isEmpty() || b.family.isEmpty() || a.family==b.family) &&
        scale>=.78 && scale<=1.28 &&
        std::abs(a.bodySize.width()-scale*b.bodySize.width())<=.32*a.bodySize.width()+1;
}

bool compatible(const Example &a, const Example &b)
{
    return compatibleBody(a,b) && std::abs(a.shift-b.shift)<=.16;
}

const QRegularExpression &boundIndexPattern()
{
    static const QRegularExpression pattern(
        R"((?:\\[a-zA-Z]+|\p{L})_\{(1)\}(?=\s*(?:\(\s*i\s*=\s*1\s*,|(?:\\,)?\s*=\s*(?:\\,)?(?:\\[a-zA-Z]+|\p{L})_\{i\})))");
    return pattern;
}

void collectExamples(BookSubscripts &book, const QImage &gray, const OcrWord &word, int page)
{
    if (!word.reviewed && (word.readingEngine==inlineMathEngine || word.readingEngine=="fastimr-book")) return;
    if (!word.layoutBlock && word.latexText.isEmpty()) {
        // Only a human-confirmed transcription can seed the dictionary
        // from plain text. Machine-repaired words must not teach later pages.
        if (!word.reviewed || word.scripts.size()!=1 || word.text.size()!=2 ||
            !word.text[0].isLetter() || !word.text[1].isLetterOrNumber()) return;
        const auto &s=word.scripts.first();
        if (s.start!=1 || s.length!=1) return;
        const bool raised=s.position==ScriptPosition::Superscript;
        const auto pairs=raised ? raisedPairs(gray,word.bounds) : loweredPairs(gray,word.bounds,true);
        if (pairs.size()==1 && s.imageBox(word.bounds).contains(pairs[0].index.center()))
            (raised ? book.powers : book.examples).append(example(gray,pairs[0],word,page,word.text[0],word.text[1]));
        return;
    }
    if (!word.reviewed && word.confidence>=0 && word.confidence<65) return;
    auto source=core::formulaSourceText(word);
    if (!source.contains('_') || source.size()>1024 || source.contains("\\frac") ||
        source.contains("\\\\") || source.contains('\n') || source.contains("\\begin")) return;
    const auto pairs=loweredPairs(gray,word.bounds,true);
    if (pairs.isEmpty()) return;
    static const QRegularExpression accent(R"(\{?\\(?:hat|bar|tilde)\{(\p{L})\}\}?)");
    static const QRegularExpression operand(
        R"((?<![\\a-zA-Z])(\\[a-zA-Z]+|\p{L})\s*_\s*(?:\{\s*(\\[a-zA-Z]+|[\p{L}\d])\s*\}|([\p{L}\d])))");
    source.replace(accent," \\1");
    source.replace("\\cdot\\cdot\\cdot","…").replace("\\ldots","…").replace("\\cdots","…").replace("...","…");
    auto matches=operand.globalMatch(source);
    QVector<Example> aligned;
    QVector<QString> separators;
    int previous=0;
    while (matches.hasNext() && aligned.size()<pairs.size()) {
        const auto m=matches.next();
        auto between=source.mid(previous,m.capturedStart()-previous);
        if (between.contains('_')) break;
        const auto base=core::unicodeMath(m.captured(1));
        const auto index=core::unicodeMath(m.captured(2)+m.captured(3));
        if (!base || base->size()!=1 || !base->front().isLetter() ||
            !index || index->size()!=1 || !index->front().isLetterOrNumber()) break;
        if (pairs[aligned.size()].dotted && index->front().isDigit()) break;
        // Do not teach the book that a suspiciously short i-shaped stem
        // is a digit before the independent neural check gets to see it.
        if (!word.reviewed && base->front().isUpper() && *index=="1" && shortStem(pairs[aligned.size()])) break;
        if (index->front()=='1' && boundIndexPattern().match(source,m.capturedStart(),
            QRegularExpression::NormalMatch,QRegularExpression::AnchorAtOffsetMatchOption).hasMatch()) break;
        separators.append(between.remove(' '));
        aligned.append(example(gray,pairs[aligned.size()],word,page,base->front(),index->front()));
        previous=m.capturedEnd();
        aligned.last().hasArgument=source.mid(previous).trimmed().startsWith('(');
    }
    // A list at the start of a longer formula is independently identifiable
    // by its repeated letter and the wider space occupied by the ellipsis.
    for (int i=1; i<aligned.size(); ++i) {
        if (separators[i]!=",…," || aligned[i-1].base!=aligned[i].base ||
            pairs[i].base.left()-pairs[i-1].index.right()<pairs[i].base.height()*1.5) continue;
        int first=i-1;
        if (first>0 && separators[first]=="," && aligned[first-1].base==aligned[i].base) {
            if (pairs[first].base.left()-pairs[first-1].index.right()>pairs[first].base.height()*2) continue;
            --first;
        }
        const auto series=aligned.mid(first,i-first+1);
        if (std::ranges::any_of(series,[&](const auto &s){
                return difference(series.first().body,s.body)>60;
            })) continue;
        book.sequences.append(series);
        if (aligned.size()!=source.count('_') || aligned.size()!=pairs.size()) book.examples+=series;
    }
    if (aligned.size()==source.count('_') && aligned.size()==pairs.size()) book.examples+=aligned;
}

bool editable(const OcrWord &word)
{
    return !word.reviewed && !word.layoutBlock && !word.geometryInferred && word.text==word.originalText &&
        word.latexText.isEmpty() && word.alternative.text.isEmpty() && !word.text.isEmpty() &&
        word.text.size()<=48 && !word.bounds.isEmpty() && core::mathTextSpans(word.text).isEmpty() &&
        std::ranges::all_of(word.scripts,[](const auto &s){
            return s.position==ScriptPosition::Subscript && s.length==1;
        });
}

// Each slot belongs to one OCR word, even if a list wraps onto a new line.
// Repair from right to left to preserve offsets for missing characters.
struct Slot {
    int word, start, length;
    Pair ink;
};

void replaceSlot(OcrWord &word, const Slot &slot, QChar base, QChar index)
{
    const auto bounds=word.bounds | slot.ink.base | slot.ink.index;
    if (bounds!=word.bounds) {
        for (auto &s : word.scripts) {
            const auto b=s.imageBox(word.bounds).translated(-bounds.topLeft());
            s.relativeBox={b.x()/bounds.width(),b.y()/bounds.height(),b.width()/bounds.width(),b.height()/bounds.height()};
        }
        word.bounds=bounds;
        if (!word.sourceBoxes.isEmpty()) word.sourceBoxes={bounds};
    }
    word.text[slot.start]=base;
    applyIndex(word,slot.start+1,index,slot.ink.index,slot.length==1);
}

bool indexSizeMatches(const Example &a, const Example &b)
{
    return std::abs(a.markSize.width()-b.markSize.width())<=.26*b.markSize.width()+1 &&
        std::abs(a.markSize.height()-b.markSize.height())<=.23*b.markSize.height()+1;
}

// Rate the letter and the index separately. For example, a printed Delta
// learned with a numeric subscript can disambiguate Delta with a letter too.
void matchPair(OcrWord &word, const QImage &gray, const BookSubscripts &book, int page,
               const Pair &p, int pos, int length)
{
    const QChar native=word.text[pos];
    const QChar tail=length==2 ? word.text[pos+1] : QChar{};
    const bool known=tail.isLetterOrNumber() && std::ranges::any_of(word.scripts,
        [&](const auto &s){return s.start==pos+1 && s.imageBox(word.bounds).contains(p.index.center());});
    if (std::ranges::any_of(word.scripts,[&](const auto &s){return s.start==pos;})) return;
    const auto target=example(gray,p,word,page);
    QHash<QChar,double> bases, indices;
    QSet<QChar> corroborated;
    for (const auto &ref : book.examples) {
        if (!compatible(target,ref)) continue;
        const double penalty=page==ref.page ? 0 : 5;
        const double body=difference(target.body,ref.body)+penalty;
        if (body<46) {
            if (ref.confirmed || bases.contains(ref.base) ||
                (ref.hasArgument && word.text.mid(pos+length).startsWith('(')))
                corroborated.insert(ref.base);
            bases[ref.base]=std::min(body,bases.value(ref.base,100.));
        }
        if (!indexSizeMatches(target,ref) || (p.dotted && ref.index.isDigit())) continue;
        // A very strong match for the small glyph may come from a different
        // variable. Keep the two votes independent in that case.
        const double mark=difference(target.mark,ref.mark);
        if (body>55 && mark>25) continue;
        const double score=mark+penalty+.22*body+55*std::abs(target.shift-ref.shift);
        if (score<57) indices[ref.index]=std::min(score,indices.value(ref.index,100.));
    }
    const auto best=[](const QHash<QChar,double> &scores) -> QChar {
        if (scores.isEmpty()) return {};
        const auto winner=std::min_element(scores.cbegin(),scores.cend());
        for (auto it=scores.cbegin(); it!=scores.cend(); ++it)
            if (it!=winner && it.value()<winner.value()+8) return {};
        return winner.key();
    };
    const auto base=best(bases);
    if (base.isNull()) return;
    auto index=best(indices);
    if (index.isNull() && known && base!=native && bases.value(base)<35 && indices.isEmpty()) index=tail;
    if (index.isNull()) return;
    if (tail.isDigit() && index!=tail) return;
    if (known && tail!=index && !QStringLiteral("lIoO").contains(tail)) return;
    // A single uncertain formula label must not propagate a wrong base
    // over a complete, confident native reading elsewhere in the book.
    if (known && native.isLetter() && native!=base && word.confidence>=65 && !corroborated.contains(base)) return;
    if (native!=base && native.isLetter() && native.script()==base.script() &&
        (word.confidence>=80 || bases.value(base)>33)) return;
    replaceSlot(word,{0,pos,length,p},base,index);
}

void matchOperand(OcrWord &word, const QImage &gray, const BookSubscripts &book, int page)
{
    static const QRegularExpression operand(
        R"(^(?:rank|[A-Z]{1,2}|[\[(])??([\p{L}\d£&$][\p{L}\d,;]?)(?:\([^)]{0,6}\)|[)\]])?[.,;:]?$)");
    const auto m=operand.match(word.text);
    if (m.hasMatch() && word.scripts.size()<=1) {
        const int pos=m.capturedStart(1);
        if (!word.scripts.isEmpty() && (m.capturedLength(1)!=2 || word.scripts[0].start!=pos+1)) return;
        const auto pairs=loweredPairs(gray,word.bounds,true);
        if (pairs.size()!=1) return;
        const auto &p=pairs[0];
        if ((!pos && p.base.left()-word.bounds.left()>.25*p.base.height()) ||
            (pos && p.base.left()-word.bounds.left()<.15*word.bounds.width())) return;
        matchPair(word,gray,book,page,p,pos,m.capturedLength(1));
        return;
    }
    // Products such as D0(H1)D0(H2) may be a single OCR word. Require
    // one ordered pair per printed operand before editing any of them.
    static const QRegularExpression product(R"(^(?:\p{L}[\p{L}\d]\(\p{L}[\p{L}\d]\)){2,}[.,;:]?$)");
    if (!product.match(word.text).hasMatch()) return;
    const auto pairs=loweredPairs(gray,word.bounds,true);
    if (pairs.size()!=word.text.size()/6*2) return;
    for (int i=0; i<pairs.size(); ++i)
        matchPair(word,gray,book,page,pairs[i],3*i,2);
}

// The list can be split across native tokens, or the whole list may be
// one token. Match its punctuation and require ink for every operand.
bool matchSequence(core::OcrPage &page, int first, int last, const QImage &gray,
                   const BookSubscripts &book)
{
    QString text;
    QVector<int> offsets;
    for (int i=first; i<=last; ++i) {
        offsets.append(text.size());
        text+=page.words[i].text;
    }
    static const QRegularExpression list(
        R"(^[<(\[]?([\p{L}\d£&$]{1,2}),(?:([\p{L}\d£&$]{1,2}),)?(?:\.{3}|…|-{3}),([\p{L}\d£&$]{1,2})[>)\]]?[.,;-]?$)");
    const auto match=list.match(text);
    if (!match.hasMatch()) return false;
    QVector<Slot> slotsFound;
    QVector<Example> targets;
    for (int i=first; i<=last; ++i) {
        const auto &word=page.words[i];
        if (word.sourceBoxes.size()>1) return false;
        auto area=word.bounds;
        // A clipped OCR box may cover only the dots and the feet of
        // nearby letters. Recover their tops without borrowing another row.
        if (word.text.contains("...") && area.width()>6*area.height()) {
            const int pad=std::min(48,area.height()*2);
            const auto extra=QRect(area.x(),area.y()-pad,area.width(),pad);
            if (std::ranges::none_of(page.words,[&](const auto &w){return extra.intersects(w.bounds);}))
                area |= extra & gray.rect();
        }
        const auto pairs=loweredPairs(gray,area,true);
        int k=0;
        for (int j=1; j<=3; ++j) {
            const int start=match.capturedStart(j)-offsets[i-first];
            if (start<0 || start>=word.text.size()) continue;
            const int length=match.capturedLength(j);
            if (start+length>word.text.size() || k>=pairs.size()) return false;
            slotsFound.append({i,start,length,pairs[k]});
            targets.append(example(gray,pairs[k++],word,page.number));
        }
        if (k!=pairs.size()) return false;
        for (const auto &s : word.scripts)
            if (std::ranges::none_of(slotsFound,[&](const auto &slot){
                return slot.word==i && slot.length==2 && slot.start+1==s.start;
            })) return false;
    }
    if (targets.size()<2) return false;
    QString winning;
    for (const auto &series : book.sequences) {
        if (series.size()!=targets.size()) continue;
        QString label;
        double total=0;
        for (int j=0; j<targets.size(); ++j) {
            const auto &target=targets[j], &ref=series[j];
            const auto &slot=slotsFound[j];
            const auto &raw=page.words[slot.word].text;
            if (slot.length==2 && raw[slot.start+1].isDigit() && raw[slot.start+1]!=ref.index) break;
            if (!compatible(target,ref) || !indexSizeMatches(target,ref)) break;
            const auto body=difference(target.body,ref.body), mark=difference(target.mark,ref.mark);
            if (body>70 || mark>72) break;
            total+=body+mark;
            label+=ref.index;
        }
        if (label.size()!=targets.size() || total>92*targets.size()) continue;
        label.prepend(series.front().base);
        if (!winning.isEmpty() && winning!=label) return false;
        winning=label;
    }
    if (winning.isEmpty()) return false;
    for (int i=slotsFound.size()-1; i>=0; --i) {
        const auto &slot=slotsFound[i];
        replaceSlot(page.words[slot.word],slot,winning.front(),winning[i+1]);
    }
    return true;
}

// A damaged dot can make a short italic i look like a 1 even to the
// formula recognizer. Require both a binding context and a matching
// dotted stem in an independently aligned expression on the same page.
void verifyFormulaIndices(core::OcrPage &page, const QImage &gray, const BookSubscripts &book,
                          std::stop_token stop)
{
    QVector<BookSubscripts::Run::Letter> stems;
    for (const auto &run : book.runs) {
        if (run.page!=page.number) continue;
        for (const auto &s : run.scripts) {
            if (s.length!=1 || run.text[s.start]!='i') continue;
            if (run.letters[s.start].dotted) stems.append(run.letters[s.start]);
        }
    }
    if (stems.isEmpty()) return;
    for (auto &word : page.words) {
        if (stop.stop_requested()) return;
        if (!word.layoutBlock || word.reviewed || word.text!=word.originalText || !word.latexText.isEmpty() ||
            !word.alternative.text.isEmpty() || word.text.size()>1024 || word.text.contains("\\frac") ||
            word.text.contains("\\begin") || word.text.contains('\n')) continue;
        const auto m=boundIndexPattern().match(word.text);
        if (!m.hasMatch()) continue;
        const int pos=m.capturedStart(1);
        const int index=word.text.left(pos).count('_')-1;
        const auto pairs=loweredPairs(gray,word.bounds,true,true);
        if (index<0 || index>=pairs.size()) continue;
        const auto &p=pairs[index];
        if (p.stem.height()>.75*p.base.height() || p.stem.width()>.8*p.stem.height()) continue;
        const auto ink=gray.copy(p.stem).scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
        if (std::ranges::none_of(stems,[&](const auto &ref){
                return std::abs(ref.size.height()-p.stem.height())<=1 && std::abs(ref.size.width()-p.stem.width())<=1 &&
                    difference(ink,ref.shape)<41;
            })) continue;
        word.text[pos]='i';
        word.originalText=word.text;
    }
}

void limitExamples(BookSubscripts &book)
{
    // Bound the in-memory dictionary even for a book with hundreds of pages.
    if (book.examples.size()>512) book.examples.remove(0,book.examples.size()-512);
    if (book.powers.size()>512) book.powers.remove(0,book.powers.size()-512);
    if (book.sequences.size()>64) book.sequences.remove(0,book.sequences.size()-64);
}

void collectSubscripts(core::OcrPage &page, const QImage &gray, BookSubscripts &book, std::stop_token stop)
{
    book.pending.removeIf([&](const auto &s){return s.page==page.number;});
    book.powers.removeIf([&](const auto &s){return s.page==page.number;});
    book.examples.removeIf([&](const auto &s){return s.page==page.number;});
    book.sequences.removeIf([&](const auto &s){return s.first().page==page.number;});
    for (const auto &word : std::as_const(page.words)) {
        if (stop.stop_requested()) return;
        collectExamples(book,gray,word,page.number);
    }
    collectScriptRuns(page,gray,book,stop);
    limitExamples(book);
}

void matchSubscripts(core::OcrPage &page, const QImage &gray, const BookSubscripts &book, std::stop_token stop)
{
    if (book.examples.isEmpty()) return;
    bool matchedList=false;
    for (int i=0; i<page.words.size(); ++i) {
        if (stop.stop_requested()) return;
        auto &word=page.words[i];
        if (!editable(word)) continue;
        bool matched=false;
        if (!book.sequences.isEmpty()) {
            for (int j=i; j<page.words.size() && j<i+4; ++j) {
                const auto &next=page.words[j];
                if (!editable(next) || word.block!=next.block || word.paragraph!=next.paragraph ||
                    next.line<word.line || next.line>word.line+1) break;
                if (matchSequence(page,i,j,gray,book)) {
                    i=j;
                    matchedList=true;
                    matched=true;
                    break;
                }
                if (!next.text.endsWith(',')) break;
            }
        }
        if (!matched) matchOperand(word,gray,book,page.number);
    }
    if (matchedList) page.rebuildHierarchy();
}

// A row of signed arguments can cause the formula model to repeat the
// last raised minus over the result. Only discard it when the complete
// upper band after the printed equals sign is present and blank.
void checkTrailingSign(OcrWord &word, const QImage &gray)
{
    if (!word.layoutBlock || word.reviewed || word.text!=word.originalText ||
        !word.alternative.text.isEmpty() || !word.latexText.isEmpty() ||
        !word.text.startsWith("\\(") || word.text.count('^')<2 ||
        word.bounds.height()>160 || !gray.rect().contains(word.bounds)) return;
    static const QRegularExpression signedResult(
        R"(=\s*(?:\\,)?\s*\p{L}_\{\d{1,3}\}(\^\{[-−]\})[.,;:]?\\\)$)");
    const auto m=signedResult.match(word.text);
    if (!m.hasMatch()) return;
    auto area=word.bounds;
    area.setLeft(std::max(area.left(),area.right()-4*area.height()));
    const auto parts=inkComponents(gray,area);
    for (QRect top : parts) {
        const int width=top.width();
        const int tail=area.right()-top.right();
        if (width<8 || width<4*top.height() || tail<1.4*width || tail>4*width ||
            top.top()-area.top()<.6*width) continue;
        if (std::ranges::none_of(parts,[&](QRect lower) {
                const int dy=lower.top()-top.top();
                return dy>=.16*width && dy<=.45*width && lower.top()>top.bottom() &&
                    lower.height()*4<=width && std::abs(lower.width()-width)<=.2*width &&
                    std::abs(lower.left()-top.left())<=.15*width;
            })) continue;
        // The comma and the next equation may touch the crop's right
        // margin. Inspect only the columns of the indexed operand.
        const int span=std::min(tail,3*width);
        const QRect upper(top.right()+1,top.top()-qRound(.6*width),span,qRound(.4*width));
        if (!inkBox(gray,upper).isEmpty()) return;
        const auto operand=inkBox(gray,{top.right()+1,upper.top(),span,area.bottom()-upper.top()+1});
        if (operand.width()<1.25*width || operand.height()<.65*width ||
            operand.top()>top.top() || operand.bottom()<top.top()+.55*width) return;
        word.text.remove(m.capturedStart(1),m.capturedLength(1));
        word.originalText=word.text;
        return;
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

QRect shortDigitPair(const QImage &gray, QRect bounds)
{
    const auto pairs=loweredPairs(gray,bounds,true,true);
    if (pairs.size()!=1 || !shortStem(pairs.first())) return {};
    return pairs.first().base | pairs.first().index;
}

bool confirmsMissingDot(const core::OcrPage &page, const OcrWord &word,
                        const QImage &gray, QRect crop, QChar base, const BookSubscripts &book)
{
    // Verify the exact pair the network saw. In particular a multi-operand
    // formula must have only one possible location for the proposed edit.
    if (!base.isUpper() || crop.isEmpty() || word.text.count('_')!=1) return false;
    const auto pairs=loweredPairs(gray,word.bounds,true,true);
    if (pairs.size()!=1 || !shortStem(pairs.first())) return false;
    const auto &target=pairs.first();
    if ((target.base | target.index)!=crop) return false;
    const auto ink=sample(gray,target);
    const int height=target.base.height();
    // Establish the local height of a genuine 1 separately from the stem.
    // A low, truncated 1 in the candidate itself cannot count as evidence.
    int digits=0;
    for (const auto &ref : book.examples) {
        if (ref.page!=page.number || !ref.base.isUpper() || ref.index!='1' ||
            ref.bold!=word.bold || ref.italic!=word.italic ||
            (!ref.family.isEmpty() && !word.fontFamily.isEmpty() && ref.family!=word.fontFamily) ||
            std::abs(height-ref.bodySize.height())>.15*height ||
            ref.markSize.height()<.60*ref.bodySize.height() ||
            ref.markSize.height()<1.25*target.stem.height()) continue;
        if (difference(ink.index,ref.mark)<35) return false;
        ++digits;
    }
    if (digits<2) return false;

    // Compare the undotted stem with dotted letters on this same page.
    // One explicit binding such as X_i (i=1,...) establishes the notation.
    // Otherwise require two separate printed occurrences of the same pair.
    static const QRegularExpression binding(R"((?<![a-zA-Z\\])([A-Z])_\{i\}\(i=1,)");
    QVector<QRect> seen;
    int matchingBases=0;
    bool bound=false;
    for (const auto &ref : page.words) {
        if (ref.bounds.intersects(word.bounds) || ref.bold!=word.bold || ref.italic!=word.italic ||
            (!ref.fontFamily.isEmpty() && !word.fontFamily.isEmpty() && ref.fontFamily!=word.fontFamily) ||
            (!ref.reviewed && (ref.readingEngine==inlineMathEngine || ref.text!=ref.originalText ||
                               !ref.alternative.text.isEmpty()))) continue;
        QChar label;
        QRectF script;
        if (ref.layoutBlock) {
            if (ref.text.size()>256 || ref.text.count('_')!=1) continue;
            const auto match=binding.match(QString(ref.text).remove(' '));
            if (!match.hasMatch()) continue;
            label=match.captured(1).front();
        } else {
            if (ref.scripts.size()!=1) continue;
            const auto &s=ref.scripts.first();
            if (s.position!=ScriptPosition::Subscript || s.length!=1 || s.start<=0 ||
                s.start>=ref.text.size() || ref.text[s.start]!='i' || !ref.text[s.start-1].isUpper()) continue;
            label=ref.text[s.start-1];
            script=s.imageBox(ref.bounds);
        }
        const auto marks=loweredPairs(gray,ref.bounds,true);
        if (ref.layoutBlock && marks.size()!=1) continue;
        for (const auto &mark : marks) {
            if (!mark.dotted || (!ref.layoutBlock && !script.contains(mark.stem.center())) ||
                std::abs(mark.base.height()-height)>.15*height ||
                std::abs(mark.stem.height()-target.stem.height())>1 ||
                std::abs(mark.stem.width()-target.stem.width())>1 ||
                std::abs((mark.stem.bottom()-mark.base.bottom())-
                         (target.stem.bottom()-target.base.bottom()))>1 ||
                std::ranges::any_of(seen,[&](QRect box){return box.intersects(mark.stem);})) continue;
            const auto stem=gray.copy(mark.stem).scaled(12,12,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
            if (difference(ink.index,stem)>42) continue;
            seen.append(mark.stem);
            if (label==base && difference(ink.base,sample(gray,mark).base)<35) {
                ++matchingBases;
                bound |= ref.layoutBlock || ref.reviewed;
            }
            if (seen.size()>=2 && (bound || matchingBases>=2)) return true;
        }
    }
    return false;
}

namespace {
class ShapeMatches {
    struct Match {
        double error=100.;
        bool reviewed=false;
        QVector<QPair<int,QRect>> locations;
    };
    QMap<QString,Match> matches;
public:
    void add(const QString &label, double error, double limit, const Example &ref)
    {
        auto &m=matches[label];
        m.error=std::min(m.error,error);
        if (error>limit) return;
        m.reviewed |= ref.reviewed;
        if (m.locations.size()<2 && std::ranges::none_of(m.locations,[&](const auto &location) {
            return location.first==ref.page && location.second.intersects(ref.printedBox);
        })) m.locations.append({ref.page,ref.printedBox});
    }

    QString unique(double margin) const
    {
        QString best;
        double first=100,second=100;
        for (const auto &[label,m] : matches.asKeyValueRange()) {
            if (m.error<first) { second=first; first=m.error; best=label; }
            else second=std::min(second,m.error);
        }
        if (best.isEmpty() || first+margin>=second) return {};
        const auto &winner=matches.constFind(best).value();
        return winner.reviewed || winner.locations.size()>=2 ? best : QString{};
    }
};
}

QString bookPairCandidate(const QImage &gray, QRect box, const OcrWord &word, int page,
                          const BookSubscripts &book, bool allowSingleGlyph)
{
    if (gray.isNull() || !gray.rect().contains(box) || box.isEmpty() || word.reviewed ||
        (book.examples.isEmpty() && book.powers.isEmpty())) return {};
    const auto parts=inkComponents(gray,box);
    if (parts.size()<2 || parts.size()>4) return {};
    ShapeMatches complete, bases, marks;
    int roles=0;
    for (bool raised : {false,true}) {
        const auto &refs=raised ? book.powers : book.examples;
        if (refs.isEmpty() && !allowSingleGlyph) continue;
        const auto pairs=raised ? raisedPairs(gray,box) : loweredPairs(gray,box,true);
        if (pairs.size()!=1) continue;
        const auto &pair=pairs.front();
        const auto target=example(gray,pair,word,page);
        if (std::ranges::any_of(parts,[&](QRect r) {
            return !target.printedBox.contains(r.center()) && r.height()>.25*box.height();
        })) continue;
        ++roles;
        const QChar role=raised ? '^' : '_';
        const auto independent=[&](const Example &ref) {
            return !ref.printedBox.isEmpty() && (ref.page!=page || !ref.printedBox.intersects(box));
        };
        if (allowSingleGlyph) {
            // A printed base can occur with either role. Require the same
            // typeface and scale, but do not compare the neighboring mark.
            for (const auto *pool : {&book.examples,&book.powers}) {
                for (const auto &ref : *pool) {
                    if (!independent(ref) || !compatibleBody(target,ref)) continue;
                    bases.add(QString(ref.base)+role+'?',difference(target.body,ref.body),24,ref);
                }
            }
        }
        for (const auto &ref : refs) {
            if (!independent(ref) || !indexSizeMatches(target,ref) ||
                (pair.dotted && ref.index!='i' && ref.index!='j')) continue;
            const double shift=std::abs(target.shift-ref.shift);
            if (shift>.16 || target.bold!=ref.bold || target.italic!=ref.italic ||
                (!target.family.isEmpty() && !ref.family.isEmpty() && target.family!=ref.family)) continue;
            const double mark=difference(target.mark,ref.mark);
            // Match e.g. H_i against K_i, even when the printed base widths
            // differ. A single glyph needs closer agreement than a full pair.
            if (allowSingleGlyph && shift<=.12 &&
                std::abs(target.bodySize.height()-ref.bodySize.height())<=.18*ref.bodySize.height()+1)
                marks.add(QString("?")+role+ref.index,mark+55*shift,23,ref);
            if (!compatibleBody(target,ref)) continue;
            const double body=difference(target.body,ref.body);
            if (body>43 || mark>48) continue;
            complete.add(QString(ref.base)+role+ref.index,.42*body+.58*mark+45*shift,34,ref);
        }
    }
    const auto exact=complete.unique(7);
    if (!exact.isEmpty() || !allowSingleGlyph || roles!=1) return exact;
    const auto index=marks.unique(10);
    return index.isEmpty() ? bases.unique(10) : index;
}

bool applyBookScript(OcrWord &word, const QString &latex, const QImage &gray, const BookSubscripts &book)
{
    // A longer expression, a stacked script or a change to the base needs review.
    static const QRegularExpression pair(
        R"(^(\\[a-zA-Z]+|\p{L})\s*([_^])\{(\\[a-zA-Z]+|[\p{L}\d])\}([.,]?)$)");
    const auto m=pair.match(latex);
    if (!m.hasMatch() || !editable(word) || !word.scripts.isEmpty() ||
        word.text.size()<2 || word.text.size()>3 || !word.text[1].isLetterOrNumber() ||
        (word.text.size()==3 && !QStringLiteral(".,").contains(word.text.back())) ||
        (!m.captured(4).isEmpty() && m.captured(4)!=word.text.mid(2))) return false;
    const auto base=core::unicodeMath(m.captured(1));
    const auto index=core::unicodeMath(m.captured(3));
    if (!base || *base!=word.text.left(1) || !index || index->size()!=1 ||
        !index->front().isLetterOrNumber() ||
        (word.text[1].isDigit() && word.text[1]!=index->front())) return false;
    const bool raised=m.captured(2)=="^";
    const auto &refs=raised ? book.powers : book.examples;
    if (refs.isEmpty()) return false;
    const auto pairs=raised ? raisedPairs(gray,word.bounds) : loweredPairs(gray,word.bounds,true);
    if (pairs.size()!=1) return false;
    const auto &ink=pairs.first();
    if (ink.dotted && !QStringLiteral("ij").contains(index->front())) return false;
    // An isolated pair must account for the ink, apart from a trailing stop.
    const auto parts=inkComponents(gray,word.bounds);
    if (parts.size()!=word.text.size()+int(ink.dotted)) return false;
    if (word.text.size()==3 && std::ranges::none_of(parts,[&](QRect part) {
            return part.left()>ink.index.right() && part.height()<=.52*ink.base.height() &&
                   part.top()>=ink.base.bottom()-.32*ink.base.height();
        })) return false;

    const auto target=example(gray,ink,word,word.page);
    double agree=100, disagree=100;
    int hits=0;
    bool confirmed=false;
    for (const auto &ref : refs) {
        if (ref.page==word.page && ref.printedBox.intersects(word.bounds)) continue;
        if (!compatible(target,ref) || !indexSizeMatches(target,ref)) continue;
        const double body=difference(target.body,ref.body);
        const double mark=difference(target.mark,ref.mark);
        const double score=mark+.25*body+55*std::abs(target.shift-ref.shift);
        if (ref.base!=base->front() || ref.index!=index->front()) {
            disagree=std::min(disagree,score);
        } else if (body<35 && score<35) {
            agree=std::min(agree,score);
            confirmed |= ref.confirmed;
            ++hits;
        }
    }
    if ((!confirmed && hits<2) || agree+8>=disagree) return false;
    applyIndex(word,1,index->front(),ink.index,false,
               raised ? ScriptPosition::Superscript : ScriptPosition::Subscript);
    return true;
}

bool matchesBookBase(const OcrWord &reading, const QImage &gray, const BookSubscripts &book)
{
    // Match one isolated letter, with no inference from the index's label.
    // The same printed letter can occur with either kind of script.
    static const QRegularExpression operand(
        R"(^(\\[a-zA-Z]+|[a-zA-Z])\s*([_^])\{(?:\\[a-zA-Z]+|[a-zA-Z0-9])\}$)");
    const auto match=operand.match(reading.text);
    if (!match.hasMatch()) return false;
    const auto base=core::unicodeMath(match.captured(1));
    if (!base || base->size()!=1 || !base->front().isLetter()) return false;
    const auto pairs=match.captured(2)=="^" ? raisedPairs(gray,reading.bounds)
                                            : loweredPairs(gray,reading.bounds,true);
    if (pairs.size()!=1) return false;
    const auto target=example(gray,pairs.first(),reading,reading.page);
    double agree=100, disagree=100;
    int hits=0;
    bool confirmed=false;
    for (const auto *refs : {&book.examples,&book.powers}) {
        for (const auto &ref : *refs) {
            if (!compatibleBody(target,ref)) continue;
            const double error=difference(target.body,ref.body);
            if (ref.base!=base->front()) {
                disagree=std::min(disagree,error);
            } else if (error<35) {
                agree=std::min(agree,error);
                confirmed |= ref.confirmed;
                ++hits;
            }
        }
    }
    return (confirmed || hits>=2) && agree+8<disagree;
}

int formulaIndexSupport(const core::OcrWord &reading, const QImage &gray, const BookSubscripts &book)
{
    if (book.examples.isEmpty() || !reading.text.contains('_')) return 0;
    BookSubscripts candidate;
    collectExamples(candidate,gray,reading,reading.page);
    int support=0;
    for (const auto &glyph : std::as_const(candidate.examples)) {
        double agree=100, disagree=100;
        for (const auto &ref : book.examples) {
            if (ref.base!=glyph.base || !compatible(glyph,ref) || !indexSizeMatches(glyph,ref)) continue;
            const double body=difference(glyph.body,ref.body);
            if (body>43) continue;
            const double error=difference(glyph.mark,ref.mark)+.25*body+(ref.confirmed ? 0 : 5);
            auto &best=ref.index==glyph.index ? agree : disagree;
            best=std::min(best,error);
        }
        if (disagree<40 && disagree+8<agree) return -1;
        if (agree<40 && agree+8<disagree) ++support;
    }
    return support;
}

bool suspiciousRelation(const core::OcrPage &page, int index)
{
    const auto &text = page.words[index].text;
    return text.size()==1 && text.front().category()==QChar::Symbol_Currency &&
        betweenOperands(page,index);
}

bool membershipContext(const core::OcrPage &page, int index)
{
    return index>=0 && index<page.words.size() && page.words[index].text.size()==1 &&
        betweenOperands(page,index,true);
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

void learnReviewedPairs(BookSubscripts &book, int page, const QImage &image,
                        const QVector<core::OcrWord> &reviewed, std::stop_token stop)
{
    if (reviewed.isEmpty()) return;
    const auto gray=image.convertToFormat(QImage::Format_Grayscale8);
    book.glyphs.learnCorrections(page,gray,reviewed,stop);
    Examples powers;
    for (const auto &word : reviewed) {
        if (stop.stop_requested()) return;
        if (!word.reviewed || word.geometryInferred || word.bounds.isEmpty() ||
            !gray.rect().contains(word.bounds)) continue;
        // A fresh OCR guess for these pixels must not compete with, or
        // count as a second confirmation of, the user's transcription.
        const auto covered=[&](const auto &ref) {
            return ref.page==page && ref.printedBox.intersects(word.bounds);
        };
        book.examples.removeIf(covered);
        book.powers.removeIf(covered);
        book.sequences.removeIf([&](const auto &series){return std::ranges::any_of(series,covered);});
        collectExamples(book,gray,word,page);
        if (word.layoutBlock || !word.latexText.isEmpty())
            learnPowers(gray,word,core::formulaSourceText(word),powers,&book,page);
    }
    limitExamples(book);
}

bool revisitInlinePairs(core::OcrPage &page, const QImage &image, const BookSubscripts &book,
                        const QVector<PendingInlinePair> &pending, std::stop_token stop)
{
    if (pending.isEmpty() || (book.examples.isEmpty() && book.powers.isEmpty() && book.glyphs.empty())) return false;
    const auto gray=image.convertToFormat(QImage::Format_Grayscale8);
    QHash<QString,int> indices;
    for (int i=0; i<page.words.size(); ++i) indices.insert(page.words.at(i).id,i);
    bool changed=false;
    for (const auto &saved : pending) {
        if (stop.stop_requested()) return false;
        const int i=indices.value(saved.wordId,-1);
        if (i<0) continue;
        const auto &word=page.words.at(i);
        const auto &alt=word.alternative;
        if (word.text!=saved.source || word.bounds!=saved.bounds || alt.text!=saved.suggestion ||
            (!alt.text.isEmpty() && (alt.engine!=inlineMathEngine || !alt.formula ||
                alt.sourceTokens!=QStringList{word.text} || page.specialistSpan(i).isEmpty()))) continue;
        auto candidate=word;
        candidate.alternative={};
        if (!editable(candidate) || !candidate.scripts.isEmpty() || word.text.size()<2) continue;
        const auto hint=bookPairCandidate(gray,word.bounds,word,page.number,book,true);
        // The small glyph may be familiar even when its base never repeated.
        // An independent visual vote can restore formatting of matching text.
        // Let the reviewer resolve a change to the actual character.
        if (word.text.size()==2 && !book.glyphs.empty() &&
            (hint.isEmpty() || hint.front()=='?' || hint.endsWith('?'))) {
            const auto ink=book.glyphs.match(gray,word.bounds,page.number,word);
            const auto label=word.text.left(1)+ink.role+ink.index;
            const auto mark=QString("?")+label.mid(1);
            if (ink && (ink.strong || ink.reviewedMatch) &&
                (hint.isEmpty() || hint==mark || hint==label.left(2)+"?")) {
                const auto match=std::ranges::find(saved.choices,label,&PendingInlinePair::Choice::label);
                // A reviewed shape alone cannot break a tie between decoder
                // candidates. Leave those to the joint checks below.
                if (match!=saved.choices.end() && match->unambiguous) {
                    if (ink.strong && word.text[1]==ink.index &&
                        (alt.text.isEmpty() || alt.text==match->latex)) {
                        applyIndex(candidate,1,ink.index,ink.box,false,ink.role=='^' ?
                            ScriptPosition::Superscript : ScriptPosition::Subscript);
                        candidate.readingEngine=inlineMathEngine;
                        page.words[i]=std::move(candidate);
                        changed=true;
                        continue;
                    }
                    if (alt.text.isEmpty() && hint.isEmpty() &&
                        (!word.text[1].isDigit() || word.text[1]==ink.index)) {
                        page.words[i].alternative={inlineMathEngine,match->latex,{word.text},true,{}};
                        changed=true;
                        continue;
                    }
                }
            }
        }
        if (hint.isEmpty()) continue;
        const bool markOnly=hint.startsWith('?');
        for (const auto &choice : saved.choices) {
            if (markOnly) {
                if (choice.label.size()!=3 || choice.label.mid(1)!=hint.mid(1) ||
                    choice.label.front()!=word.text.front() ||
                    (word.text[1].isDigit() && word.text[1]!=hint.back())) continue;
            } else if (choice.label!=hint || !applyBookScript(candidate,choice.latex,gray,book)) continue;
            if (!markOnly && choice.unambiguous) {
                candidate.readingEngine=inlineMathEngine;
                page.words[i]=std::move(candidate);
            } else {
                // A later reference may settle the ordering for review. A
                // runner-up still lacks independent automatic-edit confidence.
                const auto text=choice.latex+word.text.mid(2);
                if (alt.text==text) break;
                page.words[i].alternative={inlineMathEngine,text,{saved.source},true,{}};
            }
            changed=true;
            break;
        }
    }
    return changed;
}

bool revisitSubscripts(core::OcrPage &page, const QImage &image, const BookSubscripts &book, std::stop_token stop)
{
    const auto gray=image.convertToFormat(QImage::Format_Grayscale8);
    const auto before=page.words;
    matchSubscripts(page,gray,book,stop);
    checkScriptLayout(page,gray,book,stop);
    // A later page may confirm a previously ambiguous formula retry.
    // Match the native ink independently and require agreement on both
    // the visible text and the location of the subscript.
    static const QRegularExpression singleIndex(R"(^([^_^]+)_\{([^{}]+)\}([^_^]*)$)");
    for (int i=0;i<page.words.size();++i) {
        if (stop.stop_requested()) return false;
        const auto &word=page.words.at(i);
        const auto &alt=word.alternative;
        if (alt.engine==inlineMathEngine || !alt.formula || alt.sourceTokens.size()!=1 || page.specialistSpan(i).isEmpty() ||
            alt.text.size()>96 || !gray.rect().contains(word.bounds)) continue;
        const auto m=singleIndex.match(alt.text);
        if (!m.hasMatch()) continue;
        auto candidate=word;
        candidate.alternative={};
        if (!editable(candidate)) continue;
        matchOperand(candidate,gray,book,page.number);
        if (candidate.scripts.size()!=1 || candidate.text==word.text) continue;
        const auto &script=candidate.scripts.first();
        if (script.position!=ScriptPosition::Subscript ||
            core::unicodeMath(m.captured(1))!=candidate.text.left(script.start) ||
            core::unicodeMath(m.captured(2))!=candidate.text.mid(script.start,script.length) ||
            (m.captured(3).isEmpty() ? candidate.text.size()!=script.start+script.length :
                core::unicodeMath(m.captured(3))!=candidate.text.mid(script.start+script.length))) continue;
        page.words[i]=std::move(candidate);
    }
    if (stop.stop_requested()) return false;
    for (int i=0; i<before.size(); ++i) {
        const auto &a=before[i], &b=page.words.at(i);
        if (a.text!=b.text || a.bounds!=b.bounds || a.scripts.size()!=b.scripts.size()) return true;
        for (int j=0; j<a.scripts.size(); ++j)
            if (a.scripts[j].start!=b.scripts[j].start || a.scripts[j].length!=b.scripts[j].length ||
                a.scripts[j].position!=b.scripts[j].position || a.scripts[j].relativeBox!=b.scripts[j].relativeBox)
                return true;
    }
    return false;
}

void refinePageSymbols(core::OcrPage &page, const QImage &image, std::stop_token stop, BookSubscripts *book)
{
    if (image.isNull()) return;
    const auto gray = image.convertToFormat(QImage::Format_Grayscale8);
    if (book) book->glyphs.learnPage(page.number,gray,page.words,stop);
    if (page.words.isEmpty()) return;

    BookSubscripts local;
    auto &dictionary=book ? *book : local;
    collectSubscripts(page,gray,dictionary,stop);
    matchSubscripts(page,gray,dictionary,stop);
    checkScriptLayout(page,gray,dictionary,stop);
    Examples examples;
    Examples powers;
    QVector<QImage> stems;
    QSet<QChar> inverseBases;
    bool congruence = false;
    for (const auto &word : std::as_const(page.words)) {
        if (stop.stop_requested()) return;
        if (!word.reviewed && (word.readingEngine==inlineMathEngine || word.readingEngine=="fastimr-book")) continue;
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
        if (!boundIndexPattern().match(source).hasMatch()) learnFormula(gray,word,source,examples);
        learnPowers(gray,word,source,powers,book,page.number);
    }
    if (book) limitExamples(*book);
    verifyFormulaIndices(page,gray,dictionary,stop);
    for (int i=0; i<page.words.size(); ++i) {
        if (stop.stop_requested()) return;
        auto &word = page.words[i];
        checkTrailingSign(word,gray);
        if (word.reviewed || word.layoutBlock || word.geometryInferred || word.text!=word.originalText ||
            !word.latexText.isEmpty() || !word.alternative.text.isEmpty() || word.bounds.isEmpty() ||
            !gray.rect().contains(word.bounds) || !core::mathTextSpans(word.text).isEmpty()) continue;
        if (!examples.isEmpty()) refineIndices(gray,word,examples,stems);
        if (!powers.isEmpty()) refinePower(gray,word,powers);
        refineNegativePower(gray,word,inverseBases);
        checkMembership(page,i,word,gray);
        checkHeadingSquare(page,i,gray);
        const bool candidate = suspiciousRelation(page,i) ||
            (congruence && (word.text=="=" || word.text=="&" || word.text=="12") && betweenOperands(page,i));
        if (candidate && congruenceSign(gray,word.bounds)) {
            word.text = word.originalText = QStringLiteral("≅");
            word.scripts.clear();
        }
    }
}
}
