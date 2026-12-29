#include "exportpage.h"
#include "detail/exportcommand.h"
#include "imageprocessor.h"
#include "pagesource.h"

#include <QImageReader>
#include <QImageWriter>
#include <QPainter>
#include <QSaveFile>
#include <algorithm>

namespace yagf::processing {
namespace {
ExportResult failure(const QString &error)
{
    return {.status = ExportResult::Status::Error, .error = error};
}

}

bool hasExportContent(const core::OcrPage &page)
{
    return !page.words.isEmpty() ||
           std::ranges::any_of(page.regions, [](const auto &region) { return region.isFigure(); }) ||
           std::ranges::any_of(page.imageRegions, [](const auto &block) {
               return block.content == "picture" && block.notText && !block.bounds.isEmpty();
           });
}

QVector<core::OcrRegion> exportRegions(const core::OcrPage &page)
{
    auto regions = page.regions;
    for (const auto &block : page.imageRegions) {
        if (block.content != "picture" || !block.notText || block.bounds.isEmpty()) continue;
        if (std::ranges::any_of(regions, [&](const auto &region) {
                return region.isFigure() && region.bounds.contains(block.bounds);
            })) continue;
        core::OcrRegion picture;
        picture.id = QStringLiteral("picture/") + block.id;
        picture.type = QStringLiteral("picture");
        picture.bounds = block.bounds;
        // Keep the relative order of OCR regions, including manually edited order.
        const auto position = std::ranges::find_if(regions, [&](const auto &region) {
            return region.bounds.center().y() > picture.bounds.center().y();
        });
        regions.insert(position, std::move(picture));
    }
    return regions;
}

std::expected<QImage, ExportResult> readExportPage(const core::OcrDocument &document, int number,
                                                   const QTemporaryDir &temporary,
                                                   const std::atomic_bool &cancelled, bool preserveImageDpi)
{
    const core::OcrPage *page = document.page(number);
    int dpi = page ? page->renderDpi : document.rendering.adaptive ? 150 : document.rendering.dpi;
    if (!core::validRenderDpi(dpi)) return std::unexpected(failure(QStringLiteral("Invalid rendering resolution on page %1.").arg(number)));
    const auto sourceReference = document.sourceForPage(number);
    const auto &sourcePath = sourceReference.path;
    QString imagePath = sourcePath;
    if (isPagedSource(sourcePath)) {
        const QString prefix = temporary.filePath(QStringLiteral("page"));
        const auto [program, arguments, outputPath] = pageRenderCommand(sourcePath, sourceReference.page, prefix, false, dpi);
        const auto rendered = detail::runExportCommand(program, arguments, cancelled);
        if (rendered.status != ExportResult::Status::Success) return std::unexpected(rendered);
        imagePath = outputPath;
    }
    QImageReader reader(imagePath);
    reader.setAutoTransform(true);
    QImage source = reader.read();
    if (source.isNull())
        return std::unexpected(failure(QStringLiteral("Could not read page %1.").arg(number)));
    if (!page && document.rendering.adaptive && isPagedSource(sourcePath)) {
        dpi = ImageProcessor::recommendedRenderDpi(source);
        while (dpi > 150 && double(source.width()) * source.height() * dpi * dpi / 22500 > 80000000)
            dpi = dpi == 400 ? 300 : dpi == 300 ? 200 : 150;
        if (dpi != 150) {
            const auto command = pageRenderCommand(sourcePath, sourceReference.page, temporary.filePath("adaptive-page"), false, dpi);
            const auto rendered = detail::runExportCommand(command.program, command.arguments, cancelled);
            if (rendered.status != ExportResult::Status::Success) return std::unexpected(rendered);
            QImageReader adaptive(command.outputPath); adaptive.setAutoTransform(true); source = adaptive.read();
            if (source.isNull()) return std::unexpected(failure(QStringLiteral("Could not read adaptive page render.")));
        }
    }
    if (page && (source.width() != page->sourceWidth || source.height() != page->sourceHeight))
        return std::unexpected(failure(QStringLiteral("Source dimensions changed on page %1.").arg(number)));
    auto processed = ImageProcessor::apply(source,
        page ? page->preprocessing : core::PreprocessSettings{});
    if (!processed) return std::unexpected(failure(processed.error()));
    if (page && (processed->width() != page->width || processed->height() != page->height))
        return std::unexpected(failure(QStringLiteral("Processed dimensions changed on page %1.").arg(number)));
    if (preserveImageDpi && !isPagedSource(sourcePath)) return std::move(*processed);
    const int outputDpi = isPagedSource(sourcePath) ? dpi : 150;
    processed->setDotsPerMeterX(qRound(outputDpi / 0.0254));
    processed->setDotsPerMeterY(qRound(outputDpi / 0.0254));
    return std::move(*processed);
}

ExportResult writeScanPage(const core::OcrDocument &document, int number, const QString &destination,
                           const QByteArray &format, const std::atomic_bool &cancelled)
{
    if (cancelled.load()) return {.status = ExportResult::Status::Cancelled};
    QTemporaryDir temporary;
    if (!temporary.isValid()) return failure(QStringLiteral("Could not create temporary export files."));
    auto image = readExportPage(document, number, temporary, cancelled, true);
    if (!image) return image.error();
    if (format == "JPEG" && image->hasAlphaChannel()) {
        QImage paper(image->size(), QImage::Format_RGB32);
        paper.fill(Qt::white);
        QPainter painter(&paper);
        painter.drawImage(0, 0, *image);
        painter.end();
        paper.setDotsPerMeterX(image->dotsPerMeterX());
        paper.setDotsPerMeterY(image->dotsPerMeterY());
        *image = std::move(paper);
    }
    QSaveFile out(destination);
    if (!out.open(QIODevice::WriteOnly)) return failure(QStringLiteral("Could not write the exported image."));
    QImageWriter writer(&out, format);
    if (format == "JPEG") writer.setQuality(95);
    if (!writer.write(*image)) return failure(QStringLiteral("Could not write the exported image."));
    if (cancelled.load()) return {.status = ExportResult::Status::Cancelled};
    if (!out.commit()) return failure(QStringLiteral("Could not write the exported image."));
    return {.status = ExportResult::Status::Success};
}

} // namespace yagf::processing
