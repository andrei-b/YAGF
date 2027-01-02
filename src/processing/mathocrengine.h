#pragma once

#include "iocrengine.h"
#include <QRegion>

namespace yagf::processing {

class MathOcrEngine final : public IOcrEngine {
public:
    enum class Backend { Default, FastIMR, FastIMRInline };
    enum class Pass { Full, DisplayScan };
    explicit MathOcrEngine(Backend backend = Backend::Default)
        : fastImr(backend != Backend::Default), inlineOnly(backend == Backend::FastIMRInline) {}
    QString id() const override { return fastImr ? QStringLiteral("fastimr") : QStringLiteral("rapid-latex-ocr"); }
    QString modelIdentifier() const override;
    EngineCapabilities capabilities() const override
    { return {.supportsRegions = true, .supportsConfidence = fastImr, .supportsLayout = !fastImr, .supportsFormulas = true}; }
    static QString pythonPath();
    static QString fastImrPythonPath();
    static QString fastImrName();
    static bool useUniMERNet();
    QJsonObject lastStructuredOutput() const override { return structuredOutput; }
    bool supportsCropMasks() const { return inlineOnly; }
    bool supportsSymbolCheck() const { return inlineOnly; }
    bool supportsDisplayScan() const { return fastImr && !inlineOnly; }
    // With warnings, individual failed crops are omitted so the caller can
    // retain native text there. Without warnings, any crop failure is an error.
    std::expected<core::OcrPage, OcrError> recognizeBoxes(
        const QImage &image, const OcrOptions &options, std::stop_token stop, const QList<QRect> &boxes,
        QStringList *warnings = nullptr, int timeBudgetMs = 300000,
        const QHash<QRect,QRegion> &masks = {}, Pass pass = Pass::Full,
        const QSet<int> &symbolCrops = {});
    std::expected<RecognitionResult, OcrError> recognizeResult(
        const QImage &image, const OcrOptions &options, std::stop_token stop) override;
private:
    bool fastImr, inlineOnly;
    QJsonObject structuredOutput;
};

// Compose the ordered retry crops into a single editable formula. When available,
// prefer page text OCR for prose inside the corresponding child crop.
QString formulaRowLatex(const core::RecognitionResult &row, const QVector<core::OcrWord> &pageWords = {});

// Batch local crops together. A null provider uses the default local model.
std::expected<core::OcrPage, OcrError> recognizeFormulaBoxes(
    IOcrEngine *provider, const QImage &image, const OcrOptions &options, std::stop_token stop,
    const QList<QRect> &boxes, QStringList *warnings = nullptr, int timeBudgetMs = 30000);

} // namespace yagf::processing
