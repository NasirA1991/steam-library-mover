// SPDX-License-Identifier: GPL-3.0-or-later
#include "executor.h"

#include "appmanifest.h"
#include "copyengine.h"
#include "fileops.h"
#include "filetree.h"
#include "journal.h"
#include "library.h"
#include "mountinfo.h"
#include "planner.h"
#include "process_check.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QTemporaryFile>

#include <cerrno>
#include <cstring>
#include <limits>
#include <mutex>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace slm {

namespace {

QString joinPath(const QString &base, const QString &name)
{
    if (base.endsWith(QLatin1Char('/')))
        return base + name;
    return base + QLatin1Char('/') + name;
}

QJsonArray componentsToJson(const QVector<Component> &components)
{
    QJsonArray array;
    for (const Component &component : components) {
        QJsonObject object;
        object.insert(QStringLiteral("kind"), static_cast<int>(component.kind));
        object.insert(QStringLiteral("source"), component.source);
        object.insert(QStringLiteral("destination"), component.destination);
        object.insert(QStringLiteral("bytes"), static_cast<qint64>(component.bytes));
        object.insert(QStringLiteral("required"), component.required);
        object.insert(QStringLiteral("skip"), component.skip);
        object.insert(QStringLiteral("note"), component.note);
        array.append(object);
    }
    return array;
}

QString phaseKey(Phase phase)
{
    return phaseName(phase);
}

bool phaseAllowsResume(const QString &phase)
{
    return phase == phaseName(Phase::Planned)
        || phase == phaseName(Phase::CopyingGame)
        || phase == phaseName(Phase::CopyingAux)
        || phase == phaseName(Phase::Verifying)
        || phase == phaseName(Phase::Syncing);
}

QString manifestBackupName(quint32 appId)
{
    return QStringLiteral("appmanifest_%1.acf").arg(appId);
}

bool backupFile(const QString &source, const QString &destination, QString *error)
{
    const auto data = fsutil::readFile(source, 32 * 1024 * 1024, error);
    if (!data)
        return false;
    if (!fsutil::ensureDir(QFileInfo(destination).absolutePath(), error))
        return false;
    return fsutil::writeFileAtomic(destination, *data, 0600, error);
}

bool samePath(const QString &a, const QString &b)
{
    return canonicalOrAbsolute(a) == canonicalOrAbsolute(b);
}

bool isDirectoryNoFollow(const QString &path)
{
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0)
        return false;
    return S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode);
}

// Resolve where a library's compatdata actually lives: the symlink target for
// a linked library, or the real directory. Prefix destinations legitimately
// live under this path even when it is outside the library itself.
QString resolvedCompatDataTarget(const QString &libraryPath, bool allowMissing = false)
{
    const QString compatPath = joinPath(libraryPath, QStringLiteral("steamapps/compatdata"));
    struct stat st {};
    const QString apps = QFileInfo(compatPath).absolutePath();
    if (!isDirectoryNoFollow(apps))
        return {};
    if (::lstat(QFile::encodeName(compatPath).constData(), &st) != 0) {
        // A fresh destination gets this directory only when prefix copying starts.
        if (errno == ENOENT && allowMissing)
            return compatPath;
        return {};
    }
    if ((S_ISLNK(st.st_mode) || S_ISDIR(st.st_mode)) && QFileInfo(compatPath).isDir())
        return QFileInfo(compatPath).canonicalFilePath();
    return {};
}

// A planned path is not proof that this operation created anything there.
QString destinationId(const QString &path)
{
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0
        || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)))
        return {};
    return QStringLiteral("%1:%2").arg(st.st_dev).arg(st.st_ino);
}

bool ownsDestination(const QJsonObject &journal, const Component &component, QString *error)
{
    const auto id = journal.value(QStringLiteral("created")).toObject()
                        .value(component.destination).toString();
    if (!id.isEmpty() && id == destinationId(component.destination))
        return true;
    if (error)
        *error = QStringLiteral("Cannot confirm this operation created %1. Destination preserved.")
                     .arg(component.destination);
    return false;
}

// Pre-0.3 journals did not record object identities. Only accept an existing
// legacy destination when every entry matches, even for a quick-mode move.
bool legacyCopyMatches(const Component &component, QString *error,
                       const MoveExecutor::CancelFn &cancel = {})
{
    if (component.kind != ComponentKind::WorkshopManifest && component.kind != ComponentKind::Manifest)
        return CopyEngine::verifyTree(component.source, component.destination, true, error, cancel);
    const auto source = fsutil::readFile(component.source, 32 * 1024 * 1024, error);
    if (source && fsutil::readFile(component.destination, 32 * 1024 * 1024, error) == source)
        return true;
    if (error)
        *error = QStringLiteral("Unrecognized legacy destination: %1").arg(component.destination);
    return false;
}

bool operationTemp(const QString &relativePath, const QString &opId)
{
    const auto name = QFileInfo(relativePath).fileName();
    return name.startsWith(QStringLiteral(".slm-part-") + opId + QLatin1Char('-'))
        || name.startsWith(QStringLiteral(".slm-link-") + opId + QLatin1Char('-'));
}

// A directory can acquire unrelated files even while its own inode stays the same.
bool onlyPlannedEntries(const FileTree &source, const FileTree &dest, const QString &opId,
                        QString *error)
{
    QHash<QString, FileEntryType> expected;
    for (const auto &entry : source.entries)
        expected.insert(entry.relativePath, entry.type);
    for (const auto &entry : dest.entries) {
        const auto it = expected.constFind(entry.relativePath);
        if (it == expected.cend() && operationTemp(entry.relativePath, opId)
            && (entry.type == FileEntryType::File || entry.type == FileEntryType::Symlink))
            continue;
        if (it == expected.cend() || it.value() != entry.type) {
            if (error)
                *error = QStringLiteral("Unexpected destination entry preserved: %1")
                             .arg(joinPath(dest.root, entry.relativePath));
            return false;
        }
    }
    return true;
}

// A failed verification can indicate source loss. Never discard the
// destination for a retry or rollback if the planned source size has changed.
bool safeToDiscard(const QJsonObject &journal, const Component &component, QString *error,
                   const MoveExecutor::CancelFn &cancel)
{
    const bool legacy = journal.value(QStringLiteral("version")).toInt() == 1;
    if (!legacy && !ownsDestination(journal, component, error))
        return false;
    if (component.kind == ComponentKind::Manifest)
        return !legacy || legacyCopyMatches(component, error, cancel);

    quint64 bytes = 0;
    if (component.kind == ComponentKind::WorkshopManifest) {
        const auto data = fsutil::readFile(component.source, 32 * 1024 * 1024, error);
        if (!data)
            return false;
        bytes = static_cast<quint64>(data->size());
    } else {
        const FileTree tree = FileTree::scan(component.source, cancel);
        if (!tree.ok) {
            if (error)
                *error = tree.error;
            return false;
        }
        bytes = tree.uniqueBytes;
        if (bytes == component.bytes && !legacy) {
            const auto dest = FileTree::scan(component.destination, cancel);
            if (!dest.ok) {
                if (error)
                    *error = dest.error;
                return false;
            }
            if (!onlyPlannedEntries(tree, dest, journal.value(QStringLiteral("opId")).toString(), error))
                return false;
        }
    }
    if (bytes == component.bytes)
        return legacy ? legacyCopyMatches(component, error, cancel) : ownsDestination(journal, component, error);
    if (error)
        *error = QStringLiteral("Source changed since planning. %1 at %2 was %3 bytes, now %4. "
                                "Destination preserved for recovery: %5")
                     .arg(componentKindName(component.kind), component.source,
                          QString::number(component.bytes), QString::number(bytes), component.destination);
    return false;
}

bool sourceUnchanged(const Component &component, const QByteArray &verified, QString *error,
                     const MoveExecutor::CancelFn &cancel = {})
{
    QByteArray current;
    if (component.kind == ComponentKind::WorkshopManifest) {
        const auto data = fsutil::readFile(component.source, 32 * 1024 * 1024, error);
        if (!data)
            return false;
        current = QCryptographicHash::hash(*data, QCryptographicHash::Sha256);
    } else {
        const auto tree = FileTree::scan(component.source, cancel);
        if (!tree.ok) {
            *error = tree.error;
            return false;
        }
        current = tree.fingerprint();
    }
    if (!verified.isEmpty() && current == verified)
        return true;
    *error = QStringLiteral("Source changed after verification. Files kept at %1").arg(component.source);
    return false;
}

bool isExclusiveRenameUnsupported(int err)
{
    return err == EINVAL || err == ENOSYS || err == EOPNOTSUPP || err == ENOTSUP;
}

bool isHardLinkUnsupported(int err)
{
    return err == EPERM || err == ENOTSUP || err == EOPNOTSUPP || err == ENOSYS || err == EINVAL;
}

bool renameExclusiveDir(const QString &from, const QString &to, QString *error)
{
    if (::renameat2(AT_FDCWD, QFile::encodeName(from).constData(),
                    AT_FDCWD, QFile::encodeName(to).constData(), RENAME_NOREPLACE)
        == 0) {
        return true;
    }
    const int savedErrno = errno;
    if (error) {
        if (isExclusiveRenameUnsupported(savedErrno)) {
            *error = QStringLiteral("Filesystem for %1 does not support atomic non-overwriting "
                                    "directory rename (RENAME_NOREPLACE). If this is an NTFS drive "
                                    "mounted with ntfs-3g/FUSE, mount it with the kernel ntfs3 "
                                    "driver or use a Linux filesystem.")
                         .arg(QFileInfo(to).absolutePath());
        } else {
            *error = QString::fromLocal8Bit(::strerror(savedErrno));
        }
    }
    errno = savedErrno;
    return false;
}

bool renameExclusiveFile(const QString &from, const QString &to, QString *error)
{
    const QByteArray fromEncoded = QFile::encodeName(from);
    const QByteArray toEncoded = QFile::encodeName(to);
    if (::renameat2(AT_FDCWD, fromEncoded.constData(), AT_FDCWD, toEncoded.constData(),
                    RENAME_NOREPLACE)
        == 0) {
        return true;
    }
    const int renameErrno = errno;
    if (isExclusiveRenameUnsupported(renameErrno)) {
        // Atomic no-clobber publication for regular files: ::link() fails with
        // EEXIST if `to` already exists and preserves the staged inode identity.
        if (::link(fromEncoded.constData(), toEncoded.constData()) == 0) {
            if (::unlink(fromEncoded.constData()) == 0 || errno == ENOENT)
                return true;
            // The new name is already visible. Keep its journal ownership.
            if (error)
                *error = QStringLiteral("Published %1 but could not remove %2: %3")
                             .arg(to, from, QString::fromLocal8Bit(::strerror(errno)));
            return false;
        }
        const int linkErrno = errno;
        if (error) {
            if (isHardLinkUnsupported(linkErrno)) {
                *error = QStringLiteral("Filesystem for %1 supports neither atomic non-overwriting "
                                        "rename (RENAME_NOREPLACE) nor hard links for safe metadata "
                                        "publication.")
                             .arg(QFileInfo(to).absolutePath());
            } else {
                *error = QString::fromLocal8Bit(::strerror(linkErrno));
            }
        }
        errno = linkErrno;
        return false;
    }
    if (error)
        *error = QString::fromLocal8Bit(::strerror(renameErrno));
    errno = renameErrno;
    return false;
}

QString deepestExistingDir(const QString &path)
{
    QString current = QDir::cleanPath(path);
    while (!current.isEmpty()) {
        if (isDirectoryNoFollow(current))
            return current;
        const QString parent = QDir::cleanPath(QFileInfo(current).absolutePath());
        if (parent == current)
            break;
        current = parent;
    }
    return {};
}

bool probeExclusiveRenameSupport(const MovePlan &plan, QString *error)
{
    QSet<QPair<QString, bool>> targets;
    const auto addTarget = [&](const QString &path, bool isDir) {
        if (path.isEmpty())
            return;
        const QString dir = deepestExistingDir(QFileInfo(path).absolutePath());
        if (!dir.isEmpty())
            targets.insert({dir, isDir});
    };
    for (const Component &component : plan.components) {
        if (component.skip)
            continue;
        const bool isDir = component.kind != ComponentKind::Manifest
            && component.kind != ComponentKind::WorkshopManifest;
        addTarget(component.destination, isDir);
        if (component.kind != ComponentKind::Manifest)
            addTarget(component.source, isDir);
    }

    for (const auto &entry : targets) {
        const QString &dir = entry.first;
        const bool isDir = entry.second;
        const QString suffix = fsutil::uniqueSuffix();
        const QString probeA = joinPath(dir, QStringLiteral(".slm-probe-a-") + suffix);
        const QString probeB = joinPath(dir, QStringLiteral(".slm-probe-b-") + suffix);
        const QByteArray encodedA = QFile::encodeName(probeA);
        const QByteArray encodedB = QFile::encodeName(probeB);

        if (isDir) {
            if (::mkdir(encodedA.constData(), 0700) != 0) {
                if (error) {
                    *error = QStringLiteral("Cannot probe atomic directory rename in %1: %2")
                                 .arg(dir, QString::fromLocal8Bit(::strerror(errno)));
                }
                return false;
            }
            QString renameError;
            const bool ok = renameExclusiveDir(probeA, probeB, &renameError);
            if (ok) {
                (void)::rmdir(encodedB.constData());
            } else {
                (void)::rmdir(encodedA.constData());
                if (error)
                    *error = renameError;
                return false;
            }
        } else {
            const int fd = ::open(encodedA.constData(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                                  0600);
            if (fd < 0) {
                if (error) {
                    *error = QStringLiteral("Cannot probe atomic metadata publication in %1: %2")
                                 .arg(dir, QString::fromLocal8Bit(::strerror(errno)));
                }
                return false;
            }
            ::close(fd);
            QString renameError;
            const bool ok = renameExclusiveFile(probeA, probeB, &renameError);
            if (ok) {
                (void)::unlink(encodedB.constData());
            } else {
                (void)::unlink(encodedA.constData());
                if (error)
                    *error = renameError;
                return false;
            }
        }
    }
    return true;
}

bool removeSourcePayload(const Component &component, quint32 appId, const QByteArray &verified,
                         bool keepBackup, QStringList *backupPaths, QString *error)
{
    const auto &path = component.source;
    if (samePath(path, component.destination)) {
        *error = QStringLiteral("Refusing to delete a source that is also the destination: %1").arg(path);
        return false;
    }
    const bool isDir = component.kind != ComponentKind::WorkshopManifest;
    const QString parent = QFileInfo(path).absolutePath();
    const QString hidden = joinPath(parent, QStringLiteral(".slm-%1-%2-%3")
        .arg(keepBackup ? QStringLiteral("backup") : QStringLiteral("trash"))
        .arg(appId).arg(fsutil::uniqueSuffix()));
    QString renameError;
    const bool quarantined = isDir
        ? renameExclusiveDir(path, hidden, &renameError)
        : renameExclusiveFile(path, hidden, &renameError);
    if (!quarantined) {
        *error = QStringLiteral("Could not quarantine %1: %2").arg(path, renameError);
        return false;
    }
    if (keepBackup) {
        backupPaths->append(hidden);
        return true;
    }

    // Check the actual tree we detached. Later writes via the original path
    // cannot be swept up in recursive deletion. Never overwrite a new source.
    Component detached = component;
    detached.source = hidden;
    if (!sourceUnchanged(detached, verified, error)) {
        QString restoreError;
        const bool restored = isDir
            ? renameExclusiveDir(hidden, path, &restoreError)
            : renameExclusiveFile(hidden, path, &restoreError);
        if (!restored)
            backupPaths->append(hidden);
        *error = QStringLiteral("Source changed or could not be verified. Files kept at %1")
                     .arg(restored ? path : hidden);
        return false;
    }
    return fsutil::removeTree(hidden, error);
}

void emitProgress(const MoveExecutor::ProgressFn &callback, Phase phase, const QString &message,
                  const QString &currentFile, quint64 done, quint64 total)
{
    if (!callback)
        return;
    MoveProgress progress;
    progress.phase = phase;
    progress.message = message;
    progress.currentFile = currentFile;
    progress.bytesDone = done;
    progress.bytesTotal = total;
    callback(progress);
}

} // namespace

MoveResult MoveExecutor::execute(const MovePlan &plan, const MountTable &mounts,
                                 const ProgressFn &progress, const CancelFn &cancelled,
                                 const PauseFn &paused, const QJsonObject &resumeJournal)
{
    MoveResult result;
    const bool resuming = !resumeJournal.isEmpty();
    if (::geteuid() == 0) {
        result.error = QStringLiteral("Refusing to move games as root");
        return result;
    }
    if (plan.hasBlocker()) {
        result.error = QStringLiteral("The move plan still has blockers");
        return result;
    }
    if (resuming) {
        QString reason;
        if (!canResume(resumeJournal, &reason)) {
            result.error = QStringLiteral("This operation cannot be resumed: %1").arg(reason);
            return result;
        }
    }
    QString stateError;
    // Keep the public API compatible, but never authorize work from a scan-era snapshot.
    Q_UNUSED(mounts)
    {
        MountTable live = MountTable::load(&stateError);
        if (!live.isValid()) {
            result.error = QStringLiteral("Cannot inspect current mounts: %1").arg(stateError);
            return result;
        }
        if (!MovePlanner::revalidate(plan, live, &stateError)) {
            result.error = QStringLiteral("Preflight failed: %1").arg(stateError);
            return result;
        }
    }
    if (!probeExclusiveRenameSupport(plan, &stateError)) {
        result.error = QStringLiteral("Preflight failed: %1").arg(stateError);
        return result;
    }
    if (!JournalStore::ensure(&stateError)) {
        result.error = stateError;
        return result;
    }

    const QString opId = resuming ? resumeJournal.value(QStringLiteral("opId")).toString()
                                  : JournalStore::newOperationId();
    const QString journalPath = JournalStore::journalPath(opId);
    const QString backupDir = JournalStore::backupDir(opId);
    if (!resuming) {
        QString backupError;
        if (!fsutil::ensureDir(backupDir, &backupError)) {
            result.error = backupError;
            return result;
        }
    } else if (!QFileInfo(backupDir).isDir()) {
        result.error = QStringLiteral("The operation backup directory is missing");
        return result;
    }

    // Always use the standard log path; never trust an arbitrary path from a journal.
    const QString logPath = JournalStore::logPath(opId);
    Logger logger(logPath);
    if (!logger.open(&stateError)) {
        result.error = stateError;
        return result;
    }
    result.journalPath = journalPath;
    result.logPath = logger.path();
    logger.write(QStringLiteral("Move operation %1 %2 for app %3 (%4)")
                     .arg(opId, resuming ? QStringLiteral("resuming") : QStringLiteral("starting"))
                     .arg(plan.game.appId)
                     .arg(plan.game.name));

    QJsonObject journal;
    if (resuming) {
        journal = resumeJournal;
    } else {
        journal.insert(QStringLiteral("version"), 2);
        journal.insert(QStringLiteral("opId"), opId);
        journal.insert(QStringLiteral("createdAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
        journal.insert(QStringLiteral("appId"), static_cast<qint64>(plan.game.appId));
        journal.insert(QStringLiteral("name"), plan.game.name);
        journal.insert(QStringLiteral("installDir"), plan.game.installDir);
        journal.insert(QStringLiteral("sourceLibrary"), plan.sourceLibraryPath);
        journal.insert(QStringLiteral("destinationLibrary"), plan.destLibraryPath);
        journal.insert(QStringLiteral("manifest"), plan.game.manifestPath);
        journal.insert(QStringLiteral("vdf"), plan.libraryFoldersPath);
        journal.insert(QStringLiteral("backupDir"), backupDir);
        journal.insert(QStringLiteral("logPath"), logger.path());
        journal.insert(QStringLiteral("components"), componentsToJson(plan.components));
        journal.insert(QStringLiteral("keepSourceBackup"), plan.options.keepSourceBackup);
    }
    journal.insert(QStringLiteral("state"), QStringLiteral("in-progress"));
    journal.insert(QStringLiteral("phase"), phaseKey(Phase::Planned));
    journal.insert(QStringLiteral("updatedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    journal.insert(QStringLiteral("fullVerify"), plan.options.fullVerify);
    journal.insert(QStringLiteral("error"), QString());
    journal.insert(QStringLiteral("attempts"),
                   journal.value(QStringLiteral("attempts")).toInt() + 1);

    auto writeJournal = [&]() {
        journal.insert(QStringLiteral("updatedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
        QString error;
        if (!JournalStore::writeObject(journalPath, journal, &error)) {
            logger.write(QStringLiteral("ERROR writing journal: %1").arg(error));
            return false;
        }
        return true;
    };
    // Persist ownership before the final name can become visible. A crash
    // on either side of rename leaves the destination absent or identifiable.
    auto publish = [&](const Component &component, const QString &staged, bool isDirectory,
                       QString *error) {
        const QString path = component.destination;
        const auto id = destinationId(staged);
        auto created = journal.value(QStringLiteral("created")).toObject();
        created.insert(path, id);
        journal.insert(QStringLiteral("created"), created);
        if (id.isEmpty() || !writeJournal()) {
            *error = QStringLiteral("Cannot record destination identity for %1").arg(path);
            return false;
        }
        QString renameError;
        const bool published = isDirectory
            ? renameExclusiveDir(staged, path, &renameError)
            : renameExclusiveFile(staged, path, &renameError);
        if (!published) {
            *error = QStringLiteral("Cannot create %1 without replacing existing data: %2")
                         .arg(path, renameError);
            if (destinationId(path) != id)
                created.remove(path);
            journal.insert(QStringLiteral("created"), created);
            writeJournal();
            return false;
        }
        return ownsDestination(journal, component, error)
            && fsutil::fsyncDir(QFileInfo(path).absolutePath(), error);
    };
    auto createMetadata = [&](const Component &component, const QByteArray &data, QString *error) {
        QTemporaryFile file(component.destination + QStringLiteral(".slm-XXXXXX"));
        if (!file.open() || file.write(data) != data.size() || !file.flush()) {
            *error = QStringLiteral("Cannot stage %1: %2").arg(component.destination, file.errorString());
            return false;
        }
        ::fchmod(file.handle(), 0644);
        if (::fsync(file.handle()) != 0) {
            *error = QStringLiteral("Cannot sync %1: %2")
                         .arg(component.destination, QString::fromLocal8Bit(::strerror(errno)));
            return false;
        }
        const QString staged = file.fileName();
        if (!publish(component, staged, false, error))
            return false;
        file.setAutoRemove(false);
        return true;
    };
    auto setPhase = [&](Phase phase, const QString &message) {
        journal.insert(QStringLiteral("phase"), phaseKey(phase));
        if (!message.isEmpty())
            journal.insert(QStringLiteral("message"), message);
        return writeJournal();
    };
    auto fail = [&](const QString &message) -> MoveResult {
        journal.insert(QStringLiteral("state"), QStringLiteral("failed"));
        journal.insert(QStringLiteral("error"), message);
        writeJournal();
        logger.write(QStringLiteral("FAILED: %1").arg(message));
        result.ok = false;
        result.error = message;
        return result;
    };

    if (resuming && journal.value(QStringLiteral("version")).toInt() == 1) {
        QJsonObject created;
        for (const auto &component : plan.components) {
            if (component.skip || !pathExistsNoFollow(component.destination))
                continue;
            if (!legacyCopyMatches(component, &stateError, cancelled)) {
                result.error = stateError;
                return result;
            }
            created.insert(component.destination, destinationId(component.destination));
        }
        journal.insert(QStringLiteral("created"), created);
        journal.insert(QStringLiteral("version"), 2);
    }
    if (!writeJournal())
        return fail(QStringLiteral("Cannot write operation journal"));

    auto notify = [&](Phase phase, const QString &message, const QString &current, quint64 done) {
        emitProgress(progress, phase, message, current, done, plan.totalBytes);
        logger.write(QStringLiteral("%1: %2%3")
                         .arg(phaseName(phase), message,
                              current.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(current)));
    };
    auto cancelMove = [&]() -> MoveResult {
        journal.insert(QStringLiteral("state"), QStringLiteral("cancelled"));
        writeJournal();
        logger.write(QStringLiteral("CANCELLED by user"));
        result.cancelled = true;
        result.error = QStringLiteral("Cancelled by user");
        emitProgress(progress, Phase::Cancelled, result.error, {}, plan.totalBytes,
                     plan.totalBytes);
        return result;
    };

    if (!resuming) {
        if (!backupFile(plan.libraryFoldersPath,
                        joinPath(backupDir, QStringLiteral("libraryfolders.vdf")), &stateError)) {
            return fail(QStringLiteral("Cannot back up libraryfolders.vdf: %1").arg(stateError));
        }
        if (!backupFile(plan.game.manifestPath,
                        joinPath(backupDir, manifestBackupName(plan.game.appId)), &stateError)) {
            return fail(QStringLiteral("Cannot back up appmanifest: %1").arg(stateError));
        }
    }

    QStringList monitorPrefixes;
    QStringList monitorGameDirs;
    for (const Component &component : plan.components) {
        if (component.kind == ComponentKind::Prefix) {
            if (!component.source.isEmpty())
                monitorPrefixes.append(component.source);
            if (!component.destination.isEmpty())
                monitorPrefixes.append(component.destination);
        } else if (component.kind == ComponentKind::Game) {
            if (!component.source.isEmpty())
                monitorGameDirs.append(component.source);
            if (!component.destination.isEmpty())
                monitorGameDirs.append(component.destination);
        }
    }
    monitorPrefixes.removeDuplicates();
    monitorGameDirs.removeDuplicates();

    // Steam or a game may start after the initial preflight. Poll while copying
    // and verifying; a mid-copy process must stop the operation before commit.
    QElapsedTimer processClock;
    processClock.start();
    std::mutex monitorMutex;
    QString monitorError;
    bool monitorTriggered = false;
    const auto checkProcesses = [&](bool force = false) -> bool {
        if (monitorTriggered)
            return false;
        if (!force && processClock.elapsed() < 30000)
            return true;
        processClock.restart();
        const ProcessUsage usage = inspectProcesses(monitorPrefixes, monitorGameDirs);
        if (usage.steamRunning) {
            monitorError = QStringLiteral("Steam started while the move was running. "
                                          "Stop Steam and resume the operation.");
        } else if (usage.prefixInUse) {
            monitorError = QStringLiteral("A Proton/Wine process started using the prefix. "
                                          "Stop it and resume the operation.");
        } else if (usage.gameInUse) {
            monitorError = QStringLiteral("A game process started using the game directory. "
                                          "Stop it and resume the operation.");
        } else {
            return true;
        }
        monitorTriggered = true;
        logger.write(QStringLiteral("MID-MOVE BLOCKER: %1").arg(monitorError));
        return false;
    };
    const auto abortRequested = [&]() -> bool {
        std::lock_guard<std::mutex> lock(monitorMutex);
        if (monitorTriggered)
            return true;
        if (cancelled && cancelled())
            return true;
        checkProcesses();
        return monitorTriggered;
    };
    const auto abortResult = [&]() -> MoveResult {
        std::lock_guard<std::mutex> lock(monitorMutex);
        if (monitorTriggered)
            return fail(monitorError);
        return cancelMove();
    };

    QHash<QString, QByteArray> verifiedSources;
    quint64 offset = 0;
    for (const Component &component : plan.components) {
        if (component.kind == ComponentKind::Manifest)
            continue;
        if (component.skip) {
            offset += component.bytes;
            continue;
        }
        if (abortRequested())
            return abortResult();

        const Phase phase = component.kind == ComponentKind::Game ? Phase::CopyingGame
                                                                   : Phase::CopyingAux;
        setPhase(phase, QStringLiteral("Copying %1").arg(componentKindName(component.kind)));
        notify(phase, QStringLiteral("Copying %1").arg(componentKindName(component.kind)), QString(), offset);

        if (!fsutil::ensureDir(QFileInfo(component.destination).absolutePath(), &stateError))
            return fail(stateError);

        // Verification hashes the destination only when copyTree supplied a
        // trusted source digest; fallback verification reads both sides but
        // still reports destination bytes so the bar stays monotonic.
        const quint64 verifyTotal = component.bytes;
        CopyEngine::HashLookup copyHashes;
        // Bytes actually copied this run (fresh copy/repair paths) and the
        // source's unique byte total as seen by verification (reuse path).
        // Both are compared with the planned component size afterwards: the
        // source must not have lost or gained data between planning and the
        // copy, otherwise a "successful" move could commit a partial game.
        qint64 copiedBytes = 0;
        quint64 verifiedSourceBytes = 0;
        const QString verifyMessage = QStringLiteral("Verifying %1%2")
                                          .arg(componentKindName(component.kind),
                                               plan.options.fullVerify
                                                   ? QStringLiteral(" (full checksum)")
                                                   : QString());
        // A writeback failure must stop the move, never enter the checksum
        // mismatch path that discards and recopies an existing destination.
        auto syncForVerification = [&] {
            if (!plan.options.fullVerify)
                return true;
            const QString path = component.kind == ComponentKind::WorkshopManifest
                ? QFileInfo(component.destination).absolutePath() : component.destination;
            return fsutil::syncFilesystem(path, &stateError);
        };
        auto verifyComponent = [&](QString *verifyError, QStringList *strayTemps = nullptr) -> bool {
            if (component.kind == ComponentKind::WorkshopManifest) {
                const auto sourceData = fsutil::readFile(component.source, 32 * 1024 * 1024, verifyError);
                if (!sourceData)
                    return false;
                verifiedSourceBytes = static_cast<quint64>(sourceData->size());
                const auto destData = fsutil::readFile(component.destination, 32 * 1024 * 1024,
                                                       verifyError, plan.options.fullVerify);
                if (!destData)
                    return false;
                if (*sourceData != *destData) {
                    if (verifyError)
                        *verifyError = QStringLiteral("Workshop manifest content differs");
                    return false;
                }
                if (plan.options.fullVerify
                    && QCryptographicHash::hash(*sourceData, QCryptographicHash::Sha256)
                        != QCryptographicHash::hash(*destData, QCryptographicHash::Sha256)) {
                    if (verifyError)
                        *verifyError = QStringLiteral("Workshop manifest checksum differs");
                    return false;
                }
                verifiedSources[component.source] =
                    QCryptographicHash::hash(*sourceData, QCryptographicHash::Sha256);
                return true;
            }
            return CopyEngine::verifyTree(
                component.source, component.destination, plan.options.fullVerify, verifyError,
                abortRequested,
                [&](quint64 bytesVerified, const QString &currentFile) {
                    emitProgress(progress, Phase::Verifying, verifyMessage, currentFile,
                                 bytesVerified, verifyTotal);
                },
                plan.options.fullVerify ? &copyHashes : nullptr, nullptr, &verifiedSourceBytes,
                strayTemps, &verifiedSources[component.source]);
        };
        const auto planSizeMatches = [&](quint64 actual) {
            if (actual == component.bytes)
                return true;
            stateError = QStringLiteral("The %1 changed since planning: expected %2 bytes, found %3. "
                                       "The source must stay untouched until the move finishes.")
                             .arg(componentKindName(component.kind))
                             .arg(component.bytes)
                             .arg(actual);
            return false;
        };
        auto copyComponent = [&](QString *copyError) -> bool {
            if (component.kind == ComponentKind::WorkshopManifest) {
                const auto data = fsutil::readFile(component.source, 32 * 1024 * 1024, copyError);
                if (!data)
                    return false;
                copiedBytes = data->size();
                return createMetadata(component, *data, copyError);
            }
            const auto staged = joinPath(QFileInfo(component.destination).absolutePath(),
                                         QStringLiteral(".slm-stage-") + fsutil::uniqueSuffix());
            if (::mkdir(QFile::encodeName(staged).constData(), 0755) != 0) {
                *copyError = QStringLiteral("Cannot stage %1: %2")
                                 .arg(component.destination, QString::fromLocal8Bit(::strerror(errno)));
                return false;
            }
            if (!publish(component, staged, true, copyError)) {
                ::rmdir(QFile::encodeName(staged).constData());
                return false;
            }
            copiedBytes = 0;
            return CopyEngine::copyTree(
                component.source, component.destination,
                [&](quint64 bytesInTree, const QString &currentFile) {
                    emitProgress(progress, phase,
                                 QStringLiteral("Copying %1").arg(componentKindName(component.kind)),
                                 currentFile, offset + bytesInTree, plan.totalBytes);
                },
                abortRequested, &copiedBytes, copyError, paused,
                plan.options.fullVerify ? &copyHashes : nullptr, opId);
        };

        if (pathExistsNoFollow(component.destination)) {
            if (!resuming) {
                return fail(QStringLiteral("Destination already exists: %1. Remove the partial copy or "
                                           "use recovery before retrying.")
                                .arg(component.destination));
            }
            if (!ownsDestination(journal, component, &stateError))
                return fail(stateError);
            if (!syncForVerification())
                return fail(stateError);
            QString verifyError;
            QStringList strayTemps;
            if (verifyComponent(&verifyError, &strayTemps)) {
                if (!planSizeMatches(verifiedSourceBytes)) {
                    logger.write(QStringLiteral("Resume: %1").arg(stateError));
                    return fail(stateError);
                }
                logger.write(QStringLiteral("Resume: reusing verified %1 at %2")
                                 .arg(componentKindName(component.kind), component.destination));
                for (const QString &relative : strayTemps) {
                    if (!operationTemp(relative, opId))
                        return fail(QStringLiteral("Unexpected destination entry preserved: %1")
                                        .arg(joinPath(component.destination, relative)));
                }
                for (const QString &relative : strayTemps) {
                    const QString path = joinPath(component.destination, relative);
                    if (::unlink(QFile::encodeName(path).constData()) != 0 && errno != ENOENT)
                        return fail(QStringLiteral("Cannot remove stray temporary file %1").arg(path));
                    logger.write(QStringLiteral("Removed stray temporary file %1").arg(path));
                }
                offset += component.bytes;
                notify(phase, QStringLiteral("Reused verified %1")
                                  .arg(componentKindName(component.kind)),
                       component.destination, offset);
                continue;
            }
            if (abortRequested())
                return abortResult();
            logger.write(QStringLiteral("Resume: existing %1 failed verification (%2); recopying")
                             .arg(componentKindName(component.kind), verifyError));
            if (!safeToDiscard(journal, component, &stateError, abortRequested))
                return abortRequested() ? abortResult() : fail(stateError);
            if (abortRequested())
                return abortResult();
            if (!fsutil::removeTree(component.destination, &stateError))
                return fail(QStringLiteral("Cannot remove incomplete destination: %1").arg(stateError));
            // An incomplete component now needs a full write. Refresh after
            // reclaiming it so a nearly full drive does not count it twice.
            const auto live = MountTable::load(&stateError);
            if (!live.isValid() || !MovePlanner::revalidateMountState(plan, live, &stateError)) {
                return fail(stateError);
            }
        }

        if (!copyComponent(&stateError)) {
            if (abortRequested())
                return abortResult();
            return fail(QStringLiteral("Copy failed: %1").arg(stateError));
        }

        if (!syncForVerification())
            return fail(stateError);
        setPhase(Phase::Verifying, verifyMessage);
        // Until hashing reports its first chunk, keep verification visually
        // indeterminate. Reusing the copy offset here would make the bar jump
        // backwards when hashing starts.
        emitProgress(progress, Phase::Verifying, verifyMessage, QString(), 0, 0);
        logger.write(QStringLiteral("Verifying: %1").arg(verifyMessage));
        if (!verifyComponent(&stateError)) {
            if (abortRequested())
                return abortResult();
            // A partial write or transient I/O error can leave a complete-looking
            // copy. Remove it and retry once; resume relies on this to repair a
            // destination that failed verification in an earlier attempt.
            logger.write(QStringLiteral("Verification failed for %1: %2; recopying once")
                             .arg(component.destination, stateError));
            if (!safeToDiscard(journal, component, &stateError, abortRequested))
                return abortRequested() ? abortResult() : fail(stateError);
            if (abortRequested())
                return abortResult();
            if (!fsutil::removeTree(component.destination, &stateError))
                return fail(QStringLiteral("Cannot remove failed destination: %1").arg(stateError));
            setPhase(phase, QStringLiteral("Repairing %1").arg(componentKindName(component.kind)));
            notify(phase, QStringLiteral("Repairing %1").arg(componentKindName(component.kind)),
                   QString(), offset);
            if (!copyComponent(&stateError)) {
                if (abortRequested())
                    return abortResult();
                return fail(QStringLiteral("Copy failed during repair: %1").arg(stateError));
            }
            if (!syncForVerification())
                return fail(stateError);
            if (!verifyComponent(&stateError)) {
                if (abortRequested())
                    return abortResult();
                return fail(QStringLiteral("Verification failed after repair: %1").arg(stateError));
            }
        }
        if (cancelled && cancelled())
            return cancelMove();

        // The copy verified, but a source that lost or gained data between
        // planning and copying would otherwise commit a partial game while
        // reporting success.
        if (!planSizeMatches(static_cast<quint64>(copiedBytes)))
            return fail(stateError);

        offset += component.bytes;
        notify(phase, QStringLiteral("Copied %1").arg(componentKindName(component.kind)),
               QString(), offset);
    }

    if (cancelled && cancelled())
        return cancelMove();

    // Make the copied data durable before creating the manifest.
    setPhase(Phase::Syncing, QStringLiteral("Syncing destination filesystems"));
    {
        MountTable live = MountTable::load(&stateError);
        if (!live.isValid())
            return fail(QStringLiteral("Cannot inspect current mounts: %1").arg(stateError));
        QSet<QString> syncedMounts;
        for (const Component &component : plan.components) {
            if (component.skip || component.destination.isEmpty())
                continue;
            const QString checkPath = isDirectoryNoFollow(component.destination)
                ? component.destination
                : QFileInfo(component.destination).absolutePath();
            const QString mountPoint = live.forPath(checkPath).mountPoint;
            if (mountPoint.isEmpty()) {
                return fail(QStringLiteral("Cannot determine destination mount for %1")
                                .arg(checkPath));
            }
            if (syncedMounts.contains(mountPoint))
                continue;
            syncedMounts.insert(mountPoint);
            if (!fsutil::syncFilesystem(checkPath, &stateError)) {
                return fail(QStringLiteral("Cannot sync destination: %1").arg(stateError));
            }
        }
    }
    notify(Phase::Syncing, QStringLiteral("Destination data is durable"), QString(), offset);

    if (abortRequested())
        return abortResult();

    for (const auto &component : plan.components) {
        if (component.skip || component.kind == ComponentKind::Manifest)
            continue;
        if (!ownsDestination(journal, component, &stateError)
            || !sourceUnchanged(component, verifiedSources.value(component.source), &stateError, abortRequested))
            return abortRequested() ? abortResult() : fail(stateError);
    }
    if (abortRequested())
        return abortResult();
    {
        MountTable live = MountTable::load(&stateError);
        if (!live.isValid())
            return fail(QStringLiteral("Cannot inspect current mounts: %1").arg(stateError));
        if (!MovePlanner::revalidate(plan, live, &stateError)) {
            return fail(QStringLiteral("Commit preflight failed: %1").arg(stateError));
        }
    }

    const Component *manifestComponent = plan.findComponent(ComponentKind::Manifest);
    if (!manifestComponent) {
        return fail(QStringLiteral("Plan has no manifest component"));
    }
    if (pathExistsNoFollow(manifestComponent->destination)) {
        return fail(QStringLiteral("Destination manifest already exists: %1")
                        .arg(manifestComponent->destination));
    }
    const auto manifestData = fsutil::readFile(plan.game.manifestPath, 8 * 1024 * 1024, &stateError);
    if (!manifestData)
        return fail(QStringLiteral("Cannot read source manifest: %1").arg(stateError));
    if (QCryptographicHash::hash(*manifestData, QCryptographicHash::Sha256) != plan.snapshot.manifestHash)
        return fail(QStringLiteral("Source manifest changed before commit"));
    if (!setPhase(Phase::WritingManifest, QStringLiteral("Writing destination manifest")))
        return fail(QStringLiteral("Cannot journal the manifest commit"));
    if (!fsutil::ensureDir(QFileInfo(manifestComponent->destination).absolutePath(), &stateError))
        return fail(stateError);
    if (!createMetadata(*manifestComponent, *manifestData, &stateError))
        return fail(QStringLiteral("Cannot write destination manifest: %1").arg(stateError));
    const auto discardManifest = [&] {
        if (ownsDestination(journal, *manifestComponent, nullptr)
            && fsutil::readFile(manifestComponent->destination, 8 * 1024 * 1024) == manifestData)
            QFile::remove(manifestComponent->destination);
    };
    notify(Phase::WritingManifest, QStringLiteral("Manifest written"), manifestComponent->destination,
         plan.totalBytes);

    if (!setPhase(Phase::UpdatingVdf, QStringLiteral("Updating library database")))
        return fail(QStringLiteral("Cannot journal the library database update"));
    const QString vdfBackup = joinPath(JournalStore::backupDir(opId), QStringLiteral("libraryfolders.vdf"));
    LibraryFoldersFile libraryFile;
    if (!libraryFile.load(plan.libraryFoldersPath, &stateError)) {
        discardManifest();
        return fail(QStringLiteral("Cannot reopen library database: %1").arg(stateError));
    }
    if (libraryFile.hash() != plan.snapshot.vdfHash) {
        discardManifest();
        return fail(QStringLiteral("libraryfolders.vdf changed before commit; source was not modified"));
    }
    const Component *gameComponent = plan.findComponent(ComponentKind::Game);
    const quint64 installedBytes = gameComponent && gameComponent->bytes > 0
        ? gameComponent->bytes
        : plan.game.sizeOnDisk;
    if (!libraryFile.moveApp(plan.game.appId, plan.sourceLibraryPath, plan.destLibraryPath,
                             installedBytes, &stateError)) {
        discardManifest();
        return fail(QStringLiteral("Cannot update library database: %1").arg(stateError));
    }
    if (!libraryFile.save(&stateError)) {
        // A directory sync can fail after the database rename succeeded.
        // Keep both manifests if we cannot confirm the original is still live.
        const auto live = fsutil::readFile(plan.libraryFoldersPath, 32 * 1024 * 1024);
        if (live && QCryptographicHash::hash(*live, QCryptographicHash::Sha256) == plan.snapshot.vdfHash)
            discardManifest();
        return fail(QStringLiteral("Cannot save library database: %1").arg(stateError));
    }
    notify(Phase::UpdatingVdf, QStringLiteral("Library database updated"), QString(), plan.totalBytes);

    if (!setPhase(Phase::RemovingSourceManifest, QStringLiteral("Removing source manifest")))
        return fail(QStringLiteral("Cannot journal source manifest removal. Roll back before retrying."));
    if (fsutil::readFile(plan.game.manifestPath, 8 * 1024 * 1024) != manifestData
        || fsutil::readFile(manifestComponent->destination, 8 * 1024 * 1024) != manifestData
        || fsutil::readFile(plan.libraryFoldersPath, 32 * 1024 * 1024) != libraryFile.raw()) {
        return fail(QStringLiteral("Steam metadata changed during commit. Both payloads were kept for recovery."));
    }
    if (!MovePlanner::validateComponentPaths(plan, &stateError))
        return fail(stateError);
    if (!QFile::remove(plan.game.manifestPath)) {
        // Best effort: restore the old VDF and remove the destination manifest so the
        // source installation remains authoritative.
        const auto backup = fsutil::readFile(vdfBackup, 32 * 1024 * 1024, nullptr);
        if (!backup || !fsutil::writeFileAtomic(plan.libraryFoldersPath, *backup, 0644, &stateError))
            return fail(QStringLiteral("Cannot remove the source manifest or restore the library database. "
                                       "Both copies were kept for recovery. %1").arg(stateError));
        discardManifest();
        return fail(QStringLiteral("Cannot remove the source manifest. The library database was "
                                   "restored; source data is intact."));
    }
    // The database now points to the destination. If the unlink is not
    // durable, preserve the source payload and report a committed warning.
    QString syncError;
    const bool removalSynced = fsutil::fsyncDir(QFileInfo(plan.game.manifestPath).absolutePath(),
                                                &syncError);
    notify(Phase::RemovingSourceManifest, QStringLiteral("Source manifest removed"), QString(), plan.totalBytes);

    const bool cleanupRecorded = setPhase(
        Phase::RemovingSourcePayload, plan.options.keepSourceBackup
            ? QStringLiteral("Moving source payload to backup") : QStringLiteral("Removing source payload"));
    QStringList cleanupErrors;
    QStringList backupPaths;
    for (const Component &component : plan.components) {
        if (!removalSynced) {
            cleanupErrors.append(QStringLiteral("Source files kept after manifest sync failed: %1")
                                     .arg(syncError));
            break;
        }
        if (!cleanupRecorded) {
            cleanupErrors.append(QStringLiteral("Could not journal cleanup. Source files were kept."));
            break;
        }
        if (component.kind == ComponentKind::Manifest || component.skip)
            continue;
        QString cleanupError;
        if (!ownsDestination(journal, component, &cleanupError)) {
            cleanupErrors.append(cleanupError);
            logger.write(cleanupError);
            continue;
        }
        // Never rely on the throttled copy-loop check for destructive cleanup.
        if (!checkProcesses(true)) {
            cleanupErrors.append(monitorError);
            logger.write(QStringLiteral("Cleanup skipped: %1").arg(monitorError));
            break;
        }
        if (!removeSourcePayload(component, plan.game.appId, verifiedSources.value(component.source),
                                 plan.options.keepSourceBackup, &backupPaths, &cleanupError)) {
            cleanupErrors.append(QStringLiteral("%1: %2").arg(component.source, cleanupError));
            logger.write(QStringLiteral("Cleanup warning: %1").arg(cleanupError));
        }
    }

    journal.insert(QStringLiteral("backupPaths"), QJsonArray::fromStringList(backupPaths));
    journal.insert(QStringLiteral("state"), QStringLiteral("done"));
    journal.insert(QStringLiteral("phase"), phaseKey(Phase::Done));
    if (!cleanupErrors.isEmpty()) {
        journal.insert(QStringLiteral("state"), QStringLiteral("done-with-warnings"));
        journal.insert(QStringLiteral("error"),
                       QStringLiteral("Game was moved but source cleanup was incomplete"));
    }
    if (!writeJournal())
        cleanupErrors.append(QStringLiteral("Could not save the completed journal. Recovery may "
                                            "still list this move. Check the log before cleanup: %1")
                                 .arg(result.logPath));
    // The destination is committed. Retrying the move would be incorrect.
    result.ok = true;
    result.cleanupErrors = cleanupErrors;
    result.backupPaths = backupPaths;
    result.error = cleanupErrors.isEmpty()
        ? QString()
        : QStringLiteral("Game moved with warnings: %1").arg(cleanupErrors.join(QStringLiteral("\n")));
    notify(Phase::Done, result.error.isEmpty() ? QStringLiteral("Move complete") : result.error,
         QString(), plan.totalBytes);
    logger.write(QStringLiteral("Move complete%1").arg(result.error.isEmpty()
                                                          ? QString()
                                                          : QStringLiteral(" with warnings: %1").arg(result.error)));
    return result;
}

MovePlan MoveExecutor::planFromJournal(const QJsonObject &journal, QString *error)
{
    const auto fail = [&](const QString &message) {
        if (error)
            *error = message;
        return MovePlan{};
    };
    const QString opId = journal.value(QStringLiteral("opId")).toString();
    if (!JournalStore::isValidOperationId(opId))
        return fail(QStringLiteral("Invalid operation id in journal"));
    const QString sourceLibrary = journal.value(QStringLiteral("sourceLibrary")).toString();
    const QString destLibrary = journal.value(QStringLiteral("destinationLibrary")).toString();
    const QString vdf = journal.value(QStringLiteral("vdf")).toString();
    const QString manifest = journal.value(QStringLiteral("manifest")).toString();
    if (sourceLibrary.isEmpty() || !QDir::isAbsolutePath(sourceLibrary)
        || destLibrary.isEmpty() || !QDir::isAbsolutePath(destLibrary)
        || vdf.isEmpty() || !QDir::isAbsolutePath(vdf)
        || manifest.isEmpty() || !QDir::isAbsolutePath(manifest)) {
        return fail(QStringLiteral("Journal is missing absolute library or manifest paths"));
    }
    if (QFileInfo(manifest).absolutePath()
        != QDir(sourceLibrary + QStringLiteral("/steamapps")).absolutePath()) {
        return fail(QStringLiteral("Journal manifest is outside the source library"));
    }

    MovePlan plan;
    plan.game.appId = static_cast<quint32>(journal.value(QStringLiteral("appId")).toInteger());
    plan.game.name = journal.value(QStringLiteral("name")).toString();
    plan.game.installDir = journal.value(QStringLiteral("installDir")).toString();
    plan.game.manifestPath = manifest;
    plan.game.libraryPath = sourceLibrary;
    plan.sourceLibraryPath = sourceLibrary;
    plan.destLibraryPath = destLibrary;
    plan.libraryFoldersPath = vdf;
    plan.options.fullVerify = journal.value(QStringLiteral("fullVerify")).toBool(true);
    plan.options.keepSourceBackup = journal.value(QStringLiteral("keepSourceBackup")).toBool(false);

    const QJsonArray components = journal.value(QStringLiteral("components")).toArray();
    if (components.isEmpty())
        return fail(QStringLiteral("Journal has no components to resume"));
    quint64 total = 0;
    quint64 gameBytes = 0;
    const auto id = journal.value(QStringLiteral("appId")).toInteger();
    if (id <= 0 || id > std::numeric_limits<quint32>::max()
        || !isSafeInstallDirName(plan.game.installDir)
        || QFileInfo(manifest).fileName() != manifestBackupName(plan.game.appId)
        || QFileInfo(vdf).fileName() != QStringLiteral("libraryfolders.vdf")
        || sourceLibrary.contains(QChar(0)) || destLibrary.contains(QChar(0))
        || vdf.contains(QChar(0)) || manifest.contains(QChar(0)))
        return fail(QStringLiteral("Invalid game or library metadata in journal"));

    if (!QFileInfo::exists(manifest))
        return fail(QStringLiteral("Source manifest missing at %1. Check the destination before manual cleanup.")
                        .arg(manifest));
    const auto sourceManifest = loadAppManifest(manifest);
    if (!sourceManifest.ok || sourceManifest.manifest.appId != plan.game.appId
        || sourceManifest.manifest.installDir != plan.game.installDir)
        return fail(QStringLiteral("Journal game does not match the source manifest"));
    plan.game.sizeOnDisk = sourceManifest.manifest.sizeOnDisk;

    // Recovery can remove entire trees. Bind both ends to the planned app,
    // including the resolved compatdata roots used by shared Proton prefixes.
    const auto expectedPath = [&](const QString &library, ComponentKind kind) -> QString {
        const QString apps = joinPath(library, QStringLiteral("steamapps"));
        switch (kind) {
        case ComponentKind::Game:
            return joinPath(apps, QStringLiteral("common/") + plan.game.installDir);
        case ComponentKind::Manifest:
            return joinPath(apps, manifestBackupName(plan.game.appId));
        case ComponentKind::Prefix: {
            const QString root = resolvedCompatDataTarget(library, library == destLibrary);
            return root.isEmpty() ? QString() : joinPath(root, QString::number(id));
        }
        case ComponentKind::ShaderCache:
            return joinPath(apps, QStringLiteral("shadercache/%1").arg(id));
        case ComponentKind::WorkshopContent:
            return joinPath(apps, QStringLiteral("workshop/content/%1").arg(id));
        case ComponentKind::WorkshopManifest:
            return joinPath(apps, QStringLiteral("workshop/appworkshop_%1.acf").arg(id));
        }
        return {};
    };
    QSet<int> seen;
    for (const QJsonValue &value : components) {
        const QJsonObject object = value.toObject();
        Component component;
        const int kind = object.value(QStringLiteral("kind")).toInt(-1);
        if (kind < static_cast<int>(ComponentKind::Game)
            || kind > static_cast<int>(ComponentKind::WorkshopManifest)) {
            return fail(QStringLiteral("Journal component has an invalid kind"));
        }
        component.kind = static_cast<ComponentKind>(kind);
        component.source = object.value(QStringLiteral("source")).toString();
        component.destination = object.value(QStringLiteral("destination")).toString();
        component.bytes = static_cast<quint64>(object.value(QStringLiteral("bytes")).toInteger());
        component.required = object.value(QStringLiteral("required")).toBool(true);
        component.skip = object.value(QStringLiteral("skip")).toBool(false);
        component.note = object.value(QStringLiteral("note")).toString();
        if (!component.skip
            && (component.source.isEmpty() || !QDir::isAbsolutePath(component.source)
                || component.destination.isEmpty()
                || !QDir::isAbsolutePath(component.destination))) {
            return fail(QStringLiteral("Journal component has an invalid source or destination path"));
        }
        if (seen.contains(kind) || (component.skip && component.kind != ComponentKind::Prefix)
            || object.value(QStringLiteral("bytes")).toInteger(-1) < 0)
            return fail(QStringLiteral("Invalid or duplicate journal component"));
        seen.insert(kind);
        if (!component.skip) {
            const auto matches = [&](const QString &path, const QString &library, const QString &expected) {
                if (expected.isEmpty() || path != expected || QFileInfo(path).isSymLink())
                    return false;
                // Reject redirected parents even if the leaf does not exist yet.
                const QString base = component.kind == ComponentKind::Prefix
                    ? resolvedCompatDataTarget(library, library == destLibrary) : library;
                const QString suffix = path.mid(base.size());
                return canonicalOrAbsolute(QFileInfo(path).absolutePath())
                    == QFileInfo(canonicalOrAbsolute(base) + suffix).absolutePath();
            };
            const QString source = expectedPath(sourceLibrary, component.kind);
            const QString dest = expectedPath(destLibrary, component.kind);
            if (!matches(component.source, sourceLibrary, source)
                || !matches(component.destination, destLibrary, dest)
                || samePath(component.source, component.destination)) {
                return fail(QStringLiteral("Unsafe %1 paths. Expected %2 → %3. Journal records %4 → %5. "
                                           "Check for missing or redirected directories.")
                                .arg(componentKindName(component.kind), source, dest,
                                     component.source, component.destination));
            }
        }
        if (!component.skip && component.kind != ComponentKind::Manifest) {
            if (std::numeric_limits<quint64>::max() - total < component.bytes)
                return fail(QStringLiteral("Journal component sizes overflow"));
            total += component.bytes;
        }
        if (component.kind == ComponentKind::Game)
            gameBytes = component.bytes;
        plan.components.append(component);
    }
    if (!seen.contains(static_cast<int>(ComponentKind::Manifest))
        || !seen.contains(static_cast<int>(ComponentKind::Game)))
        return fail(QStringLiteral("Journal is missing the game or manifest component"));
    QString layoutError;
    if (!MovePlanner::validateComponentPaths(plan, &layoutError))
        return fail(layoutError);
    plan.totalBytes = total;
    if (gameBytes > 0)
        plan.game.sizeOnDisk = gameBytes;
    return plan;
}

bool MoveExecutor::canResume(const QJsonObject &journal, QString *reason)
{
    const auto no = [&](const QString &message) {
        if (reason)
            *reason = message;
        return false;
    };
    if (journal.isEmpty())
        return no(QStringLiteral("Operation journal is empty"));
    const QString opId = journal.value(QStringLiteral("opId")).toString();
    if (!JournalStore::isValidOperationId(opId))
        return no(QStringLiteral("Invalid operation id"));
    if (journal.value(QStringLiteral("state")).toString() == QStringLiteral("done")
        || journal.value(QStringLiteral("state")).toString() == QStringLiteral("done-with-warnings")
        || journal.value(QStringLiteral("state")).toString() == QStringLiteral("rolled-back")) {
        return no(QStringLiteral("Operation is already finished"));
    }
    if (!phaseAllowsResume(journal.value(QStringLiteral("phase")).toString())) {
        if (!QFileInfo::exists(journal.value(QStringLiteral("manifest")).toString()))
            return no(QStringLiteral("The source manifest is missing after commit began. Keep both "
                                     "copies and check the destination manifest before manual cleanup."));
        return no(QStringLiteral("The manifest commit has started. Try rolling back instead of resuming."));
    }

    QString parseError;
    const MovePlan plan = planFromJournal(journal, &parseError);
    if (!parseError.isEmpty())
        return no(parseError);

    const QString backupDir = journal.value(QStringLiteral("backupDir")).toString();
    const QString operationsRoot = canonicalOrAbsolute(JournalStore::operationsDir());
    if (backupDir.isEmpty()
        || !pathIsWithin(canonicalOrAbsolute(backupDir), operationsRoot)
        || canonicalOrAbsolute(backupDir)
            != canonicalOrAbsolute(JournalStore::backupDir(opId))) {
        return no(QStringLiteral("Journal backup directory is missing or unsafe"));
    }
    const QString vdfBackup = joinPath(backupDir, QStringLiteral("libraryfolders.vdf"));
    const QString manifestBackup = joinPath(backupDir, manifestBackupName(plan.game.appId));
    if (!QFileInfo::exists(vdfBackup) || !QFileInfo::exists(manifestBackup))
        return no(QStringLiteral("The original VDF or manifest backup is missing"));
    if (!QFileInfo::exists(plan.game.manifestPath))
        return no(QStringLiteral("The source manifest no longer exists"));
    if (!QFileInfo::exists(plan.sourceLibraryPath) || !QFileInfo::exists(plan.destLibraryPath))
        return no(QStringLiteral("The source or destination library is no longer mounted"));
    if (!QFileInfo::exists(plan.libraryFoldersPath))
        return no(QStringLiteral("The Steam library database no longer exists"));

    const QString steamRoot = QFileInfo(QFileInfo(plan.libraryFoldersPath).absolutePath()).absolutePath();
    const QString allowedLibrary = canonicalOrAbsolute(plan.destLibraryPath);
    const QString allowedRoot = canonicalOrAbsolute(steamRoot);
    const QString allowedPrefixRoot = resolvedCompatDataTarget(plan.destLibraryPath);
    for (const Component &component : plan.components) {
        if (component.skip)
            continue;
        const QString destination = canonicalOrAbsolute(component.destination);
        const bool inDestination = pathIsWithin(destination, allowedLibrary);
        // A shared Proton prefix may intentionally stay at its source path under
        // the Steam root. A moved prefix legitimately lands under the
        // destination library's resolved compatdata target, which can be
        // outside the library itself (shared compatdata symlink). Every other
        // component must live in the destination library; "somewhere under the
        // Steam root" is not specific enough.
        const bool sharedPrefix = component.kind == ComponentKind::Prefix
            && destination == canonicalOrAbsolute(component.source);
        const bool prefixInCompatTarget = component.kind == ComponentKind::Prefix
            && !allowedPrefixRoot.isEmpty() && pathIsWithin(destination, allowedPrefixRoot);
        if (!inDestination
            && !(sharedPrefix && pathIsWithin(destination, allowedRoot))
            && !prefixInCompatTarget) {
            return no(QStringLiteral("A journal destination escapes the destination library"));
        }
        if (journal.value(QStringLiteral("version")).toInt() != 1
            && pathExistsNoFollow(component.destination) && !ownsDestination(journal, component, reason))
            return false;
        if (component.kind == ComponentKind::Manifest && QFileInfo::exists(component.destination))
            return no(QStringLiteral("The destination manifest already exists; roll back instead"));
    }

    const auto backupVdf = fsutil::readFile(vdfBackup, 32 * 1024 * 1024);
    const auto backupManifest = fsutil::readFile(manifestBackup, 8 * 1024 * 1024);
    if (!backupVdf || !backupManifest)
        return no(QStringLiteral("The original VDF or manifest backup cannot be read"));
    const auto currentVdf = fsutil::readFile(plan.libraryFoldersPath, 32 * 1024 * 1024);
    const auto currentManifest = fsutil::readFile(plan.game.manifestPath, 8 * 1024 * 1024);
    if (!currentVdf || !currentManifest)
        return no(QStringLiteral("The current library database or manifest cannot be read"));
    if (*backupVdf != *currentVdf)
        return no(QStringLiteral("libraryfolders.vdf changed since the operation started"));
    if (*backupManifest != *currentManifest)
        return no(QStringLiteral("The source manifest changed since the operation started"));
    return true;
}

MoveResult MoveExecutor::resumeOperation(const QJsonObject &journal, const MountTable &mounts,
                                         const ProgressFn &progress, const CancelFn &cancelled,
                                         const PauseFn &paused)
{
    MoveResult result;
    QString error;
    if (!canResume(journal, &error)) {
        result.error = error;
        return result;
    }
    MovePlan plan = planFromJournal(journal, &error);
    if (!error.isEmpty()) {
        result.error = error;
        return result;
    }
    const QString backupDir = journal.value(QStringLiteral("backupDir")).toString();
    const QString vdfBackup = joinPath(backupDir, QStringLiteral("libraryfolders.vdf"));
    const QString manifestBackup = joinPath(backupDir, manifestBackupName(plan.game.appId));
    const auto vdfData = fsutil::readFile(vdfBackup, 32 * 1024 * 1024, &error);
    if (!vdfData) {
        result.error = error;
        return result;
    }
    const auto manifestData = fsutil::readFile(manifestBackup, 8 * 1024 * 1024, &error);
    if (!manifestData) {
        result.error = error;
        return result;
    }
    plan.snapshot.vdfHash = QCryptographicHash::hash(*vdfData, QCryptographicHash::Sha256);
    plan.snapshot.manifestHash = QCryptographicHash::hash(*manifestData, QCryptographicHash::Sha256);
    QFileInfo manifestInfo(plan.game.manifestPath);
    plan.snapshot.manifestSize = manifestInfo.size();
    plan.snapshot.manifestMtime = manifestInfo.lastModified().toSecsSinceEpoch();
    struct stat st {};
    if (::stat(QFile::encodeName(plan.sourceLibraryPath).constData(), &st) == 0)
        plan.snapshot.sourceDevice = static_cast<quint64>(st.st_dev);
    if (::stat(QFile::encodeName(plan.destLibraryPath).constData(), &st) == 0)
        plan.snapshot.destinationDevice = static_cast<quint64>(st.st_dev);
    return execute(plan, mounts, progress, cancelled, paused, journal);
}

QList<QJsonObject> MoveExecutor::unfinishedOperations()
{
    QList<QJsonObject> result;
    for (const QJsonObject &journal : JournalStore::listOperations()) {
        const QString state = journal.value(QStringLiteral("state")).toString();
        if (state == QStringLiteral("done")
            || state == QStringLiteral("done-with-warnings")
            || state == QStringLiteral("rolled-back"))
            continue;
        result.append(journal);
    }
    return result;
}

bool MoveExecutor::rollbackOperation(const QJsonObject &journal, QString *error, const CancelFn &cancel)
{
    if (::geteuid() == 0) {
        if (error)
            *error = QStringLiteral("Refusing to roll back as root");
        return false;
    }

    const QString opId = journal.value(QStringLiteral("opId")).toString();
    if (!JournalStore::isValidOperationId(opId)) {
        if (error)
            *error = QStringLiteral("Refusing rollback: invalid operation id in journal");
        return false;
    }

    const QString vdf = journal.value(QStringLiteral("vdf")).toString();
    const QString destinationLibrary = journal.value(QStringLiteral("destinationLibrary")).toString();
    if (destinationLibrary.isEmpty() || !QDir::isAbsolutePath(destinationLibrary)
        || vdf.isEmpty() || !QDir::isAbsolutePath(vdf)
        || QFileInfo(vdf).fileName() != QStringLiteral("libraryfolders.vdf")) {
        if (error)
            *error = QStringLiteral("Refusing rollback: malformed journal paths");
        return false;
    }
    const QString allowedLibrary = canonicalOrAbsolute(destinationLibrary);
    if (allowedLibrary.isEmpty()) {
        if (error)
            *error = QStringLiteral("Refusing rollback: cannot resolve journal paths");
        return false;
    }

    // Destinations must stay inside the destination library. The only
    // exception is a Proton prefix, which may live under the destination
    // library's resolved compatdata target (shared compatdata symlink). Paths
    // merely "under the Steam root" are not specific enough: a crafted journal
    // must not be able to make rollback delete e.g. <root>/steamapps.
    const QString allowedPrefixRoot = resolvedCompatDataTarget(destinationLibrary);
    const auto allowedPath = [&](const QString &path, bool isPrefix) {
        if (path.isEmpty())
            return false;
        const QString canonical = canonicalOrAbsolute(path);
        if (pathIsWithin(canonical, allowedLibrary))
            return true;
        return isPrefix && !allowedPrefixRoot.isEmpty()
            && pathIsWithin(canonical, allowedPrefixRoot);
    };

    QStringList prefixes;
    QStringList gameDirs;
    const QJsonArray components = journal.value(QStringLiteral("components")).toArray();
    for (const QJsonValue &value : components) {
        const QJsonObject component = value.toObject();
        const int kind = component.value(QStringLiteral("kind")).toInt();
        const QString source = component.value(QStringLiteral("source")).toString();
        const QString destination = component.value(QStringLiteral("destination")).toString();
        // A non-skipped component whose destination is also its source (e.g. a
        // shared Proton prefix in a crafted or malformed journal) must never be
        // removed: rollback only ever deletes destination copies. Skipped
        // components are never removed, so they are exempt (a shared prefix
        // legitimately has source == destination with skip = true).
        if (!component.value(QStringLiteral("skip")).toBool()
            && !source.isEmpty() && !destination.isEmpty()
            && canonicalOrAbsolute(source) == canonicalOrAbsolute(destination)) {
            if (error)
                *error = QStringLiteral("Refusing rollback: journal component destination is also its source: %1")
                             .arg(destination);
            return false;
        }
        if (!destination.isEmpty()
            && !allowedPath(destination, kind == static_cast<int>(ComponentKind::Prefix))) {
            if (error)
                *error = QStringLiteral("Refusing rollback: journal path escapes the destination library/compatdata");
            return false;
        }
        if (kind == static_cast<int>(ComponentKind::Prefix)) {
            if (!source.isEmpty())
                prefixes.append(source);
            if (!destination.isEmpty())
                prefixes.append(destination);
        } else if (kind == static_cast<int>(ComponentKind::Game)) {
            if (!source.isEmpty())
                gameDirs.append(source);
            if (!destination.isEmpty())
                gameDirs.append(destination);
        }
    }

    const ProcessUsage usage = inspectProcesses(prefixes, gameDirs);
    if (usage.steamRunning) {
        if (error)
            *error = QStringLiteral("Close Steam before rolling back an operation");
        return false;
    }
    if (usage.prefixInUse || usage.gameInUse) {
        if (error)
            *error = QStringLiteral("Close the running game/Proton processes before rolling back");
        return false;
    }

    // Rollback is allowed exactly while the source manifest still exists; the
    // phase alone is not a safe guard, because a crash between the VDF commit
    // and the manifest removal leaves phase "Removing source manifest" with the
    // source manifest still on disk (docs/SAFETY.md: roll back if the source
    // manifest still exists). The existence check below is the real guard.
    const QString phase = journal.value(QStringLiteral("phase")).toString();
    if (phase == phaseName(Phase::RemovingSourcePayload) || phase == phaseName(Phase::Done)) {
        if (error)
            *error = QStringLiteral("The source manifest was already removed; automatic rollback is not safe.");
        return false;
    }

    const QString sourceManifest = journal.value(QStringLiteral("manifest")).toString();
    if (!QFileInfo::exists(sourceManifest)) {
        if (error)
            *error = QStringLiteral("The source manifest no longer exists; cannot roll back safely.");
        return false;
    }

    const QString backup = journal.value(QStringLiteral("backupDir")).toString();
    const QString operationsRoot = canonicalOrAbsolute(JournalStore::operationsDir());
    if (backup.isEmpty() || backup != JournalStore::backupDir(opId)
        || !pathIsWithin(canonicalOrAbsolute(backup), operationsRoot)) {
        if (error)
            *error = QStringLiteral("Refusing rollback: journal backup path escapes the state directory");
        return false;
    }
    const QString vdfBackup = joinPath(backup, QStringLiteral("libraryfolders.vdf"));

    // Restore the library database first. If this fails, leave all destination
    // data untouched: Steam must still recognize the source library.
    if (!QFileInfo::exists(vdfBackup)) {
        if (error)
            *error = QStringLiteral("Refusing rollback: the libraryfolders.vdf backup is missing");
        return false;
    }
    const auto data = fsutil::readFile(vdfBackup, 32 * 1024 * 1024, error);
    if (!data)
        return false;
    QString parseError;
    const MovePlan plan = planFromJournal(journal, &parseError);
    if (!parseError.isEmpty()) {
        if (error)
            *error = parseError;
        return false;
    }
    QHash<QString, QString> approved;
    for (const Component &component : plan.components) {
        if (component.skip || !pathExistsNoFollow(component.destination))
            continue;
        const auto id = destinationId(component.destination);
        if (!safeToDiscard(journal, component, error, cancel))
            return false;
        approved.insert(component.destination, id);
    }
    // Cancellation is safe only before metadata changes or destination removal.
    if (cancel && cancel()) {
        if (error)
            *error = QStringLiteral("Rollback cancelled before any files were changed.");
        return false;
    }
    // A scan can take minutes. Read live metadata only after it finishes.
    const auto afterScan = inspectProcesses(prefixes, gameDirs);
    if (afterScan.steamRunning || afterScan.prefixInUse || afterScan.gameInUse) {
        if (error)
            *error = QStringLiteral("Steam or a game started during rollback checks. Close it and retry.");
        return false;
    }
    const auto current = fsutil::readFile(vdf, 32 * 1024 * 1024, error);
    if (!current)
        return false;
    const auto originalManifest = fsutil::readFile(
        joinPath(backup, manifestBackupName(plan.game.appId)), 8 * 1024 * 1024, error);
    if (!originalManifest)
        return false;
    const auto liveManifest = fsutil::readFile(sourceManifest, 8 * 1024 * 1024, error);
    const Component *manifest = plan.findComponent(ComponentKind::Manifest);
    if (!liveManifest)
        return false;
    if (*liveManifest != *originalManifest || (pathExistsNoFollow(manifest->destination)
        && fsutil::readFile(manifest->destination, 8 * 1024 * 1024) != originalManifest)) {
        if (error)
            *error = QStringLiteral("Refusing rollback because a game manifest changed: %1")
                         .arg(*liveManifest != *originalManifest ? sourceManifest : manifest->destination);
        return false;
    }
    if (*current != *data) {
        // Replay the single planned edit in memory. Restoring an older snapshot
        // over unrelated Steam changes would lose other games' registrations.
        LibraryFoldersFile expected;
        if ((phase != phaseName(Phase::UpdatingVdf) && phase != phaseName(Phase::RemovingSourceManifest))
            || !expected.load(vdfBackup)
            || !expected.moveApp(plan.game.appId, plan.sourceLibraryPath, plan.destLibraryPath,
                                 plan.game.sizeOnDisk)
            || expected.raw() != *current) {
            if (error)
                *error = QStringLiteral("Refusing rollback because libraryfolders.vdf changed independently");
            return false;
        }
        if (!fsutil::writeFileAtomic(vdf, *data, 0644, error))
            return false;
    }

    // A retry may find the manifest already unlinked after a failed sync.
    const QString destinationManifest = manifest->destination;
    if (!destinationManifest.isEmpty() && pathExistsNoFollow(destinationManifest)
        && (!approved.contains(destinationManifest)
            || approved.value(destinationManifest) != destinationId(destinationManifest)
            || !QFile::remove(destinationManifest))) {
        if (error)
            *error = QStringLiteral("Cannot remove the destination manifest");
        return false;
    }

    if (!fsutil::fsyncDir(QFileInfo(destinationManifest).absolutePath(), error))
        return false;

    QStringList failures;
    for (const Component &component : plan.components) {
        if (component.skip || component.kind == ComponentKind::Manifest)
            continue;
        if (!pathExistsNoFollow(component.destination))
            continue;
        if (!approved.contains(component.destination)
            || approved.value(component.destination) != destinationId(component.destination)) {
            failures.append(QStringLiteral("Destination changed: %1").arg(component.destination));
            continue;
        }
        QString removeError;
        if (!fsutil::removeTree(component.destination, &removeError))
            failures.append(removeError);
    }

    if (!failures.isEmpty()) {
        if (error)
            *error = QStringLiteral("Rollback incomplete: %1").arg(failures.join(QStringLiteral("; ")));
        return false;
    }

    QJsonObject updated = journal;
    updated.insert(QStringLiteral("state"), QStringLiteral("rolled-back"));
    updated.insert(QStringLiteral("updatedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    QString writeError;
    if (!JournalStore::writeObject(JournalStore::journalPath(opId), updated, &writeError)) {
        if (error)
            *error = writeError;
        return false;
    }
    if (error)
        error->clear();
    return true;
}
} // namespace slm
