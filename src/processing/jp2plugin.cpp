#include "jp2metadata.h"

#include <QBuffer>
#include <QColorSpace>
#include <QImageIOPlugin>
#include <QImageReader>
#include <QVariant>

#include <openjpeg.h>
#include <algorithm>
#include <bit>
#include <limits>
#include <memory>

namespace {
using Codec = std::unique_ptr<opj_codec_t, decltype(&opj_destroy_codec)>;
using Image = std::unique_ptr<opj_image_t, decltype(&opj_image_destroy)>;
using Stream = std::unique_ptr<opj_stream_t, decltype(&opj_stream_destroy)>;

OPJ_CODEC_FORMAT signature(QIODevice *device)
{
    if (!device || !device->isReadable() || device->isSequential()) return OPJ_CODEC_UNKNOWN;
    const auto bytes = device->peek(12);
    if (bytes == QByteArrayView("\0\0\0\x0c" "jP  \r\n\x87\n", 12)) return OPJ_CODEC_JP2;
    if (bytes.startsWith("\xff\x4f\xff\x51")) return OPJ_CODEC_J2K;
    return OPJ_CODEC_UNKNOWN;
}

// Keep Qt in charge of file names, in-memory archive entries, and atomic export.
Stream makeStream(QIODevice *device, bool reading)
{
    Stream stream(opj_stream_create(64 * 1024, reading), opj_stream_destroy);
    if (!stream) return stream;
    opj_stream_set_user_data(stream.get(), device, nullptr);
    if (reading) {
        opj_stream_set_user_data_length(stream.get(), device->size());
        opj_stream_set_read_function(stream.get(), [](void *out, OPJ_SIZE_T count, void *data) {
            const auto n = static_cast<QIODevice *>(data)->read(static_cast<char *>(out), count);
            return n > 0 ? OPJ_SIZE_T(n) : OPJ_SIZE_T(-1);
        });
    } else {
        opj_stream_set_write_function(stream.get(), [](void *in, OPJ_SIZE_T count, void *data) {
            const auto n = static_cast<QIODevice *>(data)->write(static_cast<const char *>(in), count);
            return n > 0 ? OPJ_SIZE_T(n) : OPJ_SIZE_T(-1);
        });
    }
    opj_stream_set_seek_function(stream.get(), [](OPJ_OFF_T offset, void *data) -> OPJ_BOOL {
        auto *io = static_cast<QIODevice *>(data);
        return offset >= 0 && (!io->isReadable() || offset <= io->size()) && io->seek(offset);
    });
    opj_stream_set_skip_function(stream.get(), [](OPJ_OFF_T count, void *data) -> OPJ_OFF_T {
        auto *io = static_cast<QIODevice *>(data);
        const auto pos = io->pos();
        if (count < -pos || count > std::numeric_limits<qint64>::max() - pos ||
            (io->isReadable() && count > io->size() - pos)) return -1;
        return io->seek(pos + count) ? count : -1;
    });
    return stream;
}

bool validComponents(const opj_image_t &image, bool decoded)
{
    if (!image.comps || !image.numcomps || image.numcomps > 4) return false;
    for (unsigned i = 0; i < image.numcomps; ++i) {
        const auto &c = image.comps[i];
        if (!c.w || !c.h || !c.dx || !c.dy || !c.prec || c.prec > 16 ||
            quint64(c.w) * c.h > 80'000'000 || (decoded && !c.data)) return false;
    }
    return image.comps[0].dx == 1 && image.comps[0].dy == 1;
}

// Decode only the wavelet levels needed by the page strip. A file may have
// fewer decomposition levels than its dimensions would suggest.
unsigned thumbnailReduction(opj_codec_t *codec, QSize size, QSize requested)
{
    if (requested.isEmpty()) return 0;
    auto *info = opj_get_cstr_info(codec);
    if (!info) return 0;
    const auto *components = info->m_default_tile_info.tccp_info;
    unsigned levels = 1;
    if (components && info->nbcomps) {
        levels = components[0].numresolutions;
        for (unsigned i = 1; i < info->nbcomps; ++i)
            levels = std::min(levels, components[i].numresolutions);
    }
    opj_destroy_cstr_info(&info);
    unsigned reduce = 0;
    while (reduce + 1 < levels && size.width() / 2 >= requested.width() &&
           size.height() / 2 >= requested.height()) {
        size = QSize(size.width() / 2, size.height() / 2);
        ++reduce;
    }
    return reduce;
}

template<class Sample>
void copyPixels(const opj_image_t &image, QImage &output)
{
    constexpr int full = std::numeric_limits<Sample>::max();
    const auto *c = image.comps;
    const bool gray = image.numcomps <= 2;
    const bool ycc = image.color_space == OPJ_CLRSPC_SYCC || image.color_space == OPJ_CLRSPC_EYCC ||
        (image.color_space <= OPJ_CLRSPC_UNSPECIFIED && !gray && (c[1].dx > 1 || c[1].dy > 1));
    // Most book scans have unsigned, full-resolution 8-bit planes. Avoid
    // resampling and dividing each channel of every pixel in that case.
    const bool direct = std::all_of(c, c + image.numcomps, [c](const auto &plane) {
        return plane.w == c->w && plane.h == c->h && plane.dx == 1 && plane.dy == 1 &&
               !plane.sgnd && plane.prec == sizeof(Sample) * 8;
    });
    for (int y = 0; y < output.height(); ++y) {
        auto *line = reinterpret_cast<Sample *>(output.scanLine(y));
        for (int x = 0; x < output.width(); ++x) {
            const auto sample = [&](const opj_image_comp_t &plane) {
                if (direct) return int(plane.data[y * plane.w + x]);
                const auto row = std::min(unsigned(y) / plane.dy, plane.h - 1);
                const auto col = std::min(unsigned(x) / plane.dx, plane.w - 1);
                const int max = (1 << plane.prec) - 1;
                const int value = plane.data[row * plane.w + col] + (plane.sgnd ? (1 << (plane.prec - 1)) : 0);
                return int((quint64(std::clamp(value, 0, max)) * full + max / 2) / max);
            };
            const int first = sample(c[0]);
            if (image.numcomps == 1) {
                *line++ = first;
                continue;
            }
            int r = first, g = gray ? first : sample(c[1]), b = gray ? first : sample(c[2]);
            int a = full;
            if (image.color_space == OPJ_CLRSPC_CMYK) {
                const double white = 1.0 - sample(c[3]) / double(full);
                r = qRound((full - r) * white);
                g = qRound((full - g) * white);
                b = qRound((full - b) * white);
            } else {
                if (ycc) {
                    const int u = g - (full + 1) / 2, v = b - (full + 1) / 2;
                    r = std::clamp(qRound(first + 1.402 * v), 0, full);
                    g = std::clamp(qRound(first - 0.344136 * u - 0.714136 * v), 0, full);
                    b = std::clamp(qRound(first + 1.772 * u), 0, full);
                }
                if (image.numcomps == 2 || image.numcomps == 4) a = sample(c[image.numcomps - 1]);
            }
            *line++ = r;
            *line++ = g;
            *line++ = b;
            *line++ = a;
        }
    }
}

QSize decode(QIODevice *device, QImage *output = nullptr, QSize requested = {})
{
    const auto kind = signature(device);
    if (kind == OPJ_CODEC_UNKNOWN) return {};
    const auto header = output && kind == OPJ_CODEC_JP2 ? device->peek(64 * 1024) : QByteArray{};
    Codec codec(opj_create_decompress(kind), opj_destroy_codec);
    auto stream = makeStream(device, true);
    opj_dparameters_t options;
    opj_set_default_decoder_parameters(&options);
    if (!codec || !stream || !opj_setup_decoder(codec.get(), &options)) return {};
    if (output && requested.isEmpty() && !qEnvironmentVariableIsSet("OPJ_NUM_THREADS") &&
        opj_has_thread_support() && opj_get_num_cpus() > 1)
        opj_codec_set_threads(codec.get(), 2);
    opj_image_t *raw = nullptr;
    const auto pos = device->pos();
    const bool ok = opj_read_header(stream.get(), codec.get(), &raw);
    Image image(raw, opj_image_destroy);
    if (!output && !device->seek(pos)) return {};
    if (!ok || !image || !validComponents(*image, false)) return {};
    const QSize size(image->comps[0].w, image->comps[0].h);
    if (!output) return size;

    const auto reduce = thumbnailReduction(codec.get(), size, requested);
    if (reduce && !opj_set_decoded_resolution_factor(codec.get(), reduce)) return {};
    // OpenJPEG allocates its own component planes before Qt can allocate the result.
    const int limit = QImageReader::allocationLimit();
    const qint64 pixels = qint64(size.width()) * size.height() >> (2 * reduce);
    if (limit > 0 && pixels * 4 > qint64(limit) * 1024 * 1024) return {};
    if (!opj_decode(codec.get(), stream.get(), image.get()) ||
        !opj_end_decompress(codec.get(), stream.get()) || !validComponents(*image, true)) return {};
    const bool cmyk = image->color_space == OPJ_CLRSPC_CMYK;
    if ((cmyk && image->numcomps != 4) ||
        ((image->color_space == OPJ_CLRSPC_SYCC || image->color_space == OPJ_CLRSPC_EYCC) && image->numcomps < 3))
        return {};
    const bool wide = std::any_of(image->comps, image->comps + image->numcomps,
                                  [](const auto &c) { return c.prec > 8; });
    const bool alpha = !cmyk && (image->numcomps == 2 || image->numcomps == 4);
    const auto format = image->numcomps == 1 ? (wide ? QImage::Format_Grayscale16 : QImage::Format_Grayscale8)
        : alpha ? (wide ? QImage::Format_RGBA64 : QImage::Format_RGBA8888)
                : (wide ? QImage::Format_RGBX64 : QImage::Format_RGBX8888);
    const QSize decodedSize(image->comps[0].w, image->comps[0].h);
    if (!QImageIOHandler::allocateImage(decodedSize, format, output)) return {};
    if (wide) copyPixels<quint16>(*image, *output);
    else copyPixels<quint8>(*image, *output);
    yagf::processing::jp2::readResolution(header, *output);
    if (!cmyk && image->icc_profile_buf && image->icc_profile_len)
        output->setColorSpace(QColorSpace::fromIccProfile(QByteArray::fromRawData(
            reinterpret_cast<const char *>(image->icc_profile_buf), image->icc_profile_len)));
    if (!requested.isEmpty() && requested != decodedSize)
        *output = output->scaled(requested, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    return output->size();
}

bool encode(QIODevice *device, const QImage &input)
{
    if (!device || device->isSequential() || input.isNull() ||
        qint64(input.width()) * input.height() > 80'000'000) return false;
    const bool gray = input.format() == QImage::Format_Grayscale8 || input.format() == QImage::Format_Grayscale16;
    const bool wide = input.depth() > 32 || input.format() == QImage::Format_Grayscale16;
    const int count = gray ? 1 : input.hasAlphaChannel() ? 4 : 3;
    const auto source = gray || input.format() == QImage::Format_RGBX8888 || input.format() == QImage::Format_RGBX64
        ? input : input.convertToFormat(wide ? QImage::Format_RGBA64 : QImage::Format_RGBA8888);
    if (source.isNull()) return false;
    opj_image_cmptparm_t components[4]{};
    for (auto &c : components) {
        c.dx = c.dy = 1;
        c.w = input.width();
        c.h = input.height();
        c.prec = wide ? 16 : 8;
    }
    Image image(opj_image_create(count, components, gray ? OPJ_CLRSPC_GRAY : OPJ_CLRSPC_SRGB), opj_image_destroy);
    if (!image) return false;
    image->x1 = source.width();
    image->y1 = source.height();
    if (count == 4) image->comps[3].alpha = 1;
    for (int y = 0; y < source.height(); ++y) {
        const auto *line = source.constScanLine(y);
        for (int x = 0; x < source.width(); ++x) {
            for (int i = 0; i < count; ++i) {
                const int index = gray ? x : x * 4 + i;
                image->comps[i].data[y * source.width() + x] =
                    wide ? reinterpret_cast<const quint16 *>(line)[index] : line[index];
            }
        }
    }
    opj_cparameters_t options;
    opj_set_default_encoder_parameters(&options);
    options.tcp_numlayers = 1;
    options.cp_disto_alloc = 1;
    options.tcp_rates[0] = 0; // Reversible, lossless.
    options.tcp_mct = count >= 3;
    options.numresolution = std::min(6, int(std::bit_width(unsigned(std::min(source.width(), source.height())))));
    Codec codec(opj_create_compress(OPJ_CODEC_JP2), opj_destroy_codec);
    QBuffer encoded;
    encoded.open(QIODevice::WriteOnly);
    auto stream = makeStream(&encoded, false);
    return codec && stream && opj_setup_encoder(codec.get(), &options, image.get()) &&
        opj_start_compress(codec.get(), image.get(), stream.get()) &&
        opj_encode(codec.get(), stream.get()) && opj_end_compress(codec.get(), stream.get()) &&
        yagf::processing::jp2::writeWithResolution(device, encoded.buffer(), source);
}

class Jp2Handler final : public QImageIOHandler {
public:
    bool canRead() const override
    {
        if (decode(device()).isEmpty()) return false;
        setFormat(signature(device()) == OPJ_CODEC_JP2 ? "jp2" : "j2k");
        return true;
    }
    bool supportsOption(ImageOption option) const override { return option == Size || option == ScaledSize; }
    QVariant option(ImageOption option) const override
    {
        if (option == Size) return decode(device());
        if (option == ScaledSize) return scaled;
        return {};
    }
    void setOption(ImageOption option, const QVariant &value) override
    {
        if (option == ScaledSize) scaled = value.toSize();
    }
    bool read(QImage *image) override { return image && !decode(device(), image, scaled).isEmpty(); }
    bool write(const QImage &image) override { return encode(device(), image); }
private:
    QSize scaled;
};
} // namespace

class YagfJp2Plugin final : public QImageIOPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QImageIOHandlerFactoryInterface_iid FILE "jp2.json")
public:
    Capabilities capabilities(QIODevice *device, const QByteArray &format) const override
    {
        if (format == "jp2" || format == "jpg2") return CanRead | CanWrite;
        if (format == "j2k" || format == "j2c" || format == "jpc") return CanRead;
        if (format.isEmpty() && signature(device) != OPJ_CODEC_UNKNOWN) return CanRead;
        return {};
    }
    QImageIOHandler *create(QIODevice *device, const QByteArray &format) const override
    {
        auto *handler = new Jp2Handler;
        handler->setDevice(device);
        handler->setFormat(format);
        return handler;
    }
};

#include "jp2plugin.moc"
