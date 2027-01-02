#include "mathocrengine.h"
#include "pageformulas.h"
#include "pagesymbols.h"
#include "recognitionrecorder.h"
#include "scanfixture.h"
#include "smartblocks.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

using namespace yagf;

class PageFormulasTests : public QObject, private test::ScanFixture {
    Q_OBJECT
    QTemporaryDir temporary;

private slots:
    void membershipSurvivesJoinedOrMissingOcrTokens()
    {
        const auto source=reading({word(1,1,{8,10,38,20},"ze"),
                                   word(1,1,{54,10,14,20},"A")},{104,40});
        auto image=scan(source);
        QPainter ink(&image);
        ink.fillRect(22,10,24,20,Qt::white);
        // The middle bar joins a curved edge. The native "ze" box
        // covers both the z and the complete printed relation.
        ink.fillRect(30,18,2,8,Qt::black);
        for (int y : {15,25}) ink.fillRect(31,y,3,4,Qt::black);
        for (int y : {14,28}) ink.fillRect(34,y,12,2,Qt::black);
        ink.fillRect(30,21,16,2,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,source.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(QPoint(15,18)) && windows[0].contains(QPoint(60,18)));
        QCOMPARE(source.words[0].text,"ze");
        auto reviewed=source.words;
        reviewed[0].reviewed=true;
        QVERIFY(processing::pageFormulaWindows(image,reviewed).isEmpty());
        // A lowercase e in prose and a blurred currency sign can also
        // have three bands. The surrounding text must still make sense.
        auto prose=word(1,1,{8,10,60,20},"per");
        prose.confidence=96;
        QVERIFY(processing::pageFormulaWindows(image,{prose}).isEmpty());
        auto amount=word(1,1,{54,10,14,20},"2");
        auto price=word(1,1,{30,14,16,16},"€");
        auto item=word(1,1,{8,10,14,20},"A");
        QVERIFY(processing::pageFormulaWindows(image,{item,price,amount}).isEmpty());
        // A capital E (flat spine) or a currency symbol (extra bar)
        // between two words is insufficient evidence.
        ink.begin(&image);
        ink.fillRect(30,18,16,1,Qt::black);
        ink.end();
        QVERIFY(processing::pageFormulaWindows(image,source.words).isEmpty());
        ink.begin(&image);
        ink.fillRect(30,14,4,16,Qt::black);
        ink.fillRect(34,18,12,1,Qt::white);
        ink.end();
        QVERIFY(processing::pageFormulaWindows(image,source.words).isEmpty());
    }

    void membershipKeepsTheWholeSignedSet()
    {
        const auto raw=reading({word(1,1,{4,10,40,20},"label"),word(1,1,{54,10,6,20},"y"),
                                word(1,1,{68,14,16,16},"€"),word(1,1,{94,7,44,25},"{—1,"),
                                word(1,1,{150,7,27,25},"1}.")},{190,42});
        auto image=scan(raw);
        QPainter ink(&image);
        // The text box clipped the left side of y. A narrow space
        // separates it from prose and a wider space follows the comma.
        ink.fillRect(49,10,11,20,Qt::black);
        ink.fillRect(68,14,16,16,Qt::white);
        ink.fillRect(68,18,2,8,Qt::black);
        for (int y : {15,25}) ink.fillRect(69,y,3,4,Qt::black);
        for (int y : {14,28}) ink.fillRect(72,y,12,2,Qt::black);
        ink.fillRect(68,21,16,2,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows.front().contains(QPoint(49,18)));
        QVERIFY(windows.front().contains(QPoint(176,18)));
        QVERIFY(!windows.front().intersects(raw.words[0].bounds));

        auto page=raw;
        processing::refinePageSymbols(page,image);
        QCOMPARE(page.words[2].text,"∈");
        QCOMPARE(page.words[3].text,"{−1,");
        const auto gray=image.convertToFormat(QImage::Format_Grayscale8);
        // A previous scan may have saved just the first part of the set.
        // Reuse its identity only when the new window contains all its ink.
        QVector<core::ImageRegion> blocks{
            {"paragraph",gray.rect(),{},false,"mixed",true,"text"},
            {"old",{47,5,92,29},{},false,"math",true,"inline_formula_scan"}};
        QCOMPARE(processing::reservePageFormulas(blocks,windows,gray),QVector<int>({1}));
        QCOMPARE(blocks[1].id,"old");
        QCOMPARE(blocks[1].shape(),windows.front());
        auto answer=word(1,1,windows.front().boundingRect(),{});
        answer.readingEngine="fastimr";
        const auto accepted=[&](const QString &text) {
            answer.text=text;
            return processing::plausiblePageFormula(raw.words,{1,2,3,4},answer,gray);
        };
        QVERIFY(accepted(R"(y\in\{-1,1\}.)"));
        QVERIFY(!accepted(R"(y\in\{1,1\}.)"));
        QVERIFY(!accepted(R"(y\in\{-1,2\}.)"));
        QVERIFY(!accepted(R"(y\in\{-1,1\})"));
        QVERIFY(!accepted(R"(y\in\{-1,)"));
        QVERIFY(!accepted(R"(y\epsilon\{-1,1\}.)"));
        QVERIFY(!accepted(R"(\in\{-1,1\}.)"));

        // A joined set name before a separate braced expression must
        // retain its own window, even if the second expression has a comma.
        auto joined=raw.words;
        joined[2].bounds|=joined[3].bounds;
        joined[2].text=joined[2].originalText="eG,";
        joined.removeAt(3);
        joined[3].text=joined[3].originalText="{f,(z)}";
        const auto separate=processing::pageFormulaWindows(image,joined);
        QVERIFY(std::ranges::any_of(separate,[](const auto &w) {
            return w.contains(QPoint(49,18)) && w.contains(QPoint(108,20)) && !w.contains(QPoint(166,20));
        }));
        page=raw;
        page.words[3].text=page.words[3].originalText="{-2.5,";
        page.words[4].text=page.words[4].originalText="–3,+4};";
        processing::refinePageSymbols(page,image);
        QCOMPARE(page.words[3].text,"{−2.5,");
        QCOMPARE(page.words[4].text,"−3,+4};");
        for (int i=0;i<4;++i) {
            page=raw;
            if (i==0) page.words[4].reviewed=true;
            if (i==1) page.words[4].line=2;
            if (i==2) page.words[4].text="2}.";
            if (i==3) page.words.removeLast();
            processing::refinePageSymbols(page,image);
            QCOMPARE(page.words[2].text,"€");
            QCOMPARE(page.words[3].text,"{—1,");
        }
        // A genuine currency symbol has a second crossbar.
        ink.begin(&image);
        ink.fillRect(68,18,16,1,Qt::black);
        ink.end();
        page=raw;
        processing::refinePageSymbols(page,image);
        QCOMPARE(page.words[2].text,"€");
        QCOMPARE(page.words[3].text,"{—1,");
    }

    void suspectFunctionIncludesItsArgument()
    {
        auto name=word(1,1,{8,10,20,20},"@");
        name.confidence=48;
        auto page=reading({name,word(1,1,{35,9,38,23},"(x)"),word(1,1,{79,10,32,20},"=0")},{120,42});
        auto gray=scan(page).convertToFormat(QImage::Format_Grayscale8);
        auto windows=processing::pageFormulaWindows(gray,page.words);
        QVERIFY(std::ranges::any_of(windows,[](const QRegion &crop) {
            return crop.contains(QPoint(15,18)) && crop.contains(QPoint(58,18)) && crop.contains(QPoint(86,18));
        }));
        page.words[0].text=page.words[0].originalText="¢";
        windows=processing::pageFormulaWindows(gray,page.words);
        QVERIFY(std::ranges::any_of(windows,[](const QRegion &crop) {
            return crop.contains(QPoint(15,18)) && crop.contains(QPoint(58,18));
        }));
        page.words.removeLast();
        page.words[1].text=page.words[1].originalText="(24),";
        windows=processing::pageFormulaWindows(gray,page.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(QPoint(15,18)) && windows[0].contains(QPoint(58,18)));
        page.words[0].reviewed=true;
        windows=processing::pageFormulaWindows(gray,page.words);
        QVERIFY(std::ranges::none_of(windows,[](const QRegion &crop){return crop.contains(QPoint(15,18));}));
    }

    void printedArrowCanExplainAGarbledComparison()
    {
        auto native=word(1,1,{4,5,84,26},"&*+>0");
        native.confidence=24;
        auto answer=word(1,1,{2,3,88,30},R"(\xi^{1-s}\to0)");
        answer.readingEngine="fastimr";
        const auto accepted=[&](const QImage &image) {
            return processing::plausiblePageFormula({native},{0},answer,image);
        };
        QImage gray(100,40,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(4,5,9,26,Qt::black);
        ink.fillRect(75,6,13,20,Qt::black);
        ink.fillRect(42,17,26,2,Qt::black);
        ink.end();
        QVERIFY(!accepted(gray)); // A minus on its own.
        ink.begin(&gray);
        ink.setPen(QPen(Qt::black,2));
        ink.drawLine(56,13,67,18);
        ink.drawLine(56,22,67,18);
        ink.end();
        QVERIFY(accepted(gray));
        auto comparison=word(1,1,{53,10,35,20},">0");
        comparison.confidence=48;
        const auto operand=word(1,1,{4,5,33,26},"(n)");
        auto pair=answer;
        pair.text=R"((n)\to0)";
        QVERIFY(processing::plausiblePageFormula({operand,comparison},{0,1},pair,gray));
        comparison.text="−0";
        QVERIFY(processing::plausiblePageFormula({operand,comparison},{0,1},pair,gray));
        comparison.text="-0";
        QVERIFY(processing::plausiblePageFormula({operand,comparison},{0,1},pair,gray));
        comparison.text=">0";
        comparison.bounds.setLeft(69); // The arrow belongs to a different token.
        QVERIFY(!processing::plausiblePageFormula({operand,comparison},{0,1},pair,gray));
        const auto sign=word(1,1,{50,10,14,20},"→");
        const auto target=word(1,1,{75,6,13,20},"0");
        auto joined=word(1,1,{4,5,84,26},"(n)→");
        QVERIFY(processing::plausiblePageFormula({joined,sign,target},{0,1,2},pair,gray));
        joined.bounds.setRight(48);
        QVERIFY(!processing::plausiblePageFormula({joined,sign,target},{0,1,2},pair,gray));
        answer.readingEngine="rapid-latex-ocr";
        QVERIFY(!accepted(gray));
        answer.readingEngine="fastimr-book";
        answer.confidence=85;
        QVERIFY(!accepted(gray));
        answer.confidence=95;
        native.text="x+y>0";
        QVERIFY(!accepted(gray)); // An independent plus must survive.
        native.text="x>0";
        ink.begin(&gray);
        ink.fillRect(40,14,17,8,Qt::white);
        ink.end();
        QVERIFY(!accepted(gray)); // Genuine inequality, no shaft.
        native.text="x-0";
        answer.text=R"(x\to0)";
        QVERIFY(!accepted(gray));
        native.text="x>0";
        answer.text="x>0";
        QVERIFY(accepted(gray));
    }

    void scriptNotationRequiresOneDisplacedGlyphAndUnchangedOperands()
    {
        QImage gray(117,64,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(6,16,20,24,Qt::black);
        ink.fillRect(31,8,14,18,Qt::black);
        ink.fillRect(57,21,26,3,Qt::black);
        ink.fillRect(57,30,26,3,Qt::black);
        ink.fillRect(92,16,18,24,Qt::black);
        ink.end();
        auto native=word(1,1,{6,8,104,32},"x^(a)=n");
        native.confidence=64;
        auto answer=word(1,1,{3,5,111,38},"x^{q}=n");
        answer.readingEngine="fastimr";
        answer.confidence=99;
        const auto accepted=[&] {
            return processing::plausiblePageFormula({native},{0},answer,gray);
        };
        QVERIFY(accepted());
        for (auto changed : {"x_{q}=n","x^{q}=m","y^{q}=n","x^{q}","x^{qr}=n","xq=n"}) {
            answer.text=changed;
            QVERIFY(!accepted());
        }
        answer.text="x^{q}=n";
        native.reviewed=true;
        QVERIFY(!accepted());
        native.reviewed=false;
        native.originalText="x^(z)=n";
        QVERIFY(!accepted());
        native.originalText=native.text;
        answer.confidence=80;
        QVERIFY(!accepted());
        answer.confidence=99;
        ink.begin(&gray);
        ink.fillRect(27,6,2,23,Qt::black);
        ink.fillRect(48,6,2,23,Qt::black);
        ink.end();
        QVERIFY(!accepted()); // Real parentheses around a printed exponent.
        ink.begin(&gray);
        ink.fillRect(26,5,30,46,Qt::white);
        ink.fillRect(31,22,14,18,Qt::black);
        ink.end();
        QVERIFY(!accepted()); // A baseline letter cannot be an exponent.
        native.text=native.originalText="T_(o)";
        answer.text="T_{a}";
        native.bounds=answer.bounds={4,8,44,45};
        QVERIFY(!accepted());
        ink.begin(&gray);
        ink.fillRect(31,22,14,18,Qt::white);
        ink.fillRect(31,30,14,18,Qt::black);
        ink.end();
        QVERIFY(accepted());
    }

    void nestedOperatorBoxesKeepTheCompleteCall()
    {
        for (const auto &sign : {QStringLiteral("="),QStringLiteral("→")}) {
            const auto page=reading({word(1,1,{7,11,101,25},"ϕ(n)"),
                                     word(1,1,{65,11,15,25},sign),
                                     word(1,1,{89,11,19,25},"0.")},{149,50});
            const auto windows=processing::pageFormulaWindows(scan(page),page.words);
            QCOMPARE(windows.size(),1);
            QVERIFY(windows[0].contains(QPoint(10,23)));
            QVERIFY(windows[0].contains(QPoint(68,23)));
            QVERIFY(windows[0].contains(QPoint(98,23)));
        }
    }

    void arrowAndTargetMissingFromNativeBoxes()
    {
        auto base=word(1,1,{50,12,24,26},"a");
        base.confidence=39;
        const auto page=reading({word(1,1,{3,13,35,20},"then"),base,
                                 word(1,1,{140,13,18,20},"as")},{166,52});
        auto gray=scan(page).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&gray);
        ink.fillRect(85,25,26,2,Qt::black);
        ink.fillRect(117,13,13,20,Qt::black);
        ink.end();
        const auto full=[&] {
            const auto areas=processing::pageFormulaWindows(gray,page.words);
            return std::ranges::any_of(areas,[](const QRegion &area){
                return area.contains(QPoint(51,21)) && area.contains(QPoint(128,26)) &&
                    !area.contains(QPoint(31,20)) && !area.contains(QPoint(142,20));
            });
        };
        auto answer=word(1,1,{48,10,84,30},R"(\xi^{1-s}\to0)");
        answer.readingEngine="fastimr-book";
        QVERIFY(!full());
        QVERIFY(!processing::plausiblePageFormula(page.words,{1},answer,gray));
        ink.begin(&gray);
        ink.setPen(QPen(Qt::black,2));
        ink.drawLine(99,21,110,26);
        ink.drawLine(99,30,110,26);
        ink.end();
        QVERIFY(full());
        QVERIFY(processing::plausiblePageFormula(page.words,{1},answer,gray));
        answer.confidence=79;
        QVERIFY(!processing::plausiblePageFormula(page.words,{1},answer,gray));
    }

    void formulaVerificationRequiresAUsableSourceSpan()
    {
        const auto answer=word(1,1,{10,10,90,25},"x=1");
        const auto blank=word(1,1,{10,10,90,25},"");
        QVERIFY(!processing::plausiblePageFormula({answer},{-1},answer));
        QVERIFY(!processing::plausiblePageFormula({answer},{0,1},answer));
        QVERIFY(!processing::plausiblePageFormula({blank},{0},answer));
    }

    void fractionInProseUsesTheInlineReader()
    {
        auto raw=reading({word(1,1,{134,55,14,20},"1"),word(1,2,{12,69,60,18},"Before"),
                          word(1,2,{82,69,32,18},"y="),word(1,2,{179,69,64,18},"after"),
                          word(1,3,{134,83,14,20},"2")},{260,190});
        const QRect bar(122,78,40,3);
        const auto gray=scan(raw,bar).convertToFormat(QImage::Format_Grayscale8);
        const auto spans=processing::pageInlineFractions(gray,raw.words);
        QCOMPARE(spans.size(),1);
        QCOMPARE(spans[0].bounds,QRect(80,53,84,52));
        QCOMPARE(spans[0].rule,bar);
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words).isEmpty());
        std::stop_source cancelled;
        cancelled.request_stop();
        QVERIFY(processing::pageInlineFractions(gray,raw.words,cancelled.get_token()).isEmpty());
        QVERIFY(processing::pageInlineFractions(scan(raw).convertToFormat(QImage::Format_Grayscale8),
                                                raw.words).isEmpty());
        raw.words[0].reviewed=true;
        QVERIFY(processing::pageInlineFractions(gray,raw.words).isEmpty());
        raw.words[0].reviewed=false;

        using Reader=processing::MathOcrEngine;
        const auto previous=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (previous.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",previous);
        });
        QFile runner(temporary.filePath("read-inline-fraction"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write(R"PY(#!/usr/bin/python3
import json,sys
assert '--inline' in sys.argv and '--display-only' not in sys.argv
assert json.load(open(sys.argv[3])) == [[80,53,164,105]]
from pathlib import Path
prime = chr(39) if Path(sys.argv[0]+'.prime').is_file() else ''
print(json.dumps([{'box':[80,53,84,52],'mode':'expression','confidence':.97,'text':'y'+prime+r'=\frac{1}{2}'}]))
)PY");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(runner.fileName()));
        Reader display(Reader::Backend::FastIMR), inText(Reader::Backend::FastIMRInline);
        QStringList warnings;
        QRegion protectedWords;
        processing::OcrOptions options;
        const auto result=processing::recognizeSmartBlocks(gray,options,{},false,{},true,&raw,&warnings,
            nullptr,&display,true,false,nullptr,&protectedWords,&inText);
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QVERIFY2(warnings.isEmpty(),qPrintable(warnings.join('\n')));
        QCOMPARE(text(*result),QStringList({"Before",R"(\(y=\frac{1}{2}\))","after"}));

        // The text reader saw the numerator first and attached y' to
        // "then". The result still belongs after that full word.
        QFile withPrime(runner.fileName()+".prime");
        QVERIFY(withPrime.open(QIODevice::WriteOnly));
        withPrime.close();
        raw.words[1]=word(1,2,{3,69,32,18},"First");
        raw.words[2]=word(1,2,{41,66,59,25},"theny’");
        raw.words.insert(3,word(1,2,{102,74,14,9},"="));
        auto joined=scan(raw,bar).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&joined);
        ink.fillRect(raw.words[2].bounds,Qt::white);
        for (int x : {41,49,57,65}) ink.fillRect(x,69,6,17,Qt::black);
        ink.fillRect(82,73,11,18,Qt::black);
        ink.fillRect(96,66,4,6,Qt::black);
        ink.end();
        const auto second=processing::recognizeSmartBlocks(joined,options,{},false,{},true,&raw,&warnings,
            nullptr,&display,true,false,nullptr,&protectedWords,&inText);
        QVERIFY2(second,qPrintable(second ? QString() : second.error().message));
        QVERIFY2(warnings.isEmpty(),qPrintable(warnings.join('\n')));
        QCOMPARE(text(*second),QStringList({"First","then",R"(\(y'=\frac{1}{2}\))","after"}));
    }

    void fractionRuleCanBeMistakenForAnAngle()
    {
        QImage gray(150,90,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        const QRect rule(80,40,36,4);
        QPainter ink(&gray);
        for (auto part : {QRect(16,33,18,19),QRect(42,36,30,3),QRect(42,43,30,3),
                          rule,QRect(89,11,20,19),QRect(90,49,17,25)})
            ink.fillRect(part,Qt::black);
        ink.end();
        auto source=word(1,1,{16,32,100,20},"x=>");
        source.confidence=20;
        auto numerator=word(1,1,{89,11,20,19},"1");
        auto answer=word(1,1,{14,9,104,67},R"(x=\frac{\pi}{2})");
        answer.readingEngine="fastimr";
        const auto valid=[&] {
            return processing::plausiblePageFormula({source,numerator},{0,1},answer,gray,rule);
        };
        QVERIFY(valid());
        QVERIFY(!processing::plausiblePageFormula({source,numerator},{0,1},answer,gray));
        answer.readingEngine="rapid-latex-ocr";
        QVERIFY(!valid());
        answer.readingEngine="fastimr";
        answer.confidence=89;
        QVERIFY(!valid());
        answer.confidence=97;
        source.confidence=92;
        QVERIFY(!valid());
        source.confidence=20;
        source.text="x>";
        QVERIFY(!valid());
        source.text="x=>";
        source.bounds.setRight(72);
        QVERIFY(!valid());
        source.bounds.setRight(115);
        numerator.text="=,";
        numerator.confidence=18;
        QVERIFY(valid());
        // A genuine inequality between the assignment and the rule
        // cannot be dropped even if OCR joined everything into one box.
        ink.begin(&gray);
        ink.fillRect(74,33,4,14,Qt::black);
        ink.end();
        QVERIFY(!valid());
        answer.bounds=QRect(78,9,54,67);
        answer.text=R"(\frac{\pi}{2}.)";
        source=word(1,1,{80,10,49,64},"ae");
        source.confidence=12;
        QVERIFY(processing::plausiblePageFormula({source},{0},answer,gray,rule));
        source.confidence=86;
        QVERIFY(!processing::plausiblePageFormula({source},{0},answer,gray,rule));
        source.confidence=12;
        source.bounds.setBottom(36);
        QVERIFY(!processing::plausiblePageFormula({source},{0},answer,gray,rule));
    }

    void displayScanPreservesSiblingsAndReviewedText()
    {
        auto raw=reading({word(1,1,{12,10,90,18},"First"),word(1,2,{134,55,14,20},"1"),
                          word(1,3,{82,69,32,18},"y="),word(1,4,{134,83,14,20},"2"),
                          word(1,5,{10,148,65,18},"Last")},{260,190});
        auto gray=scan(raw,{122,78,40,3}).convertToFormat(QImage::Format_Grayscale8);
        const auto boxes=processing::pageDisplayCandidates(gray,raw.words);
        QCOMPARE(boxes.size(),1);
        QCOMPARE(boxes.front(),QRect(80,53,84,52));
        std::stop_source cancelled;
        cancelled.request_stop();
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words,cancelled.get_token()).isEmpty());
        raw.words[1].reviewed=true;
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words).isEmpty());
        raw.words[1].reviewed=false;
        raw.words[1].text="X";
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words).isEmpty());
        raw.words[1].text=raw.words[1].originalText;
        raw.words[2].text="body";
        raw.words[2].originalText=raw.words[2].text;
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words).isEmpty());
    }

    void displayScanUsesSourceInkButKeepsOriginalWordProtections()
    {
        auto raw=reading({word(1,1,{6,5,45,9},"First"),word(1,2,{67,27,7,10},"1"),
                          word(1,3,{41,34,16,9},"y="),word(1,4,{67,41,7,10},"2"),
                          word(1,5,{5,74,32,9},"Last")},{130,95});
        auto gray=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        auto high=gray.scaled(gray.size()*2);
        QPainter ink(&high);
        ink.fillRect(123,78,40,3,Qt::black);
        ink.end();
        processing::OcrOptions settings;
        settings.inlineOriginal=gray;
        int calls=0;
        settings.inlineDetail=[&](std::stop_token) { ++calls; return high; };
        auto result=processing::pageEquations(gray,raw.words,settings,true,false);
        QVERIFY(!result.detail.isNull());
        QCOMPARE(result.displays,QList<QRect>({QRect(40,26,43,26)}));
        QVERIFY(result.fractions.isEmpty());
        raw.words[1].reviewed=true;
        QVERIFY(processing::pageEquations(gray,raw.words,settings,true,false).displays.isEmpty());
        std::stop_source cancelled;
        cancelled.request_stop();
        processing::pageEquations(gray,raw.words,settings,true,false,cancelled.get_token());
        processing::pageEquations(gray,raw.words,settings,false,false);
        QCOMPARE(calls,2);
        raw.words[1].reviewed=false;
        high=high.copy(0,0,259,190);
        result=processing::pageEquations(gray,raw.words,settings,true,false);
        QVERIFY(result.detail.isNull());
        QCOMPARE(result.displays,processing::pageDisplayCandidates(gray,raw.words));
    }

    void completeProductCanReplaceAnAutomaticMixedHintOnlyWithAllItsInk()
    {
        QImage gray(220,90,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(100,30,35,20,Qt::black);
        ink.end();
        const QRegion crop(QRect(55,25,90,30));
        // The old hint extends one pixel past the bottom of its paragraph.
        // Only blank padding may cross that boundary.
        const core::ImageRegion parent{"paragraph",{5,5,205,54},{},false,"mixed",true,"text"};
        const core::ImageRegion hint{"old",{95,20,45,40},{},false,"mixed",true,"inline_formula"};
        QVector<core::ImageRegion> blocks{parent,hint};
        // Whitespace alone is no reason to replace the previous hint.
        QVERIFY(processing::reservePageFormulas(blocks,{crop},gray).isEmpty());
        ink.begin(&gray);
        ink.fillRect(60,30,30,20,Qt::black);
        ink.end();
        QCOMPARE(processing::reservePageFormulas(blocks,{crop},gray),QVector<int>({1}));
        QCOMPARE(blocks.size(),2);
        QCOMPARE(blocks[1].id,hint.id);
        QCOMPARE(blocks[1].shape(),crop);
        QVERIFY(processing::isScannedFormula(blocks[1]));
        QVERIFY(processing::reservePageFormulas(blocks,{crop},gray).isEmpty());
        for (int guard=0;guard<7;++guard) {
            blocks={parent,hint};
            if (guard==0) blocks[0].autoDetected=false;
            if (guard==1) blocks[1].autoDetected=false;
            if (guard==2) blocks[1].notText=true;
            if (guard==3) blocks[1].roleOverride="caption";
            if (guard==4) blocks[1].content="math";
            if (guard==5) blocks[1].language="deu";
            if (guard==6) blocks.append({"manual",{57,26,10,26},{},false,"math"});
            QVERIFY(processing::reservePageFormulas(blocks,{crop},gray).isEmpty());
            QCOMPARE(blocks[1].bounds,hint.bounds);
        }
        blocks={parent,hint};
        gray.setPixelColor(105,59,Qt::black);
        QVERIFY(processing::reservePageFormulas(blocks,{crop},gray).isEmpty());
        QCOMPARE(blocks[1].bounds,hint.bounds);
        gray.setPixelColor(105,59,Qt::white);
        gray.setPixelColor(105,23,Qt::black);
        QVERIFY(processing::reservePageFormulas(blocks,{crop},gray).isEmpty());
        QCOMPARE(blocks[1].bounds,hint.bounds);
    }

    void sourceWindowsRespectNeighboursAndManualBlocks()
    {
        processing::PageEquations scan;
        const QRegion fine(QRect(8,10,120,23)), line(QRect(12,30,65,21));
        scan.fineWindows.append(fine);
        const auto windows=scan.inlineWindows({line});
        QCOMPARE(windows.size(),2);
        QCOMPARE(windows[0],line);
        QCOMPARE(windows[1],fine-line);
        QVector<core::ImageRegion> blocks;
        processing::reservePageFormulas(blocks,windows);
        QCOMPARE(blocks.size(),2);
        blocks.clear();
        core::ImageRegion manual;
        manual.content="math";
        manual.bounds=QRect(100,31,20,20);
        blocks.append(manual);
        processing::reservePageFormulas(blocks,windows);
        QCOMPARE(blocks.size(),2);
        QCOMPARE(blocks.last().shape(),line);
    }

    void displayScanSeparatesAnEquationNumberOnlyOnce()
    {
        auto raw=reading({word(1,1,{12,10,90,18},"First"),word(1,2,{24,68,25,18},"(2)"),
                          word(1,3,{66,54,132,48},"y=sinx"),word(1,4,{10,148,65,18},"Last")},{280,190});
        for (const int left : {24,216}) {
            raw.words[1].bounds.moveLeft(left);
            const auto gray=scan(raw).convertToFormat(QImage::Format_Grayscale8);
            const auto boxes=processing::pageDisplayCandidates(gray,raw.words);
            QCOMPARE(boxes.size(),1);
            QCOMPARE(boxes.front(),QRect(64,52,136,52));
        }
    }

    void displayScanKeepsARaisedFractionAndNeighboringLimit()
    {
        auto raw=reading({word(1,1,{12,10,90,20},"First"),word(1,2,{81,72,12,10},"n"),
                          word(1,2,{118,60,8,16},"1"),word(1,3,{40,88,67,39},"sum"),
                          word(1,3,{116,88,11,15},"3"),word(1,4,{10,148,65,20},"Last")},{240,190});
        // A 5-pixel gap below the rule divides two horizontal ink bands.
        auto gray=scan(raw,{112,81,20,2}).convertToFormat(QImage::Format_Grayscale8);
        const auto boxes=processing::pageDisplayCandidates(gray,raw.words);
        QCOMPARE(boxes.size(),1);
        QCOMPARE(boxes.first(),QRect(38,58,96,71));
        gray=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        const auto withoutRule=processing::pageDisplayCandidates(gray,raw.words);
        QCOMPARE(withoutRule.size(),1);
        QCOMPARE(withoutRule.first(),QRect(38,86,91,43));
    }

    void displayScanKeepsAFinalFunctionArgument()
    {
        auto raw=reading({word(1,1,{12,10,90,18},"First"),word(1,2,{66,54,132,48},"lim"),
                          word(1,2,{209,58,25,24},"(x)"),word(1,3,{10,148,65,18},"Last")},{280,190});
        auto boxes=processing::pageDisplayCandidates(scan(raw).convertToFormat(QImage::Format_Grayscale8),
                                                      raw.words);
        QCOMPARE(boxes.size(),1);
        QCOMPARE(boxes.front(),QRect(64,52,172,52));
        raw.words[2].bounds.moveLeft(219);
        boxes=processing::pageDisplayCandidates(scan(raw).convertToFormat(QImage::Format_Grayscale8),raw.words);
        QCOMPARE(boxes.size(),1);
        QCOMPARE(boxes.front(),QRect(64,52,136,52));
    }

    void displayScanFindsIsolatedEqualityBeforeInlineSplitting()
    {
        auto raw=reading({word(1,1,{12,10,90,18},"First"),word(1,2,{24,68,25,18},"(1)"),
                          word(1,2,{64,68,53,18},"a+b"),word(1,2,{154,68,48,18},"c-d"),
                          word(1,3,{10,148,65,18},"Last")},{280,190});
        auto gray=scan(raw,{126,73,18,2}).convertToFormat(QImage::Format_Grayscale8);
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words).isEmpty());
        QPainter ink(&gray);
        ink.fillRect(126,79,18,2,Qt::black);
        ink.end();
        const auto boxes=processing::pageDisplayCandidates(gray,raw.words);
        QCOMPARE(boxes.size(),1);
        QCOMPARE(boxes.first(),QRect(62,66,142,22));
        raw.words[2].reviewed=true;
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words).isEmpty());
        raw.words[2].reviewed=false;
        raw.words[1].text=raw.words[1].originalText="for";
        QVERIFY(processing::pageDisplayCandidates(gray,raw.words).isEmpty());
    }

    void speculativeFallbackRequiresACompleteFormula()
    {
        QImage gray(140,90,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        auto answer=word(1,1,{30,30,80,30},{});
        const auto valid=[&](const QString &tex) {
            answer.text=tex;
            return processing::plausiblePageFallback(gray,answer);
        };
        QVERIFY(!valid("a=b"));
        QPainter ink(&gray);
        for (auto part : {QRect(30,34,10,22),QRect(52,41,20,3),QRect(52,47,20,3),QRect(85,34,10,22)})
            ink.fillRect(part,Qt::black);
        ink.end();
        for (auto tex : {"a=b", "a-b", "a'", R"(a\cdot b)", R"(\sin x)", "x^{k}", R"(\frac{a}{b})",
                         R"(x\in[a,b))", R"(\{x,y\})", R"(\left|x\right|=1)", R"(\Delta y=2\pi.)",
                         R"(\int_{a}^{x}f(t)dt)", R"(z={\textstyle{\frac{a}{b}}})",
                         R"(\dim V=n)", R"(y=\mathrm{cos}^{2}x)", R"(a+\cdot\cdot\cdot+b)"})
            QVERIFY2(valid(tex),tex);
        for (auto tex : {"a=", "a+.", "=0", "x_1(", "x=|", "a[b)", R"(\{x,y)", R"(T:V\to)",
                         R"(\mathrm{when})", R"(y=\cos:)", "3.2(a)", "(23)", R"(\begin{array}{c}x\\y\end{array})",
                         R"(y=\int_{a}^{x})", R"(\sum_{i=1}^{n}.)", "y=x+y+z+w+t+u+r",
                         R"(\scriptstyle\Gamma_{n})", R"(u{\stackrel{*}{\mathrm{H}}}\ W)",
                         R"(x+\cdot\cdot\cdot\cdot+y)", R"(x\1-y)", R"(y=\lnot\\)",
                         R"(\mathbf{i}.\ \mathbf{e}.\ x=5.)", R"({\mathfrak{I}}_{j})",
                         R"(\Delta x\cdot{\mathrm{~lim}})"})
            QVERIFY2(!valid(tex),tex);
        answer.text=R"({\textbf{a}}_{\theta})";
        QVERIFY(!processing::plausiblePageFallback(gray,answer,3));
        answer.text=R"(\mathrm{unless}\cdot s=1.\mathrm{If}.s>1)";
        QVERIFY(!processing::plausiblePageFallback(gray,answer,2));
        // A tight crop is fine until a cut crosses a stroke.
        ink.begin(&gray);
        ink.fillRect(29,34,1,16,Qt::black);
        ink.end();
        QVERIFY(!valid("a=b"));
        ink.begin(&gray);
        ink.fillRect(29,34,1,16,Qt::white);
        ink.fillRect(85,28,10,7,Qt::black);
        ink.end();
        QVERIFY(!valid("a=b"));
        // Do not supply an imaginary operand to either side of "=".
        answer.bounds=QRect(30,30,46,30);
        QVERIFY(!valid("a=b"));
        answer.bounds=QRect(46,27,64,33);
        QVERIFY(!valid("a=b"));
    }

    void speculativeFallbackChecksDivisionAndSpaceBetweenRows()
    {
        QImage gray(140,90,QImage::Format_Grayscale8);
        auto answer=word(1,1,{10,10,110,68},R"(\sigma n/\gamma)");
        for (const int shift : {4,16}) {
            gray.fill(Qt::white);
            QPainter ink(&gray);
            ink.fillRect(22,33,24,21,Qt::black);
            ink.fillRect(85,33,22,32,Qt::black);
            ink.setPen(QPen(Qt::black,3));
            ink.drawLine(58,57,58+shift,22);
            ink.end();
            QCOMPARE(processing::plausiblePageFallback(gray,answer),shift==16);
        }
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(47,12,16,12,Qt::black);
        ink.end();
        answer.text=R"({\cal Q}_{\eta}=1)";
        QVERIFY(!processing::plausiblePageFallback(gray,answer));
        ink.begin(&gray);
        ink.fillRect(33,62,18,12,Qt::black);
        ink.end();
        answer.text=R"(\Pi_{1,x}^{1})";
        QVERIFY(!processing::plausiblePageFallback(gray,answer));
    }

    void automaticRetryHonorsManualCrops()
    {
        using Reader=processing::MathOcrEngine;
        const auto previous=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (previous.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",previous);
        });
        QFile runner(temporary.filePath("retry-formula"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write(R"PY(#!/usr/bin/python3
import json,sys
boxes=json.load(open(sys.argv[3]))
print(json.dumps([{'box':[l,t,r-l,b-t],'mode':'rapid-latex-ocr','text':'x='} for l,t,r,b in boxes]))
)PY");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(runner.fileName()));
        auto raw=reading({word(1,1,{10,10,50,12},"x=0")},{120,50});
        Reader provider(Reader::Backend::FastIMR);
        core::ImageRegion block{"formula",raw.words[0].bounds,"rus",false,"math",true};
        const auto read=[&] {
            return processing::recognizeSmartBlocks(scan(raw),{.language="rus"},{block},false,{},false,
                                                     &raw,nullptr,nullptr,&provider);
        };
        const auto automatic=read();
        QVERIFY2(automatic,qPrintable(automatic ? QString() : automatic.error().message));
        QCOMPARE(text(*automatic),text(raw));
        QVERIFY(!automatic->words[0].layoutBlock);
        block.autoDetected=false;
        const auto manual=read();
        QVERIFY2(manual,qPrintable(manual ? QString() : manual.error().message));
        QCOMPARE(text(*manual),QStringList{"x="});
        QCOMPARE(manual->words[0].readingEngine,"rapid-latex-ocr");
    }

    void confirmedDisplayIsReadOnceBeforeInlineWindows()
    {
        using Reader=processing::MathOcrEngine;
        const auto previous=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (previous.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",previous);
        });
        QFile runner(temporary.filePath("read-display"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write(R"PY(#!/usr/bin/python3
import json,sys
assert '--display-only' in sys.argv and '--local-fallback' not in sys.argv
assert json.load(open(sys.argv[3])) == [[80,53,164,105]]
print(json.dumps([{'box':[80,53,84,52],'mode':'display','confidence':.96,'text':r'y=\frac{1}{2}'}]))
)PY");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(runner.fileName()));
        auto raw=reading({word(1,1,{12,10,90,18},"First"),word(1,2,{134,55,14,20},"1"),
                          word(1,3,{82,69,32,18},"y="),word(1,4,{134,83,14,20},"2"),
                          word(1,5,{10,148,65,18},"Last")},{260,190});
        const auto image=scan(raw,{122,78,40,3});
        Reader display(Reader::Backend::FastIMR), inText(Reader::Backend::FastIMRInline);
        QStringList warnings;
        QRegion protectedWords;
        processing::OcrOptions options;
        options.language=raw.language;
        options.history=std::make_shared<processing::RecognitionRecorder>("source",QJsonObject{});
        const auto result=processing::recognizeSmartBlocks(image,options,{},false,{},true,&raw,&warnings,
            nullptr,&display,true,false,nullptr,&protectedWords,&inText);
        QVERIFY2(result,qPrintable(result ? QString() : result.error().message));
        QVERIFY2(warnings.isEmpty(),qPrintable(warnings.join('\n')));
        QCOMPARE(text(*result),QStringList({"First",R"(y=\frac{1}{2})","Last"}));
        const auto history=options.history->snapshot();
        QCOMPARE(history.runs.size(),1);
        QCOMPARE(history.runs[0].role,QStringLiteral("display-scan"));
        QVERIFY(!inText.supportsDisplayScan());
    }

    void pageScanChecksTheInkBeforeOpeningAnUnmatchedList()
    {
        auto raw=reading({word(1,1,{4,15,56,30},"when"),word(1,1,{79,15,22,30},"{,"),
                          word(1,1,{123,14,12,38},"/"),word(1,1,{159,15,24,32},">"),
                          word(1,1,{199,13,34,30},"№"),word(1,1,{260,15,56,30},"then")},{330,70});
        raw.words[1].confidence=4;
        raw.words[2].confidence=42;
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(79,13,58,40,Qt::white);
        ink.fillRect(79,15,11,27,Qt::black);
        ink.fillRect(95,35,6,10,Qt::black);
        ink.fillRect(114,23,19,29,Qt::black);
        ink.end();
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        ink.begin(&image);
        ink.fillRect(129,14,6,6,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        for (int i=0;i<raw.words.size();++i)
            QCOMPARE(windows.first().contains(raw.words[i].bounds.center()),i>0 && i<5);
        auto formula=word(1,1,windows.first().boundingRect(),"i,j>N");
        formula.readingEngine="fastimr";
        const auto accepts=[&]{return processing::plausiblePageFormula(raw.words,{1,2,3,4},formula);};
        QVERIFY(accepts());
        formula.text="i>N";
        QVERIFY(!accepts());
        formula.text="i,j<N";
        QVERIFY(!accepts());
        raw.words[1].confidence=87;
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
    }

    void pageScanKeepsTheDotWhenOCRJoinsListAndComparison()
    {
        auto raw=reading({word(1,1,{4,15,56,30},"when"),word(1,2,{129,14,6,6},"E"),
                          word(1,1,{79,15,104,37},"#,/>"),word(1,1,{199,13,34,30},"№"),
                          word(1,1,{260,15,56,30},"then")},{330,70});
        raw.words[1].confidence=48;
        raw.words[2].confidence=4;
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(79,13,62,40,Qt::white);
        ink.fillRect(79,15,11,27,Qt::black);
        ink.fillRect(95,35,6,10,Qt::black);
        ink.fillRect(114,23,19,29,Qt::black);
        ink.fillRect(141,15,18,37,Qt::white);
        ink.end();
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        ink.begin(&image);
        ink.fillRect(raw.words[1].bounds,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(raw.words[1].bounds.center()));
        auto formula=word(1,1,windows.first().boundingRect(),"i,j>N");
        formula.readingEngine="fastimr-book";
        QVERIFY(processing::plausiblePageFormula(raw.words,{1,2,3},formula));
        formula.text="i>N";
        QVERIFY(!processing::plausiblePageFormula(raw.words,{1,2,3},formula));
    }

    void pageScanChecksTheInkBeforeClosingAnIndexedGroup()
    {
        auto raw=reading({word(1,1,{4,15,41,20},"when"),word(1,1,{61,14,54,30},"(C"),
                          word(1,1,{135,15,45,20},"then")},{200,60});
        raw.words[1].confidence=52;
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(raw.words[1].bounds,Qt::white);
        ink.fillRect(61,14,8,26,Qt::black);
        ink.fillRect(70,15,18,20,Qt::black);
        ink.fillRect(89,31,7,10,Qt::black);
        ink.fillRect(107,31,7,13,Qt::black);
        ink.end();
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        ink.begin(&image);
        ink.fillRect(97,14,8,26,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(QPoint(113,43)));
    }

    void pageScanSeparatesAConjunctionFromARaisedPair()
    {
        auto raw=reading({word(1,1,{8,25,20,19},"и"),word(1,1,{48,16,40,41},"(С)"),
                          word(1,1,{110,20,90,35},"фигуры")},{210,85});
        raw.words[1].confidence=21;
        auto image=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&image);
        ink.fillRect(raw.words[1].bounds,Qt::white);
        ink.fillRect(48,16,28,41,Qt::black);
        ink.fillRect(77,21,11,14,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(!windows.first().contains(raw.words[0].bounds.center()));
        QVERIFY(windows.first().contains(QPoint(82,30)));
        auto reading=word(1,1,windows.first().boundingRect(),R"(Q^{\nu})");
        reading.readingEngine="fastimr";
        const auto accepts=[&]{return processing::plausiblePageFormula(raw.words,{1},reading,image);};
        QVERIFY(!accepts());
        reading.confidence=99;
        QVERIFY(accepts());
        // A genuine pair of parentheses has two full-height sides.
        ink.begin(&image);
        ink.fillRect(raw.words[1].bounds,Qt::white);
        for (int x : {48,63,82}) ink.fillRect(x,16,6,41,Qt::black);
        ink.end();
        QVERIFY(!accepts());
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
    }

    void pageScanSeparatesAnIndexFromSentencePunctuation()
    {
        auto raw=reading({word(1,1,{5,20,36,20},"with"),word(1,1,{53,25,24,20},"x,"),
                          word(1,1,{90,20,35,20},"and"),word(1,1,{135,13,22,27},"A?"),
                          word(1,1,{175,20,42,20},"then"),word(1,1,{232,25,20,19},"x,"),
                          word(1,1,{268,20,40,20},"when"),word(1,1,{319,20,24,24},"By")},
                          {360,65});
        auto image=scan(raw);
        QPainter ink(&image);
        for (int i : {1,3,5,7}) ink.fillRect(raw.words[i].bounds,Qt::white);
        ink.fillRect(53,25,13,15,Qt::black);
        ink.fillRect(68,32,9,13,Qt::black);   // x with a full subscript
        ink.fillRect(135,20,13,20,Qt::black);
        ink.fillRect(150,13,7,12,Qt::black);  // A with a superscript
        ink.fillRect(232,25,13,15,Qt::black);
        ink.fillRect(247,35,5,9,Qt::black);   // x with a bold comma
        ink.fillRect(319,20,11,20,Qt::black);
        ink.fillRect(332,25,11,19,Qt::black); // y descends below the line
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),2);
        QVERIFY(windows[0].contains(QPoint(71,44)));
        QVERIFY(windows[1].contains(QPoint(152,14)));
        raw.words[1].reviewed=true;
        QCOMPARE(processing::pageFormulaWindows(image,raw.words).size(),1);
    }

    void pageScanRequiresAnIndexAndASeparateStopBeyondTheBox()
    {
        auto raw=reading({word(1,1,{4,15,41,20},"when"),word(1,1,{61,15,20,20},"0,"),
                          word(1,1,{125,15,45,20},"then")},{200,60});
        raw.words[1].confidence=64;
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(83,31,8,13,Qt::black);
        ink.end();
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        ink.begin(&image);
        ink.fillRect(96,19,4,4,Qt::black);
        ink.fillRect(96,31,4,6,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(QPoint(98,36)));
        auto answer=word(1,1,windows.first().boundingRect(),"D_{\\rho};");
        answer.readingEngine="fastimr";
        QVERIFY(!processing::plausiblePageFormula(raw.words,{1},answer));
        answer.readingEngine="fastimr-book";
        QVERIFY(processing::plausiblePageFormula(raw.words,{1},answer));
        answer.text="D_{\\rho}";
        QVERIFY(!processing::plausiblePageFormula(raw.words,{1},answer));
        raw.words[1].reviewed=true;
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
    }

    void pageScanKeepsTheDotOfAnIndexSeparateFromPunctuation()
    {
        auto raw=reading({word(1,1,{5,20,36,20},"with"),word(1,1,{53,25,20,20},"c;"),
                          word(1,1,{90,20,35,20},"and"),word(1,1,{135,25,20,20},"c;"),
                          word(1,1,{175,20,42,20},"then")},{230,65});
        auto image=scan(raw);
        QPainter ink(&image);
        for (int i : {1,3}) {
            const auto &box=raw.words[i].bounds;
            ink.fillRect(box,Qt::white);
            ink.fillRect(box.left(),25,13,15,Qt::black);
            ink.fillRect(box.left()+15,36,5,9,Qt::black);
            ink.fillRect(box.left()+17,i==1 ? 31 : 25,3,3,Qt::black);
        }
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(QPoint(71,32)));
        QVERIFY(windows[0].contains(QPoint(70,44)));
    }

    void pageScanSeparatesGreyEdgesOfProseAndAnOperand()
    {
        const auto token=word(1,1,{8,12,73,36},"andy");
        QImage gray(140,72,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(8,21,34,18,Qt::black);
        ink.fillRect(43,12,18,27,Qt::black);
        ink.fillRect(63,21,18,27,Qt::black);
        ink.fillRect(61,37,1,1,QColor(145,145,145));
        ink.fillRect(62,21,1,1,QColor(145,145,145));
        ink.end();
        const auto split=processing::attachedProse(gray,token);
        QVERIFY(split);
        QCOMPARE(split->prefix.text,QString("and"));
        QCOMPARE(split->prefix.bounds,QRect(8,12,53,27));
        QCOMPARE(split->letter,QChar('y'));
        const auto standalone=reading({token,word(1,1,{92,14,42,27},"runs")},gray.size());
        QVERIFY(processing::pageFormulaWindows(gray,standalone.words).isEmpty());
    }

    void pageScanSeparatesADottedIndexOnlyWithItsPrintedEquality()
    {
        auto raw=reading({word(1,1,{10,10,75,27},"First"),word(1,2,{36,75,109,28},"fore"),
                          word(1,2,{170,76,23,32},"1,"),word(1,2,{212,76,27,32},"2,"),
                          word(1,3,{10,151,72,27},"Last"),word(1,3,{101,151,53,27},"line")},{290,210});
        raw.words[1].confidence=44;
        auto gray=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&gray);
        ink.fillRect(raw.words[1].bounds,Qt::white);
        ink.fillRect(36,75,11,27,Qt::black);
        ink.fillRect(49,84,15,18,Qt::black);
        ink.fillRect(66,84,13,18,Qt::black);
        ink.fillRect(97,84,8,19,Qt::black);
        ink.fillRect(101,75,5,5,Qt::black);
        ink.fillRect(125,87,20,2,Qt::black);
        QVERIFY(!processing::attachedProse(gray,raw.words[1]));
        ink.fillRect(125,95,20,2,Qt::black);
        const auto split=processing::attachedProse(gray,raw.words[1]);
        QVERIFY(split);
        QVERIFY(split->printedAssignment);
        QCOMPARE(split->letter,QChar('i'));
        QCOMPARE(split->prefix.text,QStringLiteral("for"));
        QCOMPARE(split->prefix.bounds,QRect(36,75,43,27));
        QCOMPARE(split->variable,QRect(97,75,9,28));
        const auto boxes=processing::pageDisplayCandidates(gray,raw.words);
        QCOMPARE(boxes.size(),1);
        QVERIFY(!boxes.front().intersects(split->prefix.bounds));
        QVERIFY(boxes.front().contains(split->variable));
        ink.fillRect(101,75,5,5,Qt::white);
        QVERIFY(!processing::attachedProse(gray,raw.words[1]));
        ink.fillRect(101,75,5,5,Qt::black);
        ink.end();
        raw.words[1].confidence=95;
        QVERIFY(!processing::attachedProse(gray,raw.words[1]));
        raw.words[1].text=raw.words[1].originalText="fori=";
        const auto windows=processing::pageFormulaWindows(gray,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(!windows.first().intersects(split->prefix.bounds));
        QVERIFY(windows.first().contains(raw.words[3].bounds.center()));
    }

    void pageScanRecoversAPlusInsideAnOverlappingWord()
    {
        auto raw=reading({word(1,1,{12,22,82,24},"№M--"),word(1,1,{78,27,17,17},"n"),
                          word(1,1,{108,23,42,20},"=v"),word(1,1,{178,23,58,20},"then")},
                         {250,64});
        raw.words[0].confidence=21;
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(raw.words[0].bounds,Qt::white);
        ink.fillRect(12,23,22,20,Qt::black);
        ink.fillRect(41,32,28,2,Qt::black);
        ink.fillRect(raw.words[1].bounds,Qt::black);
        ink.end();
        const auto coversSum=[&] {
            const auto spans=processing::pageFormulaWindows(image,raw.words);
            return std::ranges::any_of(spans,[](const auto &span){
                return span.contains(QPoint(15,35)) && span.contains(QPoint(55,32)) &&
                    span.contains(QPoint(88,33)) && span.contains(QPoint(128,33)) &&
                    !span.contains(QPoint(180,35));
            });
        };
        QVERIFY(!coversSum());
        ink.begin(&image);
        ink.fillRect(54,21,2,24,Qt::black);
        ink.end();
        QVERIFY(coversSum());
        raw.words[0].reviewed=true;
        QVERIFY(!coversSum());
    }

    void pageScanAccountsForBothStarsOfOneDetachedWord()
    {
        using Reader=processing::MathOcrEngine;
        auto raw=reading({word(1,1,{134,25,84,11},"ab"),word(1,2,{12,40,70,23},"Before"),
                          word(1,2,{105,36,40,35},"Ez"),word(1,2,{159,43,13,16},"и"),
                          word(1,2,{180,36,39,35},"Ej"),word(1,2,{244,40,70,23},"after")},{330,106});
        raw.words[0].confidence=12;
        raw.words[2].confidence=raw.words[4].confidence=42;
        auto image=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&image);
        for (int i : {0,2,4}) ink.fillRect(raw.words[i].bounds,Qt::white);
        for (int x : {105,180}) {
            ink.fillRect(x,36,27,28,Qt::black);
            ink.fillRect(x+29,25,9,10,Qt::black);
            ink.fillRect(x+30,57,9,14,Qt::black);
        }
        ink.end();
        QVector<processing::SharedScripts> shared;
        const auto windows=processing::pageFormulaWindows(image,raw.words,{},&shared);
        QCOMPARE(windows.size(),2);
        QCOMPARE(shared.size(),1);
        QCOMPARE(shared.first().word,raw.words[0].bounds);
        for (const auto &w : windows) QVERIFY(!w.intersects(raw.words[3].bounds));
        const auto previous=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (previous.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",previous);
        });
        QFile runner(temporary.filePath("read-shared-script"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write(R"PY(#!/usr/bin/python3
import json,sys
results=[]
for x,y,r,b in json.load(open(sys.argv[3])):
    tex=r'E_{i}^{\ast}' if x<150 else r'E_{j}^{\ast}'
    results.append({'box':[x,y,r-x,b-y],'mode':'inline-book','confidence':.99,'text':tex})
print(json.dumps(results))
)PY");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(runner.fileName()));
        Reader inText(Reader::Backend::FastIMRInline);
        QRegion excluded;
        const auto run=[&]{return processing::recognizeSmartBlocks(image,{.language="eng"},{},false,{},true,
            &raw,nullptr,nullptr,&inText,true,false,nullptr,&excluded,&inText);};
        const auto result=run();
        QVERIFY(result);
        QCOMPARE(text(*result),QStringList({"Before",R"(\(E_{i}^{\ast}\))","и",R"(\(E_{j}^{\ast}\))","after"}));
        excluded=QRect(180,20,43,55);
        const auto partial=run();
        QVERIFY(partial);
        QVERIFY(text(*partial).contains("ab"));
        raw.words[0].reviewed=true;
        shared.clear();
        processing::pageFormulaWindows(image,raw.words,{},&shared);
        QVERIFY(shared.isEmpty());
    }

    void pageScanReattachesAnIsolatedStarAndPreservesTheFollowingWord()
    {
        using Reader=processing::MathOcrEngine;
        auto raw=reading({word(1,1,{138,25,11,11},"*"),word(1,2,{12,42,76,23},"Before"),
                          word(1,2,{110,36,80,35},"Ези"),word(1,2,{220,42,70,23},"after")},{306,106});
        raw.words[0].confidence=25;
        raw.words[2].confidence=62;
        auto image=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&image);
        ink.fillRect(raw.words[2].bounds,Qt::white);
        ink.fillRect(110,36,27,28,Qt::black);
        ink.fillRect(140,57,10,14,Qt::black);
        ink.fillRect(171,45,19,20,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(raw.words[0].bounds.center()));
        QVERIFY(windows[0].contains(QPoint(143,68)));
        QVERIFY(!windows[0].contains(QPoint(174,49)));
        QVector<core::ImageRegion> blocks;
        processing::reservePageFormulas(blocks,windows);
        const auto previous=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (previous.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",previous);
        });
        QFile runner(temporary.filePath("read-attached-script"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write(R"PY(#!/usr/bin/python3
import json,sys
assert '--inline' in sys.argv
(x,y,r,b),=json.load(open(sys.argv[3]))
assert y<=25 and b>=71 and r<171
print(json.dumps([{'box':[x,y,r-x,b-y],'mode':'inline-book','confidence':.99,'text':r'E_{i}^{\ast}'}]))
)PY");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(runner.fileName()));
        Reader inText(Reader::Backend::FastIMRInline);
        QStringList warnings;
        const auto result=processing::recognizeSmartBlocks(image,{.language="eng"},blocks,false,{},true,
            &raw,&warnings,nullptr,&inText);
        QVERIFY(result);
        QVERIFY2(warnings.isEmpty(),qPrintable(warnings.join('\n')));
        QCOMPARE(text(*result),QStringList({"Before",R"(\(E_{i}^{\ast}\))","и","after"}));
        QCOMPARE(result->words[2].bounds,QRect(171,45,19,20));
        // Two separate OCR rows claim the capital. The iteration order
        // of the blocks must not determine where the asterisk goes.
        auto ambiguous=raw.words;
        auto other=word(1,3,{110,41,61,23},"Ez");
        other.confidence=48;
        ambiguous.append(other);
        for (const auto &w : processing::pageFormulaWindows(image,ambiguous))
            QVERIFY(!w.contains(raw.words[0].bounds.center()));
        raw.words[0].reviewed=true;
        for (const auto &w : processing::pageFormulaWindows(image,raw.words))
            QVERIFY(!w.contains(raw.words[0].bounds.center()));
    }

    void pageScanKeepsTheBracketClosingASentence()
    {
        using Reader=processing::MathOcrEngine;
        auto raw=reading({word(1,1,{8,20,44,26},"with"),word(1,1,{68,17,60,30},"(z,z)"),
                          word(1,1,{143,24,17,10},"="),word(1,1,{179,16,44,32},"0.]")},{241,66});
        auto image=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&image);
        ink.fillRect(raw.words.last().bounds,Qt::white);
        ink.fillRect(179,17,16,26,Qt::black);
        ink.fillRect(203,39,5,5,Qt::black);
        ink.fillRect(215,16,8,32,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(QPoint(205,41)));
        QVERIFY(!windows[0].contains(QPoint(215,41)));
        QVector<core::ImageRegion> blocks;
        processing::reservePageFormulas(blocks,windows);
        const auto previous=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (previous.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",previous);
        });
        QFile runner(temporary.filePath("read-condition"));
        QVERIFY(runner.open(QIODevice::WriteOnly));
        runner.write(R"PY(#!/usr/bin/python3
import json,sys
(x,y,r,b),=json.load(open(sys.argv[3]))
assert r<=215
print(json.dumps([{'box':[x,y,r-x,b-y],'mode':'inline-book','confidence':.99,'text':'(z,z)=0.'}]))
)PY");
        runner.close();
        QVERIFY(runner.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(runner.fileName()));
        Reader inText(Reader::Backend::FastIMRInline);
        QStringList warnings;
        const auto result=processing::recognizeSmartBlocks(image,{.language="eng"},blocks,false,{},true,
            &raw,&warnings,nullptr,&inText);
        QVERIFY(result);
        QVERIFY2(warnings.isEmpty(),qPrintable(warnings.join('\n')));
        QCOMPARE(text(*result),QStringList({"with",R"(\((z,z)=0.\))","]"}));
        QCOMPARE(result->words.last().bounds,QRect(215,16,8,32));
        raw.words[1].text=raw.words[1].originalText="[(z,z)";
        const auto balanced=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(balanced.size(),1);
        QVERIFY(balanced[0].contains(QPoint(215,41)));
        raw.words.last().reviewed=true;
        QVERIFY(!processing::trailingDelimiter(image,raw.words.last()));
    }

    void pageScanPreservesTextJoinedToAnIndexedCapital()
    {
        auto source=word(1,1,{10,15,113,40},"словоС,,");
        QImage gray(150,80,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        for (int i=0;i<5;++i) ink.fillRect(10+i*12,24,9,20,Qt::black);
        ink.fillRect(79,15,23,29,Qt::black);
        ink.fillRect(104,40,9,14,Qt::black);
        ink.fillRect(118,39,5,9,Qt::black);
        const auto parts=processing::attachedProse(gray,source);
        QVERIFY(parts);
        QCOMPARE(parts->prefix.text,QStringLiteral("слово"));
        QCOMPARE(parts->prefix.bounds,QRect(10,24,57,20));
        QCOMPARE(parts->letter,QChar('C'));
        QVERIFY(parts->indexed);
        ink.fillRect(104,40,9,14,Qt::white);
        QVERIFY(!processing::attachedProse(gray,source));
    }

    void pageScanChecksTheArgumentAndPunctuationOfShortCalls()
    {
        const auto accepts=[](const QString &input,const QString &output) {
            return processing::plausiblePageFormula({word(1,1,{},input)},{0},word(1,1,{},output));
        };
        QVERIFY(accepts("sinx","\\sin x"));
        QVERIFY(accepts("cosx,","\\operatorname{cos}x,"));
        QVERIFY(!accepts("cosx,","\\cos x"));
        QVERIFY(!accepts("cosx","\\sin x"));
        QVERIFY(!accepts("cosx","\\cos y"));
        QVERIFY(!accepts("cost","c_{o}st"));
        auto raw=reading({word(1,1,{10,20,45,20},"d®y"),word(1,1,{67,20,55,20},"then")},
                         {130,60});
        raw.words[0].confidence=30;
        QCOMPARE(processing::pageFormulaWindows(scan(raw),raw.words).size(),1);
        raw.words[0].confidence=90;
        QVERIFY(processing::pageFormulaWindows(scan(raw),raw.words).isEmpty());
    }

    void pageScanIncludesTheVariableAfterAFunctionName()
    {
        auto raw=reading({word(1,1,{5,20,36,20},"then"),word(1,1,{53,20,67,20},"arccos"),
                                word(1,1,{125,25,18,15},"x."),word(1,1,{154,20,50,20},"which"),
                                word(1,1,{213,20,27,20},"tan"),word(1,1,{248,20,18,20},"a")},
                               {280,65});
        const auto windows=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(raw.words[1].bounds.center()));
        QVERIFY(windows[0].contains(raw.words[2].bounds.center()));
        QVERIFY(!windows[0].intersects(raw.words[3].bounds));
        // The text reader sometimes includes the argument in both boxes.
        raw.words[1].bounds.setRight(140);
        const auto overlap=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(overlap.size(),1);
        QVERIFY(overlap[0].contains(raw.words[2].bounds.center()));
    }

    void pageScanKeepsIndexedProductsAcrossAddition()
    {
        auto raw=reading({word(1,1,{5,20,40,20},"with"),word(1,1,{53,14,37,26},"ax?"),
                          word(1,1,{98,22,16,16},"+"),word(1,1,{125,20,41,20},"bxy"),
                          word(1,1,{176,22,16,16},"+"),word(1,1,{201,14,37,26},"cy?"),
                          word(1,1,{254,20,42,20},"then"),word(1,1,{310,20,35,20},"bxy")},
                         {360,65});
        auto image=scan(raw);
        QPainter ink(&image);
        for (int i : {1,5}) {
            const auto &box=raw.words[i].bounds;
            ink.fillRect(box,Qt::white);
            ink.fillRect(box.left(),23,12,17,Qt::black);
            ink.fillRect(box.left()+14,23,12,17,Qt::black);
            ink.fillRect(box.left()+28,14,9,13,Qt::black);
        }
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        for (int i=1;i<=5;++i) QVERIFY(windows[0].contains(raw.words[i].bounds.center()));
        QVERIFY(!windows[0].intersects(raw.words[0].bounds));
        QVERIFY(!windows[0].intersects(raw.words[6].bounds));
        QVERIFY(!windows[0].intersects(raw.words[7].bounds));
        raw.words[3].reviewed=true;
        for (const auto &part : processing::pageFormulaWindows(image,raw.words))
            QVERIFY(!part.intersects(raw.words[3].bounds));
    }

    void pageScanRequiresContextForAnAttachedFunctionArgument()
    {
        const auto raw=reading({word(1,1,{6,20,52,20},"when"),word(1,1,{66,20,46,20},"siny"),
                                word(1,1,{120,22,16,16},">"),word(1,1,{143,20,12,20},"0"),
                                word(1,1,{170,20,55,20},"then"),word(1,1,{234,20,41,20},"cosy")},
                               {300,65});
        const auto spans=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(spans.size(),1);
        for (int i=1;i<=3;++i) QVERIFY(spans[0].contains(raw.words[i].bounds.center()));
        QVERIFY(!spans[0].intersects(raw.words[5].bounds));
    }

    void pageScanKeepsDamagedProductsWithTheirFunction()
    {
        auto raw=reading({word(1,1,{6,20,45,20},"since"),word(1,1,{61,20,88,20},"sinnOéx."),
                          word(1,1,{170,20,30,20},"sin"),word(1,1,{209,20,65,21},"(x+1)"),
                          word(1,1,{283,20,26,20},"67"),word(1,1,{321,20,48,20},"costs")},{390,65});
        for (auto &w : raw.words) w.confidence=25;
        const auto image=scan(raw);
        const auto spans=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(spans.size(),2);
        QVERIFY(spans[0].contains(raw.words[1].bounds.center()));
        for (int i=2;i<=4;++i) QVERIFY(spans[1].contains(raw.words[i].bounds.center()));
        QVERIFY(!spans[0].intersects(raw.words.first().bounds));
        QVERIFY(!spans[1].intersects(raw.words.last().bounds));
        raw.words[4].reviewed=true;
        for (const auto &span : processing::pageFormulaWindows(image,raw.words))
            QVERIFY(!span.intersects(raw.words[4].bounds));
        raw.words[4].reviewed=false;
        raw.words[4].text=raw.words[4].originalText="and";
        for (const auto &span : processing::pageFormulaWindows(image,raw.words))
            QVERIFY(!span.intersects(raw.words[4].bounds));
    }

    void suspectTrigProductNeedsTheCrossbarAndConfirmedFunction()
    {
        auto raw=reading({word(1,1,{5,20,45,20},"that"),word(1,1,{60,20,28,20},"sin"),
                          word(1,1,{97,20,44,20},"n@m"),word(1,1,{152,20,43,20},"lies")},{210,64});
        raw.words[2].confidence=12;
        auto image=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&image);
        ink.fillRect(108,20,22,20,Qt::white);
        ink.fillRect(113,20,12,20,Qt::black);
        ink.fillRect(115,22,8,16,Qt::white);
        ink.end();
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        ink.begin(&image);
        ink.fillRect(113,29,12,2,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        const auto b=windows.first().boundingRect();
        QVERIFY(b.contains(raw.words[1].bounds.center()) && b.contains(raw.words[2].bounds.center()));
        QVERIFY(!b.intersects(raw.words[0].bounds) && !b.intersects(raw.words[3].bounds));
        auto answer=word(1,1,b,R"(\sin n\theta\pi)");
        answer.readingEngine="fastimr";
        QVERIFY(processing::plausiblePageFormula(raw.words,{1,2},answer,image));
        for (const auto *wrong : {R"(\sin n\pi)", R"(\cos n\theta\pi)"}) {
            answer.text=wrong;
            QVERIFY(!processing::plausiblePageFormula(raw.words,{1,2},answer,image));
        }
        raw.words[2].reviewed=true;
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        raw.words[2].reviewed=false;
        raw.words[2].text=raw.words[2].originalText="n@m.net";
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        raw.words[1].bounds|=raw.words[2].bounds;
        raw.words[1].confidence=35;
        raw.words.removeAt(2);
        raw.words[1].text=raw.words[1].originalText="cos$46m";
        QCOMPARE(processing::pageFormulaWindows(image,raw.words).size(),1);
        raw.words[1].text=raw.words[1].originalText="cos$46";
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
    }

    void greekProductKeepsItsFunctionAndRequiresInkForAnExtraFraction()
    {
        auto raw=reading({word(1,1,{4,35,43,20},"that"),word(1,1,{58,35,36,20},"cos"),
                          word(1,1,{104,28,57,30},"θπ,"),word(1,1,{176,35,42,20},"then")},{230,90});
        auto image=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&image);
        ink.fillRect(104,28,21,30,Qt::white);
        ink.fillRect(109,28,8,12,Qt::black);
        ink.fillRect(106,42,14,2,Qt::black);
        ink.fillRect(108,45,9,13,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        const auto box=windows[0].boundingRect();
        QVERIFY(box.contains(raw.words[1].bounds.center()) && box.contains(raw.words[2].bounds.center()));
        QVERIFY(!box.intersects(raw.words[0].bounds) && !box.intersects(raw.words[3].bounds));
        auto answer=word(1,1,box,R"(\cos\frac{1}{2}\theta\pi,)");
        answer.readingEngine="fastimr";
        QVERIFY(processing::plausiblePageFormula(raw.words,{1,2},answer,image));
        for (const auto *wrong : {R"(\sin\theta\pi,)", R"(\cos\theta,)", R"(\cos\theta\pi)"}) {
            auto candidate=answer;
            candidate.text=wrong;
            QVERIFY(!processing::plausiblePageFormula(raw.words,{1,2},candidate,image));
        }
        // The text reader sometimes also reports the entire product
        // inside the function box, with the fraction as a stray digit.
        raw.words[1].bounds|=raw.words[2].bounds;
        raw.words[2].bounds.setLeft(125);
        raw.words.insert(2,word(1,1,{107,26,13,35},"3"));
        const auto nested=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(nested.size(),1);
        for (int i=1;i<=3;++i) QVERIFY(nested[0].contains(raw.words[i].bounds.center()));
        QVERIFY(processing::plausiblePageFormula(raw.words,{1,2,3},answer,image));
        ink.begin(&image);
        ink.fillRect(106,42,14,2,Qt::white);
        ink.end();
        QVERIFY(!processing::plausiblePageFormula(raw.words,{1,2,3},answer,image));
        raw.words[2].reviewed=true;
        for (const auto &w : processing::pageFormulaWindows(image,raw.words))
            QVERIFY(!w.intersects(raw.words[2].bounds));
    }

    void pageScanKeepsBothTermsOfATrigonometricSum()
    {
        const auto raw=reading({word(1,1,{5,20,40,20},"with"),word(1,1,{55,20,34,20},"y="),
                                word(1,1,{98,20,15,20},"A"),word(1,1,{125,20,30,20},"cos"),
                                word(1,1,{165,25,11,15},"x"),word(1,1,{184,22,16,16},"+"),
                                word(1,1,{210,20,14,20},"B"),word(1,1,{237,20,27,20},"sin"),
                                word(1,1,{274,25,17,15},"x."),word(1,1,{310,20,48,20},"Then")},
                               {370,64});
        const auto windows=processing::pageFormulaWindows(scan(raw),raw.words);
        QCOMPARE(windows.size(),1);
        for (int i=1;i<=8;++i) QVERIFY(windows[0].contains(raw.words[i].bounds.center()));
        QVERIFY(!windows[0].intersects(raw.words.first().bounds));
        QVERIFY(!windows[0].intersects(raw.words.last().bounds));
    }

    void pageScanFindsNormBarsEvenWhenTheyLookLikeLetters()
    {
        auto raw=reading({word(1,1,{8,16,24,24},"lx"),word(1,1,{39,19,18,18},"+"),
                          word(1,1,{65,11,34,29},"yl?"),word(1,1,{109,22,17,9},"="),
                          word(1,1,{136,11,43,29},"|ix[?"),word(1,1,{193,16,50,24},"then")},
                         {260,62});
        auto image=scan(raw);
        QVERIFY(processing::pageFormulaWindows(image,raw.words).isEmpty());
        QPainter ink(&image);
        for (int i : {0,2,4}) ink.fillRect(raw.words[i].bounds,Qt::white);
        for (int x : {8,82,136,161}) {
            ink.fillRect(x,15,2,25,Qt::black);
            ink.fillRect(x+5,15,2,25,Qt::black);
        }
        for (int x : {18,65,146}) ink.fillRect(x,21,13,16,Qt::black);
        for (int x : {92,172}) ink.fillRect(x,11,7,13,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        for (int i=0;i<5;++i) QVERIFY(windows[0].contains(raw.words[i].bounds.center()));
        QVERIFY(!windows[0].intersects(raw.words.last().bounds));
        raw.words[2].reviewed=true;
        for (const auto &window : processing::pageFormulaWindows(image,raw.words))
            QVERIFY(!window.intersects(raw.words[2].bounds));
    }

    void pageScanVerifiesBothBarsAndSlashOfANotEqualSign()
    {
        auto raw=reading({word(1,1,{10,24,14,16},"x"),word(1,1,{36,20,20,20},"#"),
                          word(1,1,{68,20,14,20},"0")},{96,64});
        raw.words[1].confidence=54;
        auto gray=scan(raw).convertToFormat(QImage::Format_Grayscale8);
        QPainter ink(&gray);
        ink.fillRect(raw.words[1].bounds,Qt::white);
        ink.fillRect(36,26,20,2,Qt::black);
        ink.fillRect(36,32,20,2,Qt::black);
        ink.fillRect(41,20,2,20,Qt::black);
        ink.fillRect(49,20,2,20,Qt::black);
        QVERIFY(processing::pageFormulaWindows(gray,raw.words).isEmpty());
        ink.fillRect(raw.words[1].bounds,Qt::white);
        ink.setPen(QPen(Qt::black,2));
        ink.drawLine(37,39,54,20);
        ink.fillRect(36,26,20,2,Qt::black);
        QVERIFY(processing::pageFormulaWindows(gray,raw.words).isEmpty());
        ink.fillRect(36,32,20,2,Qt::black);
        ink.end();
        for (QChar c : QStringLiteral("#4¥")) {
            raw.words[1].text=raw.words[1].originalText=c;
            const auto spans=processing::pageFormulaWindows(gray,raw.words);
            QCOMPARE(spans.size(),1);
            for (const auto &w : raw.words) QVERIFY(spans[0].contains(w.bounds.center()));
            QVERIFY(processing::plausiblePageFormula(raw.words,{0,1,2},word(1,1,{},"x\\neq 0"),gray));
            QVERIFY(!processing::plausiblePageFormula(raw.words,{0,1,2},word(1,1,{},"x=0"),gray));
        }
    }

    void pageScanChecksTheInkBeforeDiscountingAnExtraEqualsSign()
    {
        const auto raw=reading({word(1,1,{5,20,16,20},"x"),word(1,1,{31,25,30,9},"=="),
                                word(1,1,{72,20,14,20},"1")},{100,60});
        QImage gray(100,60,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(31,25,30,2,Qt::black);
        ink.fillRect(31,32,30,2,Qt::black);
        const auto answer=word(1,1,{},"x=1");
        QVERIFY(!processing::plausiblePageFormula(raw.words,{0,1,2},answer));
        QVERIFY(processing::plausiblePageFormula(raw.words,{0,1,2},answer,gray));
        ink.fillRect(44,25,4,9,Qt::white);
        ink.end();
        QVERIFY(!processing::plausiblePageFormula(raw.words,{0,1,2},answer,gray));
    }

    void pageScanRecoversOnlyVisibleInequalityBars()
    {
        const auto raw=reading({word(1,1,{5,16,112,30},"0<x<1")},{130,72});
        QImage gray(130,72,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.setPen(QPen(Qt::black,2));
        for (const int x : {22,74}) {
            ink.drawLine(x,30,x+20,22);
            ink.drawLine(x,30,x+20,38);
        }
        auto candidate=word(1,1,{4,15,114,32},"0\\leq x\\leqslant 1");
        const auto accepts=[&] {
            return processing::plausiblePageFormula(raw.words,{0},candidate,gray);
        };
        QVERIFY(!accepts());
        ink.drawLine(22,35,42,43);
        QVERIFY(!accepts());
        ink.drawLine(74,43,94,43);
        ink.end();
        QVERIFY(accepts());
        const auto detail=gray.scaled(gray.size()*2);
        auto faded=gray;
        faded.fill(255);
        candidate.readingEngine="fastimr";
        const auto withDetail=[&](const QImage &high) {
            return processing::plausiblePageFormula(raw.words,{0},candidate,faded,{},high);
        };
        QVERIFY(withDetail(detail));
        QVERIFY(!withDetail(gray));
        candidate.confidence=81;
        QVERIFY(!withDetail(detail));
        candidate.confidence=95;
        candidate.text="0\\geq x\\geq 1";
        QVERIFY(!accepts());
        QVERIFY(!withDetail(detail));
        candidate.text="0\\leq 1";
        QVERIFY(!accepts());
        candidate.text="0<x<1";
        QVERIFY(accepts());
    }

    void pageScanVerifiesJoinedRelationsAndMinusSigns()
    {
        QImage gray(150,65,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        auto raw=reading({word(1,1,{8,20,16,20},"x"),word(1,1,{32,26,22,6},"="),
                          word(1,1,{62,20,50,20},"y=="),word(1,1,{123,20,12,20},"0")},gray.size());
        raw.words[1].confidence=53;
        const auto candidate=word(1,1,{1,20,134,20},"2x-y=0");
        ink.fillRect(32,26,22,6,Qt::black);
        ink.fillRect(62,20,17,20,Qt::black);
        ink.fillRect(90,25,22,2,Qt::black);
        ink.fillRect(90,32,22,2,Qt::black);
        QVERIFY(processing::plausiblePageFormula(raw.words,{2,3},word(1,1,{},"y=0"),gray));
        QVERIFY(!processing::plausiblePageFormula(raw.words,{2,3},word(1,1,{},"y=0")));
        raw.words.insert(0,word(1,1,{1,21,6,17},"2"));
        QVERIFY(processing::plausiblePageFormula(raw.words,{0,1,2,3,4},candidate,gray));
        ink.fillRect(32,28,22,2,Qt::white);
        QVERIFY(!processing::plausiblePageFormula(raw.words,{0,1,2,3,4},candidate,gray));
        ink.fillRect(100,25,3,9,Qt::white);
        QVERIFY(!processing::plausiblePageFormula(raw.words,{3,4},word(1,1,{},"y=0"),gray));
    }

    void pageScanRequiresBothScriptsAndThePrintedComma()
    {
        QImage gray(100,72,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(10,16,24,30,Qt::black);
        ink.fillRect(37,39,17,15,Qt::black);
        ink.fillRect(57,41,6,9,Qt::black);
        auto source=word(1,1,{10,9,53,45},"Р,");
        source.confidence=10;
        auto answer=word(1,1,source.bounds,"P_{n}^{e},");
        answer.readingEngine="fastimr-book";
        answer.confidence=99;
        const auto accepts=[&] {
            return processing::plausiblePageFormula({source},{0},answer,gray);
        };
        QVERIFY(!accepts());
        ink.fillRect(38,9,11,13,Qt::black);
        QVERIFY(accepts());
        answer.text="P_{n}^{e}";
        QVERIFY(!accepts());
        answer.text="R_{n}^{e},";
        QVERIFY(!accepts());
        answer.text="P_{n}^{e},";
        answer.readingEngine="fastimr";
        QVERIFY(!accepts());
        answer.readingEngine="fastimr-book";
        source.confidence=95;
        QVERIFY(!accepts());
    }

    void pageScanDistinguishesIndexedProductsFromAddition()
    {
        QImage gray(180,82,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        for (int x : {12,56,100}) {
            ink.fillRect(x,14,26,30,Qt::black);
            ink.fillRect(x+29,37,11,18,Qt::black);
        }
        auto source=word(1,1,{12,14,128,41},"Е+Е;Ек");
        source.confidence=24;
        auto answer=word(1,1,source.bounds,"E_{i}E_{j}E_{k}");
        answer.readingEngine="fastimr-book";
        answer.confidence=99;
        const auto accepts=[&] {
            return processing::plausiblePageFormula({source},{0},answer,gray);
        };
        QVERIFY(accepts());
        source.text="Е+Р;Ек";
        QVERIFY(!accepts());
        source.text="Е+Е;Ек";
        ink.fillRect(41,37,11,18,Qt::white);
        ink.fillRect(45,24,3,14,Qt::black);
        ink.fillRect(40,29,13,3,Qt::black);
        QVERIFY(!accepts());
    }

    void pageScanRequiresThreeStrokesForAnEquivalence()
    {
        QImage gray(140,72,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(44,23,36,3,Qt::black);
        ink.fillRect(44,38,36,3,Qt::black);
        const auto source=reading({word(1,1,{10,11,22,32},"x"),word(1,1,{44,15,36,34},"=="),
                                   word(1,1,{94,12,22,34},"y")},gray.size());
        auto answer=word(1,1,{10,11,106,38},"x\\equiv y");
        answer.readingEngine="fastimr";
        answer.confidence=99;
        const auto accepts=[&] {
            return processing::plausiblePageFormula(source.words,{0,1,2},answer,gray);
        };
        ink.fillRect(44,30,36,3,Qt::black);
        QVERIFY(accepts());
        answer.text="x=y";
        QVERIFY(!accepts());
        answer.text="x\\equiv y";
        ink.fillRect(56,30,24,3,Qt::white);
        QVERIFY(!accepts());
    }

    void pageScanNeedsBookEvidenceForAnObscuredNumericBase()
    {
        QImage gray(90,80,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(10,14,27,30,Qt::black);
        ink.fillRect(40,40,11,22,Qt::black);
        auto source=word(1,1,{10,14,41,48},"7");
        source.confidence=5;
        auto answer=word(1,1,source.bounds,"P_{\\rho}");
        answer.readingEngine="fastimr-book";
        answer.confidence=97;
        const auto accepts=[&] {
            return processing::plausiblePageFormula({source},{0},answer,gray);
        };
        QVERIFY(accepts());
        answer.text="P^{\\rho}";
        QVERIFY(!accepts());
        answer.text="P_{\\rho}";
        answer.readingEngine="rapid-latex-ocr";
        QVERIFY(!accepts());
        source.text="*,";
        answer.text="\\lambda_{1}";
        answer.readingEngine="fastimr";
        answer.confidence=99;
        QVERIFY(accepts());
        answer.confidence=90;
        QVERIFY(!accepts());
    }

    void pageScanVerifiesGreekIndicesInCyrillicText()
    {
        QImage gray(84,74,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(10,12,26,30,Qt::black);
        ink.fillRect(39,36,10,14,Qt::black);
        auto source=word(1,1,{10,12,39,38},"С,");
        source.confidence=65;
        auto answer=word(1,1,source.bounds,"C_{\\nu}");
        answer.confidence=92;
        const auto accepts=[&] {
            return processing::plausiblePageFormula({source},{0},answer,gray);
        };
        source.text="О,";
        answer.text="D_{\\rho}";
        QVERIFY(!accepts());
        answer.readingEngine="fastimr-book";
        QVERIFY(accepts());
        source.text="Д,";
        source.confidence=84;
        QVERIFY(!accepts());
        answer.confidence=99;
        QVERIFY(!accepts());
        ink.fillRect(39,34,10,2,Qt::black);
        QVERIFY(accepts());
        ink.fillRect(39,34,10,2,Qt::white);
        source.text="О,";
        source.confidence=65;
        answer.confidence=92;
        answer.text="K_{\\rho}";
        QVERIFY(!accepts());
        source.text="РУ";
        source.confidence=52;
        answer.text="P^{\\nu}";
        QVERIFY(!accepts());
        ink.fillRect(39,36,10,14,Qt::white);
        ink.fillRect(39,17,10,14,Qt::black);
        QVERIFY(accepts());
        source.confidence=97;
        QVERIFY(!accepts());
        source.confidence=52;
        source.text="РУ.";
        QVERIFY(!accepts());
        source.text="РУ";
        ink.fillRect(39,17,10,25,Qt::black);
        QVERIFY(!accepts());
    }

    void pageScanChecksTheInkWhenTextOcrOnlySawAComma()
    {
        QImage gray(220,84,QImage::Format_Grayscale8);
        gray.fill(255);
        auto raw=reading({word(1,1,{5,20,60,30},"First"),word(1,1,{85,16,39,48},","),
                          word(1,1,{146,20,61,30},"last")},gray.size());
        raw.words[1].confidence=62;
        QPainter ink(&gray);
        ink.fillRect(raw.words[0].bounds,Qt::black);
        ink.fillRect(raw.words[2].bounds,Qt::black);
        ink.fillRect(85,16,26,34,Qt::black);
        ink.fillRect(113,42,11,22,Qt::black);
        const auto windows=processing::pageFormulaWindows(gray,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows.front().contains(QPoint(117,59)));
        auto answer=word(1,1,raw.words[1].bounds,"Q_{\\rho}");
        answer.confidence=89;
        const auto accepts=[&] {
            return processing::plausiblePageFormula(raw.words,{1},answer,gray);
        };
        answer.readingEngine="fastimr";
        QVERIFY(!accepts());
        answer.readingEngine="fastimr-book";
        QVERIFY(accepts());
        answer.text="Q^{\\rho}";
        QVERIFY(!accepts());
        answer.text="Q_{\\rho}";
        ink.fillRect(113,42,11,22,Qt::white);
        ink.fillRect(113,44,6,9,Qt::black);
        QVERIFY(!accepts());
        ink.fillRect(85,16,26,34,Qt::white);
        QVERIFY(processing::pageFormulaWindows(gray,raw.words).isEmpty());
    }

    void pageScanVerifiesLatinIndicesInCyrillicText()
    {
        QImage gray(80,60,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(10,12,27,28,Qt::black);
        ink.fillRect(38,30,16,20,Qt::black);
        auto source=word(1,1,{10,12,44,38},"Еъ");
        source.confidence=63;
        auto answer=word(1,1,source.bounds,"E_{k}");
        answer.readingEngine="fastimr-book";
        answer.confidence=99;
        const auto accepts=[&] {
            return processing::plausiblePageFormula({source},{0},answer,gray);
        };
        QVERIFY(accepts());
        answer.confidence=92;
        QVERIFY(!accepts());
        answer.confidence=99;
        answer.text="F_{k}";
        QVERIFY(!accepts());
        answer.text="E_{k}";
        ink.fillRect(38,30,16,20,Qt::white);
        ink.fillRect(38,20,16,20,Qt::black);
        QVERIFY(!accepts());
    }

    void pageScanChecksCyrillicSignsAgainstDroppedBookDigits()
    {
        QImage gray(64,48,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(8,10,15,16,Qt::black);
        ink.fillRect(24,20,7,10,Qt::black);
        auto source=word(1,1,{8,10,23,20},"Рь");
        source.confidence=74;
        auto answer=word(1,1,source.bounds,"P_{2}");
        answer.readingEngine="fastimr-book";
        answer.confidence=99;
        const auto accepts=[&] {
            return processing::plausiblePageFormula({source},{0},answer,gray);
        };
        QVERIFY(accepts());
        answer.text="P^{2}";
        QVERIFY(!accepts());
        answer.text="P_{2}";
        source.text="Р1";
        QVERIFY(!accepts());
        source.text="РЬ";
        source.confidence=94;
        QVERIFY(!accepts());
        source.confidence=31;
        answer.readingEngine="fastimr";
        QVERIFY(!accepts());
        answer.readingEngine="fastimr-book";
        QVERIFY(accepts());
        ink.fillRect(24,20,7,10,Qt::white);
        ink.fillRect(24,16,7,10,Qt::black);
        QVERIFY(!accepts());
    }

    void pageScanChecksTheInkBeforeTrustingAnIndexedGreekBookMatch()
    {
        QImage gray(64,64,QImage::Format_Grayscale8);
        gray.fill(255);
        QPainter ink(&gray);
        ink.fillRect(10,12,16,30,Qt::black);
        ink.fillRect(28,33,10,17,Qt::black);
        auto source=word(1,1,{10,12,28,38},"A,");
        auto answer=word(1,1,source.bounds,"\\lambda_{1}");
        answer.confidence=99;
        const auto accepts=[&] {
            return processing::plausiblePageFormula({source},{0},answer,gray);
        };
        QVERIFY(!accepts());
        answer.readingEngine="fastimr-book";
        QVERIFY(accepts());
        answer.text="\\gamma_{1}";
        QVERIFY(!accepts());
        answer.text="\\lambda_{2}";
        source.text="A1";
        QVERIFY(!accepts());
        source.text="Ay";
        source.confidence=95;
        QVERIFY(!accepts());
        source.confidence=65;
        QVERIFY(accepts());
        ink.fillRect(28,12,10,25,Qt::black);
        ink.end();
        QVERIFY(!accepts());
    }

    void pageScanKeepsBothEndsOfTallIndexedWords()
    {
        const auto raw=reading({word(1,1,{10,5,39,42},"Р»"),word(1,1,{65,21,80,24},"letters"),
                                word(1,1,{158,21,65,24},"along"),word(1,1,{230,21,55,24},"with")},
                               {300,60});
        auto image=scan(raw);
        QPainter ink(&image);
        ink.fillRect(raw.words[0].bounds,Qt::white);
        ink.fillRect(10,12,23,29,Qt::black);
        ink.fillRect(35,5,12,14,Qt::black);
        ink.fillRect(35,32,14,15,Qt::black);
        ink.end();
        const auto windows=processing::pageFormulaWindows(image,raw.words);
        QCOMPARE(windows.size(),1);
        QVERIFY(windows[0].contains(QPoint(40,5)));
        QVERIFY(windows[0].contains(QPoint(40,46)));
        QVERIFY(!processing::plausiblePageFormula(raw.words,{0},word(1,1,{},"P")));
    }

    void pageScanChecksThePrintedBaseOfCyrillicScripts()
    {
        const auto accepts=[](QString source,QString latex,int confidence=95,QString engine="fastimr") {
            auto candidate=word(1,1,{},latex);
            candidate.confidence=confidence;
            candidate.readingEngine=engine;
            return processing::plausiblePageFormula({word(1,1,{},source)},{0},candidate);
        };
        QVERIFY(accepts("Р.","P_{2}"));
        QVERIFY(accepts("Р,;","P_{\\nu};",95,"fastimr-book"));
        QVERIFY(accepts("В*,","B^{\\ast},"));
        QVERIFY(accepts("х1","x_{1}"));
        QVERIFY(!accepts("Р.","R_{2}"));
        QVERIFY(!accepts("Р.","P_{2}",70));
        QVERIFY(!accepts("Р.","P_{2}",95,"rapid-latex-ocr"));
        QVERIFY(!accepts("Р1","P_{2}"));
        QVERIFY(!accepts("Р’","P^{1}"));
        QVERIFY(!accepts("В*,","B^{\\ast}"));
        QVERIFY(!accepts("Р.","P."));
        auto source=word(1,1,{},"п,");
        source.confidence=73;
        auto candidate=word(1,1,{},"n_{1}");
        candidate.confidence=99;
        candidate.readingEngine="fastimr";
        QVERIFY(!processing::plausiblePageFormula({source},{0},candidate));
        candidate.readingEngine="fastimr-book";
        QVERIFY(processing::plausiblePageFormula({source},{0},candidate));
        source.confidence=96;
        QVERIFY(!processing::plausiblePageFormula({source},{0},candidate));
    }
};

QTEST_MAIN(PageFormulasTests)
#include "pageformulas_tests.moc"
