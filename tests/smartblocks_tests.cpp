#include "smartblocks.h"
#include "scanfixture.h"
#include "inlinesymbols.h"
#include "pageformulas.h"
#include "pagesymbols.h"
#include "nestedformula.h"
#include "overlapreading.h"
#include "recognitionrecorder.h"
#include "formulatext.h"
#include "wordeditor.h"

#include <QFile>
#include <QDir>
#include <QPainter>
#include <QFontDatabase>
#include <QTemporaryDir>
#include <QtTest>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>

using namespace yagf;

namespace {
struct ConcurrentState {
    std::atomic_int started = 0, active = 0, peak = 0, formulaCalls = 0;
    QImage expectedFormula;
    QString formulaText = "x=1";
    QString secondFormulaText;
    double confidence = 95;
    bool overlap = true, failText = false, failFormula = false, stallFormula = false, stallText = false;
};
class ConcurrentEngine : public processing::IOcrEngine {
    ConcurrentState &state;
    core::OcrPage raw;
    bool formula;
public:
    ConcurrentEngine(ConcurrentState &state, core::OcrPage raw, bool formula)
        : state(state), raw(std::move(raw)), formula(formula) {}
    QString id() const override { return formula ? "test-formulas" : "test-text"; }
    processing::EngineCapabilities capabilities() const override { return {}; }
    std::expected<yagf::core::RecognitionResult, processing::OcrError> recognizeResult(
        const QImage &image, const processing::OcrOptions &, std::stop_token stop) override {
        const int active = ++state.active;
        int peak = state.peak.load();
        while (peak < active && !state.peak.compare_exchange_weak(peak, active)) {}
        struct Finish { std::atomic_int &active; ~Finish() { --active; } } finish{state.active};
        if (formula && !state.expectedFormula.isNull() &&
            image.convertToFormat(QImage::Format_RGB32)!=state.expectedFormula.convertToFormat(QImage::Format_RGB32))
            return std::unexpected(processing::OcrError{"Incorrect compound formula crop"});
        if (formula) ++state.formulaCalls;
        ++state.started;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (state.overlap && state.started < 2 && !stop.stop_requested() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (state.overlap && state.started < 2 && !stop.stop_requested())
            return std::unexpected(processing::OcrError{"Engines did not overlap"});
        while ((formula ? state.stallFormula : state.stallText) && !stop.stop_requested())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (stop.stop_requested()) return std::unexpected(processing::OcrError{{}, true});
        if ((formula && state.failFormula) || (!formula && state.failText))
            return std::unexpected(processing::OcrError{"Test recognition failure"});
        if (!formula) return yagf::processing::recognitionFromPage(raw);
        core::OcrPage result;
        result.width = image.width(); result.height = image.height();
        const auto text=state.formulaCalls.load()==2 && !state.secondFormulaText.isEmpty()
            ? state.secondFormulaText : state.formulaText;
        result.words.append({1, 1, 1, 1, image.rect(), text, text, state.confidence});
        result.rebuildHierarchy();
        return yagf::processing::recognitionFromPage(result);
    }
};
}

class SmartBlocksTests : public QObject, private test::ScanFixture {
    Q_OBJECT
    QTemporaryDir temporary;
    QByteArray originalPath;
    QByteArray originalDataHome;

    void mathBackend(bool failSecond = false)
    {
        const QString directory = temporary.filePath("yagf2/math-ocr/venv/bin");
        QVERIFY(QDir().mkpath(directory));
        QFile script(directory + "/python");
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/usr/bin/python3\nimport json,sys\n"
            "boxes=json.load(open(sys.argv[3]))\nresult=[]\n"
            "for i,(l,t,r,b) in enumerate(boxes):\n"
            " entry={'box':[l,t,r-l,b-t]}\n");
        script.write(failSecond ? " entry.update({'error':'bad crop'} if i==1 else {'text':'x=1'})\n"
                                : " entry['text']='x=1'\n");
        script.write(" result.append(entry)\nprint(json.dumps(result))\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    }

private slots:
    void bindingAndScanBordersDoNotMakeVerticalBlocks()
    {
        auto raw=reading({word(1,1,{50,80,74,16},"chapter"),
                          word(2,1,{380,172,80,16},"reading"),
                          word(3,1,{54,285,88,16},"unmarked")},{640,400});
        raw.language="eng";
        const QVector<core::ImageRegion> blocks{
            {"left",{40,72,160,40},{},false,"text",true,"text"},
            {"right",{370,158,180,48},{},false,"text",true,"text"}};
        auto image=scan(raw);
        QPainter ink(&image);
        // A two-page spread with a sloping spine connected to scanner
        // edges. There is real unmarked text inside the frame.
        ink.setPen(QPen(Qt::black,18));
        ink.drawLine(308,5,324,395);
        ink.setPen(QPen(Qt::black,3));
        ink.drawLine(0,2,639,8);
        ink.drawLine(0,391,639,398);
        ink.fillRect(570,308,3,2,Qt::black);
        ink.fillRect(632,85,1,145,Qt::gray);
        ink.end();
        const auto original=image.copy();
        const core::ImageRegion strip{"old",{562,308,21,91},{},false,"text",true};
        for (bool split : {true,false}) {
            ConcurrentState state;
            state.overlap=false;
            ConcurrentEngine native(state,raw,false), math(state,{},true);
            auto input=blocks;
            if (!split) input.append(strip);
            const auto result=processing::recognizeSmartBlocks(image,{.language="eng"},input,split,
                {},true,&raw,nullptr,&native,&math);
            QVERIFY(result);
            QCOMPARE(state.started.load(),0);
            QCOMPARE(result->imageRegions.size(),3);
            QVERIFY(result->imageRegions.back().bounds.contains(raw.words.last().bounds.center()));
            for (const auto &block : result->imageRegions) QVERIFY(block.bounds.height()<60);
            if (!split) QCOMPARE(text(*result),text(raw));
        }
        for (bool manual : {true,false}) {
            auto input=blocks;
            input.append(strip);
            if (manual) input.last().autoDetected=false;
            else input.last().detectedLabel="text";
            const auto result=processing::recognizeSmartBlocks(image,{.language="eng"},input,true,{},true,&raw);
            QVERIFY(result);
            QVERIFY(std::ranges::any_of(result->imageRegions,[&](const auto &r) {
                return r.id==strip.id && r.bounds==strip.bounds;
            }));
        }
        QCOMPARE(image,original);
    }

    void membershipNeedsMathContextAndOneCrossbar()
    {
        auto p=reading({word(1,1,{5,8,12,16},"x"),word(1,1,{22,10,12,13},"€"),
                        word(1,1,{41,8,13,16},"A"),word(1,2,{5,40,47,17},"x€A")},{80,70});
        auto image=scan(p);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {10,42}) {
            ink.fillRect(22,y,2,13,Qt::black);
            for (int dy : {0,6,11}) ink.fillRect(22,y+dy,12,2,Qt::black);
        }
        ink.fillRect(5,40,12,17,Qt::black);
        ink.fillRect(41,40,11,17,Qt::black);
        ink.end();
        const auto raw=p;
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].text,"∈");
        QCOMPARE(p.words[3].text,"x∈A");
        p=raw;
        p.words[2].text=p.words[2].originalText="20";
        p.words[3].reviewed=true;
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].text,"€");
        QCOMPARE(p.words[3].text,"x€A");
        p=raw;
        ink.begin(&image);
        ink.fillRect(22,14,12,1,Qt::black);
        ink.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].text,"€");
    }

    void currencyInMathArgumentRequiresPrintedLetter()
    {
        auto p=reading({word(1,1,{5,8,21,20},"\\(E_{1}\\)"),
                        word(1,2,{5,40,52,21},"H(£)"),word(1,3,{5,70,52,21},"H(£)")},{80,100});
        p.words[0].layoutBlock=true;
        auto image=scan(p);
        image.fill(Qt::white);
        QPainter ink(&image);
        ink.fillRect(5,8,13,16,Qt::black);
        ink.fillRect(20,17,6,11,Qt::black);
        for (int y : {40,70}) {
            ink.fillRect(5,y+1,15,16,Qt::black);
            ink.fillRect(23,y,5,21,Qt::black);
            ink.fillRect(31,y+1,y==40 ? 13 : 7,16,Qt::black);
            ink.fillRect(48,y,5,21,Qt::black);
        }
        ink.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].text,"H(E)");
        QCOMPARE(p.words[2].text,"H(£)");
    }

    void repeatedOperandNeedsThePrintedOffsetAndDottedIndex()
    {
        auto p=reading({word(1,1,{5,10,20,20},"\\(x_{i}\\)"),
                        word(1,2,{5,40,20,20},"\\(x_{1}\\)"),
                        word(1,3,{5,70,68,20},";41|A1"),word(1,4,{5,100,68,20},";41|A1")},{80,135});
        p.words[0].layoutBlock=p.words[1].layoutBlock=true;
        p.words[2].confidence=p.words[3].confidence=10;
        auto image=scan(p);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {10,40,70,100}) {
            ink.fillRect(5,y,12,16,Qt::black);
            if (y==40) ink.fillRect(19,y+9,5,11,Qt::black);
            else {
                ink.fillRect(19,y+13,5,7,Qt::black);
                ink.fillRect(21,y+9,2,2,y>=70 ? QColor(185,185,185) : QColor(Qt::black));
            }
            if (y<70) continue;
            ink.fillRect(26,y+14,11,2,Qt::black);
            if (y==70) ink.fillRect(31,y+9,2,11,Qt::black);
            ink.fillRect(39,y+9,5,11,Qt::black);
            ink.fillRect(47,y,2,20,Qt::black);
            ink.fillRect(52,y,12,16,Qt::black);
            ink.fillRect(66,y+13,5,7,Qt::black);
            ink.fillRect(68,y+9,2,2,Qt::black);
        }
        ink.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].htmlText(),"x<sub>i+1</sub>|x<sub>i</sub>");
        QCOMPARE(p.words[3].htmlText(),";41|A1");
    }

    void compoundIndicesUseTheLineAndKeepOneSpan()
    {
        auto p=reading({word(1,1,{1,10,32,16},"some"),word(1,1,{40,10,75,20},"xd-s+1"),
                        word(1,1,{120,10,28,16},"text"),word(1,2,{40,45,75,20},"xd-s+1"),
                        word(1,3,{40,80,54,22},"xp(i)"),word(1,4,{40,115,75,20},"xd-s+1")},
                       {160,145});
        QImage image(160,145,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {10,45,115}) {
            ink.fillRect(40,y,14,16,Qt::black);
            const int shift=y==45 ? 5 : 9;
            ink.fillRect(56,y+shift,7,11,Qt::black);
            ink.fillRect(66,y+shift+5,10,2,Qt::black);
            ink.fillRect(79,y+shift+3,7,8,Qt::black);
            ink.fillRect(89,y+shift+5,11,2,Qt::black);
            ink.fillRect(94,y+shift,2,11,Qt::black);
            ink.fillRect(104,y+shift,6,11,Qt::black);
        }
        // A light bridge joins x to d at the automatic threshold.
        ink.fillRect(54,128,2,2,QColor(110,110,110));
        ink.fillRect(40,80,14,16,Qt::black);
        ink.fillRect(56,90,8,12,Qt::black);
        for (int x : {67,84}) ink.fillRect(x,87,4,15,Qt::black);
        ink.fillRect(75,93,4,7,Qt::black);
        ink.fillRect(76,89,2,2,QColor(185,185,185));
        ink.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].htmlText(),"x<sub>d-s+1</sub>");
        QCOMPARE(p.words[1].scripts.first().imageBox(p.words[1].bounds).toRect(),QRect(56,19,54,11));
        QCOMPARE(p.words[3].htmlText(),"xd-s+1");
        QCOMPARE(p.words[4].htmlText(),"x<sub>p(i)</sub>");
        QCOMPARE(p.words[5].htmlText(),"x<sub>d-s+1</sub>");
    }

    void splitIndexUsesBothWordsAndRespectsTheirLine()
    {
        auto p=reading({word(1,1,{5,10,14,16},"x"), word(1,1,{21,19,6,11},"1"),
                        word(1,2,{5,45,14,16},"x"), word(1,3,{21,54,6,11},"1"),
                        word(1,4,{5,80,22,20},"\\(x_{1}\\)")},{90,120});
        p.words.last().layoutBlock=true;
        auto image=scan(p);
        QPainter ink(&image);
        ink.fillRect(p.words.last().bounds,Qt::white);
        ink.fillRect(5,80,14,16,Qt::black);
        ink.fillRect(21,89,6,11,Qt::black);
        ink.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words.size(),5);
        QCOMPARE(p.words[1].htmlText(),"<sub>1</sub>");
        QCOMPARE(p.words[3].htmlText(),"1");
    }

    void repeatedProductAndBoundIndexNeedMatchingInk()
    {
        auto p=reading({word(1,1,{5,10,52,20},"\\(w_{i}x_{2}\\)"),
                        word(1,2,{5,45,52,20},"wixZ"),
                        word(1,3,{5,80,90,20},"\\(w_{1}(i=1,2,n)\\)"),
                        word(1,4,{5,115,90,20},"\\(w_{1}(i=1,2,n)\\)")},{110,150});
        for (int i : {0,2,3}) p.words[i].layoutBlock=true;
        p.words[1].confidence=20;
        QImage image(110,150,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {10,45,80,115}) {
            ink.fillRect(5,y,14,16,Qt::black);
            ink.fillRect(21,y+12,5,8,Qt::black);
            if (y==115) ink.fillRect(21,y+7,5,6,Qt::black);
            if (y>=80) continue;
            ink.fillRect(23,y+8,2,2,Qt::black);
            ink.fillRect(30,y,14,16,Qt::black);
            ink.fillRect(46,y+9,8,11,Qt::black);
        }
        ink.end();
        processing::BookSubscripts book;
        processing::refinePageSymbols(p,image,{},&book);
        QCOMPARE(book.runs.size(),1);
        QCOMPARE(p.words[1].htmlText(),"w<sub>i</sub>x<sub>2</sub>");
        QCOMPARE(p.words[2].text,"\\(w_{i}(i=1,2,n)\\)");
        QCOMPARE(p.words[3].text,"\\(w_{1}(i=1,2,n)\\)");
        QVERIFY(!processing::revisitSubscripts(p,image,book));
    }

    void bookSubscriptsStayWithinTheDocumentAndFont()
    {
        processing::BookSubscripts book;
        auto source=reading({word(1,1,{10,10,23,20},"\\(\\pi_{1}\\)")},{80,60});
        source.words[0].layoutBlock=true;
        source.words[0].fontFamily="Serif";
        QImage image(80,60,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        painter.fillRect(10,10,15,16,Qt::black);
        painter.fillRect(27,20,6,10,Qt::black);
        painter.end();
        processing::refinePageSymbols(source,image,{},&book);
        QCOMPARE(book.examples.size(),1);
        auto target=reading({word(1,1,{10,10,23,20},"7")},image.size());
        target.number=2;
        auto &w=target.words.first();
        w.fontFamily="Serif";
        processing::refinePageSymbols(target,image);
        QCOMPARE(w.text,"7");
        w.fontFamily="Sans";
        processing::refinePageSymbols(target,image,{},&book);
        QCOMPARE(w.text,"7");
        w.fontFamily="Serif";
        w.reviewed=true;
        processing::refinePageSymbols(target,image,{},&book);
        QCOMPARE(w.text,"7");
        w.reviewed=false;
        auto pending=target;
        pending.words[0].alternative={"formula","\\pi_{2}",{"7"},true};
        QVERIFY(!processing::revisitSubscripts(pending,image,book));
        QCOMPARE(pending.words[0].alternative.text,"\\pi_{2}");
        pending.words[0].alternative.text="\\pi_{1}";
        QVERIFY(processing::revisitSubscripts(pending,image,book));
        QCOMPARE(pending.words[0].htmlText(),"π<sub>1</sub>");
        QVERIFY(pending.words[0].alternative.text.isEmpty());
        processing::refinePageSymbols(target,image,{},&book);
        QCOMPARE(w.htmlText(),"π<sub>1</sub>");
        QCOMPARE(w.scripts.first().imageBox(w.bounds).toRect(),QRect(27,20,6,10));
        processing::refinePageSymbols(target,image,{},&book);
        QCOMPARE(book.examples.size(),1);
        QCOMPARE(w.scripts.size(),1);
        // Replacing a source page must retire its old evidence.
        source.words.clear();
        source.words.append(word(1,1,{10,10,23,20},"7"));
        processing::refinePageSymbols(source,image,{},&book);
        QVERIFY(book.examples.isEmpty());
        QCOMPARE(source.words[0].text,"7");
    }

    void independentBaseKeepsAnotherValidIndex()
    {
        auto p=reading({word(1,1,{10,10,24,20},"\\(\\Delta_{0}\\)"),
                        word(1,2,{10,50,24,20},"Ad"),
                        word(1,3,{10,90,24,20},"A2")},{80,130});
        p.words[0].layoutBlock=true;
        p.words[1].scripts={{1,1,{.75,.4,.25,.6},core::ScriptPosition::Subscript}};
        QImage image(80,130,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        for (int y : {10,50,90}) {
            painter.fillRect(10,y,15,16,Qt::black);
            painter.fillRect(27,y+9,y==50 ? 3 : 7,11,Qt::black);
        }
        painter.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].htmlText(),"Δ<sub>d</sub>");
        QCOMPARE(p.words[2].text,"A2");
    }

    void repeatedListChecksInkAcrossLineBreak()
    {
        auto p=reading({word(1,1,{10,10,125,15},"\\(x_{1},x_{2},\\ldots,x_{n}\\)"),
                        word(1,2,{10,45,24,15},"11,"),
                        word(1,2,{43,54,67,6},"22,...,"),
                        word(1,3,{10,80,23,15},"&"),
                        word(1,4,{10,115,125,15},"11,22,...,23")},{170,155});
        p.words[0].layoutBlock=true;
        QImage image(170,155,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        const auto pair=[&](int x,int y,bool raisedBody){
            painter.fillRect(x,y,12,12,Qt::black);
            painter.fillRect(x+14,y+(raisedBody ? 5 : 2),6,10,Qt::black);
        };
        for (int x : {10,43,112}) {
            pair(x,10,true);
            pair(x,115,false);
        }
        pair(10,45,true);
        pair(43,45,true);
        pair(10,80,true);
        painter.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].htmlText(),"x<sub>1</sub>,");
        QCOMPARE(p.words[2].htmlText(),"x<sub>2</sub>,...,");
        QCOMPARE(p.words[2].bounds,QRect(43,45,67,15));
        QCOMPARE(p.words[2].scripts[0].imageBox(p.words[2].bounds).toRect(),QRect(57,50,6,10));
        QCOMPARE(p.words[3].htmlText(),"x<sub>n</sub>");
        QCOMPARE(p.words[4].htmlText(),"11,22,...,23");
    }

    void uncertainFormulaCannotRelabelConfidentNativePair()
    {
        auto p=reading({word(1,1,{10,10,24,20},"\\(\\Sigma_{m}\\)"),
                        word(1,2,{10,50,24,20},"Zm")},{70,90});
        p.words[0].layoutBlock=true;
        p.words[0].confidence=-1;
        p.words[1].scripts={{1,1,{.67,.55,.33,.45},core::ScriptPosition::Subscript}};
        QImage image(70,90,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        for (int y : {10,50}) {
            painter.fillRect(10,y,15,16,Qt::black);
            painter.fillRect(26,y+11,8,9,Qt::black);
        }
        painter.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].htmlText(),"Z<sub>m</sub>");
    }

    void ambiguousBookExamplesDoNotGuess()
    {
        auto p=reading({word(1,1,{10,10,23,20},"\\(x_1\\)"),
                        word(1,2,{10,50,23,20},"\\(y_1\\)"),
                        word(1,3,{10,90,23,20},"21")},{70,130});
        p.words[0].layoutBlock=p.words[1].layoutBlock=true;
        QImage image(70,130,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        for (int y : {10,50,90}) {
            painter.fillRect(10,y,15,16,Qt::black);
            painter.fillRect(27,y+10,6,10,Qt::black);
        }
        painter.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].htmlText(),"21");
        p.words[1].confidence=20;
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].htmlText(),"x<sub>1</sub>");
    }

    void pagePowersRequireMatchingInk()
    {
        auto p = reading({word(1,1,{10,10,64,24},"\\(S^{1}\\times{\\cal D}^{2}\\)"),
                          word(1,2,{10,50,24,24},"Sl"),
                          word(1,3,{10,90,24,24},"S$1"),
                          word(1,4,{10,130,24,24},"S2"),
                          word(1,5,{10,170,24,24},"S'"),
                          word(1,6,{10,210,24,24},"Sl"),
                          word(1,7,{10,250,24,24},"S")},{90,290});
        p.words[0].layoutBlock=true;
        p.words[5].reviewed=true;
        QImage image(90,290,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        painter.fillRect(50,14,15,20,Qt::black);
        painter.fillRect(67,10,7,12,Qt::black);
        for (int i=0; i<p.words.size(); ++i) {
            const int y = p.words[i].bounds.y();
            painter.fillRect(10,y+4,15,20,Qt::black);
            painter.fillRect(27,y,i==4 ? 3 : 7,i==4 ? 7 : 12,Qt::black);
        }
        painter.end();
        processing::refinePageSymbols(p,image);
        for (int i : {1,2,6}) {
            QCOMPARE(p.words[i].htmlText(),"S<sup>1</sup>");
            QCOMPARE(p.words[i].scripts.first().imageBox(p.words[i].bounds).toRect(),QRect(27,10+40*i,7,12));
        }
        QCOMPARE(p.words[3].text,"S2");
        QCOMPARE(p.words[4].text,"S'");
        QCOMPARE(p.words[5].text,"Sl");
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].scripts.size(),1);
    }

    void protectNativeStarWhenFormulaChangesBase()
    {
        auto native = word(1,1,{10,10,24,24},"r*");
        native.scripts={{1,1,{.75,0,.25,.25},core::ScriptPosition::Superscript}};
        auto formula = word(1,1,native.bounds,"\\(T^{*}\\)");
        formula.confidence=-1;
        QImage image(60,50,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        painter.fillRect(10,14,16,20,Qt::black);
        painter.fillRect(28,10,6,6,Qt::black);
        painter.end();
        QVERIFY(processing::keepNativePower(image,native,formula));
        native.confidence=30;
        QVERIFY(!processing::keepNativePower(image,native,formula));
        formula.bounds.setRight(55);
        QVERIFY(!processing::keepNativePower(image,native,formula));
    }

    void conflictingPowerExamplesLeaveQuoteAlone()
    {
        auto p=reading({word(1,1,{10,10,24,24},"\\(\\Lambda^{m}\\)"),
                        word(1,2,{10,50,24,24},"\\(\\Lambda^{n}\\)"),
                        word(1,3,{10,90,24,24},"A”")},{60,140});
        p.words[0].layoutBlock=p.words[1].layoutBlock=true;
        QImage image(60,140,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        for (int y : {10,50,90}) {
            painter.fillRect(10,y+4,15,20,Qt::black);
            painter.fillRect(27,y,7,12,Qt::black);
        }
        painter.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].htmlText(),"A”");
        p.words[0].confidence=20;
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].htmlText(),"Λ<sup>n</sup>");
    }

    void accentAndStarOccupyDifferentSlots()
    {
        auto p=reading({word(1,1,{20,14,24,26},"x*")},{80,60});
        QImage image(80,60,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter painter(&image);
        painter.fillRect(20,20,16,20,Qt::black);
        painter.fillRect(24,14,9,4,Qt::black);
        painter.fillRect(38,15,6,5,Qt::black);
        painter.end();
        processing::SymbolCrop crop;
        crop.words={0};
        crop.symbol=processing::measureInlineSymbol(image,p.words[0],20,40,30);
        QCOMPARE(crop.symbol.accent,QRect(24,14,9,4));
        QCOMPARE(crop.symbol.run,QVector<QRect>({QRect(38,15,6,5)}));
        QVERIFY(processing::preferSymbolReading(crop,p,word(1,1,{},"\\hat{x}^{\\ast}")));
        for (auto bad : {"x^{*}","\\hat{x}","\\hat{x}^{2}","\\hat{y}^{*}"})
            QVERIFY(!processing::preferSymbolReading(crop,p,word(1,1,{},bad)));
    }

    void isolatedModelCannotOverrideCaseAlone()
    {
        auto p=reading({word(1,1,{10,10,20,20},"pc")},{60,60});
        p.words[0].confidence=30;
        p.words[0].scripts={{1,1,{.6,0,.4,.4},core::ScriptPosition::Superscript}};
        processing::SymbolCrop crop;
        crop.words={0};
        crop.symbol.position=core::ScriptPosition::Superscript;
        crop.symbol.run={{22,10,8,8}};
        QVERIFY(!processing::preferSymbolReading(crop,p,word(1,1,{},"p^{C}")));
        QVERIFY(processing::preferSymbolReading(crop,p,word(1,1,{},"p^{2}")));
    }

    void pageExamplesSeparateIndicesAndRecoverMissingCharacters()
    {
        auto p = reading({word(1,1,{10,10,75,25},"\\(H_{1}(E_{\\gamma})\\)"),
                          word(1,2,{10,50,75,25},"Hi(E7)"),
                          word(1,3,{10,90,75,25},"H(EY)"),
                          word(1,4,{10,130,75,25},"H0(Ey)"),
                          word(1,5,{10,170,75,25},"Hi(E7)")},{100,220});
        p.words[0].layoutBlock = true;
        p.words[4].reviewed = true;
        QImage image(100,220,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {10,50,90,130,170}) {
            ink.fillRect(10,y,17,20,Qt::black);
            ink.fillRect(29,y+11,6,13,Qt::black);
            ink.fillRect(38,y,5,25,Qt::black);
            ink.fillRect(47,y,16,20,Qt::black);
            ink.fillRect(65,y+14,11,11,Qt::black);
            ink.fillRect(80,y,5,25,Qt::black);
        }
        ink.end();
        const auto before = p.words;
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[0].text,before[0].text);
        QCOMPARE(p.words[1].htmlText(),"H<sub>1</sub>(E<sub>γ</sub>)");
        QCOMPARE(p.words[2].htmlText(),p.words[1].htmlText());
        QCOMPARE(p.words[2].scripts.last().start,4);
        QCOMPARE(p.words[2].scripts.last().imageBox(p.words[2].bounds).toRect(),QRect(65,104,11,11));
        QCOMPARE(p.words[3].htmlText(),"H0(E<sub>γ</sub>)");
        QCOMPARE(p.words[4].htmlText(),"Hi(E7)");
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].scripts.size(),2);
        QCOMPARE(p.words[2].sourceWordIds,before[2].sourceWordIds);

        p.words = before;
        p.words[0].text = p.words[0].originalText = "\\(H_1(E_{\\gamma})+H_i\\)";
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].htmlText(),"Hi(E7)");
    }

    void distinguishDottedIndicesFromDigitsAndBaselineLetters()
    {
        auto p = reading({word(1,1,{10,10,25,24},"\\(H_1\\)"),
                          word(1,2,{10,50,25,24},"Ki"),
                          word(1,3,{10,90,25,24},"H,"),
                          word(1,4,{10,130,25,20},"Hi")},{60,175});
        p.words[0].layoutBlock = true;
        p.words[1].scripts = {{1,1,{.76,.46,.24,.54},core::ScriptPosition::Subscript}};
        auto image = scan(p);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {10,50,90,130}) {
            ink.fillRect(10,y,17,20,Qt::black);
            if (y==10) ink.fillRect(29,y+11,6,13,Qt::black);
            else {
                const int bottom = y==130 ? y+20 : y+24;
                ink.fillRect(29,bottom-9,6,9,Qt::black);
                ink.fillRect(31,bottom-13,3,2,Qt::black);
            }
        }
        ink.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[2].htmlText(),"H<sub>i</sub>");
        QCOMPARE(p.words[3].htmlText(),"Hi");
    }

    void currencyRequiresMathematicalNeighborsAndRelationInk()
    {
        auto p = reading({word(1,1,{4,10,42,18},"H1(E)"),word(1,1,{50,12,15,13},"¥"),
                          word(1,1,{72,10,42,18},"H1(L)")},{120,40});
        auto image = scan(p);
        QVERIFY(processing::suspiciousRelation(p,1));
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].text,"¥");
        QPainter painter(&image);
        painter.fillRect(p.words[1].bounds,Qt::white);
        for (auto bar : {QRect(50,12,15,5),QRect(50,19,15,2),QRect(50,23,15,2)})
            painter.fillRect(bar,Qt::black);
        painter.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].text,"≅");
        p.words[1].text = p.words[1].originalText = "$";
        p.words[2].text = p.words[2].originalText = "100";
        QVERIFY(!processing::suspiciousRelation(p,1));
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[1].text,"$");
    }

    void negativePowerNeedsAnElevatedBar()
    {
        auto p = reading({word(1,1,{10,10,30,25},"p~1")},{80,50});
        p.words[0].scripts = {{2,1,{.8,0,.2,.4},core::ScriptPosition::Superscript}};
        auto image = scan(p);
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[0].htmlText(),"p~<sup>1</sup>");
        QPainter painter(&image);
        painter.fillRect(14,10,20,10,Qt::white);
        painter.fillRect(21,14,10,2,Qt::black);
        painter.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[0].htmlText(),"p<sup>−1</sup>");
    }

    void geometryChecksBeforeReplacingNativeText()
    {
        auto raw = reading({word(1,1,{4,20,36,20},"Before"), word(1,1,{50,20,61,24},"P2;-1"),
                            word(1,1,{122,20,45,20},"after")},{180,60});
        raw.imageRegions = {{"parent",{0,0,180,60},{},false,"mixed"}};
        auto image = scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter painter(&image);
        painter.fillRect(raw.words[1].bounds,Qt::white);
        for (QRect b : {QRect(50,20,16,20), QRect(68,31,9,13), QRect(79,35,6,9),
                        QRect(82,31,3,2), QRect(88,37,11,2), QRect(103,31,8,13)})
            painter.fillRect(b,Qt::black);
        painter.fillRect(90,18,3,3,Qt::black); // Ink on the adjacent line.
        painter.end();
        const auto crops = processing::inlineSymbolCrops(image,raw,{});
        QCOMPARE(crops.size(),1);
        const auto &crop = crops.front();
        QVERIFY(crop.shape.boundingRect().contains(90,19));
        QVERIFY(!crop.shape.contains(QPoint(90,19)));
        for (auto bad : {"P_{2i}", "P^{2i-1}", "P_{21-1}", "Q_{2i-1}", "P_{2i+1}"})
            QVERIFY(!processing::preferSymbolReading(crop,raw,word(1,1,{},bad)));
        ConcurrentState state;
        state.overlap = false;
        state.formulaText = "P_{2i-1}";
        core::ImageRegion mask;
        mask.setShape(crop.shape);
        state.expectedFormula = mask.crop(image);
        ConcurrentEngine formula(state,raw,true);
        const auto run = [&](const auto &regions) {
            return processing::recognizeSmartBlocks(image,{.language="rus"},regions,false,{},false,
                                                    &raw,nullptr,nullptr,&formula);
        };
        auto result = run(raw.imageRegions);
        QVERIFY(result);
        QCOMPARE(state.formulaCalls.load(),1);
        QCOMPARE(text(*result),(QStringList{"Before","\\(P_{2i-1}\\)","after"}));
        QCOMPARE(result->words[1].sourceWordIds,raw.words[1].sourceWordIds);
        QCOMPARE(result->imageRegions.size(),2);
        const auto &child = result->imageRegions.last();
        QVERIFY(core::containsFormula(raw.imageRegions.first(),child));
        QCOMPARE(child.shape(),crop.shape);
        auto repeated = run(result->imageRegions);
        QVERIFY(repeated);
        QCOMPARE(state.formulaCalls.load(),2);
        QCOMPARE(repeated->imageRegions.size(),2);
        QCOMPARE(repeated->imageRegions.last().id,child.id);
        QCOMPARE(text(*repeated),text(*result));
        state.confidence = 10;
        const auto weak = run(raw.imageRegions);
        QVERIFY(weak);
        QCOMPARE(text(*weak),text(raw));
        QCOMPARE(weak->imageRegions.size(),1);
        raw.words[1].reviewed = true;
        QVERIFY(processing::inlineSymbolCrops(image,raw,{}).isEmpty());
    }

    void pageScanKeepsBothSidesOfSumsAndNestedGroups()
    {
        const auto raw=reading({word(1,1,{4,15,30,16},"that"),word(1,1,{42,15,22,16},"xy"),
                                word(1,1,{70,17,12,12},"+"),word(1,1,{89,14,30,18},"{uv"),
                                word(1,1,{126,17,12,12},"+"),word(1,1,{145,14,40,18},"[a,b]}"),
                                word(1,1,{195,15,25,16},"and")},{230,48});
        const auto windows=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(windows.size(),1);
        for (int i=0;i<raw.words.size();++i)
            QCOMPARE(windows.first().contains(raw.words[i].bounds.center()),i>0 && i<6);
        const auto accepts=[&](const QString &latex) {
            return processing::plausiblePageFormula(raw.words,{1,2,3,4,5},word(1,1,{},latex));
        };
        QVERIFY(accepts("xy+\\left\\{u_{v}+[a,b]\\right\\}"));
        QVERIFY(!accepts("xy+\\{uv\\}"));
        QVERIFY(!accepts("xy+\\{uv+[a,b\\}"));
        QVERIFY(!accepts("xy+uv+[a,b]"));
        QVERIFY(!accepts("+\\{uv+[a,b]\\}"));

        ConcurrentState state;
        state.overlap=false;
        state.formulaText="xy+\\{uv+[a,b]\\}";
        ConcurrentEngine engine(state,{},true);
        const auto image=scan(raw);
        QVector<core::ImageRegion> blocks{{"paragraph",image.rect(),{},false,"text",true}};
        processing::reservePageFormulas(blocks,windows);
        QStringList warnings;
        const auto result=processing::recognizeSmartBlocks(image,{.language="eng"},blocks,false,{},true,&raw,
                                                          &warnings,nullptr,&engine);
        QVERIFY(result);
        QCOMPARE(state.formulaCalls.load(),1);
        QCOMPARE(text(*result),(QStringList{"that","\\("+state.formulaText+"\\)","and"}));
    }

    void pageScanKeepsSumAfterDamagedFunctionArgument()
    {
        auto raw=reading({word(1,1,{4,15,30,16},"that"),word(1,1,{42,14,68,18},"g(Lifte)"),
                          word(1,1,{118,18,14,7},"="),word(1,1,{140,14,39,18},"g(Li)"),
                          word(1,1,{185,17,12,12},"+"),word(1,1,{203,14,40,18},"g(L2)"),
                          word(1,1,{252,15,34,16},"which")},{300,48});
        raw.words[1].confidence=21;
        const auto windows=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(windows.size(),1);
        for (int i=0;i<raw.words.size();++i)
            QCOMPARE(windows.first().contains(raw.words[i].bounds.center()),i>0 && i<6);
    }

    void pageScanFindsPrintedPlusMissingFromText()
    {
        auto raw=reading({word(1,1,{4,15,30,16},"that"),word(1,1,{42,15,22,16},"xy"),
                          word(1,1,{90,15,22,16},"uv"),word(1,1,{120,15,25,16},"and")},{155,48});
        for (const int bar : {16,22}) {
            auto image=scan(raw);
            QPainter ink(&image);
            ink.fillRect(76,16,2,14,Qt::black);
            ink.fillRect(70,bar,14,2,Qt::black);
            ink.end();
            const auto windows=processing::pageFormulaWindows(image,raw.words);
            if (bar==16) {
                QVERIFY(windows.isEmpty());
                continue;
            }
            QCOMPARE(windows.size(),1);
            QVERIFY(windows.first().contains(QPoint(77,23)));
            for (int i=0;i<raw.words.size();++i)
                QCOMPARE(windows.first().contains(raw.words[i].bounds.center()),i==1 || i==2);
            raw.words[1].reviewed=true;
            QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        }
    }

    void pageScanReservesOneExpressionBeforeText()
    {
        const auto raw=reading({word(1,1,{5,12,24,16},"the"),word(1,1,{40,12,46,16},"H1(E)"),
                                word(1,1,{93,16,12,6},"="),word(1,1,{112,12,46,16},"H2(X)"),
                                word(1,1,{170,12,30,16},"and")},{212,48});
        const auto image=scan(raw);
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        const auto &shape=windows.first();
        for (int i=0;i<raw.words.size();++i)
            QCOMPARE(shape.contains(raw.words[i].bounds.center()),i>0 && i<4);
        // The document pipeline obtains one full-page baseline, after
        // dispatching any already known equations, then scans it in place.
        for (bool protect : {false,true}) {
            ConcurrentState state;
            state.overlap=false;
            ConcurrentEngine native(state,raw,false);
            const QRegion mask=protect ? QRegion(raw.words[1].bounds) : QRegion{};
            const QVector<core::ImageRegion> blocks{{"paragraph",image.rect(),{},false,"text",true}};
            auto result=processing::recognizeSmartBlocks(image,{.language="eng"},blocks,true,{},true,
                nullptr,nullptr,&native,nullptr,false,false,nullptr,&mask);
            QVERIFY(result);
            QCOMPARE(state.started.load(),1);
            QCOMPARE(std::ranges::count_if(result->imageRegions,processing::isScannedFormula),protect ? 0 : 1);
        }
        for (const bool nested : {false,true}) {
            QVector<core::ImageRegion> blocks;
            if (nested) blocks.append({"paragraph",image.rect(),{},false,"text",true});
            processing::reservePageFormulas(blocks,windows);
            processing::reservePageFormulas(blocks,windows);
            QCOMPARE(blocks.size(),nested ? 2 : 1);
            QCOMPARE(blocks.last().content,"math");
            QCOMPARE(core::nestedFormula(blocks.last(),blocks),nested);
            if (nested) QCOMPARE(blocks.first().content,"mixed");
            const auto split=processing::recognizeSmartBlocks(image,{.language="eng"},blocks,true,{},true,&raw);
            QVERIFY(split);
            QCOMPARE(std::ranges::count(split->imageRegions,QString("math"),&core::ImageRegion::content),1);
            for (int i : {0,4})
                QVERIFY(std::ranges::any_of(split->imageRegions,[&](const auto &region) {
                    return region.content!="math" && region.shape().contains(raw.words[i].bounds.center());
                }));
            ConcurrentState state;
            state.overlap=false;
            state.formulaText="H_{1}(E)=H_{2}(X)";
            ConcurrentEngine engine(state,{},true);
            QStringList warnings;
            const auto run=[&] {
                return processing::recognizeSmartBlocks(image,{.language="eng"},blocks,false,{},true,&raw,
                                                         &warnings,nullptr,&engine);
            };
            const auto result=run();
            QVERIFY(result);
            QCOMPARE(state.formulaCalls.load(),1);
            QCOMPARE(text(*result),(QStringList{"the","\\("+state.formulaText+"\\)","and"}));
            state.failFormula=true;
            const auto fallback=run();
            QVERIFY(fallback);
            QVERIFY(!warnings.isEmpty());
            QCOMPARE(text(*fallback),text(raw));
        }
    }

    void pageScanMeasuresDisplacementAndMissingOperators()
    {
        auto raw=reading({word(1,1,{4,12,35,16},"from"),word(1,1,{50,12,21,20},"Hi"),
                          word(1,1,{85,12,22,16},"the"),word(1,1,{120,12,31,16},"next"),
                          word(1,2,{30,56,10,16},"x"),word(1,2,{66,56,10,16},"y"),
                          word(1,3,{30,96,20,16},"x1"),word(1,3,{78,96,20,16},"x9")},{160,130});
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(raw.words[1].bounds,Qt::white);
        ink.fillRect(50,12,13,16,Qt::black);
        ink.fillRect(65,22,6,10,Qt::black);
        for (int y : {61,66}) ink.fillRect(46,y,14,2,Qt::black);
        for (int x : {56,63,70}) ink.fillRect(x,108,2,2,Qt::black);
        ink.end();
        auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),3);
        QVERIFY(windows[0].contains(QPoint(69,31)));
        QVERIFY(windows[1].contains(QPoint(50,62)));
        QVERIFY(windows[2].contains(QPoint(63,108)));
        const auto onlyLetters=processing::pageFormulaWindows(image,raw.words.mid(4,2));
        QCOMPARE(onlyLetters.size(),1);
        raw.words[1].reviewed=true;
        QCOMPARE(processing::pageFormulaWindows(image,raw.words).size(),2);
        std::stop_source cancelled;
        cancelled.request_stop();
        QVERIFY(processing::pageFormulaWindows(image,raw.words,cancelled.get_token()).isEmpty());
    }

    void pageScanFindsDetachedScriptsAndAvoidsBaselineLetters()
    {
        const auto raw=reading({word(1,1,{5,20,30,16},"with"),word(1,1,{46,20,12,16},"x"),
                                word(1,1,{60,14,7,10},"2"),word(1,1,{82,20,25,16},"and"),
                                word(1,1,{115,20,12,16},"H"),word(1,1,{145,20,30,16},"plus"),
                                word(1,1,{189,20,12,16},"A"),word(1,1,{203,20,9,16},"B")},{230,60});
        // The text reader returned the exponent separately and missed
        // the lower glyph after H altogether.
        const auto image=scan(raw,{129,30,6,10});
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),2);
        QVERIFY(windows[0].contains(QPoint(64,14)));
        QVERIFY(windows[1].contains(QPoint(132,39)));
        QVERIFY(processing::plausiblePageFormula(raw.words,{4},word(1,1,{},"H_{1}")));
        QVERIFY(!processing::plausiblePageFormula(raw.words,{4},word(1,1,{},"A_{1}")));
    }

    void pageScanKeepsProseJoinedToAVariable()
    {
        auto raw=reading({word(1,1,{8,18,40,22},"forx"),word(1,1,{54,21,32,19},">0,"),
                          word(1,1,{98,18,48,22},"then")},{160,62});
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(raw.words[0].bounds,Qt::white);
        for (int x : {8,16,25}) ink.fillRect(x,18,6,22,Qt::black);
        ink.fillRect(36,24,12,16,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(!windows[0].contains(QPoint(30,31)));
        QVERIFY(windows[0].contains(QPoint(44,31)));
        QVERIFY(windows[0].contains(raw.words[1].bounds.center()));
        QVector<core::ImageRegion> blocks;
        processing::reservePageFormulas(blocks,windows);
        ConcurrentState state;
        state.overlap=false;
        ConcurrentEngine engine(state,{},true);
        const auto run=[&] {
            return processing::recognizeSmartBlocks(image,{.language="eng"},blocks,false,{},true,&raw,
                                                    nullptr,nullptr,&engine);
        };
        state.formulaText="x>0,";
        const auto accepted=run();
        QVERIFY(accepted);
        QCOMPARE(text(*accepted),(QStringList{"for","\\(x>0,\\)","then"}));
        QCOMPARE(accepted->words[0].bounds,QRect(8,18,23,22));
        state.formulaText="z>0,";
        const auto changed=run();
        QVERIFY(changed);
        QCOMPARE(text(*changed),text(raw));
        state.failFormula=true;
        const auto failed=run();
        QVERIFY(failed);
        QCOMPARE(text(*failed),text(raw));
        raw.words[0].reviewed=true;
        QVERIFY(!processing::attachedProse(image.convertToFormat(QImage::Format_Grayscale8),raw.words[0]));
    }

    void pageScanMergesTouchingWindowsAcrossOcrBlocks()
    {
        const auto raw=reading({word(1,1,{8,12,25,16},"F(x)"),word(2,1,{35,12,25,16},"G(t)"),
                                word(3,1,{62,12,25,16},"H(y)"),word(4,1,{35,30,25,16},"W(y)")},
                               {100,60});
        const auto windows=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(windows.size(),2);
        for (int i=0;i<3;++i) QVERIFY(windows[0].contains(raw.words[i].bounds.center()));
        QVERIFY(!windows[0].intersects(windows[1]));
        QVERIFY(windows[1].contains(raw.words[3].bounds.center()));
    }

    void pageScanIgnoresOrdinaryNumberedLabels()
    {
        const auto raw=reading({word(1,1,{8,12,60,16},"ISO9001"),word(1,1,{75,12,23,16},"3D"),
                                word(1,1,{107,12,36,16},"v1.2")},{160,48});
        QVERIFY(processing::pageFormulaWindows(scan(raw),raw.words).isEmpty());
    }

    void pageScanKeepsOverlappingIndexedPairSeparateFromCondition()
    {
        auto raw=reading({word(1,1,{8,12,53,16},"pairs"),word(1,1,{70,9,29,23},"($3"),
                          word(1,1,{108,20,15,2},"—"),word(1,1,{133,9,86,23},"intA’,"),
                          word(1,1,{199,9,26,23},"Li"),word(1,1,{231,20,15,2},"—"),
                          word(1,1,{254,9,57,23},"intA!)"),word(1,1,{327,9,14,23},"(i"),
                          word(1,1,{348,17,14,7},"="),word(1,1,{369,9,34,23},"1,2)"),
                          word(1,1,{414,12,23,16},"by"),word(1,1,{445,12,60,16},"pasting")},
                         {530,48});
        const auto image=scan(raw);
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),2);
        for (int i=0;i<raw.words.size();++i) {
            const auto center=raw.words[i].bounds.center();
            QCOMPARE(windows[0].contains(center),i>=1 && i<=6);
            QCOMPARE(windows[1].contains(center),i>=7 && i<=9);
        }
        raw.words[3].reviewed=true;
        for (const auto &window : processing::pageFormulaWindows(image,raw.words))
            QVERIFY(!window.intersects(raw.words[3].bounds));
    }

    void pageScanPreservesPrimesAndStars()
    {
        const auto accepts=[](const QString &source,const QString &latex) {
            return processing::plausiblePageFormula({word(1,1,{},source)},{0},word(1,1,{},latex));
        };
        QVERIFY(accepts("L’","L'"));
        QVERIFY(accepts("M′′,","M'',"));
        QVERIFY(accepts("L'",R"(L^{\prime})"));
        QVERIFY(accepts("K*.",R"(K^{\ast}.)"));
        QVERIFY(!accepts("L’","L^{t}"));
        QVERIFY(!accepts("L′′","L'"));
        QVERIFY(!accepts("K*","K^{x}"));
        QVERIFY(!accepts("K*,",R"(K^{\ast})"));
        QVERIFY(!accepts("K*.",R"(X^{\ast}.)"));
    }

    void pageScanRejectsIncompleteRelations()
    {
        const QVector<core::OcrWord> words{word(1,1,{},"ZF1"),word(1,1,{},"="),word(1,1,{},"ZF2")};
        const auto accepts=[&](const QString &latex) {
            return processing::plausiblePageFormula(words,{0,1,2},word(1,1,{},latex));
        };
        QVERIFY(accepts("ZF_{1}=ZF_{2}"));
        QVERIFY(accepts("\\mathbb{Z}F_{1}\\cong \\mathbb{Z}F_{2}"));
        QVERIFY(!accepts("ZF_{1}"));
        QVERIFY(!accepts("ZF_{1}="));
        QVERIFY(!accepts("\\angle F_{1}\\to\\angle F_{2}"));
    }

    void pageScanGrowsListsAndHonorsBoundaries()
    {
        const auto raw=reading({word(1,1,{8,12,21,16},"x1,"),word(1,1,{35,12,21,16},"x2,"),
                                word(1,1,{62,22,16,4},"..."),word(1,1,{84,12,20,16},"x9"),
                                word(1,1,{175,12,42,16},"F(x)"),word(1,1,{225,12,33,16},"then"),
                                word(1,2,{8,60,27,16},"(See"),word(1,2,{42,60,55,16},"[Birman"),
                                word(1,2,{104,60,50,16},"1974])"),word(1,2,{163,60,20,16},"..."),
                                word(1,2,{196,60,21,16},"A:"),word(1,2,{225,60,36,16},"i.e.,")},{265,90});
        const auto windows=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(windows.size(),2);
        QVERIFY(windows.first().contains(QPoint(10,15)));
        QVERIFY(windows.first().contains(QPoint(96,15)));
        QVERIFY(!windows.first().intersects(windows.last()));
        for (auto block : QVector<core::ImageRegion>{{"manual",{0,0,265,90},{},false,"text"},
                {"pic",{0,0,265,90},{},true,"picture",true},{"table",{0,0,265,90},{},false,"text",true,"table"}}) {
            QVector<core::ImageRegion> regions{block};
            processing::reservePageFormulas(regions,windows);
            QCOMPARE(regions.size(),1);
            QCOMPARE(regions.first().content,block.content);
        }
        core::OcrDocument project;
        project.pages.append(raw);
        QVERIFY(!processing::hasMathContent(project));
        project.pages.first().imageRegions.append({"mark",{0,0,265,90},{},false,"mixed"});
        QVERIFY(processing::hasMathContent(project));
    }

    void nativeCallBecomesOneEditableFormula()
    {
        auto raw=reading({word(1,1,{6,15,28,16},"the"),word(1,1,{43,12,72,21},"H1(E7,"),
                          word(1,1,{121,12,54,21},"p(b)),"),
                          word(1,1,{185,15,39,16},"acts")},{235,50});
        raw.imageRegions={{"parent",{0,0,235,50},{},false,"mixed"}};
        const auto image=scan(raw);
        ConcurrentState state;
        state.overlap=false;
        state.formulaText="H_{1}(E_{\\gamma},p(b))";
        ConcurrentEngine engine(state,{},true);
        const auto run=[&] {
            return processing::recognizeSmartBlocks(image,{.language="eng"},raw.imageRegions,false,{},false,
                                                    &raw,nullptr,nullptr,&engine);
        };
        auto result=run();
        QVERIFY(result);
        QCOMPARE(state.formulaCalls.load(),2);
        QCOMPARE(text(*result),(QStringList{"the","\\("+state.formulaText+"\\),","acts"}));
        QCOMPARE(result->words[1].sourceWordIds,raw.words[1].sourceWordIds+raw.words[2].sourceWordIds);
        QCOMPARE(result->imageRegions.size(),2);
        QVERIFY(core::nestedFormula(result->imageRegions.last(),result->imageRegions));
        for (const auto &bad : QStringList{"H_{1}(E)","x=1","H_{1}(X,p(b))","H_{2}(E_{\\gamma},p(b))",
                                           "H_{1}(E_{\\gamma},z(b))","\\text{H1(E7,p(b))}"}) {
            state.formulaText=bad;
            result=run();
            QVERIFY(result);
            QCOMPARE(text(*result),text(raw));
        }
        raw.words[2].reviewed=true;
        QVERIFY(processing::inlinePatternCrops(image.convertToFormat(QImage::Format_Grayscale8),raw,{}).isEmpty());
        raw.words[2].reviewed=false;
        raw.imageRegions[0].content="text";
        result=run();
        QVERIFY(result);
        QCOMPARE(result->imageRegions.size(),1);
    }

    void laterPageResolvesAmbiguousFormulaWithoutAnotherOcrCall_data()
    {
        QTest::addColumn<bool>("split");
        QTest::newRow("one word") << false;
        QTest::newRow("split arguments") << true;
    }

    void laterPageResolvesAmbiguousFormulaWithoutAnotherOcrCall()
    {
        QFETCH(bool,split);
        const auto start=word(1,1,{5,12,25,16},"in"), end=word(1,1,{110,12,32,16},"and");
        auto raw=split ? reading({start,word(1,1,{40,10,36,20},"H,("),
                                 word(1,1,{78,10,22,20},"E)"),end},{150,45})
                       : reading({start,word(1,1,{40,10,60,20},"H,(E)"),end},{150,45});
        raw.imageRegions={{"parent",{0,0,150,45},{},false,"mixed"}};
        auto image=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&image);
        ink.fillRect(raw.words[1].bounds,Qt::white);
        ink.fillRect(40,10,15,16,Qt::black);
        ink.fillRect(57,20,6,10,Qt::black);
        ink.fillRect(66,10,34,16,Qt::black);
        ink.end();
        ConcurrentState state;
        state.overlap=false;
        state.formulaText="H_{2}(E)";
        state.secondFormulaText="H_{1}(E)";
        ConcurrentEngine engine(state,{},true);
        processing::BookSubscripts book;
        auto result=processing::recognizeSmartBlocks(image,{.language="eng"},raw.imageRegions,false,{},false,
                                                    &raw,nullptr,nullptr,&engine,false,false,&book);
        QVERIFY(result);
        QCOMPARE(state.formulaCalls.load(),2);
        QCOMPARE(book.pending.size(),1);
        QVERIFY(book.examples.isEmpty());
        QCOMPARE(text(*result),text(raw));
        auto reference=reading({word(1,1,{40,10,23,20},"\\(H_{1}\\)")},image.size());
        reference.number=2;
        reference.words.first().layoutBlock=true;
        processing::refinePageSymbols(reference,image,{},&book);
        QCOMPARE(book.examples.size(),1);
        auto edited=*result;
        edited.words[split ? 2 : 1].reviewed=true;
        QVERIFY(!processing::revisitInlinePatterns(edited,image,book,false));
        auto unicode=*result;
        QVERIFY(processing::revisitInlinePatterns(unicode,image,book,true));
        QCOMPARE(unicode.words[1].text,"H₁(E)");
        QCOMPARE(unicode.words[1].latexText,"\\(H_{1}(E)\\)");
        QVERIFY(processing::revisitInlinePatterns(*result,image,book,false));
        QCOMPARE(text(*result),(QStringList{"in","\\(H_{1}(E)\\)","and"}));
        QCOMPARE(result->imageRegions.size(),2);
        QVERIFY(!processing::revisitInlinePatterns(*result,image,book,false));
        QCOMPARE(state.formulaCalls.load(),2);
    }

    void partialFormulaRetriesWithSplitFunctionArguments()
    {
        class RetryEngine : public processing::IOcrEngine {
        public:
            QString retry="\\mathrm{Link}(x_{2}^{+},x_{1}^{-})=v_{21}";
            int calls=0;
            QString id() const override { return "retry"; }
            processing::EngineCapabilities capabilities() const override { return {}; }
            std::expected<core::RecognitionResult, processing::OcrError> recognizeResult(
                const QImage &image, const processing::OcrOptions &, std::stop_token) override
            {
                ++calls;
                const auto t=image.width()<90 ? QStringLiteral("=v_{21}") : retry;
                if (t.isEmpty()) return std::unexpected(processing::OcrError{"Retry failed"});
                return processing::recognitionFromPage(reading({word(1,1,image.rect(),t)},image.size()));
            }
        } engine;
        auto raw=reading({word(1,1,{4,15,37,15},"that"),word(1,1,{50,10,75,25},"Link(z},"),
                          word(1,1,{128,13,35,20},"27)"),word(1,1,{175,18,46,15},"=v21"),
                          word(1,1,{233,15,21,15},"on"),word(1,1,{264,15,33,15},"the")},{310,60});
        raw.imageRegions={{"parent",{0,0,310,60},{},false,"mixed"},
                          {"child",{174,17,48,17},{},false,"math",true,"inline_formula"}};
        const auto image=scan(raw);
        const auto run=[&] {
            engine.calls=0;
            QStringList warnings;
            return processing::recognizeSmartBlocks(image,{.language="eng"},raw.imageRegions,false,{},false,
                                                     &raw,&warnings,nullptr,&engine);
        };
        auto result=run();
        QVERIFY(result);
        QCOMPARE(engine.calls,2);
        QCOMPARE(text(*result),(QStringList{"that","\\("+engine.retry+"\\)","on","the"}));
        QCOMPARE(result->words[1].sourceWordIds,raw.words[1].sourceWordIds+raw.words[2].sourceWordIds+raw.words[3].sourceWordIds);
        QCOMPARE(result->imageRegions.size(),2);
        QCOMPARE(result->imageRegions[1].id,"child");
        QVERIFY(result->imageRegions[1].shape().contains(raw.words[1].bounds.center()));
        QVERIFY(!result->imageRegions[1].shape().intersects(raw.words[4].bounds));
        for (const auto &invalid : QStringList{"","x=1","\\mathrm{Link}(x,y)=v","=v_{21}"}) {
            engine.retry=invalid;
            result=run();
            QVERIFY(result);
            QCOMPARE(text(*result),(QStringList{"that","Link(z},","27)","\\(=v_{21}\\)","on","the"}));
            QCOMPARE(result->imageRegions[1].shape(),raw.imageRegions[1].shape());
        }
        raw.words[1].reviewed=true;
        QVERIFY(run());
        QCOMPARE(engine.calls,1);
        raw.words[1].reviewed=false;
        raw.imageRegions[1].autoDetected=false;
        QVERIFY(run());
        QCOMPARE(engine.calls,1);
    }

    void formulaContextStopsAtProseGuttersAndOtherLines()
    {
        auto p=reading({word(1,1,{5,12,24,16},"by"),word(1,1,{36,10,55,20},"\\(f(x)=\\)"),
                        word(1,1,{101,16,24,16},"v2,"),word(1,1,{130,12,25,15},"on")},{210,65});
        p.words[1].layoutBlock=true;
        p.imageRegions={{"parent",{0,0,210,65},{},false,"mixed"}};
        const auto crops=[&] {
            return processing::inlineSymbolCrops(scan(p).convertToFormat(QImage::Format_Grayscale8),p,{});
        };
        const auto proposal=crops();
        QCOMPARE(proposal.size(),1);
        QCOMPARE(proposal[0].words,(QVector<int>{1,2}));
        QCOMPARE(proposal[0].symbol.suffix,",");
        QVERIFY(processing::preferSymbolReading(proposal[0],p,word(1,1,{},"f(x)=v_{2}")));
        QVERIFY(!processing::preferSymbolReading(proposal[0],p,word(1,1,{},"f(x)=")));
        p.words[2].line=2;
        QVERIFY(crops().isEmpty());
        p.words[2].line=1;
        p.words[2].bounds.moveLeft(175);
        QVERIFY(crops().isEmpty());
        p.words[2].bounds.moveLeft(101);
        p.words[2].text=p.words[2].originalText="and";
        QVERIFY(crops().isEmpty());
        p.words[2].text=p.words[2].originalText="v2";
        p.imageRegions.append({"picture",p.words[2].bounds,{},true,"picture"});
        QVERIFY(crops().isEmpty());
    }

    void partialSumExtendsToMatchingDelimitersOnBothSides()
    {
        auto p=reading({word(1,1,{4,15,30,16},"that"),word(1,1,{42,14,30,18},"[ab"),
                        word(1,1,{78,17,12,12},"+"),word(1,1,{97,12,22,20},"\\(x_{1}\\)"),
                        word(1,1,{125,17,12,12},"+"),word(1,1,{144,14,36,18},"(y"),
                        word(1,1,{186,17,12,12},"+"),word(1,1,{205,14,26,18},"z)],"),
                        word(1,1,{240,15,25,16},"and")},{280,48});
        p.words[3].layoutBlock=true;
        p.imageRegions={{"parent",{0,0,280,48},{},false,"mixed"},
                        {"child",{96,11,24,22},{},false,"math",true,"inline_formula"}};
        const auto gray=scan(p).convertToFormat(QImage::Format_Grayscale8);
        const auto proposals=processing::inlineSymbolCrops(gray,p,{});
        QCOMPARE(proposals.size(),1);
        const auto &crop=proposals.first();
        QCOMPARE(crop.words,(QVector<int>{1,2,3,4,5,6,7}));
        QCOMPARE(crop.symbol.suffix,",");
        const auto accepts=[&](QString text) {
            return processing::preferSymbolReading(crop,p,word(1,1,{},text));
        };
        QVERIFY(accepts("[ab+x_{1}+(y+z)]"));
        QVERIFY(!accepts("ab+x_{1}+(y+z)"));
        QVERIFY(!accepts("[ab+x_{1}(y+z)]"));
        QVERIFY(!accepts("[ab+x_{1}+(y+z]"));
        p.words[1].reviewed=true;
        for (const auto &other : processing::inlineSymbolCrops(gray,p,{}))
            QVERIFY(!other.shape.intersects(p.words[1].bounds));
    }

    void equalityIncludesBothTermsAndStopsBeforeProse()
    {
        for (bool left : {false,true}) {
            auto p=reading({word(1,1,{4,15,30,16},"that"),word(1,1,{42,12,24,20},"x1"),
                            word(1,1,{74,19,12,6},"="),word(1,1,{94,15,14,16},"y"),
                            word(1,1,{115,17,12,12},"+"),word(1,1,{134,15,14,16},"z"),
                            word(1,1,{157,15,29,16},"and")},{200,48});
            if (left) {
                p.words[1].bounds={42,15,14,16};
                p.words[2].bounds={63,17,12,12};
                p.words[3].bounds={82,15,14,16};
                p.words[4].bounds={104,19,12,6};
                p.words[5].bounds={124,12,24,20};
                for (int i=1;i<=5;++i) p.words[i].text=p.words[i].originalText=QStringList{"y","+","z","=","x1"}[i-1];
            }
            auto &seed=p.words[left ? 5 : 1];
            seed.layoutBlock=true;
            seed.text=seed.originalText="\\(x_{1}\\)";
            p.imageRegions={{"parent",{0,0,200,48},{},false,"mixed"}};
            const auto gray=scan(p).convertToFormat(QImage::Format_Grayscale8);
            const auto proposals=processing::inlineSymbolCrops(gray,p,{});
            QCOMPARE(proposals.size(),1);
            const auto &crop=proposals.first();
            QCOMPARE(crop.words,(QVector<int>{1,2,3,4,5}));
            const auto accepts=[&](QString text) {
                return processing::preferSymbolReading(crop,p,word(1,1,{},text));
            };
            QVERIFY(accepts(left ? "y+z=x_{1}" : "x_{1}=y+z"));
            QVERIFY(!accepts(left ? "y=x_{1}" : "x_{1}=y"));
            QVERIFY(!accepts(left ? "y+z=t_{1}" : "t_{1}=y+z"));
            QVERIFY(!accepts(left ? "x_{1}=y+z" : "y+z=x_{1}"));
            QVERIFY(!accepts(left ? "y-z=x_{1}" : "x_{1}=y-z"));
        }
    }

    void equalityPreservesSetDelimitersAndStopsAtNextEquation()
    {
        auto p=reading({word(1,1,{5,12,24,16},"TH"),word(1,1,{36,10,75,20},"\\(=\\{x\\in H\\}\\)"),
                        word(1,1,{118,12,26,16},"y=2")},{160,50});
        p.words[1].layoutBlock=true;
        p.imageRegions={{"parent",{0,0,160,50},{},false,"mixed"}};
        const auto crops=processing::inlineSymbolCrops(scan(p).convertToFormat(QImage::Format_Grayscale8),p,{});
        QCOMPARE(crops.size(),1);
        QCOMPARE(crops[0].words,(QVector<int>{0,1}));
        QVERIFY(processing::preferSymbolReading(crops[0],p,word(1,1,{},"T H=\\{x\\in H\\}")));
        QVERIFY(!processing::preferSymbolReading(crops[0],p,word(1,1,{},"T H=\\{x\\in H")));
    }

    void equalityBridgesNativeScriptToGroupedOrNamedOperand()
    {
        auto p=reading({word(1,1,{5,12,23,20},"x1"),word(1,1,{36,17,12,6},"="),
                        word(1,1,{55,11,45,21},"(a,b)"),word(1,1,{108,15,24,15},"on")},{150,50});
        p.words[0].scripts={{1,1,{.7,.5,.3,.5},core::ScriptPosition::Subscript}};
        p.imageRegions={{"parent",{0,0,150,50},{},false,"mixed"}};
        const auto crops=[&] {
            return processing::inlineSymbolCrops(scan(p).convertToFormat(QImage::Format_Grayscale8),p,{});
        };
        auto result=crops();
        QCOMPARE(result.size(),1);
        QCOMPARE(result[0].words,(QVector<int>{0,1,2}));
        QVERIFY(processing::preferSymbolReading(result[0],p,word(1,1,{},"x_{1}=(a,b)")));
        QVERIFY(!processing::preferSymbolReading(result[0],p,word(1,1,{},"x^{1}=(a,b)")));
        p.words[2].text=p.words[2].originalText="rankH";
        result=crops();
        QCOMPARE(result.size(),1);
        QVERIFY(processing::preferSymbolReading(result[0],p,word(1,1,{},"x_{1}=\\mathrm{rank}\\,H")));
        QVERIFY(!processing::preferSymbolReading(result[0],p,word(1,1,{},"x_{1}=\\operatorname{ran}k H")));
        p.words[2].reviewed=true;
        QVERIFY(crops().isEmpty());
        p.words[2].reviewed=false;
        p.words[2].text=p.words[2].originalText="the";
        p.words[3].text=p.words[3].originalText="(2)";
        QVERIFY(crops().isEmpty());
    }

    void implicitProductRequiresATightScriptedNeighbor()
    {
        auto p=reading({word(1,1,{5,12,23,20},"\\(w_{i}\\)"),
                        word(1,1,{31,12,22,20},"x2"),word(1,1,{62,15,28,15},"and")},{150,50});
        p.words[0].layoutBlock=true;
        p.words[1].scripts={{1,1,{.7,.5,.3,.5},core::ScriptPosition::Subscript}};
        p.imageRegions={{"parent",{0,0,150,50},{},false,"mixed"}};
        const auto crops=[&] {
            return processing::inlineSymbolCrops(scan(p).convertToFormat(QImage::Format_Grayscale8),p,{});
        };
        const auto proposal=crops();
        QCOMPARE(proposal.size(),1);
        QCOMPARE(proposal[0].words,(QVector<int>{0,1}));
        QVERIFY(processing::preferSymbolReading(proposal[0],p,word(1,1,{},"w_{i}x_{2}")));
        QVERIFY(!processing::preferSymbolReading(proposal[0],p,word(1,1,{},"w_{i}x2")));
        p.words[1].bounds.moveLeft(36);
        QVERIFY(crops().isEmpty());
    }

    void repeatedMinusNeedsInkAboveTheIndexedResult()
    {
        const QString formula="\\(g(x^{-})=v_{21}^{-},\\)";
        auto p=reading({word(1,1,{4,5,109,26},formula),word(1,2,{4,45,109,26},formula),
                        word(1,3,{4,85,109,26},formula)},{130,120});
        p.words[2].reviewed=true;
        auto image=scan(p);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (auto &w : p.words) {
            w.layoutBlock=true;
            const int y=w.bounds.top();
            ink.fillRect(4,y,45,22,Qt::black);
            ink.fillRect(60,y+11,14,2,Qt::black);
            ink.fillRect(60,y+16,14,2,Qt::black);
            ink.fillRect(82,y+9,11,11,Qt::black);
            ink.fillRect(95,y+12,14,11,Qt::black);
            if (w.line==2) ink.fillRect(96,y+5,10,2,Qt::black);
        }
        ink.end();
        processing::refinePageSymbols(p,image);
        QCOMPARE(p.words[0].text,"\\(g(x^{-})=v_{21},\\)");
        QCOMPARE(p.words[1].text,formula);
        QCOMPARE(p.words[2].text,formula);
    }

    void relationChainRequiresBothRaisedOperands()
    {
        auto raw = reading({word(1,1,{2,20,36,20},"Before"),word(1,1,{48,20,10,20},"b"),
                            word(1,1,{65,21,14,18},"C"),word(1,1,{87,15,22,25},"I3"),
                            word(1,1,{118,21,14,18},"C"),word(1,1,{139,15,28,25},"R"),
                            word(1,1,{180,20,44,20},"after")},{230,60});
        raw.imageRegions = {{"parent",{0,0,230,60},{},false,"mixed"}};
        auto image = scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter painter(&image);
        for (int i : {3,5}) {
            const auto box = raw.words[i].bounds;
            painter.fillRect(box, Qt::white);
            painter.fillRect(box.x(),20,box.width()-11,20,Qt::black);
            painter.fillRect(box.right()-8,15,9,13,Qt::black);
        }
        painter.end();
        const auto crops = processing::inlineSymbolCrops(image,raw,{});
        QCOMPARE(crops.size(),1);
        const auto &crop = crops.front();
        QCOMPARE(crop.words,(QVector<int>{1,2,3,4,5}));
        QVERIFY(processing::preferSymbolReading(crop,raw,word(1,1,{},"b\\subset I^{3}\\subset\\mathbf{R}^{3}")));
        QVERIFY(!processing::preferSymbolReading(crop,raw,word(1,1,{},"b\\subset I^{3}\\subset R")));
        QVERIFY(!processing::preferSymbolReading(crop,raw,word(1,1,{},"b\\subset I^{3}\\subset R_{3}")));
    }

    void detachedAccentKeepsSentencePunctuation()
    {
        auto raw = reading({word(1,1,{4,20,36,20},"Before"),word(1,1,{50,20,18,20},"6."),
                            word(1,1,{78,20,40,20},"after")},{130,60});
        raw.imageRegions = {{"parent",{0,0,130,60},{},false,"mixed"}};
        auto image = scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter painter(&image);
        painter.fillRect(62,20,6,20,Qt::white);
        painter.fillRect(52,13,8,4,Qt::black);
        painter.fillRect(64,36,4,4,Qt::black);
        painter.end();
        const auto crops = processing::inlineSymbolCrops(image,raw,{});
        QCOMPARE(crops.size(),1);
        const auto &crop = crops.first();
        QVERIFY(crop.shape.contains(QPoint(54,14)));
        QVERIFY(!crop.shape.contains(QPoint(65,36)));
        QCOMPARE(crop.symbol.suffix,".");
        QVERIFY(processing::preferSymbolReading(crop,raw,word(1,1,{},"\\hat{b}")));
        QVERIFY(!processing::preferSymbolReading(crop,raw,word(1,1,{},"b")));
        raw.imageRegions[0].content = "text";
        QVERIFY(processing::inlineSymbolCrops(image,raw,{}).isEmpty());
    }

    void duplicateFormulaRowIsNeverDispatchedTwice()
    {
        // A second detected row extends one blank pixel past a multiline block.
        const QRect big(12,9,180,69), small(48,54,80,25);
        auto raw = reading({word(1,1,{30,14,100,24},"a=b"),
                            word(1,2,{54,59,68,14},"(k=0,1)")},{230,100});
        const auto image = scan(raw);
        for (bool reverse : {true,false}) for (bool parallel : {true,false}) {
            QVector<core::ImageRegion> blocks{{"whole",big,{},false,"math",true,"display_formula"},
                {"row",small,{},false,"math",true,"display_formula"}};
            if (reverse) std::reverse(blocks.begin(),blocks.end());
            ConcurrentState state;
            state.overlap = false;
            state.expectedFormula = image.copy(big);
            ConcurrentEngine engine(state,raw,true);
            auto result = processing::recognizeSmartBlocks(image,{.language="rus"},blocks,false,{},false,
                &raw,nullptr,nullptr,&engine,false,parallel);
            QVERIFY(result);
            QCOMPARE(state.formulaCalls.load(),1);
            QCOMPARE(text(*result),QStringList{"x=1"});
            QCOMPARE(result->imageRegions.size(),2);
        }
    }

    void differentInkInOverlappingOutlinesIsKept()
    {
        const QRect big(12,9,180,69), small(48,54,80,22);
        auto raw = reading({word(1,1,{30,14,100,24},"a=b"),
                            word(1,2,{54,59,68,14},"k=0")},{230,100});
        const auto image = scan(raw);
        QVector<core::ImageRegion> blocks{{"whole",big,{},false,"math",true,"display_formula"},
            {"row",small,{},false,"math",true,"display_formula"}};
        blocks[0].setShape(QRegion(big)-small);
        ConcurrentState state;
        state.overlap = false;
        ConcurrentEngine engine(state,raw,true);
        auto result = processing::recognizeSmartBlocks(image,{.language="rus"},blocks,false,{},false,
            &raw,nullptr,nullptr,&engine,false,true);
        QVERIFY(result);
        QCOMPARE(state.formulaCalls.load(),2);
        QCOMPARE(result->words.size(),2);
    }

    void conflictingMasksKeepUnrelatedFormulasInBatches()
    {
        const QRect big(12,9,180,69), small(48,54,80,22), next(20,88,90,25);
        auto raw=reading({word(1,1,{30,14,100,24},"a=b"), word(1,2,{54,59,68,14},"k=0"),
                          word(1,3,{30,91,60,17},"x=2")},{230,125});
        QVector<core::ImageRegion> blocks{{"whole",big,{},false,"math",true,"display_formula"},
            {"row",small,{},false,"math",true,"display_formula"},
            {"next",next,{},false,"math",true,"display_formula"}};
        blocks[0].setShape(QRegion(big)-small);
        ConcurrentState state;
        state.overlap=false;
        ConcurrentEngine engine(state,raw,true);
        processing::OcrOptions options{.language="rus"};
        QList<int> batches;
        options.progress=[&](const QString &stage,int done,int total) {
            if (stage=="Recognizing formulas" && !done) batches.append(total);
        };
        auto result=processing::recognizeSmartBlocks(scan(raw),options,blocks,false,{},false,
            &raw,nullptr,nullptr,&engine,false,true);
        QVERIFY(result);
        QCOMPARE(result->words.size(),3);
        QCOMPARE(batches,QList<int>({1,2}));
    }

    void numeratorAndDamagedTailStayInReadingOrder()
    {
        // Geometry of the two problematic inline expressions on Klein p. 79.
        auto raw = reading({word(1,1,{88,11,20,13},"21"),
            word(1,2,{5,22,32,14},"через"),word(1,2,{39,23,72,22},"ф==-"),
            word(1,2,{129,23,54,14},"угол"),
            word(1,3,{8,75,31,12},"что"),word(1,3,{55,75,9,12},"2"),
            word(1,3,{74,77,13,7},"="),word(1,3,{102,70,137,21},"созф"),
            word(1,3,{169,65,42,31},"13"),word(1,3,{226,65,14,31},"ф"),
            word(1,3,{256,75,10,12},"и"),word(1,3,{283,69,26,17},"21"),
            word(1,3,{318,81,20,3},"="),word(1,3,{353,74,23,12},"05"),
            word(1,3,{389,75,29,16},"ф—"),word(1,3,{426,70,84,21},"{5тф—")},{530,120});
        for (int i : {7,8,9,13,15}) raw.words[i].confidence = 10;
        QImage image(raw.width,raw.height,QImage::Format_RGB32);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int i : {0,1,3,4,5,7,10,11,13}) ink.fillRect(raw.words[i].bounds,Qt::black);
        for (QRect b : {QRect(39,25,12,15),QRect(57,27,21,2),QRect(57,31,21,2),
                QRect(83,28,28,3),QRect(94,33,8,12),QRect(72,77,21,3),QRect(72,81,21,3),
                QRect(318,76,21,3),QRect(318,81,21,3),QRect(383,75,12,16),
                QRect(399,79,21,3),QRect(426,70,57,21),QRect(489,77,21,5)}) ink.fillRect(b,Qt::black);
        ink.end();
        for (bool nested : {false,true}) {
            QVector<core::ImageRegion> regions{{"parent",image.rect(),{},false,"mixed"}};
            if (nested) {
                regions.append({"partial",{55,75,38,12},{},false,"math",false,"inline_formula_geometry"});
                regions.append({"manual",{39,23,72,22},{},false,"math",false,"inline_formula"});
            }
            ConcurrentState state;
            state.overlap=false;
            ConcurrentEngine engine(state,raw,true);
            auto result=processing::recognizeSmartBlocks(image,{.language="rus"},regions,false,{},false,
                &raw,nullptr,nullptr,&engine,false,true);
            QVERIFY(result);
            QCOMPARE(state.formulaCalls.load(),3);
            QCOMPARE(text(*result),(QStringList{"через","\\(x=1\\)","угол","что","\\(x=1\\)","и","\\(x=1\\)","—"}));
            QVERIFY(result->words[1].bounds.contains(raw.words[0].bounds));
            QVERIFY(result->words[1].sourceBoxes.size()>1);
            if (nested) QCOMPARE(result->imageRegions[2].bounds,regions[2].bounds);
            QVERIFY(result->words[4].bounds.contains(raw.words[7].bounds));
            QCOMPARE(result->words[7].bounds,QRect(489,77,21,5));
        }
    }

    void nestedFormulaOverridesParentProposalOnce()
    {
        auto raw = reading({word(1,1,{10,20,43,12},"Before"), word(1,1,{75,20,20,12},"x=7"),
                            word(1,1,{120,20,40,12},"after")},{180,60});
        auto image = scan(raw);
        const QRect crop(70,13,35,26);
        const QVector<core::ImageRegion> blocks{{"parent",image.rect(),{},false,"mixed"},
                                                {"child",crop,{},false,"math"}};
        QVERIFY(core::sharedReadingArea(blocks[0],blocks).isEmpty());
        QVERIFY(core::sharedReadingArea(blocks[1],blocks).isEmpty());
        for (bool full : {false,true}) for (bool fail : {false,true}) {
            ConcurrentState state;
            state.overlap = false;
            state.failFormula = fail;
            state.expectedFormula = image.copy(crop);
            ConcurrentEngine prose(state,raw,false), formula(state,raw,true);
            auto result = processing::recognizeSmartBlocks(image,{.language="rus"},blocks,false,{},full,
                nullptr,nullptr,&prose,&formula,false,full);
            QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
            QCOMPARE(state.formulaCalls.load(),1);
            QCOMPARE(state.started.load(),2);
            QCOMPARE(text(*result),(QStringList{"Before",fail ? "x=7" : "\\(x=1\\)","after"}));
            QCOMPARE(result->words[1].line,result->words[0].line);
            QCOMPARE(result->imageRegions.size(),2);
            QCOMPARE(result->imageRegions[0].bounds,image.rect());
            QCOMPARE(result->imageRegions[1].bounds,crop);
        }
    }

    void printedMathGlyphs_data()
    {
        QTest::addColumn<QString>("glyph");
        QTest::addColumn<QString>("family");
        QTest::addColumn<bool>("italic");
        QTest::addColumn<bool>("expectFormula");
        for (const auto &s : {"x","z","u","v"}) {
            QTest::newRow(qPrintable("italic "+QString(s))) << QString(s) << QString("Liberation Serif") << true << true;
            QTest::newRow(qPrintable("upright "+QString(s))) << QString(s) << QString("Liberation Serif") << false << false;
        }
        for (const auto &s : {"𝔄","ℜ","∑","∏","∫"})
            QTest::newRow(s) << QString(s) << QString("Latin Modern Math") << false << true;
    }

    void printedMathGlyphs()
    {
        QFETCH(QString,glyph); QFETCH(QString,family); QFETCH(bool,italic); QFETCH(bool,expectFormula);
        if (!QFontDatabase::families().contains(family)) QSKIP("Test font unavailable");
        QImage image(220,80,QImage::Format_RGB32);
        image.fill(Qt::white);
        QPainter p(&image);
        QFont font(family);
        font.setPixelSize(40);
        font.setItalic(italic);
        p.setFont(font);
        p.drawText(95,53,glyph);
        p.end();
        QRect ink;
        for (int y=0; y<image.height(); ++y) for (int x=0; x<image.width(); ++x)
            if (qGray(image.pixel(x,y))<175) ink |= QRect(x,y,1,1);
        QVERIFY(!ink.isEmpty());
        const auto raw=reading({word(1,1,{8,35,55,17},"Пусть"),word(1,1,ink,"у"),
                                word(1,1,{156,35,55,17},"равно")},image.size());
        QPainter prose(&image);
        prose.fillRect(raw.words.first().bounds,Qt::black);
        prose.fillRect(raw.words.last().bounds,Qt::black);
        prose.end();
        mathBackend();
        processing::OcrOptions options{.language="rus"};
        options.history=std::make_shared<processing::RecognitionRecorder>(QString(),QJsonObject{});
        auto result=processing::recognizeSmartBlocks(image,options,
            {{"line",image.rect(),"rus",false,"mixed"}},false,{},true,&raw);
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QCOMPARE(result->words.size(),3);
        QCOMPARE(result->words[1].layoutBlock,expectFormula);
        if (expectFormula) {
            const QHash<QString,QString> latex{{"𝔄","\\mathfrak{A}"},{"ℜ","\\mathfrak{R}"},
                {"∑","\\sum"},{"∫","\\int"},{"∏","\\prod"}};
            const auto expected = QStringLiteral("\\(%1\\)").arg(latex.value(glyph,glyph));
            QCOMPARE(result->words[1].text,expected);
            QCOMPARE(result->words[1].alternative.text,QStringLiteral("\\(x=1\\)"));
            QCOMPARE(result->specialistSpan(1),QVector<int>{1});
            QVERIFY(!result->words[1].alternative.historyIds.isEmpty());
            auto unicode = *result;
            QCOMPARE(core::setFormulaOutput(unicode,true),0);
            QCOMPARE(unicode.specialistSpan(1),QVector<int>{1});
            auto accepted = core::WordEditor::acceptSpecialist(unicode,1,unicode.words[1].alternative.text);
            QVERIFY(accepted);
            QCOMPARE(accepted->words[1].text,QStringLiteral("x=1"));
            QCOMPARE(core::formulaSourceText(accepted->words[1]),QStringLiteral("\\(x=1\\)"));
            const auto &runs = result->recognitionHistory.runs;
            QVERIFY(std::ranges::any_of(runs,[&](const auto &run) {
                return run.engine == "math-glyph-matcher" && run.modelHash.size()==64 && run.processedCrop == ink;
            }));
        } else QCOMPARE(result->words[1].text,QStringLiteral("у"));
        QCOMPARE(result->words.first().id,raw.words.first().id);
        QCOMPARE(result->words.last().id,raw.words.last().id);
        QCOMPARE(result->words[1].sourceWordIds,raw.words[1].sourceWordIds);
    }

    void operatorCollectsScriptsAndSideOperands()
    {
        const QRect op(90,42,14,32);
        const auto raw=reading({word(1,1,{5,48,35,12},"Пусть"),word(1,1,{77,52,6,10},"2"),
            word(1,1,op,"∫"),word(1,1,{110,49,6,13},"t"),word(1,1,{170,48,40,12},"далее"),
            word(1,2,{96,31,6,6},"n"),word(1,3,{92,80,5,5},"0")},{225,105});
        // Native reading order interleaves the limits with prose elsewhere.
        // Explicit Math allows that association; Mixed keeps native prose in order.
        auto image=scan(raw);
        const QVector<core::ImageRegion> blocks{{"left",{0,0,42,105},{},false,"text"},
            {"equation",op,{},false,"math"},{"right",{155,0,70,105},{},false,"text"}};
        mathBackend();
        auto result=processing::recognizeSmartBlocks(image,{.language="rus"},blocks,false,{},true,&raw);
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result),(QStringList{"Пусть","x=1","далее"}));
        const auto &formula=result->words[1];
        for (int i : {1,2,3,5,6}) QVERIFY(formula.bounds.contains(raw.words[i].bounds));
        QCOMPARE(result->imageRegions[1].bounds,op);
        auto selected=processing::recognizeSmartBlocks(image,{.language="rus"},{blocks[1]},false,{},false,&raw);
        QVERIFY(selected);
        QCOMPARE(selected->words.size(),1);
        QCOMPARE(selected->words[0].bounds,op);
        auto mixed=processing::recognizeSmartBlocks(image,{.language="rus"},
            {{"mixed",image.rect(),{},false,"mixed"}},false,{},true,&raw);
        QVERIFY2(mixed,qPrintable(mixed ? QString() : mixed.error().message));
        QCOMPARE(text(*mixed),(QStringList{"Пусть","\\(x=1\\)","далее"}));
        for (int i : {1,2,3,5,6}) QVERIFY(mixed->words[1].bounds.contains(raw.words[i].bounds));

        const QVector<core::ImageRegion> sideBySide{{"mixed",{0,0,108,105},"rus",false,"mixed"},
            {"text",{108,0,117,105},"rus",false,"text"}};
        auto across=processing::recognizeSmartBlocks(image,{.language="rus"},sideBySide,false,{},true,&raw);
        QVERIFY(across);
        QCOMPARE(text(*across),(QStringList{"Пусть","\\(x=1\\)","далее"}));
        QVERIFY(across->words[1].bounds.contains(raw.words[3].bounds));
        QCOMPARE(across->imageRegions[1].bounds,sideBySide[1].bounds);
    }

    void misreadIntegralKeepsBothLimitsInMixedText()
    {
        const QRect upper(59,20,6,7), op(55,30,9,33), lower(54,66,11,8);
        const auto raw = reading({word(1,1,upper,"2"), word(1,2,{5,39,21,10},"т.е."),
            word(1,2,op,"{"), word(1,2,{68,40,34,11},"f(x)="), word(1,2,{107,40,9,12},"1"),
            word(1,2,{140,40,29,10},"далее"), word(1,3,lower,"р")},{180,90});
        QImage image = scan(raw);
        QPainter p(&image);
        p.fillRect(op,Qt::white);
        p.fillRect(58,30,6,3,Qt::black); p.fillRect(58,32,2,29,Qt::black);
        p.fillRect(55,60,5,3,Qt::black); p.end();
        const QVector<core::ImageRegion> regions{{"line",{1,28,175,49},{},false,"mixed"}};
        mathBackend();
        const auto result = processing::recognizeSmartBlocks(image,{.language="rus"},regions,false,{},true,&raw);
        QVERIFY(result);
        QCOMPARE(text(*result),(QStringList{"т.е.","\\(x=1\\)","далее"}));
        QVERIFY(result->words[1].bounds.contains(upper) && result->words[1].bounds.contains(lower));
        QVERIFY(!result->words[1].bounds.intersects(raw.words[1].bounds));
    }

    void compoundFormulaMasksNeighborDuringSerialAndParallelOcr()
    {
        const QRect expression(20,30,130,26), limit(25,9,12,21), neighbor(80,12,22,9);
        auto raw=reading({word(1,1,neighbor,"prose"),word(1,2,{36,33,56,12},"x=1")},{170,80});
        auto image=scan(raw,limit);
        core::ImageRegion formula{"formula",{}, {},false,"math",false,"display_formula"};
        formula.setShape(QRegion(expression)|limit);
        for (bool parallel : {false,true}) {
            ConcurrentState state; state.overlap=false;
            state.expectedFormula=formula.crop(image);
            QCOMPARE(state.expectedFormula.pixelColor(neighbor.center()-formula.bounds.topLeft()),QColor(Qt::white));
            ConcurrentEngine engine(state,raw,true);
            auto result=processing::recognizeSmartBlocks(image,{.language="rus"},{formula},false,{},true,&raw,nullptr,
                                                         nullptr,&engine,false,parallel);
            QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
            QCOMPARE(state.formulaCalls.load(),1);
            QVERIFY(std::ranges::any_of(result->words,[](const auto &w){return w.text=="prose";}));
        }
    }

    void independentFormulaReaders()
    {
        const QRect script(12,10,40,20), display(50,65,90,25);
        auto raw=reading({word(1,1,script,"x2"),word(1,2,display,"b=2")},{200,100});
        const auto image=scan(raw);
        QVector<core::ImageRegion> regions{
            {"inline",script,{},false,"math",false,"inline_formula"},
            {"display",display,{},false,"math",false,"display_formula"}};
        for (bool baseline : {false,true}) for (bool parallel : {false,true}) {
            ConcurrentState shortState, longState;
            shortState.overlap=longState.overlap=false;
            shortState.formulaText="x^{2}";
            longState.formulaText="b=2";
            shortState.expectedFormula=image.copy(script);
            longState.expectedFormula=image.copy(display);
            ConcurrentEngine inText(shortState,{},true), standalone(longState,{},true);
            processing::OcrOptions options;
            options.refineInlineScripts=false;
            auto result=processing::recognizeSmartBlocks(image,options,regions,false,{},false,
                baseline ? &raw : nullptr,nullptr,nullptr,&standalone,false,parallel,nullptr,nullptr,&inText);
            QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
            QCOMPARE(shortState.formulaCalls.load(),1);
            QCOMPARE(longState.formulaCalls.load(),1);
            QCOMPARE(text(*result),(QStringList{"\\(x^{2}\\)","b=2"}));
        }
    }

    void acceptedInlineCropReadsOnceInProseOrder()
    {
        auto raw=reading({word(1,1,{82,8,8,6},"n"),word(1,2,{10,20,42,10},"Before"),
                          word(1,2,{75,22,25,3},"-"),word(1,2,{130,20,45,10},"after"),
                          word(1,3,{82,32,8,8},"2")},{200,58});
        auto image=scan(raw);
        const QRect crop(70,7,34,34);
        QVector<core::ImageRegion> regions{{"left",{0,16,62,20},{},false,"text"},
            {"expression",crop,{},false,"math",false,"inline_formula"},
            {"right",{120,16,72,20},{},false,"text"}};
        mathBackend();
        auto result=processing::recognizeSmartBlocks(image,{.language="eng"},regions,false,{},false,&raw);
        QVERIFY(result);
        QCOMPARE(text(*result),(QStringList{"Before","\\(x=1\\)","after"}));
        QCOMPARE(result->words[1].bounds,crop);
        QCOMPARE(result->words[1].line,result->words[0].line);
    }

    void textAndFormulaScheduling_data() {
        QTest::addColumn<bool>("eager");
        QTest::addColumn<bool>("parallel");
        QTest::addColumn<bool>("formulaFails");
        QTest::newRow("automatic-page") << true << true << false;
        QTest::newRow("typed-blocks") << false << true << false;
        QTest::newRow("formula-failure-keeps-text") << true << true << true;
        QTest::newRow("shared-engine-serialized") << true << false << false;
    }
    void textAndFormulaScheduling() {
        QFETCH(bool, eager); QFETCH(bool, parallel); QFETCH(bool, formulaFails);
        const auto raw = reading({word(1, 1, {10, 10, 55, 12}, "Before"),
            word(2, 1, {10, 50, 55, 14}, "x=0")}, {120, 90});
        const QVector<core::ImageRegion> regions = {
            {"text", {0, 0, 100, 35}, "rus", false, "text", false},
            {"formula", {0, 40, 100, 40}, "rus", false, "math", false}};
        ConcurrentState state; state.overlap = parallel; state.failFormula = formulaFails;
        ConcurrentEngine textEngine(state, raw, false), formulaEngine(state, raw, true);
        QStringList warnings;
        auto result = processing::recognizeSmartBlocks(scan(raw), {.language="rus"}, regions, false, {},
            true, nullptr, &warnings, &textEngine, &formulaEngine, eager, parallel);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(state.peak.load(), parallel ? 2 : 1);
        QCOMPARE(state.formulaCalls.load(), 1);
        QCOMPARE(text(*result), (QStringList{"Before", formulaFails ? "x=0" : "x=1"}));
        QCOMPARE(result->words[0].id, raw.words[0].id);
        QCOMPARE(warnings.isEmpty(), !formulaFails);
    }
    void textFailureStopsInFlightFormulaWork() {
        const auto raw = reading({word(1, 1, {10, 50, 55, 14}, "x=0")}, {120, 90});
        ConcurrentState state; state.failText = true; state.stallFormula = true;
        ConcurrentEngine textEngine(state, raw, false), formulaEngine(state, raw, true);
        auto result = processing::recognizeSmartBlocks(scan(raw), {.language="rus"},
            {{"formula", {0, 40, 100, 40}, "rus", false, "math", false}}, false, {},
            true, nullptr, nullptr, &textEngine, &formulaEngine, true, true);
        QVERIFY(!result); QCOMPARE(result.error().message, "Test recognition failure");
        QCOMPARE(state.peak.load(), 2); QCOMPARE(state.active.load(), 0);
    }
    void earlyAndTextDependentFormulasKeepTheirOrder() {
        const auto raw = reading({word(1, 1, {10, 10, 55, 12}, "Before"),
            word(2, 1, {10, 50, 55, 14}, "x=0"), word(3, 1, {10, 100, 55, 14}, "y=2"),
            word(4, 1, {10, 150, 55, 14}, "z=3")}, {120, 190});
        const QVector<core::ImageRegion> regions = {
            {"first", {0, 40, 100, 40}, "rus", false, "math", false},
            {"last", {0, 140, 100, 40}, "rus", false, "math", false}};
        ConcurrentState state;
        ConcurrentEngine textEngine(state, raw, false), formulaEngine(state, raw, true);
        auto result = processing::recognizeSmartBlocks(scan(raw), {.language="rus"}, regions, false, {},
            true, nullptr, nullptr, &textEngine, &formulaEngine, true, true);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"Before", "x=1", "x=1", "x=1"}));
        QCOMPARE(state.formulaCalls.load(), 3);
        for (int i = 1; i < 4; ++i) {
            QCOMPARE(result->words[i].bounds, raw.words[i].bounds);
            QCOMPARE(result->words[i].sourceWordIds, raw.words[i].sourceWordIds);
        }
    }
    void cancellationStopsBothEngines() {
        const auto raw = reading({word(1, 1, {10, 50, 55, 14}, "x=0")}, {120, 90});
        ConcurrentState state; state.stallFormula = state.stallText = true;
        ConcurrentEngine textEngine(state, raw, false), formulaEngine(state, raw, true);
        std::stop_source stop;
        auto pending = std::async(std::launch::async, [&] {
            return processing::recognizeSmartBlocks(scan(raw), {.language="rus"},
                {{"formula", {0, 40, 100, 40}, "rus", false, "math", false}}, false, stop.get_token(),
                true, nullptr, nullptr, &textEngine, &formulaEngine, true, true);
        });
        QElapsedTimer timer; timer.start();
        while (state.started < 2 && timer.elapsed() < 3000) QTest::qWait(1);
        const bool bothStarted = state.started == 2;
        stop.request_stop();
        QVERIFY(bothStarted);
        QVERIFY(pending.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        const auto result = pending.get();
        QVERIFY(!result); QVERIFY(result.error().cancelled); QCOMPARE(state.active.load(), 0);
    }
    void initTestCase()
    {
        QVERIFY(temporary.isValid());
        // Only missing text needs a new OCR call; the raw page is supplied below.
        QFile script(temporary.filePath("tesseract"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n"
            "printf 'level\\tpage_num\\tblock_num\\tpar_num\\tline_num\\tword_num\\tleft\\ttop\\twidth\\theight\\tconf\\ttext\\n'\n"
            "printf '5\\t1\\t1\\t1\\t1\\t1\\t8\\t8\\t10\\t10\\t95\\tRecovered\\n'\n");
        script.close();
        QVERIFY(script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        originalPath = qgetenv("PATH");
        qputenv("PATH", QFile::encodeName(temporary.path()) + ':' + originalPath);
        originalDataHome = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", QFile::encodeName(temporary.path()));
        mathBackend();
    }

    void cleanupTestCase() { qputenv("PATH", originalPath); qputenv("XDG_DATA_HOME", originalDataHome); }

    void competingBlockReadingsUseTheBestLocalizedSpan()
    {
        const QRegion left(QRect(0,0,130,70)), right(QRect(40,3,140,70));
        auto clipped = word(1,1,{40,15,16,12},"ing");
        auto complete = word(2,1,{18,15,38,12},"reading");
        auto lower = word(1,2,{41,24,17,12},"ing");
        complete.confidence=79; clipped.confidence=99;
        auto joined = word(1,1,{75,15,41,12},"twowords");
        joined.confidence=45;
        const auto two=word(2,1,{75,16,15,12},"two"), words=word(2,1,{93,16,23,12},"words");
        QVector<core::OcrWord> a{complete,joined}, b{clipped,two,words,lower};
        core::reconcileOverlap(a,b,left & right,left,right);
        QCOMPARE(a.size(),3); QCOMPARE(a[0].text,"reading"); QCOMPARE(a[1].text,"two");
        QCOMPARE(a[2].text,"words"); QCOMPARE(b.size(),1); QCOMPARE(b.first().bounds,lower.bounds);

        joined.reviewed=true; a={two,words}; b={joined};
        core::reconcileOverlap(a,b,left & right,right,left);
        QCOMPARE(a.size(),1); QVERIFY(a.first().reviewed); QCOMPARE(a.first().text,"twowords");
        QVERIFY(b.isEmpty());
    }

    void clippedLineAndEllipsisOnPage212()
    {
        // Page 212: the lower crop began halfway through the preceding line.
        const QRegion upper(QRect(25,386,677,369)), lower(QRect(26,692,676,174));
        auto full = word(1,1,{153,688,47,11},"—это");
        auto edge = word(2,1,{160,692,39,16},"мам");
        full.confidence = 88;
        edge.confidence = 38;
        const auto next = word(2,2,{151,710,14,11},"т.");
        QVector<core::OcrWord> a{full}, b{edge,next};
        core::reconcileOverlap(a,b,upper & lower,upper,lower);
        QCOMPARE(a.size(),1);
        QCOMPARE(a.first().text,full.text);
        QCOMPARE(b.size(),1);
        QCOMPARE(b.first().text,next.text);

        a = {word(1,1,{239,628,35,7},"...,")};
        b = {word(2,1,{239,628,6,6},"...,")};
        core::reconcileOverlap(a,b,upper,upper,upper);
        QCOMPARE(a.size(),1);
        QVERIFY(b.isEmpty());
    }

    void overlappingFormulaCropsChooseSuccessfulCompleteReading()
    {
        const auto raw = reading({word(1,1,{80,24,20,12},"x")},{200,72});
        const QRect tight(80,20,40,30), padded(67,15,63,45);
        class FormulaEngine : public processing::IOcrEngine {
        public:
            QString id() const override { return "formula-fixture"; }
            processing::EngineCapabilities capabilities() const override { return {.supportsFormulas=true}; }
            std::expected<core::RecognitionResult,processing::OcrError> recognizeResult(
                const QImage &crop,const processing::OcrOptions &,std::stop_token) override {
                auto item = word(1,1,crop.rect(),crop.width()==40 ? "y" : "x");
                item.confidence = crop.width()==40 ? 95 : 84;
                return processing::recognitionFromPage(reading({item},crop.size()));
            }
        } engine;
        for (bool reverse : {false,true}) {
            QVector<core::ImageRegion> blocks{{"tight",tight,{},false,"math",false,"display_formula"},
                {"padded",padded,{},false,"math",false,"display_formula"}};
            if (reverse) std::reverse(blocks.begin(),blocks.end());
            auto result = processing::recognizeSmartBlocks(scan(raw),{.language="rus"},blocks,false,{},false,
                                                           &raw,nullptr,nullptr,&engine);
            QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
            QCOMPARE(result->words.size(),1);
            QCOMPARE(result->words.first().text,"x");
            QCOMPARE(result->words.first().bounds,padded);
            QCOMPARE(result->imageRegions.size(),2);
        }
    }

    void maskedCropKeepsScriptsWhenBaseLettersAgree()
    {
        auto indexed = word(1,1,{30,12,60,20},"(K0,t0)");
        indexed.scripts = {{2,1,{.3,.5,.1,.5},core::ScriptPosition::Subscript},
                           {5,1,{.7,.5,.1,.5},core::ScriptPosition::Subscript}};
        const auto full = reading({indexed},{140,70});
        core::ImageRegion region{"text",{10,2,110,50},{},false,"text"};
        region.setShape(QRegion(region.bounds) - QRect(10,2,8,8));
        for (const auto &candidate : {QString("(Koto)"),QString("(Moto)")}) {
            ConcurrentState state;
            state.overlap = false;
            auto local = word(1,1,indexed.bounds.translated(-region.bounds.topLeft()),candidate);
            ConcurrentEngine engine(state,reading({local},region.bounds.size()),false);
            auto result = processing::recognizeSmartBlocks(scan(full),{.language="rus"},{region},false,{},false,
                                                           &full,nullptr,&engine);
            QVERIFY(result);
            QCOMPARE(result->words.size(),1);
            QCOMPARE(result->words.first().htmlText(),candidate == "(Koto)" ? indexed.htmlText() : candidate);
        }
    }

    void overlappingTextCropsPreserveOutlinesAndCompareIndependentResults()
    {
        const auto native = reading({word(1,1,{8,12,22,10},"before"),
            word(1,1,{61,15,30,10},"native"), word(1,2,{61,28,30,10},"repeat"),
            word(1,2,{160,32,32,10},"after")},{210,70});
        auto low=native;
        low.words[1].confidence=35;
        const QRect left(0,0,140,60), right(40,2,170,68);
        const auto image=scan(low);
        class CropEngine : public processing::IOcrEngine {
        public:
            QString id() const override { return "crop-fixture"; }
            processing::EngineCapabilities capabilities() const override { return {}; }
            std::expected<core::RecognitionResult,processing::OcrError> recognizeResult(
                const QImage &crop,const processing::OcrOptions &,std::stop_token) override {
                const bool left=crop.width()==140;
                const QPoint origin=left ? QPoint() : QPoint(40,2);
                auto best=word(1,1,QRect(61,15,30,10).translated(-origin),left ? "best" : "weak");
                best.confidence=left ? 97 : 55;
                QVector<core::OcrWord> found{best};
                if (!left) found.append(word(1,1,QRect(100,18,20,10).translated(-origin),"unique"));
                return processing::recognitionFromPage(reading(found,crop.size()));
            }
        } engine;
        for (bool reverse : {false,true}) {
            QVector<core::ImageRegion> blocks{{"left",left,{},false,"text"},{"right",right,{},false,"text"}};
            if (reverse) std::reverse(blocks.begin(),blocks.end());
            auto result=processing::recognizeSmartBlocks(image,{.language="rus"},blocks,false,{},true,
                                                        &low,nullptr,&engine);
            QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
            QCOMPARE(text(*result),(QStringList{"before","best","unique","repeat","after"}));
            QCOMPARE(result->imageRegions[0].shape(),blocks[0].shape());
            QCOMPARE(result->imageRegions[1].shape(),blocks[1].shape());
        }
    }

    void overlappingBlocksRecoverDistinctLinesWithCropLocalIds()
    {
        const auto native = reading({word(1,1,{5,5,20,10},"Header")},{200,120});
        auto pageImage = scan(native,{80,40,42,10});
        {
            QPainter painter(&pageImage);
            painter.fillRect(QRect(80,85,42,10),Qt::black);
        }
        const QVector<core::ImageRegion> blocks{{"left",{50,25,95,85},{},false,"text"},
                                                {"right",{65,25,115,85},{},false,"text"}};
        auto result = processing::recognizeSmartBlocks(pageImage,{.language="rus"},blocks,false,{},true,&native);
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QSet<QString> ids;
        QSet<QString> sources;
        for (const auto &item : result->words) {
            QVERIFY(pageImage.rect().contains(item.bounds));
            QVERIFY(!item.id.isEmpty() && !ids.contains(item.id));
            ids.insert(item.id);
            if (item.bounds.y() == 40 || item.bounds.y() == 85) {
                QCOMPARE(item.text,"Recovered");
                QCOMPARE(item.sourceWordIds,QStringList{item.id});
                sources.insert(item.id);
            }
        }
        QCOMPARE(sources.size(),2);
        QCOMPARE(result->words.first().id,native.words.first().id);
    }

    void overlappingLineRetriesKeepDistinctPageWordIds()
    {
        const auto raw = reading({word(1,1,{8,12,25,10},"Chapter")},{180,74});
        const QRect missed(62,34,32,12);
        const QVector<core::ImageRegion> blocks{
            {"left",{0,0,120,70},{},false,"text"},
            {"right",{40,0,135,70},{},false,"text"}};
        class CropEngine : public processing::IOcrEngine {
        public:
            QString id() const override { return "retry-fixture"; }
            processing::EngineCapabilities capabilities() const override { return {}; }
            std::expected<core::RecognitionResult, processing::OcrError> recognizeResult(
                const QImage &crop, const processing::OcrOptions &settings, std::stop_token) override {
                QVector<core::OcrWord> words;
                if (settings.singleTextLine)
                    words.append(word(1,1,crop.rect().adjusted(8,8,-8,-8),"Recovered"));
                return processing::recognitionFromPage(reading(words,crop.size()));
            }
        } engine;
        const auto result = processing::recognizeSmartBlocks(scan(raw,missed), {.language="rus"}, blocks,
            false, {}, true, &raw, nullptr, &engine);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(result->words.size(), 2);
        const auto &chapter = result->words[0], &recovered = result->words[1];
        QCOMPARE(chapter.text, "Chapter");
        QCOMPARE(recovered.text, "Recovered");
        QCOMPARE(chapter.id, raw.words[0].id);
        QVERIFY(!recovered.id.isEmpty());
        QVERIFY(recovered.id != chapter.id);
        QCOMPARE(recovered.bounds, missed);
        QCOMPARE(recovered.sourceWordIds, QStringList{recovered.id});
        QCOMPARE(result->imageRegions[0].shape(), blocks[0].shape());
        QCOMPARE(result->imageRegions[1].shape(), blocks[1].shape());
    }

    void overlappingLinesUseRawParagraphs()
    {
        const auto raw = reading({word(1, 1, {100, 10, 80, 14}, "Заголовок"),
            word(1, 1, {250, 11, 100, 12}, "страницы"),
            word(2, 1, {10, 45, 90, 14}, "Первая"),
            word(2, 1, {150, 42, 80, 28}, "строка"),
            word(2, 2, {10, 65, 50, 12}, "Вторая"),
            word(2, 2, {100, 61, 80, 19}, "строка")}, {400, 130});
        // The tall box overlaps the next line; a missed third line forces recovery.
        const auto result = processing::recognizeSmartBlocks(scan(raw, {10, 96, 60, 14}),
            {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"Заголовок", "страницы", "Первая", "строка", "Вторая", "строка", "Recovered"}));
        QCOMPARE(result->imageRegions.size(), 2);
        QVERIFY(result->imageRegions[1].bounds.contains(QPoint(10, 96)));
        QCOMPARE(result->words[2].id, raw.words[2].id);
        QVERIFY(result->words.last().line != result->words[5].line);
        core::OcrDocument book;
        book.sourcePath = "reading-order.png";
        book.replacePage(*result);
        QVERIFY(book.plainText().contains("Первая строка\nВторая строка\nRecovered"));
        core::OcrDocument restored;
        QString error;
        QVERIFY2(core::OcrDocument::fromJson(book.toJson(), &restored, &error), qPrintable(error));
        QCOMPARE(restored.plainText(), book.plainText());
    }

    void recoveredWordsStayInTheirColumn()
    {
        const auto raw = reading({word(1, 1, {10, 10, 80, 12}, "LeftFirst"),
            word(1, 2, {10, 60, 80, 12}, "LeftLast"),
            word(2, 1, {300, 10, 80, 12}, "RightFirst"),
            word(2, 2, {300, 60, 80, 12}, "RightLast")}, {420, 100});
        const auto result = processing::recognizeSmartBlocks(scan(raw, {10, 35, 50, 12}),
            {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"LeftFirst", "Recovered", "LeftLast", "RightFirst", "RightLast"}));
        QCOMPARE(result->imageRegions.size(), 2);
        QVERIFY(result->imageRegions[0].bounds.right() < result->imageRegions[1].bounds.left());
    }

    void recoveredWordKeepsItsRawLine()
    {
        const auto raw = reading({word(1, 1, {10, 20, 30, 12}, "Before"),
                                  word(1, 1, {200, 20, 60, 12}, "After")}, {300, 70});
        const auto result = processing::recognizeSmartBlocks(scan(raw, {100, 20, 30, 12}),
            {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"Before", "Recovered", "After"}));
        QCOMPARE(result->words[1].line, result->words[0].line);
        QCOMPARE(result->words[1].line, result->words[2].line);
        QCOMPARE(result->words[2].id, raw.words[1].id);
    }

    void explicitBlocksAndExclusionsAreRetained()
    {
        const auto raw = reading({word(1, 1, {10, 10, 80, 12}, "Included"),
                                  word(2, 1, {300, 10, 80, 12}, "Excluded")}, {420, 80});
        const core::ImageRegion selected{"selected", {0, 0, 120, 60}, "rus", false, "text", false};
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {selected}, false, {}, false, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), QStringList{"Included"});
        QCOMPARE(result->imageRegions.size(), 1);
        QCOMPARE(result->imageRegions[0].id, selected.id);
        QCOMPARE(result->imageRegions[0].bounds, selected.bounds);

        auto excluded = selected;
        excluded.notText = true;
        const auto masked = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {excluded}, false, {}, true, &raw);
        QVERIFY2(masked, qPrintable(masked ? QString() : masked.error().message));
        QCOMPARE(text(*masked), QStringList{"Excluded"});
        QVERIFY(masked->imageRegions[0].notText);
    }

    void aiPicturesAreExcludedAndKeepTheirMetadata()
    {
        const auto raw = reading({word(1, 1, {10, 10, 80, 12}, "Prose"),
                                  word(2, 1, {300, 10, 80, 12}, "Diagram")}, {420, 80});
        const core::ImageRegion picture{"chart", {280, 0, 140, 60}, {}, true, "picture", true, "chart", .95};
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {picture}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), QStringList{"Prose"});
        QCOMPARE(result->imageRegions[0].id, picture.id);
        QCOMPARE(result->imageRegions[0].content, "picture");
        QCOMPARE(result->imageRegions[0].detectedLabel, "chart");
        QCOMPARE(result->imageRegions[0].detectionScore, .95);
    }

    void splittingProseUsesRawParagraphs()
    {
        const auto raw = reading({word(1, 1, {10, 10, 70, 12}, "First"),
            word(1, 2, {30, 40, 70, 12}, "Indented"),
            word(2, 1, {10, 80, 70, 12}, "Second")}, {200, 110});
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {}, true, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QVERIFY(result->words.isEmpty());
        QCOMPARE(result->imageRegions.size(), 2);
        QCOMPARE(result->imageRegions[0].bounds, raw.regions[0].paragraphs[0].bounds);
        QCOMPARE(result->imageRegions[1].bounds, raw.regions[1].paragraphs[0].bounds);
    }

    void imageHintSeparatesDisplayEquationFromProse()
    {
        auto raw = reading({word(1, 1, {10, 30, 110, 18}, "уравнения"),
            word(1, 1, {125, 30, 35, 18}, "(6):"),
            word(2, 1, {10, 142, 100, 18}, "Следующий")}, {300, 180});
        const QRect hint(108, 52, 80, 62);
        raw.imageRegions.append({"native-image", hint, {}, false, {}, true});
        QImage image = scan(raw);
        {
            QPainter painter(&image);
            painter.fillRect(140, 56, 15, 20, Qt::black);
            painter.fillRect(108, 82, 80, 2, Qt::black);
            painter.fillRect(140, 90, 15, 20, Qt::black);
            painter.fillRect(75, 79, 15, 14, Qt::black);
        }
        const auto split = processing::recognizeSmartBlocks(image, {.language = "rus"},
            {}, true, {}, true, &raw);
        QVERIFY2(split, qPrintable(split ? QString() : split.error().message));
        QCOMPARE(split->imageRegions.size(), 3);
        QCOMPARE(split->imageRegions[0].content, "text");
        QCOMPARE(split->imageRegions[1].content, "math");
        QCOMPARE(split->imageRegions[2].content, "text");
        const QRect formula = split->imageRegions[1].bounds;
        QCOMPARE(formula, QRect(75, 56, 113, 54));
        QVERIFY(!formula.intersects(raw.regions[0].bounds));

        const core::ImageRegion manual{"manual", image.rect(), "rus", false, "text"};
        const auto textOnly = processing::recognizeSmartBlocks(image, {.language = "rus"},
            {manual}, true, {}, false, &raw);
        QVERIFY2(textOnly, qPrintable(textOnly ? QString() : textOnly.error().message));
        QCOMPARE(textOnly->imageRegions.size(), 1);
        QCOMPARE(textOnly->imageRegions[0].content, "text");
    }

    void mixedPagePreservesColumnOrderAndSourceIds()
    {
        mathBackend();
        const auto raw = reading({word(1, 1, {10, 10, 80, 12}, "LeftFirst"),
            word(1, 2, {10, 40, 50, 12}, "x=0"),
            word(1, 3, {10, 70, 80, 12}, "LeftLast"),
            word(2, 1, {300, 10, 80, 12}, "RightFirst"),
            word(2, 2, {300, 70, 80, 12}, "RightLast")}, {420, 100});
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"LeftFirst", "x=1", "LeftLast", "RightFirst", "RightLast"}));
        QVERIFY(result->words[1].layoutBlock);
        QCOMPARE(result->words[1].sourceWordIds, raw.words[1].sourceWordIds);
        QCOMPARE(result->words[1].readingEngine, "rapid-latex-ocr");
        for (int i : {0, 2, 3, 4}) {
            QCOMPARE(result->words[i].id, raw.words[i].id);
            QCOMPARE(result->words[i].line, raw.words[i].line);
        }
        core::OcrDocument document, restored;
        document.sourcePath = "mixed.png";
        document.replacePage(*result);
        QString error;
        QVERIFY2(core::OcrDocument::fromJson(document.toJson(), &restored, &error), qPrintable(error));
        QCOMPARE(restored.plainText(), document.plainText());
    }

    void failedCropKeepsNativeTextAndSuccessfulEquations()
    {
        mathBackend(true);
        const auto raw = reading({word(1, 1, {10, 10, 80, 12}, "Before"),
            word(1, 2, {10, 40, 50, 12}, "x=0"),
            word(1, 3, {10, 70, 50, 12}, "y=2"),
            word(1, 4, {10, 100, 80, 12}, "After")}, {200, 140});
        QStringList warnings;
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"}, {}, false, {}, true, &raw, &warnings);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"Before", "x=1", "y=2", "After"}));
        QVERIFY(result->words[1].layoutBlock);
        QVERIFY(!result->words[2].layoutBlock);
        QCOMPARE(result->words[2].id, raw.words[2].id);
        QVERIFY(warnings.join(' ').contains("bad crop"));
        mathBackend();
    }

    void indexRangesAndFootnotesStayText()
    {
        const auto raw = reading({word(1, 1, {10, 10, 60, 12}, "Клейн"),
            word(1, 1, {90, 10, 100, 12}, "304–307"),
            word(1, 2, {10, 40, 100, 12}, "211-213"),
            word(1, 3, {10, 70, 18, 12}, "2*"),
            word(1, 4, {10, 100, 30, 12}, "1*).")}, {220, 140});
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), text(raw));
        for (const auto &word : result->words) QVERIFY(!word.layoutBlock);
    }

    void axisFragmentIsNotAutomaticallyTranscribed()
    {
        const auto raw = reading({word(1, 1, {10, 10, 30, 12}, "x=0")}, {300, 60});
        auto image = scan(raw);
        { QPainter painter(&image); painter.fillRect(10, 25, 260, 2, Qt::black); }
        const auto result = processing::recognizeSmartBlocks(image, {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), text(raw));
        QVERIFY(!result->words[0].layoutBlock);
    }

    void displayEquationDoesNotMergeWithAdjacentProse()
    {
        mathBackend();
        const auto raw = reading({word(1, 1, {10, 10, 100, 12}, "Before"),
            word(2, 1, {10, 28, 50, 14}, "x=0"),
            word(3, 1, {10, 48, 100, 12}, "After")}, {150, 90});
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"Before", "x=1", "After"}));
        QCOMPARE(result->words[1].bounds, raw.words[1].bounds);
        QCOMPARE(result->imageRegions.size(), 3);
        QCOMPARE(result->imageRegions[1].content, "math");
        QCOMPARE(result->regions[1].type, "equation");
    }

    void proseJoinedToMathPunctuationKeepsItsNativeReading()
    {
        mathBackend();
        const auto raw = reading({word(1, 1, {10, 10, 60, 12}, "флюксиях»*),"),
            word(1, 2, {10, 40, 60, 12}, "тоа+ь"),
            word(1, 3, {10, 70, 50, 12}, "x=0")}, {150, 110});
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"}, {}, false, {}, true, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), (QStringList{"флюксиях»*),", "тоа+ь", "x=1"}));
        QCOMPARE(result->words[0].id, raw.words[0].id);
        QCOMPARE(result->words[1].id, raw.words[1].id);
    }

    void compactCyrillicAssignmentsAreMathInsideProse()
    {
        for (const auto &tokens : {QStringList{"рз=2,"}, QStringList{"р3=2,"},
                                   QStringList{"рз", "=", "2,"}}) {
            QVector<core::OcrWord> words{word(1, 1, {10, 10, 55, 16}, "справа:")};
            int x = 75;
            for (const auto &token : tokens) {
                words.append(word(1, 1, {x, 10, 30, 16}, token));
                x += 35;
            }
            words.append(word(1, 1, {x+10, 10, 50, 16}, "слово"));
            const auto raw = reading(words, {320, 60});
            const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"}, {}, false, {}, true, &raw);
            QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
            QCOMPARE(text(*result), (QStringList{"справа:", "\\(x=1\\)", "слово"}));
            QVERIFY(result->words[1].layoutBlock);
            QCOMPARE(result->words[0].id, raw.words[0].id);
            QCOMPARE(result->words[2].id, raw.words.last().id);
            QStringList sources;
            for (int i = 1; i+1 < raw.words.size(); ++i) sources += raw.words[i].sourceWordIds;
            QCOMPARE(result->words[1].sourceWordIds, sources);
        }
    }

    void appliedLayoutMathOverridesMisreadCyrillicText()
    {
        mathBackend();
        const auto raw = reading({word(1, 1, {10, 10, 30, 12}, "ро"),
            word(1, 1, {50, 10, 20, 12}, "за"), word(1, 1, {80, 10, 30, 12}, "3,14285")}, {120, 50});
        const core::ImageRegion block{"ai-formula", {0, 0, 120, 50}, "rus", false,
            "math", true, "display_formula", .95};
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {block}, false, {}, false, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), QStringList{"x=1"});
        QVERIFY(result->words[0].layoutBlock);
        QStringList sources;
        for (const auto &word : raw.words) sources += word.sourceWordIds;
        QCOMPARE(result->words[0].sourceWordIds, sources);
        QCOMPARE(result->imageRegions[0].id, block.id);
        QVERIFY(result->imageRegions[0].autoDetected);
        QCOMPARE(result->imageRegions[0].detectedLabel, block.detectedLabel);
    }

    void displayFormulaUsesWholeCropAcrossWhitespaceAndFractionLines()
    {
        mathBackend();
        const auto raw = reading({word(1, 1, {20, 20, 8, 8}, "p"),
                                  word(1, 2, {20, 43, 8, 8}, "q"),
                                  word(2, 1, {182, 28, 70, 12}, "(k=0,1)")}, {280, 75});
        const core::ImageRegion block{"equation", {8, 12, 255, 48}, "rus", false,
                                      "math", true, "display_formula", .89};
        const auto result = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {block}, false, {}, false, &raw);
        QVERIFY2(result, qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result), QStringList{"x=1"});
        QCOMPARE(result->words.first().bounds, block.bounds);
        QCOMPARE(result->words.first().sourceWordIds.size(), 3);
    }

    void acceptedFormulaReplacesInterleavedTokensWithoutDroppingProse()
    {
        mathBackend();
        const auto raw=reading({word(1,1,{10,10,55,12},"Before"),
            word(2,1,{110,50,30,14},"ро"),word(3,1,{10,100,60,14},"Outside"),
            word(2,1,{170,50,30,14},"ра"),word(4,1,{10,130,55,12},"After")},{240,160});
        const core::ImageRegion block{"ai-row",{100,40,120,40},"rus",false,"math",true,"display_formula",.95};
        const auto result=processing::recognizeSmartBlocks(scan(raw),{.language="rus"},{block},false,{},true,&raw);
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QCOMPARE(text(*result),(QStringList{"Before","x=1","Outside","After"}));
        QCOMPARE(result->words[1].sourceWordIds,raw.words[1].sourceWordIds+raw.words[3].sourceWordIds);
        QCOMPARE(result->words[2].id,raw.words[2].id);
    }

    void automaticMathOutlineCannotOverrideProseProtection()
    {
        mathBackend();
        const auto raw = reading({word(1, 1, {10, 10, 60, 12}, "флюксиях»*),")}, {100, 50});
        core::ImageRegion block{"auto-math", {0, 0, 100, 50}, "rus", false, "math", true};
        const auto automatic = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {block}, false, {}, false, &raw);
        QVERIFY2(automatic, qPrintable(automatic ? QString() : automatic.error().message));
        QCOMPARE(text(*automatic), text(raw));
        QVERIFY(!automatic->words[0].layoutBlock);
        block.autoDetected = false;
        const auto manual = processing::recognizeSmartBlocks(scan(raw), {.language = "rus"},
            {block}, false, {}, false, &raw);
        QVERIFY2(manual, qPrintable(manual ? QString() : manual.error().message));
        QCOMPARE(text(*manual), QStringList{"x=1"});
        QVERIFY(manual->words[0].layoutBlock);
    }
};

QTEST_MAIN(SmartBlocksTests)
#include "smartblocks_tests.moc"
