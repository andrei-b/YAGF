#include "formulasamples.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QSaveFile>

namespace yagf::processing {
std::expected<QString,QString> saveFormulaSample(const QString &folder, const QImage &crop,
                                                const QString &text, const QString &engine)
{
    if (folder.isEmpty() || crop.isNull() || text.trimmed().isEmpty())
        return std::unexpected(QStringLiteral("Missing formula image or correction."));
    QDir directory(folder);
    if (!directory.mkpath("."))
        return std::unexpected(QStringLiteral("Could not create the formula training directory."));
    // Copy pixels only. Do not retain source paths, page metadata or unrelated text.
    QImage pixels(crop.size(), QImage::Format_RGB32);
    if (pixels.isNull()) return std::unexpected(QStringLiteral("Could not allocate formula image."));
    pixels.fill(Qt::white);
    {
        QPainter painter(&pixels);
        painter.drawImage(0,0,crop);
    }
    QByteArray png;
    QBuffer buffer(&png);
    if (!buffer.open(QIODevice::WriteOnly) || !pixels.save(&buffer,"PNG"))
        return std::unexpected(QStringLiteral("Could not encode formula image."));
    const auto id=QCryptographicHash::hash(png,QCryptographicHash::Sha256).toHex();
    const auto path=directory.filePath(QString::fromLatin1(id)+".json");
    QSaveFile file(path);
    const auto data=QJsonDocument(QJsonObject{
        {"format","fastimr-correction/1"}, {"verified",true}, {"engine",engine},
        {"text",text.trimmed()}, {"png_base64",QString::fromLatin1(png.toBase64())}
    }).toJson(QJsonDocument::Compact);
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFile::ReadOwner|QFile::WriteOwner)
        || file.write(data)!=data.size() || !file.commit())
        return std::unexpected(file.errorString());
    return path;
}
}
