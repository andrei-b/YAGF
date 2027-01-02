#include "pageformulas.h"

#include "formulagrowth.h"
#include "formulatext.h"
#include "inlineexpression.h"
#include "pageformulaink.h"

#include <QRegularExpression>
#include <algorithm>

namespace yagf::processing {
using core::OcrWord;
using namespace pageink;

static const QRegularExpression rightArrow(R"(→|\\(?:to|(?:long)?rightarrow)(?![A-Za-z]))");

// Text OCR often loses the detached lower stroke of ≤ or ≥. Check the
// printed angle and its bar (including the slanted style) before allowing
// a change from a strict inequality. Require evidence for every sign.
static bool printedInequalities(const QImage &gray, QRect box, int expected)
{
    if (expected<=0 || gray.isNull() || !gray.rect().contains(box) ||
        qint64(box.width())*box.height()>8000000) return false;
    const auto ink=inkComponents(gray,box);
    if (ink.size()>150) return false;
    int count=0;
    for (const auto &angle : ink) {
        const int w=angle.width();
        if (w<7 || angle.height()<.52*w || angle.height()>1.12*w ||
            angle.height()<.36*box.height()) continue;
        const auto below=[&](QRect bar) {
            // Slanted bars can start slightly to the side of the angle.
            const double tolerance=bar.height()>=.25*w ? .23*w : .14*w;
            return std::abs(bar.left()-angle.left())<=tolerance &&
                   std::abs(bar.right()-angle.right())<=tolerance &&
                   std::abs(bar.width()-w)<=.18*w &&
                   bar.height()<=.64*angle.height() && bar.top()>angle.center().y() &&
                   bar.bottom()-angle.bottom()>=.09*w && bar.bottom()-angle.bottom()<=.40*w;
        };
        count+=std::ranges::any_of(ink,below);
    }
    return count==expected;
}

// A narrow arrowhead can be the only part of a right arrow that the
// text reader notices. Require a connected shaft, two wings to its right
// and ink on both sides. A detached dash followed by '>' is insufficient.
static bool printedRightArrow(const QImage &gray, QRect box, QRect native)
{
    if (box.height()<9 || !gray.rect().contains(box) || qint64(box.width())*box.height()>8000000)
        return false;
    const auto parts=inkComponents(gray,box,165);
    for (const auto &part : parts) {
        if (part.width()<.6*box.height() || !native.contains(part.center()) ||
            part.left()-box.left()<.22*box.height() || box.right()-part.right()<.22*box.height() ||
            std::abs(part.center().y()-box.center().y())>.25*box.height()) continue;
        if (rightArrowInk(gray,part) &&
            std::ranges::any_of(parts,[&](QRect r){return r.right()<part.left() && r.height()>=.3*box.height();}) &&
            std::ranges::any_of(parts,[&](QRect r){return r.left()>part.right() && r.height()>=.3*box.height();}))
            return true;
    }
    return false;
}

// A Cyrillic word can also be the Latin base and small index of a
// formula. Require an independent book match, a plausible base and a
// separate small component in the right position. An actual punctuation
// mark after the index must survive.
static bool printedBookScript(const QImage &gray, const OcrWord &word,
                              const OcrWord &reading, const QString &plain)
{
    const auto &s=word.text;
    const bool lost=s==",";
    const bool dropped=s==QStringLiteral("Д,") && plain.startsWith('D') &&
        reading.confidence>=98 && word.confidence<90;
    // Cyrillic OCR can report a soft/hard sign instead of a low '2' or
    // 'k'. A printed digit is never replaced by this exception.
    const bool sign=s.size()>=2 && QStringLiteral("ьЬъЪ").contains(s[1]);
    if (reading.readingEngine!="fastimr-book" || reading.confidence<88 ||
        word.confidence<0 || (word.confidence>=80 && !dropped) ||
        (!lost && (s.size()<2 || s.size()>3 || s.front().script()!=QChar::Script_Cyrillic)) ||
        plain.size()<2 || plain.size()>3 || !plain.front().isUpper() ||
        plain.front().script()!=QChar::Script_Latin ||
        (!plain[1].isLower() && !(sign && plain[1].isDigit())) ||
        reading.text.count("_{")+reading.text.count("^{")!=1 ||
        !gray.rect().contains(word.bounds)) return false;
    const bool greek=plain[1].script()==QChar::Script_Greek;
    if (!greek && (lost || (!plain[1].isDigit() && plain[1].script()!=QChar::Script_Latin) ||
                   reading.confidence<98 || !s.front().isUpper() || !s[1].isLetter())) return false;
    const bool rounded=plain.front()=='D' && (dropped || s.front()==u'О' ||
        (s.front()==u'Ш' && word.confidence<25));
    if (!lost && !(greek && rounded) && plain.front()!=latinCapital(s.front().toUpper())) return false;
    static const QString stops=QStringLiteral(".,;");
    if ((!lost && !stops.contains(s[1]) && !(s[1].isLetter() && (word.confidence<65 || (sign && !greek)))) ||
        (s.size()==3 && plain.mid(2)!=s.mid(2)) ||
        (plain.size()==3 && (!stops.contains(plain.back()) || plain.back()!=s.back()))) return false;
    auto ink=inkComponents(gray,word.bounds);
    ink.removeIf([&](QRect r){return r.height()<.07*word.bounds.height() && r.width()<.07*word.bounds.height();});
    const int n=plain.size()+(plain.endsWith(';') ? 1 : 0);
    if (ink.size()!=n) return false;
    std::ranges::sort(ink,{},&QRect::left);
    const auto &base=ink[0], &mark=ink[1];
    const int h=base.height();
    if (h<12 || mark.left()-base.right() > .35*h || mark.left()<base.right()-.10*h ||
        mark.height()<.34*h || mark.height()>.82*h || mark.width()<.19*h ||
        mark.width()>.73*base.width() || mark.width()>.72*h) return false;
    // A lone comma from the text reader sometimes covers the entire
    // pair. Only recover a strongly displaced subscript in that case.
    if ((lost || dropped) && (n!=2 || (lost && word.confidence>=70) || !reading.text.contains("_{") ||
                 base.width()<.45*h || mark.height()<.48*h || mark.bottom()<base.bottom()+.24*h))
        return false;
    if (n>2 && (ink[2].left()<=mark.right() || ink[2].height()>.45*h)) return false;
    if (sign && (plain[1].isDigit() || word.confidence>=65) &&
        (!reading.text.contains("_{") || mark.height()<.45*h || mark.bottom()<base.bottom()+.20*h)) return false;
    if (reading.text.contains('^'))
        return mark.bottom()<=base.bottom()-.25*h && mark.top()<=base.top()+.25*h;
    return mark.bottom()>=base.bottom()+.13*h && mark.top()>=base.top()+.40*h &&
           mark.center().y()>=base.bottom()-.08*h;
}

// If the text reader lost both decorations, require independent
// evidence for each script and any sentence punctuation that follows.
static bool printedBookStack(const QImage &gray, const OcrWord &word, const OcrWord &reading)
{
    const auto &s=word.text;
    static const QRegularExpression pair(R"(^[A-Z]_\{[a-z0-9]\}\^\{[a-z0-9]\}([.,]?)$)");
    if (reading.readingEngine!="fastimr-book" || reading.confidence<97 ||
        word.confidence<0 || word.confidence>=55 || s.size()!=2 || !s[0].isUpper() ||
        !QStringLiteral(".,;").contains(s[1]) || !gray.rect().contains(word.bounds)) return false;
    const auto match=pair.match(reading.text);
    if (!match.hasMatch() || reading.text.front()!=latinCapital(s.front()) ||
        (!match.captured(1).isEmpty() && match.captured(1)!=s.mid(1))) return false;
    auto parts=inkComponents(gray,word.bounds);
    std::ranges::sort(parts,{},&QRect::left);
    if (parts.size()<3 || parts.size()>6) return false;
    const auto base=parts.takeFirst();
    const int h=base.height();
    if (h<12 || base.width()<.45*h || base.width()>1.45*h) return false;
    QRect upper,lower;
    const bool stop=match.capturedLength(1);
    const auto tail=stop ? parts.takeLast() : QRect{};
    for (const auto &part : parts) {
        if (part.left()<base.right()-.1*h || part.left()>base.right()+.55*h) return false;
        (part.center().y()<base.center().y() ? upper : lower)|=part;
    }
    const auto sized=[&](QRect mark) {
        return mark.height()>=.30*h && mark.height()<=.79*h && mark.width()>=.18*h &&
            mark.width()<=.82*h && mark.left()-base.right()<=.33*h;
    };
    return sized(upper) && sized(lower) && upper.top()<=base.top()+.12*h &&
        lower.bottom()>=base.bottom()+.20*h && lower.top()-upper.bottom()>=.19*h &&
        std::abs(upper.left()-lower.left())<=.19*h &&
        (!stop || (tail.left()>std::max(upper.right(),lower.right()) &&
                   tail.top()>base.center().y() && tail.height()<=.45*h && tail.width()<=.32*h));
}

// A two-letter word and an indexed Greek letter can have the same
// transcription (e.g. "Ay" for λ₂). Require both an independent book
// match and a digit-sized component below the printed base. Keep explicit
// digits, ordinary letter pairs and final punctuation protected.
static bool printedBookIndex(const QImage &gray, const OcrWord &word,
                             const OcrWord &reading, const QString &plain)
{
    const auto &native=word.text;
    if (reading.readingEngine!="fastimr-book" || reading.confidence<97 ||
        reading.text.count("_{")!=1 || reading.text.contains('^') || native.size()<2 ||
        native.size()>3 || plain.size()!=native.size() || !plain[1].isDigit() ||
        plain.mid(2)!=native.mid(2) || (native.size()==3 && !QStringLiteral(".,;").contains(native.back())) ||
        !(QStringLiteral(",;").contains(native[1]) || (native[1].isLetter() && word.confidence<85))) return false;
    static const QString similar=QStringLiteral("AАavpuy");
    static const QString greek=QStringLiteral("λλανρμγ");
    const int i=similar.indexOf(native.front());
    if (i<0 || plain.front()!=greek[i]) return false;
    auto ink=inkComponents(gray,word.bounds);
    if (ink.size()!=native.size()) return false;
    std::ranges::sort(ink,{},&QRect::left);
    const auto &base=ink[0];
    return base.height()>=9 && ink[1].bottom()>base.bottom() &&
           displacedNeighbor({base.height(),base.bottom()+1,base.width(),{}},base,ink[1]);
}

// Text OCR sometimes treats the end of a fraction rule as '>' in a
// token like "x=>", or reports one stroke of '=' twice on adjacent
// lines. Verify every component to the left of the rule before merging.
static bool printedFractionAssignment(const QImage &gray, const OcrWord &reading, QRect rule,
                                      const QVector<OcrWord> &words, const QVector<int> &span)
{
    static const QRegularExpression assignment(R"(^\p{L}=(-?)\\frac\{)");
    const auto match=assignment.match(reading.text);
    if (!match.hasMatch() || !gray.rect().contains(reading.bounds) || !reading.bounds.contains(rule))
        return false;
    for (int i : span) {
        const auto &word=words[i];
        if (!word.text.contains('=') && !word.text.contains('>')) continue;
        if (word.confidence<0 || word.confidence>=55 || word.bounds.right()>rule.right()+1) return false;
        if (word.text.contains('>') && (!word.text.contains('=') || !word.bounds.intersects(rule) ||
            word.bounds.right()<rule.right()-.12*rule.width())) return false;
        if (word.bounds.left()>=rule.left() && (word.bounds.bottom()>=rule.top() ||
            inkComponents(gray,word.bounds).size()!=1)) return false;
    }
    auto left=reading.bounds;
    left.setRight(rule.left()-1);
    Line line{reading.bounds.height()*2/5,0,0,inkComponents(gray,left,171)};
    auto &parts=line.glyphs;
    std::ranges::sort(parts,{},&QRect::left);
    if (match.capturedLength(1)) {
        if (parts.size()<3) return false;
        const auto minus=parts.takeLast();
        if (minus.width()<4*minus.height() || minus.width()<.55*line.height ||
            std::abs(minus.center().y()-rule.center().y())>.2*line.height ||
            minus.left()<=parts.back().right()) return false;
    }
    if (parts.size()<2 || parts.size()>3 || parts.front().height()<.6*line.height) return false;
    const auto base=parts.takeFirst();
    if (parts.front().left()<=base.right() || (parts.size()==2 &&
        std::abs(parts.front().left()-parts.back().left())>.18*line.height)) return false;
    return equalsSign(line,left,gray);
}

// Compare with the text OCR after checking ambiguous signs against
// the original strokes. Never discard an independent operator.
static QString nativeSpan(const QVector<OcrWord> &words, const QVector<int> &span, const OcrWord &reading,
                          const QImage &gray, QRect fractionRule, const QImage &detail)
{
    const auto &latex=reading.text;
    const bool missingEquality=latex.contains('-') && latex.contains('=') &&
        std::ranges::count_if(span,[&](int i){return words[i].text.contains('=');})>latex.count('=');
    static const QRegularExpression angle(">");
    static const QRegularExpression dash(QStringLiteral("[−–—-]"));
    const bool hasArrow=latex.count(rightArrow)==1;
    const bool missingArrow=hasArrow &&
        std::ranges::none_of(span,[&](int i){return words[i].text.contains(u'→');});
    const bool hasAngle=missingArrow && std::ranges::any_of(span,[&](int i){return words[i].text.contains('>');});
    const auto &arrowGuess=hasAngle ? angle : dash;
    const bool checkArrow=reading.readingEngine.startsWith("fastimr") && reading.confidence>=90 &&
        missingArrow && std::ranges::count_if(span,[&](int i){return words[i].text.contains(arrowGuess);})==1;
    QString native;
    for (int i : span) {
        const auto &word=words[i];
        // A wide OCR box and the smaller sign box nested within it
        // can both report the same arrow. Count the printed mark once.
        if (hasArrow && word.text==u'→' && native.endsWith(u'→') &&
            reading.readingEngine.startsWith("fastimr") && reading.confidence>=90 &&
            std::ranges::any_of(span,[&](int j) {
                return words[j].text.size()>1 && words[j].text.endsWith(u'→') &&
                    words[j].bounds.contains(word.bounds.center());
            }) && printedRightArrow(gray,reading.bounds,word.bounds)) continue;
        if (missingArrow && word.text.count(arrowGuess)==1) {
            if (checkArrow && (word.confidence<85 || !hasAngle) &&
                printedRightArrow(gray,reading.bounds,word.bounds)) {
                native+=QString(word.text).replace(arrowGuess,QStringLiteral("→"));
                continue;
            }
            if (!hasAngle && !latex.contains('-') && !latex.contains(u'−')) return {};
        }
        // A thin numerator directly above the fraction bar can resemble
        // a plus. Keep all signs outside the independently located column.
        if (!fractionRule.isEmpty() && word.text.startsWith('+') && word.confidence<80 &&
            word.bounds.contains(fractionRule.center()) && word.bounds.height()>1.4*fractionRule.width() &&
            std::abs(word.bounds.left()-fractionRule.left())<=.18*fractionRule.width() &&
            latex.contains("\\frac{1}")) {
            native+=word.text.mid(1);
            continue;
        }
        if (span.size()>=3 && slashedEquals(gray,word)) {
            native+=u'≠';
            continue;
        }
        // A wide equals sign can be transcribed as two, even when it
        // shares a word with the left operand. Require exactly two
        // aligned, isolated bars at the right edge of that word.
        if (word.text.endsWith("==") && gray.rect().contains(word.bounds)) {
            auto ink=inkComponents(gray,word.bounds);
            if (ink.size()==3 && word.text=="==" && latex.contains("\\equiv") &&
                reading.readingEngine.startsWith("fastimr") && reading.confidence>=94) {
                std::ranges::sort(ink,{},&QRect::top);
                const int width=word.bounds.width();
                if (width>=9 && std::ranges::all_of(ink,[&](QRect r) {
                        return r.width()>=.70*width && r.width()>=3*r.height();
                    }) && ink[0].bottom()<ink[1].top() && ink[1].bottom()<ink[2].top() &&
                    ink[2].bottom()-ink[0].top()<=.60*width &&
                    std::abs(ink[0].top()+ink[2].top()-2*ink[1].top())<=.12*width) {
                    native+=u'≡';
                    continue;
                }
            }
            std::ranges::sort(ink,{},&QRect::left);
            const auto n=ink.size();
            if (!latex.contains("\\equiv") && n>=2 && (word.text=="==" ? n==2 : n>2) &&
                std::ranges::all_of(ink.cend()-2,ink.cend(),[&](QRect r) {
                    return r.width()>=3*r.height() && r.width()>=.55*word.bounds.height() &&
                           word.bounds.right()-r.right()<=.12*r.width();
                }) && !ink[n-2].intersects(ink[n-1]) &&
                std::abs(ink[n-2].left()-ink[n-1].left())<=.14*ink[n-1].width() &&
                std::none_of(ink.cbegin(),ink.cend()-2,[&](QRect b){return b.right()>=ink[n-2].left();})) {
                native+=word.text.chopped(1);
                continue;
            }
            if (word.text=="==" && latex.count('=')==1 && word.confidence<65 &&
                reading.readingEngine.startsWith("fastimr") && reading.confidence>=95 &&
                !detail.isNull() && detail.size()==gray.size()*2 && detail.format()==QImage::Format_Grayscale8) {
                auto region=QRect(word.bounds.topLeft()*2,word.bounds.size()*2);
                region&=QRect(reading.bounds.topLeft()*2,reading.bounds.size()*2);
                const auto bars=inkComponents(detail,region,175);
                if (bars.size()==2 && !printedEquals(bars,region,region.width(),detail).isEmpty()) {
                    native+='=';
                    continue;
                }
            }
        }
        // When the text reader reports several equalities, verify a
        // possible minus against the ink. Its single stroke must be
        // present in the new reading, as must the remaining equality.
        if (missingEquality && word.text=="=" && word.confidence>=0 && word.confidence<75 && span.size()>=3 &&
            word.bounds.width()>=2*word.bounds.height() && word.bounds.width()>=9 &&
            gray.rect().contains(word.bounds)) {
            const auto ink=inkComponents(gray,word.bounds);
            if (ink.size()==1 && ink[0].width()>=.8*word.bounds.width() &&
                ink[0].width()>=2*ink[0].height()) {
                native+=u'−';
                continue;
            }
        }
        native+=word.text;
    }
    return native;
}

static bool plausibleSingleWord(const OcrWord &word, QString native, const OcrWord &reading,
                                const QImage &gray, QRect fractionRule)
{
    const auto &latex=reading.text;
    // A one-letter guess cannot account for the other ink in a word
    // selected because it looked indexed, even with garbled punctuation.
    if (native.size()>1 && latex.size()==1 && latex.front().isLetter()) return false;
    // Some page segmentations keep the base and the first few script
    // strokes as one short word, discarding the arrow and its target.
    // Only trust an extension if the entire arrow is outside that word.
    if (native.size()<=2 && word.confidence>=0 && word.confidence<55 &&
        reading.readingEngine.startsWith("fastimr") && reading.confidence>=94 &&
        reading.bounds.contains(word.bounds.center()) &&
        reading.bounds.right()>word.bounds.right()+reading.bounds.height() &&
        latex.count(rightArrow)==1) {
        auto missing=reading.bounds;
        missing.setLeft(word.bounds.right()+1);
        if (printedRightArrow(gray,reading.bounds,missing)) return true;
    }
    // A single, unreliable word can span both floors of the stack.
    // In that case it provides no independent evidence for a base letter.
    if (!fractionRule.isEmpty() && latex.startsWith("\\frac{")) {
        const auto &b=word.bounds;
        if (word.confidence>=0 && word.confidence<55 && native.size()<=2 &&
            std::ranges::all_of(native,[](QChar c){return c.isLetter();}) &&
            b.contains(fractionRule.center()) && b.height()>=.8*reading.bounds.height() &&
            b.top()<fractionRule.top() && b.bottom()>fractionRule.bottom()) return true;
    }
    if (native==",") {
        const auto text=core::unicodeMath(QString(latex).remove('_'));
        return text && printedBookScript(gray,word,reading,
                                         text->normalized(QString::NormalizationForm_KC).remove(' '));
    }
    if (simpleDifferential(native) && !latex.contains('_') && !latex.contains('^')) {
        if (reading.readingEngine!="fastimr-book" || reading.confidence<96) return false;
        if (native.front()=='d') return latex==native;
        return latex=="\\Delta "+native.mid(1);
    }
    // Both indices of a product can be read as punctuation. A book match
    // must keep every printed capital and put both indices in place.
    static const QRegularExpression product(R"(^(\p{Lu}{1,2})[,;](\p{Lu})[,;]$)");
    const auto pair=product.match(native);
    if (pair.hasMatch() && reading.readingEngine=="fastimr-book" && reading.confidence>=95 &&
        word.confidence<65 && latex.count("_{")==2) {
        QString expected=native;
        for (auto &ch : expected) ch=latinCapital(ch);
        auto value=latex;
        static const QRegularExpression index(R"(_\{[a-z]\})");
        if (value.replace(index,";")==expected.replace(',', ';')) return true;
    }
    // Short, clear operands and function calls have little context. Reject
    // changes to a known base, prime or index so native script matching and
    // the book dictionary still have the original reading to work with.
    static const QRegularExpression attached(R"(^((?:arc)?(?:sin|cos|tan|cot)|ln|log|exp)([tuvxyz][.,;:]?)$)");
    const auto function=attached.match(native);
    if (function.hasMatch()) {
        const auto name=function.captured(1), arg=function.captured(2);
        return latex=="\\"+name+" "+arg || latex=="\\operatorname{"+name+"}"+arg;
    }
    static const QRegularExpression shortName(R"(^\p{L}[\p{L}\d,;’′'*]{0,3}[.,;]?$)");
    static const QRegularExpression indexedCall(R"(^[A-Z][\dijklmndqr]\()");
    static const QRegularExpression call(R"(^[A-Z]\(\p{L}\)[.,;]?$)");
    if (!shortName.match(native).hasMatch() && !indexedCall.match(native).hasMatch() &&
        !call.match(native).hasMatch()) return true;
    // On a Cyrillic text line identical type can carry a different Unicode
    // code point. Permit only the visual equivalent of a decorated base.
    // All checks on the index, primes and remaining characters still apply.
    if (reading.confidence>=90 && (reading.readingEngine=="fastimr" || reading.readingEngine=="fastimr-book") &&
        (latex.contains('_') || latex.contains('^') || latex.contains('\''))) {
        static const QString cyrillic=QStringLiteral("АВЕКМНОРСТХаеорсху");
        static const QString latin=QStringLiteral("ABEKMHOPCTXaeopcxy");
        const auto i=cyrillic.indexOf(native.front());
        if (i>=0 && latex.front()==latin[i]) native[0]=latin[i];
        // Italic Cyrillic п resembles a mathematical n. Require an
        // independent book match before changing the letter's alphabet.
        if (native.front()==u'п' && latex.front()=='n' && reading.readingEngine=="fastimr-book" &&
            reading.confidence>=96 && word.confidence<85) native[0]='n';
    }
    // A prime is a complete decoration on its own. Preserve the base,
    // number of primes and trailing punctuation even without a ^ or _.
    static const QRegularExpression decorated(R"(^(\p{L})([’′']{1,2}|\*)([.,;]?)$)");
    const auto mark=decorated.match(native);
    if (mark.hasMatch()) {
        const auto base=mark.captured(1), suffix=mark.captured(3);
        if (mark.captured(2)=="*")
            return latex==base+"^{\\ast}"+suffix || latex==base+"^{*}"+suffix;
        const auto count=mark.capturedLength(2);
        return latex==base+QString(count,'\'')+suffix ||
               latex==base+QString(count,u'′')+suffix ||
               latex==base+"^{"+QStringLiteral("\\prime").repeated(count)+"}"+suffix;
    }
    if ((native.contains(u'’') || native.contains(u'′')) &&
        !latex.contains("prime") && !latex.contains('\'') && !latex.contains(u'′')) return false;
    auto text=core::unicodeMath(QString(latex).remove('_').remove('^'));
    if (!text) return false;
    const auto plain=text->normalized(QString::NormalizationForm_KC).remove(' ');
    if (printedBookStack(gray,word,reading) ||
        printedBookIndex(gray,word,reading,plain) ||
        printedBookScript(gray,word,reading,plain)) return true;
    if (plain.isEmpty() || plain.front()!=native.front()) return false;
    if (indexedCall.match(native).hasMatch() && !plain.startsWith(native.left(2)) &&
        !(native[1]=='i' && plain.startsWith(native.left(1)+"1("))) return false;
    if (call.match(native).hasMatch() && !plain.contains(native.mid(1,3))) return false;
    if (shortName.match(native).hasMatch()) {
        if (!latex.contains('_') && !latex.contains('^')) return false;
        if (latex.contains("\\boldsymbol") || latex.contains("\\mathfrak")) return false;
        if (latex.count('_')+latex.count('^')>1 || plain.size()>native.size()+1) return false;
        if (native.size()>1 && native[1].isLetterOrNumber() && !plain.startsWith(native.left(2)) &&
            !(native[1]=='7' && plain.startsWith(native.left(1)+"γ"))) return false;
    }
    return true;
}

// When a script has no Unicode equivalent YAGF displays it as ^(q) or
// _(q). A re-read can correct that glyph without preserving the two
// formatting parentheses. Require a single displaced mark on the scan.
static bool printedScriptNotation(const QImage &gray, const OcrWord &word, const OcrWord &reading)
{
    const auto &s=word.text, &latex=reading.text;
    if ((s.size()!=5 && s.size()!=7) || s[2]!='(' || s[4]!=')' || (s[1]!='^' && s[1]!='_') ||
        !s[0].isLetter() || !s[3].isLetterOrNumber() || (s.size()==7 && (s[5]!='=' || !s[6].isLetterOrNumber())) ||
        word.reviewed || s!=word.originalText || word.layoutBlock || word.geometryInferred ||
        !word.alternative.text.isEmpty() || !word.latexText.isEmpty() || word.confidence<0 || word.confidence>=85 ||
        (reading.readingEngine!="fastimr" && reading.readingEngine!="fastimr-book") || reading.confidence<98 ||
        latex.size()!=s.size() || latex.left(2)!=s.left(2) || latex[2]!='{' || latex[4]!='}' ||
        !latex[3].isLetterOrNumber() || latex.mid(5)!=s.mid(5)) return false;
    const auto &box=reading.bounds;
    if (!gray.rect().contains(box) || !box.contains(word.bounds.center()) ||
        box.height()<10 || box.height()>240 || box.width()>8*box.height()) return false;
    // At the normal threshold, two italic strokes can touch. Only try
    // separating them when there are too few components, never drop ink
    // from an extra delimiter to make the count fit.
    const int count=s.size()==5 ? 2 : 5;
    auto parts=inkComponents(gray,box);
    if (parts.size()<count) parts=inkComponents(gray,box,135);
    if (parts.size()!=count) return false;
    std::ranges::sort(parts,{},&QRect::left);
    const auto base=parts[0], mark=parts[1];
    const int h=base.height();
    if (h<9 || mark.height()<.32*h || mark.height()>h || mark.width()>1.1*h ||
        mark.left()<=base.center().x() || mark.left()-base.right()>.5*h) return false;
    if (count==5) {
        const auto sign=printedEquals({parts[2],parts[3]},box,h,gray);
        if (sign.isEmpty() || sign.left()<=mark.right() || parts[4].left()<=sign.right() ||
            std::abs(parts[4].bottom()-base.bottom())>.30*h) return false;
    }
    if (s[1]=='^') return mark.top()<base.top() && mark.bottom()<=base.bottom()-.22*h;
    return mark.top()>=base.top()+.35*h && mark.bottom()>=base.bottom()+.15*h;
}

// A narrow digit or the start of the Greek product can own a whole
// fraction. Require a separate rule with a glyph above and below it.
static bool printedFactor(const QImage &gray, QRect box, QRect argument)
{
    if (box.height()<14 || box.height()>240 || box.width()>12*box.height() ||
        !gray.rect().contains(box)) return false;
    const auto ink=inkComponents(gray,box,165);
    if (ink.size()>64) return false;
    for (const auto &bar : ink) {
        if (!argument.contains(bar.center()) || bar.width()<3*bar.height() ||
            bar.width()<.2*box.height() || bar.width()>.75*box.height() ||
            std::abs(bar.center().y()-box.center().y())>.16*box.height()) continue;
        bool above=false, below=false;
        for (const auto &g : ink) {
            if (g.height()<.2*box.height() || g.width()>1.2*bar.width() ||
                std::abs(g.center().x()-bar.center().x())>.25*bar.width()) continue;
            above |= g.bottom()<bar.top();
            below |= g.top()>bar.bottom();
        }
        if (above && below) return true;
    }
    return false;
}

bool plausiblePageFormula(const QVector<OcrWord> &words, const QVector<int> &span, const OcrWord &reading,
                          const QImage &gray, QRect fractionRule, const QImage &detail)
{
    const auto &latex=reading.text;
    if (span.isEmpty() || latex.trimmed().isEmpty() || (reading.confidence>=0 && reading.confidence<50) || latex.contains('\n') ||
        latex.contains("\\begin") || latex.contains("\\text{")) return false;
    if (!fractionRule.isEmpty() && (reading.readingEngine!="fastimr" || reading.confidence<90 ||
        !latex.contains("\\frac{") || !reading.bounds.contains(fractionRule))) return false;
    if (std::ranges::any_of(span,[&](int i){return i<0 || i>=words.size();})) return false;
    auto native=nativeSpan(words,span,reading,gray,fractionRule,detail);
    if (native.trimmed().isEmpty()) return false;
    // Balanced braces alone cannot tell whether the reader dropped a
    // minus, changed an element, or swallowed the final punctuation.
    const int brace=native.indexOf('{');
    if (brace>0 && (native[brace-1]==u'€' || native[brace-1]==u'∈') &&
        isSetEnumeration(native.mid(brace))) {
        const auto display=core::unicodeFormulaText(latex,true).text.remove(' ');
        const auto set=native.mid(brace).replace('-',u'−').replace(u'–',u'−').replace(u'—',u'−');
        if (display.size()<=set.size()+1 || !display.endsWith(u'∈'+set)) return false;
    }
    if ((span.size()==2 || (span.size()==3 && words[span[1]].text.size()==1 && words[span[1]].text[0].isDigit())) &&
        greekTrigProduct(words[span.first()].text,words[span.last()].text)) {
        // Keep the text model's function, letters and punctuation. Only
        // a visible fraction can replace or supply the missing factor.
        const auto display=core::unicodeFormulaText(latex,true).text.remove(' ');
        if (display!=native) {
            const auto &name=words[span.first()].text;
            const auto &product=words[span.last()].text;
            static const QRegularExpression fraction(R"(^\(\d/[1-9]\)$)");
            if (reading.confidence<90 || !reading.readingEngine.startsWith("fastimr") ||
                !display.startsWith(name) || !display.endsWith(product) ||
                !fraction.match(display.mid(name.size(),display.size()-name.size()-product.size())).hasMatch() ||
                !printedFactor(gray,reading.bounds,words[span[1]].bounds)) return false;
        }
    }
    if (const auto name=damagedTrigFunction(native); !name.isEmpty()) {
        // The extra window was justified by a printed theta. Reject
        // a result which drops that factor or changes the function.
        if (reading.confidence<90 || !latex.contains("\\theta") ||
            !(latex.startsWith("\\"+name) || latex.startsWith("\\operatorname{"+name+"}"))) return false;
    }
    if (const auto &w=words[span.first()]; w.text.size()==2 && w.text.front().isDigit() &&
        QStringLiteral(".,;").contains(w.text.back()) && native.trimmed()==w.text &&
        reading.bounds.right()>w.bounds.right()+.45*w.bounds.height()) {
        static const QRegularExpression indexed(R"(^[A-Z]_\{(?:[a-z0-9]|\\[a-z]+)\}[.,;]$)");
        return reading.readingEngine=="fastimr-book" && reading.confidence>=90 &&
            indexed.match(latex).hasMatch();
    }
    if (span.size()==1) {
        const auto &w=words[span.first()];
        if (printedScriptNotation(gray,w,reading))
            native.remove('(').remove(')');
        if (leadingFunction(gray,w)) {
            static const QRegularExpression call(R"(^[A-Za-z]\((?:[A-Z]|\\[A-Z][a-z]+)\)$)");
            return reading.readingEngine.startsWith("fastimr") && reading.confidence>=97 &&
                call.match(latex).hasMatch();
        }
        auto pair=obscuredPair(gray,w);
        if (pair.isNull() && w.text.size()<=2 && w.confidence<45 && !detail.isNull() &&
            detail.size()==gray.size()*2 && detail.format()==QImage::Format_Grayscale8) {
            auto fine=w;
            fine.bounds=QRect(w.bounds.topLeft()*2,w.bounds.size()*2);
            pair=obscuredPair(detail,fine);
        }
        if (!pair.isNull()) {
            static const QRegularExpression single(R"(^(?:[A-Z]|\\[a-z]+)([_^])\{(?:[A-Za-z0-9]|\\[a-z]+)\}$)");
            const auto checked=single.match(latex);
            return checked.hasMatch() && checked.captured(1)==pair &&
                ((reading.readingEngine=="fastimr-book" && reading.confidence>=88) ||
                 (reading.readingEngine=="fastimr" && !w.text.front().isDigit() &&
                  reading.confidence>=98 && latex.contains('\\')));
        }
    }
    if (span.size()==1 && raisedPair(gray,words[span.first()])) {
        static const QRegularExpression power(R"(^[A-Z]\^\{(?:[A-Za-z0-9]|\\[a-z]+)\}$)");
        if (reading.confidence>=98 && reading.readingEngine.startsWith("fastimr") &&
            power.match(latex).hasMatch()) return true;
    }
    if (!fractionRule.isEmpty() && native.contains('=') &&
        (native.contains('>') || native.count('=')>1) &&
        printedFractionAssignment(gray,reading,fractionRule,words,span))
        native=native.remove('>').remove('=')+'=';
    if (span.size()==1 && native.contains('+') && !latex.contains('+') &&
        reading.readingEngine=="fastimr-book" && reading.confidence>=97 &&
        words[span.front()].confidence<45 && latex.count("_{")>=2 && gray.rect().contains(reading.bounds)) {
        static const QRegularExpression indexed(R"(^[A-Z]?(?:[A-Z]_\{[a-z]\}){2,4}$)");
        if (indexed.match(latex).hasMatch() &&
            indexedRun(inkComponents(gray,reading.bounds),words[span.front()].bounds)==latex.count("_{")) {
            QString expected, found;
            for (auto c : native) if (c.isUpper()) expected+=latinCapital(c);
            for (auto c : latex) if (c.isUpper()) found+=c;
            if (expected==found) native.remove('+');
        }
    }
    if (!preservesInlineStructure(native,latex)) {
        // A slanted lower stroke may itself be transcribed as an angle.
        // Collapse a doubled sign only if that leaves the printed count.
        auto angles=QString(native).replace("<<","<").replace(">>",">");
        const int strict=angles.count('<')+angles.count('>');
        if (!strict || !preservesInlineStructure(angles.replace('<',u'≤').replace('>',u'≥'),latex)) return false;
        if (!printedInequalities(gray,reading.bounds,strict)) {
            // The scan's two strokes can merge at low resolution.
            if (detail.isNull() || detail.size()!=gray.size()*2 || detail.format()!=QImage::Format_Grayscale8 ||
                !reading.readingEngine.startsWith("fastimr") || reading.confidence<90 ||
                !printedInequalities(detail,QRect(reading.bounds.topLeft()*2,reading.bounds.size()*2),strict))
                return false;
        }
    }
    static const QRegularExpression relation(R"([=≅≈≡≠≤≥→]|\\(?:doteq|equiv|cong|sim|simeq|approx|to|mapsto|[lg]eq(?:slant)?|neq|rightarrow)\b)");
    if (native.contains('=') && (!latex.contains(relation) || latex.trimmed().startsWith('=') ||
        latex.trimmed().endsWith('='))) return false;
    if (latex.size()>32+10*native.size() || (span.size()==1 && native.count('(')==native.count(')') &&
        latex.count('(')!=latex.count(')'))) return false;
    if (native.contains("...") || native.contains(u'…') || native.contains(u'⋯')) {
        if (!latex.contains("dots") && !latex.contains("...") && !latex.contains("\\cdot\\cdot")) return false;
        if (native.count(',')>=2 && latex.count(',')<2) return false;
    }
    if (span.size()>1) {
        if ((span.size()<=3 && joinedComparison(words[span[span.size()-2]])) ||
            (span.size()==4 && words[span[0]].text.size()==2 && words[span[0]].text.endsWith(',') &&
            QStringLiteral("([{").contains(native.front()) &&
            !std::ranges::any_of(native,[](QChar c){return QStringLiteral(")]}").contains(c);}))) {
            static const QRegularExpression pair(R"(^[ij],[ij](?:[<>=]|\\[gl]eq(?:slant)?)\s*(?:[A-Za-z]|\d+)[.,;]?$)");
            if (reading.confidence<85 || !reading.readingEngine.startsWith("fastimr") ||
                !pair.match(latex).hasMatch()) return false;
        }
        // A repeated pair of capitals on both sides of a relation is
        // stronger evidence than a model replacing a letter with a sign.
        static const QRegularExpression capitals(R"(^([A-Z]{2}).*\1)");
        const auto repeated=capitals.match(native);
        if (repeated.hasMatch())
            for (const auto letter : repeated.captured(1))
                if (!latex.contains(letter)) return false;
        return true;
    }
    return plausibleSingleWord(words[span.first()],native,reading,gray,fractionRule);
}

} // namespace yagf::processing
