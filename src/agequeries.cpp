#include "agequeries.h"

#include <KLocalizedString>
#include <KPasswordLineEdit>

#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QObject>
#include <QPushButton>
#include <QVBoxLayout>

AgeIdentityQuery::AgeIdentityQuery(const QString &archiveFileName, const QString &previousError)
    : m_archiveFileName(archiveFileName)
    , m_previousError(previousError)
{
}

AgeIdentityQuery::~AgeIdentityQuery()
{
    m_identity.fill('\0');
    m_loadedFile.fill('\0');
}

void AgeIdentityQuery::execute()
{
    QDialog dialog;
    dialog.setWindowTitle(i18nc("@title:window", "Encrypted Archive"));

    auto *layout = new QVBoxLayout(&dialog);

    auto *prompt = new QLabel(
        xi18nc("@info",
               "The archive <filename>%1</filename> is encrypted to an age identity.",
               m_archiveFileName),
        &dialog);
    prompt->setWordWrap(true);
    layout->addWidget(prompt);

    auto *hint = new QLabel(
        i18nc("@info",
              "Paste an age identity (AGE-SECRET-KEY-...) or load a key file."),
        &dialog);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    if (!m_previousError.isEmpty()) {
        auto *error = new QLabel(i18nc("@info", "Previous attempt failed: %1", m_previousError), &dialog);
        error->setWordWrap(true);
        layout->addWidget(error);
    }

    auto *password = new KPasswordLineEdit(&dialog);
    password->setClearButtonEnabled(true);
    password->lineEdit()->setPlaceholderText(QStringLiteral("AGE-SECRET-KEY-1..."));
    layout->addWidget(password);

    auto *fileRow = new QHBoxLayout;
    auto *fileLabel = new QLabel(i18nc("@info", "No key file loaded."), &dialog);
    fileLabel->setWordWrap(true);
    auto *loadButton = new QPushButton(i18nc("@action:button", "&Load Key File..."), &dialog);
    loadButton->setShortcut(QKeySequence(Qt::ALT | Qt::Key_L));
    fileRow->addWidget(fileLabel, 1);
    fileRow->addWidget(loadButton);
    layout->addLayout(fileRow);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto *okButton = buttons->button(QDialogButtonBox::Ok);
    okButton->setEnabled(false);
    okButton->setDefault(true);
    layout->addWidget(buttons);

    password->setFocus();

    const auto updateOkButton = [okButton, password, this] {
        okButton->setEnabled(!password->password().isEmpty() || !m_loadedFile.isEmpty());
    };

    QObject::connect(password, &KPasswordLineEdit::passwordChanged, &dialog, updateOkButton);
    QObject::connect(password->lineEdit(), &QLineEdit::returnPressed, &dialog, [&dialog, password, this] {
        if (!password->password().isEmpty() || !m_loadedFile.isEmpty()) {
            dialog.accept();
        }
    });

    QObject::connect(loadButton, &QPushButton::clicked, &dialog, [this, fileLabel, password, &dialog] {
        const QString fileName =
            QFileDialog::getOpenFileName(&dialog, i18nc("@title:window", "Load Age Identity"), QDir::homePath());
        if (fileName.isEmpty()) {
            return;
        }

        QFile file(fileName);
        if (!file.open(QIODevice::ReadOnly)) {
            fileLabel->setText(i18nc("@info", "Could not read %1.", QFileInfo(fileName).fileName()));
            return;
        }

        QByteArray data = file.readAll();
        if (data.isEmpty()) {
            fileLabel->setText(i18nc("@info", "The key file is empty."));
            return;
        }

        m_loadedFile.fill('\0');
        m_loadedFile = data;
        data.fill('\0');
        password->clear();
        password->setEnabled(false);
        fileLabel->setText(i18nc("@info", "Loaded %1.", QFileInfo(fileName).fileName()));

        if (auto *ok = dialog.findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)) {
            ok->setEnabled(true);
        }
    });

    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    if (dialog.exec() != QDialog::Accepted) {
        setResponse(false);
        m_cancelled = true;
        return;
    }

    QByteArray identity;
    if (!m_loadedFile.isEmpty() && password->password().isEmpty()) {
        identity = m_loadedFile;
    } else {
        identity = password->password().toUtf8();
    }

    password->clear();
    m_loadedFile.fill('\0');
    m_loadedFile.clear();

    identity = identity.trimmed();
    if (!identity.isEmpty() && !identity.endsWith('\n')) {
        identity.append('\n');
    }

    m_identity.fill('\0');
    m_identity = identity;
    identity.fill('\0');

    m_cancelled = m_identity.isEmpty();
    setResponse(!m_cancelled);
}

bool AgeIdentityQuery::responseCancelled() const
{
    return m_cancelled;
}

QByteArray AgeIdentityQuery::identity() const
{
    return m_identity;
}
