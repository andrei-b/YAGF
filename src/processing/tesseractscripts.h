#pragma once

#include "ocrdocument.h"
#include <functional>

class QIODevice;
class QImage;
class QProcessEnvironment;

namespace yagf::processing {

bool applyHocrScripts(core::OcrPage &page, QIODevice &input, bool infer, const QImage *image = nullptr);
bool rereadScripts(core::OcrPage &page, const QImage &image, const QString &executable,
                   const QString &directory, const QProcessEnvironment &environment,
                   const std::function<bool()> &interrupted);

} // namespace yagf::processing
