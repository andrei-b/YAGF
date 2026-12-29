#include "spellingformulas.h"
#include "compactassignment.h"
#include "formulatext.h"
#include "formulagrowth.h"
#include "inlinesymbols.h"
#include "pageformulas.h"
#include "pagesymbols.h"
#include "mathocrengine.h"
#include "tesseractengine.h"
#include "spellchecker.h"
#include "wordspelling.h"

#include <QRegularExpression>
#include <QPainter>
#include <QElapsedTimer>
#include <algorithm>

namespace yagf::processing {
namespace {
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
        bool joined=previous;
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
}

QVector<SpellingCandidate> spellingCandidates(const core::OcrPage &page, const QImage &image,
    const QString &fallbackLanguage, std::stop_token stop)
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
            (!word.inlineScripts().empty() && !mixedMathToken(word));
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
        if (!miss && !assignments.contains(i) && !suspect) continue;
        if (gray.isNull()) gray = image.convertToFormat(QImage::Format_Grayscale8);
        const auto symbol = measureLineSymbol(gray,page.words,i);
        QRect ink = symbol.accent;
        ink |= symbol.stackedLower;
        for (QRect part : symbol.run) ink |= part;
        if (!ink.isEmpty()) ink |= symbol.base;
        result.append({i,language,miss,assignments.contains(i),suspect || mathematicalReading(word.text),ink});
    }
    return result;
}

std::expected<QStringList, OcrError> collectSpellingFormulaReadings(
    core::OcrPage &page, const QImage &image, std::stop_token stop, OcrProgress progress,
    IOcrEngine *formulaProvider, const OcrOptions &context, const BookSubscripts *dictionary,
    const QRegion &protectedWords)
{
    if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
    if (progress) progress(QStringLiteral("Checking spelling and special symbols"),0,page.words.size());
    const auto checked = spellingCandidates(page,image,context.language,stop);
    if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    if (!formulaProvider && MathOcrEngine::pythonPath().isEmpty()) return QStringList{};
    QSet<int> existingReadings;
    for (int i = 0; i < page.words.size(); ++i)
        for (int covered : page.specialistSpan(i)) existingReadings.insert(covered);
    struct Candidate { QVector<int> indices; QRect bounds; QString language; bool hasMathEvidence; int expression=-1; };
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
        if (!candidates.isEmpty() && candidates.last().expression<0) {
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
    if (candidates.isEmpty()) return QStringList{};
    // When the model has a time limit, check the strongest visual and
    // mathematical evidence first. Keep source order within each group.
    std::stable_partition(candidates.begin(),candidates.end(),[](const auto &c){return c.hasMathEvidence;});
    // Bound a single request without dropping the end of a noisy page.
    constexpr int batchSize = 128;
    QStringList warnings;
    QVector<QPair<int,core::OcrWord>> accepted;
    auto settings = context;
    settings.language = "auto";
    settings.pageNumber = page.number;
    settings.historyRole = "spelling-formula";
    for (int first=0; first<candidates.size(); first+=batchSize) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        QList<QRect> boxes;
        QRegion excluded, spellingBoxes;
        for (int i=first; i<std::min(first+batchSize,int(candidates.size())); ++i) {
            const auto &c=candidates[i];
            if (c.expression<0) {
                boxes.append(c.bounds.adjusted(-2,-2,2,2).intersected(image.rect()));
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
        auto result = recognizeFormulaBoxes(formulaProvider,input,settings,stop,boxes,&warnings,30000);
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
            if (!mathematicalReading(reading.text)) continue;
            const int index = boxes.indexOf(reading.bounds);
            if (index < 0) continue;
            const auto &candidate = candidates[first+index];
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
            page.words[candidate.indices.first()].alternative = {reading.readingEngine,reading.text,tokens,true,ids};
        }
    }
    if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
    if (!accepted.isEmpty()) {
        QSet<int> removed;
        for (auto &[index,reading] : accepted)
            acceptInlineReading(page,expressions[index],std::move(reading),{},removed);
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
