#pragma once

#include "ageformat.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

class QProcess;
class KPtyProcess;

struct AgeProcessResult {
    bool ok = false;
    bool authFailed = false;
    bool cancelled = false;
    int exitCode = -1;
    QString error;
};

/**
 * Runs age/rage and exposes the decrypted stream.
 *
 * The passphrase is fed through a PTY because age insists on a terminal for
 * passphrase input.  The plaintext itself stays on a normal pipe, so the PTY
 * line discipline cannot corrupt binary data.
 */
class AgeStream
{
public:
    AgeStream(QString program,
              QString archivePath,
              AgeAuth auth,
              QByteArray secret,
              QStringList identityFiles);
    ~AgeStream();

    AgeStream(const AgeStream &) = delete;
    AgeStream &operator=(const AgeStream &) = delete;

    bool start(QString *error);

    /** Blocking read. Returns -1 on error, 0 on EOF, otherwise > 0. */
    qint64 read(char *data, qint64 maxSize);

    bool finish(AgeProcessResult *result);
    void abort();

    qint64 bytesRead() const { return m_bytesRead; }

private:
    void clearSecret();

    QString m_program;
    QString m_archivePath;
    AgeAuth m_auth;
    QByteArray m_secret;
    QStringList m_identityFiles;

    QProcess *m_process = nullptr;
    KPtyProcess *m_ptyProcess = nullptr;

    QByteArray m_pending;
    qsizetype m_pendingPos = 0;
    qint64 m_bytesRead = 0;

    bool m_finished = false;
    bool m_aborted = false;
    AgeProcessResult m_result;
};
