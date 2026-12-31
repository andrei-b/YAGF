#include "jp2metadata.h"

#include <QDataStream>
#include <QIODevice>
#include <QtEndian>
#include <cmath>

namespace yagf::processing::jp2 {
namespace {
// OpenJPEG handles the codestream but does not expose the JP2 resolution box.
// Only inspect complete, ordinary boxes in a bounded prefix of the file.
QByteArrayView box(QByteArrayView bytes, QByteArrayView type)
{
    while (bytes.size() >= 8) {
        const auto length = qFromBigEndian<quint32>(bytes.data());
        if (length < 8 || length > bytes.size()) break;
        if (bytes.sliced(4, 4) == type) return bytes.first(length);
        bytes = bytes.sliced(length);
    }
    return {};
}

int density(double value)
{
    return value >= 1 && value <= 1'000'000 ? qRound(value) : 0;
}

// Some digitized books store the scan density solely in the TIFF directory
// of a JpgTiffExif->JP2 UUID box. Read only the three resolution fields.
QSize exifDensity(QByteArrayView uuid)
{
    if (uuid.size() < 32 || uuid.sliced(8, 16) != "JpgTiffExif->JP2") return {};
    const auto tiff = uuid.sliced(24);
    const bool little = tiff.startsWith("II");
    if (!little && !tiff.startsWith("MM")) return {};
    const auto u16 = [=](qsizetype p) {
        return little ? qFromLittleEndian<quint16>(tiff.data() + p) : qFromBigEndian<quint16>(tiff.data() + p);
    };
    const auto u32 = [=](qsizetype p) {
        return little ? qFromLittleEndian<quint32>(tiff.data() + p) : qFromBigEndian<quint32>(tiff.data() + p);
    };
    if (u16(2) != 42) return {};
    const auto start = u32(4);
    if (start < 8 || start > tiff.size() - 2) return {};
    const int count = u16(start);
    if (count > (tiff.size() - start - 2) / 12) return {};
    int unit = 2;
    double x = 0, y = 0;
    for (int i = 0; i < count; ++i) {
        const auto p = start + 2 + i * 12;
        const int tag = u16(p), type = u16(p + 2);
        if (u32(p + 4) != 1) continue;
        if (tag == 0x128 && type == 3) unit = u16(p + 8);
        if ((tag == 0x11a || tag == 0x11b) && type == 5) {
            const auto offset = u32(p + 8);
            if (offset > tiff.size() - 8 || !u32(offset + 4)) continue;
            (tag == 0x11a ? x : y) = double(u32(offset)) / u32(offset + 4);
        }
    }
    const double factor = unit == 2 ? 1. / 0.0254 : unit == 3 ? 100. : 0.;
    return {density(x * factor), density(y * factor)};
}
} // namespace

void readResolution(QByteArrayView bytes, QImage &output)
{
    const auto header = box(bytes, "jp2h");
    if (header.isEmpty()) return;
    const auto resolution = box(header.sliced(8), "res ");
    if (resolution.isEmpty()) {
        const auto size = exifDensity(box(bytes, "uuid"));
        if (!size.isEmpty()) {
            output.setDotsPerMeterX(size.width());
            output.setDotsPerMeterY(size.height());
        }
        return;
    }
    auto data = box(resolution.sliced(8), "resc");
    if (data.isEmpty()) data = box(resolution.sliced(8), "resd");
    if (data.size() != 18) return;
    const auto sample = [&](int i) {
        const auto n = qFromBigEndian<quint16>(data.data() + 8 + 4 * i);
        const auto d = qFromBigEndian<quint16>(data.data() + 10 + 4 * i);
        return d ? density(double(n) / d * std::pow(10., qint8(data[16 + i]))) : 0;
    };
    if (const int vertical = sample(0)) output.setDotsPerMeterY(vertical);
    if (const int horizontal = sample(1)) output.setDotsPerMeterX(horizontal);
}

bool writeWithResolution(QIODevice *device, QByteArray &encoded, const QImage &source)
{
    const auto header = box(encoded, "jp2h");
    if (header.isEmpty()) return false;
    const auto offset = header.data() - encoded.constData();
    const auto end = offset + header.size();
    QByteArray resolution;
    QDataStream out(&resolution, QIODevice::WriteOnly);
    out << quint32(26);
    out.writeRawData("res ", 4);
    out << quint32(18);
    out.writeRawData("resc", 4);
    const int y = source.dotsPerMeterY(), x = source.dotsPerMeterX();
    const auto exponent = [](int v) -> quint8 { return v > 655350 ? 2 : v > 65535 ? 1 : 0; };
    for (const int v : {y, x})
        out << quint16(qRound(v / std::pow(10., exponent(v)))) << quint16(1);
    out << exponent(y) << exponent(x);
    qToBigEndian<quint32>(header.size() + resolution.size(), encoded.data() + offset);
    return device->write(encoded.constData(), end) == end &&
           device->write(resolution) == resolution.size() &&
           device->write(encoded.constData() + end, encoded.size() - end) == encoded.size() - end;
}

} // namespace yagf::processing::jp2
