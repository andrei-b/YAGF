#include "spellingformulas.h"
#include "compactassignment.h"
#include "formulatext.h"
#include "formulagrowth.h"
#include "inlinesymbols.h"
#include "pageformulas.h"
#include "pageformulaink.h"
#include "inlinemathreader.h"
#include "pagesymbols.h"
#include "mathocrengine.h"
#include "tesseractengine.h"
#include "spellchecker.h"
#include "symbolshape.h"
#include "wordspelling.h"

#include <QRegularExpression>
#include <QPainter>
#include <QElapsedTimer>
#include <QMap>
#include <algorithm>

namespace yagf::processing {
namespace {
// Common labels, dimensions, ordinals and units are weak evidence of a
// formula, even when OCR places a digit directly beside a letter.
bool ordinaryNumberedLabel(const QString &text)
{
    static const QRegularExpression label(
        R"(^[(\[]?(?:[A-Z]{2,}\d{3,}|[vV]\d+(?:\.\d+)+|[23][dD]|\d+-?(?:st|nd|rd|th)|)"
        R"(\d+(?:[.,]\d+)?(?:mm|cm|km|mg|kg|ml|ms|Hz|MHz|GHz|[KMGT]B))[)\].,;:]*$)");
    return label.match(text).hasMatch();
}

// Spell checking deliberately skips identifiers. A digit can instead be an
// index, a coefficient or a misread symbol, in either order (H1, 3E, 7(Z)).
bool mixedMathToken(const core::OcrWord &word)
{
    const auto &text=word.text;
    if (text.size()<2 || text.size()>32 ||
        !std::ranges::any_of(text,[](QChar c){return c.isLetter();})) return false;
    static const QRegularExpression prose(
        R"(\s|://|@|\p{L}{4,}|\p{L}\.\p{Nd}|\p{Nd}[-‐‑]\p{L}{2,}|\d{4}\(pp?\.)");
    // A word can already have a script on a different letter, as in H2(Eᵧ).
    for (int i=0;i<text.size();++i) {
        if (!text[i].isDigit()) continue;
        if (std::ranges::any_of(word.inlineScripts(),[&](const auto &glyph) {
            return i>=glyph.start && i<glyph.start+glyph.length;
        })) continue;
        return !ordinaryNumberedLabel(text) && !prose.match(text).hasMatch();
    }
    return false;
}

bool mathematicalReading(const QString &text)
{
    // A model can transcribe prose as \\text{...}; that is not a formula.
    static const QRegularExpression prose(QStringLiteral("\\\\(?:text|textrm|textsf|textbf|textit|mbox)\\s*\\{[^{}]*\\}"));
    static const QRegularExpression structure(QStringLiteral(
        "[=+*/^_<>×÷±∓∑∏∫√≤≥≠≈≅≡∞∂∇²³₀-₉−⊂⊆∈∉∪∩→⇒∀∃]|"
        "\\\\(?:hat|widehat|tilde|bar|vec|dot|overline|subset|subseteq|in|cup|cap|to|rightarrow|"
        "cong|equiv|approx|frac|dfrac|tfrac|sqrt|sum|prod|int|partial|nabla|lim|sin|cos|tan|log|ln|exp|"
        "alpha|beta|gamma|delta|Delta|theta|lambda|mu|nu|pi|rho|sigma|omega)\\b"));
    QString math = text;
    math.remove(prose);
    return math.contains(structure);
}

QString languageAt(const core::OcrPage &page, const core::OcrWord &word, const QString &fallback = {})
{
    for (const auto &region : page.imageRegions)
        if (!region.language.isEmpty() && region.shape().contains(word.bounds.center())) return region.language;
    return page.language.isEmpty() || page.language == "auto" ? fallback : page.language;
}

bool formulaWord(const core::OcrPage &page, const core::OcrWord &word)
{
    if (!word.layoutBlock) return false;
    return word.readingEngine == "rapid-latex-ocr" || page.engineId == "rapid-latex-ocr" ||
        std::ranges::any_of(page.regions, [&](const auto &region) {
            return (region.type == "equation" || region.type == "formula") && region.bounds.contains(word.bounds.center());
        });
}

bool dictionaryText(const core::OcrPage &reading, core::SpellChecker &checker)
{
    // Digits, operators and LaTeX are not evidence for changing math to prose.
    static const QRegularExpression prose(QStringLiteral("^[\\p{L}\\p{M}\\s'’\"“”„«».,;:!?()\\[\\]‐‑–—\u00ad-]+$"));
    const auto spelling = core::wordSpelling(reading);
    bool lexicalWord = false;
    for (int i = 0; i < reading.words.size(); ++i) {
        const auto &word = reading.words[i];
        if (!prose.match(word.text).hasMatch() || word.confidence < 70) return false;
        for (const auto &token : spelling.tokens[i]) {
            if (checker.isMisspelled(token)) return false;
            lexicalWord |= token.size() >= 2;
        }
    }
    return lexicalWord;
}

// Inspect the final line, after the first formula pass and script matching.
// A valid dictionary word or a standalone operator can be part of a damaged
// expression. Never join arbitrary adjacent misspellings to its operands.
int operandEnd(const QVector<core::OcrWord> &words, int first)
{
    const int pattern=inlinePatternEnd(words,first);
    if (pattern>=first) return pattern;
    static const QRegularExpression operand(
        R"(^(?:\p{L}(?:[0-9₀-₉²³]{1,3}|[_^]\{?[\p{L}\d]+\}?)?|[A-Z][ijklnmr]|\d+|)"
        R"((?:Ker|ker|Hom|Im|Link|sin|cos|log|det|dim|\p{L})\(\)|(?:Ker|ker|Im|Hom)[a-z])[.,;:]?$)");
    return operand.match(words[first].text).hasMatch() || mixedMathToken(words[first]) ? first : -1;
}

// A named operator followed by a Greek letter can look like one ordinary
// word. Require the same reading from another, independent crop on the page.
QString operatorReading(const core::OcrWord &reading)
{
    if (reading.text.size()>80 || (reading.confidence>=0 && reading.confidence<65) ||
        reading.text.contains("\\text") || reading.text.contains('\n')) return {};
    static const QRegularExpression op(R"(^(?:Ker|ker|Im|Hom)[γρνπ][.,;:]?$)");
    auto text=core::unicodeMath(reading.text).value_or(QString{}).remove(' ');
    return op.match(text).hasMatch() ? text : QString{};
}

bool matchesOperator(const QString &native, const QString &math)
{
    if (math.isEmpty()) return false;
    auto expected=math;
    expected.replace(u'γ','y').replace(u'ρ','p').replace(u'ν','v').replace(u'π','n');
    return expected==native;
}

QVector<SymbolCrop> remainingExpressions(const core::OcrPage &page, const QImage &gray,
    const QSet<int> &unavailable, const QRegion &protectedWords, std::stop_token stop)
{
    const auto &words=page.words;
    const auto &regions=page.imageRegions;
    static const QRegularExpression relation(R"(^[=≅≈≡≠≤≥∈∉⊂⊆∪∩→↦×±+−<>¥€$£©®@]$)");
    static const QRegularExpression damaged(R"([\p{L}][,;]\(|\(\)|[\p{L}][_^]|\.{2,}|…)");
    static const QRegularExpression operatorName(R"(^(?:Ker|ker|Im|Hom)[a-z][.,;:]?$)");
    QVector<SymbolCrop> result;
    QRegion claimed;
    // Keep an unsuccessful automatic window together even if damage to
    // one operand now prevents the text parser from finding its boundary.
    QHash<int,int> previousEnds;
    for (const auto &region : regions) {
        if (stop.stop_requested()) return {};
        if (!isScannedFormula(region)) continue;
        const auto shape=region.shape();
        int first=-1,last=-1;
        for (int i=0;i<words.size();++i) {
            if (!shape.contains(words[i].bounds.center())) continue;
            if (words[i].layoutBlock) { first=-1; break; }
            if (first<0) first=i;
            last=i;
        }
        if (first>=0 && last>first && last-first<24) previousEnds.insert(first,last);
    }
    for (int first=0; first<words.size(); ++first) {
        if (stop.stop_requested()) return {};
        const auto &seed=words[first];
        if (unavailable.contains(first) || seed.layoutBlock || seed.reviewed || seed.text.size()>80 ||
            seed.text.isEmpty() || seed.text!=seed.originalText) continue;
        const bool previous=previousEnds.contains(first);
        int last=previous ? previousEnds.value(first) : operandEnd(words,first);
        if (last<first) continue;
        const bool special=seed.text.contains("()") || operatorName.match(seed.text).hasMatch();
        const auto sameLine=[&](const auto &w) {
            return w.block==seed.block && w.paragraph==seed.paragraph && w.line==seed.line;
        };
        bool joined=previous || last>first;
        if (!previous && last+2<words.size() && sameLine(words[last+1]) && sameLine(words[last+2]) &&
            relation.match(words[last+1].text).hasMatch() &&
            !words[last].text.endsWith('.') && !words[last].text.endsWith(',')) {
            const int end=operandEnd(words,last+2);
            if (end>=0) { last=end; joined=true; }
        }
        QString native;
        SymbolCrop crop;
        QRect bounds;
        bool suspect=false;
        for (int j=first;j<=last;++j) {
            const auto &w=words[j];
            if (unavailable.contains(j) || w.reviewed || w.layoutBlock || w.geometryInferred || w.text.size()>80 ||
                w.text.isEmpty() || w.text!=w.originalText || !w.alternative.text.isEmpty() ||
                !w.latexText.isEmpty() || !sameLine(w) || w.bounds.isEmpty() || !gray.rect().contains(w.bounds) ||
                w.bounds.height()>180 || w.bounds.width()>7200 ||
                !core::mathTextSpans(w.text).isEmpty() || inkBox(gray,w.bounds).isEmpty()) break;
            if (j>first) {
                const auto &prev=words[j-1].bounds;
                const int gap=w.bounds.left()-prev.right()-1;
                const int h=std::max(seed.bounds.height(),w.bounds.height());
                if (gap<-.2*h || gap>h || std::abs(w.bounds.center().y()-seed.bounds.center().y())>.65*h) break;
            }
            suspect |= (w.confidence>=0 && w.confidence<65) ||
                mixedMathToken(w) || (w.inlineScripts().empty() && damaged.match(w.text).hasMatch());
            native+=w.text;
            bounds |= w.bounds;
            crop.words.append(j);
        }
        if (crop.words.size()!=last-first+1 || native.size()>96 || bounds.height()>180 ||
            bounds.width()>40*bounds.height() || protectedWords.intersects(bounds) ||
            !std::ranges::any_of(native,[](QChar c){return c.isLetter();})) continue;
        if (!joined && !special && !compactAssignment(native) &&
            !(suspect && (native.contains('(') || native.contains("...") || mathematicalReading(native)))) {
            // Without displaced ink, a standalone identifier can still be
            // retried for review, but cannot be replaced automatically.
            if (first!=last || !suspect || !seed.inlineScripts().empty()) continue;
            crop.symbol=measureLineSymbol(gray,words,first);
            if (crop.symbol.run.isEmpty() || !crop.symbol.stackedLower.isEmpty()) continue;
        } else {
            crop.nativePattern=true;
            crop.formula=first;
        }
        if (QStringLiteral(".,;:").contains(native.back())) crop.symbol.suffix=native.right(1);
        const int pad=std::clamp(bounds.height()/6,2,5);
        crop.shape=bounds.adjusted(-pad,-pad,pad,pad) & gray.rect();
        bool blocked=false;
        for (int r=0;r<regions.size();++r) {
            const auto &region=regions[r];
            if (!region.bounds.intersects(crop.shape.boundingRect())) continue;
            const auto shape=region.shape();
            if (!shape.intersects(bounds)) { crop.shape-=shape; continue; }
            // If a speculative crop failed earlier, retry its text using a
            // tighter outline. Never replace a manual or accepted formula.
            if (isScannedFormula(region) && crop.child<0 && (QRegion(bounds)-shape).isEmpty()) {
                crop.child=r;
                crop.shape &= shape;
                continue;
            }
            if (region.notText || crop.parent>=0 || !(QRegion(bounds)-shape).isEmpty() ||
                !(region.content=="mixed" || (region.autoDetected && region.content=="text" &&
                  region.layoutRole().isEmpty()))) { blocked=true; break; }
            crop.parent=r;
            crop.shape &= shape;
        }
        if (blocked || crop.shape.isEmpty()) continue;
        if (crop.child>=0) crop.shape &= bounds;
        for (int i=0;i<words.size();++i) {
            if (i>=first && i<=last) continue;
            if (crop.child>=0 && regions[crop.child].bounds.contains(words[i].bounds.center()) &&
                regions[crop.child].shape().contains(words[i].bounds.center())) { blocked=true; break; }
            if (crop.shape.intersects(words[i].bounds)) crop.shape-=words[i].bounds;
        }
        const auto box=crop.shape.boundingRect();
        if (blocked || box.isEmpty() || claimed.intersects(box) || !(QRegion(bounds)-crop.shape).isEmpty() ||
            (crop.parent>=0 && box==regions[crop.parent].bounds) ||
            (crop.child>=0 && box==regions[crop.child].bounds)) continue;
        claimed |= box;
        result.append(std::move(crop));
        first=last;
    }
    return result;
}

struct Candidate {
    QVector<int> indices;
    QRect bounds;
    QString language;
    bool hasMathEvidence;
    int expression=-1;
    bool symbol=false;
};

// Share the standard reader's grouping and masks. A long equation never
// becomes a set of independently replaceable neural fragments.
// A sign can be a valid index. Only request a second reading when the
// ink is narrower than a sign and two brackets isolate the leading pair.
QRect leadingBracketPair(const QImage &gray, QRect box)
{
    const int h=box.height();
    box.setWidth(std::min(box.width(),3*h));
    // Use the darker cores to separate italic tails touching a bracket.
    // Retain every original pixel inside the resulting pair for inference.
    auto parts=inkComponents(gray,box,115);
    std::ranges::sort(parts,{},&QRect::left);
    auto bracket=[h](QRect r){return r.height()>=.8*h && r.width()<=.35*h;};
    if (parts.size()<4 || !bracket(parts.front()) || parts.front().left()>box.left()+.2*h) return {};
    QRect pair;
    for (int j=1; j<parts.size() && j<=5; ++j) {
        const auto part=parts[j];
        if (bracket(part)) {
            const auto mark=parts[j-1];
            if (j<3 || pair.height()<.55*h || pair.width()>1.8*h ||
                mark.height()<.2*h || mark.height()>.55*h || mark.width()>.85*mark.height() ||
                mark.top()<box.top()+.35*h || mark.bottom()<box.top()+.74*h ||
                pair.left()<=parts.front().right() || pair.right()>=part.left()) return {};
            return {pair.left(),box.top(),pair.width(),h};
        }
        pair |= part;
    }
    return {};
}

QVector<InlineMathCrop> neuralCrops(const core::OcrPage &page, const QImage &image, QImage gray,
    bool mathPage, const QRegion &protectedWords, QSet<int> covered,
    const QVector<Candidate> &candidates, const QVector<SymbolCrop> &expressions, std::stop_token stop)
{
    QRegion excluded=protectedWords;
    QVector<const core::ImageRegion *> windows;
    for (const auto &block : page.imageRegions) {
        if (block.notText || block.content=="picture" || (!block.autoDetected && block.content=="text"))
            excluded |= block.shape();
        else if (block.content=="math") {
            if (block.autoDetected && (isScannedFormula(block) || block.detectedLabel=="inline_formula" ||
                block.detectedLabel=="inline_formula_geometry" || block.detectedLabel=="inline_script" ||
                block.detectedLabel=="embedding")) windows.append(&block);
            else excluded |= block.shape();
        }
    }
    for (const auto &r : page.regions)
        if (r.type=="table" || r.type=="equation" || r.type=="formula" || r.isFigure()) excluded |= r.bounds;

    QHash<int,int> groups;
    for (int j=0; j<candidates.size(); ++j) {
        if (!candidates[j].symbol) groups.insert(candidates[j].indices.first(),j);
        for (int i : candidates[j].indices) covered.insert(i);
    }
    static const QRegularExpression compact(R"(^(?:[A-Z][a-z]|[a-z][ijk])[.,;:]?$)");
    static const QRegularExpression singlePair(
        R"(^\\\((?:\\[a-zA-Z]+|\p{L})\s*[_^]\{(?:\\[a-zA-Z]+|[\p{L}\d])\}\\\)[.,]?$)");
    static const QRegularExpression longWord(R"(\p{L}{5,})");
    static const QRegularExpression letters(R"(^\p{L}{2,8}[)!.,]?$)");
    static const QRegularExpression bracketed(R"(^\(\p{L}{2,4}\)[.,\p{L}]?$)");
    static const QRegularExpression digit(R"((?<![a-zA-Z\\])[A-Z]_\{(1)\})");
    static const QRegularExpression sign(R"(^\\\(\([a-zA-Z]_\{([+-])\}\))");
    // Count TeX control words as one glyph. Keep display structures,
    // fractions and nested groups with the regular formula provider.
    static const QRegularExpression shortFormula(
        R"(^\\\((?:(?:\\[a-zA-Z]+|[\p{L}\d()+.,=/\[\]-]|[_^]\{(?:\\[a-zA-Z]+|[\p{L}\d])\})\s*){1,8}\\\)[.,]?$)");
    QVector<InlineMathCrop> crops;
    for (int i=0; i<page.words.size() && crops.size()<128; ++i) {
        if (stop.stop_requested()) return {};
        const int group=groups.value(i,-1);
        if (group<0 && covered.contains(i)) continue;
        const auto &word=page.words[i];
        const auto digitMatch=word.layoutBlock && word.text.startsWith("\\(") && word.text.endsWith("\\)") &&
            word.text.size()<=100 && word.text.count('_')==1 && !word.text.contains('^') &&
            !word.text.contains("\\frac") && !word.text.contains("\\begin") ?
            digit.match(word.text) : QRegularExpressionMatch{};
        const auto signMatch=word.layoutBlock && group<0 && word.text.size()<=160 && word.text.endsWith("\\)") ?
            sign.match(word.text) : QRegularExpressionMatch{};
        const bool formula=word.layoutBlock && (shortFormula.match(word.text).hasMatch() ||
            digitMatch.hasMatch() || signMatch.hasMatch());
        auto indices=group<0 ? QVector<int>{i} : candidates[group].indices;
        if (indices.size()==1 && !word.inlineScripts().empty() && !mixedMathToken(word)) continue;
        if (std::ranges::any_of(indices,[&](int j) {
            const auto &w=page.words[j];
            return w.reviewed || (w.geometryInferred && !formula) || w.text!=w.originalText || w.text.isEmpty() ||
                !w.alternative.text.isEmpty() || !w.latexText.isEmpty() ||
                (!formula && (w.layoutBlock || w.readingEngine=="rapid-latex-ocr" || !core::mathTextSpans(w.text).isEmpty()));
        })) continue;

        QRect box=group<0 ? word.bounds : candidates[group].bounds;
        if (box.isEmpty() || box.height()>180 || (!signMatch.hasMatch() &&
            box.width()>(digitMatch.hasMatch() ? 10 : 4)*box.height()) ||
            !image.rect().contains(box)) continue;
        QRegion mask;
        if (group>=0 && candidates[group].expression>=0)
            mask=expressions[candidates[group].expression].shape;
        bool blocked=false;
        for (const auto *window : windows) {
            if (!window->bounds.intersects(box) || !window->shape().intersects(box)) continue;
            if (std::ranges::any_of(indices,[&](int j) {
                return !window->shape().contains(page.words[j].bounds.center());
            })) { blocked=true; break; }
            mask=(mask.isEmpty() ? QRegion(box) : mask) & window->shape();
        }
        if (blocked || (mask.isEmpty() ? excluded.intersects(box) : excluded.intersects(mask))) continue;
        if (formula && word.geometryInferred && mask.isEmpty()) continue;
        if (signMatch.hasMatch()) {
            if (mask.isEmpty()) continue;
            if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
            const auto pair=leadingBracketPair(gray,box);
            if (!pair.isEmpty() && (QRegion(pair)-mask).isEmpty())
                crops.append({indices,pair,{},{},int(signMatch.capturedStart(1))});
            continue;
        }
        if (digitMatch.hasMatch()) {
            if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
            const auto pair=shortDigitPair(gray,box);
            if (!pair.isEmpty() && (mask.isEmpty() || (QRegion(pair)-mask).isEmpty())) {
                crops.append({indices,pair,{},{},int(digitMatch.capturedStart(1))});
                continue;
            }
            if (!shortFormula.match(word.text).hasMatch() || box.width()>4*box.height()) continue;
        }
        const bool detected=!mask.isEmpty() || formula;
        const bool requireRun=!formula && (longWord.match(word.text).hasMatch() ||
            (!detected && group<0 && !mixedMathToken(word) &&
             !(mathPage && word.inlineScripts().empty() && (compact.match(word.text).hasMatch() ||
                (word.confidence>=0 && word.confidence<65 && bracketed.match(word.text).hasMatch())))));
        InlineSymbol measured;
        if (requireRun) {
            // A word that passed spelling needs a separate raised or lowered run.
            if (!mathPage || indices.size()!=1 || !word.inlineScripts().empty() ||
                !letters.match(word.text).hasMatch()) continue;
            if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
            measured=measureLineSymbol(gray,page.words,i,true);
            if (!measured.stackedLower.isEmpty() || measured.run.isEmpty() ||
                measured.run.size()!=word.text.size()-1-measured.suffix.size()) continue;
            if (!measured.suffix.isEmpty()) {
                box.setRight(measured.run.last().right());
                mask &= box;
            }
        }
        const bool single=detected && !formula && word.text.size()==1 && word.text[0].isLetter();
        const bool pair=indices.size()==1 && (formula ? singlePair.match(word.text).hasMatch() :
            single || (word.text.size()==2 && word.text[0].isLetter() && word.text[1].isLetterOrNumber()));
        QRect original;
        if ((mask.isEmpty() && !formula) || (pair && (mask.isEmpty() || mask==QRegion(box)))) {
            if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
            const bool expectScript=pair && (detected || !measured.run.isEmpty() ||
                (mathPage && (word.text[0].isUpper() || word.text[1].isDigit())));
            mask=completeInlineStrokes(gray,box,expectScript);
            const auto extra=mask-box;
            if (!extra.isEmpty()) {
                // Expanded strokes must not borrow a neighbor's or a protected block's ink.
                if (excluded.intersects(extra) || std::ranges::any_of(windows,[&](const auto *r){
                    return !r->shape().contains(box.center()) && r->shape().intersects(extra);
                })) mask=box;
                for (int j=0; j<page.words.size(); ++j)
                    if (!indices.contains(j) && extra.intersects(page.words[j].bounds)) { mask=box; break; }
            }
            if (mask.boundingRect()!=box) original=box;
        }
        if (mask.isEmpty()) mask=box;
        crops.append({indices,mask,original,measured});
    }
    return crops;
}

}

QVector<SpellingCandidate> spellingCandidates(const core::OcrPage &page, const QImage &image,
    const QString &fallbackLanguage, std::stop_token stop, bool checkSymbols)
{
    core::SpellChecker checker;
    // Some engines return a whole line as one plain-text layout item.
    // Tokenize those items without changing the saved layout.
    auto plain = page;
    QSet<QString> excluded;
    for (const auto &region : page.regions) {
        if (region.type!="formula" && region.type!="equation" && region.type!="table") continue;
        for (const auto &paragraph : region.paragraphs)
            for (const auto &line : paragraph.lines)
                for (const auto &id : line.wordIds) excluded.insert(id);
    }
    for (auto &word : plain.words) {
        word.layoutBlock = excluded.contains(word.id) || !word.latexText.isEmpty() ||
            word.readingEngine=="rapid-latex-ocr" || !core::mathTextSpans(word.text).isEmpty() ||
            (!word.inlineScripts().empty() && !mixedMathToken(word) &&
             !(checkSymbols && pageink::possiblePrimedSymbol(word)));
    }
    const auto spelling = core::wordSpelling(plain);
    const auto assignments = compactAssignmentWords(page.words);
    QVector<SpellingCandidate> result;
    QImage gray;
    for (int i=0; i<page.words.size(); ++i) {
        if (stop.stop_requested()) return {};
        const auto &word = page.words[i];
        if (plain.words[i].layoutBlock) continue;
        const bool mixed=mixedMathToken(word);
        if (std::ranges::any_of(page.imageRegions, [&](const auto &r) {
                // Failed display OCR may leave individual text words in an
                // automatic math box. Offer readings without adding blocks.
                const bool fallback=mixed && !word.layoutBlock && r.autoDetected &&
                    (r.detectedLabel=="display_formula" || r.detectedLabel=="isolated");
                return (r.notText || r.content=="picture" || (r.content=="math" && !fallback)) &&
                    r.shape().contains(word.bounds.center());
            })) continue;
        const QString language = languageAt(page,word,fallbackLanguage);
        bool miss = false;
        if (!language.isEmpty() && language!="auto") {
            checker.setLanguages({language});
            for (const auto &token : spelling.tokens[i]) miss |= checker.isMisspelled(token);
        }
        const bool suspect = suspiciousRelation(page,i) || mixed;
        if (checkSymbols && pageink::possibleMathSymbol(page.words,i,true)) {
            if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
            const bool factor=word.text!="@" && pageink::possibleSigmaFactor(page.words,i);
            const auto part=pageink::suspectGlyph(gray,word,factor);
            if (!part.isEmpty()) {
                result.append({i,language,miss,false,true,{},part});
                continue;
            }
        }
        if (!miss && !assignments.contains(i) && !suspect) continue;
        if (gray.isNull()) gray = image.convertToFormat(QImage::Format_Grayscale8);
        const auto symbol = measureLineSymbol(gray,page.words,i);
        QRect ink = symbol.accent;
        ink |= symbol.stackedLower;
        for (QRect part : symbol.run) ink |= part;
        if (!ink.isEmpty()) ink |= symbol.base;
        result.append({i,language,miss,assignments.contains(i),suspect || mathematicalReading(word.text),ink,{}});
    }
    return result;
}

std::expected<QStringList, OcrError> collectSpellingFormulaReadings(
    core::OcrPage &page, const QImage &image, std::stop_token stop, OcrProgress progress,
    IOcrEngine *formulaProvider, const OcrOptions &context, const BookSubscripts *dictionary,
    const QRegion &protectedWords, QVector<PendingInlinePair> *pending, bool useBundledReader)
{
    if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
    if (progress) progress(QStringLiteral("Checking spelling and special symbols"),0,page.words.size());
    auto *local=dynamic_cast<MathOcrEngine *>(formulaProvider);
    const auto checked = spellingCandidates(page,image,context.language,stop,
        context.refineInlineScripts && local && local->supportsSymbolCheck());
    if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    const bool haveFormulaReader=formulaProvider || !MathOcrEngine::pythonPath().isEmpty();
    const QString model=useBundledReader && context.refineInlineScripts ? inlineMathModelPath() : QString{};
    if (!haveFormulaReader && model.isEmpty()) return QStringList{};
    QSet<int> existingReadings;
    for (int i = 0; i < page.words.size(); ++i)
        for (int covered : page.specialistSpan(i)) existingReadings.insert(covered);
    QVector<Candidate> candidates;
    QVector<SymbolCrop> expressions;
    QImage gray;
    const bool mathPage=std::ranges::any_of(page.imageRegions,[](const auto &r) {
        return !r.notText && (r.content=="math" || r.content=="mixed");
    }) || std::ranges::any_of(page.words,[](const auto &w) {
        return w.layoutBlock && (!w.latexText.isEmpty() || w.text.startsWith("\\("));
    });
    if (context.refineInlineScripts && (dictionary || mathPage)) {
        auto unavailable=existingReadings;
        for (const auto &r : page.regions) {
            if (r.type!="table" && r.type!="equation" && r.type!="formula" && !r.isFigure()) continue;
            for (int i=0;i<page.words.size();++i)
                if (r.bounds.contains(page.words[i].bounds.center())) unavailable.insert(i);
        }
        gray=image.convertToFormat(QImage::Format_Grayscale8);
        expressions=remainingExpressions(page,gray,unavailable,protectedWords,stop);
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        for (int i=0;i<expressions.size();++i) {
            const auto &crop=expressions[i];
            candidates.append({crop.words,crop.shape.boundingRect(),{},true,i});
            for (int j : crop.words) existingReadings.insert(j);
        }
    }
    for (const auto &check : checked) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
        const int i = check.index;
        const auto &word = page.words[i];
        if (word.reviewed || word.text!=word.originalText || word.text.size()>1024 ||
            existingReadings.contains(i) || protectedWords.intersects(word.bounds) ||
            !word.alternative.text.isEmpty() || word.bounds.isEmpty() || !image.rect().contains(word.bounds) ||
            (word.layoutBlock && (word.geometryInferred || word.text.contains(' ')))) continue;
        const auto &language = check.language;
        const auto bounds = word.bounds | check.ink;
        const bool evidence = check.assignment || check.mathNotation || !check.ink.isEmpty();
        if (!check.symbol.isEmpty()) {
            if (!protectedWords.intersects(check.symbol))
                candidates.append({{i}, check.symbol, language, true, -1, true});
            continue;
        }
        if (!candidates.isEmpty() && candidates.last().expression<0 && !candidates.last().symbol) {
            auto &last = candidates.last();
            const auto &previous = page.words[last.indices.last()];
            // Keep individual identifiers separate from adjacent misspellings.
            // Complete expressions have already been grouped above.
            if ((check.assignment || (!mixedMathToken(word) && !mixedMathToken(previous))) &&
                last.indices.size() < 64 && last.indices.last() == i-1 && last.language == language && previous.block == word.block &&
                previous.paragraph == word.paragraph && previous.line == word.line &&
                word.bounds.left() >= previous.bounds.left() &&
                word.bounds.left()-previous.bounds.right() <= 2*std::max(word.bounds.height(), previous.bounds.height())) {
                last.indices.append(i);
                last.bounds |= bounds;
                last.hasMathEvidence |= evidence;
                continue;
            }
        }
        candidates.append({{i}, bounds, language, evidence});
    }
    if (candidates.isEmpty() && model.isEmpty()) return QStringList{};
    // When the model has a time limit, check the strongest visual and
    // mathematical evidence first. Keep source order within each group.
    std::stable_partition(candidates.begin(),candidates.end(),[](const auto &c){return c.hasMathEvidence;});
    // Bound a single request without dropping the end of a noisy page.
    constexpr int batchSize = 128;
    QStringList warnings;
    QVector<QPair<int,core::OcrWord>> accepted;
    QMap<int,core::OcrWord> symbols;
    QMap<int,core::SpecialistReading> alternatives;
    auto settings = context;
    settings.language = "auto";
    settings.pageNumber = page.number;
    settings.historyRole = "spelling-formula";
    for (int first=0; haveFormulaReader && first<candidates.size(); first+=batchSize) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        QList<QRect> boxes;
        QSet<int> symbolCrops;
        QRegion excluded, spellingBoxes;
        for (int i=first; i<std::min(first+batchSize,int(candidates.size())); ++i) {
            const auto &c=candidates[i];
            if (c.expression<0) {
                if (c.symbol) symbolCrops.insert(i-first);
                boxes.append(c.symbol ? c.bounds : c.bounds.adjusted(-2,-2,2,2).intersected(image.rect()));
                spellingBoxes |= c.bounds;
            }
            else {
                boxes.append(c.bounds);
                excluded |= QRegion(c.bounds)-expressions[c.expression].shape;
            }
        }
        // A mask in the padding of an expression must not erase the next
        // word when both crops share one input image.
        excluded-=spellingBoxes;
        auto input=image;
        if (!excluded.isEmpty()) {
            input=image.convertToFormat(QImage::Format_RGB32);
            QPainter painter(&input);
            for (QRect part : excluded) painter.fillRect(part,Qt::white);
        }
        if (progress) progress(QStringLiteral("Checking suspicious text for formulas"),first,candidates.size());
        auto result = local && !symbolCrops.isEmpty()
            ? local->recognizeBoxes(input,settings,stop,boxes,&warnings,30000,{},MathOcrEngine::Pass::Full,symbolCrops)
            : recognizeFormulaBoxes(formulaProvider,input,settings,stop,boxes,&warnings,30000);
        if (!result) {
            if (result.error().cancelled || stop.stop_requested()) return std::unexpected(result.error());
            warnings.append(result.error().message + QStringLiteral(" Kept native OCR for suspicious words."));
            break;
        }
        appendRecognitionEvidence(page, *result);
        QHash<QString,int> repetitions;
        if (mathPage) for (const auto &reading : result->words) {
            const int i=boxes.indexOf(reading.bounds);
            if (i<0 || candidates[first+i].expression<0) continue;
            const auto &indices=candidates[first+i].indices;
            const auto math=operatorReading(reading);
            if (indices.size()==1 && matchesOperator(page.words[indices.first()].text,math))
                ++repetitions[math];
        }
        for (auto reading : result->words) {
            const int index = boxes.indexOf(reading.bounds);
            if (index < 0) continue;
            const auto &candidate = candidates[first+index];
            if (candidate.symbol) {
                if (reading.readingEngine=="fastimr-symbol" && reading.confidence>=97)
                    symbols.insert(candidate.indices.first(),std::move(reading));
                continue;
            }
            if (!mathematicalReading(reading.text)) continue;
            QStringList tokens, ids;
            for (int i : candidate.indices) tokens.append(page.words[i].text);
            if (candidate.expression>=0) {
                const auto &crop=expressions[candidate.expression];
                const auto op=operatorReading(reading);
                const bool repeated=tokens.size()==1 && matchesOperator(tokens.first(),op) && repetitions.value(op)>1;
                if (repeated) {
                    // Normalize equivalent styles such as "K e r" and
                    // "\mathrm{Ker}" to the same named operator.
                    const int pos=op.size()-crop.symbol.suffix.size()-1;
                    reading.text="\\operatorname{"+op.left(pos)+"}"+core::latexForUnicode(op[pos].unicode()).trimmed();
                }
                if ((repeated || preferSymbolReading(crop,page,reading)) &&
                    (!dictionary || formulaIndexSupport(reading,gray,*dictionary)>=0) &&
                    page.imageRegions.size()+accepted.size()<1000) {
                    accepted.append({candidate.expression,std::move(reading)});
                    continue;
                }
            }
            if (reading.text.simplified() == tokens.join(' ').simplified()) continue;
            for (const auto &run : result->recognitionHistory.runs) ids.append(run.id);
            // Defer this pass's suggestions so both readers see the same
            // untouched words. Pre-existing alternatives remain protected.
            alternatives.insert(candidate.indices.first(),{reading.readingEngine,reading.text,tokens,true,ids});
        }
    }
    if (!model.isEmpty()) {
        auto crops=neuralCrops(page,image,gray,mathPage,protectedWords,existingReadings,
                                     candidates,expressions,stop);
        for (auto &crop : crops) {
            if (crop.words.size()==1)
                crop.standardReading=alternatives.value(crop.words.first());
        }
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        if (!crops.isEmpty()) {
            if (progress) progress(QStringLiteral("Checking short inline formulas"),0,crops.size());
            const auto result=suggestInlineMath(model,page,image,crops,dictionary,stop,pending);
            if (!result) {
                if (result.error().cancelled) return std::unexpected(result.error());
                warnings.append(result.error().message);
            }
        }
    }
    if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    for (const auto &[index,reading] : symbols.asKeyValueRange()) {
        if (!pageink::possibleMathSymbol(page.words,index,true)) continue;
        auto &word=page.words[index];
        const auto value=core::unicodeMath(reading.text);
        if (!value || value->toUcs4().size()!=1) continue;
        // An open epsilon and a membership sign can share the same
        // three strokes. Do not turn an isolated variable into a relation.
        if ((*value=="∈" || *value=="∉") && !membershipContext(page,index)) continue;
        static const QRegularExpression math(R"(^[\p{Greek}\p{Sm}A-Za-z\x{1D400}-\x{1D7FF}ℰℒℳℛ]$)");
        if (!math.match(*value).hasMatch()) continue;
        static const QRegularExpression sign(R"([§@€£$])");
        const bool factor=word.text!="@" && pageink::possibleSigmaFactor(page.words,index);
        if (factor) {
            if (*value!="σ" || reading.confidence<99) continue;
            word.text[0]=u'σ';
        } else if (word.text.contains(sign)) {
            if (pageink::possiblePrimedSymbol(word)) {
                if (!value->front().isLetter() || reading.confidence<99) continue;
                word.text[1]=u'′';
                word.scripts.clear(); // The Unicode prime is already raised.
            }
            word.text.replace(sign,*value);
        } else {
            if (*value!="θ" || reading.confidence<99) continue;
            word.text=*value;
        }
        // A partial native box may cover only one stroke. Keep the
        // original source box, but select the entire confirmed mark.
        if (word.originalText.size()==1 && !word.bounds.contains(reading.bounds)) {
            word.bounds|=reading.bounds;
            word.symbolShape=symbolShape(image,word.bounds);
        }
        // The classifier saw only one character of a joined product.
        if (!factor || word.originalText.size()==1) word.confidence=reading.confidence;
        word.originalText=word.text;
        word.readingEngine=reading.readingEngine;
    }
    for (auto [index,alternative] : alternatives.asKeyValueRange()) {
        auto &anchor=page.words[index];
        if (anchor.readingEngine!=inlineMathEngine) anchor.alternative=std::move(alternative);
    }
    if (!accepted.isEmpty()) {
        QSet<int> removed;
        for (auto &[index,reading] : accepted) {
            const auto &crop=expressions[index];
            if (crop.words.size()==1 && page.words[crop.words.first()].readingEngine==inlineMathEngine) continue;
            acceptInlineReading(page,crop,std::move(reading),{},removed);
        }
        for (int i=page.words.size()-1;i>=0;--i)
            if (removed.contains(i)) page.words.removeAt(i);
        page.rebuildHierarchy();
    }
    return warnings;
}

std::expected<QStringList, OcrError> collectFormulaTextReadings(
    core::OcrPage &page, const QImage &image, const QString &language, std::stop_token stop, OcrProgress progress, const OcrOptions &context)
{
    if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
    core::SpellChecker checker;
    TesseractEngine text;
    QStringList warnings;
    QSet<QString> failedLanguages;
    int attempts = 0;
    QElapsedTimer budget; budget.start();
    for (auto &word : page.words) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
        if (!formulaWord(page, word) || word.reviewed || !word.alternative.text.isEmpty() ||
            word.bounds.isEmpty() || !image.rect().contains(word.bounds)) continue;
        if (std::ranges::any_of(page.imageRegions, [&](const auto &region) {
            return (region.notText || (!region.autoDetected && region.content == "math")) &&
                region.bounds.contains(word.bounds.center());
        })) continue;
        const QString selected = languageAt(page, word, language);
        if (selected.isEmpty() || selected == "auto" || failedLanguages.contains(selected)) continue;
        checker.setLanguages({selected});
        if (checker.activeDictionaries().isEmpty()) continue;
        if (budget.elapsed()>30000) {warnings.append(QStringLiteral("Kept remaining formulas after the text-retry time budget was reached. Select a smaller block to retry.")); break;}
        if (++attempts > 128) {
            warnings.append(QStringLiteral("Text retries were limited to 128 formula crops; remaining formulas are available in the verification queue."));
            break;
        }
        if (progress) progress(QStringLiteral("Checking formulas as text"),attempts,std::min(128,int(page.words.size())));
        // White margins help Tesseract recognize a short isolated word.
        const QRect bounds = word.bounds.adjusted(-2, -2, 2, 2).intersected(image.rect());
        QImage crop(bounds.size()+QSize(16, 16), QImage::Format_RGB32);
        crop.fill(Qt::white);
        { QPainter painter(&crop); painter.drawImage(QPoint(8, 8), image, bounds); }
        auto settings=croppedOcrOptions(context,bounds,8); settings.language=selected; settings.pageNumber=page.number; settings.singleTextLine=true; settings.historyRole="formula-text";
        auto reading = text.recognize(crop,settings,stop);
        if (!reading) {
            if (reading.error().cancelled || stop.stop_requested()) return std::unexpected(reading.error());
            warnings.append(reading.error().message + QStringLiteral(" Kept the formula reading."));
            // A missing model or failed executable affects every crop in this language.
            failedLanguages.insert(selected);
            continue;
        }
        appendRecognitionEvidence(page, *reading, bounds.topLeft()-QPoint(8, 8));
        if (!dictionaryText(*reading, checker)) continue;
        QStringList historyIds;for(const auto &run:reading->recognitionHistory.runs)historyIds.append(run.id);
        core::OcrDocument excerpt;
        excerpt.pages.append(std::move(*reading));
        const QString alternative = excerpt.plainText().trimmed();
        if (alternative.isEmpty() || alternative.size() > 16384 || alternative == word.text) continue;
        word.alternative = {text.id(), alternative, {word.text}, false,historyIds};
    }
    return warnings;
}
}
