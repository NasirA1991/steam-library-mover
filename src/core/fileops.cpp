// SPDX-License-Identifier: GPL-3.0-or-later
#include "fileops.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QUuid>

#include <cerrno>
#include <cstring>
#include <functional>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace slm::fsutil {

namespace {

QString errnoString(int err)
{
    return QString::fromLocal8Bit(::strerror(err));
}

QString errnoString()
{
    return errnoString(errno);
}

bool writePrivateFileAtomic(const QString &path, const QByteArray &data, mode_t mode,
                            QString *error)
{
    const QString parentDir = QFileInfo(path).absolutePath();
    const QByteArray encodedPath = QFile::encodeName(path);

    QString tempPath;
    QByteArray encodedTemp;
    int fd = -1;
    for (int attempt = 0; attempt < 16; ++attempt) {
        tempPath = parentDir + QStringLiteral("/.slm-tmp-") + uniqueSuffix();
        encodedTemp = QFile::encodeName(tempPath);
        fd = ::open(encodedTemp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    if (fd < 0) {
        if (error)
            *error = QStringLiteral("Cannot open %1 for writing: %2").arg(path, errnoString());
        return false;
    }

    auto cleanup = [&] {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        ::unlink(encodedTemp.constData());
    };

    if (::fchmod(fd, mode) != 0) {
        const int savedErrno = errno;
        cleanup();
        if (error) {
            *error = QStringLiteral("Cannot set private permissions on %1: %2")
                         .arg(path, errnoString(savedErrno));
        }
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        const int savedErrno = errno;
        cleanup();
        if (error) {
            *error = QStringLiteral("Cannot confirm private permissions on %1: %2")
                         .arg(path, errnoString(savedErrno));
        }
        return false;
    }
    if ((st.st_mode & 0777) != mode) {
        cleanup();
        if (error) {
            *error = QStringLiteral("Filesystem did not enforce private permissions on %1")
                         .arg(path);
        }
        return false;
    }

    qsizetype written = 0;
    while (written < data.size()) {
        const ssize_t rc = ::write(fd, data.constData() + written,
                                   static_cast<size_t>(data.size() - written));
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            const int savedErrno = errno;
            cleanup();
            if (error)
                *error = QStringLiteral("Cannot write %1: %2").arg(path, errnoString(savedErrno));
            return false;
        }
        written += rc;
    }

    errno = 0;
    if (::fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP) {
        const int savedErrno = errno;
        cleanup();
        if (error)
            *error = QStringLiteral("Cannot sync %1: %2").arg(path, errnoString(savedErrno));
        return false;
    }

    const int closeRc = ::close(fd);
    const int closeErrno = errno;
    fd = -1;
    if (closeRc != 0) {
        ::unlink(encodedTemp.constData());
        if (error)
            *error = QStringLiteral("Cannot close %1: %2").arg(path, errnoString(closeErrno));
        return false;
    }

    if (::rename(encodedTemp.constData(), encodedPath.constData()) != 0) {
        const int savedErrno = errno;
        ::unlink(encodedTemp.constData());
        if (error)
            *error = QStringLiteral("Cannot commit %1: %2").arg(path, errnoString(savedErrno));
        return false;
    }

    struct stat finalSt {};
    if (::lstat(encodedPath.constData(), &finalSt) != 0 || (finalSt.st_mode & 0077) != 0) {
        if (error) {
            *error = QStringLiteral("Filesystem did not preserve private permissions on %1")
                         .arg(path);
        }
        return false;
    }

    return fsyncDir(parentDir, error);
}

} // namespace

bool writeFileAtomic(const QString &path, const QByteArray &data, int mode, QString *error)
{
    if (mode >= 0 && (mode & 0077) == 0)
        return writePrivateFileAtomic(path, data, static_cast<mode_t>(mode & 0777), error);

    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("Cannot open %1 for writing: %2").arg(path, file.errorString());
        return false;
    }
    if (file.write(data) != data.size()) {
        if (error)
            *error = QStringLiteral("Cannot write %1: %2").arg(path, file.errorString());
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        if (error)
            *error = QStringLiteral("Cannot commit %1: %2").arg(path, file.errorString());
        return false;
    }
    if (mode >= 0) {
        // Non-private Steam metadata modes are best-effort: NTFS/FUSE
        // destinations may not support chmod.
        ::chmod(QFile::encodeName(path).constData(), static_cast<mode_t>(mode));
    }
    return fsyncDir(QFileInfo(path).absolutePath(), error);
}

bool fsyncDir(const QString &dir, QString *error)
{
    const QByteArray encoded = QFile::encodeName(dir);
    const int fd = ::open(encoded.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        if (error)
            *error = QStringLiteral("Cannot open directory %1: %2").arg(dir, errnoString());
        return false;
    }
    errno = 0;
    const int rc = ::fsync(fd);
    const int savedErrno = errno;
    ::close(fd);
    if (rc != 0 && savedErrno != EINVAL && savedErrno != ENOTSUP) {
        if (error) {
            *error = QStringLiteral("Cannot fsync directory %1: %2")
                         .arg(dir, errnoString(savedErrno));
        }
        return false;
    }
    return true;
}

bool syncFilesystem(const QString &path, QString *error)
{
    const QByteArray encoded = QFile::encodeName(path);
    const int fd = ::open(encoded.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        if (error)
            *error = QStringLiteral("Cannot open %1 for sync: %2").arg(path, errnoString());
        return false;
    }
    errno = 0;
    const int rc = ::syncfs(fd);
    const int savedErrno = errno;
    ::close(fd);
    if (rc == 0)
        return true;
    if (savedErrno == EINVAL || savedErrno == ENOSYS || savedErrno == ENOTSUP) {
        ::sync();
        return true;
    }
    if (error)
        *error = QStringLiteral("Cannot sync filesystem containing %1: %2")
                     .arg(path, QString::fromLocal8Bit(::strerror(savedErrno)));
    return false;
}

bool ensureDir(const QString &path, QString *error)
{
    if (path.isEmpty()) {
        if (error)
            *error = QStringLiteral("Empty directory path");
        return false;
    }
    const QFileInfo info(path);
    if (info.exists()) {
        if (info.isDir())
            return true;
        if (error)
            *error = QStringLiteral("%1 exists but is not a directory").arg(path);
        return false;
    }
    if (!QDir().mkpath(path)) {
        if (error)
            *error = QStringLiteral("Cannot create directory %1").arg(path);
        return false;
    }
    return true;
}

namespace {

bool isUserOwned(const struct stat &st)
{
    return st.st_uid == ::geteuid();
}

bool makeOwnedDirAccessible(int dirFd, const struct stat &st, bool *modeChanged, mode_t *origMode)
{
    if (*modeChanged || !isUserOwned(st))
        return false;
    const mode_t current = st.st_mode & 07777;
    const mode_t desired = current | S_IRUSR | S_IWUSR | S_IXUSR;
    if (desired == current)
        return false;
    if (::fchmod(dirFd, desired) != 0)
        return false;
    *origMode = current;
    *modeChanged = true;
    return true;
}

bool unlinkAtPath(int parentFd, const QByteArray &name, const QString &display,
                  const std::function<bool()> &ensureWritable, QString *error)
{
    if (::unlinkat(parentFd, name.constData(), 0) == 0 || errno == ENOENT)
        return true;
    int savedErrno = errno;
    if (savedErrno == EACCES && ensureWritable && ensureWritable()) {
        if (::unlinkat(parentFd, name.constData(), 0) == 0 || errno == ENOENT)
            return true;
        savedErrno = errno;
    }
    if (error)
        *error = QStringLiteral("Cannot remove %1: %2").arg(display, errnoString(savedErrno));
    return false;
}

bool openOwnedDirectory(int parentFd, const QByteArray &name, dev_t rootDevice, bool isRoot,
                        int *outFd, struct stat *outStat, bool *modeChanged, mode_t *origMode,
                        int *outErrno)
{
    *outFd = -1;
    *modeChanged = false;
    *origMode = 0;

    int fd = ::openat(parentFd, name.constData(),
                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == EACCES) {
        // User-owned directories lacking read permission (e.g. 0000/0100)
        // cannot be opened O_RDONLY. Anchor the directory inode with O_PATH and
        // O_NOFOLLOW so symlinks are never followed, verify ownership and
        // filesystem containment, grant owner rwx, then reopen.
        const int pathFd = ::openat(parentFd, name.constData(),
                                    O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (pathFd >= 0) {
            struct stat pst {};
            if (::fstat(pathFd, &pst) == 0 && S_ISDIR(pst.st_mode)
                && isUserOwned(pst) && (isRoot || pst.st_dev == rootDevice)) {
                const mode_t current = pst.st_mode & 07777;
                const mode_t desired = current | S_IRUSR | S_IWUSR | S_IXUSR;
                if (desired != current) {
                    const QByteArray procFd =
                        QByteArrayLiteral("/proc/self/fd/") + QByteArray::number(pathFd);
                    if (::chmod(procFd.constData(), desired) == 0) {
                        const int reopened = ::openat(parentFd, name.constData(),
                                                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                        struct stat rst {};
                        if (reopened >= 0 && ::fstat(reopened, &rst) == 0
                            && S_ISDIR(rst.st_mode) && rst.st_dev == pst.st_dev
                            && rst.st_ino == pst.st_ino) {
                            ::close(pathFd);
                            *outFd = reopened;
                            *outStat = rst;
                            *origMode = current;
                            *modeChanged = true;
                            return true;
                        }
                        const int savedErrno = errno;
                        if (reopened >= 0)
                            ::close(reopened);
                        (void)::chmod(procFd.constData(), current);
                        ::close(pathFd);
                        if (outErrno)
                            *outErrno = savedErrno ? savedErrno : EACCES;
                        return false;
                    }
                }
            }
            ::close(pathFd);
        }
        if (outErrno)
            *outErrno = EACCES;
        return false;
    }
    if (fd < 0) {
        if (outErrno)
            *outErrno = errno;
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        const int savedErrno = errno;
        ::close(fd);
        if (outErrno)
            *outErrno = savedErrno;
        return false;
    }
    *outFd = fd;
    *outStat = st;
    return true;
}

bool removeDirectoryEntry(int parentFd, const QByteArray &name, const QString &display,
                          dev_t rootDevice, bool isRoot, int depth,
                          const std::function<bool()> &ensureParentWritable, QString *error)
{
    if (depth > 256) {
        if (error)
            *error = QStringLiteral("Directory tree is too deep at %1").arg(display);
        return false;
    }

    int fd = -1;
    struct stat dirSt {};
    bool modeChanged = false;
    mode_t origMode = 0;
    int openErrno = 0;
    if (!openOwnedDirectory(parentFd, name, rootDevice, isRoot, &fd, &dirSt,
                            &modeChanged, &origMode, &openErrno)) {
        if (openErrno == ENOENT)
            return true;
        if (openErrno == ELOOP || openErrno == ENOTDIR) {
            // Symlink or regular file: unlink the entry itself, never its target.
            return unlinkAtPath(parentFd, name, display, ensureParentWritable, error);
        }
        if (error) {
            *error = QStringLiteral("Cannot open directory %1: %2")
                         .arg(display, QString::fromLocal8Bit(::strerror(openErrno)));
        }
        return false;
    }

    if (isRoot) {
        rootDevice = dirSt.st_dev;
    } else if (dirSt.st_dev != rootDevice) {
        if (modeChanged)
            (void)::fchmod(fd, origMode);
        ::close(fd);
        if (error) {
            *error = QStringLiteral("Refusing to remove %1 across a filesystem boundary")
                         .arg(display);
        }
        return false;
    }

    DIR *dir = ::fdopendir(fd);
    if (!dir) {
        const int savedErrno = errno;
        if (modeChanged)
            (void)::fchmod(fd, origMode);
        ::close(fd);
        if (error) {
            *error = QStringLiteral("Cannot open directory %1: %2")
                         .arg(display, QString::fromLocal8Bit(::strerror(savedErrno)));
        }
        return false;
    }
    const int dirFd = ::dirfd(dir);
    const auto ensureSelfWritable = [&]() -> bool {
        return makeOwnedDirAccessible(dirFd, dirSt, &modeChanged, &origMode);
    };

    bool ok = true;
    QString firstError;

    for (;;) {
        errno = 0;
        const dirent *entry = ::readdir(dir);
        if (!entry) {
            if (errno != 0 && ok) {
                ok = false;
                firstError = QStringLiteral("Cannot enumerate directory %1: %2")
                                 .arg(display, errnoString());
            }
            break;
        }
        const QByteArray childName(entry->d_name);
        if (childName == "." || childName == "..")
            continue;
        const QString childDisplay = display + QLatin1Char('/') + QFile::decodeName(childName);
        struct stat st {};
        if (::fstatat(dirFd, childName.constData(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            int savedErrno = errno;
            if (savedErrno == EACCES && ensureSelfWritable()) {
                if (::fstatat(dirFd, childName.constData(), &st, AT_SYMLINK_NOFOLLOW) == 0)
                    savedErrno = 0;
                else
                    savedErrno = errno;
            }
            if (savedErrno == 0) {
                // Retry succeeded after granting owner rwx on this owned directory.
            } else if (savedErrno == ENOENT) {
                continue;
            } else {
                if (ok) {
                    ok = false;
                    firstError = QStringLiteral("Cannot inspect %1: %2")
                                     .arg(childDisplay, errnoString(savedErrno));
                }
                continue;
            }
        }

        if (S_ISDIR(st.st_mode)) {
            if (st.st_dev != rootDevice) {
                if (ok) {
                    ok = false;
                    firstError = QStringLiteral(
                        "Refusing to remove %1 across a filesystem boundary").arg(childDisplay);
                }
                continue;
            }
            if ((dirSt.st_mode & S_IXUSR) == 0)
                ensureSelfWritable();
            QString childError;
            if (!removeDirectoryEntry(dirFd, childName, childDisplay, rootDevice, false, depth + 1,
                                      ensureSelfWritable, ok ? &childError : nullptr)) {
                if (ok)
                    firstError = childError;
                ok = false;
            }
        } else {
            QString unlinkError;
            if (!unlinkAtPath(dirFd, childName, childDisplay, ensureSelfWritable,
                              ok ? &unlinkError : nullptr)) {
                if (ok)
                    firstError = unlinkError;
                ok = false;
            }
        }
    }

    // Keep the original descriptor open until rmdir succeeds. Even if a
    // concurrent rename moves the directory, restore permissions on that inode.
    if (ok && ::unlinkat(parentFd, name.constData(), AT_REMOVEDIR) != 0 && errno != ENOENT) {
        int savedErrno = errno;
        bool removed = false;
        if (savedErrno == EACCES && ensureParentWritable && ensureParentWritable()) {
            removed = (::unlinkat(parentFd, name.constData(), AT_REMOVEDIR) == 0 || errno == ENOENT);
            if (!removed)
                savedErrno = errno;
        }
        if (!removed) {
            ok = false;
            firstError = QStringLiteral("Cannot remove directory %1: %2")
                             .arg(display, errnoString(savedErrno));
        }
    }
    if (!ok && modeChanged && ::fchmod(dirFd, origMode) != 0)
        firstError += QStringLiteral(" Could not restore permissions on %1: %2").arg(display, errnoString());
    ::closedir(dir);
    if (!ok && error)
        *error = firstError;
    return ok;
}

} // namespace

bool removeTree(const QString &path, QString *error)
{
    const QFileInfo info(path);
    const QString base = info.fileName();
    if (path.isEmpty() || base.isEmpty() || base == QLatin1String(".")
        || base == QLatin1String("..")) {
        if (error)
            *error = QStringLiteral("Refusing to remove unsafe path %1").arg(path);
        return false;
    }
    const QString parentPath = info.absolutePath();
    const QByteArray baseName = QFile::encodeName(base);
    const QByteArray parentEncoded = QFile::encodeName(parentPath);

    // Anchor the whole operation at the parent descriptor. Never chmod
    // parentFd: it is outside the owned tree being removed.
    const int parentFd = ::open(parentEncoded.constData(),
                                O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parentFd < 0) {
        if (errno == ENOENT)
            return true;
        if (error)
            *error = QStringLiteral("Cannot open parent of %1: %2").arg(path, errnoString());
        return false;
    }

    struct stat baseSt {};
    if (::fstatat(parentFd, baseName.constData(), &baseSt, AT_SYMLINK_NOFOLLOW) != 0) {
        const int savedErrno = errno;
        ::close(parentFd);
        if (savedErrno == ENOENT)
            return true;
        if (error) {
            *error = QStringLiteral("Cannot inspect %1: %2")
                         .arg(path, QString::fromLocal8Bit(::strerror(savedErrno)));
        }
        return false;
    }

    if (!S_ISDIR(baseSt.st_mode)) {
        // Symlink, regular file, or special file: remove only the entry itself.
        const int rc = ::unlinkat(parentFd, baseName.constData(), 0);
        const int unlinkErrno = errno;
        ::close(parentFd);
        if (rc == 0 || unlinkErrno == ENOENT)
            return true;
        if (error) {
            *error = QStringLiteral("Cannot remove %1: %2")
                         .arg(path, QString::fromLocal8Bit(::strerror(unlinkErrno)));
        }
        return false;
    }

    // Refuse early if the parent outside the owned tree is not writable so
    // modes and contents inside the tree stay intact on failure.
    if (::faccessat(parentFd, ".", W_OK | X_OK, AT_EACCESS) != 0
        && (errno == EACCES || errno == EROFS)) {
        const int savedErrno = errno;
        ::close(parentFd);
        if (error) {
            *error = QStringLiteral("Cannot remove directory %1: %2")
                         .arg(path, QString::fromLocal8Bit(::strerror(savedErrno)));
        }
        return false;
    }

    const bool ok = removeDirectoryEntry(parentFd, baseName, path, 0, true, 0, {}, error);
    ::close(parentFd);
    return ok;
}

std::optional<QByteArray> readSymlinkTarget(const QString &path, QString *error)
{
    QByteArray target(256, '\0');
    const QByteArray encoded = QFile::encodeName(path);
    for (;;) {
        const ssize_t length = ::readlink(encoded.constData(), target.data(), target.size());
        if (length < 0) {
            if (error)
                *error = QStringLiteral("Cannot read symlink %1: %2").arg(path, errnoString());
            return std::nullopt;
        }
        if (length < target.size()) {
            target.resize(static_cast<int>(length));
            return target;
        }
        target.resize(target.size() * 2);
    }
}

bool isSameFilesystem(const QString &a, const QString &b)
{
    struct stat stA {};
    struct stat stB {};
    if (::stat(QFile::encodeName(a).constData(), &stA) != 0)
        return false;
    if (::stat(QFile::encodeName(b).constData(), &stB) != 0)
        return false;
    return stA.st_dev == stB.st_dev;
}

QString uniqueSuffix()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
}

std::optional<QByteArray> readFile(const QString &path, qint64 maxSize, QString *error,
                                   bool discardCache)
{
    // An interrupted move may leave metadata paths pointing at special
    // files. Open nonblocking and inspect the actual descriptor before reading.
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (error)
            *error = QStringLiteral("Cannot read %1: %2").arg(path, errnoString());
        return std::nullopt;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxSize) {
        ::close(fd);
        if (error)
            *error = QStringLiteral("%1 is too large or is not a regular file").arg(path);
        return std::nullopt;
    }
    if (discardCache)
        (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        if (error)
            *error = QStringLiteral("Cannot open %1: %2").arg(path, file.errorString());
        return std::nullopt;
    }
    const QByteArray data = file.read(st.st_size);
    if (data.size() != st.st_size || !file.read(1).isEmpty() || file.error() != QFile::NoError) {
        if (error)
            *error = QStringLiteral("Incomplete read or file changed while reading %1").arg(path);
        return std::nullopt;
    }
    return data;
}

} // namespace slm::fsutil
