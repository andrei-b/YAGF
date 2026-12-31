#include "formulagrowth.h"
#include "inlineexpression.h"

#include <QPainter>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

using yagf::core::ImageRegion;
using yagf::processing::growFormulaBlocks;

namespace {
ImageRegion block(QString id, QRect bounds, QString kind)
{
    ImageRegion region;
    region.id = id;
    region.bounds = bounds;
    region.content = kind;
    region.language = "rus";
    region.autoDetected = true;
    return region;
}

struct Sample {
    QImage image{220,120,QImage::Format_Grayscale8};
    QVector<ImageRegion> blocks{block("top",{0,4,200,46},"text"),
        block("formula",{48,50,90,29},"math"), block("bottom",{0,79,200,35},"text")};
    Sample()
    {
        image.fill(Qt::white);
        QPainter p(&image);
        for (int x = 12; x < 190; x += 12) {
            p.fillRect(x,15,7,14,Qt::black);
            p.fillRect(x,97,7,14,Qt::black);
        }
        // Tall operator, body letters, a misplaced upper limit and i=1 below.
        p.fillRect(70,51,6,26,Qt::black);
        for (int x : {90,105,120}) p.fillRect(x,59,7,15,Qt::black);
        p.fillRect(71,39,6,7,Qt::black);
        p.fillRect(66,82,3,6,Qt::black);
        p.fillRect(72,83,5,2,Qt::black);
        p.fillRect(72,86,5,2,Qt::black);
        p.fillRect(81,81,3,7,Qt::black);
    }
};
}

class FormulaGrowthTests : public QObject {
    Q_OBJECT
private slots:
    void clippedInlineStrokesDoNotAbsorbOtherInk()
    {
        QImage gray(90,60,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        const QRect box(20,18,30,20);
        QPainter ink(&gray);
        ink.fillRect(23,14,3,18,Qt::black); // ascender
        ink.fillRect(46,30,3,12,Qt::black); // lowered index
        ink.fillRect(46,30,9,2,Qt::black);
        ink.fillRect(53,34,2,2,Qt::black); // detached ink in the bounding rectangle
        ink.fillRect(12,34,14,2,Qt::black); // rule crossing search limit
        ink.end();
        const auto original=gray.copy();
        const auto shape=yagf::processing::completeInlineStrokes(gray,box);
        QCOMPARE(shape,QRegion(box)+QRect(23,14,3,4)+QRect(46,38,3,4)+QRect(50,30,5,2));
        QCOMPARE(gray,original);
        QCOMPARE(yagf::processing::completeInlineStrokes(gray,{60,5,20,20}),QRegion(60,5,20,20));
    }

    void detachedScriptRequiresAnUnambiguousNeighbor()
    {
        QImage gray(100,80,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        const QRect box(22,25,18,24), power(42,21,6,11), index(42,43,6,11);
        QPainter ink(&gray);
        ink.fillRect(box,Qt::black);
        ink.fillRect(power,Qt::black);
        ink.end();
        using yagf::processing::completeInlineStrokes;
        QCOMPARE(completeInlineStrokes(gray,box),QRegion(box));
        QCOMPARE(completeInlineStrokes(gray,box,true),QRegion(box)+power);
        ink.begin(&gray);
        ink.fillRect(index,Qt::black);
        ink.end();
        QCOMPARE(completeInlineStrokes(gray,box,true),QRegion(box));
        ink.begin(&gray);
        ink.fillRect(power,Qt::white);
        ink.end();
        QVERIFY((completeInlineStrokes(gray,box,true) ^ (QRegion(box)+index)).isEmpty());
    }

    void recoverDetachedDotWithoutFillingTheGap()
    {
        QImage gray(90,60,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        const QRect box(20,18,30,20), dot(43,14,3,2);
        QPainter ink(&gray);
        ink.fillRect(22,19,15,18,Qt::black);
        ink.fillRect(43,20,3,10,Qt::black);
        ink.fillRect(dot,Qt::black);
        ink.fillRect(32,14,3,2,Qt::black);
        ink.end();
        QCOMPARE(yagf::processing::completeInlineStrokes(gray,box,true),QRegion(box)+dot);
    }

    void fractionColumnStaysInsideItsOwnOutline()
    {
        QImage image(225,105,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        const QRect numerator(96,25,20,12), denominator(102,48,8,12), bar(92,43,28,2);
        const QRect above(46,23,36,13), below(47,54,34,13);
        for (QRect b : {above,below,numerator,bar,denominator,QRect(48,39,12,12),
                        QRect(65,41,20,2),QRect(65,45,20,2)}) ink.fillRect(b,Qt::black);
        ink.end();
        const auto parent = block("parent",image.rect(),"mixed");
        const auto child = block("child",{48,39,72,12},"math");
        const auto grown = growFormulaBlocks(image,{parent,child});
        QCOMPARE(grown.size(),2);
        const auto shape = grown[1].shape();
        QVERIFY(!grown[1].parts.isEmpty());
        QVERIFY((QRegion(numerator) - shape).isEmpty() && (QRegion(denominator)-shape).isEmpty());
        QVERIFY(!shape.intersects(above) && !shape.intersects(below));
        QCOMPARE(grown[0].bounds, parent.bounds);
        auto cut = grown[1].crop(image);
        QCOMPARE(cut.pixelColor(above.center()-grown[1].bounds.topLeft()),QColor(Qt::white));
        QCOMPARE(cut.pixelColor(numerator.center()-grown[1].bounds.topLeft()),QColor(Qt::black));
        auto protectedBlock = block("other",numerator,"picture");
        QCOMPARE(growFormulaBlocks(image,{parent,child,protectedBlock})[1].bounds,child.bounds);
        const auto reanalyzed = yagf::processing::reanalyzeMixedBlocks(image,{parent});
        QCOMPARE(std::ranges::count_if(reanalyzed,[&](const auto &r) {
            return r.content == "math" && r.shape().contains(numerator.center()) &&
                   r.shape().contains(denominator.center()) && !r.shape().intersects(above);
        }),1);
    }

    void openOperatorAcceptsDamagedOperandButProtectsProse()
    {
        QImage image(240,60,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        const QRect seed(21,19,80,20), tail(107,19,84,20);
        for (QRect b : {QRect(21,19,50,20),QRect(80,28,21,3),QRect(107,19,57,20),QRect(170,26,21,4)})
            ink.fillRect(b,Qt::black);
        ink.end();
        using yagf::processing::inlineFormulaShape;
        yagf::core::OcrWord token{1,1,1,1,tail,"{5тф—","{5тф—",20};
        auto extended = inlineFormulaShape(image,seed,image.rect(),{token});
        QCOMPARE(extended.boundingRect().right(),163);
        token.reviewed = true;
        QCOMPARE(inlineFormulaShape(image,seed,image.rect(),{token}),QRegion(seed));
        token.reviewed = false;
        token.confidence = 92;
        QCOMPARE(inlineFormulaShape(image,seed,image.rect(),{token}),QRegion(seed));
        token.confidence = 0;
        token.text = "слово";
        QCOMPARE(inlineFormulaShape(image,seed,image.rect(),{token}),QRegion(seed));
    }

    void textPatternsAreLocalAndExcludeReferences()
    {
        using yagf::processing::inlinePatternEnd;
        const auto words=[](const QStringList &tokens) {
            QVector<yagf::core::OcrWord> result;
            int x=5;
            for (const auto &t : tokens) {
                const int width=10*t.size();
                result.append({1,1,1,1,{x,10,width,18},t,t,88});
                x+=width+6;
            }
            return result;
        };
        for (const auto &token : QStringList{"H,(F)", "Hi(E7)", "f(x)", "rankH2(E)", "x∈A", "t1,...,tr."})
            QCOMPARE(inlinePatternEnd(words({token,"is"}),0),0);
        for (const auto &token : QStringList{"(2)", "7.2.7(2)", "1-12", "Smith(1974)", "x(example)", "well-known", "This", "Fig."})
            QCOMPARE(inlinePatternEnd(words({token}),0),-1);
        QCOMPARE(inlinePatternEnd(words({"a","(1)"}),0),-1);
        QCOMPARE(inlinePatternEnd(words({"x","∈","A","and"}),0),2);
        QCOMPARE(inlinePatternEnd(words({"ct’", "=", "0,", "where"}),0),2);
        QCOMPARE(inlinePatternEnd(words({"x", "−", "y", "≤", "z."}),0),4);
        QCOMPARE(inlinePatternEnd(words({"A", "→", "B", "→", "C", "is"}),0),4);
        QCOMPARE(inlinePatternEnd(words({"(x", "−", "y)", "×", "[a", "+", "b]"}),0),6);
        QCOMPARE(inlinePatternEnd(words({"x", "−", "is"}),0),-1);
        using yagf::processing::preservesInlineStructure;
        QVERIFY(preservesInlineStructure("G→G’","G\\to G'"));
        QVERIFY(!preservesInlineStructure("G→G’","G'"));
        QVERIFY(!preservesInlineStructure("x≤y","x\\leq"));
        QVERIFY(preservesInlineStructure("x−y≤z","x-y\\leq z"));
        QVERIFY(!preservesInlineStructure("[x+y]∈A","[x+y]"));
        QCOMPARE(inlinePatternEnd(words({"f(x)", "+", "uv", "+g(z),", "where"}),0),3);
        QCOMPARE(inlinePatternEnd(words({"(", "xy", "+", "[a", "+", "{b,", "c}", "]", ")", "is"}),0),8);
        QCOMPARE(inlinePatternEnd(words({"[x1,", "xy]", "and"}),0),1);
        QCOMPARE(inlinePatternEnd(words({"{ab", "+", "cd}", "is"}),0),2);
        QCOMPARE(inlinePatternEnd(words({"xy+", "uv.", "Next"}),0),1);
        QCOMPARE(inlinePatternEnd(words({"xij", "+", "ykl"}),0),2);
        QCOMPARE(inlinePatternEnd(words({"[x", "y]", "is"}),0),1);
        QCOMPARE(inlinePatternEnd(words({"(1", "+", "2)"}),0),2);
        QCOMPARE(inlinePatternEnd(words({"2n", "+", "1", "(n", ">", "1)"}),0),2);
        QCOMPARE(inlinePatternEnd(words({"a", "+", "b,", "c", "+", "d"}),0),2);
        for (const auto &tokens : QList<QStringList>{{"[12,", "13]"}, {"(see", "p.", "2)"},
                 {"[a", "+", "b)"}, {"word", "+", "value"}, {"x", "+", "is"}, {"xy", "+"},
                 {"Let", "(M,", "L)"}, {"By", "[x,", "y]"}, {"(cf.[Fox", "1962])"}, {"(or", "S3)"}})
            QCOMPARE(inlinePatternEnd(words(tokens),0),-1);
        auto sum=words({"xy", "+", "uv"});
        sum[2].reviewed=true;
        QCOMPARE(inlinePatternEnd(sum,0),-1);
        sum[2].reviewed=false;
        sum[2].bounds.translate(60,0);
        QCOMPARE(inlinePatternEnd(sum,0),-1);
        auto line=words({"Let","Link(K1,","K2),","be"});
        QCOMPARE(inlinePatternEnd(line,1),2);
        QImage scan(260,50,QImage::Format_Grayscale8);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        for (const auto &word : line) ink.fillRect(word.bounds,Qt::black);
        ink.end();
        auto blocks=yagf::processing::reanalyzeMixedBlocks(scan,{block("para",scan.rect(),"mixed")},line);
        QCOMPARE(blocks.size(),2);
        QVERIFY(blocks[1].shape().contains(line[1].bounds.center()));
        QVERIFY(blocks[1].shape().contains(line[2].bounds.center()));
        QVERIFY(!blocks[1].shape().intersects(line[0].bounds));
        QVERIFY(!blocks[1].shape().intersects(line[3].bounds));
        auto terms=words({"Let","[xy","+","uv]","be"});
        QImage plusScan(260,50,QImage::Format_Grayscale8);
        plusScan.fill(Qt::white);
        QPainter marks(&plusScan);
        for (const auto &w : terms) marks.fillRect(w.bounds,Qt::black);
        marks.end();
        const auto shape=yagf::processing::inlineFormulaShape(plusScan,terms[2].bounds,plusScan.rect(),terms);
        for (int i=0; i<terms.size(); ++i)
            QCOMPARE(shape.contains(terms[i].bounds.center()),i>0 && i<4);
        terms[1].reviewed=true;
        const auto protectedShape=yagf::processing::inlineFormulaShape(plusScan,terms[2].bounds,plusScan.rect(),terms);
        QVERIFY(!protectedShape.intersects(terms[1].bounds));
        line[2].line=2;
        QCOMPARE(inlinePatternEnd(line,1),-1);
        line[2].line=1;
        line[2].bounds.translate(50,0);
        QCOMPARE(inlinePatternEnd(line,1),-1);
    }

    void mixedReanalysisFindsDisplacedScripts()
    {
        QImage image(260,120,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {25,81}) {
            for (int x : {26,36,46,56,110,120,130,140,150}) ink.fillRect(x,y,8,14,Qt::black);
            ink.fillRect(77,y,9,14,Qt::black);
            ink.fillRect(88,y == 25 ? y-5 : y+10,5,8,Qt::black);
            ink.fillRect(160,y+11,3,3,Qt::black); // period
            ink.fillRect(131,y-5,3,3,Qt::black);  // dot over a letter
        }
        ink.end();
        const QVector<ImageRegion> original{block("top",{12,8,200,43},"mixed"),block("bottom",{12,66,200,45},"mixed")};
        using yagf::processing::reanalyzeMixedBlocks;
        auto top = reanalyzeMixedBlocks(image,original,{},{"top"});
        QCOMPARE(top.size(),3);
        QCOMPARE(top[0].bounds,original[0].bounds);
        QCOMPARE(top[0].content,"mixed");
        QVERIFY(!top[0].autoDetected && top[1].autoDetected);
        QCOMPARE(top[2].content,"math");
        QCOMPARE(top[2].language,"rus");
        QVERIFY(top[2].bounds.contains(QRect(77,20,16,19)));
        QVERIFY(top[2].shape().contains(QPoint(90,21)));
        QVERIFY(!top[2].shape().contains(QPoint(78,21)));
        auto both = reanalyzeMixedBlocks(image,top);
        QCOMPARE(both.size(),4);
        QCOMPARE(both[2].id,top[2].id);
        QVERIFY(both[3].bounds.contains(QRect(77,81,16,18)));
        QVERIFY(both[3].shape().contains(QPoint(90,98)));
        QVERIFY(!both[3].shape().contains(QPoint(78,98)));
        QCOMPARE(reanalyzeMixedBlocks(image,both).size(),4);
        const auto refined = yagf::processing::refineFormulaRegions(image,both);
        QCOMPARE(refined.size(),4);
        for (int i=0; i<4; ++i) QCOMPARE(refined[i].bounds,both[i].bounds);
        auto masked = original;
        masked[0].setShape(masked[0].shape() - QRect(74,16,25,26));
        masked[1].content = "text";
        QCOMPARE(reanalyzeMixedBlocks(image,masked).size(),2);
        QVector<yagf::core::OcrWord> corrected{{1,1,1,1,{77,20,16,19},"x2","x2",99,true}};
        QCOMPARE(reanalyzeMixedBlocks(image,original,corrected,{"top"}).size(),2);
        std::stop_source stop;
        stop.request_stop();
        QCOMPARE(reanalyzeMixedBlocks(image,original,{}, {}, stop.get_token()).size(),2);
    }

    void mixedReanalysisKeepsThreeCompleteExpressionsInScannedProse()
    {
        QImage image(QStringLiteral(MATH_FIXTURE_DIR "/regressions/context/calculus-inline-paragraph.png"));
        QVERIFY(!image.isNull());
        const auto regions = yagf::processing::reanalyzeMixedBlocks(image,{block("paragraph",image.rect(),"mixed")});
        QCOMPARE(regions.size(),4);
        QCOMPARE(regions.first().bounds,image.rect());
        for (const QRect expected : {QRect(347,58,115,34),QRect(233,97,72,34),QRect(123,174,82,34)})
            QCOMPARE(std::ranges::count_if(regions, [&](const auto &r) {
                return r.content == "math" && r.bounds.contains(expected.adjusted(1,1,-1,-1)) &&
                    expected.adjusted(-4,-4,4,4).contains(r.bounds);
            }),1);
    }

    void mixedReanalysisIgnoresProseAndWordFootnotes()
    {
        QImage image(180,70,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int x : {10,20,30,40,70,80,90,100}) ink.fillRect(x,25,8,14,Qt::black);
        ink.fillRect(50,20,5,8,Qt::black);
        ink.fillRect(110,35,3,6,Qt::black);
        ink.end();
        auto parent = block("prose",image.rect(),"mixed");
        QCOMPARE(yagf::processing::reanalyzeMixedBlocks(image,{parent}).size(),1);
    }

    void takesLimitsFromBothNeighbors()
    {
        Sample s;
        auto r = growFormulaBlocks(s.image,s.blocks);
        QCOMPARE(r[1].bounds,QRect(QPoint(48,39),QPoint(137,87)));
        QCOMPARE(r[0].bounds.bottom(),38);
        QCOMPARE(r[2].bounds.top(),88);
        for (int i = 0; i < r.size(); ++i) {
            QCOMPARE(r[i].id,s.blocks[i].id);
            QCOMPARE(r[i].language,s.blocks[i].language);
            QVERIFY(!r[i].autoDetected);
        }
    }

    void refinesInlineFractionBetweenProseFragments()
    {
        QImage image(240,125,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter ink(&image);
        for (int y : {18,55,87})
            for (int x = 20; x < 205; x += 8)
                if (y != 55 || x < 75 || x > 147) ink.fillRect(x,y,6,11,Qt::black);
        ink.fillRect(101,44,8,9,Qt::black);
        ink.fillRect(96,56,20,2,Qt::black);
        ink.fillRect(102,61,7,12,Qt::black);
        ink.end();
        const auto parent = block("paragraph",{14,10,200,95},"text");
        const auto other = block("illustration",{0,106,230,15},"picture");
        const auto result = yagf::processing::refineFormulaRegions(image,{parent,other});
        QCOMPARE(result.size(),6);
        QCOMPARE(result[2].content,"math");
        QVERIFY(result[2].bounds.contains(QRect(96,44,20,29)));
        QVERIFY(result[1].bounds.right() < result[2].bounds.left());
        QVERIFY(result[3].bounds.left() > result[2].bounds.right());
        QCOMPARE(result.last().id,other.id);
        for (int i = 0; i < 5; ++i) {
            QCOMPARE(result[i].language,parent.language);
            QVERIFY(parent.bounds.contains(result[i].bounds));
            for (int j = 0; j < i; ++j) QVERIFY(!result[i].bounds.intersects(result[j].bounds));
        }
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x)
                if (image.constScanLine(y)[x] < 175)
                    QVERIFY(std::ranges::any_of(result,[&](const auto &r){return r.bounds.contains(x,y);}));
        QPainter clear(&image);
        clear.fillRect(90,40,32,36,Qt::white);
        clear.end();
        QCOMPARE(yagf::processing::refineFormulaRegions(image,{parent}).first().id,parent.id);
    }

    void unsplittableInlineExpressionKeepsMixedOcr()
    {
        QImage image(180,70,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        const QRect touching(71,10,15,10), isolated(70,40,30,14);
        QPainter ink(&image);
        for (QRect box : {QRect(6,10,165,10),QRect(6,42,49,9),isolated,QRect(116,42,55,9)})
            ink.fillRect(box,Qt::black);
        ink.end();

        QVector<yagf::core::OcrWord> words;
        for (QRect box : {touching,isolated}) {
            yagf::core::OcrWord word;
            word.bounds = box;
            word.text = "x=1";
            words.append(word);
        }
        const auto parts = yagf::processing::refineFormulaRegions(image,{block("para",image.rect(),"mixed")},words);
        QCOMPARE(parts.size(),4);
        QVERIFY(parts[0].bounds.contains(touching));
        QCOMPARE(parts[0].content,"mixed");
        QCOMPARE(parts[1].content,"text");
        QCOMPARE(parts[2].content,"math");
        QCOMPARE(parts[3].content,"text");
    }

    void followsShortChainBeyondSeedReach()
    {
        QImage image(120,90,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter p(&image);
        p.fillRect(34,40,6,20,Qt::black);
        p.fillRect(46,34,5,6,Qt::black);
        p.fillRect(57,34,5,6,Qt::black); // Too far from the seed, close to the first script.
        p.fillRect(76,34,5,6,Qt::black);
        p.end();
        QVector<ImageRegion> blocks{block("formula",{27,40,55,25},"math"),
                                    block("misclassified-script",{57,34,5,6},"text")};
        // The unrelated mark is inside the proposed rectangular expansion.
        QCOMPARE(growFormulaBlocks(image,blocks)[0].bounds,blocks[0].bounds);
        QPainter clean(&image);
        clean.fillRect(76,34,5,6,Qt::white);
        clean.end();
        auto r = growFormulaBlocks(image,blocks);
        QCOMPARE(r.size(),1);
        QCOMPARE(r[0].bounds.top(),34);
        std::stop_source cancelled;
        cancelled.request_stop();
        auto unchanged = growFormulaBlocks(image,blocks,cancelled.get_token());
        QCOMPARE(unchanged.size(),2);
        QCOMPARE(unchanged[0].bounds,blocks[0].bounds);
    }

    void preservesStrandedText()
    {
        Sample s;
        QPainter p(&s.image);
        p.fillRect(4,40,4,5,Qt::black); // Outside formula width, inside donor strip.
        p.end();
        auto r = growFormulaBlocks(s.image,s.blocks);
        QCOMPARE(r[1].bounds.top(),50);
        QCOMPARE(r[0].bounds,s.blocks[0].bounds);
        QCOMPARE(r[1].bounds.bottom(),87);
    }

    void protectsTextLinesAndPictures()
    {
        Sample s;
        QPainter p(&s.image);
        p.fillRect(0,37,200,12,Qt::white);
        for (int x = 50; x < 130; x += 10) p.fillRect(x,32,6,14,Qt::black);
        p.end();
        s.blocks[2].content = "picture";
        auto r = growFormulaBlocks(s.image,s.blocks);
        for (int i = 0; i < r.size(); ++i) QCOMPARE(r[i].bounds,s.blocks[i].bounds);
    }

    void tiesBetweenFormulas()
    {
        QImage image(80,80,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter p(&image);
        p.fillRect(25,10,9,16,Qt::black);
        p.fillRect(25,40,9,16,Qt::black);
        p.fillRect(27,31,5,4,Qt::black);
        p.end();
        QVector<ImageRegion> blocks{block("a",{20,9,20,18},"math"),block("b",{20,39,20,18},"math")};
        for (int order = 0; order < 2; ++order) {
            auto r = growFormulaBlocks(image,blocks);
            QCOMPARE(r[0].bounds,blocks[0].bounds);
            QCOMPARE(r[1].bounds,blocks[1].bounds);
            std::swap(blocks[0],blocks[1]);
        }
    }

    void groupsNumeratorOverFractionBar()
    {
        QImage image(50,55,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter p(&image);
        p.fillRect(12,9,9,13,Qt::black);
        p.fillRect(23,12,6,9,Qt::black);
        p.fillRect(7,23,26,3,Qt::black);
        p.fillRect(8,31,9,13,Qt::black);
        p.fillRect(18,35,6,9,Qt::black);
        p.end();
        QVector<ImageRegion> blocks{block("top",{0,0,36,22},"text"),
                                    block("fraction",{0,22,36,25},"math")};
        auto r = growFormulaBlocks(image,blocks);
        QCOMPARE(r[1].bounds.top(),9);
    }

    void adjacentLineContoursKeepWholeGlyphs()
    {
        QImage image(180,100,QImage::Format_Grayscale8);
        image.fill(Qt::white);
        QPainter pen(&image);
        const QRect descender(48,16,5,32), ascender(92,33,6,31);
        for (QRect ink : {descender,ascender,QRect(15,20,25,9),QRect(16,55,27,9)})
            pen.fillRect(ink,Qt::black);
        pen.end();
        QVector<ImageRegion> lines{block("upper",{10,12,150,36},"text"),
                                   block("lower",{10,33,150,36},"text")};
        yagf::processing::refineLineShapes(image,lines);
        const auto top = lines[0].shape(), bottom = lines[1].shape();
        QVERIFY(!lines[0].parts.isEmpty() && !lines[1].parts.isEmpty());
        QVERIFY(top.intersected(bottom).isEmpty());
        QVERIFY(QRegion(descender).subtracted(top).isEmpty());
        QVERIFY(QRegion(ascender).subtracted(bottom).isEmpty());
        QVERIFY(lines[0].bounds.intersects(lines[1].bounds));
        const auto crop = lines[0].crop(image);
        QCOMPARE(crop.pixelColor(ascender.topLeft()-lines[0].bounds.topLeft()),QColor(Qt::white));
        yagf::processing::refineLineShapes(image,lines);
        QCOMPARE(lines[0].shape(),top); QCOMPARE(lines[1].shape(),bottom);
        yagf::core::OcrDocument book, roundTrip; book.sourcePath="scan.png";
        yagf::core::OcrPage page; page.width=page.sourceWidth=image.width(); page.height=page.sourceHeight=image.height();
        page.imageRegions=lines; book.replacePage(page);
        QString error;
        QVERIFY2(yagf::core::OcrDocument::fromJson(book.toJson(),&roundTrip,&error),qPrintable(error));
        QCOMPARE(roundTrip.page(1)->imageRegions[0].shape(),top);
        QCOMPARE(roundTrip.page(1)->imageRegions[1].shape(),bottom);
    }

    void page69LimitProtrudesIntoTheLineAbove()
    {
        QImage scan(QStringLiteral(MATH_FIXTURE_DIR "/regressions/context/calculus-bounded-integral.png"));
        QVERIFY(!scan.isNull());
        QVector<ImageRegion> lines{block("previous",{2,0,665,45},"text"),
                                   block("formula-line",{2,38,665,56},"mixed")};
        const auto hints = yagf::processing::paragraphFormulaWindows(
            scan.convertToFormat(QImage::Format_Grayscale8), lines[1].bounds);
        QCOMPARE(std::ranges::count_if(hints, [](const QRect &box) {
            return box.contains(QRect(222,32,7,9)) && box.contains(QRect(216,82,13,12));
        }), 1);
        QVERIFY(std::ranges::any_of(hints, [](const QRect &box) {
            return QRect(449,45,108,32).contains(box.center());
        }));
        yagf::processing::refineLineShapes(scan,lines);
        const auto shape=lines[1].shape();
        QVERIFY(QRegion(QRect(222,32,7,9)).subtracted(shape).isEmpty());
        QVERIFY(QRegion(QRect(216,82,13,12)).subtracted(shape).isEmpty());
        QVERIFY(!shape.intersects(lines[0].shape()));
        QVERIFY(lines[0].shape().contains(QPoint(130,25)));
    }

    void typesetSummation()
    {
        if (QStandardPaths::findExecutable("pdftoppm").isEmpty()) QSKIP("Requires pdftoppm");
        const QString pdf = QStringLiteral(MATH_FIXTURE_DIR "/equations.pdf");
        QTemporaryDir tmp;
        const auto path = tmp.filePath("sum");
        QCOMPARE(QProcess::execute("pdftoppm",{"-f","8","-l","8","-singlefile","-r","150","-png",pdf,path}),0);
        QImage image(path+".png");
        QVERIFY(!image.isNull());
        image = image.copy(160,56,38,76);
        QVector<ImageRegion> blocks{block("upper",{0,0,38,19},"text"),
            block("sigma",{3,19,32,32},"math"),block("lower",{0,51,38,25},"text")};
        const auto r = growFormulaBlocks(image,blocks);
        QVERIFY2(r[1].bounds.top() <= 8,"The printed summation's upper n must be inside its crop.");
        QVERIFY2(r[1].bounds.bottom() >= 66,"The lower i=1 must be inside its crop.");
    }
};

QTEST_GUILESS_MAIN(FormulaGrowthTests)
#include "formulagrowth_tests.moc"
