#pragma once

#include <QByteArrayView>
#include <QImage>

namespace yagf::processing::jp2 {
void readResolution(QByteArrayView bytes, QImage &output);
bool writeWithResolution(QIODevice *device, QByteArray &encoded, const QImage &source);
} // namespace yagf::processing::jp2
