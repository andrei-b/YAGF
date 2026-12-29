#include "spellingformulas.h"
#include "compactassignment.h"
#include "formulatext.h"
#include "formulagrowth.h"
#include "inlinesymbols.h"
#include "inlinemathreader.h"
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
        "cong|equiv|approx|frac|dfrac|tfrac|sqrt|sum|prod|int|lim|sin|cos|tan|log|ln|exp|alpha|beta|gamma|delta|theta|lambda|mu|pi|sigma|omega)\\b"));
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
            !word.inlineScripts().empty();
    }
    const auto spelling = core::wordSpelling(plain);
    const auto assignments = compactAssignmentWords(page.words);
    QVector<SpellingCandidate> result;
    QImage gray;
    for (int i=0; i<page.words.size(); ++i) {
        if (stop.stop_requested()) return {};
        const auto &word = page.words[i];
        if (plain.words[i].layoutBlock || std::ranges::any_of(page.imageRegions, [&](const auto &r) {
                return (r.notText || r.content=="picture" || r.content=="math") &&
                    r.shape().contains(word.bounds.center());
            })) continue;
        const QString language = languageAt(page,word,fallbackLanguage);
        bool miss = false;
        if (!language.isEmpty() && language!="auto") {
            checker.setLanguages({language});
            for (const auto &token : spelling.tokens[i]) miss |= checker.isMisspelled(token);
        }
        const bool suspect = suspiciousRelation(page,i);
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
    const bool haveFormulaReader=formulaProvider || !MathOcrEngine::pythonPath().isEmpty();
    const QString model=context.refineInlineScripts ? qEnvironmentVariable("YAGF_INLINE_MATH_MODEL") : QString{};
    if (!haveFormulaReader && model.isEmpty()) return QStringList{};
    QSet<int> existingReadings;
    for (int i = 0; i < page.words.size(); ++i)
        for (int covered : page.specialistSpan(i)) existingReadings.insert(covered);
    struct Candidate { QVector<int> indices; QRect bounds; QString language; bool hasMathEvidence; };
    QVector<Candidate> candidates;
    for (const auto &check : checked) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{}, true});
        const int i = check.index;
        const auto &word = page.words[i];
        if (word.reviewed || word.text!=word.originalText || word.text.size()>1024 ||
            existingReadings.contains(i) || word.bounds.isEmpty() || !image.rect().contains(word.bounds) ||
            (word.layoutBlock && (word.geometryInferred || word.text.contains(' ')))) continue;
        const auto &language = check.language;
        const auto bounds = word.bounds | check.ink;
        const bool evidence = check.assignment || check.mathNotation || !check.ink.isEmpty();
        if (!candidates.isEmpty()) {
            auto &last = candidates.last();
            const auto &previous = page.words[last.indices.last()];
            if (last.indices.size() < 64 && last.indices.last() == i-1 && last.language == language && previous.block == word.block &&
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
    auto settings = context;
    settings.language = "auto";
    settings.pageNumber = page.number;
    settings.historyRole = "spelling-formula";
    for (int first=0; haveFormulaReader && first<candidates.size(); first+=batchSize) {
        if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
        QList<QRect> boxes;
        for (int i=first; i<std::min(first+batchSize,int(candidates.size())); ++i)
            boxes.append(candidates[i].bounds.adjusted(-2,-2,2,2).intersected(image.rect()));
        if (progress) progress(QStringLiteral("Checking suspicious text for formulas"),first,candidates.size());
        auto result = recognizeFormulaBoxes(formulaProvider,image,settings,stop,boxes,&warnings,30000);
        if (!result) {
            if (result.error().cancelled || stop.stop_requested()) return std::unexpected(result.error());
            warnings.append(result.error().message + QStringLiteral(" Kept native OCR for suspicious words."));
            break;
        }
        appendRecognitionEvidence(page, *result);
        for (const auto &reading : result->words) {
            if (!mathematicalReading(reading.text)) continue;
            const int index = boxes.indexOf(reading.bounds);
            if (index < 0) continue;
            const auto &candidate = candidates[first+index];
            QStringList tokens, ids;
            for (int i : candidate.indices) tokens.append(page.words[i].text);
            if (reading.text.simplified() == tokens.join(' ').simplified()) continue;
            for (const auto &run : result->recognitionHistory.runs) ids.append(run.id);
            page.words[candidate.indices.first()].alternative = {reading.readingEngine,reading.text,tokens,true,ids};
        }
    }
    if (!model.isEmpty()) {
        // Only unresolved fragments are eligible. The independent context
        // classifier also gets short identifiers that passed spelling.
        const bool mathPage=std::ranges::any_of(page.imageRegions,[](const auto &r) {
            return !r.notText && (r.content=="math" || r.content=="mixed");
        }) || std::ranges::any_of(page.words,[](const auto &w) {
            return w.layoutBlock && (!w.latexText.isEmpty() || w.text.startsWith("\\("));
        });
        QVector<InlineMathCrop> crops;
        // A spelling miss such as a hyphenated author name is far outside
        // the reader's training distribution, even on a math-heavy page.
        static const QRegularExpression longWord(R"(\p{L}{5,})");
        QImage gray;
        const auto excluded=[&](const QRegion &shape) {
            if (protectedWords.intersects(shape)) return true;
            for (const auto &block : page.imageRegions)
                if ((block.notText || block.content=="picture" || block.content=="math" ||
                     (!block.autoDetected && block.content=="text")) && shape.intersects(block.bounds) &&
                     block.shape().intersects(shape)) return true;
            for (const auto &r : page.regions)
                if ((r.type=="table" || r.type=="equation" || r.type=="formula" || r.isFigure()) &&
                    shape.intersects(r.bounds)) return true;
            return false;
        };
        const auto add=[&](const QVector<int> &indices, QRect box, bool requireRun=false) {
            if (box.isEmpty() || box.height()>180 || box.width()>10*box.height() ||
                !image.rect().contains(box) || excluded(box)) return;
            for (int j : indices) {
                const auto &w=page.words[j];
                if (w.layoutBlock || w.reviewed || w.geometryInferred || w.text!=w.originalText ||
                    w.readingEngine=="rapid-latex-ocr" || w.text.isEmpty() ||
                    !w.alternative.text.isEmpty() || !w.latexText.isEmpty() || !core::mathTextSpans(w.text).isEmpty()) return;
                requireRun |= longWord.match(w.text).hasMatch();
            }
            if (gray.isNull()) gray=image.convertToFormat(QImage::Format_Grayscale8);
            InlineSymbol measured;
            if (requireRun) {
                // A multi-letter index can pass the dictionary check. Require
                // the ink to show a separate raised or lowered run, including
                // the last letter if OCR mistook it for punctuation.
                if (!mathPage || indices.size()!=1) return;
                const int i=indices.first();
                const auto &w=page.words[i];
                static const QRegularExpression letters(R"(^\p{L}{2,8}[)!.,]?$)");
                if (!w.inlineScripts().empty() || !letters.match(w.text).hasMatch()) return;
                measured=measureLineSymbol(gray,page.words,i,true);
                if (!measured.stackedLower.isEmpty() || measured.run.isEmpty() ||
                    measured.run.size()!=w.text.size()-1-measured.suffix.size()) return;
                if (!measured.suffix.isEmpty()) box.setRight(measured.run.last().right());
            }
            auto shape=completeInlineStrokes(gray,box);
            const auto extra=shape-box;
            if (!extra.isEmpty()) {
                // Keep the original reading area if an extension would borrow
                // ink from another word, a reviewed area or a separate block.
                if (excluded(extra)) shape=box;
                for (int j=0; j<page.words.size(); ++j) {
                    if (!indices.contains(j) && extra.intersects(page.words[j].bounds)) {
                        shape=box;
                        break;
                    }
                }
            }
            crops.append({indices,shape,shape.boundingRect()==box ? QRect{} : box,measured});
        };
        // Reuse spelling groups, including whole assignments, then check
        // identifiers that the spell checker deliberately skipped.
        QHash<int, int> groups;
        for (int j=0; j<candidates.size(); ++j) {
            groups.insert(candidates[j].indices.first(),j);
            for (int i : candidates[j].indices) existingReadings.insert(i);
        }
        static const QRegularExpression compact(R"(^(?:[A-Z][a-z]|[a-z][ijk])[.,;:]?$)");
        for (int i=0; i<page.words.size() && crops.size()<batchSize; ++i) {
            if (stop.stop_requested()) return std::unexpected(OcrError{{},true});
            const int group=groups.value(i,-1);
            if (group>=0) {
                add(candidates[group].indices,candidates[group].bounds);
                continue;
            }
            const auto &w=page.words[i];
            if (existingReadings.contains(i)) continue;
            if (mixedMathToken(w) || (mathPage && w.inlineScripts().empty() && compact.match(w.text).hasMatch()))
                add({i},w.bounds);
            else if (mathPage && w.text.size()>=2 && w.text.size()<=8)
                add({i},w.bounds,true);
        }
        if (!crops.isEmpty()) {
            if (progress) progress(QStringLiteral("Checking short inline formulas"),0,crops.size());
            const auto result=suggestInlineMath(model,page,image,crops,dictionary,stop);
            if (!result) {
                if (result.error().cancelled) return std::unexpected(result.error());
                warnings.append(result.error().message);
            }
        }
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
