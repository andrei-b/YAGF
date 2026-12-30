#pragma once

#include <QImage>
#include <QString>
#include <expected>

namespace yagf::processing {
// Store a single user correction. Identical pixels replace the previous label.
std::expected<QString,QString> saveFormulaSample(const QString &folder, const QImage &crop,
                                                const QString &text, const QString &engine);
}
