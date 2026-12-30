#include "inlinesymbols.h"
#include "formulagrowth.h"
#include "inlineexpression.h"
#include "formulatext.h"
#include "nestedformula.h"

#include <QRegularExpression>
#include <QUuid>
#include <algorithm>

namespace yagf::processing {
using core::ScriptPosition;
using core::OcrWord;

InlineSymbol measureInlineSymbol(const QImage &gray, const OcrWord &word,
                                 double height, double baseline, double midline, bool allowLetterRuns)
{
    const auto &text = word.text;
    const auto bounds = word.bounds;
    if (word.reviewed || word.layoutBlock || word.geometryInferred || text != word.originalText ||
        text.isEmpty() || text.size() > 8 || !text.front().isLetterOrNumber() ||
        height < 7 || height > 180 || bounds.width() > 6*height || bounds.height() > 3*height ||
        (!allowLetterRuns && text.size() >= 3 && text[1].isLetter() && text[2].isLetter() && text.front().isLower())) return {};

    const int pad = qRound(.42*height);
    auto boxes = inkComponents(gray, bounds.adjusted(-pad/2,-pad,pad,pad/2));
    std::ranges::sort(boxes, {}, [](QRect b){return b.left();});
    InlineSymbol result;
    for (QRect b : boxes) {
        if (b.height() < .72*height || b.height() > 1.65*height ||
            b.width() < .25*height || b.width() > 1.6*height ||
            std::abs(b.left()-bounds.left()) > .46*height ||
            std::abs(b.bottom()+1-baseline) > .36*height ||
            b.top() >= midline || b.bottom() <= midline || !b.intersects(bounds)) continue;
        result.base = b;
        break;
    }
    const QRect base = result.base;
    if (base.isEmpty()) return {};
    // Word boxes ending in descenders can pull the estimated baseline
    // below a tall initial letter. For a run, anchor the measurements to
    // that letter after checking its position against the line.
    if (allowLetterRuns && text.size()>=3 && !QStringLiteral("gjpqyQ").contains(text.front())) {
        baseline=base.bottom()+1;
        midline=base.y()+base.height()*.5;
    }
    // Descenders (especially Q) extend below the baseline of the line.
    const double h = std::clamp(baseline-base.y(), .76*base.height(), double(base.height()));
    QVector<QRect> lowerRun;
    for (QRect b : boxes) {
        if (b == base) continue;
        if (b.bottom() < base.top() && base.top()-b.bottom() <= .32*h &&
            b.height() <= .35*h && b.width() >= .28*h && b.width() <= 1.05*h &&
            b.width() >= 1.3*b.height() && std::abs(b.center().x()-base.center().x()) <= .25*h &&
            !QStringLiteral("ij").contains(text.front())) {
            result.accent = b;
            continue;
        }
        if (b.left() < base.right()+1-.24*h || !b.intersects(bounds)) continue;
        if (QStringLiteral(".,").contains(text.back()) && b.right() >= bounds.right()-.12*h &&
            b.width() <= .30*h && b.height() <= .52*h && b.top() >= baseline-.32*h) {
            result.suffix = text.back();
            continue;
        }
        // Test detached dots together with their stems, regardless of x order.
        if (b.width() <= .22*h && b.height() <= .21*h) continue;
        const double offset = (b.y()+b.height()*.5-midline)/h;
        const bool dash = b.width() >= .34*h && b.width() >= 3*b.height();
        const bool star = text.contains('*') && b.width() >= .24*h && b.width() <= .78*h &&
            b.height() >= .20*h && b.width() <= 1.65*b.height();
        const bool lower = offset >= .19 && b.top() >= base.top()+.33*h &&
            ((dash && !lowerRun.isEmpty()) || (b.bottom()+1 >= baseline+.10*h && b.bottom()+1 <= baseline+.52*h));
        const bool upper = offset <= -.20 && b.bottom()+1 <= baseline-.36*h &&
            (dash || star || b.top() <= base.top()+.04*h);
        if (!lower && !upper) return {};
        if (!dash && !(upper && star) && (b.height() < .32*h || b.height() > .83*h || b.width() > 1.12*h)) return {};
        auto &run = lower ? lowerRun : result.run;
        const QRect prev = run.isEmpty() ? base : run.last();
        if (b.left()-prev.right()-1 > .44*h) return {};
        if (!dash && b.height() <= .55*h && b.width() <= .43*h) {
            for (QRect dot : boxes) {
                if (dot.width() <= .22*h && dot.height() <= .21*h && dot.bottom() < b.top()-1 &&
                    b.top()-dot.bottom() <= .32*h && dot.center().x() >= b.left() && dot.center().x() <= b.right()) {
                    result.dotted = run.size();
                    b |= dot;
                    break;
                }
            }
        }
        result.minus |= dash;
        run.append(b);
    }
    if (result.run.isEmpty()) {
        result.run = lowerRun;
    } else {
        result.position = ScriptPosition::Superscript;
        if (result.minus && result.run.size()==1) return {};
        if (!lowerRun.isEmpty()) {
            if (lowerRun.size()!=1 || lowerRun.first().top()<=result.run.first().bottom() ||
                lowerRun.first().left()>result.run.first().right() ||
                lowerRun.first().right()<result.run.first().left()) return {};
            result.stackedLower = lowerRun.first();
        }
    }
    if (text.endsWith('.') && result.suffix.isEmpty()) return {};
    if (result.run.isEmpty() && text.size() != 1+result.suffix.size()) return {};
    if (!result.run.isEmpty() && !text.front().isLetter()) return {};
    return result;
}

namespace {
bool sameBody(const QImage &gray, QRect a, QRect b)
{
    if (std::abs(a.height()-b.height()) > .14*a.height() ||
        std::abs(a.width()-b.width()) > .24*a.width()) return false;
    const auto left = gray.copy(a).scaled(16, 16, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    const auto right = gray.copy(b).scaled(16, 16, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    int difference = 0;
    for (int y=0; y<16; ++y) for (int x=0; x<16; ++x)
        difference += std::abs(left.constScanLine(y)[x]-right.constScanLine(y)[x]);
    return difference < 256*44;
}

QRegion footprint(const InlineSymbol &symbol)
{
    const int pad = std::clamp(symbol.base.height()/6, 2, 6);
    QRegion shape = symbol.base.adjusted(-pad,-pad,pad,pad);
    if (!symbol.accent.isEmpty()) shape |= symbol.accent.adjusted(-pad,-pad,pad,pad);
    for (QRect b : symbol.run) shape |= b.adjusted(-pad,-pad,pad,pad);
    return shape;
}

int median(QVector<int> values)
{
    std::ranges::sort(values);
    return values[values.size()/2];
}
}

InlineSymbol measureLineSymbol(const QImage &gray, const QVector<OcrWord> &words, int index,
                               bool allowLetterRuns)
{
    const auto &word = words[index];
    QVector<int> heights, bottoms, middles;
    for (int j=std::max(0,index-8); j<std::min(int(words.size()),index+9); ++j) {
        const auto &w = words[j];
        if (j==index || w.block!=word.block || w.paragraph!=word.paragraph || w.line!=word.line ||
            w.layoutBlock || !w.inlineScripts().empty() || w.text.size()<2 || !w.text.front().isLetter()) continue;
        heights.append(w.bounds.height());
        bottoms.append(w.bounds.bottom()+1);
        middles.append(w.bounds.top()+w.bounds.bottom()+1);
    }
    if (heights.size()<2) return {};
    return measureInlineSymbol(gray,word,median(heights),median(bottoms),median(middles)/2.,allowLetterRuns);
}

namespace {
QString compactMath(QString text)
{
    static const QRegularExpression spacing(R"(\\[,;!: ]|\\(?:left|right|quad)\b|\s+)");
    static const QRegularExpression style(R"(\\(?:mathrm|mathbf|mathit|operatorname|text)\*?\{(\p{L}+)\})");
    // Keep a control word separate from the following operand when
    // whitespace is removed (for example "\in A").
    static const QRegularExpression relation(R"((\\[a-zA-Z]+)\s+(?=\p{L}))");
    text.replace(relation,"\\1{}").remove(spacing).replace(style,"\\1");
    return text;
}

// Prefer completing an open operator or delimiter to interpreting a tight
// run of damaged arguments as prose. A function name by itself is weak
// evidence, and a comma between complete expressions is a stopping point.
bool continuation(const QString &edge, QString fragment, bool left, bool scripted)
{
    static const QString op=QStringLiteral(R"((?:[=+*/<>≤≥≠≈∈→×−-]|\\(?:in|to|leq|geq|neq|approx|times|cong|equiv|subseteq|subset)\b))");
    static const QRegularExpression leading("^"+op), trailing(op+"$");
    static const QRegularExpression call(R"(^\p{L}{1,12}\([^()]{1,32}\)$)");
    static const QRegularExpression argument(R"(^[\p{L}\d_{}^,;.+*/−-]{1,24}$)");
    static const QRegularExpression variable(R"(^(?:\p{L}[\d₀-₉]*|\d+|\p{L}[_^][\p{L}\d]+)$)");
    static const QRegularExpression prose(R"(\p{L}{3,})");
    if (edge.isEmpty() || fragment.isEmpty()) return false;
    if (!left && QStringLiteral(".,;:").contains(edge.back())) return false;
    if (!left && QStringLiteral(".,;:").contains(fragment.back())) fragment.chop(1);
    if (fragment.isEmpty()) return false;
    bool connected=(left ? leading : trailing).match(edge).hasMatch();
    // The operator may have been classified as text along with its operand.
    const auto bridge=(left ? trailing : leading).match(fragment);
    if (!connected && bridge.hasMatch()) {
        fragment.remove(bridge.capturedStart(),bridge.capturedLength());
        connected=true;
    }
    if (fragment.isEmpty()) return false;
    const auto open=fragment.indexOf('(');
    if (left && open>=0 && !fragment.contains(')')) {
        const auto args=fragment.mid(open+1);
        static const QRegularExpression function(R"(^\p{L}{0,12}$)");
        return function.match(fragment.left(open)).hasMatch() &&
            (args.isEmpty() || (argument.match(args).hasMatch() && !prose.match(args).hasMatch())) &&
            (edge.count(')')>edge.count('(') || (connected && open>0 && args.endsWith(',')));
    }
    if (!left && edge.count('(')>edge.count(')') && fragment.endsWith(')')) {
        fragment.chop(1);
        return fragment.isEmpty() || (argument.match(fragment).hasMatch() && !prose.match(fragment).hasMatch());
    }
    if (call.match(fragment).hasMatch()) return connected && !prose.match(fragment.mid(open+1)).hasMatch();
    if (!connected) return false;
    if (variable.match(fragment).hasMatch()) return true;
    return scripted && argument.match(fragment).hasMatch() && !prose.match(fragment).hasMatch();
}

// An equals sign connects entire operands. Keep looking past the first
// variable for terms separated by operators or enclosed in brackets.
bool equationSide(QString side)
{
    if (side.isEmpty() || side.size()>96 || side.contains('=')) return false;
    if (QStringLiteral(".,;:").contains(side.back())) side.chop(1);
    if (side.isEmpty()) return false;
    static const QRegularExpression atom(
        R"(^(?:\d+(?:[.,]\d+)?|\p{L}(?:[_^]?[\d₀-₉]+)?|[A-Z]{2,4}\d*|[A-Z]\p{Ll}\d*|[xyzuvw][ijklmnpqrstxyz]|(?:rank|dim|ker|Ker|Im|det|deg|tr)[A-Z]\d*)$)");
    static const QRegularExpression function(R"(^\p{L}{1,12}\d*$)");
    static const QRegularExpression prose(R"(\p{Ll}{4,})"), bracket(R"([(\[{])");
    const auto term=[](QStringView t) {
        const auto open=bracket.match(t.toString()).capturedStart();
        if (open<0) return atom.match(t.toString()).hasMatch();
        return (open==0 || function.match(t.left(open).toString()).hasMatch()) &&
            QStringLiteral(")]}").contains(t.back()) && t.size()>open+2 &&
            !prose.match(t.mid(open).toString()).hasMatch();
    };
    const QStringView text(side);
    int start=QStringLiteral("+−-").contains(text.front()) ? 1 : 0;
    int depth=0;
    for (int k=start; k<text.size(); ++k) {
        const auto c=text[k];
        if (QStringLiteral("([{").contains(c)) ++depth;
        if (QStringLiteral(")]}").contains(c) && --depth<0) return false;
        if (depth || !QStringLiteral("+-−×·*/").contains(c)) continue;
        if (!term(text.mid(start,k-start))) return false;
        start=k+1;
    }
    return depth==0 && term(text.mid(start));
}

QString seedMath(const OcrWord &seed)
{
    return seed.layoutBlock ? compactMath(seed.text.mid(2,seed.text.size()-4)) : seed.text;
}

QVector<SymbolCrop> contextCrops(const QImage &gray, const core::OcrPage &page, std::stop_token stop, bool pattern)
{
    const auto &words=page.words;
    const auto &regions=page.imageRegions;
    QVector<SymbolCrop> result;
    QRegion claimed;
    for (int i=0; i<words.size(); ++i) {
        if (stop.stop_requested()) return {};
        const auto &seed=words[i];
        // A standalone native '=' can bridge a measured script and an
        // operand which the text recognizer classified as ordinary prose.
        const bool separate=!seed.layoutBlock && seed.text=="=" && !seed.geometryInferred &&
            i>0 && i+1<words.size() &&
            (!words[i-1].inlineScripts().empty() || !words[i+1].inlineScripts().empty());
        const int end = pattern ? inlinePatternEnd(words,i) : -1;
        if (pattern && (end<0 || claimed.intersects(seed.bounds))) continue;
        if ((!pattern && !separate && (!seed.layoutBlock || !seed.text.startsWith("\\(") || !seed.text.endsWith("\\)"))) ||
            seed.reviewed || seed.text!=seed.originalText || !seed.alternative.text.isEmpty() || !seed.latexText.isEmpty() ||
            seed.text.size()>256 || seed.bounds.height()>180 || seed.bounds.isEmpty()) continue;
        const auto math=seedMath(seed);
        if (math.isEmpty()) continue;
        SymbolCrop crop;
        crop.formula=i;
        crop.nativePattern=pattern;
        for (int p=0; p<regions.size(); ++p) {
            const auto &r=regions[p];
            if (r.content=="mixed" && !r.notText && r.bounds.contains(seed.bounds) &&
                (QRegion(seed.bounds)-r.shape()).isEmpty()) {
                crop.parent=p;
                break;
            }
        }
        if (crop.parent<0) continue;
        const auto &parent=regions[crop.parent];
        QRegion allowed=parent.shape();
        for (int p=0; p<regions.size(); ++p) {
            const auto &r=regions[p];
            if (p==crop.parent || !r.bounds.intersects(parent.bounds)) continue;
            if (!pattern && r.autoDetected && core::containsFormula(parent,r) && r.shape().contains(seed.bounds.center())) {
                crop.child=p;
                continue;
            }
            if (r.content!="mixed" || r.notText) allowed-=r.shape();
        }
        if (!allowed.contains(seed.bounds.center())) continue;
        const auto limit=[&](int direction) {
            const bool left=direction<0;
            QString fragment;
            int best=i;
            const bool open=left ? math.startsWith('=') : math.endsWith('=');
            bool equality=open;
            int height=seed.bounds.height();
            for (int j=i+direction; j>=0 && j<words.size() && std::abs(j-i)<=(equality ? 8 : 4); j+=direction) {
                const auto &w=words[j];
                const auto &prev=words[j-direction].bounds;
                const int gap=left ? prev.left()-w.bounds.right()-1 : w.bounds.left()-prev.right()-1;
                const int h=std::max(height,w.bounds.height());
                if (w.block!=seed.block || w.paragraph!=seed.paragraph || w.line!=seed.line ||
                    w.layoutBlock || w.reviewed || w.geometryInferred || w.text!=w.originalText ||
                    !w.alternative.text.isEmpty() || !w.latexText.isEmpty() || w.text.isEmpty() ||
                    w.text.size()>48 || w.bounds.isEmpty() || w.bounds.width()>16*h || w.bounds.height()>180 ||
                    gap>.85*h || std::abs(w.bounds.center().y()-seed.bounds.center().y())>.6*h ||
                    !(QRegion(w.bounds)-allowed).isEmpty() || inkBox(gray,w.bounds).isEmpty()) break;
                // A word box for the first argument can cover the final
                // argument too. Only allow overlap while closing that group.
                if (gap<-.15*h && !(equality && !left && fragment.count('(')>fragment.count(')') &&
                    w.text.contains(')') && w.bounds.left()>prev.left() && w.bounds.right()>=prev.right()-2)) break;
                if (fragment.isEmpty() && !open &&
                    (left ? w.text.endsWith('=') : w.text.startsWith('='))) {
                    if (!left && QStringLiteral(".,;:").contains(math.back())) break;
                    equality=true;
                }
                static const QRegularExpression plain(R"(^\p{L}{2,}[.,:;]?$)");
                if (equality) {
                    height=h;
                    QString token=w.text;
                    if (!open && j==i+direction) token.remove(left ? token.size()-1 : 0,1);
                    if (token.isEmpty()) continue;
                    if (token.contains('=')) break;
                    // Scanning backwards, "+z" can still be the end of "y+z".
                    if (best==j-direction && best!=i && !(left && QStringLiteral("+−-").contains(fragment.front())) &&
                        !QStringLiteral("+-−×·*/").contains(left ? token.back() : token.front())) break;
                    if (left) fragment.prepend(token);
                    else fragment.append(token);
                    if (equationSide(fragment) || continuation("=",fragment,left,!w.inlineScripts().empty()) ||
                        (fragment==token && !w.inlineScripts().empty() && w.inlineScripts().front().start==1 &&
                         token.size()<=4 && token.front().isLetter())) {
                        best=j;
                        if (!left && QStringLiteral(".,;:").contains(token.back())) break;
                    } else if (plain.match(token).hasMatch()) break;
                    continue;
                }
                // In an implicit product there may be no printed operator.
                // Require a measured script and a much tighter gap.
                if (fragment.isEmpty() && !w.inlineScripts().empty() && w.text.size()<=5 &&
                    w.text.front().isLetter() && w.text.back().isLetterOrNumber() &&
                    gap<=.25*std::min(prev.height(),w.bounds.height()) &&
                    (math.contains('_') || math.contains('^')) &&
                    (left || !QStringLiteral(".,;:").contains(math.back()))) {
                    best=j;
                    break;
                }
                if (left) fragment.prepend(w.text);
                else fragment.append(w.text);
                if (continuation(math,fragment,left,!w.inlineScripts().empty())) {
                    best=j;
                    break;
                }
                // Never concatenate prose into the next possible operand.
                if (plain.match(w.text).hasMatch()) break;
            }
            return best;
        };
        int first=i, last=end;
        if (!pattern) {
            // Both sides may be needed to close the same group. Looking at
            // either side alone can stop after just the nearest operand.
            const auto span=surroundingExpression(words,i,math);
            first=span.first;
            last=span.last;
            if (first==last) {
                first=limit(-1);
                last=limit(1);
            }
            if (first==last || ((math=="=" || math=="+") && (first==i || last==i))) continue;
        }
        QRegion ink;
        for (int j=first; j<=last; ++j) {
            crop.words.append(j);
            if ((pattern || j!=i) && (inkBox(gray,words[j].bounds).isEmpty() ||
                words[j].bounds.width()>24*words[j].bounds.height())) { ink={}; break; }
            if (!pattern && j==i && !seed.sourceBoxes.isEmpty()) {
                for (auto part : seed.sourceBoxes) ink |= part & seed.bounds;
            } else ink |= words[j].bounds;
        }
        if (crop.child>=0) ink |= regions[crop.child].shape();
        if (ink.isEmpty() || !(ink-allowed).isEmpty() || claimed.intersects(ink)) continue;
        const int pad=std::clamp(ink.boundingRect().height()/12,1,3);
        for (QRect part : ink) crop.shape |= part.adjusted(-pad,-pad,pad,pad);
        crop.shape &= allowed;
        const auto box=crop.shape.boundingRect();
        for (int j=0; j<words.size(); ++j) {
            const auto &other=words[j];
            if ((j>=first && j<=last) || !box.intersects(other.bounds)) continue;
            // An adjacent formula's white padding can cover the feet of
            // subscripts. Use its actual masked fragments for the exclusion.
            if (other.layoutBlock && !other.sourceBoxes.isEmpty()) {
                for (auto part : other.sourceBoxes) crop.shape-=part;
            } else crop.shape-=other.bounds;
        }
        const auto missing=ink-crop.shape;
        const auto inner=ink.boundingRect().adjusted(0,1,0,-1);
        if (crop.shape.isEmpty() || std::ranges::any_of(missing,[&](QRect piece){
                return !inkBox(gray,piece & inner).isEmpty();
            }) || box==parent.bounds ||
            !gray.rect().contains(box)) continue;
        if ((pattern || last!=i) && QStringLiteral(".,;:").contains(words[last].text.back()))
            crop.symbol.suffix=words[last].text.right(1);
        claimed |= crop.shape;
        result.append(std::move(crop));
    }
    return result;
}

// Verify each side separately. Counting equal signs alone would allow
// a retry to swap the operands, change a reliable index or omit a term.
bool preservesEquation(const QString &native, const QString &after)
{
    const auto expected=native.split('='), actual=after.split('=');
    if (expected.size()!=actual.size()) return false;
    static const QRegularExpression punctuation(R"([.,;:]$)"), formatting(R"([{}_^])");
    static const QRegularExpression simple(R"(^[\p{L}\d]+(?:[+−*/-][\p{L}\d]+)*$)");
    for (int i=0; i<expected.size(); ++i) {
        auto raw=expected[i], read=actual[i];
        raw.remove(punctuation);
        read.remove(punctuation);
        if (read.isEmpty() || read.count("\\{")!=read.count("\\}")) return false;
        if (raw.count('+')>read.count('+')) return false;
        raw.remove(formatting).replace(QChar(0x2212),'-');
        read.remove(formatting).replace(QChar(0x2212),'-');
        if (simple.match(raw).hasMatch() && simple.match(read).hasMatch() && raw!=read) return false;
    }
    return true;
}

bool confirmsPattern(const SymbolCrop &crop, const core::OcrPage &page, QString after)
{
    QString native;
    for (int i : crop.words) native += page.words[i].text;
    if (!crop.symbol.suffix.isEmpty()) native.chop(1);
    if (after.isEmpty()) return false;
    if (QStringLiteral(".,;:").contains(after.back())) {
        if (!after.endsWith(crop.symbol.suffix) || crop.symbol.suffix.isEmpty()) return false;
        after.chop(1);
    }
    if (native.count('(')!=after.count('(') || native.count('=')!=after.count('=') ||
        after.count('{')!=after.count('}') || after.isEmpty()) return false;
    int subs=0, supers=0;
    for (int i : crop.words) for (const auto &glyph : page.words[i].inlineScripts()) {
        if (glyph.position == ScriptPosition::Subscript) ++subs;
        else ++supers;
    }
    if (after.count('_')<subs || after.count('^')<supers) return false;
    // Compare visible characters after removing typesetting differences.
    // Never trade a known operand, operator or index for a different one.
    // Remove script markup for identity comparison, including indices
    // without Unicode equivalents such as a lowered q.
    const auto visible = core::unicodeMath(QString(after).remove('_').remove('^'));
    if (!visible) return false;
    const auto normalize=[](QString s) {
        static const QRegularExpression space(R"(\s+)");
        return s.normalized(QString::NormalizationForm_KC).remove(space).remove('_').remove('^')
            .replace("—","-").replace("−","-").replace("’","′").replace("'","′").replace("⋯","...");
    };
    auto expected = normalize(native);
    auto actual = normalize(*visible);
    // A dotted list can be transcribed as three separate multiplication
    // dots. Keep both delimiters and the variables on either side.
    actual.replace(",···,",",...,");
    expected.replace("-..,",",...,");
    // A triangular capital in an indexed call is ambiguous. Only transfer
    // the base when the same indexed Greek letter occurs in a prior formula.
    static const QRegularExpression delta(R"(^\\Delta_\{[a-zA-Z0-9]\}\()");
    const auto indexed=delta.match(after);
    if (indexed.hasMatch() && expected.startsWith('A') && actual.startsWith(u'Δ') &&
        expected.mid(1)==actual.mid(1) && std::ranges::any_of(page.words,[&](const auto &w) {
            return w.layoutBlock && core::formulaSourceText(w).contains(indexed.captured(0));
        })) return true;
    if (expected==actual) return true;
    // A currency sign surrounded by operands can be a damaged relation.
    // Require the rest of the expression to match on both sides.
    static const QRegularExpression suspect(R"([\p{Sc}©®@])");
    const auto sign=suspect.match(expected);
    if (sign.hasMatch() && sign.capturedStart()>0 && sign.capturedEnd()<expected.size() &&
        expected.size()==actual.size() &&
        QStringLiteral("∈∉⊂⊆∪∩≅≈≡≠≤≥→⊗⊕").contains(actual[sign.capturedStart()])) {
        expected[sign.capturedStart()]=actual[sign.capturedStart()];
        return expected==actual;
    }
    if (expected.endsWith("()") && actual.size()==expected.size()+1 &&
        actual.startsWith(expected.chopped(1)) && actual.endsWith(')') &&
        actual[actual.size()-2].isLetter() && after.contains('\\')) return true;
    if (!after.contains('_')) return false;
    // OCR often turns a lowered character into punctuation. Only allow
    // a single replacement in that slot, not a rewritten expression.
    static const QRegularExpression damaged(R"((\p{L})[,;](?=\())");
    static const QRegularExpression index(R"((\p{L})[0-9ijklmndqr](?=\())");
    if (damaged.match(expected).hasMatch()) {
        expected.replace(damaged,"\\1");
        actual.replace(index,"\\1");
    }
    if (expected.contains("...") && QStringLiteral(",;-").contains(expected.back()) &&
        !actual.isEmpty() && actual.back().isLetterOrNumber()) expected.back()=actual.back();
    if (after.contains("\\gamma") && expected.contains('(') && !subs) {
        static const QRegularExpression gamma(R"((?<=\p{Lu})7(?=[,) ]))");
        expected.replace(gamma,"γ");
    }
    return expected==actual;
}

bool completeReading(const SymbolCrop &crop, const core::OcrPage &page, const QString &text)
{
    const auto &seed=page.words[crop.formula];
    const auto before=seedMath(seed);
    const auto after=compactMath(text);
    if (crop.nativePattern)
        return !text.contains('\n') && !text.contains("\\begin") && !text.contains("\\text") &&
            after.count('(')==after.count(')') && confirmsPattern(crop,page,after);
    if (after.isEmpty() || before==after || after.contains("\\begin") || text.contains('\n') ||
        after.count('(')!=after.count(')')) return false;
    QString native, visible;
    for (int j : crop.words) {
        native+=j==crop.formula ? before : page.words[j].text;
        visible+=j==crop.formula ? inlineMathSurface(before) : page.words[j].text;
    }
    if (!preservesInlineStructure(visible,after)) return false;
    if (native.contains('=')) {
        if (!preservesEquation(native,after)) return false;
        // Don't split a known operator into an operator and a new variable,
        // for example "rank" becoming "\operatorname{ran}k".
        static const QRegularExpression split(R"(\\operatorname\{([a-z]+)\}([a-z]+))");
        auto matches=split.globalMatch(text);
        while (matches.hasNext()) {
            const auto part=matches.next();
            if (native.contains(part.captured(1)+part.captured(2))) return false;
        }
    }
    static const QRegularExpression name(R"((\p{L}{1,12})\()");
    const auto function=name.match(native);
    if (function.hasMatch() && !after.contains(function.captured(1)+'(',Qt::CaseInsensitive)) return false;
    if (after.count('(')!=native.count('(')) return false;
    auto subs=before.count('_'), supers=before.count('^');
    for (int j : crop.words) {
        if (j==crop.formula) continue;
        const auto &w=page.words[j];
        if (w.text.size()==1 && w.text.front().isLetterOrNumber() && !after.contains(w.text)) return false;
        if (!w.inlineScripts().empty()) {
            if (w.inlineScripts().front().position==ScriptPosition::Subscript) ++subs;
            else ++supers;
            if (w.text.front().isLetter() && !after.contains(w.text.front())) return false;
        }
    }
    if (after.count('_')<subs || after.count('^')<supers) return false;
    // An expanded crop must actually account for the additional symbols.
    // Ignore markup when comparing lengths (e.g. \mathrm and spacing).
    static const QRegularExpression command(R"(\\[a-zA-Z]+)"), markup(R"([{}_^])");
    auto content=[](QString s){return s.replace(command,"#").remove(markup);};
    return content(after).size()>content(before).size();
}
}

QVector<SymbolCrop> inlinePatternCrops(const QImage &gray, const core::OcrPage &page, std::stop_token stop)
{
    return contextCrops(gray,page,stop,true);
}

QVector<SymbolCrop> inlineSymbolCrops(const QImage &gray, const core::OcrPage &page, std::stop_token stop)
{
    const auto &words = page.words;
    const auto &regions = page.imageRegions;
    auto crops=contextCrops(gray,page,stop,false);
    QVector<InlineSymbol> symbols(words.size());
    QVector<int> parents(words.size(), -1);
    QRegion forbidden;
    for (const auto &crop : crops) forbidden |= crop.shape;
    // Leave complete native groups for the pattern pass. Replacing just
    // one scripted word here would make the rest look like surrounding text.
    for (const auto [first,last] : inlineExpressions(words))
        if (last>first)
            for (int j=first; j<=last; ++j) forbidden |= words[j].bounds;
    for (const auto &r : regions)
        if (r.content != "mixed") forbidden |= r.shape();
    for (const auto &w : words)
        if (w.reviewed || w.layoutBlock || w.text != w.originalText) forbidden |= w.bounds;
    const auto sameLine = [&](int i, int j) {
        const auto &a = words[i], &b = words[j];
        return a.block == b.block && a.paragraph == b.paragraph && a.line == b.line;
    };
    QVector<int> accented;
    for (int i=0; i<words.size(); ++i) {
        if (stop.stop_requested()) return {};
        const auto &word = words[i];
        if (word.text.isEmpty() || word.text.size() > 8 || forbidden.intersects(word.bounds)) continue;
        for (int p=0; p<regions.size(); ++p) {
            const auto &r = regions[p];
            if (r.notText || r.content != "mixed" || !r.bounds.contains(word.bounds) ||
                !(QRegion(word.bounds)-r.shape()).isEmpty()) continue;
            if (parents[i] < 0 || r.bounds.contains(regions[parents[i]].bounds)) parents[i] = p;
        }
        if (parents[i] < 0) continue;
        symbols[i] = measureLineSymbol(gray,words,i);
        // Keep both script slots in the native reading. A single-run
        // specialist crop would discard the other slot.
        if (!symbols[i].stackedLower.isEmpty()) symbols[i] = {};
        if (!symbols[i].accent.isEmpty()) accented.append(i);
    }

    QRegion claimed;
    for (int i=0; i<words.size(); ++i) {
        if (stop.stop_requested()) return {};
        const auto &s = symbols[i];
        if (s.base.isEmpty()) continue;
        int first=i, last=i;
        SymbolCrop crop;
        // A chain of operands and relation signs can be split into several
        // ordinary tokens. Require two independently measured script anchors.
        if (!s.run.isEmpty()) {
            const auto linked = [&](int j, int k) {
                if (j<0 || k>=words.size() || parents[j]!=parents[i] || parents[k]!=parents[i] ||
                    !sameLine(j,k) || symbols[j].base.isEmpty() || symbols[k].base.isEmpty() ||
                    !symbols[j].suffix.isEmpty() || !symbols[j].accent.isEmpty() || !symbols[k].accent.isEmpty()) return false;
                const int gap = words[k].bounds.left()-words[j].bounds.right()-1;
                return gap>=0 && gap<=.75*s.base.height();
            };
            if (linked(i,i+1) && linked(i+1,i+2) && !symbols[i+2].run.isEmpty() &&
                symbols[i+1].run.isEmpty() && words[i+1].text.front().isUpper()) {
                last = i+2;
                if (linked(i-1,i) && linked(i-2,i-1) && words[i-1].text==words[i+1].text)
                    first = i-2;
            }
        } else if (s.accent.isEmpty()) {
            // A bare digit is only ambiguous when its ink matches the body
            // of an accented symbol in this paragraph.
            if (!words[i].text.front().isDigit() || !std::ranges::any_of(accented,[&](int j) {
                return parents[i]==parents[j] && words[i].text.front()==words[j].text.front() &&
                    sameBody(gray,s.base,symbols[j].base);
            })) continue;
            for (int j=0; j<words.size(); ++j) {
                if (parents[j]!=parents[i] || words[j].text.size()!=1 || !words[j].text.front().isLetter() ||
                    !symbols[j].accent.isEmpty() || !symbols[j].run.isEmpty() ||
                    !sameBody(gray,s.base,symbols[j].base)) continue;
                crop.matchedLetter = words[j].text.front();
                break;
            }
            if (crop.matchedLetter.isNull()) continue;
        }
        crop.parent = parents[i];
        crop.symbol = s;
        crop.symbol.suffix = symbols[last].suffix;
        for (int k=first; k<=last; ++k) {
            crop.words.append(k);
            crop.shape |= footprint(symbols[k]);
            if ((k-first)%2==0)
                crop.scriptMarks.append(symbols[k].run.isEmpty() ? QChar{} :
                    QChar(symbols[k].position==ScriptPosition::Subscript ? '_' : '^'));
        }
        if (first==last && !s.run.isEmpty() && s.accent.isEmpty()) {
            const auto scripts = words[i].inlineScripts();
            if (scripts.size()==1 && scripts.front().start==1 && scripts.front().length==1 &&
                scripts.front().position==s.position && words[i].text.size()==2+s.suffix.size() &&
                (words[i].text[1].isDigit() || (s.dotted==0 && words[i].text[1]=='i')) && s.run.size()==1) continue;
        }
        crop.shape &= regions[crop.parent].shape();
        crop.shape -= forbidden;
        const auto box = crop.shape.boundingRect();
        // Keep punctuation after the variable outside the math reading.
        if (!crop.symbol.suffix.isEmpty()) {
            const auto &tail = symbols[last];
            const int right = (tail.run.isEmpty() ? tail.base : tail.run.last()).right();
            crop.shape -= QRect(right+1,box.top(),box.right()-right,box.height());
        }
        for (int j=0; j<words.size(); ++j)
            if ((j<first || j>last) && box.intersects(words[j].bounds)) crop.shape -= words[j].bounds;
        if (crop.shape.isEmpty() || crop.shape.boundingRect()==regions[crop.parent].bounds ||
            claimed.intersects(crop.shape) ||
            std::ranges::any_of(crop.words,[&](int j) {
                const auto &part = symbols[j];
                return !(QRegion(part.base)-crop.shape).isEmpty() ||
                    !(QRegion(part.accent)-crop.shape).isEmpty() ||
                    std::ranges::any_of(part.run,[&](QRect b){return !(QRegion(b)-crop.shape).isEmpty();});
            })) continue;
        claimed |= crop.shape;
        crops.append(std::move(crop));
        i=last;
    }
    return crops;
}

void acceptInlineReading(core::OcrPage &page, const SymbolCrop &crop, OcrWord reading,
    const QVector<core::ImageRegion> &previous, QSet<int> &removed, bool unicode)
{
    auto &anchor = page.words[crop.words.first()];
    if (crop.child>=0) {
        page.imageRegions[crop.child].setShape(crop.shape);
    } else {
        core::ImageRegion child;
        child.setShape(crop.shape);
        if (crop.parent>=0) {
            auto &parent=page.imageRegions[crop.parent];
            parent.content="mixed";
            child.language=parent.language;
        }
        child.content = "math";
        child.detectedLabel = crop.parent>=0 ? "inline_script" : "inline_formula";
        child.autoDetected = true;
        const auto old = std::ranges::find_if(previous,[&](const auto &r) {
            return r.autoDetected && r.detectedLabel==child.detectedLabel && r.shape()==crop.shape;
        });
        child.id = old==previous.end() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : old->id;
        page.imageRegions.append(child);
    }
    reading.id = anchor.id;
    reading.block = anchor.block;
    reading.line = anchor.line;
    reading.paragraph = anchor.paragraph;
    reading.sourceWordIds.clear();
    for (int j : crop.words) {
        reading.sourceWordIds += page.words[j].sourceWordIds;
        if (j!=crop.words.first()) removed.insert(j);
    }
    reading.sourceBoxes.clear();
    for (auto part : crop.shape) reading.sourceBoxes.append(part);
    if (!crop.symbol.suffix.isEmpty() && reading.text.endsWith(crop.symbol.suffix)) reading.text.chop(1);
    reading.originalText = reading.text = "\\(" + reading.text + "\\)" + crop.symbol.suffix;
    if (unicode) {
        const auto converted=core::unicodeFormulaText(reading.text);
        if (converted.converted) {
            reading.latexText=reading.text;
            reading.text=converted.text;
        }
    }
    anchor = std::move(reading);
}

bool preferSymbolReading(const SymbolCrop &crop, const core::OcrPage &page, const OcrWord &reading)
{
    const auto &native = page.words[crop.words.first()];
    const auto &s = crop.symbol;
    auto text = reading.text.simplified().remove(' ');
    if (crop.formula>=0)
        return text.size()<=384 && (reading.confidence<0 || reading.confidence>=50) &&
            completeReading(crop,page,reading.text);
    if (text.isEmpty() || text.size()>96 || (reading.confidence>=0 && reading.confidence<40)) return false;
    text.remove(QStringLiteral("\\textstyle"));
    static const QRegularExpression fonts(R"(\\(?:mathbf|mathrm|mathit|mathbb|boldsymbol)\{(\p{L})\})");
    text.replace(fonts,"\\1");
    if (crop.words.size()>1) {
        static const QRegularExpression relation(R"(\\(?:subseteq|subset|supseteq|supset|in|leq|geq)|[=<>⊂⊃∈≤≥])");
        const auto operands = text.split(relation);
        if (operands.size()*2-1 != crop.words.size()) return false;
        for (int j=0; j<operands.size(); ++j) {
            const auto &part = operands[j];
            if (!part.startsWith(page.words[crop.words[2*j]].text.front())) return false;
            if (crop.scriptMarks[j] != (part.size()==1 ? QChar{} : part[1])) return false;
            if (part.size()==1) continue;
            static const QRegularExpression power(R"(^\p{L}(?:\^|_)(?:\{[\p{L}\d]+[+-]?\d*\}|[\p{L}\d])$)");
            if (!power.match(part).hasMatch()) return false;
        }
        return true;
    }
    if (!s.accent.isEmpty()) {
        static const QRegularExpression accent(R"(^\\(?:widehat|hat|bar|tilde|dot|vec)(?:\{(\p{L})\}|(\p{L})))");
        const auto match = accent.match(text);
        if (!match.hasMatch()) return false;
        const auto base = match.captured(1)+match.captured(2);
        const QChar body = QString(native.text.front()).normalized(QString::NormalizationForm_D).front();
        if (!body.isDigit() && base!=body) return false;
        if (s.run.isEmpty()) return match.capturedLength()==text.size();
        text.replace(0,match.capturedLength(),QString(native.text.front()));
    }
    if (s.run.isEmpty()) return text==crop.matchedLetter;
    if (!text.startsWith(native.text.front()) || text.size()<3 ||
        text[1]!=(s.position==ScriptPosition::Subscript ? '_' : '^')) return false;
    auto index = text.mid(2);
    if (index.startsWith('{') && index.endsWith('}')) index = index.mid(1,index.size()-2);
    else if (index.size()!=1) return false;
    if (s.position==ScriptPosition::Superscript && s.run.size()==1 && native.text.contains('*'))
        return index=="*" || index=="\\ast" || index=="\\star";
    static const QRegularExpression expression(R"(^[+\-−]?[\p{L}\d]+(?:[+\-−][\p{L}\d]+)*$)");
    if (!expression.match(index).hasMatch() || index.size()<s.run.size() || index.size()>s.run.size()+1 ||
        (s.minus && !index.contains('-') && !index.contains(QChar(0x2212))) ||
        (s.dotted>=0 && !QStringLiteral("ij").contains(index[s.dotted]))) return false;

    // Prefer a complete confident native transcription when the model offers
    // no new structural evidence. Punctuation inside a run signals a broken read.
    const auto existing = native.inlineScripts();
    const auto tail = native.text.mid(1,native.text.size()-1-s.suffix.size());
    const bool complete = existing.size()==1 && existing.front().position==s.position &&
        existing.front().start==1 && existing.front().length==tail.size() &&
        tail.size()>=s.run.size() && expression.match(tail).hasMatch() &&
        (s.dotted<0 || tail.contains('i') || tail.contains('j'));
    // Isolated small capitals and lowercase letters can look identical.
    // Keep the contextual case if that is the only proposed change.
    if (complete && s.accent.isEmpty() && s.position==ScriptPosition::Superscript &&
        tail.compare(index,Qt::CaseInsensitive)==0) return false;
    return !s.accent.isEmpty() || !complete || (tail!=index && (native.confidence<85 || reading.confidence>native.confidence));
}
}
