#pragma once

#include <QByteArray>
#include <QString>

enum class AgeAuth {
    Unknown,
    Passphrase,
    Identity,
};

struct AgeHeader {
    bool valid = false;
    bool armored = false;
    AgeAuth auth = AgeAuth::Unknown;
    QString error;
};

AgeHeader readAgeHeader(const QString &fileName);
