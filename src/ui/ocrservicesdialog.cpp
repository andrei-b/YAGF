#include "ocrservicesdialog.h"
#include <QComboBox>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFrame>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QStyle>
#include <QToolButton>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <algorithm>

namespace yagf::ui {
using namespace processing;
namespace {
constexpr int LocalLanguageRole = Qt::UserRole + 1;
const QString addLanguageKey = QStringLiteral("add-local-language");
const QString removeLanguageKey = QStringLiteral("remove-local-language");

bool hasPageAreaService(const OcrService &service)
{
    return (service.provider=="layout" || service.provider=="granite-docling") && service.supportsPageLayout();
}

QString modelLabel(const OcrService &s) {
    return s.model.isEmpty() || s.label.contains(s.model,Qt::CaseInsensitive) ? s.label : s.label+" — "+s.model;
}
QString modelChoice(const OcrService &s) {
    auto label=modelLabel(s);
    if ((s.provider=="tesseract" || s.provider=="rapid-latex-ocr") && label==ocrProviderLabel(s.provider))
        label=s.provider=="tesseract" ? QStringLiteral("Tesseract") : QStringLiteral("Rapid LaTeX OCR");
    else if (!localOcrProvider(s.provider)) label+=" ("+s.url.authority()+")";
    if (!s.ready && !s.error.isEmpty()) label+=OcrServicesDialog::tr(" — unavailable");
    return label;
}
QString capabilityDetails(const OcrService &s) {
    if (s.provider=="fastimr") return OcrServicesDialog::tr("Printed equations and matrices · CPU · LaTeX · Batched crops");
    const auto p=s.modelProfile();
    QStringList details{OcrServicesDialog::tr("Tasks: %1").arg(p.tasks.join(", "))};
    if(!s.profile)details.append(OcrServicesDialog::tr("Legacy service: other capabilities unknown"));
    else {
        details.append(OcrServicesDialog::tr("Geometry: %1").arg(p.geometry));
        if(!p.formats.isEmpty())details.append(OcrServicesDialog::tr("Formats: %1").arg(p.formats.join(", ")));
        if(!p.languages.isEmpty())details.append(OcrServicesDialog::tr("Languages: %1").arg(p.languages.join(", ")));
        if(p.maxImagePixels)details.append(OcrServicesDialog::tr("Maximum image: %1 pixels").arg(p.maxImagePixels));
        if(p.supportsBatching)details.append(*p.supportsBatching?OcrServicesDialog::tr("Batch requests supported"):OcrServicesDialog::tr("Single-image requests"));
    }
    return details.join(" · ");
}
QString modelDetails(const OcrService &s) {
    const auto state=s.ready ? OcrServicesDialog::tr("Ready") : s.error.isEmpty() ? OcrServicesDialog::tr("Not checked") : OcrServicesDialog::tr("Unavailable: %1").arg(s.error);
    const auto location=localOcrProvider(s.provider) ? OcrServicesDialog::tr("Runs on this computer") : OcrServicesDialog::tr("Remote service: %1").arg(s.url.toString());
    return state+" · "+ocrProviderLabel(s.provider)+'\n'+location+'\n'+capabilityDetails(s);
}
}
// Both selectors expose the same model metadata. Keep the extra capabilities
// behind a disclosure so a long service profile does not bury the controls.
class RecognitionModelPanel final : public QFrame {
    QLabel *state, *location, *details, *hint;
public:
    QComboBox *selector, *inlineEngine = nullptr;
    QCheckBox *collect = nullptr;
    QLineEdit *language = nullptr;
    QPushButton *addLanguage = nullptr;

    explicit RecognitionModelPanel(bool formula, QWidget *parent) : QFrame(parent) {
        setObjectName("recognitionModelPanel");
        const QString prefix = formula ? "formulaOcr" : "textOcr";
        auto *panel = new QVBoxLayout(this);
        panel->setContentsMargins(20,20,20,16);
        panel->setSpacing(8);
        auto *heading = new QHBoxLayout;
        auto *mark = new QLabel(formula ? QStringLiteral("∑") : QStringLiteral("Aa"),this);
        mark->setObjectName(formula ? "formulaMark" : "textMark");
        mark->setAlignment(Qt::AlignCenter);
        mark->setFixedSize(38,38);
        heading->addWidget(mark);
        auto *title = new QLabel(formula ? tr("Formula recognition") : tr("Text recognition"),this);
        title->setObjectName("settingsPanelTitle");
        heading->addWidget(title,1);
        panel->addLayout(heading);
        panel->addSpacing(6);

        if (formula) {
            inlineEngine = new QComboBox(this);
            inlineEngine->setObjectName("inlineFormulaOcrEngine");
            inlineEngine->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            inlineEngine->setMinimumContentsLength(12);
            auto *label = new QLabel(tr("Inline formulas"), this);
            label->setBuddy(inlineEngine);
            panel->addWidget(label);
            panel->addWidget(inlineEngine);
        }
        selector = new QComboBox(this);
        selector->setObjectName(prefix+"Engine");
        selector->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        selector->setMinimumContentsLength(12);
        selector->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Fixed);
        auto *modelLabel = new QLabel(formula ? tr("Standalone formulas") : tr("Model"),this);
        modelLabel->setBuddy(selector);
        panel->addWidget(modelLabel);
        panel->addWidget(selector);

        auto *connection = new QHBoxLayout;
        state = new QLabel(this);
        state->setObjectName("modelState");
        connection->addWidget(state,0,Qt::AlignVCenter);
        location = new QLabel(this);
        location->setObjectName("settingsHint");
        location->setTextFormat(Qt::PlainText);
        location->setWordWrap(true);
        location->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
        connection->addWidget(location,1);
        panel->addLayout(connection);
        panel->addSpacing(10);

        if (formula) {
            collect = new QCheckBox(tr("Save corrected formula crops locally"),this);
            collect->setObjectName("collectFormulaSamples");
            collect->setChecked(QSettings("YAGF","YAGF Revival").value("ocr/collectFormulaSamples",false).toBool());
            collect->setToolTip(tr("Apply correction saves a crop and its edited text in the local formula training folder. Samples remain there after Undo. No upload or automatic training."));
            panel->addWidget(collect);
        } else {
            language = new QLineEdit(this);
            language->setObjectName("textOcrLanguage");
            language->setMaxLength(64);
            language->setPlaceholderText(tr("Follow document language"));
            auto *label = new QLabel(tr("Language"),this);
            label->setBuddy(language);
            panel->addWidget(label);
            auto *languageRow = new QHBoxLayout;
            languageRow->addWidget(language,1);
            addLanguage = new QPushButton(tr("Add language…"),this);
            addLanguage->setObjectName("addSettingsOcrLanguage");
            languageRow->addWidget(addLanguage);
            panel->addLayout(languageRow);
        }
        hint = new QLabel(this);
        hint->setObjectName("settingsHint");
        hint->setWordWrap(true);
        panel->addWidget(hint);
        panel->addStretch();
        auto *toggle = new QToolButton(this);
        toggle->setObjectName(prefix+"DetailsToggle");
        toggle->setCheckable(true);
        toggle->setText(tr("Model details"));
        toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        toggle->setArrowType(Qt::RightArrow);
        panel->addWidget(toggle,0,Qt::AlignLeft);
        details = new QLabel(this);
        details->setObjectName(prefix+"ModelDetails");
        details->setTextFormat(Qt::PlainText);
        details->setWordWrap(true);
        details->setTextInteractionFlags(Qt::TextSelectableByMouse);
        details->hide();
        panel->addWidget(details);
        connect(toggle,&QToolButton::toggled,this,[this,toggle](bool open) {
            toggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
            details->setVisible(open);
        });
    }

    void setService(const OcrService &s, const std::optional<OcrService> &inText = {}) {
        if (addLanguage) {
            addLanguage->setVisible(s.provider == "tesseract");
            hint->setText(s.provider == "tesseract" ? tr("Auto detects one language per page. For mixed text, choose multiple languages such as eng+deu.")
                          : s.provider == "paddleocr" ? tr("Enter a language supported by this PaddleOCR service.")
                                                     : tr("This model reports its languages. Additional languages depend on the service."));
        } else {
            QString message = !inText ? tr("Inline math uses the bundled reader and local formula OCR.")
                : inText->provider=="fastimr" ? tr("FastIMR reads expressions and checks scripts against the book. Uncertain crops can retry locally with Rapid LaTeX OCR.")
                : localOcrProvider(inText->provider) ? tr("Inline formulas run locally.")
                : tr("Inline formulas and suspected math in text go to %1.").arg(inText->url.authority());
            if (s.provider=="fastimr") message += " " + tr("Standalone equations can retry locally with Rapid LaTeX OCR.");
            hint->setText(message);
            inlineEngine->setToolTip(inlineEngine->currentText()+'\n'+message);
            selector->setAccessibleDescription(tr("Standalone equation reader"));
        }
        const QString availability = s.ready ? "ready" : s.error.isEmpty() ? "unknown" : "offline";
        if (state->property("availability").toString() != availability) {
            state->setProperty("availability",availability);
            state->style()->unpolish(state);
            state->style()->polish(state);
        }
        state->setText(s.ready ? tr("Ready") : s.error.isEmpty() ? tr("Not checked") : tr("Unavailable"));
        state->setToolTip(s.error);
        location->setText(localOcrProvider(s.provider) ? tr("This computer") : s.url.authority());
        location->setToolTip(s.url.toString());
        const auto description = modelDetails(s);
        selector->setToolTip(modelChoice(s)+'\n'+description);
        details->setText(inText ? tr("Inline formulas — %1\nStandalone formulas — %2")
            .arg(inText->provider=="fastimr" ? tr("Expressions and book-assisted scripts on this computer") : modelDetails(*inText),
                 description) : description);
    }
};
OcrServicesDialog::OcrServicesDialog(QVector<OcrService> services,OcrService active,QWidget *parent,OcrService formulas,QString layoutToken,
                                     std::optional<OcrService> inText)
    :QDialog(parent),entries(std::move(services)),primary(std::move(active)) {
    setObjectName("ocrServicesDialog"); setWindowTitle(tr("Recognition settings"));
    resize(QSize(960,600).boundedTo(screen()->availableGeometry().size()-QSize(32,64)));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(22,18,22,16);
    layout->setSpacing(12);
    auto *header = new QHBoxLayout;
    auto *title = new QLabel(windowTitle(),this);
    title->setObjectName("recognitionSettingsTitle");
    header->addWidget(title,1);
    scan = new QPushButton(tr("Refresh models"),this);
    scan->setObjectName("discoverOcrServices");
    scan->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
    header->addWidget(scan);
    stopButton = new QPushButton(tr("Stop"),this);
    header->addWidget(stopButton);
    layout->addLayout(header);

    auto *tabs = new QTabWidget(this);
    tabs->setObjectName("recognitionSettingsTabs");
    layout->addWidget(tabs,1);
    auto *scroll = new QScrollArea(tabs);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    auto *recognitionPage = new QWidget;
    recognitionPage->setObjectName("recognitionPage");
    auto *recognition = new QVBoxLayout(recognitionPage);
    recognition->setContentsMargins(14,16,14,12);
    recognition->setSpacing(12);
    modelPanels = new QBoxLayout(QBoxLayout::LeftToRight);
    modelPanels->setSpacing(12);
    textPanel = new RecognitionModelPanel(false,recognitionPage);
    formulaPanel = new RecognitionModelPanel(true,recognitionPage);
    modelPanels->addWidget(textPanel,1);
    modelPanels->addWidget(formulaPanel,1);
    textEngine = textPanel->selector;
    textLanguage = textPanel->language;
    formulaEngine = formulaPanel->selector;
    recognition->addLayout(modelPanels);
    recognition->addStretch();
    scroll->setWidget(recognitionPage);
    tabs->addTab(scroll,tr("Recognition"));

    auto *layoutPage = new QWidget(tabs);
    tabs->addTab(layoutPage,tr("Page layout"));
    auto *pageLayout = new QVBoxLayout(layoutPage);
    pageLayout->setContentsMargins(14,16,14,12);
    auto *layoutCard = new QFrame(layoutPage);
    layoutCard->setObjectName("layoutServicePanel");
    auto *layoutForm = new QFormLayout(layoutCard);
    layoutForm->setContentsMargins(20,18,20,20);
    layoutForm->setVerticalSpacing(12);
    layoutForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    auto *layoutTitle = new QLabel(tr("AI page layout"),layoutCard);
    layoutTitle->setObjectName("settingsPanelTitle");
    layoutForm->addRow(layoutTitle);
    auto *layoutHelp = new QLabel(tr("Detect text, formulas and pictures before recognition. Choose a discovered service in Models & services or enter its URL here."),layoutCard);
    layoutHelp->setWordWrap(true);
    layoutHelp->setObjectName("settingsHint");
    layoutForm->addRow(layoutHelp);
    pageLayout->addWidget(layoutCard);

    auto *servicesPage = new QWidget(tabs);
    auto *serviceLayout = new QVBoxLayout(servicesPage);
    serviceLayout->setContentsMargins(14,16,14,12);
    serviceLayout->setSpacing(10);
    tabs->addTab(servicesPage,tr("Models && services"));
    auto *search=new QHBoxLayout;
    hosts=new QLineEdit(QSettings("YAGF","YAGF Revival").value("ocr/discoveryHosts","127.0.0.1").toString(),this); hosts->setObjectName("ocrDiscoveryHosts");
    hosts->setPlaceholderText(tr("127.0.0.1, jetson-host, https://server:8765")); hosts->setToolTip(tr("Host names probe ports 8765–8769, layout on 8771, the gateway on 8772 and PaddleOCR-VL on 8082. A URL or host:port probes that exact service. Existing configured URLs are also checked. Up to 32 endpoints; no document images are sent during discovery."));
    auto *hostsLabel = new QLabel(tr("Discovery hosts"),this); hostsLabel->setBuddy(hosts); search->addWidget(hostsLabel); search->addWidget(hosts,1);
    serviceLayout->addLayout(search);
    table=new QTableWidget(0,7,this); table->setObjectName("ocrServicesTable");
    table->setHorizontalHeaderLabels({tr("Compare"),tr("Name"),tr("Model / engine"),tr("Service URL"),tr("Language"),tr("Status"),tr("Recognizes")});
    table->setSelectionBehavior(QAbstractItemView::SelectRows); table->setSelectionMode(QAbstractItemView::SingleSelection); table->verticalHeader()->hide();
    table->setShowGrid(false); table->setAlternatingRowColors(true); table->setWordWrap(false);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive); table->horizontalHeader()->setStretchLastSection(true);
    table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    for (const auto &[column,width]:{std::pair{0,78},{1,160},{2,135},{3,172},{4,84},{5,92},{6,105}}) table->setColumnWidth(column,width);
    serviceLayout->addWidget(table,1);
    connect(textEngine,&QComboBox::currentIndexChanged,this,[this](int index) {
        if (filling || index<0) return;
        const auto key = textEngine->itemData(index).toString();
        if (key == addLanguageKey || key == removeLanguageKey) return;
        const auto code = textEngine->itemData(index, LocalLanguageRole);
        selectTextModel(key, code.isValid() ? std::optional{code.toString()} : std::nullopt);
    });
    connect(textEngine, &QComboBox::activated, this, [this](int index) {
        const auto action = textEngine->itemData(index).toString();
        if (action != addLanguageKey && action != removeLanguageKey) return;
        populateTextModels(); // Actions themselves never become the selected model.
        if (action == removeLanguageKey) {
            QStringList names, codes;
            for (const auto &language : localLanguages) {
                if (hiddenLanguages.contains(language.code)) continue;
                names.append(tr("%1 (%2)").arg(language.name, language.code));
                codes.append(language.code);
            }
            bool ok = false;
            const auto choice = QInputDialog::getItem(this, tr("Remove Tesseract language from list"),
                tr("Choose a language to hide. Its OCR pack stays installed."), names, 0, false, &ok);
            if (ok && names.contains(choice)) {
                hiddenLanguages.append(codes.at(names.indexOf(choice)));
                populateTextModels();
            }
            return;
        }
        if (const auto code = chooseAdditionalOcrLanguage(this, {})) {
            hiddenLanguages.removeAll(*code);
            selectTextModel("local-tesseract", *code);
            refreshLocalLanguages();
        }
    });
    connect(textLanguage, &QLineEdit::textEdited, this, [this](const QString &value) {
        selectTextModel(textEngine->currentData().toString(), value.trimmed());
    });
    connect(textPanel->addLanguage, &QPushButton::clicked, this, [this] {
        if (const auto codes = chooseAdditionalOcrLanguage(this, textLanguage->text())) {
            const auto previousCodes = textLanguage->text().split('+', Qt::SkipEmptyParts);
            for (const auto &code : codes->split('+', Qt::SkipEmptyParts))
                if (!previousCodes.contains(code)) hiddenLanguages.removeAll(code);
            selectTextModel("local-tesseract", *codes);
            refreshLocalLanguages();
        }
    });
    layoutEndpoint=new QLineEdit(QSettings("YAGF","YAGF Revival").value("layout/url",QSettings().value("layout/url","http://127.0.0.1:8771")).toString(),this);
    layoutEndpoint->setObjectName("pageLayoutServiceUrl"); layoutEndpoint->setPlaceholderText(tr("http://layout-host.example:8771 or a local forward"));
    layoutAuth=std::move(layoutToken);
    connect(layoutEndpoint,&QLineEdit::textChanged,this,[this]{if (!filling) layoutAuth.clear();});
    layoutThreshold=new QDoubleSpinBox(this); layoutThreshold->setObjectName("pageLayoutThreshold"); layoutThreshold->setRange(.1,.95); layoutThreshold->setSingleStep(.05); layoutThreshold->setValue(QSettings("YAGF","YAGF Revival").value("layout/threshold",QSettings().value("layout/threshold",.5)).toDouble());
    layoutThreshold->setSizePolicy(QSizePolicy::Maximum,QSizePolicy::Fixed);
    layoutForm->addRow(tr("Service URL"),layoutEndpoint); layoutForm->addRow(tr("Minimum score"),layoutThreshold);
    automaticLayout=new QCheckBox(tr("Use AI page layout before Tesseract page and batch OCR"),this);
    automaticLayout->setObjectName("automaticPageLayout");automaticLayout->setChecked(QSettings("YAGF","YAGF Revival").value("layout/automatic",false).toBool());
    automaticLayout->setToolTip(tr("Refresh automatic blocks with the selected layout service before OCR. Keep manual blocks. Selected-block recognition uses the selected blocks directly."));
    layoutForm->addRow(automaticLayout); pageLayout->addStretch();
    selectedFormula=formulas.key();
    selectedInline=inText ? inText->key() : QStringLiteral("original");
    if (inText && !localOcrProvider(inText->provider) && std::ranges::none_of(entries,[&](const auto &s){return s.key()==selectedInline;}))
        entries.append(*inText);
    connect(formulaPanel->inlineEngine,&QComboBox::currentIndexChanged,this,[this](int index) {
        if (filling || index<0) return;
        selectedInline=formulaPanel->inlineEngine->currentData().toString();
        refresh();
    });
    if (!localOcrProvider(formulas.provider) && std::ranges::none_of(entries,[&](const auto &s){return s.key()==formulas.key();})) entries.append(formulas);
    connect(formulaEngine,&QComboBox::currentIndexChanged,this,[this](int index) {if (!filling && index>=0) {selectedFormula=formulaEngine->itemData(index).toString(); refresh();}});
    auto *tools=new QHBoxLayout; add=new QPushButton(tr("Add service…"),this); remove=new QPushButton(tr("Remove"),this); usePrimary=new QPushButton(tr("Use for text"),this); usePrimary->setObjectName("usePrimaryOcrService");
    add->setObjectName("addOcrService");
    useFormula=new QPushButton(tr("Use for standalone formulas"),this); useFormula->setObjectName("useFormulaOcrService");
    connect(useFormula,&QPushButton::clicked,this,[this] {const int row=table->currentRow(); if (row>=0 && entries[row].supportsFormulas()) {selectedFormula=entries[row].key(); populate(row);}});
    useLayout=new QPushButton(tr("Use for layout"),this); useLayout->setObjectName("useLayoutService");
    // The page-area dialog currently speaks yagf-layout/1. A layout task on an
    // OCR endpoint describes evidence; it does not change the wire protocol.
    connect(useLayout,&QPushButton::clicked,this,[this] {const int row=table->currentRow();if (row>=0 && hasPageAreaService(entries[row])) {layoutEndpoint->setText(entries[row].url.toString());layoutAuth=entries[row].token;}});
    tools->addWidget(add); tools->addWidget(remove); tools->addStretch(); tools->addWidget(useLayout); tools->addWidget(useFormula); tools->addWidget(usePrimary); serviceLayout->addLayout(tools);
    auto *auth=new QHBoxLayout; auth->addWidget(new QLabel(tr("Service token"),this)); token=new QLineEdit(this); token->setObjectName("ocrServiceToken"); token->setEchoMode(QLineEdit::Password); token->setPlaceholderText(tr("Optional bearer token; kept only in memory")); auth->addWidget(token,1); serviceLayout->addLayout(auth);
    summary=new QLabel(this); summary->setTextFormat(Qt::PlainText); summary->setWordWrap(true);
    summary->setObjectName("comparisonSummary");
    serviceLayout->addWidget(summary);
    auto *footer=new QHBoxLayout;
    status=new QLabel(this); status->setObjectName("ocrDiscoveryStatus"); status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    footer->addWidget(status,1);
    comparisonWarning=new QLabel(tr("Select at most three comparison engines in Models & services to save."),this);
    comparisonWarning->setObjectName("comparisonWarning");
    comparisonWarning->setWordWrap(true);
    footer->addWidget(comparisonWarning,1);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Save|QDialogButtonBox::Cancel,this);
    saveButton=buttons->button(QDialogButtonBox::Save);
    saveButton->setObjectName("primaryButton");
    saveButton->style()->unpolish(saveButton);
    saveButton->style()->polish(saveButton);
    footer->addWidget(buttons);
    layout->addLayout(footer);
    if (std::ranges::none_of(entries,[](const auto &s){return s.provider=="tesseract";})) {
        OcrService local; local.provider="tesseract"; local.label=ocrProviderLabel(local.provider); local.ready=!QStandardPaths::findExecutable("tesseract").isEmpty(); entries.prepend(local);
    }
    if ((ocrProviders().contains(primary.provider) || primary.profile) && std::ranges::none_of(entries,[&](const auto &s){return s.key()==primary.key();})) entries.append(primary);
    for (auto &s:entries) if (s.key()==primary.key()) {s.language=primary.language;s.token=primary.token;}
    connect(table,&QTableWidget::cellChanged,this,[this](int row,int column) {
        if (filling || row<0 || row>=entries.size()) return;
        auto &s=entries[row]; const auto previous=s.key();
        if (column==0) s.enabled=table->item(row,0)->checkState()==Qt::Checked;
        else if (column==1) s.label=table->item(row,1)->text().trimmed();
        else if (column==3) {s.url=QUrl(table->item(row,3)->text().trimmed()); s.token.clear(); s.ready=false;}
        else if (column==4) s.language=table->item(row,4)->text().trimmed();
        if (selectedPrimary==previous || (selectedPrimary.isEmpty() && primary.key()==previous)) selectedPrimary=s.key();
        if (selectedFormula==previous) selectedFormula=s.key();
        populateTextModels();
        if (selectedInline==previous) selectedInline=s.key();
        for (auto *choice : {formulaEngine,formulaPanel->inlineEngine}) {
            const auto chosen=choice->findData(previous);
            if (chosen<0) continue;
            choice->setItemData(chosen,s.key());
            choice->setItemText(chosen,modelChoice(s));
        }
        refresh();
    });
    connect(table,&QTableWidget::currentCellChanged,this,[this] {const int row=table->currentRow(); const QSignalBlocker block(token); token->setText(row>=0 && row<entries.size() ? entries[row].token : QString()); refresh();});
    connect(token,&QLineEdit::textEdited,this,[this](const QString &value) {const int row=table->currentRow(); if (row>=0) {entries[row].token=value;if (entries[row].supportsPageLayout() && entries[row].url.toString()==pageLayoutUrl()) layoutAuth=value;}});
    connect(scan,&QPushButton::clicked,this,&OcrServicesDialog::discover); connect(stopButton,&QPushButton::clicked,this,[this]{stop.request_stop();});
    connect(usePrimary,&QPushButton::clicked,this,&OcrServicesDialog::choosePrimary); connect(add,&QPushButton::clicked,this,&OcrServicesDialog::addService);
    connect(remove,&QPushButton::clicked,this,[this] {const int row=table->currentRow(); if (row<0 || localOcrProvider(entries[row].provider)) return; if (entries[row].key()==selectedPrimary || (selectedPrimary.isEmpty() && entries[row].key()==primary.key())) selectedPrimary="local-tesseract"; if (entries[row].key()==selectedFormula) selectedFormula=localFormulaService().key(); entries.removeAt(row); populate();});
    connect(buttons,&QDialogButtonBox::accepted,this,&OcrServicesDialog::save); connect(buttons,&QDialogButtonBox::rejected,this,&OcrServicesDialog::reject);
    hiddenLanguages = QSettings("YAGF","YAGF Revival").value("ocr/hiddenTesseractLanguages").toStringList();
    connect(&languageWatcher, &QFutureWatcherBase::finished, this, [this] {
        localLanguages = languageWatcher.result();
        populateTextModels();
        refresh();
    });
    connect(&watcher,&QFutureWatcherBase::finished,this,[this] {
        busy=false; auto result=watcher.result();
        if (!result) status->setText(result.error().cancelled ? tr("Discovery stopped.") : result.error().message);
        else {
            for (auto &s:entries) if (!localOcrProvider(s.provider)) {s.ready=false; s.error=tr("No response in this discovery");}
            for (auto discovered:result->services) {
                auto found=std::ranges::find_if(entries,[&](const auto &s){return s.key()==discovered.key();});
                if (found==entries.end()) {if (entries.size()<64) entries.append(std::move(discovered));}
                else {found->ready=discovered.ready; found->error=discovered.error; if (found->language.isEmpty()) found->language=discovered.language; found->tasks=discovered.tasks; found->model=discovered.model;found->profile=discovered.profile;found->protocol=discovered.protocol;}
            }
            const int ready=std::ranges::count_if(result->services,[](const auto &s){return s.ready;});
            status->setText(ready ? tr("Discovery complete · %1 remote services ready").arg(ready) : tr("Discovery complete · no remote services ready"));
            status->setToolTip(result->diagnostics.join('\n'));
        }
        populate();
    });
    populate();
}
OcrServicesDialog::~OcrServicesDialog() {stop.request_stop(); watcher.waitForFinished();}
void OcrServicesDialog::resizeEvent(QResizeEvent *event) {
    QDialog::resizeEvent(event);
    if (modelPanels) modelPanels->setDirection(event->size().width() >= 60*fontMetrics().horizontalAdvance('M')
        ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
}
void OcrServicesDialog::reject() {stop.request_stop(); QDialog::reject();}
void OcrServicesDialog::showEvent(QShowEvent *event) {QDialog::showEvent(event); if (!opened) {opened=true; QTimer::singleShot(0,this,&OcrServicesDialog::discover);}}
void OcrServicesDialog::populate(int selected) {
    filling=true; table->setRowCount(entries.size());
    for (int row=0;row<entries.size();++row) {
        const auto &s=entries[row];
        auto *check=new QTableWidgetItem; check->setFlags(Qt::ItemIsEnabled|Qt::ItemIsSelectable|Qt::ItemIsUserCheckable); check->setCheckState(s.enabled ? Qt::Checked : Qt::Unchecked); if (!s.supportsText()) check->setFlags(Qt::ItemIsEnabled|Qt::ItemIsSelectable); table->setItem(row,0,check);
        const QStringList values{s.label,s.model.isEmpty() ? ocrProviderLabel(s.provider) : s.model,s.url.toString(),s.language,s.ready ? tr("Ready") : s.error.isEmpty() ? tr("Not checked") : s.error,
            s.modelProfile().tasks.join(", ")};
        for (int column=1;column<7;++column) {
            auto *item=new QTableWidgetItem(values[column-1]); item->setToolTip(values[column-1]);
            if(column==6)item->setToolTip(capabilityDetails(s));
            if (column==2 || column==5 || column==6 || (column==3 && s.provider=="tesseract")) item->setFlags(item->flags()&~Qt::ItemIsEditable);
            if (column==4) item->setToolTip(tr("An empty local Tesseract language follows the primary language. Remote services normally report their fixed language or auto."));
            table->setItem(row,column,item);
        }
        table->setRowHeight(row,std::max(32,table->fontMetrics().height()+14));
    }
    populateTextModels();
    for (auto *choice : {formulaEngine,formulaPanel->inlineEngine}) {
        choice->clear();
        const bool inText = choice==formulaPanel->inlineEngine;
        if (inText) choice->addItem(tr("Original inline reader"),"original");
        const auto addFormula = [&](const OcrService &service) {
            const auto name = service.provider=="fastimr"
                ? (inText ? tr("%1 · Inline") : tr("%1 · Full formulas")).arg(service.model)
                : modelChoice(service);
            choice->addItem(service.provider=="fastimr" && !service.ready
                ? name+tr(" — unavailable") : name,service.key());
            choice->setItemData(choice->count()-1,service.provider=="fastimr" && inText
                ? tr("Expressions, arrows, subscripts and superscripts on this computer") : modelDetails(service),Qt::ToolTipRole);
        };
        addFormula(localFormulaService());
        addFormula(fastImrService());
        for (const auto &s : entries)
            if (s.supportsFormulas() && !localOcrProvider(s.provider)) addFormula(s);
        auto &key=inText ? selectedInline : selectedFormula;
        choice->setCurrentIndex(std::max(0,choice->findData(key)));
        key=choice->currentData().toString();
    }
    table->setCurrentCell(entries.isEmpty() ? -1 : std::clamp(selected,0,int(entries.size())-1),1); filling=false; refresh();
}
void OcrServicesDialog::populateTextModels()
{
    const QSignalBlocker block(textEngine);
    const QString activeKey = selectedPrimary.isEmpty() ? primary.key() : selectedPrimary;
    int selected = -1;
    textEngine->clear();
    for (const auto &service : entries) {
        if (!service.supportsText()) continue;
        const auto key = service.key();
        textEngine->addItem(modelChoice(service), key);
        const auto row = textEngine->count() - 1;
        textEngine->setItemData(row, modelDetails(service), Qt::ToolTipRole);
        if (key == activeKey) selected = row;
        if (service.provider != "tesseract") continue;
        textEngine->addItem(tr("Tesseract auto-detect language (local)"),key);
        textEngine->setItemData(row+1,"auto",LocalLanguageRole);
        if (key == activeKey && service.language == "auto") selected = row+1;
        const int firstLanguageRow = textEngine->count();
        for (const auto &language : localLanguages) {
            if (hiddenLanguages.contains(language.code)) continue;
            textEngine->addItem(tr("Tesseract %1 (local)").arg(language.name), key);
            const auto index = textEngine->count() - 1;
            textEngine->setItemData(index, language.code, LocalLanguageRole);
            textEngine->setItemData(index, tr("Local Tesseract language: %1").arg(language.code), Qt::ToolTipRole);
            if (key == activeKey && service.language == language.code) selected = index;
        }
        const bool hasVisibleLanguages = textEngine->count() > firstLanguageRow;
        textEngine->addItem(tr("Add Tesseract language…"), addLanguageKey);
        if (hasVisibleLanguages)
            textEngine->addItem(tr("Remove Tesseract language from list…"), removeLanguageKey);
    }
    textEngine->setCurrentIndex(selected);
}

void OcrServicesDialog::selectTextModel(const QString &key, std::optional<QString> language)
{
    for (auto &service : entries) {
        if (service.key() != key) continue;
        if (language) service.language = *language;
        service.enabled = false;
        selectedPrimary = key;
        populate(table->currentRow());
        return;
    }
}

void OcrServicesDialog::refreshLocalLanguages()
{
    languageWatcher.setFuture(QtConcurrent::run(installedOcrLanguageChoices));
}

void OcrServicesDialog::refresh() {
    const int row=table->currentRow(); const bool selected=row>=0 && row<entries.size();
    const auto active=primaryService(); const auto key=active ? active->key() : primary.key();
    const int enabled=std::ranges::count_if(entries,[&](const auto &s){return s.enabled && s.supportsText() && s.key()!=key;});
    const auto text=std::ranges::find_if(entries,[&](const auto &s){return s.key()==key;});
    const auto &textService=text==entries.end() ? primary : *text;
    textPanel->setService(textService); formulaPanel->setService(formulaService(),inlineFormulaService());
    {const QSignalBlocker block(textLanguage); textLanguage->setText(textService.language);}
    textLanguage->setReadOnly(textService.provider!="tesseract" && textService.provider!="paddleocr");
    textLanguage->setToolTip(textLanguage->isReadOnly() ? tr("Language reported by this model.") : tr("Language used by the selected text model."));
    summary->setText(enabled>3 ? tr("Select at most three companion text engines before saving.") : tr("Comparison engines selected: %1 of 3").arg(enabled));
    textPanel->addLanguage->setEnabled(!busy);
    comparisonWarning->setVisible(enabled>3);
    status->setVisible(enabled<=3);
    table->setEnabled(!busy); hosts->setEnabled(!busy); scan->setEnabled(!busy); stopButton->setVisible(busy); add->setEnabled(!busy && entries.size()<64);
    remove->setEnabled(!busy && selected && !localOcrProvider(entries[row].provider)); usePrimary->setEnabled(!busy && selected && entries[row].supportsText()); useFormula->setEnabled(!busy && selected && entries[row].supportsFormulas()); formulaPanel->inlineEngine->setEnabled(!busy); formulaEngine->setEnabled(!busy); textEngine->setEnabled(!busy); textLanguage->setEnabled(!busy); layoutEndpoint->setEnabled(!busy); layoutThreshold->setEnabled(!busy); automaticLayout->setEnabled(!busy); useLayout->setEnabled(!busy && selected && hasPageAreaService(entries[row])); token->setEnabled(!busy && selected && !localOcrProvider(entries[row].provider)); saveButton->setEnabled(!busy && enabled<=3);
}
void OcrServicesDialog::discover() {
    if (busy) return; busy=true; stop=std::stop_source{}; const auto cancellation=stop.get_token();
    refreshLocalLanguages();
    auto targets=ocrDiscoveryTargets(hosts->text(),entries);
    const auto layoutUrl=QUrl(layoutEndpoint->text().trimmed());
    if ((QSettings("YAGF","YAGF Revival").contains("layout/url") || QSettings().contains("layout/url") || layoutEndpoint->isModified()) && targets.size()<32 && validOcrServiceUrl(layoutUrl) && !targets.contains(layoutUrl)) targets.append(layoutUrl);
    const auto known=entries;
    status->setText(tr("Checking OCR service health…")); refresh();
    watcher.setFuture(QtConcurrent::run([targets,known,cancellation]{return discoverOcrServices(targets,known,cancellation);}));
}
void OcrServicesDialog::choosePrimary() {
    const int row=table->currentRow(); if (row<0 || !entries[row].supportsText()) return; selectedPrimary=entries[row].key(); entries[row].enabled=false; populate(row);
}
std::optional<OcrService> OcrServicesDialog::primaryService() const {
    if (selectedPrimary.isEmpty()) return {};
    const auto found=std::ranges::find_if(entries,[&](const auto &s){return s.key()==selectedPrimary;});
    return found==entries.end() ? std::optional<OcrService>{} : *found;
}
OcrService OcrServicesDialog::formulaService() const {
    return formulaChoice(selectedFormula);
}
std::optional<OcrService> OcrServicesDialog::inlineFormulaService() const {
    if (selectedInline=="original") return {};
    return formulaChoice(selectedInline);
}
OcrService OcrServicesDialog::formulaChoice(const QString &key) const {
    if (key=="local-fastimr") return fastImrService();
    const auto found=std::ranges::find_if(entries,[&](const auto &s){return s.key()==key && s.supportsFormulas();});
    return found==entries.end() ? localFormulaService() : *found;
}
bool OcrServicesDialog::automaticPageLayout() const {return automaticLayout->isChecked();}
QString OcrServicesDialog::pageLayoutUrl() const {return layoutEndpoint->text().trimmed();}
double OcrServicesDialog::pageLayoutThreshold() const {return layoutThreshold->value();}
void OcrServicesDialog::save() {
    if ((automaticPageLayout() || !pageLayoutUrl().isEmpty()) && !validOcrServiceUrl(QUrl(pageLayoutUrl()))) {status->setText(tr("Enter a valid HTTP(S) page layout service URL.")); return;}
    for (const auto &s:entries) if (s.label.isEmpty() || s.label.size()>128 || s.language.size()>64 || (!localOcrProvider(s.provider) && !validOcrServiceUrl(s.url))) {
        status->setText(tr("Enter a name, a valid HTTP(S) service URL and a language of up to 64 characters for each service.")); return;
    }
    for (const auto &host:hosts->text().split(QRegularExpression("[\\s,;]+"),Qt::SkipEmptyParts))
        if (!validOcrServiceUrl(QUrl(host.contains("://") ? host : "http://"+host))) {
            status->setText(tr("Enter host names or HTTP(S) URLs without embedded credentials, query or fragment.")); return;
        }
    QSettings settings("YAGF","YAGF Revival");
    settings.setValue("ocr/discoveryHosts",hosts->text().trimmed());
    settings.setValue("ocr/hiddenTesseractLanguages", hiddenLanguages);
    settings.setValue("ocr/collectFormulaSamples", formulaPanel->collect->isChecked());
    accept();
}
void OcrServicesDialog::addService() {
    QDialog dialog(this); dialog.setWindowTitle(tr("Add OCR service")); auto *form=new QFormLayout(&dialog);
    dialog.setObjectName("addOcrServiceDialog");
    const auto presets=optionalOcrModels();auto *preset=new QComboBox(&dialog);preset->setObjectName("optionalOcrModelPreset");preset->addItem(tr("Custom service"));
    for(const auto &entry:presets)preset->addItem(entry.label);
    form->addRow(tr("Optional model preset:"),preset);
    auto *provider=new QComboBox(&dialog); for (const auto &p:ocrProviders()) if (!localOcrProvider(p)) provider->addItem(ocrProviderLabel(p),p);
    auto *name=new QLineEdit(&dialog),*url=new QLineEdit("http://127.0.0.1:8765",&dialog),*language=new QLineEdit("auto",&dialog); name->setMaxLength(128); language->setMaxLength(64);
    auto *model=new QLineEdit(&dialog); model->setMaxLength(256); model->setPlaceholderText(tr("Model name advertised by the recognition service"));
    model->setObjectName("optionalOcrModelName");
    connect(preset,&QComboBox::currentIndexChanged,&dialog,[&](int index){
        if(index<=0)return;const auto &entry=presets[index-1];
        if(provider->findData(entry.provider)<0)provider->addItem(entry.label,entry.provider);
        provider->setCurrentIndex(provider->findData(entry.provider));name->setText(entry.label);model->setText(entry.model);language->setText(entry.language);
    });
    form->addRow(tr("Model:"),model);
    form->addRow(tr("Engine:"),provider); form->addRow(tr("Name:"),name); form->addRow(tr("Service URL:"),url); form->addRow(tr("Language:"),language);
    auto *error=new QLabel(&dialog); error->setWordWrap(true); form->addRow(error);
    auto *buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog); form->addRow(buttons);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,[&] {if (!validOcrServiceUrl(QUrl(url->text().trimmed()))) error->setText(tr("Enter an HTTP(S) URL without credentials, query or fragment.")); else if ((preset->currentIndex()>0 || provider->currentData()=="paddleocr-vl") && model->text().trimmed().isEmpty()) error->setText(tr("Enter the service's model name, or use discovery.")); else dialog.accept();});
    if (dialog.exec()!=QDialog::Accepted) return;
    OcrService service; service.provider=provider->currentData().toString(); service.label=name->text().trimmed(); if (service.label.isEmpty()) service.label=ocrProviderLabel(service.provider); service.url=QUrl(url->text().trimmed()); service.language=language->text().trimmed(); service.model=model->text().trimmed();
    if(preset->currentIndex()>0 && service.provider==presets[preset->currentIndex()-1].provider) {
        service.profile=presets[preset->currentIndex()-1].profile;service.profile->model=service.model;
        service.tasks=service.profile->tasks;service.protocol="yagf-ocr/1";
    }
    const auto found=std::ranges::find_if(entries,[&](const auto &s){return s.key()==service.key();});
    if (found!=entries.end()) {populate(found-entries.begin()); status->setText(tr("That service is already listed.")); return;}
    entries.append(std::move(service)); populate(entries.size()-1);
}
}
