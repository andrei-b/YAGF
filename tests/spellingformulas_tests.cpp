#include "spellingformulas.h"
#include "nestedformula.h"
#include "inlinemathreader.h"
#include "mathocrengine.h"
#include "pagesymbols.h"
#include "documentprocessor.h"
#include "spellchecker.h"
#include "verificationqueue.h"
#include "wordeditor.h"
#include "wordspelling.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QPainter>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <algorithm>

using namespace yagf;

class FixtureTextEngine : public processing::IOcrEngine {
public:
    explicit FixtureTextEngine(core::OcrPage output, QString name = "tesseract", bool boxes = true)
        : output(std::move(output)), name(std::move(name)), boxes(boxes) {}
    QString id() const override { return name; }
    processing::EngineCapabilities capabilities() const override { return {.supportsRegions = true, .supportsWordBoxes = boxes}; }
    std::expected<yagf::core::RecognitionResult, processing::OcrError> recognizeResult(
        const QImage &, const processing::OcrOptions &, std::stop_token) override { return yagf::processing::recognitionFromPage(output); }
private:
    core::OcrPage output;
    QString name;
    bool boxes;
};

class SpellingFormulasTests : public QObject {
    Q_OBJECT
    QTemporaryDir temporary;
    QByteArray dataHome, enchantConfig, originalPath;

    void write(const QString &path, const QByteArray &data)
    {
        QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(data), data.size());
    }

    static core::OcrWord word(const QString &text, int x, int y = 10, int line = 1)
    {
        return {1, 1, 1, line, {x, y, 40, 12}, text, text, 96};
    }

    static core::OcrPage page(QVector<core::OcrWord> words, const QString &language = "rus")
    {
        core::OcrPage p;
        p.id = "page-1";
        p.engineId = "tesseract";
        p.language = language;
        p.width = p.sourceWidth = 500;
        p.height = p.sourceHeight = 160;
        p.words = std::move(words);
        p.rebuildHierarchy();
        return p;
    }

    static QImage image(const core::OcrPage &p)
    {
        QImage scan(p.width, p.height, QImage::Format_RGB32);
        scan.fill(Qt::white);
        QPainter painter(&scan);
        for (const auto &w : p.words) painter.fillRect(w.bounds, Qt::black);
        return scan;
    }

    void response(const QString &text = "x^{2}=1", bool failSecond = false)
    {
        QJsonObject reply{{"text", text}, {"fail_second", failSecond}};
        write(temporary.filePath("response.json"), QJsonDocument(reply).toJson());
    }

    QJsonArray crops()
    {
        QFile file(temporary.filePath("crops.json"));
        if (!file.open(QIODevice::ReadOnly)) return {};
        return QJsonDocument::fromJson(file.readAll()).array();
    }

    void textResponse(const QString &text = "слово", int confidence = 96, const QStringList &failLanguages = {})
    {
        write(temporary.filePath("text-response.json"), QJsonDocument(QJsonObject{
            {"text", text}, {"confidence", confidence}, {"fail_languages", QJsonArray::fromStringList(failLanguages)}}).toJson());
    }

    static core::OcrPage formula(const QString &language = "rus")
    {
        auto p = page({word("\\mathrm{cnobo}", 10)}, language);
        p.words[0].layoutBlock = true;
        p.words[0].readingEngine = "rapid-latex-ocr";
        p.regions[0].type = "equation";
        p.imageRegions = {{"math", p.words[0].bounds, {}, false, "math", true}};
        return p;
    }

    auto useInlineRunner(const QString &model, bool saveOnlyCrop=false)
    {
        const auto oldPython=qgetenv("YAGF_INLINE_MATH_PYTHON"), oldModel=qgetenv("YAGF_INLINE_MATH_MODEL");
        const auto runner=model+"-python";
        QByteArray script="#!/usr/bin/python3\nimport sys,shutil\n";
        if (saveOnlyCrop) script+="assert len(sys.argv)==4\nshutil.copyfile(sys.argv[3],sys.argv[2]+'.png')\n";
        write(runner,script+"print(open(sys.argv[2]).read())\n");
        if (!QFile::setPermissions(runner,QFileDevice::ReadOwner|QFileDevice::ExeOwner))
            QTest::qFail("Could not run inline reader fixture",__FILE__,__LINE__);
        qputenv("YAGF_INLINE_MATH_MODEL",QFile::encodeName(model));
        qputenv("YAGF_INLINE_MATH_PYTHON",QFile::encodeName(runner));
        return qScopeGuard([oldPython,oldModel]{
            if (oldPython.isNull()) qunsetenv("YAGF_INLINE_MATH_PYTHON");
            else qputenv("YAGF_INLINE_MATH_PYTHON",oldPython);
            if (oldModel.isNull()) qunsetenv("YAGF_INLINE_MATH_MODEL");
            else qputenv("YAGF_INLINE_MATH_MODEL",oldModel);
        });
    }

private slots:
    void initTestCase()
    {
        QVERIFY(temporary.isValid());
        dataHome = qgetenv("XDG_DATA_HOME");
        enchantConfig = qgetenv("ENCHANT_CONFIG_DIR");
        originalPath = qgetenv("PATH");
        qputenv("XDG_DATA_HOME", QFile::encodeName(temporary.path()));
        qputenv("ENCHANT_CONFIG_DIR", QFile::encodeName(temporary.filePath("enchant")));
        write(temporary.filePath("enchant/enchant.ordering"), "*:hunspell\n");
        for (const auto &code : {"ru_RU", "en_US", "de_DE", "sv_SE"}) {
            write(temporary.filePath(QString("enchant/hunspell/%1.aff").arg(code)), "SET UTF-8\n");
            write(temporary.filePath(QString("enchant/hunspell/%1.dic").arg(code)),
                QString("8\nрусский\nслово\nперенос\nHello\nworld\nrecognition\nWort\nZeilenumbruch\n").toUtf8());
        }
        core::SpellChecker checker;
        checker.setLanguages({"rus+eng+deu"});
        if (checker.activeDictionaries().size() != 3) QSKIP("Requires the optional Enchant Hunspell provider");
        QVERIFY(!checker.isMisspelled("перенос"));
        QVERIFY(checker.isMisspelled("абвгджзщщ"));
        const QString python = temporary.filePath("yagf2/math-ocr/venv/bin/python");
        write(python, "#!/usr/bin/python3\nimport json,os,sys\n"
            "root=os.environ['XDG_DATA_HOME']\n"
            "boxes=json.load(open(sys.argv[3]))\n"
            "json.dump(boxes,open(root+'/crops.json','w'))\n"
            "reply=json.load(open(root+'/response.json'))\nresult=[]\n"
            "for i,(l,t,r,b) in enumerate(boxes):\n"
            " entry={'box':[l,t,r-l,b-t]}\n"
            " entry.update({'error':'bad crop'} if reply['fail_second'] and i==1 else {'text':reply['text']})\n"
            " result.append(entry)\nprint(json.dumps(result))\n");
        QVERIFY(QFile::setPermissions(python, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const QString tesseract = temporary.filePath("tesseract");
        write(tesseract, "#!/usr/bin/python3\nimport json,os,sys\n"
            "root=os.environ['XDG_DATA_HOME']\n"
            "reply=json.load(open(root+'/text-response.json'))\n"
            "with open(root+'/text-calls.jsonl','a') as calls: calls.write(json.dumps(sys.argv[1:])+'\\n')\n"
            "if sys.argv[sys.argv.index('-l')+1] in reply['fail_languages']: sys.exit(1)\n"
            "print('level\\tpage_num\\tblock_num\\tpar_num\\tline_num\\tword_num\\tleft\\ttop\\twidth\\theight\\tconf\\ttext')\n"
            "for line_no,line in enumerate(reply['text'].splitlines(),1):\n"
            " x=8\n"
            " for n,word in enumerate(line.split(),1):\n"
            "  width=min(30,max(2,len(word)*3))\n"
            "  print(f'5\\t1\\t1\\t1\\t{line_no}\\t{n}\\t{x}\\t{8+(line_no-1)*12}\\t{width}\\t8\\t{reply[\"confidence\"]}\\t{word}')\n"
            "  x+=width+3\n");
        QVERIFY(QFile::setPermissions(tesseract, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("PATH", QFile::encodeName(temporary.path())+':'+originalPath);
    }

    void cleanupTestCase()
    {
        if (dataHome.isNull()) qunsetenv("XDG_DATA_HOME"); else qputenv("XDG_DATA_HOME", dataHome);
        if (enchantConfig.isNull()) qunsetenv("ENCHANT_CONFIG_DIR"); else qputenv("ENCHANT_CONFIG_DIR", enchantConfig);
        qputenv("PATH", originalPath);
    }

    void init()
    {
        response(); textResponse();
        QFile::remove(temporary.filePath("crops.json"));
        QFile::remove(temporary.filePath("text-calls.jsonl"));
    }

    void formulaIsRetriedAsTextAndAcceptanceRestoresTextMetadata()
    {
        auto p = formula();
        const auto before = p;
        const auto result = processing::collectFormulaTextReadings(p, image(p), "rus", {});
        QVERIFY(result); QVERIFY(result->isEmpty());
        QCOMPARE(p.words[0].text, before.words[0].text);
        QCOMPARE(p.words[0].bounds, before.words[0].bounds);
        QVERIFY(p.words[0].layoutBlock);
        QCOMPARE(p.words[0].alternative.text, "слово");
        QVERIFY(!p.words[0].alternative.formula);
        QCOMPARE(p.specialistSpan(0), QVector<int>{0});
        core::OcrDocument doc, restored;
        doc.sourcePath = "scan.png"; doc.replacePage(p);
        QString error;
        QVERIFY2(core::OcrDocument::fromJson(doc.toJson(), &restored, &error), qPrintable(error));
        const auto kept = core::WordEditor::acceptSpecialist(*restored.page(1), 0, before.words[0].text);
        QVERIFY(kept); QVERIFY(kept->words[0].layoutBlock);
        QCOMPARE(kept->regions[0].type, "equation");
        const auto accepted = core::WordEditor::acceptSpecialist(*restored.page(1), 0, "слово");
        QVERIFY(accepted); QVERIFY(!accepted->words[0].layoutBlock);
        QCOMPARE(accepted->words[0].text, "слово");
        QCOMPARE(accepted->words[0].bounds, before.words[0].bounds);
        QCOMPARE(accepted->words[0].sourceWordIds, before.words[0].sourceWordIds);
        QCOMPARE(accepted->words[0].readingEngine, "tesseract");
        QCOMPARE(accepted->regions[0].type, "text");
        QCOMPARE(accepted->imageRegions[0].content, "text");
        doc.replacePage(*accepted);
        QCOMPARE(doc.plainText(), "слово");
        QVERIFY(core::buildVerificationQueue(doc).items.isEmpty());
    }

    void reverseRetriesRequireReliableDictionarySupportedProse()
    {
        for (const auto &text : {"qzxqzxqzx", "x=2", "x", "Hello qzxqzxqzx", "\\mathrm{Hello}", ""}) {
            textResponse(text);
            auto p = formula("eng");
            QVERIFY(processing::collectFormulaTextReadings(p, image(p), "eng", {}));
            QVERIFY2(p.words[0].alternative.text.isEmpty(), text);
        }
        textResponse("Hello", 30);
        auto p = formula("eng");
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "eng", {}));
        QVERIFY(p.words[0].alternative.text.isEmpty());
        textResponse("Hello world");
        p = formula("eng");
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "eng", {}));
        QCOMPARE(p.words[0].alternative.text, "Hello world");
        const auto accepted = core::WordEditor::acceptSpecialist(p, 0, "Hello world");
        QVERIFY(accepted); QCOMPARE(accepted->words.size(), 2);
        for (const auto &w : accepted->words) { QVERIFY(!w.layoutBlock); QVERIFY(w.reviewed); }
        QCOMPARE(accepted->words[0].bounds.united(accepted->words[1].bounds), p.words[0].bounds);
    }

    void reverseUsesBlockLanguagesFallbackAndHyphenatedWords()
    {
        for (const auto &language : {"rus", "eng", "deu", "rus+eng"}) {
            auto p = formula(language);
            QVERIFY(processing::collectFormulaTextReadings(p, image(p), language, {}));
            QCOMPARE(p.words[0].alternative.text, "слово");
        }
        auto p = formula("auto");
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "rus", {}));
        QCOMPARE(p.words[0].alternative.text, "слово");
        p = formula("zz_ZZ");
        p.imageRegions[0].language = "rus";
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "eng", {}));
        QCOMPARE(p.words[0].alternative.text, "слово");
        textResponse("пере-\nнос");
        p = formula(); p.words[0].bounds.setHeight(30);
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "rus", {}));
        QCOMPARE(p.words[0].alternative.text, "пере-\nнос");
    }

    void reverseRespectsReviewAndExplicitMathAndHandlesFailure()
    {
        auto p = formula(); p.words[0].reviewed = true;
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "rus", {}));
        QVERIFY(p.words[0].alternative.text.isEmpty());
        p = formula(); p.imageRegions[0].autoDetected = false;
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "rus", {}));
        QVERIFY(p.words[0].alternative.text.isEmpty());
        p = formula("zz_ZZ");
        QVERIFY(processing::collectFormulaTextReadings(p, image(p), "zz_ZZ", {}));
        QVERIFY(p.words[0].alternative.text.isEmpty());
        QVERIFY(!QFile::exists(temporary.filePath("text-calls.jsonl")));
        p = formula(); textResponse("Hello", 96, {"rus"});
        const auto result = processing::collectFormulaTextReadings(p, image(p), "rus", {});
        QVERIFY(result); QVERIFY(!result->isEmpty());
        QVERIFY(p.words[0].alternative.text.isEmpty());
        std::stop_source stop; stop.request_stop();
        const auto cancelled = processing::collectFormulaTextReadings(p, image(p), "rus", stop.get_token());
        QVERIFY(!cancelled); QVERIFY(cancelled.error().cancelled);
    }

    void reversePipelineAlsoRunsForMathOnlyEngines()
    {
        auto raw = formula("auto"); raw.imageRegions.clear();
        const QString path = temporary.filePath("math-scan.png");
        QVERIFY(image(raw).save(path));
        processing::DocumentProcessor processor;
        processor.setEngine(std::make_unique<FixtureTextEngine>(raw, "rapid-latex-ocr", false));
        core::OcrPage recognized;
        connect(&processor, &processing::DocumentProcessor::recognized, this,
            [&](core::OcrPage result, const QPoint &, const QRect &) { recognized = std::move(result); });
        QSignalSpy failed(&processor, &processing::DocumentProcessor::failed);
        processor.recognize(path, "rus", 1);
        QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(), 5000);
        QVERIFY(failed.isEmpty()); QCOMPARE(recognized.words.size(), 1);
        QCOMPARE(recognized.words[0].alternative.text, "слово");
    }

    void russianCandidatesKeepNativeTextAndAcceptSourceLinkedFormula()
    {
        auto p = page({word("русский", 10), word("абвгджзщщ", 70), word("щзжгфц", 115), word("слово", 190)});
        const auto before = p;
        const auto result = processing::collectSpellingFormulaReadings(p, image(p), {});
        QVERIFY(result); QVERIFY(result->isEmpty());
        QCOMPARE(crops().size(), 1);
        QCOMPARE(p.words.size(), before.words.size());
        QCOMPARE(p.specialistSpan(1), (QVector<int>{1, 2}));
        QVERIFY(p.words[1].alternative.formula);
        QCOMPARE(p.words[1].alternative.text, "x^{2}=1");
        for (int i = 0; i < p.words.size(); ++i) {
            QCOMPARE(p.words[i].text, before.words[i].text);
            QCOMPARE(p.words[i].id, before.words[i].id);
            QCOMPARE(p.words[i].bounds, before.words[i].bounds);
        }
        QVERIFY(p.words[0].alternative.text.isEmpty());
        core::OcrDocument document, restored;
        document.sourcePath = "scan.png";
        document.replacePage(p);
        QString error;
        QVERIFY2(core::OcrDocument::fromJson(document.toJson(), &restored, &error), qPrintable(error));
        QCOMPARE(restored.page(1)->specialistSpan(1), (QVector<int>{1, 2}));
        const auto accepted = core::WordEditor::acceptSpecialist(*restored.page(1), 1, p.words[1].alternative.text);
        QVERIFY(accepted); QCOMPARE(accepted->words.size(), 3);
        QVERIFY(accepted->words[1].layoutBlock);
        QCOMPARE(accepted->words[1].sourceBoxes.size(), 2);
        const auto queue = core::buildVerificationQueue(document);
        QVERIFY(std::ranges::any_of(queue.items, [](const auto &item) {
            return (item.reasons & core::ConflictingReading) && (item.reasons & core::MathReading);
        }));
    }

    void languagesAndMixedLanguageBlocks()
    {
        for (const auto &language : {"eng", "deu", "swe", "rus+eng+deu"}) {
            auto p = page({word("Hello", 10), word("qzxqzxqzx", 70)}, language);
            QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
            QVERIFY(p.words[0].alternative.text.isEmpty());
            QVERIFY(p.words[1].alternative.formula);
        }
        auto p = page({word("qzxqzxqzx", 10), word("абвгджзщщ", 100)}, "eng");
        p.imageRegions = {{"ru", {90, 0, 70, 40}, "rus"}};
        QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
        QCOMPARE(crops().size(), 2);
        for (const auto &w : p.words) QVERIFY(w.alternative.formula);
        p = page({word("qzxqzxqzx", 10)}, "zz_ZZ");
        QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
        QVERIFY(p.words[0].alternative.text.isEmpty());
        p.language = "auto";
        QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
        QVERIFY(p.words[0].alternative.text.isEmpty());
    }

    void mathContextRetriesAnUnrecognizedCurrencySign()
    {
        auto p = page({word("H1(E)",10),word("$",55),word("H1(L)",100)},"eng");
        response("\\cong");
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        // Outside a math block the two indexed calls are also checked,
        // without attaching them to the currency sign's alternative.
        QCOMPARE(crops().size(),3);
        QCOMPARE(p.specialistSpan(1),QVector<int>{1});
        QCOMPARE(p.words[1].alternative.text,"\\cong");
        QCOMPARE(p.words[1].text,"$");
    }

    void isolatedSignChecksProtectPricesReferencesAndEdits()
    {
        auto p=page({word("$",10),word("24",55),word("£40",100),word("€",145),word("2.50",190),
                     word("a@b.org",10,40,2),word("@name",55,40,2),word("§",100,40,2),
                     word("IV",145,40,2),word("§",190,40,2),word("5.",235,40,2),
                     word("@",10,70,3),word("£",55,70,3),word("€",100,70,3),word("$",145,70,3),
                     word("§",190,70,3),word("@",235,70,3),word("£",280,70,3)},"zz_ZZ");
        for (auto &w:p.words) w.bounds.setSize(QSize(12,16));
        p.words[11].reviewed=true;
        p.words[12].originalText="edited";
        p.words[13].geometryInferred=true;
        p.words[14].alternative.text="x";
        p.imageRegions={{"manual",p.words[15].bounds,{},false,"math"}};
        const auto scan=image(p);
        auto selected=[&](bool enabled) {
            QVector<int> ids;
            for (const auto &check:processing::spellingCandidates(p,scan,{},{},enabled))
                if (!check.symbol.isEmpty()) ids.append(check.index);
            return ids;
        };
        QVERIFY(selected(false).isEmpty());
        QCOMPARE(selected(true),(QVector<int>{16,17}));
    }

    void narrowSignFollowsInkWithoutTakingAdjacentLetters()
    {
        auto p=page({word("Qenc",10),word("=",59),word("@",91,16),word("A.",103)},"zz_ZZ");
        p.words[0].bounds={10,10,41,21};
        p.words[0].scripts={{1,3,{.42,.55,.58,.45},core::ScriptPosition::Subscript}};
        p.words[1].bounds={59,18,17,6};
        p.words[2].bounds={91,16,5,11};
        p.words[3].bounds={103,10,19,20};
        auto scan=image(p);
        QPainter ink(&scan);
        ink.fillRect(83,15,14,12,Qt::black);
        ink.end();
        auto candidate=[&]() -> QRect {
            for (const auto &check:processing::spellingCandidates(p,scan,{},{},true))
                if (check.index==2) return check.symbol;
            return {};
        };
        QCOMPARE(candidate(),QRect(83,15,14,12));
        p.words[3].text=p.words[3].originalText="A,";
        QCOMPARE(candidate(),QRect(83,15,14,12));
        p.words[3].text=p.words[3].originalText="a.org";
        QVERIFY(candidate().isEmpty());
        p.words[3].text=p.words[3].originalText="A";
        p.words[2].reviewed=true;
        QVERIFY(candidate().isEmpty());
        p.words[2].reviewed=false;
        // A stroke continuing into the next word is not an isolated mark.
        QPainter bridge(&scan);
        bridge.fillRect(97,19,7,2,Qt::black);
        bridge.end();
        QVERIFY(candidate().isEmpty());
    }

    void sectionSquareRequiresSolidInkAndHeading()
    {
        auto p=page({word("1.2",10),word("@",55),word("CALCULUS",75)},"eng");
        p.words[0].bounds={10,10,29,18};
        p.words[1].bounds={55,10,8,17};
        p.words[2].bounds={75,10,115,18};
        auto scan=image(p);
        QPainter ink(&scan);
        ink.fillRect(48,10,17,17,Qt::black);
        ink.end();
        auto heading=p;
        processing::refinePageSymbols(heading,scan);
        QCOMPARE(heading.words[1].text,"■");
        QCOMPARE(heading.words[1].bounds,QRect(48,10,17,17));
        auto text=p;
        text.words[0].text=text.words[0].originalText="name";
        processing::refinePageSymbols(text,scan);
        QCOMPARE(text.words[1].text,"@");
        QPainter hole(&scan);
        hole.fillRect(51,14,8,8,Qt::white);
        hole.end();
        processing::refinePageSymbols(p,scan);
        QCOMPARE(p.words[1].text,"@");
    }

    void sigmaProductProtectsLatinLettersAndHandles()
    {
        auto p=page({word("x",10),word("=",32),word("oA,",57),word("where",115)},"zz_ZZ");
        p.words[0].bounds={10,10,14,21};
        p.words[1].bounds={32,18,17,6};
        p.words[2].bounds={57,10,42,21};
        auto scan=image(p);
        QPainter ink(&scan);
        ink.fillRect(p.words[2].bounds,Qt::white);
        ink.fillRect(57,16,13,13,Qt::black);
        ink.fillRect(60,19,7,7,Qt::white);
        ink.fillRect(78,10,14,19,Qt::black);
        ink.fillRect(95,26,4,5,Qt::black);
        ink.end();
        auto candidate=[&]() -> QRect {
            for (const auto &check:processing::spellingCandidates(p,scan,{},{},true))
                if (check.index==2) return check.symbol;
            return {};
        };
        // A genuine o has no projecting arm, even following an equals sign.
        QVERIFY(candidate().isEmpty());
        QPainter arm(&scan);
        arm.fillRect(66,16,8,2,Qt::black);
        arm.end();
        for (const auto *token:{"oA,","OA,","GA,","@A,"}) {
            p.words[2].text=p.words[2].originalText=token;
            QCOMPARE(candidate(),QRect(57,16,17,13));
        }
        p.words[0].text=p.words[0].originalText="handle";
        QVERIFY(candidate().isEmpty());
        p.words[0].text=p.words[0].originalText="x";
        p.words[1].line=2;
        QVERIFY(candidate().isEmpty());
        p.words[1].line=1;
        p.words[2].reviewed=true;
        QVERIFY(candidate().isEmpty());
    }

    void letterLabelRequiresLoweredInkAndLocalBaseline()
    {
        auto p=page({word("In",5),word("this",55),word("Qenc",105),word("is",162)},"eng");
        for (auto &w:p.words) w.bounds.setHeight(17);
        p.words[2].bounds={105,10,41,21};
        auto scan=image(p);
        QPainter ink(&scan);
        ink.fillRect(p.words[2].bounds,Qt::white);
        ink.fillRect(105,10,15,21,Qt::black); // capital with a descending tail
        ink.fillRect(122,21,24,10,Qt::black); // three joined small letters
        ink.end();
        auto math=p;
        processing::refinePageSymbols(math,scan);
        QCOMPARE(math.words[2].htmlText(),"Q<sub>enc</sub>");
        QCOMPARE(math.words[2].scripts[0].imageBox(math.words[2].bounds),QRect(122,21,24,10));
        auto partial=p;
        partial.words[2].scripts={{1,1,{.42,.55,.18,.45},core::ScriptPosition::Subscript}};
        processing::refinePageSymbols(partial,scan);
        QCOMPARE(partial.words[2].htmlText(),"Q<sub>enc</sub>");
        auto power=p;
        power.words[2].scripts={{1,1,{.42,.05,.18,.45},core::ScriptPosition::Superscript}};
        processing::refinePageSymbols(power,scan);
        QCOMPARE(power.words[2].htmlText(),"Q<sup>e</sup>nc");
        auto isolated=p;
        isolated.words={isolated.words[2]};
        processing::refinePageSymbols(isolated,scan);
        QVERIFY(isolated.words[0].scripts.isEmpty());
        auto reviewed=p;
        reviewed.words[2].reviewed=true;
        processing::refinePageSymbols(reviewed,scan);
        QVERIFY(reviewed.words[2].scripts.isEmpty());
        p.words[2].text=p.words[2].originalText="Here";
        QPainter prose(&scan);
        prose.fillRect(122,16,24,11,Qt::black);
        prose.fillRect(122,27,24,4,Qt::white);
        prose.end();
        processing::refinePageSymbols(p,scan);
        QVERIFY(p.words[2].scripts.isEmpty());
    }

    void explicitInlineReaderScansFirstPageWithoutExistingBlocks()
    {
        const auto text=page({word("Hello",20),word("world",75)},"eng");
        core::OcrDocument fresh;
        fresh.sourcePath=temporary.filePath("first-page.png");
        QVERIFY(image(text).save(fresh.sourcePath));
        processing::DocumentProcessor processor(nullptr,&fresh);
        processor.setEngine(std::make_unique<FixtureTextEngine>(text));
        const auto read=[&](bool enabled) {
            std::optional<processing::OcrService> service;
            if (enabled) service=processing::fastImrService();
            QVERIFY(processor.setFormulaReaders(processing::localFormulaService(),service));
            QSignalSpy steps(&processor,&processing::DocumentProcessor::recognitionStage);
            QSignalSpy result(&processor,&processing::DocumentProcessor::recognized);
            QSignalSpy failed(&processor,&processing::DocumentProcessor::failed);
            processor.recognize(fresh.sourcePath,"eng",1);
            QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(),5000);
            QVERIFY(failed.isEmpty());
            QCOMPARE(result.size(),1);
            QCOMPARE(std::ranges::any_of(steps,[](const auto &step) {
                return step[1].toString()=="Locating inline formulas before splitting";
            }),enabled);
            const auto recognized=result.first().first().value<core::OcrPage>();
            QCOMPARE(recognized.words.size(),2);
            QCOMPARE(recognized.words[0].text,"Hello");
            QCOMPARE(recognized.words[1].text,"world");
        };
        read(false);
        read(true);
    }

    void isolatedGlyphReadingsNeedEvidenceAndContext()
    {
        using Reader=processing::MathOcrEngine;
        const auto old=qgetenv("YAGF_FASTIMR_PYTHON");
        const auto restore=qScopeGuard([&] {
            if (old.isNull()) qunsetenv("YAGF_FASTIMR_PYTHON");
            else qputenv("YAGF_FASTIMR_PYTHON",old);
        });
        const auto helper=temporary.filePath("symbol-check");
        write(helper,R"py(#!/usr/bin/python3
import json,sys
assert '--spelling' in sys.argv and '--inline' in sys.argv
ids=set(map(int,sys.argv[sys.argv.index('--symbol-crops')+1].split(',')))
answers=[]
for i,(l,t,r,b) in enumerate(json.load(open(sys.argv[3]))):
    row={'box':[l,t,r-l,b-t]}
    if i in ids:
        row.update(text={10:r'\in',55:r'\in',100:r'\beta',145:r'\rho',190:'xx',245:r'\infty',305:r'\phi',
                         65:r'\theta',155:r'\sigma',320:r'\alpha'}[l],
                   mode='inline' if l==145 else 'symbol',confidence=.94 if l==100 else .99)
    else:
        row.update(error='no reading')
    answers.append(row)
print(json.dumps(answers))
)py");
        QVERIFY(QFile::setPermissions(helper,QFileDevice::ReadOwner|QFileDevice::ExeOwner));
        qputenv("YAGF_FASTIMR_PYTHON",QFile::encodeName(helper));
        auto p=page({word("€",10),word("x",36),word("€",55),word("A",74),
                     word("$",100,40,2),word("§",145,40,2),word("£",190,40,2),word("@",245,40,2),
                     word("f(@)",280,70,3),word("@",355,70,3),
                     word("when",10,100,4),word("6",65,100,4),word("and",100,100,4),word("0",155,100,4),
                     word("are",195,100,4),word("O",240,100,4),word("zero",280,100,4),
                     word("@’",320,100,4),word("@’",360,100,4)},"zz_ZZ");
        for (auto &w:p.words) w.bounds.setSize(QSize(12,16));
        p.words[7].bounds={253,45,5,11};
        p.words[7].sourceBoxes={p.words[7].bounds};
        p.words[8].bounds.setWidth(50);
        for (int i : {17,18}) p.words[i].bounds.setSize(QSize(25,26));
        p.words[17].scripts={{1,1,{.70,0,.30,.40},core::ScriptPosition::Superscript}};
        auto scan=image(p);
        QPainter ink(&scan);
        ink.fillRect(245,45,14,11,Qt::black);
        ink.fillRect(p.words[8].bounds,Qt::white);
        for (int x : {280,294,305,322}) ink.fillRect(x,70,7,16,Qt::black);
        for (int x : {65,155,240}) {
            ink.fillRect(x+2,102,8,12,Qt::white);
            if (x!=240) ink.fillRect(x,107,12,2,Qt::black);
        }
        for (int x : {320,360}) {
            ink.fillRect(x,100,25,26,Qt::white);
            ink.fillRect(x,110,15,16,Qt::black);
            for (int y=0;y<10;++y)
                ink.fillRect(x+21-(x==320 ? y/3 : 0),100+y,3,1,Qt::black);
        }
        ink.end();
        QVector<int> round;
        for (const auto &check : processing::spellingCandidates(p,scan,{},{},true))
            if (check.index>=10 && check.index<17 && !check.symbol.isEmpty()) round.append(check.index);
        QCOMPARE(round,(QVector<int>{11,13}));
        Reader engine(Reader::Backend::FastIMRInline);
        processing::OcrOptions settings;
        settings.refineInlineScripts=true;
        const auto result=processing::collectSpellingFormulaReadings(
            p,scan,{},{},&engine,settings,nullptr,p.words[9].bounds,nullptr,false);
        QVERIFY(result);
        QCOMPARE(p.words[0].text,"€");
        QCOMPARE(p.words[2].text,"∈");
        QCOMPARE(p.words[2].readingEngine,"fastimr-symbol");
        QCOMPARE(p.words[4].text,"$");
        QCOMPARE(p.words[5].text,"§");
        QCOMPARE(p.words[6].text,"£");
        QCOMPARE(p.words[7].text,"∞");
        QCOMPARE(p.words[7].bounds,QRect(245,45,14,11));
        QCOMPARE(p.words[7].sourceBoxes.first(),QRect(253,45,5,11));
        QCOMPARE(p.words[8].text,"f(ϕ)");
        QCOMPARE(p.words[9].text,"@");
        QCOMPARE(p.words[11].text,"θ");
        QCOMPARE(p.words[13].text,"0");
        QCOMPARE(p.words[15].text,"O");
        QCOMPARE(p.words[17].text,"α′");
        QVERIFY(p.words[17].scripts.isEmpty());
        QCOMPARE(p.words[18].text,"@’"); // upright stroke, not a prime
    }

    void mixedLettersAndDigitsBypassSpellingWithoutGuessingScripts()
    {
        auto p=page({word("3E",5),word("x2",50),word("7(Z)",95),word("α٣,",140),
                     word("AB12",185),word("р3",230),word("x1y2",275)},"zz_ZZ");
        const auto scan=image(p);
        const auto checks=processing::spellingCandidates(p,scan,{},{});
        QCOMPARE(checks.size(),p.words.size());
        for (const auto &check : checks) {
            QVERIFY(!check.misspelled);
            QVERIFY(check.mathNotation);
        }
        p.words[2].reviewed=true;
        p.words[3].text="edited";
        p.imageRegions={{"mixed",scan.rect(),{},false,"mixed"},
                        {"manual",p.words[4].bounds,{},false,"math"}};
        response("\\partial E");
        QVERIFY(processing::collectSpellingFormulaReadings(p,scan,{}, {},nullptr,{},nullptr,p.words[5].bounds));
        QCOMPARE(crops().size(),3);
        QCOMPARE(p.words[0].text,"3E");
        QCOMPARE(p.words[0].alternative.text,"\\partial E");
        QCOMPARE(p.specialistSpan(0),QVector<int>{0});
        QCOMPARE(p.words[1].text,"x2");
        QCOMPARE(p.specialistSpan(1),QVector<int>{1});
        for (int i=2;i<=5;++i) QVERIFY(p.words[i].alternative.text.isEmpty());
        QCOMPARE(p.specialistSpan(6),QVector<int>{6});
    }

    void onlyUnmarkedDigitsTriggerAnotherReading()
    {
        auto p=page({word("H2(Eγ)",5),word("x2",50)},"zz_ZZ");
        p.words[0].scripts={{4,1,{.75,.55,.15,.4}}};
        p.words[1].scripts={{1,1,{.55,.55,.4,.4}}};
        const auto checks=processing::spellingCandidates(p,image(p),{},{});
        QCOMPARE(checks.size(),1);
        QCOMPARE(checks.first().index,0);
        p.imageRegions={{"mixed",image(p).rect(),{},false,"mixed"}};
        response("H_{2}(E_{\\gamma})");
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        QCOMPARE(crops().size(),1);
        QCOMPARE(p.words[0].text,"\\(H_{2}(E_{\\gamma})\\)");
        QCOMPARE(p.words[1].htmlText(),"x<sub>2</sub>");
    }

    void failedDisplayWithTextFallbackGetsAnAlternativeWithoutAnotherBlock()
    {
        auto p=page({word("H2(Eγ)",5),word("x2",50)},"zz_ZZ");
        p.words[0].scripts={{4,1,{.75,.55,.15,.4}}};
        p.imageRegions={{"display",image(p).rect(),{},false,"math",true,"display_formula"},
                        {"manual",p.words[1].bounds,{},false,"math"}};
        response("H_{2}(E_{\\gamma})");
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        QCOMPARE(crops().size(),1);
        QCOMPARE(p.words[0].alternative.text,"H_{2}(E_{\\gamma})");
        QCOMPARE(p.words[0].htmlText(),"H2(E<sub>γ</sub>)");
        QVERIFY(p.words[1].alternative.text.isEmpty());
        QCOMPARE(p.imageRegions.size(),2);
    }

    void mixedProductAndRelationAreRetriedTogether()
    {
        auto p=page({word("Hello",5),word("x1y2",50),word("=",95),word("z3,",140),word("world",185)},"zz_ZZ");
        p.imageRegions={{"mixed",image(p).rect(),{},false,"mixed"}};
        response("x_{1}y_{2}=z_{3}");
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        QCOMPARE(crops().size(),1);
        QCOMPARE(p.words.size(),3);
        QCOMPARE(p.words[1].text,"\\(x_{1}y_{2}=z_{3}\\),");
    }

    void ordinaryNumbersAreNotFormulaHints()
    {
        auto p=page({word("3D",5),word("ISO9001,",50),word("21st",95),word("12kg",140),
                     word("v1.2",185),word("3-manifold",230),word("p.75",275),word("2026",320)},"zz_ZZ");
        p.imageRegions={{"mixed",image(p).rect(),{},false,"mixed"}};
        QVERIFY(processing::spellingCandidates(p,image(p),{},{}).isEmpty());
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        QVERIFY(crops().isEmpty());
    }

    void finalReadingChecksBothSidesAndPreservesSourceLinks()
    {
        auto p=page({word("Hello",5),word("H1(E)",55),word("¥",100),word("H1(L),",145),
                     word("world",194)},"zz_ZZ");
        const auto scan=image(p);
        p.imageRegions={{"text",scan.rect(),{},false,"mixed"}};
        const auto before=p;
        response("H_{1}(E)\\cong H_{1}(L),");
        QVERIFY(processing::collectSpellingFormulaReadings(p,scan,{}));
        QCOMPARE(crops().size(),1);
        QCOMPARE(p.words.size(),3);
        QCOMPARE(p.words[0].text,"Hello");
        QCOMPARE(p.words[2].text,"world");
        QCOMPARE(p.words[1].text,"\\(H_{1}(E)\\cong H_{1}(L)\\),");
        QCOMPARE(p.words[1].id,before.words[1].id);
        QVERIFY(p.words[1].layoutBlock);
        QCOMPARE(p.words[1].sourceWordIds,before.words[1].sourceWordIds+before.words[2].sourceWordIds+
                                            before.words[3].sourceWordIds);
        QCOMPARE(p.imageRegions.size(),2);
        QVERIFY(core::containsFormula(p.imageRegions[0],p.imageRegions[1]));
        QFile::remove(temporary.filePath("crops.json"));
        QVERIFY(processing::collectSpellingFormulaReadings(p,scan,{}));
        QVERIFY(crops().isEmpty());
        QCOMPARE(p.words.size(),3);
    }

    void retryKeepsChangedOperandsAndMisspellingsForReview()
    {
        auto p=page({word("x2",5),word("=",50),word("y1",95),word("qzxqzxqzx",152)},"eng");
        p.imageRegions={{"mixed",image(p).rect(),{},false,"mixed"}};
        response("y_{1}=x_{2}");
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        QCOMPARE(crops().size(),2);
        QCOMPARE(p.words.size(),4);
        QCOMPARE(p.specialistSpan(0),(QVector<int>{0,1,2}));
        QCOMPARE(p.specialistSpan(3),(QVector<int>{3}));
        QCOMPARE(p.imageRegions.size(),1);
        QCOMPARE(p.words[0].text,"x2");
        QCOMPARE(p.words[3].text,"qzxqzxqzx");
    }

    void finalReadingRecoversMissingArgumentAndProtectsOtherBlocks()
    {
        auto p=page({word("Ker()",5),word("=",49),word("Ker()",5,42,2),word("Ker()",5,74,3),
                     word("Ker()",5,106,4),word("Ker()",5,138,5)},"zz_ZZ");
        p.imageRegions={{"mixed",{0,0,180,90},{},false,"mixed"},
                        {"manual",{0,100,180,25},{},false,"text"},
                        {"picture",{0,130,180,29},{},true,"picture"}};
        p.words[2].reviewed=true;
        p.words[3].alternative={"existing","other",{"Ker()"},false};
        response("\\operatorname{Ker}(\\gamma)");
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        QCOMPARE(crops().size(),1);
        QCOMPARE(p.words[0].text,"\\(\\operatorname{Ker}(\\gamma)\\)");
        QCOMPARE(p.words[1].text,"=");
        for (int i=2;i<p.words.size();++i) QCOMPARE(p.words[i].text,"Ker()");
        QCOMPARE(p.words[3].alternative.engine,"existing");
    }

    void failedAutomaticWindowIsRetriedWhole()
    {
        auto p=page({word("H1(E)",10),word("=",55),word("H1(X)",100)},"zz_ZZ");
        const auto scan=image(p);
        p.imageRegions={{"mixed",scan.rect(),{},false,"mixed"},
                        {"attempt",{7,7,136,18},{},false,"math",true,"inline_formula_scan"}};
        response("H_{1}(E)=H_{1}(X)");
        auto guarded=p;
        QVERIFY(processing::collectSpellingFormulaReadings(guarded,scan,{}, {},nullptr,{},nullptr,
                                                          p.words[2].bounds));
        QVERIFY(crops().isEmpty());
        QVERIFY(processing::collectSpellingFormulaReadings(p,scan,{}));
        QCOMPARE(crops().size(),1);
        QCOMPARE(p.words.size(),1);
        QCOMPARE(p.words.first().text,"\\(H_{1}(E)=H_{1}(X)\\)");
        QCOMPARE(p.imageRegions.size(),2);
        QCOMPARE(p.imageRegions.last().id,"attempt");
        QCOMPARE(p.imageRegions.last().bounds,p.words.first().bounds);
    }

    void operatorRequiresIndependentAgreement()
    {
        response("\\mathrm{Ker}\\gamma");
        auto p=page({word("Kery",5),word("Kery",5,40,2)},"zz_ZZ");
        p.imageRegions={{"mixed",image(p).rect(),{},false,"mixed"}};
        auto single=p;
        single.words[1].reviewed=true;
        QVERIFY(processing::collectSpellingFormulaReadings(single,image(single),{}));
        QCOMPARE(single.words[0].text,"Kery");
        QVERIFY(single.words[0].alternative.formula);
        QVERIFY(processing::collectSpellingFormulaReadings(p,image(p),{}));
        QCOMPARE(crops().size(),2);
        for (const auto &w : p.words) QCOMPARE(w.text,"\\(\\operatorname{Ker}\\gamma\\)");
    }

    void neuralReaderOffersOnlyUnresolvedCropsAndUsesTheBook()
    {
        const auto oldModel=qgetenv("YAGF_INLINE_MATH_MODEL");
        const auto oldPython=qgetenv("YAGF_INLINE_MATH_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (oldModel.isNull()) qunsetenv("YAGF_INLINE_MATH_MODEL");
            else qputenv("YAGF_INLINE_MATH_MODEL",oldModel);
            if (oldPython.isNull()) qunsetenv("YAGF_INLINE_MATH_PYTHON");
            else qputenv("YAGF_INLINE_MATH_PYTHON",oldPython);
        });
        const auto model=temporary.filePath("model.json");
        const auto runner=temporary.filePath("inline-python");
        write(runner,"#!/usr/bin/python3\nimport json,sys\n"
            "assert sys.argv[1].endswith('inline_math.py')\n"
            "assert len(sys.argv) in (5,6) and sys.argv[3].endswith('0.png')\n"
            "import shutil\n"
            "shutil.copyfile(sys.argv[4],sys.argv[2]+'.png')\n"
            "out=json.load(open(sys.argv[2]))\n"
            "if len(sys.argv)==6 and out:\n"
            "    out.append(out[1])\n"
            "    out[1]=dict(out[1],math=.97)\n"
            "print(json.dumps(out))\n");
        QVERIFY(QFile::setPermissions(runner,QFileDevice::ReadOwner|QFileDevice::ExeOwner));
        // Only the fifth candidate matches the book. Earlier candidates
        // must not win solely because they have higher neural confidence.
        write(model,R"([{"math":0.97,"readings":[{"text":"H_{7}","confidence":0.94},
                     {"text":"H_{2}","confidence":0.84},{"text":"H_{3}","confidence":0.81},
                     {"text":"H_{4}","confidence":0.73},
                     {"text":"H_{1}","confidence":0.69}]},
                     {"math":0.12,"readings":[{"text":"I_{n}","confidence":0.99}]}])");
        qputenv("YAGF_INLINE_MATH_PYTHON",QFile::encodeName(runner));
        qputenv("YAGF_INLINE_MATH_MODEL",QFile::encodeName(model));
        response("plain");
        auto p=page({word("H1",10),word("In",60),word("H2",110),word("H3",160),
                     word("H4",210),word("H5",260),word("[Burde-Murasugi",360)},"eng");
        p.words[0].bounds={10,10,23,20};
        p.words[2].reviewed=true;
        p.words[3].alternative={"prior","H_{3}",{"H3"},true};
        p.imageRegions={{"mix",image(p).rect(),{},false,"mixed"},
                        {"manual",p.words[4].bounds,{},false,"text"}};
        auto scan=image(p);
        QPainter ink(&scan);
        ink.fillRect(p.words[0].bounds,Qt::white);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.fillRect(100,16,2,2,Qt::black); // connected to the second word
        ink.end();
        processing::BookSubscripts book;
        auto reference=page({word("\\(H_{1}\\)",10)});
        reference.words[0].bounds=p.words[0].bounds;
        reference.words[0].layoutBlock=true;
        processing::refinePageSymbols(reference,scan,{},&book);
        QCOMPARE(book.examples.size(),1);
        auto original=p;
        const auto run=[&]{
            return processing::collectSpellingFormulaReadings(p,scan,{}, {},nullptr,{},&book,p.words[5].bounds);
        };
        auto result=run();
        QVERIFY(result);
        QVERIFY2(result->isEmpty(),qPrintable(result->join(' ')));
        QCOMPARE(p.words[0].text,"H1");
        QCOMPARE(p.words[0].alternative.engine,processing::inlineMathEngine);
        QCOMPARE(p.words[0].alternative.text,"H_{1}");
        QCOMPARE(p.specialistSpan(0),QVector<int>{0});
        for (int i=1;i<p.words.size();++i)
            QCOMPARE(p.words[i].alternative.text,original.words[i].alternative.text);
        processing::revisitSubscripts(p,scan,book);
        QCOMPARE(p.words[0].alternative.text,"H_{1}");
        const auto secondCrop=[&]{ return QImage(model+".png"); };
        QCOMPARE(secondCrop().size(),QSize(42,12));
        QCOMPARE(secondCrop().pixelColor(41,6),QColor(Qt::black));
        QCOMPARE(secondCrop().pixelColor(41,2),QColor(Qt::white));
        // The same ink is unavailable when a reviewed neighbor owns it.
        p=original;
        p.words[2].bounds.moveLeft(101);
        result=run();
        QVERIFY(result && result->isEmpty());
        QCOMPARE(secondCrop().size(),QSize(40,12));
        p=original;
        write(model,"[]");
        result=run();
        QVERIFY(result && !result->isEmpty());
        QVERIFY(p.words[0].alternative.text.isEmpty());
        p=original;
        qunsetenv("YAGF_INLINE_MATH_MODEL");
        result=run();
        QVERIFY(result && result->isEmpty());
        QVERIFY(p.words[0].alternative.text.isEmpty());
    }

    void scaledBookGlyphsConfirmScriptsOnNewBases()
    {
        QImage gray(150,70,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(6,5,8,20,Qt::black);
        ink.fillRect(35,12,14,16,Qt::black);
        ink.fillRect(51,22,4,10,Qt::black);
        ink.fillRect(75,12,14,16,Qt::black);
        ink.fillRect(91,5,4,10,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        auto ref=word("1",6);
        ref.bounds={6,5,8,20};
        auto p=page({word("A1",35),word("K1",75)},"eng");
        p.words[0].bounds={35,12,20,20};
        p.words[1].bounds={75,5,20,23};
        auto &model=book.glyphs;
        model.learnPage(1,gray,{ref});
        model.learnPage(2,gray,{ref,ref});
        QVERIFY(!model.match(gray,p.words[0].bounds,1,p.words[0]));
        auto weak=ref;
        weak.confidence=35;
        model.learnPage(3,gray,{weak});
        QVERIFY(!model.match(gray,p.words[0].bounds,1,p.words[0]));
        model.learnPage(3,gray,{ref});
        const auto raised=model.match(gray,p.words[1].bounds,1,p.words[1]);
        QCOMPARE(raised.index,QChar('1'));
        QCOMPARE(raised.role,QChar('^'));
        QCOMPARE(raised.box,QRect(91,5,4,10));
        QVector<processing::PendingInlinePair> pending{
            {p.words[0].id,"A1",{},p.words[0].bounds,{{"A_1","A_{1}",true}}},
            {p.words[1].id,"K1",{},p.words[1].bounds,{{"K^1","K^{1}",true}}}};
        auto original=p;
        QVERIFY(processing::revisitInlinePairs(p,gray,book,pending));
        QCOMPARE(p.words[0].scripts.size(),1);
        QCOMPARE(p.words[1].scripts.size(),1);
        QCOMPARE(p.words[0].scripts.first().position,core::ScriptPosition::Subscript);
        QCOMPARE(p.words[1].scripts.first().position,core::ScriptPosition::Superscript);
        QCOMPARE(p.words[1].text,"K1");
        auto conflicting=ref;
        conflicting.text=conflicting.originalText="l";
        model.learnPage(4,gray,{conflicting});
        QVERIFY(!processing::revisitInlinePairs(original,gray,book,pending));
        model.learnPage(4,gray,{});
        model.learnPage(2,gray,{});
        QVERIFY(!processing::revisitInlinePairs(original,gray,book,pending));
    }

    void tuckedScriptRequiresOtherPagesWithMatchingProportions()
    {
        for (const bool raised : {false,true}) {
            const auto render=[&](int left, int shift=0, int height=16) {
                QImage gray(64,72,QImage::Format_Grayscale8);
                gray.fill(Qt::white);
                QPainter ink(&gray);
                ink.fillRect(8,20,4,24,Qt::black);
                ink.fillRect(8,raised ? 40 : 20,20,4,Qt::black);
                ink.fillRect(left,(raised ? 27 : 49)+shift-height,8,height,Qt::black);
                ink.end();
                return gray;
            };
            const auto source=render(31), tucked=render(25);
            auto ref=word(raised ? "L^{1}" : "T_{1}",8);
            ref.bounds=source.rect();
            ref.layoutBlock=true;
            ref.reviewed=true;
            ref.fontFamily="Serif";
            auto target=word(raised ? "L1" : "T1",8);
            target.bounds=tucked.rect();
            target.fontFamily=ref.fontFamily;
            processing::BookGlyphModel model;
            for (int n : {1,2,3,4}) model.learnPage(n,source,{ref,ref});
            QVERIFY(!model.match(tucked,target.bounds,4,target));
            const auto vote=model.match(tucked,target.bounds,5,target);
            QCOMPARE(vote.role,QChar(raised ? '^' : '_'));
            QCOMPARE(vote.index,QChar('1'));
            QCOMPARE(vote.box,QRect(25,raised ? 11 : 33,8,16));
            QVERIFY(vote.strong);
            QVERIFY(!model.match(render(25,5),target.bounds,5,target));
            QVERIFY(!model.match(render(25,0,11),target.bounds,5,target));
            QVERIFY(!model.match(render(20),target.bounds,5,target));
            auto other=target;
            other.fontFamily="Sans";
            QVERIFY(!model.match(tucked,other.bounds,5,other));
            other=target;
            other.reviewed=true;
            QVERIFY(!model.match(tucked,other.bounds,5,other));
            model.learnPage(4,tucked,{ref});
            QVERIFY(!model.match(tucked,target.bounds,5,target));
            QVERIFY(model.match(source,target.bounds,5,target));
        }
    }

    void glyphReviewPreservesFunctionAndManualEdits()
    {
        QImage gray(160,60,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        for (auto x : {5,73,114}) {
            ink.fillRect(x,12,12,2,Qt::black);
            ink.fillRect(x,26,12,2,Qt::black);
            for (int i=0;i<14;++i) ink.fillRect(x+9-i*9/13,13+i,3,1,Qt::black);
        }
        ink.fillRect(48,10,11,20,Qt::black);
        ink.fillRect(64,8,3,24,Qt::black);
        ink.fillRect(90,8,3,24,Qt::black);
        ink.end();
        auto ref=word("z",5);
        ref.bounds={5,12,12,16};
        processing::BookGlyphModel model;
        for (int n : {2,3}) model.learnPage(n,gray,{ref});
        auto p=page({word("T(x)",48),word("L",114)},"eng");
        p.words[0].bounds={48,8,45,24};
        p.words[1].bounds={114,12,12,16};
        p.words[1].layoutBlock=true;
        auto reviewed=p;
        reviewed.words[0].reviewed=true;
        QVERIFY(!processing::BookGlyphModel::hasCandidates(reviewed));
        QVERIFY(!model.suggestSymbols(reviewed,gray));
        QVERIFY(processing::BookGlyphModel::hasCandidates(p));
        QVERIFY(model.suggestSymbols(p,gray));
        QCOMPARE(p.words[0].text,"T(x)");
        QCOMPARE(p.words[0].alternative.text,"T(z)");
        QVERIFY(p.words[1].alternative.text.isEmpty());
        ref.text=ref.originalText="Z";
        for (int n : {2,3}) model.learnPage(n,gray,{ref});
        QVERIFY(!model.suggestSymbols(p,gray));
        p.regions[0].type="equation";
        QVERIFY(model.suggestSymbols(p,gray));
        QCOMPARE(p.words[1].alternative.text,"Z");
        QCOMPARE(p.words[0].alternative.text,"T(z)");
        auto wrongCase=p;
        auto &target=wrongCase.words[1];
        target.alternative={};
        target.text=target.originalText="z";
        QVERIFY(!model.suggestSymbols(wrongCase,gray));
        ref.reviewed=true;
        model.learnCorrections(2,gray,{ref});
        QVERIFY(model.suggestSymbols(wrongCase,gray));
        QCOMPARE(target.text,"z");
        QCOMPARE(target.alternative.text,"Z");
    }

    void reviewedIndexCanTeachAnotherPageWithoutChangingItsText()
    {
        QImage gray(150,60,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(6,12,16,16,Qt::black);
        ink.fillRect(24,22,4,10,Qt::black);
        ink.end();
        auto ref=word("A_{t}",6);
        ref.bounds={6,12,22,20};
        ref.layoutBlock=true;
        auto p=page({ref},"eng");
        processing::BookSubscripts book;
        auto &model=book.glyphs;
        model.learnPage(2,gray,{ref});
        QVERIFY(!model.suggestSymbols(p,gray));
        ref.reviewed=true;
        ref.text="A_{i}";
        model.learnCorrections(2,gray,{ref});
        QVERIFY(!model.match(gray,ref.bounds,2,p.words[0]));
        auto vote=model.match(gray,ref.bounds,1,p.words[0]);
        QVERIFY(vote.reviewedMatch);
        QVERIFY(!vote.strong);
        auto raised=p;
        raised.words[0].text=raised.words[0].originalText="A^{t}";
        QVERIFY(!model.suggestSymbols(raised,gray));
        QVERIFY(model.suggestSymbols(p,gray));
        QCOMPARE(p.words[0].alternative.text,"A_{i}");
        QCOMPARE(p.words[0].text,"A_{t}");
        QVERIFY(!model.suggestSymbols(p,gray));
        auto native=page({word("Ki",6)},"eng");
        native.words[0].bounds=ref.bounds;
        QVector<processing::PendingInlinePair> pending{
            {native.words[0].id,"Ki",{},ref.bounds,{{"K_i","K_{i}",true}}}};
        QVERIFY(processing::revisitInlinePairs(native,gray,book,pending));
        QVERIFY(native.words[0].scripts.isEmpty());
        QCOMPARE(native.words[0].alternative.text,"K_{i}");
        ref.text="not a formula";
        model.learnCorrections(2,gray,{ref});
        QVERIFY(model.empty());
    }

    void bookLearnsFromAlignedWordsWithDetachedDots()
    {
        QImage gray(90,60,QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(4,4,12,20,Qt::black);
        ink.fillRect(20,4,6,4,Qt::black);
        ink.fillRect(20,12,6,12,Qt::black);
        ink.fillRect(30,4,12,20,Qt::black);
        ink.fillRect(50,12,14,16,Qt::black);
        ink.fillRect(66,22,3,2,Qt::black);
        ink.fillRect(66,26,3,6,Qt::black);
        ink.end();
        auto ref=word("did",4);
        ref.bounds={4,4,38,20};
        processing::BookGlyphModel model;
        for (int n : {2,3}) model.learnPage(n,gray,{ref});
        const QRect target(50,12,19,20);
        const auto vote=model.match(gray,target,1,{});
        QCOMPARE(vote.index,QChar('i'));
        QCOMPARE(vote.role,QChar('_'));
        ref.text=ref.originalText="dad";
        model.learnPage(3,gray,{ref});
        QVERIFY(!model.match(gray,target,1,{}));
    }

    void ambiguousPrintedIndicesLeaveTheNativeReadingUnchanged()
    {
        auto p=page({word("Hl",10)},"eng");
        p.number=1;
        p.words[0].bounds={10,10,23,20};
        auto gray=image(p).convertToFormat(QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        auto ref=p.words[0];
        ref.reviewed=ref.layoutBlock=true;
        ref.text=ref.originalText="\\(H_{i}\\)";
        processing::learnReviewedPairs(book,2,gray,{ref});
        QCOMPARE(book.examples.size(),1);
        // The same printed shape supports two different indices.
        auto alternate=book.examples.first();
        alternate.base='K';
        alternate.index='j';
        alternate.page=3;
        book.examples.append(alternate);
        QVector<processing::PendingInlinePair> pending{
            {p.words[0].id,"Hl",{},p.words[0].bounds,{{"H_j","H_{j}",false},{"H_i","H_{i}",false}}}};
        QVERIFY(!processing::revisitInlinePairs(p,gray,book,pending));
        QCOMPARE(p.words.first().text,"Hl");
        QVERIFY(p.words.first().alternative.text.isEmpty());
        QVERIFY(p.words.first().scripts.isEmpty());
    }

    void bookCanMatchAnIndexUnderAnUnrelatedBase()
    {
        auto p=page({word("Hl",10)},"eng");
        p.words[0].bounds={10,10,23,20};
        auto gray=image(p).convertToFormat(QImage::Format_Grayscale8);
        gray.fill(Qt::white);
        QPainter ink(&gray);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.fillRect(64,10,8,16,Qt::black);
        ink.fillRect(74,20,6,10,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        auto reference=page({word("\\(K_{1}\\)",64)});
        reference.words[0].layoutBlock=true;
        reference.words[0].bounds={64,10,16,20};
        reference.number=2;
        processing::refinePageSymbols(reference,gray,{},&book);
        const auto hint=[&] {
            return processing::bookPairCandidate(gray,p.words[0].bounds,p.words[0],p.number,book,true);
        };
        QCOMPARE(book.examples.size(),1);
        book.examples.append(book.examples.first());
        QVERIFY(hint().isEmpty());
        reference.number=3;
        processing::refinePageSymbols(reference,gray,{},&book);
        QCOMPARE(hint(),"?_1");
        QVERIFY(processing::bookPairCandidate(gray,p.words[0].bounds,p.words[0],p.number,book).isEmpty());
        QVERIFY(!processing::applyBookScript(p.words[0],"H_{1}",gray,book));
        QVector<processing::PendingInlinePair> pending{
            {p.words[0].id,"Hl",{},p.words[0].bounds,{{"H_1","H_{1}",true}}}};
        auto earlier=p;
        QVERIFY(processing::revisitInlinePairs(earlier,gray,book,pending));
        QCOMPARE(earlier.words[0].alternative.text,"H_{1}");
        QCOMPARE(earlier.words[0].text,"Hl");
        QVERIFY(earlier.words[0].scripts.isEmpty());
        p.words[0].bold=true;
        QVERIFY(hint().isEmpty());
        p.words[0].bold=false;
        auto other=book.examples.first();
        other.index='7';
        book.examples.append(other);
        QVERIFY(hint().isEmpty());
        book.examples.clear();
        book.powers.append(other);
        book.powers.first().reviewed=true;
        QVERIFY(hint().isEmpty()); // A power cannot teach a lowered index.
        auto body=p;
        body.number=4;
        body.words[0].layoutBlock=true;
        body.words[0].text=body.words[0].originalText="\\(H_{2}\\)";
        body.words[0].reviewed=true;
        auto different=gray;
        QPainter pen(&different);
        pen.fillRect(28,21,5,8,Qt::white);
        pen.end();
        processing::refinePageSymbols(body,different,{},&book);
        QCOMPARE(book.examples.size(),1);
        QCOMPARE(hint(),"H_?");
    }

    void corroboratedScriptsAreReviewOnly()
    {
        const auto model=temporary.filePath("corroborated.json");
        const auto restore=useInlineRunner(model);
        auto raw=page({word("2e0",10),word("Iz",70),word("AB",130),word("KL",190)},"eng");
        QVector<processing::InlineMathCrop> input;
        for (const auto &w : raw.words) input.append({{int(input.size())},w.bounds});
        write(model,R"([
            {"math":0.97,"readings":[{"text":"2\\epsilon _{0}","confidence":0.58,"corroborated":true}]},
            {"math":0.96,"readings":[{"text":"I_{2}","confidence":0.65,"corroborated":true}]},
            {"math":0.99,"readings":[{"text":"A_{B}","confidence":0.54,"corroborated":true}]},
            {"math":0.99,"readings":[{"text":"K_{L}","confidence":0.70}]}
        ])");
        auto result=raw;
        QVERIFY(processing::suggestInlineMath(model,result,image(raw),input,nullptr,{}));
        QCOMPARE(result.words[0].alternative.text,"2\\epsilon _{0}");
        for (int i=0;i<raw.words.size();++i) {
            QCOMPARE(result.words[i].text,raw.words[i].text);
            QVERIFY(result.words[i].scripts.isEmpty());
            if (i) QVERIFY(result.words[i].alternative.text.isEmpty());
        }
        raw.words[0].reviewed=true;
        QVERIFY(processing::suggestInlineMath(model,raw,image(raw),input,nullptr,{}));
        QVERIFY(raw.words[0].alternative.text.isEmpty());
    }

    void bookConfidenceRequiresTheDisputedGlyphAndCannotAutoEdit()
    {
        const auto model=temporary.filePath("book-confidence.json");
        const auto restore=useInlineRunner(model);
        auto raw=page({word("Hl",10)},"eng");
        raw.words[0].bounds={10,10,23,20};
        auto scan=image(raw);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.fillRect(64,10,8,16,Qt::black);
        ink.fillRect(74,20,6,10,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        auto ref=page({word("\\(K_{1}\\)",64)});
        ref.number=2;
        ref.words[0].layoutBlock=true;
        ref.words[0].reviewed=true;
        ref.words[0].bounds={64,10,16,20};
        processing::refinePageSymbols(ref,scan,{},&book);
        const QVector<processing::InlineMathCrop> input{{{0},raw.words[0].bounds}};
        auto check=[&](double math, double score, const QString &first, const QString &alternative,
                       const QString &expected, const processing::BookSubscripts *refs) {
            const QString output=R"([{"math":%1,"readings":[{"text":"%2","confidence":0.83},
                {"text":"%3","confidence":0.33,"book_confidence":%4}]}])";
            write(model,output.arg(math).arg(first,alternative).arg(score).toUtf8());
            auto p=raw;
            QVERIFY(processing::suggestInlineMath(model,p,scan,input,refs,{}));
            QCOMPARE(p.words[0].text,"Hl");
            QVERIFY(p.words[0].scripts.isEmpty());
            QCOMPARE(p.words[0].alternative.text,expected);
        };
        check(.899,.99,"H_{l}","H_{1}","",&book);
        check(.90,.55,"H_{l}","H_{1}","H_{1}",&book);
        check(.99,.54,"H_{l}","H_{1}","H_{l}",&book);
        check(.99,.99,"H_{l}","H_{1}","H_{l}",nullptr);
        check(.99,.99,"H_{l}","H_{7}","H_{l}",&book);
        check(.99,.99,"H_{l}","H^{1}","H_{l}",&book);
        check(.99,.99,"H_{1}","K_{1}","H_{1}",&book);
        check(.99,.99,"H_{l}","K_{1}","H_{l}",&book);
        // Even a matching reference must not turn a corroborated
        // suggestion into an automatic edit, now or on a later page.
        write(model,R"([{"math":0.99,"readings":[{"text":"H_{1}","confidence":0.99,"corroborated":true}]}])");
        auto uncertain=raw;
        QVector<processing::PendingInlinePair> deferred;
        QVERIFY(processing::suggestInlineMath(model,uncertain,scan,input,&book,{},&deferred));
        QVERIFY(!deferred.isEmpty());
        QVERIFY(!deferred.first().choices.first().unambiguous);
        QCOMPARE(uncertain.words[0].alternative.text,"H_{1}");
        QVERIFY(uncertain.words[0].scripts.isEmpty());
        check(.99,.99,"H_{l}","H_{1}","H_{1}",&book);
        auto p=raw;
        QVector<processing::PendingInlinePair> pending;
        QVERIFY(processing::suggestInlineMath(model,p,scan,input,nullptr,{},&pending));
        QCOMPARE(p.words[0].alternative.text,"H_{l}");
        QVERIFY(processing::revisitInlinePairs(p,scan,book,pending));
        QCOMPARE(p.words[0].alternative.text,"H_{1}");
        QCOMPARE(p.words[0].text,"Hl");
        QVERIFY(p.words[0].scripts.isEmpty());
    }

    void frozenBookRechecksBothScriptRolesAndProtectsEdits()
    {
        const auto oldPython=qgetenv("YAGF_INLINE_MATH_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (oldPython.isNull()) qunsetenv("YAGF_INLINE_MATH_PYTHON");
            else qputenv("YAGF_INLINE_MATH_PYTHON",oldPython);
        });
        const auto runner=temporary.filePath("batch-pairs-python");
        write(runner,R"(#!/usr/bin/python3
import os, json
hints = json.loads(os.environ.get("YAGF_INLINE_PAIR_HINTS", "{}"))
assert not hints or hints == {"0":"H_1", "1":"S^3"}
print('[{"math":0.99,"readings":[{"text":"H_{l}","confidence":0.82},{"text":"H_{1}","confidence":0.70}]},'
      '{"math":0.99,"readings":[{"text":"S^{3}","confidence":0.97}]}]')
)");
        QVERIFY(QFile::setPermissions(runner,QFileDevice::ReadOwner|QFileDevice::ExeOwner));
        qputenv("YAGF_INLINE_MATH_PYTHON",QFile::encodeName(runner));
        auto p=page({word("Hl",10),word("S3",60)},"eng");
        p.words[0].bounds={10,10,23,20};
        p.words[1].bounds={60,10,23,20};
        auto scan=image(p);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.fillRect(60,14,15,16,Qt::black);
        ink.fillRect(77,10,6,10,Qt::black);
        ink.end();
        const QVector<processing::InlineMathCrop> input{{{0},p.words[0].bounds},{{1},p.words[1].bounds}};
        QVector<processing::PendingInlinePair> pending;
        const auto raw=p;
        QVERIFY(processing::suggestInlineMath(runner,p,scan,input,nullptr,{},&pending));
        QCOMPARE(pending.size(),2);
        QCOMPARE(p.words[0].alternative.text,"H_{l}");
        processing::BookSubscripts book;
        auto reference=raw;
        for (auto &w : reference.words) {
            w.layoutBlock=true;
            w.text=w.originalText=w.text=="S3" ? "\\(S^{3}\\)" : "\\(H_{1}\\)";
        }
        auto gray=scan.convertToFormat(QImage::Format_Grayscale8);
        const auto match=[&](int i) {
            return processing::bookPairCandidate(gray,p.words[i].bounds,p.words[i],p.number,book);
        };
        reference.number=2;
        processing::refinePageSymbols(reference,scan,{},&book);
        book.examples.append(book.examples.first());
        QVERIFY(match(0).isEmpty()); // duplicate of the same ink
        QVERIFY(!processing::revisitInlinePairs(p,scan,book,pending));
        reference.number=3;
        processing::refinePageSymbols(reference,scan,{},&book);
        QCOMPARE(match(0),"H_1");
        QCOMPARE(match(1),"S^3");
        QVERIFY(processing::bookPairCandidate(gray,p.words[1].bounds,p.words[1],3,book).isEmpty());
        auto withHints=raw;
        QVERIFY(processing::suggestInlineMath(runner,withHints,scan,input,&book,{}));
        QCOMPARE(withHints.words[1].htmlText(),"S<sup>3</sup>");
        auto decorated=raw;
        auto accented=input;
        accented[1].standardReading={"formula","{\\hat{S}}^{3}",{"S3"},true,{"from-formula"}};
        QVector<processing::PendingInlinePair> after;
        QVERIFY(processing::suggestInlineMath(runner,decorated,scan,accented,&book,{},&after));
        processing::revisitInlinePairs(decorated,scan,book,after);
        QCOMPARE(decorated.words[1].text,"S3");
        QVERIFY(decorated.words[1].scripts.isEmpty());
        QCOMPARE(decorated.words[1].alternative.text,"{\\hat{S}}^{3}");
        QCOMPARE(decorated.words[1].alternative.historyIds,QStringList{"from-formula"});
        auto conflict=book;
        auto other=book.examples.first();
        other.index='7';
        conflict.examples.append(other);
        QVERIFY(processing::bookPairCandidate(gray,p.words[0].bounds,p.words[0],p.number,conflict).isEmpty());
        auto edited=p;
        edited.words[0].reviewed=true;
        edited.words[1].bounds.translate(1,0);
        QVERIFY(!processing::revisitInlinePairs(edited,scan,book,pending));
        QVERIFY(processing::revisitInlinePairs(p,scan,book,pending));
        QCOMPARE(p.words[0].text,"Hl");
        QCOMPARE(p.words[0].alternative.text,"H_{1}");
        QCOMPARE(p.words[1].htmlText(),"S<sup>3</sup>");
        QCOMPARE(p.words[1].readingEngine,processing::inlineMathEngine);
        QVERIFY(!processing::revisitInlinePairs(p,scan,book,pending));
        processing::BookSubscripts reviewed;
        processing::refinePageSymbols(p,scan,{},&reviewed);
        QVERIFY(reviewed.powers.isEmpty());
        p.words[1].reviewed=true;
        reference.number=p.number;
        reference.words[1].text=reference.words[1].originalText="\\(S^{2}\\)";
        processing::refinePageSymbols(reference,scan,{},&reviewed);
        QCOMPARE(reviewed.powers.first().index,'2');
        processing::learnReviewedPairs(reviewed,p.number,scan,p.words);
        QCOMPARE(reviewed.powers.size(),1);
        QCOMPARE(processing::bookPairCandidate(gray,raw.words[1].bounds,raw.words[1],4,reviewed),"S^3");
    }

    void automaticScriptsRequireConfidenceGeometryAndBookAgreement()
    {
        const auto oldPython=qgetenv("YAGF_INLINE_MATH_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (oldPython.isNull()) qunsetenv("YAGF_INLINE_MATH_PYTHON");
            else qputenv("YAGF_INLINE_MATH_PYTHON",oldPython);
        });
        const auto model=temporary.filePath("pairs.json");
        const auto runner=temporary.filePath("pairs-python");
        write(runner,"#!/usr/bin/python3\nimport sys\nprint(open(sys.argv[2]).read())\n");
        QVERIFY(QFile::setPermissions(runner,QFileDevice::ReadOwner|QFileDevice::ExeOwner));
        qputenv("YAGF_INLINE_MATH_PYTHON",QFile::encodeName(runner));
        auto p=page({word("Hl.",10),word("S3",60)},"zz_ZZ");
        p.words[0].bounds={10,10,30,20};
        p.words[1].bounds={60,10,23,20};
        auto scan=image(p);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.fillRect(37,23,3,3,Qt::black);
        ink.fillRect(60,14,15,16,Qt::black);
        ink.fillRect(77,10,6,10,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        auto reference=p;
        reference.number=2;
        for (auto &w : reference.words) {
            w.layoutBlock=true;
            w.text=w.originalText=w.text=="S3" ? "\\(S^{3}\\)" : "\\(H_{1}\\)";
        }
        processing::refinePageSymbols(reference,scan,{},&book);
        QCOMPARE(book.examples.size(),1);
        QCOMPARE(book.powers.size(),1);
        const QVector<processing::InlineMathCrop> input{{{0},p.words[0].bounds},{{1},p.words[1].bounds}};
        const auto run=[&](core::OcrPage &copy, const processing::BookSubscripts *refs, double math, double confidence) {
            const QString output=R"([{"math":%1,"readings":[{"text":"H_{1}","confidence":%2}]},
                {"math":%1,"readings":[{"text":"S^{3}","confidence":%2}]}])";
            write(model,output.arg(math).arg(confidence).toUtf8());
            QVERIFY(processing::suggestInlineMath(model,copy,scan,input,refs,{}));
        };
        auto accepted=p;
        run(accepted,&book,.99,.97);
        QCOMPARE(accepted.words[0].htmlText(),"H<sub>1</sub>.");
        QCOMPARE(accepted.words[1].htmlText(),"S<sup>3</sup>");
        QCOMPARE(accepted.words[0].scripts.first().imageBox(accepted.words[0].bounds),QRect(27,20,6,10));
        for (int i=0;i<2;++i) {
            QCOMPARE(accepted.words[i].readingEngine,processing::inlineMathEngine);
            QCOMPARE(accepted.words[i].sourceWordIds,p.words[i].sourceWordIds);
            QCOMPARE(accepted.words[i].bounds,p.words[i].bounds);
            QVERIFY(accepted.words[i].alternative.text.isEmpty());
            QVERIFY(!accepted.words[i].reviewed);
        }
        processing::BookSubscripts empty;
        processing::refinePageSymbols(accepted,scan,{},&empty);
        QVERIFY(empty.examples.isEmpty() && empty.powers.isEmpty());
        for (int reason=0;reason<4;++reason) {
            auto copy=p;
            auto refs=book;
            if (reason==3) {
                auto competing=refs.examples.front();
                competing.index='7';
                refs.examples.append(competing);
                refs.powers.first().confirmed=false;
            }
            run(copy,reason==0 ? nullptr : &refs,reason==1 ? .94 : .99,reason==2 ? .90 : .97);
            QCOMPARE(copy.words[0].htmlText(),"Hl.");
            QCOMPARE(copy.words[1].htmlText(),"S3");
            QVERIFY(copy.words[0].alternative.formula && copy.words[1].alternative.formula);
        }
        auto flat=scan;
        QPainter baseline(&flat);
        baseline.fillRect(p.words[1].bounds,Qt::white);
        baseline.fillRect(60,14,15,16,Qt::black);
        baseline.fillRect(77,20,6,10,Qt::black);
        baseline.end();
        QVERIFY(!processing::applyBookScript(p.words[1],"S^{3}",flat.convertToFormat(QImage::Format_Grayscale8),book));
        auto other=p.words[0];
        other.text=other.originalText="H2.";
        QVERIFY(!processing::applyBookScript(other,"H_{1}",scan.convertToFormat(QImage::Format_Grayscale8),book));
        write(model,R"([{"math":0.99,"readings":[{"text":"H_{1}","confidence":0.99},
            {"text":"H_{l}","confidence":0.94}]},{"math":0.99,"readings":[{"text":"S^{3}","confidence":0.99}]}])");
        auto disputed=p;
        disputed.words[1].reviewed=true;
        QVERIFY(processing::suggestInlineMath(model,disputed,scan,input,&book,{}));
        QCOMPARE(disputed.words[0].htmlText(),"Hl.");
        QCOMPARE(disputed.words[0].alternative.text,"H_{1}.");
        QCOMPARE(disputed.words[1].htmlText(),"S3");
        QVERIFY(disputed.words[1].alternative.text.isEmpty());
    }

    void neuralPassSharesDetectedWindowsAndLeavesLongFormulasIntact()
    {
        const auto oldModel=qgetenv("YAGF_INLINE_MATH_MODEL");
        const auto oldPython=qgetenv("YAGF_INLINE_MATH_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (oldModel.isNull()) qunsetenv("YAGF_INLINE_MATH_MODEL");
            else qputenv("YAGF_INLINE_MATH_MODEL",oldModel);
            if (oldPython.isNull()) qunsetenv("YAGF_INLINE_MATH_PYTHON");
            else qputenv("YAGF_INLINE_MATH_PYTHON",oldPython);
        });
        const auto model=temporary.filePath("windows.json");
        const auto runner=temporary.filePath("windows-python");
        write(runner,"#!/usr/bin/python3\nimport sys,shutil\nassert len(sys.argv)==5\n"
            "shutil.copyfile(sys.argv[3],sys.argv[2]+'.png')\nprint(open(sys.argv[2]).read())\n");
        QVERIFY(QFile::setPermissions(runner,QFileDevice::ReadOwner|QFileDevice::ExeOwner));
        write(model,R"([{"math":0.99,"readings":[{"text":"H_{1}","confidence":0.99}]},
                         {"math":0.99,"readings":[{"text":"S^{3}","confidence":0.99}]}])");
        qputenv("YAGF_INLINE_MATH_PYTHON",QFile::encodeName(runner));
        qputenv("YAGF_INLINE_MATH_MODEL",QFile::encodeName(model));
        response("plain");
        auto p=page({word("Hl",10),word("\\(S^{3}\\)",70),word("\\(x_{1}+x_{2}+x_{3}=0\\)",140),
                     word("H1",330),word("S3",380),word("H1",430)},"zz_ZZ");
        p.words[0].bounds={10,10,23,20};
        p.words[1].layoutBlock=p.words[2].layoutBlock=true;
        p.words[2].bounds.setWidth(170);
        p.words[4].scripts={{1,1,{.5,0,.4,.5},core::ScriptPosition::Superscript}};
        p.words[5].reviewed=true;
        auto scan=image(p);
        p.imageRegions={{"mix",scan.rect(),{},false,"mixed"},
                        {"detected",p.words[0].bounds,{},false,"math",true,"inline_formula_scan"},
                        {"short",p.words[1].bounds,{},false,"math",true,"inline_formula_scan"},
                        {"long",p.words[2].bounds,{},false,"math",true,"inline_formula_scan"},
                        {"manual",p.words[3].bounds,{},false,"math"}};
        const QRegion shape=QRegion(p.words[0].bounds)-QRect(10,10,3,3);
        p.imageRegions[1].setShape(shape);
        auto original=p;
        const auto result=processing::collectSpellingFormulaReadings(p,scan,{});
        QVERIFY(result && result->isEmpty());
        QImage saved(model+".png");
        QCOMPARE(saved.size(),p.words[0].bounds.size());
        QCOMPARE(saved.pixelColor(0,0),QColor(Qt::white));
        QCOMPARE(saved.pixelColor(10,10),QColor(Qt::black));
        QCOMPARE(p.words[0].alternative.text,"H_{1}");
        for (int i=1;i<p.words.size();++i) {
            QCOMPARE(p.words[i].htmlText(),original.words[i].htmlText());
            QVERIFY(p.words[i].alternative.text.isEmpty());
        }
        QCOMPARE(p.imageRegions.size(),original.imageRegions.size());

        // A separate reference confirms the same pair on a later pass.
        // An ordinary formula retry may also have suggested a different index.
        auto reference=page({word("\\(H_{1}\\)",10)});
        reference.number=2;
        reference.words[0].bounds=p.words[0].bounds;
        reference.words[0].layoutBlock=true;
        QPainter ink(&scan);
        ink.fillRect(p.words[0].bounds,Qt::white);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        processing::refinePageSymbols(reference,scan,{},&book);
        QCOMPARE(book.examples.size(),1);
        auto retry=original;
        retry.imageRegions.removeAt(1);
        retry.words[0].text=retry.words[0].originalText="H1";
        response("H_{7}");
        const auto checked=processing::collectSpellingFormulaReadings(retry,scan,{},{},nullptr,{},&book);
        QVERIFY(checked && checked->isEmpty());
        QCOMPARE(retry.words[0].htmlText(),"H<sub>1</sub>");
        QCOMPARE(retry.words[0].readingEngine,processing::inlineMathEngine);
        QVERIFY(retry.words[0].alternative.text.isEmpty());
        QCOMPARE(retry.imageRegions.size(),original.imageRegions.size()-1);
        qputenv("YAGF_INLINE_MATH_MODEL","");
        QVERIFY(processing::inlineMathModelPath().isEmpty());
    }

    void nestedScriptsRequireIndependentReadingsAndMatchingInk()
    {
        const auto model=temporary.filePath("arguments.json");
        const auto restore=useInlineRunner(model);
        auto p=page({word("(ji)q",10),word("(Foo)",70),word("Goo",170)});
        p.words[0].bounds={10,10,36,21};
        p.words[1].bounds={70,10,68,21};
        p.words[2].bounds={170,11,30,19};
        for (auto &w : p.words) w.confidence=30;
        auto scan=image(p);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        for (QRect r : QList<QRect>{{10,10,4,20},{16,11,9,18},{27,19,5,10},{35,10,4,20},{41,19,5,11},
            {70,11,13,15},{85,19,6,10},{93,10,4,20},{100,11,14,15},{115,22,15,8},{134,10,4,20},
            {170,11,14,15},{185,22,15,8},{240,11,13,15},{255,19,6,10}})
            ink.fillRect(r,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        auto reference=page({word("\\(H_{1}\\)",240)});
        reference.words[0].bounds={240,11,21,18};
        reference.words[0].layoutBlock=true;
        processing::refinePageSymbols(reference,scan,{},&book);
        QCOMPARE(book.examples.size(),1);
        QVector<processing::InlineMathCrop> input;
        for (int i=0;i<3;++i) input.append({{i},p.words[i].bounds});
        input[0].standardReading={"formula","(j_{i})_{k}",{"(ji)q"},true,{}};
        input[2].standardReading={"formula","G_{\\infty}",{"Goo"},true,{}};
        write(model,R"json([null,
            {"math":0.999,"readings":[{"text":"H_{1}(G_{\\infty})","confidence":0.89}]},
            {"math":0.999,"readings":[{"text":"G_{\\infty}","confidence":0.99}]},
            {"math":0.999,"readings":[{"text":"j_{i}","confidence":0.89}]},
            {"math":0.999,"readings":[{"text":"G_{\\infty}","confidence":0.98}]},
            {"math":0.999,"readings":[{"text":"H_{1}","confidence":0.95}]}])json");
        auto result=p;
        QVERIFY(processing::suggestInlineMath(model,result,scan,input,&book,{}));
        QCOMPARE(result.words[0].htmlText(),"(j<sub>i</sub>)q");
        QCOMPARE(result.words[0].alternative.text,"(j_{i})_{k}");
        QCOMPARE(result.words[1].htmlText(),"H<sub>1</sub>(G<sub>∞</sub>)");
        QCOMPARE(result.words[1].scripts[1].imageBox(result.words[1].bounds),QRect(115,22,15,8));
        QCOMPARE(result.words[2].htmlText(),"G<sub>∞</sub>");
        QCOMPARE(result.words[2].sourceWordIds,p.words[2].sourceWordIds);
        for (int failure=0;failure<3;++failure) {
            auto copy=p;
            auto checks=input;
            auto image=scan;
            checks[0].standardReading.text="(j_{1})";
            if (failure==0) checks[2].standardReading.text="G_{0}";
            if (failure==1) {
                QPainter erase(&image);
                erase.fillRect(190,22,10,8,Qt::white);
            }
            QVERIFY(processing::suggestInlineMath(model,copy,image,checks,failure==2 ? nullptr : &book,{}));
            for (int i=0;i<3;++i) QCOMPARE(copy.words[i].htmlText(),p.words[i].htmlText());
        }
    }

    void preserveAnActualSignOrManualFormula()
    {
        const QString source="\\((f_{+})_{k}:X\\to Y.\\)";
        for (int mode=0;mode<3;++mode) {
            const auto model=temporary.filePath(QString("sign-%1.json").arg(mode));
            const auto restore=useInlineRunner(model,true);
            write(model,R"([{"math":0.999,"readings":[{"text":"f_{i}","confidence":0.98}]}])");
            auto p=page({word(source,10)},"eng");
            auto &w=p.words[0];
            w.layoutBlock=w.geometryInferred=true;
            w.bounds={10,10,160,21};
            p.imageRegions={{"pair",w.bounds,{},false,"math",mode!=2,"inline_formula_scan"}};
            auto scan=image(p);
            scan.fill(Qt::white);
            QPainter ink(&scan);
            for (QRect r : QList<QRect>{{10,10,4,20},{16,11,9,18},{28,21,3,7},{36,10,4,20}})
                ink.fillRect(r,Qt::black);
            if (mode==1) ink.fillRect(26,23,7,3,Qt::black);
            ink.end();
            auto result=processing::collectSpellingFormulaReadings(p,scan,{});
            QVERIFY(result && result->isEmpty());
            QCOMPARE(p.words[0].text,source);
            QCOMPARE(QFileInfo::exists(model+".png"),mode==0);
        }
    }

    void signIndexRequiresTwoMatchingParenthesizedPairs()
    {
        const auto model=temporary.filePath("sign-index.json");
        const auto restore=useInlineRunner(model);
        const QString source="\\((f_{+})_{k}:X\\to Y.\\)";
        auto p=page({word(source,10),word("(fi)q",200),word("(fi),",260)},"eng");
        p.words[0].layoutBlock=true;
        p.words[0].bounds={10,10,160,21};
        p.words[0].readingEngine="formula";
        p.words[0].sourceWordIds={"ink1","ink2"};
        auto scan=image(p);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        QVector<processing::InlineMathCrop> input;
        for (int i=0;i<3;++i) {
            const int x=p.words[i].bounds.left();
            for (QRect r : QList<QRect>{{x,10,4,20},{x+6,11,9,18},{x+17,21,4,7},{x+24,10,4,20}})
                ink.fillRect(r,Qt::black);
            if (!i) {
                input.append({{i},QRect(x+6,10,15,21),{},{},int(source.indexOf('+'))});
                continue;
            }
            p.words[i].bounds={x,10,32,21};
            p.words[i].confidence=30;
            input.append({{i},p.words[i].bounds});
            input.last().standardReading={"formula","(f_{i})_{k}",{p.words[i].text},true,{}};
        }
        ink.end();
        const QByteArray output=R"json([
            {"math":0.999,"readings":[{"text":"f_{i}","confidence":0.81}]},null,null,
            {"math":0.999,"readings":[{"text":"f_{i}","confidence":0.96}]},
            {"math":0.999,"readings":[{"text":"f_{i}","confidence":0.98}]}])json";
        write(model,output);
        auto accepted=p;
        QVERIFY(processing::suggestInlineMath(model,accepted,scan,input,nullptr,{}));
        QCOMPARE(accepted.words[0].text,"\\((f_{i})_{k}:X\\to Y.\\)");
        QCOMPARE(accepted.words[0].alternative.text,source);
        QCOMPARE(accepted.words[0].sourceWordIds,p.words[0].sourceWordIds);
        for (int failure=0;failure<5;++failure) {
            auto copy=p;
            auto checks=input;
            auto prediction=output;
            if (!failure) checks[2].standardReading.text="(f_{1})";
            if (failure==1) {
                copy.words[2].bounds=copy.words[1].bounds;
                checks[2].shape=copy.words[2].bounds;
            }
            if (failure==2) prediction.replace("0.81","0.69");
            if (failure==3) prediction.replace("0.98","0.58");
            if (failure==4) copy.words[0].reviewed=true;
            write(model,prediction);
            QVERIFY(processing::suggestInlineMath(model,copy,scan,checks,nullptr,{}));
            QCOMPARE(copy.words[0].text,source);
            QVERIFY(copy.words[0].alternative.text.isEmpty());
        }
    }

    void weakSuperscriptCannotDisplaceAPrime()
    {
        const auto model=temporary.filePath("prime.json");
        const auto restore=useInlineRunner(model);
        auto p=page({word("X’",10),word("X′",60),word("X'",110)});
        p.words[2].confidence=25;
        QVector<processing::InlineMathCrop> input;
        for (int i=0;i<3;++i) input.append({{i},p.words[i].bounds});
        write(model,R"([{"math":0.99,"readings":[{"text":"X^{t}","confidence":0.85}]},
            {"math":0.99,"readings":[{"text":"X^{t}","confidence":0.96}]},
            {"math":0.99,"readings":[{"text":"X^{t}","confidence":0.85}]}])");
        QVERIFY(processing::suggestInlineMath(model,p,image(p),input,nullptr,{}));
        QVERIFY(p.words[0].alternative.text.isEmpty());
        QCOMPARE(p.words[1].alternative.text,"X^{t}");
        QCOMPARE(p.words[2].alternative.text,"X^{t}");
    }

    void shortDigitCheckPreservesTheCompleteFormula()
    {
        const auto model=temporary.filePath("digit.json");
        const auto restore=useInlineRunner(model,true);
        write(model,R"([{"math":0.99,"readings":[{"text":"T_{i}","confidence":0.86}]}])");
        const QString source="\\(\\pi(L)\\to\\pi(L-T_{1}).\\)";
        auto p=page({word(source,10),word(source,180),word(source,340)});
        auto scan=image(p);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        for (int i=0;i<3;++i) {
            auto &w=p.words[i];
            w.layoutBlock=w.geometryInferred=true;
            w.bounds.setSize({145,21});
            p.imageRegions.append({QString::number(i),w.bounds,{},false,"math",i!=1,"inline_formula_scan"});
            const int left=w.bounds.left()+110;
            ink.fillRect(left,11,16,15,Qt::black);
            ink.fillRect(left+17,i==2 ? 19 : 22,5,i==2 ? 10 : 7,Qt::black);
        }
        ink.end();
        QVERIFY(processing::collectSpellingFormulaReadings(p,scan,{}));
        QCOMPARE(QImage(model+".png").size(),QSize(22,18));
        QCOMPARE(p.words[0].alternative.text,"\\pi(L)\\to\\pi(L-T_{i}).");
        QCOMPARE(p.words[0].alternative.sourceTokens,QStringList{source});
        QCOMPARE(p.words[0].text,source);
        QVERIFY(p.words[1].alternative.text.isEmpty());
        QVERIFY(p.words[2].alternative.text.isEmpty());
    }

    void missingDotNeedsLocalDigitsAndIndependentDottedExamples()
    {
        const auto model=temporary.filePath("local-index.json");
        const auto restore=useInlineRunner(model,true);
        const QString source="\\(f(T_{1}).\\)";
        auto p=page({word(source,10),word("Ti",50),word("Ti",90)});
        auto digits=page({word("\\(U_{1}\\)",130),word("\\(V_{1}\\)",170)});
        auto scan=image(p);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        for (auto &w : p.words) {
            const int x=w.bounds.x();
            w.bounds.setSize({22,18});
            ink.fillRect(x,10,16,15,Qt::black);
            ink.fillRect(x+17,21,5,7,Qt::black);
            if (x==10) {
                w.layoutBlock=true;
                w.readingEngine="formula";
            } else {
                ink.fillRect(x+19,18,2,2,Qt::black);
                w.scripts.append({1,1,{17./22,8./18,5./22,10./18},core::ScriptPosition::Subscript});
            }
        }
        for (auto &w : digits.words) {
            w.bounds.setSize({22,18});
            w.layoutBlock=true;
            const int x=w.bounds.x();
            ink.fillRect(x,10,16,15,Qt::black);
            ink.fillRect(x+19,18,2,10,Qt::black);
            ink.fillRect(x+17,27,5,1,Qt::black);
        }
        ink.end();
        processing::BookSubscripts book;
        processing::refinePageSymbols(digits,scan,{},&book);
        QCOMPARE(book.examples.size(),2);
        const QVector<processing::InlineMathCrop> input{{{0},p.words[0].bounds,{},{},int(source.indexOf('1'))}};
        const QByteArray output=R"([{"math":0.999,"readings":[{"text":"T_{i}","confidence":0.88,"stem":true},
            {"text":"T_{1}","confidence":0.6}]}])";
        write(model,output);
        auto accepted=p;
        QVERIFY(processing::suggestInlineMath(model,accepted,scan,input,&book,{}));
        QCOMPARE(accepted.words[0].text,"\\(f(T_{i}).\\)");
        QCOMPARE(accepted.words[0].sourceWordIds,p.words[0].sourceWordIds);
        QCOMPARE(accepted.words[0].alternative.text,source);
        QCOMPARE(accepted.specialistSpan(0),QVector<int>{0});
        auto reverted=core::WordEditor::acceptSpecialist(accepted,0,source);
        QVERIFY(reverted);
        QCOMPARE(reverted->words[0].text,source);
        processing::BookSubscripts learned;
        processing::refinePageSymbols(accepted,scan,{},&learned);
        QVERIFY(learned.examples.isEmpty());

        for (int failure=0;failure<7;++failure) {
            auto copy=p;
            auto refs=book;
            auto prediction=output;
            if (failure==0) copy.words[2].bounds=copy.words[1].bounds;
            if (failure==1) copy.words[2].text=copy.words[2].originalText="Ui";
            if (failure==2) copy.words[1].readingEngine=processing::inlineMathEngine;
            if (failure==3) refs.examples[1].page++;
            if (failure==4) refs.examples[1].mark.fill(Qt::black);
            if (failure==5) prediction.replace("true","false");
            if (failure==6) prediction.replace("0.6","0.85");
            write(model,prediction);
            QVERIFY(processing::suggestInlineMath(model,copy,scan,input,&refs,{}));
            QCOMPARE(copy.words[0].text,source);
            QCOMPARE(copy.words[0].alternative.text,"f(T_{i}).");
        }
        auto bound=p;
        bound.words[1].layoutBlock=true;
        bound.words[1].scripts.clear();
        bound.words[1].text=bound.words[1].originalText="\\(T_{i}(i=1,2)\\)";
        bound.words[2].text=bound.words[2].originalText="Ui";
        write(model,output);
        QVERIFY(processing::suggestInlineMath(model,bound,scan,input,&book,{}));
        QCOMPARE(bound.words[0].text,accepted.words[0].text);
    }

    void neuralReaderChecksLongIndicesWithoutLosingPunctuation()
    {
        const auto oldModel=qgetenv("YAGF_INLINE_MATH_MODEL");
        const auto oldPython=qgetenv("YAGF_INLINE_MATH_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (oldModel.isNull()) qunsetenv("YAGF_INLINE_MATH_MODEL");
            else qputenv("YAGF_INLINE_MATH_MODEL",oldModel);
            if (oldPython.isNull()) qunsetenv("YAGF_INLINE_MATH_PYTHON");
            else qputenv("YAGF_INLINE_MATH_PYTHON",oldPython);
        });
        const auto model=temporary.filePath("run.json");
        const auto runner=temporary.filePath("run-python");
        write(runner,"#!/usr/bin/python3\nimport sys\nassert len(sys.argv)==4\nprint(open(sys.argv[2]).read())\n");
        QVERIFY(QFile::setPermissions(runner,QFileDevice::ReadOwner|QFileDevice::ExeOwner));
        qputenv("YAGF_INLINE_MATH_PYTHON",QFile::encodeName(runner));
        qputenv("YAGF_INLINE_MATH_MODEL",QFile::encodeName(model));
        response("plain");

        // Both words pass the dictionary check. Only the first has a
        // lowered run, followed by a separate sentence period.
        auto p=page({word("Hello",10),word("world.",75),word("world",160),word("Hello",240)},"eng");
        for (auto &w : p.words) w.bounds.setHeight(20);
        p.words[1].bounds={75,10,57,24};
        p.words[2].bounds.setWidth(50);
        auto scan=image(p);
        p.imageRegions={{"mix",scan.rect(),{},false,"mixed"}};
        QPainter ink(&scan);
        for (int x : {75,160}) {
            ink.fillRect(x,10,57,24,Qt::white);
            ink.fillRect(x,10,13,20,Qt::black);
            for (int k=0;k<4;++k)
                ink.fillRect(x+16+9*k,x==75 ? 24 : 20,6,10,Qt::black);
        }
        ink.fillRect(129,27,3,3,Qt::black);
        ink.end();
        const auto check=[&](QByteArray text, QString expected) {
            auto copy=p;
            write(model,"[{\"math\":0.97,\"readings\":[{\"text\":\""+text+"\",\"confidence\":0.95}]}]");
            const auto result=processing::collectSpellingFormulaReadings(copy,scan,{},{},nullptr,{});
            QVERIFY(result && result->isEmpty());
            QCOMPARE(copy.words[1].text,"world.");
            QCOMPARE(copy.words[1].alternative.text,expected);
            QVERIFY(copy.words[2].alternative.text.isEmpty());
        };
        check("w_{orld}","w_{orld}.");
        check("w_{o}","");
        check("w^{orld}","");
    }

    void neuralReaderChecksTheBaseOfAPowerAgainstBookInk()
    {
        const auto oldPython=qgetenv("YAGF_INLINE_MATH_PYTHON");
        const auto restore=qScopeGuard([&]{
            if (oldPython.isNull()) qunsetenv("YAGF_INLINE_MATH_PYTHON");
            else qputenv("YAGF_INLINE_MATH_PYTHON",oldPython);
        });
        const auto model=temporary.filePath("base-model.json");
        const auto runner=temporary.filePath("base-python");
        write(runner,"#!/usr/bin/python3\nimport sys\nprint(open(sys.argv[2]).read())\n");
        QVERIFY(QFile::setPermissions(runner,QFileDevice::ReadOwner|QFileDevice::ExeOwner));
        qputenv("YAGF_INLINE_MATH_PYTHON",QFile::encodeName(runner));
        write(model,R"([{"math":0.97,"readings":[{"text":"K^{n}","confidence":0.76},
            {"text":"\\Lambda ^{n}","alternate":"base","confidence":0.60}]}])");
        auto reference=page({word("\\(\\Lambda^{m}\\)",10)});
        reference.number=1;
        reference.words[0].layoutBlock=true;
        const QRect box(10,10,23,20);
        reference.words[0].bounds=box;
        auto scan=image(reference);
        QPainter ink(&scan);
        ink.fillRect(box,Qt::white);
        ink.fillRect(10,14,15,16,Qt::black);
        ink.fillRect(27,10,6,10,Qt::black);
        ink.end();
        processing::BookSubscripts book;
        processing::refinePageSymbols(reference,scan,{},&book);
        QCOMPARE(book.powers.size(),1);
        QVERIFY(book.examples.isEmpty());
        auto p=page({word("Kn",10)});
        p.words[0].bounds=box;
        const auto run=[&](const processing::BookSubscripts *dictionary) {
            p.words[0].alternative={};
            QVERIFY(processing::suggestInlineMath(model,p,scan,{{{0},QRegion(box)}},dictionary,{}));
            QCOMPARE(p.words[0].text,"Kn");
        };
        run(nullptr);
        QCOMPARE(p.words[0].alternative.text,"K^{n}");
        run(&book);
        QCOMPARE(p.words[0].alternative.text,"\\Lambda ^{n}");
        // A subscript example can support the same letter in a power.
        processing::BookSubscripts lower;
        auto other=reference;
        other.words[0].text=other.words[0].originalText="\\(\\Lambda_{1}\\)";
        auto lowered=scan;
        QPainter lowerInk(&lowered);
        lowerInk.fillRect(box,Qt::white);
        lowerInk.fillRect(10,10,15,16,Qt::black);
        lowerInk.fillRect(27,20,6,10,Qt::black);
        lowerInk.end();
        processing::refinePageSymbols(other,lowered,{},&lower);
        QCOMPARE(lower.examples.size(),1);
        run(&lower);
        QCOMPARE(p.words[0].alternative.text,"\\Lambda ^{n}");
        lower.examples.first().body.invertPixels();
        run(&lower);
        QCOMPARE(p.words[0].alternative.text,"K^{n}");
        p.words[0].bold=true;
        run(&book);
        QCOMPARE(p.words[0].alternative.text,"K^{n}");
        p.words[0].bold=false;
        auto conflicting=book.powers.first();
        conflicting.base='K';
        book.powers.append(conflicting);
        run(&book);
        QCOMPARE(p.words[0].alternative.text,"K^{n}");
        processing::refinePageSymbols(reference,scan,{},&book);
        QCOMPARE(book.powers.size(),1);
        book.powers.first().confirmed=false;
        run(&book);
        QCOMPARE(p.words[0].alternative.text,"K^{n}");
        // The clipped and expanded views refer to one word and give at
        // most one suggestion. Use the stronger accepted reading.
        const auto compare=[&](double expanded, double original, const QString &expected) {
            const QString output=R"([{"math":0.97,"readings":[{"text":"K^{n}","confidence":%1}]},
                {"math":0.97,"readings":[{"text":"K^{m}","confidence":%2}]}])";
            write(model,output.arg(expanded).arg(original).toUtf8());
            p.words[0].alternative={};
            QVERIFY(processing::suggestInlineMath(model,p,scan,{{{0},QRegion(box),box.adjusted(0,0,-2,0)}},nullptr,{}));
            QCOMPARE(p.words[0].alternative.text,expected);
        };
        compare(.82,.97,"K^{m}");
        compare(.98,.88,"K^{n}");
        write(model,R"json([{"math":0.99,"readings":[{"text":"(_{n})","confidence":0.97}]}])json");
        run(nullptr);
        QVERIFY(p.words[0].alternative.text.isEmpty());
    }

    void shortAssignmentsBypassDictionaryIdentifierExclusions()
    {
        response("p_{3}=2,");
        for (const auto &tokens : {QStringList{"рз=2,"}, QStringList{"р3=2,"}, QStringList{"p3=2,"},
                                  QStringList{"рз", "=", "2,"}}) {
            QVector<core::OcrWord> words{word("русский", 10)};
            int x = 80;
            for (const auto &token : tokens) { words.append(word(token, x)); x += 45; }
            words.append(word("слово", x+20));
            auto p = page(words);
            QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
            QCOMPARE(crops().size(), 1);
            QCOMPARE(p.words[1].alternative.text, "p_{3}=2,");
            QCOMPARE(p.specialistSpan(1).size(), tokens.size());
            QVERIFY(p.words[0].alternative.text.isEmpty());
            QVERIFY(p.words.last().alternative.text.isEmpty());
        }
        auto p = page({word("р3=2", 10)}, "zz_ZZ");
        QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
        QVERIFY(p.words[0].alternative.formula);
    }

    void lineBreaksAreJoinedForSpellingAndNeverRetriedAsFragments()
    {
        for (const auto &parts : {QStringList{"пере-", "нос", "rus"},
                                  QStringList{"recog‐", "nition", "eng"},
                                  QStringList{"Zeilen\u00ad", "umbruch", "deu"}}) {
            auto p = page({word(parts[0], 120), word(parts[1], 10, 35, 2)}, parts[2]);
            const auto spelling = core::wordSpelling(p);
            QCOMPARE(spelling.continuations, (QSet<int>{0, 1}));
            QCOMPARE(spelling.tokens[0], spelling.tokens[1]);
            QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
            QVERIFY(crops().isEmpty());
            core::SpellChecker checker; checker.setLanguages({parts[2]});
            core::OcrDocument document; document.sourcePath = "scan.png"; document.replacePage(p);
            const auto queue = core::buildVerificationQueue(document, [&](const auto &, const auto &, const auto &token) {
                return checker.isMisspelled(token);
            });
            QVERIFY(queue.items.isEmpty());
        }
        auto p = page({word("пере", 80), word("-", 123), word("нос", 10, 35, 2)});
        QCOMPARE(core::wordSpelling(p).continuations, (QSet<int>{0, 1, 2}));
        QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
        QVERIFY(crops().isEmpty());
        p.words[2].block = 2; // A different column or paragraph is not a continuation.
        QVERIFY(core::wordSpelling(p).continuations.isEmpty());
    }

    void textReadingsAndFailedCropsKeepNativeOcr()
    {
        for (const auto &reading : {"some text", "\\text{word+word}", "\\mathrm{word}", "\\mathrm{must}"}) {
            response(reading);
            auto p = page({word("qzxqzxqzx", 10)}, "eng");
            QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
            QVERIFY(p.words[0].alternative.text.isEmpty());
            QCOMPARE(p.words[0].text, "qzxqzxqzx");
        }
        response("x=1", true);
        auto p = page({word("qzxqzxqzx", 10), word("qzxqzxqzx", 10, 50, 2)}, "eng");
        const auto result = processing::collectSpellingFormulaReadings(p, image(p), {});
        QVERIFY(result); QVERIFY(result->join(' ').contains("bad crop"));
        QVERIFY(p.words[0].alternative.formula);
        QVERIFY(p.words[1].alternative.text.isEmpty());
        std::stop_source stop; stop.request_stop();
        const auto cancelled = processing::collectSpellingFormulaReadings(p, image(p), stop.get_token());
        QVERIFY(!cancelled); QVERIFY(cancelled.error().cancelled);
    }

    void checksExplicitTextAndPreservesReviewedWordsAndExistingReadings()
    {
        auto p = page({word("qzxqzxqzx", 10), word("qzxqzxqzx", 70), word("qzxqzxqzx", 130), word("qzxqzxqzx", 190)}, "eng");
        p.words[0].reviewed = true;
        p.words[1].alternative = {"existing", "original alternative", {p.words[1].text, p.words[2].text}, false};
        p.imageRegions = {{"text", {185, 0, 70, 40}, "eng", false, "text"}};
        response("\\hat{b}");
        QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
        QCOMPARE(crops().size(),1);
        QCOMPARE(p.words[3].alternative.text,"\\hat{b}");
        QCOMPARE(p.words[3].text,"qzxqzxqzx");
        QCOMPARE(p.imageRegions[0].content,"text");
        QVERIFY(p.words[0].alternative.text.isEmpty());
        QCOMPARE(p.words[1].alternative.engine, "existing");
        QFile::remove(temporary.filePath("crops.json"));
        p.words[3].alternative = {};
        p.imageRegions[0].notText = true;
        QVERIFY(processing::collectSpellingFormulaReadings(p, image(p), {}));
        QVERIFY(crops().isEmpty());
    }

    void checksEveryBatchOnVeryNoisyPages()
    {
        auto p = page({}, "eng");
        p.height = p.sourceHeight = 2800;
        for (int i = 0; i < 130; ++i) p.words.append(word("qzxqzxqzx", 10, 10+20*i, i+1));
        p.rebuildHierarchy();
        const auto result = processing::collectSpellingFormulaReadings(p, image(p), {});
        QVERIFY(result); QVERIFY(result->isEmpty());
        QCOMPARE(crops().size(), 2);
        QVERIFY(p.words[127].alternative.formula);
        QVERIFY(p.words[128].alternative.formula);
        QVERIFY(p.words[129].alternative.formula);
        QCOMPARE(p.words[129].text, "qzxqzxqzx");
    }

    void plainLayoutItemsUseTheRequestedLanguageWithoutRecheckingMath()
    {
        auto p = page({word("Hello qzxqzxqzx",10),word("abzz⊂cdzz",70),
                       word("\\(Q_{foo}\\)",140),word("world",200)},"auto");
        p.words[0].layoutBlock = true;
        p.words[0].geometryInferred = true;
        const auto checks = processing::spellingCandidates(p,image(p),"eng",{});
        QCOMPARE(checks.size(),2);
        QCOMPARE(checks[0].index,0);
        QVERIFY(checks[0].misspelled);
        QVERIFY(!checks[0].mathNotation);
        QCOMPARE(checks[1].index,1);
        QVERIFY(checks[1].mathNotation);
        QVERIFY(p.words[0].layoutBlock);
    }

    void laterPageRefinesEarlierPageOnceWithoutAnotherOcrCall()
    {
        class BatchEngine : public FixtureTextEngine {
        public:
            using FixtureTextEngine::FixtureTextEngine;
            int calls=0;
            std::expected<core::RecognitionResult, processing::OcrError> recognizeResult(
                const QImage &, const processing::OcrOptions &options, std::stop_token) override
            {
                ++calls;
                const bool formula=options.pageNumber==2;
                auto result=page({word(formula ? "\\pi_{1}" : "7",10)},"eng");
                result.number=result.words[0].page=options.pageNumber;
                result.words[0].layoutBlock=formula;
                result.words[0].bounds={10,10,23,20};
                if (formula) result.regions[0].type="equation";
                result.rebuildHierarchy();
                return processing::recognitionFromPage(result);
            }
        };
        core::OcrDocument document;
        document.totalPages=2;
        document.sourcePath=temporary.filePath("batch-script.png");
        QImage scan(500,160,QImage::Format_RGB32);
        scan.fill(Qt::white);
        QPainter ink(&scan);
        ink.fillRect(10,10,15,16,Qt::black);
        ink.fillRect(27,20,6,10,Qt::black);
        ink.end();
        QVERIFY(scan.save(document.sourcePath));
        processing::DocumentProcessor processor(nullptr,&document);
        auto engine=std::make_unique<BatchEngine>(core::OcrPage{},"fixture");
        const auto *fixture=engine.get();
        processor.setEngine(std::move(engine));
        QStringList results;
        connect(&processor,&processing::DocumentProcessor::batchPageRecognized,this,
            [&](const core::OcrPage &p){document.pages.append(p);});
        connect(&processor,&processing::DocumentProcessor::batchPageRefined,this,
            [&](const core::OcrPage &p){results.append(p.words.first().htmlText());});
        QSignalSpy finished(&processor,&processing::DocumentProcessor::batchFinished);
        QSignalSpy failed(&processor,&processing::DocumentProcessor::failed);
        processor.recognizePages({{1,"eng",{}},{2,"eng",{}}});
        QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(),5000);
        QVERIFY(failed.isEmpty());
        QCOMPARE(finished.size(),1);
        QCOMPARE(fixture->calls,2);
        QCOMPARE(document.pages.size(),2);
        QCOMPARE(document.pages[0].words[0].text,"7");
        QCOMPARE(results,QStringList{"π<sub>1</sub>"});
    }

    void documentProcessorResetsSubscriptsOnSourceChange()
    {
        const QString path=temporary.filePath("indexed-letter.png");
        auto source=page({word("\\pi_{1}",10)});
        source.words[0].layoutBlock=true;
        source.words[0].bounds={10,10,23,20};
        source.regions[0].type="equation";
        source.rebuildHierarchy();
        QImage scan(source.width,source.height,QImage::Format_RGB32);
        scan.fill(Qt::white);
        QPainter painter(&scan);
        painter.fillRect(10,10,15,16,Qt::black);
        painter.fillRect(27,20,6,10,Qt::black);
        painter.end();
        QVERIFY(scan.save(path));

        processing::DocumentProcessor processor;
        QStringList results;
        connect(&processor,&processing::DocumentProcessor::recognized,this,
            [&](const core::OcrPage &p){if (p.words.size()==1) results.append(p.words.first().htmlText());});
        QSignalSpy failed(&processor,&processing::DocumentProcessor::failed);
        processor.setEngine(std::make_unique<FixtureTextEngine>(source,"fixture"));
        processor.recognize(path,"eng",1);
        QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(),5000);
        QVERIFY(failed.isEmpty());

        auto target=page({word("7",10)});
        target.number=2;
        target.words[0].bounds=source.words[0].bounds;
        target.rebuildHierarchy();
        processor.setEngine(std::make_unique<FixtureTextEngine>(target,"fixture"));
        processor.recognize(path,"eng",2);
        QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(),5000);
        QVERIFY(failed.isEmpty());
        QCOMPARE(results.size(),2);
        QCOMPARE(results.last(),"π<sub>1</sub>");
        processor.resetSource();
        processor.recognize(path,"eng",2);
        QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(),5000);
        QVERIFY(failed.isEmpty());
        QCOMPARE(results.size(),3);
        QCOMPARE(results.last(),"7");
    }

    void recognitionPipelineRetriesAndRawModeBypasses()
    {
        const auto raw = page({word("русский", 10), word("абвгджзщщ", 70)});
        const QString path = temporary.filePath("scan.png");
        QVERIFY(image(raw).save(path));
        core::OcrDocument document;
        document.sourcePath = path;
        processing::DocumentProcessor processor(nullptr, &document);
        processor.setEngine(std::make_unique<FixtureTextEngine>(raw,"tesseract",false));
        core::OcrPage recognized;
        connect(&processor, &processing::DocumentProcessor::recognized, this,
            [&](core::OcrPage result, const QPoint &, const QRect &) { recognized = std::move(result); });
        QSignalSpy failed(&processor, &processing::DocumentProcessor::failed);
        processor.recognize(path, "rus", 1);
        QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(), 5000);
        QVERIFY(failed.isEmpty());
        QCOMPARE(recognized.words.size(), 2);
        QVERIFY(recognized.words[1].alternative.formula);
        QCOMPARE(crops().size(), 1);
        QFile::remove(temporary.filePath("crops.json"));
        document.useRawOcrOutput = true;
        processor.recognize(path, "rus", 1);
        QTRY_VERIFY_WITH_TIMEOUT(!processor.isBusy(), 5000);
        QVERIFY(failed.isEmpty());
        QCOMPARE(recognized.words.size(), 2);
        QVERIFY(recognized.words[1].alternative.text.isEmpty());
        QVERIFY(crops().isEmpty());
    }
};

QTEST_GUILESS_MAIN(SpellingFormulasTests)
#include "spellingformulas_tests.moc"
