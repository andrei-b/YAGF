#include "spellingformulas.h"
#include "nestedformula.h"
#include "documentprocessor.h"
#include "spellchecker.h"
#include "verificationqueue.h"
#include "wordeditor.h"
#include "wordspelling.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QPainter>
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
