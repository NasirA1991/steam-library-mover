// SPDX-License-Identifier: GPL-3.0-or-later
#include "doctor.h"

#include "fileops.h"
#include "library.h"
#include "mountinfo.h"
#include "process_check.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <cerrno>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace slm {

namespace {

QString errnoString()
{
    return QString::fromLocal8Bit(::strerror(errno));
}

QString joinPath(const QString &base, const QString &name)
{
    if (base.endsWith(QLatin1Char('/')))
        return base + name;
    return base + QLatin1Char('/') + name;
}

bool isDirectoryNoFollow(const QString &path)
{
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0)
        return false;
    return S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode);
}

// Resolve symlinks along the deepest existing ancestor so missing descendants
// under a symlinked directory are validated against the real target mount.
QString resolveTargetPath(const QString &path, QString *existingAncestor, QString *error)
{
    if (path.isEmpty()) {
        if (error)
            *error = QStringLiteral("No compatdata target was selected");
        return {};
    }
    QString current = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    QStringList tail;
    for (;;) {
        struct stat st {};
        const QByteArray encoded = QFile::encodeName(current);
        if (::lstat(encoded.constData(), &st) == 0) {
            const QFileInfo info(current);
            const QString canonical = info.canonicalFilePath();
            if (canonical.isEmpty()) {
                if (error) {
                    *error = QStringLiteral("The compatdata target path contains a broken or "
                                            "unresolvable symlink: %1")
                                 .arg(current);
                }
                return {};
            }
            if (!info.isDir()) {
                if (error) {
                    *error = tail.isEmpty()
                        ? QStringLiteral("The compatdata target %1 exists and is not a directory")
                              .arg(canonical)
                        : QStringLiteral("The compatdata target ancestor %1 is not a directory")
                              .arg(canonical);
                }
                return {};
            }
            if (existingAncestor)
                *existingAncestor = canonical;
            QString resolved = canonical;
            for (int i = tail.size() - 1; i >= 0; --i)
                resolved = joinPath(resolved, tail.at(i));
            return QDir::cleanPath(resolved);
        }
        if (errno != ENOENT) {
            if (error) {
                *error = QStringLiteral("Cannot inspect compatdata target %1: %2")
                             .arg(current, errnoString());
            }
            return {};
        }
        const QFileInfo info(current);
        const QString parent = QDir::cleanPath(info.absolutePath());
        if (parent == current) {
            if (existingAncestor)
                *existingAncestor = current;
            return current;
        }
        tail.append(info.fileName());
        current = parent;
    }
}

bool validateTargetMount(const MountInfo &mount, const QString &resolvedTarget, QString *error)
{
    if (mount.mountPoint.isEmpty()) {
        if (error) {
            *error = QStringLiteral("Cannot determine the filesystem for compatdata target %1")
                         .arg(resolvedTarget);
        }
        return false;
    }
    if (mount.isWindowsCompatible()) {
        if (error) {
            *error = QStringLiteral("The compatdata target must be on a Linux filesystem, not %1")
                         .arg(mount.fsType);
        }
        return false;
    }
    if (mount.isNetwork()) {
        if (error) {
            *error = QStringLiteral("The compatdata target cannot be on a network filesystem (%1)")
                         .arg(mount.fsType);
        }
        return false;
    }
    if (mount.readOnly) {
        if (error) {
            *error = QStringLiteral("The compatdata target filesystem is mounted read-only (%1)")
                         .arg(mount.mountPoint);
        }
        return false;
    }
    if (mount.isVolatile()) {
        if (error) {
            *error = QStringLiteral("The compatdata target cannot be on a volatile or overlay "
                                    "filesystem (%1)")
                         .arg(mount.fsType);
        }
        return false;
    }
    if (!mount.isPosix()) {
        if (error) {
            *error = QStringLiteral("The compatdata target must be on a recognized local Linux "
                                    "filesystem, not %1")
                         .arg(mount.fsType);
        }
        return false;
    }
    return true;
}

// Inspect directory entries directly so hidden files, broken symlinks, FIFOs,
// and unreadable directories are never misclassified as empty.
bool directoryIsEmpty(const QString &path, bool *empty, QString *error)
{
    DIR *dir = ::opendir(QFile::encodeName(path).constData());
    if (!dir) {
        if (error)
            *error = QStringLiteral("Cannot inspect directory %1: %2").arg(path, errnoString());
        return false;
    }
    bool found = false;
    for (;;) {
        errno = 0;
        const dirent *entry = ::readdir(dir);
        if (!entry) {
            if (errno != 0) {
                const QString reason = errnoString();
                ::closedir(dir);
                if (error)
                    *error = QStringLiteral("Cannot read directory %1: %2").arg(path, reason);
                return false;
            }
            break;
        }
        const QByteArray name(entry->d_name);
        if (name == "." || name == "..")
            continue;
        found = true;
        break;
    }
    ::closedir(dir);
    *empty = !found;
    return true;
}

bool replaceSymlinkAtomic(const QString &compatPath, const QString &target, QString *error)
{
    struct stat st {};
    if (::lstat(QFile::encodeName(compatPath).constData(), &st) != 0 || !S_ISLNK(st.st_mode)) {
        if (error) {
            *error = QStringLiteral("compatdata at %1 changed and is no longer a symlink; "
                                    "existing entry preserved")
                         .arg(compatPath);
        }
        return false;
    }
    const QString parent = QFileInfo(compatPath).absolutePath();
    const QString tempLink =
        joinPath(parent, QStringLiteral(".slm-compatdata-") + fsutil::uniqueSuffix());
    const QByteArray tempEncoded = QFile::encodeName(tempLink);
    const QByteArray targetEncoded = QFile::encodeName(target);
    const QByteArray compatEncoded = QFile::encodeName(compatPath);
    if (::symlink(targetEncoded.constData(), tempEncoded.constData()) != 0) {
        if (error) {
            *error = QStringLiteral("Cannot create replacement symlink for %1 -> %2: %3")
                         .arg(compatPath, target, errnoString());
        }
        return false;
    }
    if (::rename(tempEncoded.constData(), compatEncoded.constData()) != 0) {
        const QString reason = errnoString();
        ::unlink(tempEncoded.constData());
        if (error) {
            *error = QStringLiteral("Cannot replace symlink %1 -> %2: %3")
                         .arg(compatPath, target, reason);
        }
        return false;
    }
    return fsutil::fsyncDir(parent, error);
}

} // namespace

QVector<Issue> NtfsDoctor::inspect(const SteamScan &scan)
{
    QVector<Issue> issues;
    for (const Library &library : scan.libraries) {
        if (!library.mount.isWindowsCompatible())
            continue;
        if (library.compatdata.state == CompatDataState::Missing) {
            issues.append({Severity::Warning, QStringLiteral("doctor-compatdata-missing"),
                           QStringLiteral("%1 has no compatdata symlink").arg(library.rawPath),
                           QStringLiteral("Proton prefixes created inside this library may hit NTFS "
                                          "filename errors. Fix with the NTFS Doctor.")});
        } else if (library.compatdata.state == CompatDataState::BrokenSymlink) {
            issues.append({Severity::Blocker, QStringLiteral("doctor-compatdata-broken"),
                           QStringLiteral("%1 has a broken compatdata symlink").arg(library.rawPath),
                           library.compatdata.error});
        } else if (library.compatdata.state == CompatDataState::Directory) {
            issues.append({Severity::Warning, QStringLiteral("doctor-compatdata-real"),
                           QStringLiteral("%1 stores compatdata on a Windows filesystem").arg(library.rawPath),
                           QStringLiteral("Move the existing prefixes to a Linux filesystem and replace "
                                          "the directory with a symlink; the Doctor does not migrate "
                                          "non-empty prefix directories automatically.")});
        } else if (library.compatdata.targetOnWindowsFs) {
            issues.append({Severity::Warning, QStringLiteral("doctor-compatdata-target"),
                           QStringLiteral("%1 compatdata points to a Windows filesystem").arg(library.rawPath),
                           library.compatdata.target});
        }
        if (!library.mount.hasOption(QStringLiteral("permissions"))
            && !library.mount.hasOption(QStringLiteral("showexec"))) {
            issues.append({Severity::Warning, QStringLiteral("doctor-exec-bits"),
                           QStringLiteral("%1 does not preserve executable bits").arg(library.rawPath),
                           QStringLiteral("Fine for most Proton games; native Linux games may not launch.")});
        }
        if (!library.writeAccess) {
            issues.append({Severity::Warning, QStringLiteral("doctor-not-writable"),
                           QStringLiteral("%1 is not writable").arg(library.rawPath),
                           QStringLiteral("Check mount uid/gid/umask before moving games.")});
        }
    }
    return issues;
}

QString NtfsDoctor::defaultCompatDataTarget(const SteamScan &scan)
{
    // Prefer the Steam root library's compatdata, which is where most setups
    // already keep their shared prefixes.
    for (const Library &library : scan.libraries) {
        if (library.path == scan.root.path && library.compatdata.state != CompatDataState::Missing
            && !library.compatdata.targetOnWindowsFs) {
            return library.compatdata.state == CompatDataState::Symlink
                ? library.compatdata.target
                : library.compatdata.path;
        }
    }
    for (const Library &library : scan.libraries) {
        if (!library.mount.isWindowsCompatible()
            && library.compatdata.state != CompatDataState::Missing) {
            return library.compatdata.state == CompatDataState::Symlink
                ? library.compatdata.target
                : library.compatdata.path;
        }
    }
    return scan.root.path + QStringLiteral("/steamapps/compatdata");
}

bool NtfsDoctor::fixCompatData(const Library &library, const QString &targetPath,
                               const MountTable &mounts, bool apply, QString *error)
{
    if (::geteuid() == 0) {
        if (error)
            *error = QStringLiteral("Refusing to modify Steam data as root; run as the library owner.");
        return false;
    }
    const QString steamappsPath = library.steamappsPath();
    if (!isDirectoryNoFollow(steamappsPath)) {
        if (error) {
            *error = QStringLiteral("Library steamapps directory is missing or is a symlink: %1")
                         .arg(steamappsPath);
        }
        return false;
    }

    const QString compatPath = library.compatdataPath();
    const QString target = QDir::cleanPath(targetPath);
    if (targetPath.isEmpty()) {
        if (error)
            *error = QStringLiteral("No compatdata target was selected");
        return false;
    }
    // Compare the literal paths first. Resolving symlinks follows the
    // compatdata symlink, which would make a valid "same target" request look
    // like "the target is the compatdata path itself".
    if (pathIsWithin(target, compatPath)) {
        if (error)
            *error = QStringLiteral("Choose a target outside the current compatdata directory");
        return false;
    }

    QString existingAncestor;
    QString resolveError;
    const QString resolvedTarget = resolveTargetPath(target, &existingAncestor, &resolveError);
    if (resolvedTarget.isEmpty()) {
        if (error)
            *error = resolveError;
        return false;
    }

    // Re-inspect the live compatdata state on disk rather than trusting stale
    // scan metadata from an earlier scan.
    const CompatDataInfo currentCompat = inspectCompatData(library, mounts);
    if (!currentCompat.error.isEmpty()
        && currentCompat.state != CompatDataState::BrokenSymlink) {
        if (error)
            *error = currentCompat.error;
        return false;
    }

    QStringList activePrefixes;
    if (!currentCompat.target.isEmpty())
        activePrefixes.append(currentCompat.target);
    activePrefixes.append(compatPath);
    activePrefixes.append(resolvedTarget);
    activePrefixes.removeDuplicates();
    const ProcessUsage usage = inspectProcesses(activePrefixes, {});
    if (usage.steamRunning) {
        if (error)
            *error = QStringLiteral("Quit Steam before changing the library configuration");
        return false;
    }
    if (usage.prefixInUse) {
        if (error) {
            *error = QStringLiteral("Close running Proton/Wine processes using compatdata before "
                                    "changing the library configuration (%1)")
                         .arg(usage.prefixUsers.join(QStringLiteral(", ")));
        }
        return false;
    }

    if (pathIsWithin(resolvedTarget, compatPath)
        || (currentCompat.state == CompatDataState::Symlink
            && resolvedTarget != currentCompat.target
            && pathIsWithin(resolvedTarget, currentCompat.target))) {
        if (error)
            *error = QStringLiteral("Choose a target outside the current compatdata directory");
        return false;
    }

    const MountInfo targetMount = mounts.forPath(resolvedTarget);
    QString mountError;
    if (!validateTargetMount(targetMount, resolvedTarget, &mountError)) {
        if (error)
            *error = mountError;
        return false;
    }

    if (!existingAncestor.isEmpty()
        && ::access(QFile::encodeName(existingAncestor).constData(), W_OK | X_OK) != 0) {
        if (error) {
            *error = QStringLiteral("The compatdata target is not writable: %1 (%2)")
                         .arg(existingAncestor, errnoString());
        }
        return false;
    }

    if (currentCompat.state == CompatDataState::Symlink
        && canonicalOrAbsolute(currentCompat.target) == resolvedTarget) {
        // Already pointing at this validated Linux target. Recreating the link
        // would only add risk.
        if (error)
            error->clear();
        return true;
    }

    const bool directory = currentCompat.state == CompatDataState::Directory;
    if (directory || currentCompat.state == CompatDataState::Symlink) {
        const QString old = directory ? compatPath : currentCompat.target;
        bool empty = false;
        if (!directoryIsEmpty(old, &empty, error))
            return false;
        if (!empty) {
            if (error)
                *error = QStringLiteral("Refusing to replace non-empty compatdata at %1. "
                                        "Move its prefixes manually first.").arg(old);
            return false;
        }
    }

    if (error)
        error->clear();
    if (!apply)
        return true;
    if (!fsutil::ensureDir(resolvedTarget, error))
        return false;
    if (QFileInfo(resolvedTarget).canonicalFilePath() != resolvedTarget) {
        if (error)
            *error = QStringLiteral("The compatdata target changed while preparing the link.");
        return false;
    }
    const auto live = inspectCompatData(library, mounts);
    if (live.state != currentCompat.state || live.linkTarget != currentCompat.linkTarget
        || live.target != currentCompat.target || live.error != currentCompat.error) {
        if (error)
            *error = QStringLiteral("The compatdata entry changed. Rescan the library and retry.");
        return false;
    }

    if (live.state == CompatDataState::Symlink || live.state == CompatDataState::BrokenSymlink)
        return replaceSymlinkAtomic(compatPath, resolvedTarget, error);

    const auto name = QFile::encodeName(compatPath);
    const auto linkTarget = QFile::encodeName(resolvedTarget);
    if (directory) {
        // Swap the link and the empty directory in one step. If the driver
        // cannot exchange names, keep the original directory intact.
        const auto staged = QFile::encodeName(joinPath(steamappsPath,
            QStringLiteral(".slm-compatdata-") + fsutil::uniqueSuffix()));
        if (::symlink(linkTarget.constData(), staged.constData()) != 0) {
            if (error)
                *error = QStringLiteral("Cannot stage compatdata link: %1").arg(errnoString());
            return false;
        }
        if (::renameat2(AT_FDCWD, staged.constData(), AT_FDCWD, name.constData(),
                        RENAME_EXCHANGE) != 0) {
            const auto reason = errnoString();
            ::unlink(staged.constData());
            if (error)
                *error = QStringLiteral("Cannot atomically replace empty compatdata directory: %1. "
                                        "The original directory was kept.").arg(reason);
            return false;
        }
        if (::rmdir(staged.constData()) != 0) {
            const auto reason = errnoString();
            if (::renameat2(AT_FDCWD, staged.constData(), AT_FDCWD, name.constData(),
                            RENAME_EXCHANGE) == 0) {
                ::unlink(staged.constData());
                if (error)
                    *error = QStringLiteral("Restored original compatdata directory: %1").arg(reason);
            } else if (error) {
                *error = QStringLiteral("Could not restore compatdata. Check the original at %1.")
                             .arg(QFile::decodeName(staged));
            }
            return false;
        }
    } else if (::symlink(linkTarget.constData(), name.constData()) != 0) {
        if (error)
            *error = QStringLiteral("Cannot create symlink %1: %2").arg(compatPath, errnoString());
        return false;
    }
    return fsutil::fsyncDir(steamappsPath, error);
}

} // namespace slm
