#include "documentprocessor.h"
#include "tesseractengine.h"
#include "tesseractscripts.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QPainter>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QTimer>

#include <chrono>
#include <thread>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

using namespace yagf::processing;

namespace {
class FakeEngine final : public IOcrEngine {
public:
    explicit FakeEngine(bool waitForCancel, bool invalid = false)
        : waitForCancel(waitForCancel), invalid(invalid) {}
    [[nodiscard]] QString id() const override { return QStringLiteral("fake"); }
    [[nodiscard]] EngineCapabilities capabilities() const override
    { return {.supportsRegions = true, .supportsWordBoxes = true}; }
    std::expected<yagf::core::RecognitionResult, OcrError> recognizeResult(
        const QImage &image, const OcrOptions &options, std::stop_token stop) override
    {
        if (waitForCancel) {
            for (int i = 0; i < 200 && !stop.stop_requested(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return std::unexpected(OcrError{{}, true});
        }
        yagf::core::OcrPage page;
        page.number = options.pageNumber;
        page.width = page.sourceWidth = image.width();
        page.height = page.sourceHeight = image.height();
        page.engineId = id();
        page.language = options.language;
        page.words.append({options.pageNumber, 1, 1, 1,
                           invalid ? QRect(image.width() - 1, 1, 10, 10) : QRect(1, 1, 10, 10),
                           QStringLiteral("source"), QStringLiteral("source"), 90});
        page.rebuildHierarchy();
        return yagf::processing::recognitionFromPage(page);
    }
    bool waitForCancel;
    bool invalid;
};

void testInlineScriptContext()
{
    using yagf::core::ScriptPosition;
    // Keep the baseline at 40 and local height at 20 while varying one glyph.
    const auto detect = [](const QString &text, const QString &box, bool native = false) {
        yagf::core::OcrPage page;
        page.words.append({1, 1, 1, 1, {0, 10, 70, 40}, text, text, 90});
        QString candidate = text.mid(3, 1);
        if (native) candidate = "<sup>" + candidate + "</sup>";
        auto xml = QString(R"(<span class="ocrx_word" title="bbox 0 10 70 50">
            <span class="ocrx_cinfo" title="x_bboxes 0 20 9 40">a</span>
            <span class="ocrx_cinfo" title="x_bboxes 10 20 19 40">b</span>
            <span class="ocrx_cinfo" title="x_bboxes 20 20 29 40">%3</span>
            <span class="ocrx_cinfo" title="x_bboxes %1">%2</span>
            <span class="ocrx_cinfo" title="x_bboxes 46 20 55 40">e</span>
            <span class="ocrx_cinfo" title="x_bboxes 56 20 65 40">f</span>
        </span>)").arg(box, candidate, text.mid(2, 1)).toUtf8();
        QBuffer input(&xml);
        assert(input.open(QIODevice::ReadOnly));
        assert(applyHocrScripts(page, input, true));
        return page.words.first().scripts;
    };
    const auto wide = detect("abc,ef", "30 32 41 46");
    assert(wide.size() == 1 && wide.first().position == ScriptPosition::Subscript);
    assert(detect("abc,ef", "30 32 35 46").isEmpty());
    assert(detect("abc,ef", "30 29 39 46").isEmpty());
    assert(detect("ab.,ef", "30 32 41 46").isEmpty());
    assert(detect("abc’ef", "30 12 39 26").isEmpty());
    assert(detect("abc’ef", "30 12 39 26", true).size() == 1);
    const auto dotted = detect("abc;ef", "30 26 37 46");
    assert(dotted.size() == 1 && dotted.first().position == ScriptPosition::Subscript);
    assert(detect("abc;ef", "35 26 42 46").isEmpty());
    assert(detect("abc;ef", "30 26 35 46").isEmpty());

    assert(detect("abcdef", "30 12 39 26").isEmpty());
    assert(detect("abcdef", "30 29 39 47").isEmpty());
    assert(detect("abcdef", "30 32 39 46").size() == 1);
    assert(detect("abcdef", "30 12 39 26", true).size() == 1);
    const auto exponent = detect("abc2ef", "30 12 39 26");
    assert(exponent.size() == 1 && exponent.first().position == ScriptPosition::Superscript);
}

void testInlineScriptMidline()
{
    using yagf::core::ScriptPosition;
    // The second OCR box is too tall to classify. Only the image shows
    // where its ink sits relative to the surrounding text's midline at 30.
    const auto detect = [](QRect base, QRect index, bool prime = false, bool reviewed = false) {
        yagf::core::OcrPage page;
        page.words.append({1, 1, 1, 1, {0, 20, 40, 20}, "Text", "Text", 90});
        page.words.append({1, 1, 1, 1, {50, 10, 32, 40}, "Ko", "Ko", 90, reviewed});
        QByteArray xml = R"(<html>
            <span class="ocrx_word" title="bbox 0 20 40 40">
                <span class="ocrx_cinfo" title="x_bboxes 0 20 9 40">T</span>
                <span class="ocrx_cinfo" title="x_bboxes 10 20 19 40">e</span>
                <span class="ocrx_cinfo" title="x_bboxes 20 20 29 40">x</span>
                <span class="ocrx_cinfo" title="x_bboxes 30 20 39 40">t</span>
            </span>
            <span class="ocrx_word" title="bbox 50 10 82 50">
                <span class="ocrx_cinfo" title="x_bboxes 50 20 68 40">K</span>
                <span class="ocrx_cinfo" title="x_bboxes 69 10 81 50">o</span>
            </span></html>)";
        QBuffer input(&xml);
        assert(input.open(QIODevice::ReadOnly));
        QImage image(120, 60, QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        painter.fillRect(base, Qt::black);
        painter.fillRect(index, Qt::black);
        if (prime) {
            painter.fillRect(72, 16, 3, 5, Qt::black);
            painter.fillRect(70, 21, 3, 5, Qt::black);
        }
        painter.end();
        assert(applyHocrScripts(page, input, true, &image));
        return page.words.last();
    };
    const QRect base(50, 20, 18, 20), lower(70, 31, 8, 13);
    const auto paired = detect(base, lower, true);
    assert(paired.text == "K′o" && paired.scripts.size() == 1);
    assert(paired.scripts.first().start == 2 && paired.scripts.first().position == ScriptPosition::Subscript);
    assert(paired.scripts.first().imageBox(paired.bounds).toRect() == lower);
    assert(detect(base, lower, true, true).scripts.isEmpty());
    const auto upper = detect(base, {70, 14, 9, 13});
    assert(upper.scripts.size() == 1 && upper.scripts.first().position == ScriptPosition::Superscript);
    assert(detect(base, {70, 26, 10, 14}).scripts.isEmpty());
    // Same height and width, both below the baseline. Only the second
    // center is at least 20% of the local text height below the midline.
    const QRect tall(50, 15, 18, 25);
    assert(detect(tall, {70, 24, 9, 19}).scripts.isEmpty());
    assert(detect(tall, {70, 26, 9, 19}).scripts.size() == 1);
}

void testGroupedScriptRun()
{
    yagf::core::OcrPage page;
    page.words.append({1,1,1,1,{0,20,40,20},"Text","Text",90});
    page.words.append({1,1,1,1,{50,20,61,24},"P2;-1","P2;-1",80});
    // The base and first digit overlap in hOCR, and i is split into dot and stem.
    QByteArray xml = R"(<html>
      <span class="ocrx_word" title="bbox 0 20 40 40">
        <span class="ocrx_cinfo" title="x_bboxes 0 20 9 40">T</span>
        <span class="ocrx_cinfo" title="x_bboxes 10 20 19 40">e</span>
        <span class="ocrx_cinfo" title="x_bboxes 20 20 29 40">x</span>
        <span class="ocrx_cinfo" title="x_bboxes 30 20 39 40">t</span>
      </span>
      <span class="ocrx_word" title="bbox 50 20 111 44">
        <span class="ocrx_cinfo" title="x_bboxes 50 20 69 40">P</span>
        <span class="ocrx_cinfo" title="x_bboxes 50 20 77 44">2</span>
        <span class="ocrx_cinfo" title="x_bboxes 79 31 85 44">;</span>
        <span class="ocrx_cinfo" title="x_bboxes 88 37 99 39">-</span>
        <span class="ocrx_cinfo" title="x_bboxes 103 31 111 44">1</span>
      </span></html>)";
    QBuffer input(&xml);
    assert(input.open(QIODevice::ReadOnly));
    QImage image(120,60,QImage::Format_Grayscale8);
    image.fill(Qt::white);
    QPainter painter(&image);
    for (QRect b : {QRect(50,20,16,20), QRect(68,31,9,13), QRect(79,35,6,9),
                    QRect(82,31,3,2), QRect(88,37,11,2), QRect(103,31,8,13)})
        painter.fillRect(b,Qt::black);
    painter.end();
    assert(applyHocrScripts(page,input,true,&image));
    const auto &word = page.words.last();
    assert(word.htmlText()=="P<sub>2i-1</sub>");
    assert(word.scripts.first().imageBox(word.bounds).toRect()==QRect(68,31,43,13));
}

void testRaisedRuns()
{
    const auto detect=[](QString text, QVector<QRect> parts) {
        yagf::core::OcrPage page;
        page.words.append({1,1,1,1,{0,20,40,20},"Text","Text",90});
        page.words.append({1,1,1,1,{50,10,60,40},text,text,90});
        QByteArray xml = R"(<html>
            <span class="ocrx_word" title="bbox 0 20 40 40">
                <span class="ocrx_cinfo" title="x_bboxes 0 20 9 40">T</span>
                <span class="ocrx_cinfo" title="x_bboxes 10 20 19 40">e</span>
                <span class="ocrx_cinfo" title="x_bboxes 20 20 29 40">x</span>
                <span class="ocrx_cinfo" title="x_bboxes 30 20 39 40">t</span>
            </span>
            <span class="ocrx_word" title="bbox 50 10 110 50">)";
        QImage image(120,60,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        parts.prepend({50,20,16,20});
        for (int i=0; i<parts.size(); ++i) {
            const auto b = parts[i];
            painter.fillRect(b,Qt::black);
            xml += QString(R"(<span class="ocrx_cinfo" title="x_bboxes %1 %2 %3 %4">%5</span>)")
                .arg(b.x()).arg(b.y()).arg(b.right()+1).arg(b.bottom()+1).arg(text[i]).toUtf8();
        }
        painter.end();
        xml += "</span></html>";
        QBuffer input(&xml);
        assert(input.open(QIODevice::ReadOnly));
        assert(applyHocrScripts(page,input,true,&image));
        return page.words.last();
    };
    const QRect minus(68,18,11,2), digit(81,13,7,13), lower(68,31,9,13);
    const auto stacked = detect("wi−1",{lower,minus,digit});
    assert(stacked.htmlText()=="w<sub>i</sub><sup>−1</sup>" && stacked.scripts.size()==2);
    assert(stacked.scripts[0].imageBox(stacked.bounds).toRect()==lower);
    assert(stacked.scripts[1].imageBox(stacked.bounds).toRect()==(minus|digit));
    const auto raised = detect("xn+1",{{68,16,8,10},{78,15,10,10},{90,13,7,13}});
    assert(raised.scripts.size()==1 && raised.htmlText()=="x<sup>n+1</sup>");
    assert(detect("x*",{{68,16,6,5}}).htmlText()=="x<sup>*</sup>");
    assert(detect("x*",{{68,28,6,5}}).scripts.isEmpty());
}

void testTouchingPower()
{
    yagf::core::OcrPage page;
    page.words.append({1,1,1,1,{10,10,22,20},"S?","S?",70});
    page.words.append({1,1,1,1,{10,40,22,20},"S?","S?",70});
    QImage image(60,70,QImage::Format_Grayscale8);
    image.fill(Qt::white);
    QPainter painter(&image);
    for (int y : {10,40}) {
        painter.fillRect(10,y+3,13,17,Qt::black);
        painter.fillRect(23,y+4,1,1,Qt::black);
        painter.fillRect(24,y,8,11,Qt::black);
    }
    painter.fillRect(27,56,4,4,Qt::black); // Real punctuation has a dot.
    painter.end();
    QTemporaryDir bin;
    QFile script(bin.filePath("tesseract"));
    assert(script.open(QIODevice::WriteOnly));
    script.write(R"SH(#!/bin/sh
[ "$(wc -l < "$1")" -eq 1 ] || exit 1
printf '1\t1\t0\t0\t0\t0\t0\t0\t50\t78\t-1\t\n5\t1\t1\t1\t1\t1\t18\t18\t14\t42\t90\t2\n'
)SH");
    script.close();
    assert(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    assert(rereadScripts(page,image,script.fileName(),bin.path(),QProcessEnvironment::systemEnvironment(),
                         [] { return false; }));
    assert(page.words[0].htmlText()=="S<sup>2</sup>");
    assert(page.words[1].htmlText()=="S?");
}

void testSubscriptCaseUsesAdjacentLetters()
{
    using yagf::core::ScriptPosition;
    yagf::core::OcrPage page;
    for (int i=0;i<3;++i) {
        auto &word=page.words.emplaceBack(yagf::core::OcrWord{
            1,1,1,i+1,{10,10+30*i,40,20},"Qenc","Qenc",92});
        word.scripts={{1,1,{.4,.6,.2,.4},ScriptPosition::Subscript},
                      {2,1,{.6,.6,.2,.4},ScriptPosition::Subscript},
                      {3,1,{.8,.6,.2,.4},ScriptPosition::Subscript}};
    }
    page.words[1].confidence=50;
    page.words[2].scripts.last().relativeBox={.8,.4,.2,.6};
    QImage image(70,105,QImage::Format_Grayscale8);
    image.fill(Qt::black);
    QTemporaryDir bin;
    QFile script(bin.filePath("tesseract"));
    assert(script.open(QIODevice::WriteOnly));
    script.write(R"SH(#!/bin/sh
i=0
for letter in e n C e n C e n C; do
    i=$((i+1))
    printf '1\t%d\t0\t0\t0\t0\t0\t0\t50\t78\t-1\t\n5\t%d\t1\t1\t1\t1\t18\t18\t14\t42\t90\t%s\n' "$i" "$i" "$letter"
done
)SH");
    script.close();
    assert(script.setPermissions(QFileDevice::ReadOwner|QFileDevice::ExeOwner));
    assert(rereadScripts(page,image,script.fileName(),bin.path(),QProcessEnvironment::systemEnvironment(),
                         [] { return false; }));
    assert(page.words[0].text=="Qenc" && page.words[0].originalText=="Qenc");
    assert(page.words[1].text=="QenC");
    assert(page.words[2].text=="QenC");
}

void testSplitNegativeExponent()
{
    using yagf::core::ScriptPosition;
    yagf::core::OcrPage page;
    page.words.append({1, 1, 1, 1, {10, 20, 23, 24}, "tg", "tg", 90});
    page.words.append({1, 1, 1, 1, {36, 16, 20, 24}, "!t", "!t", 90});
    page.words[0].scripts = {{1, 1, {11./23, .5, 8./23, .5}, ScriptPosition::Subscript}};
    page.words[1].scripts = {{0, 1, {0, 0, .3, .5}, ScriptPosition::Superscript}};
    QImage image(80, 60, QImage::Format_Grayscale8);
    image.fill(Qt::white);
    QPainter painter(&image);
    painter.fillRect(10, 20, 10, 20, Qt::black);
    painter.fillRect(21, 32, 8, 12, Qt::black);
    painter.fillRect(22, 21, 11, 2, Qt::black);
    painter.fillRect(36, 16, 6, 12, Qt::black);
    painter.fillRect(46, 20, 10, 20, Qt::black);
    painter.end();
    QTemporaryDir bin;
    QFile script(bin.filePath("tesseract"));
    assert(script.open(QIODevice::WriteOnly));
    script.write(R"SH(#!/bin/sh
i=0
for digit in 2 1 1; do
    i=$((i+1))
    printf '1\t%d\t0\t0\t0\t0\t0\t0\t50\t78\t-1\t\n5\t%d\t1\t1\t1\t1\t18\t18\t14\t42\t90\t%s\n' "$i" "$i" "$digit"
done
)SH");
    script.close();
    assert(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    assert(rereadScripts(page, image, script.fileName(), bin.path(), QProcessEnvironment::systemEnvironment(),
                         [] { return false; }));
    assert(page.words[0].htmlText() == "t<sub>2</sub><sup>−1</sup>");
    assert(page.words[0].scripts[0].imageBox(page.words[0].bounds).toRect() == QRect(21, 32, 8, 12));
    assert(page.words[1].htmlText() == "t" && page.words[1].bounds == QRect(46, 20, 10, 20));
}

void testInlineScriptRefinement()
{
    using yagf::core::ScriptPosition;
    QTemporaryDir bin;
    QFile script(bin.filePath("tesseract"));
    assert(script.open(QIODevice::WriteOnly));
    script.write(R"SH(#!/bin/sh
if [ "$1" = --print-parameters ]; then
    printf 'hocr_char_boxes\t0\tCharacter boxes\n'
    exit 0
fi
if [ "$1" = scripts.txt ]; then
    [ "$5" = --psm ] && [ "$6" = 10 ] && [ "$(wc -l < "$1")" -eq 3 ] || exit 1
    [ -s script-0.png ] && [ -s script-1.png ] && [ -s script-2.png ] || exit 2
    if [ -e "$0.wait" ]; then touch "$0.started"; exec sleep 5; fi
    printf '1\t1\t0\t0\t0\t0\t0\t0\t50\t78\t-1\t\n5\t1\t1\t1\t1\t1\t18\t18\t14\t42\t90\t1\n'
    if [ -e "$0.truncated" ]; then exit 0; fi
    printf '1\t2\t0\t0\t0\t0\t0\t0\t50\t78\t-1\t\n'
    printf '1\t3\t0\t0\t0\t0\t0\t0\t50\t78\t-1\t\n5\t3\t1\t1\t1\t1\t18\t18\t14\t42\t90\t2\n'
    exit 0
fi
emit_tsv() {
    printf 'level\tpage_num\tblock_num\tpar_num\tline_num\tword_num\tleft\ttop\twidth\theight\tconf\ttext\n'
    printf '5\t1\t1\t1\t1\t1\t10\t20\t48\t20\t90\tText\n'
    printf '5\t1\t1\t1\t1\t2\t70\t12\t94\t34\t90\tAlBnC?,.\n'
    printf '5\t1\t1\t1\t2\t1\t165\t50\t9\t12\t90\tZ\n'
}
if [ "$2" = stdout ]; then emit_tsv; exit 0; fi
case "$*" in *lstm_* ) exit 3;; *hocr_char_boxes=1* ) ;; *) exit 4;; esac
emit_tsv > "$2.tsv"
cat > "$2.hocr" <<'XML'
<html>
<span class="ocrx_word" title="bbox 10 20 58 40">
  <span class="ocrx_cinfo" title="x_bboxes 10 20 22 40">T</span>
  <span class="ocrx_cinfo" title="x_bboxes 22 20 34 40">e</span>
  <span class="ocrx_cinfo" title="x_bboxes 34 20 46 40">x</span>
  <span class="ocrx_cinfo" title="x_bboxes 46 20 58 40">t</span>
</span>
<span class="ocrx_word" title="bbox 70 12 164 46">
  <span class="ocrx_cinfo" title="x_bboxes 70 20 82 40">A</span>
  <span class="ocrx_cinfo" title="x_bboxes 83 32 91 46">l</span>
  <span class="ocrx_cinfo" title="x_bboxes 92 20 104 40">B</span>
  <span class="ocrx_cinfo" title="x_bboxes 105 32 114 46">n</span>
  <span class="ocrx_cinfo" title="x_bboxes 115 20 127 40">C</span>
  <span class="ocrx_cinfo" title="x_bboxes 128 12 137 26">?</span>
  <span class="ocrx_cinfo" title="x_bboxes 138 35 149 46">,</span>
  <span class="ocrx_cinfo" title="x_bboxes 150 35 164 46">.</span>
</span>
<span class="ocrx_word" title="bbox 165 50 174 62">
  <span class="ocrx_cinfo" title="x_bboxes 165 50 174 62">Z</span>
</span>
</html>
XML
)SH");
    script.close();
    assert(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    const auto path = qgetenv("PATH");
    qputenv("PATH", QFile::encodeName(bin.path()) + ':' + path);
    QImage scan(200, 80, QImage::Format_RGB32);
    scan.fill(Qt::black);
    TesseractEngine engine;
    auto page = engine.recognize(scan, {.language = "eng"}, {});
    assert(page && page->words.size() == 3 && page->words[2].scripts.isEmpty());
    const auto &word = page->words[1];
    assert(word.originalText == "A1BnC2,." && word.text == word.originalText);
    assert(word.htmlText() == "A<sub>1</sub>B<sub>n</sub>C<sup>2</sup>,.");
    assert(word.scripts.size() == 3 && word.scripts[0].position == ScriptPosition::Subscript);
    assert(word.scripts[2].position == ScriptPosition::Superscript);
    assert(word.scripts[2].imageBox(word.bounds).toRect() == QRect(128,12,9,14));
    assert(engine.lastStructuredOutput()["tsv"].toString().contains("AlBnC?,."));
    const auto raw = engine.recognize(scan, {.language = "eng", .refineInlineScripts = false}, {});
    assert(raw && raw->words[1].text == "AlBnC?,." && raw->words[1].scripts.isEmpty());

    QFile truncated(script.fileName() + ".truncated");
    assert(truncated.open(QIODevice::WriteOnly));
    const auto fallback = engine.recognize(scan, {.language = "eng"}, {});
    assert(fallback && fallback->words[1].text == "AlBnC?,." && fallback->words[1].scripts.size() == 3);
    assert(engine.lastStructuredOutput().contains("warnings"));

    QFile wait(script.fileName() + ".wait");
    assert(wait.open(QIODevice::WriteOnly));
    std::stop_source stop;
    std::jthread cancel([&] {
        for (int i = 0; i < 200 && !QFile::exists(bin.filePath("tesseract.started")); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        stop.request_stop();
    });
    const auto stopped = engine.recognize(scan, {.language = "eng"}, stop.get_token());
    assert(!stopped && stopped.error().cancelled && QFile::exists(bin.filePath("tesseract.started")));
    qputenv("PATH", path);
}

void testInlineScriptEvidence(const QImage &image)
{
    QTemporaryDir bin;
    QFile script(bin.filePath("tesseract"));
    assert(script.open(QIODevice::WriteOnly));
    script.write(R"SH(#!/bin/sh
if [ "$1" = --print-parameters ]; then
    printf 'Tesseract parameters:\nlstm_reread_subscripts\t0\tReread subscripts\n'
    exit 0
fi
printf 'level\tpage_num\tblock_num\tpar_num\tline_num\tword_num\tleft\ttop\twidth\theight\tconf\ttext\n5\t1\t1\t1\t1\t1\t10\t20\t38\t12\t90\tA12\n' > "$2.tsv"
cat > "$2.hocr" <<'XML'
<span class="ocrx_word" title="bbox 10 20 48 32; x_wconf 90">
  <span class="ocrx_cinfo" title="x_bboxes 10 20 30 30">A</span>
  <span class="ocrx_cinfo" title="x_bboxes 31 25 40 32"><sub>1</sub></span>
  <span class="ocrx_cinfo" title="x_bboxes 40 20 48 27"><sup>2</sup></span>
</span>
XML
if [ -e "$0.invalid" ]; then echo '<' >> "$2.hocr"; fi
)SH");
    script.close();
    assert(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    const auto path = qgetenv("PATH");
    qputenv("PATH", QFile::encodeName(bin.path()) + ':' + path);
    TesseractEngine engine;
    auto page = engine.recognize(image, {.language = "eng"}, {});
    assert(page && page->words.size() == 1);
    const auto &word = page->words.first();
    assert(word.text == "A12" && word.scripts.size() == 2);
    const auto &glyph = word.scripts.first();
    assert(glyph.start == 1 && glyph.length == 1 && glyph.imageBox(word.bounds) == QRectF(31,25,9,7) &&
           glyph.position == yagf::core::ScriptPosition::Subscript);
    const auto &raised = word.scripts.last();
    assert(raised.start == 2 && raised.length == 1 && raised.imageBox(word.bounds) == QRectF(40,20,8,7) &&
           raised.position == yagf::core::ScriptPosition::Superscript);
    const auto validEvidence = engine.recognizeResult(image, {.language = "eng"}, {});
    assert(validEvidence && validEvidence->structuredOutput["inline_subscripts"].toBool());
    assert(!validEvidence->structuredOutput.contains("warnings"));
    const auto json = recognitionResultJson(*validEvidence);
    const auto restored = yagf::core::readRecognitionResult(json);
    assert(restored && restored->text.first().scripts.size() == 2);
    assert(restored->text.first().scripts.last().position == yagf::core::ScriptPosition::Superscript);
    QFile invalid(script.fileName() + ".invalid");
    assert(invalid.open(QIODevice::WriteOnly));
    invalid.close();
    page = engine.recognize(image, {.language = "eng"}, {});
    assert(page && page->words.first().text == "A12" && page->words.first().scripts.isEmpty());
    const auto invalidEvidence = engine.recognizeResult(image, {.language = "eng"}, {});
    assert(invalidEvidence && invalidEvidence->structuredOutput["inline_subscripts"].toBool());
    assert(invalidEvidence->structuredOutput["warnings"].toArray().size() == 1);
    qputenv("PATH", path);
}
}

static void testAutoLanguage()
{
    QTemporaryDir directory;
    assert(directory.isValid());
    const auto oldPath = qgetenv("PATH");
    QFile script(directory.filePath("tesseract"));
    assert(script.open(QIODevice::WriteOnly));
    script.write(R"SH(#!/bin/sh
case "$1" in
    --list-langs)
        if [ "$LANG_TEST_MODEL" = slow ]; then exec sleep 5; fi
        if [ "$LANG_TEST_MODEL" = single ]; then echo deu; exit; fi
        printf 'List of available languages:\nrus\ndeu\neng\nequ\nosd\nscript/Latin\n'
        exit;;
    --version|--print-parameters) exit;;
esac
if [ "$5" = "--psm" ] && [ "$6" = 6 ]; then echo probe >> "$LANG_TEST_LOG"; fi
case "$4" in
    eng|deu|rus|eng+deu) ;;
    *) echo unexpected >> "$LANG_TEST_LOG"; exit 1;;
esac
confidence=55
if [ "$4" = "$LANG_TEST_MODEL" ]; then confidence=95; fi
printf 'level\tpage_num\tblock_num\tpar_num\tline_num\tword_num\tleft\ttop\twidth\theight\tconf\ttext\n'
printf '5\t1\t1\t1\t1\t1\t10\t10\t40\t12\t%s\tSample\n' "$confidence"
)SH");
    script.close();
    assert(script.setPermissions(QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner));
    qputenv("PATH",QFile::encodeName(directory.path())+':'+oldPath);
    QFile log(directory.filePath("probes"));
    qputenv("LANG_TEST_LOG",QFile::encodeName(log.fileName()));
    QImage page(300,120,QImage::Format_RGB32);
    page.fill(Qt::white);
    qputenv("LANG_TEST_MODEL","rus");
    assert(TesseractEngine::resolveLanguage(page,"eng+deu",{})=="eng+deu" && !log.exists());
    assert(TesseractEngine::resolveLanguage(page,"auto",{})=="eng");
    assert(TesseractEngine::modelLanguage("auto+de")=="deu");
    QPainter painter(&page);
    painter.fillRect(10,10,40,12,Qt::black);
    painter.end();
    for (const auto *code : {"rus","eng","deu"}) {
        qputenv("LANG_TEST_MODEL",code);
        auto reading = TesseractEngine().recognize(page,{.language="auto"},{});
        assert(reading && reading->language == code);
    }
    qputenv("LANG_TEST_MODEL","single");
    assert(TesseractEngine::resolveLanguage(page,"auto",{})=="deu");
    assert(log.open(QIODevice::ReadOnly));
    // Three candidate packs per nonblank sample. Metadata discovery can
    // independently call --list-langs while recording recognition history.
    assert(log.readAll()==QByteArray("probe\n").repeated(9));
    {
        const QString path = directory.filePath("batch.png");
        assert(page.save(path));
        yagf::core::OcrDocument book;
        book.sourcePath = path;
        book.totalPages = 3;
        book.pageSources = {{path},{path},{path}};
        book.useRawOcrOutput = true;
        DocumentProcessor processor(nullptr,&book);
        QEventLoop loop;
        QStringList models;
        qputenv("LANG_TEST_MODEL","deu");
        QObject::connect(&processor,&DocumentProcessor::batchPageRecognized,&loop,
            [&](const yagf::core::OcrPage &result) {
                models.append(result.language);
                qputenv("LANG_TEST_MODEL","rus");
            });
        QObject::connect(&processor,&DocumentProcessor::batchFinished,&loop,&QEventLoop::quit);
        QTimer::singleShot(5000,&loop,&QEventLoop::quit);
        processor.recognizePages({{1,"auto"},{2,"auto"},{3,"eng+deu"}});
        loop.exec();
        assert((models==QStringList{"deu","rus","eng+deu"}));
        assert(log.readAll()==QByteArray("probe\n").repeated(6));
    }
    qputenv("LANG_TEST_MODEL","slow");
    std::stop_source stop;
    std::jthread cancel([&]{std::this_thread::sleep_for(std::chrono::milliseconds(100));stop.request_stop();});
    QElapsedTimer timer;
    timer.start();
    auto result = TesseractEngine().recognize(page,{.language="auto"},stop.get_token());
    assert(!result && result.error().cancelled && timer.elapsed()<2000);
    qunsetenv("LANG_TEST_MODEL");
    qunsetenv("LANG_TEST_LOG");
    qputenv("PATH",oldPath);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testAutoLanguage();
    const QByteArray tsv =
        "level\tpage_num\tblock_num\tpar_num\tline_num\tword_num\tleft\ttop\twidth\theight\tconf\ttext\n"
        "5\t1\t1\t1\t1\t1\t10\t20\t30\t12\t91.2\tHello\n"
        "5\t1\t1\t1\t1\t2\t50\t20\t40\t12\t75\tworld\n"
        "5\t1\t1\t1\t1\t3\t190\t20\t30\t12\t80\tOutside\n";
    auto parsed = TesseractEngine::parseTsv(tsv, QSize(200, 100),
                                            {.language = QStringLiteral("eng"), .pageNumber = 1});
    assert(parsed && parsed->words.size() == 2);
    assert(parsed->words.at(0).bounds == QRect(10, 20, 30, 12));
    assert(parsed->engineId == QStringLiteral("tesseract"));
    assert(!TesseractEngine::parseTsv("broken", QSize(200, 100),
                                     {.language = QStringLiteral("eng")}));
    const auto withImage = TesseractEngine::parseTsv(tsv +
        "5\t1\t2\t1\t1\t1\t80\t50\t60\t40\t95\t \n", QSize(200, 100), {.language = "rus"});
    assert(withImage && withImage->words.size() == 2 && withImage->imageRegions.size() == 1);
    assert(withImage->imageRegions[0].bounds == QRect(80, 50, 60, 40));
    assert(withImage->imageRegions[0].autoDetected && withImage->imageRegions[0].content.isEmpty());

    QTemporaryDir directory;
    assert(directory.isValid());
    const QString scriptPath = directory.filePath(QStringLiteral("tesseract"));
    const QString fixturePath = directory.filePath(QStringLiteral("result.tsv"));
    QFile fixture(fixturePath);
    assert(fixture.open(QIODevice::WriteOnly));
    assert(fixture.write(tsv) == tsv.size());
    fixture.close();
    QFile script(scriptPath);
    assert(script.open(QIODevice::WriteOnly));
    const QByteArray body = "#!/bin/sh\n[ \"$3\" = -l ] && [ \"$4\" = \"$TEST_MODEL_LANGUAGE\" ] || exit 1\ncat \"$TEST_TSV_FILE\"\n";
    assert(script.write(body) == body.size());
    script.close();
    assert(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    qputenv("PATH", QFile::encodeName(directory.path()) + ':' + qgetenv("PATH"));
    qputenv("TEST_TSV_FILE", QFile::encodeName(fixturePath));
    QImage image(200, 100, QImage::Format_RGB32);
    image.fill(Qt::white);
    testInlineScriptEvidence(image);
    testInlineScriptContext();
    testInlineScriptMidline();
    testGroupedScriptRun();
    testRaisedRuns();
    testTouchingPower();
    testSubscriptCaseUsesAdjacentLetters();
    testSplitNegativeExponent();
    testInlineScriptRefinement();
    TesseractEngine engine;
    assert(engine.capabilities().supportsConfidence);
    qputenv("TEST_MODEL_LANGUAGE", "eng");
    auto recognized = engine.recognize(image, {.language = QStringLiteral("eng")}, {});
    assert(recognized && recognized->words.size() == 2);
    const auto evidence = engine.recognizeResult(image, {.language = QStringLiteral("eng")}, {});
    assert(evidence && evidence->text.size() == 2);
    assert(evidence->text[0].granularity == yagf::core::TextGranularity::Word);
    assert(evidence->text[0].bounds == QRect(10,20,30,12));
    for (const QString &language : {QString{}, QStringLiteral("auto"), QStringLiteral("en")}) {
        auto english = engine.recognize(image, {.language = language}, {});
        assert(english && english->language == "eng");
    }
    qputenv("TEST_MODEL_LANGUAGE", "deu+eng");
    auto mixed = engine.recognize(image, {.language = QStringLiteral("de+en+eng")}, {});
    assert(mixed && mixed->language == "deu+eng");
    std::stop_source stopped;
    stopped.request_stop();
    auto cancelled = engine.recognize(image, {.language = QStringLiteral("eng")}, stopped.get_token());
    assert(!cancelled && cancelled.error().cancelled);
    // PDF layout recovery uses an atomic cancellation flag while Tesseract runs.
    assert(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
    script.write("#!/bin/sh\nexec sleep 5\n"); script.close();
    std::atomic_bool exportCancelled{false};
    std::jthread interruptExport([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        exportCancelled = true;
    });
    QElapsedTimer elapsed;
    elapsed.start();
    auto cancelledExport = engine.recognize(image, {.language = QStringLiteral("eng")}, {}, &exportCancelled);
    assert(!cancelledExport && cancelledExport.error().cancelled && elapsed.elapsed() < 2000);

    const QString imagePath = directory.filePath(QStringLiteral("source.png"));
    assert(image.save(imagePath));
    DocumentProcessor processor;
    processor.setEngine(std::make_unique<FakeEngine>(false));
    assert(processor.engineId() == QStringLiteral("fake"));
    QEventLoop loop;
    bool received = false;
    QObject::connect(&processor, &DocumentProcessor::recognized, &loop,
        [&](const yagf::core::OcrPage &page, const QPoint &, const QRect &) {
            assert(page.engineId == QStringLiteral("fake"));
            assert(page.width == 200 && page.words.size() == 1);
            received = true;
            loop.quit();
        });
    QTimer::singleShot(3000, &loop, &QEventLoop::quit);
    processor.recognize(imagePath, QStringLiteral("eng"), 1);
    assert(processor.isBusy());
    loop.exec();
    assert(received && !processor.isBusy());

    processor.setEngine(std::make_unique<FakeEngine>(true));
    bool wasCancelled = false;
    QObject::connect(&processor, &DocumentProcessor::cancelled, &loop, [&] {
        wasCancelled = true;
        loop.quit();
    });
    processor.recognize(imagePath, QStringLiteral("eng"), 1);
    QTimer::singleShot(30, &processor, &DocumentProcessor::cancel);
    QTimer::singleShot(3000, &loop, &QEventLoop::quit);
    loop.exec();
    assert(wasCancelled && !processor.isBusy());

    processor.setEngine(std::make_unique<FakeEngine>(false, true));
    QString failure;
    QObject::connect(&processor, &DocumentProcessor::failed, &loop, [&](const QString &message) {
        failure = message;
        loop.quit();
    });
    processor.recognize(imagePath, QStringLiteral("eng"), 1);
    QTimer::singleShot(3000, &loop, &QEventLoop::quit);
    loop.exec();
    assert(failure.contains(QStringLiteral("Invalid recognition evidence")));
    assert(!processor.isBusy());

    // Corrected layout remains the default; raw mode skips generated outlines.
    assert(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
    assert(script.write(body) == body.size());
    script.close();
    qputenv("TEST_MODEL_LANGUAGE", "eng");
    QPainter painter(&image);
    painter.fillRect(10, 20, 30, 12, Qt::black);
    painter.fillRect(50, 20, 40, 12, Qt::black);
    painter.end();
    assert(image.save(imagePath));
    yagf::core::OcrDocument rawBook;
    rawBook.sourcePath = imagePath;
    assert(!rawBook.useRawOcrOutput);
    DocumentProcessor rawProcessor(nullptr, &rawBook);
    for (bool raw : {false, true}) {
        rawBook.useRawOcrOutput = raw;
        bool completed = false;
        QEventLoop rawLoop;
        const auto connection = QObject::connect(&rawProcessor, &DocumentProcessor::recognized, &rawLoop,
            [&](const yagf::core::OcrPage &page, const QPoint &, const QRect &) {
                assert(page.engineId == "tesseract" && page.words.size() == 2);
                assert(page.words[0].text == "Hello" && page.words[1].text == "world");
                assert(page.imageRegions.isEmpty() == raw);
                completed = true;
                rawLoop.quit();
            });
        QTimer::singleShot(3000, &rawLoop, &QEventLoop::quit);
        rawProcessor.recognize(imagePath, "eng", 1);
        rawLoop.exec();
        assert(completed);
        QObject::disconnect(connection);
    }

    // Raw OCR of several selected blocks keeps each crop's source geometry.
    QEventLoop selectedLoop;
    int selectedResults = 0;
    const auto selectedConnection = QObject::connect(&rawProcessor, &DocumentProcessor::recognized, &selectedLoop,
        [&](const yagf::core::OcrPage &page, const QPoint &offset, const QRect &region) {
            assert(page.words.size() == 2 && region.width() == 100);
            assert(offset == region.topLeft());
            assert(page.words[0].bounds == QRect(10, 20, 30, 12));
            assert(page.words[0].sourceBoxes == QVector<QRect>{page.words[0].bounds});
            if (++selectedResults == 2) selectedLoop.quit();
        });
    QTimer::singleShot(3000, &selectedLoop, &QEventLoop::quit);
    rawProcessor.recognizeTypedRegions(imagePath, "eng", 1,
        {{"left", {0, 0, 100, 100}, "eng", false, "text"},
         {"right", {100, 0, 100, 100}, "eng", false, "math"}});
    selectedLoop.exec();
    assert(selectedResults == 2);
    QObject::disconnect(selectedConnection);

    // Explicit non-text exclusions still apply when automatic layout is skipped.
    yagf::core::OcrPage excludedPage;
    excludedPage.width = excludedPage.sourceWidth = image.width();
    excludedPage.height = excludedPage.sourceHeight = image.height();
    excludedPage.imageRegions = {{"excluded", {10, 20, 30, 12}, {}, true}};
    rawBook.replacePage(excludedPage);
    QEventLoop excludedLoop;
    bool excluded = false;
    QObject::connect(&rawProcessor, &DocumentProcessor::recognized, &excludedLoop,
        [&](const yagf::core::OcrPage &page, const QPoint &, const QRect &) {
            assert(page.words.size() == 1 && page.words[0].text == "world");
            excluded = true;
            excludedLoop.quit();
        });
    QTimer::singleShot(3000, &excludedLoop, &QEventLoop::quit);
    rawProcessor.recognize(imagePath, "eng", 1);
    excludedLoop.exec();
    assert(excluded);
}
