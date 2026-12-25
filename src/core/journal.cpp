// SPDX-License-Identifier: GPL-3.0-or-later
#include "journal.h"

#include "fileops.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>

#include <sys/stat.h>
#include <QStandardPaths>
#include <QUuid>

#include <cerrno>
#include <unistd.h>

#include <algorithm>

namespace slm {

namespace JournalStore {

QString stateDir()
{
    const QString override = qEnvironmentVariable("SLM_STATE_DIR");
    if (!override.isEmpty())
        return QDir::cleanPath(override);
    // QStandardPaths::GenericStateLocation was added in Qt 6.5, while this
    // project supports Qt 6.4. Use the XDG state convention directly.
    QString base = qEnvironmentVariable("XDG_STATE_HOME");
    if (base.isEmpty() || !QDir::isAbsolutePath(base))
        base = QDir::homePath() + QStringLiteral("/.local/state");
    return base + QStringLiteral("/steam-library-mover");
}

QString logsDir() { return stateDir() + QStringLiteral("/logs"); }
QString backupsDir() { return stateDir() + QStringLiteral("/backups"); }
QString operationsDir() { return stateDir() + QStringLiteral("/operations"); }

bool ensure(QString *error)
{
    const bool ok = fsutil::ensureDir(stateDir(), error) && fsutil::ensureDir(logsDir(), error)
        && fsutil::ensureDir(backupsDir(), error) && fsutil::ensureDir(operationsDir(), error);
    if (ok) {
        ::chmod(QFile::encodeName(stateDir()).constData(), 0700);
        ::chmod(QFile::encodeName(logsDir()).constData(), 0700);
        ::chmod(QFile::encodeName(backupsDir()).constData(), 0700);
        ::chmod(QFile::encodeName(operationsDir()).constData(), 0700);
    }
    return ok;
}


bool isValidOperationId(const QString &opId)
{
    if (opId.isEmpty() || opId.size() > 128)
        return false;
    for (const QChar c : opId) {
        if (!c.isLetterOrNumber() && c != QLatin1Char('-') && c != QLatin1Char('_'))
            return false;
    }
    return true;
}

QString newOperationId()
{
    return QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd'T'HHmmss'Z'-"))
        + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
}

QString operationDir(const QString &opId) { return operationsDir() + QLatin1Char('/') + opId; }
QString journalPath(const QString &opId)
{
    return operationDir(opId) + QStringLiteral("/journal.json");
}
QString logPath(const QString &opId) { return operationDir(opId) + QStringLiteral("/log.txt"); }
QString backupDir(const QString &opId) { return operationDir(opId) + QStringLiteral("/backup"); }

bool writeObject(const QString &path, const QJsonObject &object, QString *error)
{
    if (!fsutil::ensureDir(QFileInfo(path).absolutePath(), error))
        return false;
    const QByteArray data = QJsonDocument(object).toJson(QJsonDocument::Indented);
    return fsutil::writeFileAtomic(path, data, 0600, error);
}

QJsonObject readObject(const QString &path, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("Cannot read %1: %2").arg(path, file.errorString());
        return {};
    }
    constexpr qint64 kMaxJournalBytes = 4 * 1024 * 1024;
    if (file.size() > kMaxJournalBytes) {
        if (error)
            *error = QStringLiteral("Invalid journal %1: file is larger than %2 bytes")
                         .arg(path)
                         .arg(kMaxJournalBytes);
        return {};
    }
    QJsonParseError parseError {};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (error)
            *error = QStringLiteral("Invalid journal %1: %2").arg(path, parseError.errorString());
        return {};
    }
    return document.object();
}

QList<QJsonObject> listOperations()
{
    QList<QJsonObject> result;
    QDir dir(operationsDir());
    const QStringList ids = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &id : ids) {
        QString error;
        const QJsonObject object = readObject(journalPath(id), &error);
        if (!object.isEmpty())
            result.append(object);
    }
    return result;
}

bool removeOperation(const QString &opId, QString *error)
{
    if (!isValidOperationId(opId)) {
        if (error)
            *error = QStringLiteral("Invalid operation id");
        return false;
    }
    return fsutil::removeTree(operationDir(opId), error);
}

int pruneFinished(int keep)
{
    if (keep < 0)
        keep = 0;
    struct Finished
    {
        QString opId;
        QString updatedAt;
    };
    QList<Finished> finished;
    for (const QJsonObject &journal : listOperations()) {
        const QString state = journal.value(QStringLiteral("state")).toString();
        if (state != QStringLiteral("done") && state != QStringLiteral("done-with-warnings")
            && state != QStringLiteral("rolled-back")) {
            continue;
        }
        const QString opId = journal.value(QStringLiteral("opId")).toString();
        if (!isValidOperationId(opId))
            continue;
        finished.append({opId, journal.value(QStringLiteral("updatedAt")).toString()});
    }
    std::sort(finished.begin(), finished.end(), [](const Finished &a, const Finished &b) {
        if (a.updatedAt == b.updatedAt)
            return a.opId > b.opId;
        return a.updatedAt > b.updatedAt;
    });
    int removed = 0;
    for (int i = keep; i < finished.size(); ++i) {
        if (removeOperation(finished.at(i).opId))
            ++removed;
    }
    return removed;
}

} // namespace JournalStore

Logger::Logger(const QString &path)
    : m_path(path)
{
}

Logger::~Logger()
{
    delete m_file;
}

bool Logger::open(QString *error)
{
    if (m_file)
        return true;
    if (!fsutil::ensureDir(QFileInfo(m_path).absolutePath(), error))
        return false;
    m_file = new QFile(m_path);
    if (!m_file->open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        if (error)
            *error = QStringLiteral("Cannot open log %1: %2").arg(m_path, m_file->errorString());
        delete m_file;
        m_file = nullptr;
        return false;
    }
    // Logs contain local paths; docs/SAFETY.md promises mode 0600 like the
    // journal. QFile creates with 0666 & ~umask, so set it explicitly (also
    // fixes logs created by older versions with a wider mode).
    if (::fchmod(m_file->handle(), static_cast<mode_t>(0600)) != 0 && errno != EINVAL
        && errno != ENOTSUP) {
        // Best-effort on filesystems without Unix modes; the parent
        // directories are already 0700.
    }
    return true;
}

void Logger::write(const QString &message)
{
    if (!m_file)
        return;
    const QString line = QDateTime::currentDateTime().toString(Qt::ISODate) + QStringLiteral(" ")
        + message + QLatin1Char('\n');
    m_file->write(line.toUtf8());
    m_file->flush();
}

} // namespace slm
