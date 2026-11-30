#include "ageformat.h"

#include <QFile>
#include <QList>

namespace
{

constexpr qsizetype MaxRead = 64 * 1024;

AgeAuth authFromDecodedHeader(const QByteArray &decoded)
{
    static const QByteArray intro = QByteArrayLiteral("age-encryption.org/v1");

    qsizetype offset = 0;
    while (offset < decoded.size() && (decoded.at(offset) == ' ' || decoded.at(offset) == '\t'
                                       || decoded.at(offset) == '\r' || decoded.at(offset) == '\n')) {
        ++offset;
    }

    if (!decoded.mid(offset).startsWith(intro)) {
        return AgeAuth::Unknown;
    }

    offset += intro.size();
    const QList<QByteArray> lines = decoded.mid(offset).split('\n');
    for (QByteArray line : lines) {
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        if (line.startsWith("-> ")) {
            const QByteArray type = line.mid(3).split(' ').value(0);
            if (type == QByteArrayLiteral("scrypt")) {
                return AgeAuth::Passphrase;
            }
            return AgeAuth::Identity;
        }
        // The MAC line ends the header.  Do not look at the payload.
        if (line.startsWith("---")) {
            break;
        }
    }

    return AgeAuth::Unknown;
}

QByteArray decodeArmor(const QByteArray &fileData)
{
    const QByteArray begin = QByteArrayLiteral("-----BEGIN AGE ENCRYPTED FILE-----");
    const QByteArray end = QByteArrayLiteral("-----END AGE ENCRYPTED FILE-----");

    qsizetype start = fileData.indexOf(begin);
    if (start < 0) {
        return {};
    }
    start += begin.size();
    qsizetype stop = fileData.indexOf(end, start);
    if (stop < 0) {
        // Only the first few kilobytes are needed to find the header, and the
        // footer of a large armored file may be beyond what we read.
        stop = fileData.size();
    }

    QByteArray body = fileData.mid(start, stop - start);
    body.replace('\n', "");
    body.replace('\r', "");
    body.replace(' ', "");
    body.replace('\t', "");

    // Only the beginning of the header is interesting, and this keeps a huge
    // armored file from being decoded in full.
    constexpr qsizetype MaxArmorBytes = 8 * 1024;
    if (body.size() > MaxArmorBytes) {
        body.truncate(MaxArmorBytes);
    }

    return QByteArray::fromBase64(body);
}

} // namespace

AgeHeader readAgeHeader(const QString &fileName)
{
    AgeHeader header;

    QFile file(fileName);
    if (!file.open(QIODevice::ReadOnly)) {
        header.error = QStringLiteral("Could not open the file for reading.");
        return header;
    }

    const QByteArray data = file.read(MaxRead);
    if (data.isEmpty()) {
        header.error = QStringLiteral("The file is empty.");
        return header;
    }

    QByteArray decoded;
    qsizetype start = 0;
    while (start < data.size() && (data.at(start) == ' ' || data.at(start) == '\t'
                                   || data.at(start) == '\r' || data.at(start) == '\n')) {
        ++start;
    }

    const QByteArray trimmed = data.mid(start);
    if (trimmed.startsWith(QByteArrayLiteral("-----BEGIN AGE ENCRYPTED FILE-----"))) {
        header.armored = true;
        decoded = decodeArmor(trimmed);
    } else {
        decoded = trimmed;
    }

    if (decoded.isEmpty()) {
        header.error = QStringLiteral("This does not look like an age-encrypted file.");
        return header;
    }

    header.auth = authFromDecodedHeader(decoded);
    if (header.auth == AgeAuth::Unknown) {
        header.error = QStringLiteral("This does not look like an age-encrypted file.");
        return header;
    }

    header.valid = true;
    return header;
}
