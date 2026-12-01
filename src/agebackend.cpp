#include "agebackend.h"

#include <KPtyDevice>
#include <KPtyProcess>

#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>

#include <utility>

namespace
{

bool looksLikeAuthFailure(AgeAuth auth, const QString &error, qint64 decryptedBytes)
{
    const QString text = error.toLower();

    if (text.contains(QStringLiteral("incorrect passphrase"))
        || text.contains(QStringLiteral("wrong passphrase"))
        || text.contains(QStringLiteral("passphrase is incorrect"))) {
        return true;
    }

    if (text.contains(QStringLiteral("no identity matched"))
        || text.contains(QStringLiteral("no matching keys"))
        || text.contains(QStringLiteral("no matching identity"))
        || text.contains(QStringLiteral("identity did not match"))
        || text.contains(QStringLiteral("missing identities"))) {
        return true;
    }

    // Some backends only give a generic error.  Only treat it as an auth
    // failure while nothing has been decrypted, otherwise the key was fine and
    // the stream was truncated or tampered with.
    if (decryptedBytes == 0) {
        if (auth == AgeAuth::Passphrase && text.contains(QStringLiteral("passphrase"))) {
            return true;
        }
        if (auth == AgeAuth::Identity
            && (text.contains(QStringLiteral("identity")) || text.contains(QStringLiteral("recipient"))
                || text.contains(QStringLiteral("key")))) {
            return true;
        }
    }

    return false;
}

} // namespace

AgeStream::AgeStream(QString program,
                     QString archivePath,
                     AgeAuth auth,
                     QByteArray secret,
                     QStringList identityFiles)
    : m_program(std::move(program))
    , m_archivePath(std::move(archivePath))
    , m_auth(auth)
    , m_secret(std::move(secret))
    , m_identityFiles(std::move(identityFiles))
{
}

AgeStream::~AgeStream()
{
    abort();
    clearSecret();
    m_pending.fill('\0');
    delete m_ptyProcess;
    if (m_process != m_ptyProcess) {
        delete m_process;
    }
}

void AgeStream::clearSecret()
{
    m_secret.fill('\0');
    m_secret.clear();
}

bool AgeStream::start(QString *error)
{
    if (m_program.isEmpty()) {
        *error = QStringLiteral("Neither age nor rage was found in PATH.");
        return false;
    }

    QStringList arguments = {QStringLiteral("-d")};
    bool feedIdentityOnStdin = false;

    if (m_auth == AgeAuth::Identity) {
        if (!m_secret.isEmpty()) {
            arguments << QStringLiteral("-i") << QStringLiteral("-");
            feedIdentityOnStdin = true;
        } else if (!m_identityFiles.isEmpty()) {
            for (const QString &identity : std::as_const(m_identityFiles)) {
                arguments << QStringLiteral("-i") << QFileInfo(identity).absoluteFilePath();
            }
        } else {
            *error = QStringLiteral("No age identity was provided.");
            return false;
        }
    }

    // Pass an absolute path so a file whose name begins with "-" can never be
    // parsed as an option by age/rage (argument injection).
    arguments << QFileInfo(m_archivePath).absoluteFilePath();

    if (m_auth == AgeAuth::Passphrase) {
        m_ptyProcess = new KPtyProcess;
        m_ptyProcess->setProgram(m_program);
        m_ptyProcess->setArguments(arguments);
        m_ptyProcess->setPtyChannels(KPtyProcess::StdinChannel);
        m_ptyProcess->setOutputChannelMode(KProcess::SeparateChannels);
        m_process = m_ptyProcess;

        m_process->start();
        if (!m_process->waitForStarted(10000)) {
            *error = QStringLiteral("Could not start %1: %2").arg(m_program, m_process->errorString());
            return false;
        }

        // Wait for the backend's passphrase prompt.  Both age and rage print
        // something containing "passphrase".
        QByteArray prompt;
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000) {
            if (m_process->state() != QProcess::Running) {
                break;
            }
            if (m_ptyProcess->pty()->waitForReadyRead(100)) {
                prompt += m_ptyProcess->pty()->readAll();
                if (prompt.toLower().contains("passphrase")) {
                    break;
                }
            }
        }

        if (m_process->state() != QProcess::Running) {
            m_process->waitForFinished(1000);
            const QString backendError =
                QString::fromUtf8(m_process->readAllStandardError()).trimmed();
            *error = backendError.isEmpty()
                ? QStringLiteral("%1 stopped before asking for a passphrase.").arg(m_program)
                : backendError;
            return false;
        }

        QByteArray line = m_secret;
        while (line.endsWith('\n') || line.endsWith('\r')) {
            line.chop(1);
        }
        line.append('\n');
        m_ptyProcess->pty()->write(line);
        m_ptyProcess->pty()->waitForBytesWritten(1000);
        line.fill('\0');
        clearSecret();

        // Drain any terminal echo of the passphrase so it is not later read back
        // by finish() and surfaced in an error message.  age disables echo before
        // reading, so this is normally empty; the contents are secret and are
        // wiped rather than inspected.
        while (m_ptyProcess->pty()->waitForReadyRead(50)) {
            QByteArray echoed = m_ptyProcess->pty()->readAll();
            echoed.fill('\0');
        }
        return true;
    }

    m_process = new QProcess;
    m_process->setProgram(m_program);
    m_process->setArguments(arguments);
    m_process->setProcessChannelMode(QProcess::SeparateChannels);
    m_process->start();

    if (!m_process->waitForStarted(10000)) {
        *error = QStringLiteral("Could not start %1: %2").arg(m_program, m_process->errorString());
        return false;
    }

    if (feedIdentityOnStdin) {
        QByteArray identity = m_secret;
        m_process->write(identity);
        if (!identity.endsWith('\n')) {
            m_process->write("\n");
        }
        m_process->closeWriteChannel();
        identity.fill('\0');
        clearSecret();
    }

    return true;
}

qint64 AgeStream::read(char *data, qint64 maxSize)
{
    if (maxSize <= 0 || m_finished || !m_process) {
        return 0;
    }

    for (;;) {
        if (m_pendingPos < m_pending.size()) {
            const qint64 available = m_pending.size() - m_pendingPos;
            const qint64 take = qMin(available, maxSize);
            memcpy(data, m_pending.constData() + m_pendingPos, static_cast<size_t>(take));
            m_pendingPos += take;
            return take;
        }

        m_pending.fill('\0');
        m_pending.clear();
        m_pendingPos = 0;

        if (m_process->bytesAvailable() > 0) {
            m_pending = m_process->read(64 * 1024);
            if (!m_pending.isEmpty()) {
                m_bytesRead += m_pending.size();
                continue;
            }
        }

        if (m_process->state() == QProcess::NotRunning && m_process->bytesAvailable() == 0) {
            return 0;
        }

        m_process->waitForReadyRead(50);
    }
}

bool AgeStream::finish(AgeProcessResult *result)
{
    if (m_finished) {
        if (result) {
            *result = m_result;
        }
        return m_result.ok;
    }
    m_finished = true;

    if (!m_process) {
        m_result.error = QStringLiteral("The decryption process was never started.");
        if (result) {
            *result = m_result;
        }
        return false;
    }

    while (m_process->state() != QProcess::NotRunning || m_process->bytesAvailable() > 0) {
        if (m_aborted) {
            m_process->kill();
            break;
        }
        m_process->waitForReadyRead(50);
        QByteArray discarded = m_process->readAll();
        discarded.fill('\0');
    }

    if (m_process->state() != QProcess::NotRunning) {
        if (!m_process->waitForFinished(30000)) {
            m_process->kill();
            m_process->waitForFinished(2000);
        }
    }

    QByteArray backendError = m_process->readAllStandardError();
    if (backendError.isEmpty() && m_ptyProcess && m_ptyProcess->pty()) {
        backendError = m_ptyProcess->pty()->readAll();
    }

    m_result.exitCode = m_process->exitCode();
    m_result.ok = !m_aborted && m_process->exitStatus() == QProcess::NormalExit
        && m_result.exitCode == 0;
    m_result.error = QString::fromUtf8(backendError).trimmed();

    if (!m_result.ok) {
        if (m_aborted) {
            m_result.cancelled = true;
            m_result.error = QStringLiteral("Cancelled.");
        } else {
            if (m_result.error.isEmpty()) {
                m_result.error = QStringLiteral("%1 failed with exit code %2.")
                                     .arg(m_program)
                                     .arg(m_result.exitCode);
            }
            m_result.authFailed = looksLikeAuthFailure(m_auth, m_result.error, m_bytesRead);
        }
    }

    if (result) {
        *result = m_result;
    }
    return m_result.ok;
}

void AgeStream::abort()
{
    m_aborted = true;
    if (m_process && m_process->state() != QProcess::NotRunning) {
        m_process->kill();
    }
}
