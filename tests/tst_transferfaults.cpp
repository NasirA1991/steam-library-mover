// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/copyengine.h"
#include "core/executor.h"
#include "core/fileops.h"
#include "core/filetree.h"
#include "core/planner.h"
#include "core/process_check.h"
#include "core/scanner.h"
#include "test_helpers.h"
#include <QScopeGuard>
#include <QtTest>
#include <atomic>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/wait.h>

using namespace slm;

namespace {
enum class Fault { None, Write, Hole, Sync };
enum class RenameFault { None, AllEinval, FilesOnlyEinval };
Fault fault;
RenameFault renameFault = RenameFault::None;
bool failLinkEperm = false;
int injected;
int linkFallbackCalls;
QString failSyncDir;
QByteArray interruptPath;
QString watchedDirectory;
QStringList syncedDirs;
bool recordSyncedDirs = false;
QByteArray crossDeviceName;
QByteArray plantBeforeLinkPath;
QByteArray plantBeforeLinkData;
std::atomic_bool synced, advised, earlyAdvice;
}

// Force the copy path even on filesystems supporting reflinks.
extern "C" int __wrap_ioctl(int, unsigned long, ...)
{
    errno = EOPNOTSUPP;
    return -1;
}

extern "C" ssize_t __real_pwrite(int, const void *, size_t, off_t);
extern "C" ssize_t __wrap_pwrite(int fd, const void *buf, size_t size, off_t offset)
{
    if (fault == Fault::Write) {
        ++injected;
        errno = EIO;
        return -1;
    }
    return __real_pwrite(fd, buf, size, offset);
}

extern "C" off_t __real_lseek(int, off_t, int);
extern "C" off_t __wrap_lseek(int fd, off_t offset, int whence)
{
    if (fault == Fault::Hole && whence == SEEK_HOLE) {
        ++injected;
        errno = EINVAL;
        return -1;
    }
    return __real_lseek(fd, offset, whence);
}

extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd)
{
    if (!failSyncDir.isEmpty()
        && QFile::symLinkTarget(QString("/proc/self/fd/%1").arg(fd)) == failSyncDir) {
        ++injected;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

extern "C" int __real_renameat2(int, const char *, int, const char *, unsigned);
extern "C" int __wrap_renameat2(int fromDir, const char *from, int toDir, const char *to,
                                unsigned flags)
{
    if (flags & RENAME_NOREPLACE) {
        if (renameFault == RenameFault::AllEinval) {
            ++injected;
            errno = EINVAL;
            return -1;
        }
        if (renameFault == RenameFault::FilesOnlyEinval) {
            struct stat st {};
            if (::lstat(from, &st) == 0 && S_ISREG(st.st_mode)) {
                ++injected;
                errno = EINVAL;
                return -1;
            }
        }
    }
    const int rc = __real_renameat2(fromDir, from, toDir, to, flags);
    if (rc == 0 && interruptPath == to)
        _exit(77);
    return rc;
}

extern "C" int __real_link(const char *, const char *);
extern "C" int __wrap_link(const char *oldpath, const char *newpath)
{
    if (failLinkEperm) {
        ++injected;
        errno = EPERM;
        return -1;
    }
    if (!plantBeforeLinkPath.isEmpty() && newpath && plantBeforeLinkPath == newpath) {
        const int fd = ::open(newpath, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
        if (fd >= 0) {
            (void)::write(fd, plantBeforeLinkData.constData(),
                          static_cast<size_t>(plantBeforeLinkData.size()));
            ::close(fd);
        }
    }
    ++linkFallbackCalls;
    return __real_link(oldpath, newpath);
}

extern "C" int __real_fstatat(int, const char *, struct stat *, int);
extern "C" int __wrap_fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags)
{
    const int rc = __real_fstatat(dirfd, pathname, statbuf, flags);
    if (rc == 0 && !crossDeviceName.isEmpty() && pathname && crossDeviceName == pathname)
        statbuf->st_dev += 1;
    return rc;
}

extern "C" int __real_syncfs(int);
extern "C" int __wrap_syncfs(int fd)
{
    const QString target = QFile::symLinkTarget(QString("/proc/self/fd/%1").arg(fd));
    if (recordSyncedDirs && !target.isEmpty())
        syncedDirs.append(target);
    if (!watchedDirectory.isEmpty() && target == watchedDirectory) {
        if (fault == Fault::Sync) {
            ++injected;
            errno = EIO;
            return -1;
        }
        const int rc = __real_syncfs(fd);
        synced = rc == 0;
        return rc;
    }
    return __real_syncfs(fd);
}

extern "C" int __real_posix_fadvise(int, off_t, off_t, int);
extern "C" int __wrap_posix_fadvise(int fd, off_t offset, off_t size, int advice)
{
    if (advice == POSIX_FADV_DONTNEED && !watchedDirectory.isEmpty()
        && QFile::symLinkTarget(QString("/proc/self/fd/%1").arg(fd)) == watchedDirectory + "/game.dat") {
        advised = true;
        if (!synced)
            earlyAdvice = true;
    }
    return __real_posix_fadvise(fd, offset, size, advice);
}

class TransferFaults : public QObject
{
    Q_OBJECT

    MountTable mounts;

    MovePlan fixturePlan(QTemporaryDir &temp)
    {
        const auto root = testutil::makeFixtureSteam(temp);
        qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
        qputenv("SLM_MOUNTINFO_FILE", testutil::writeMountInfoFile(temp.path()).toUtf8());
        mounts = MountTable::load();
        const auto scan = scanSteam({root, InstallKind::Native}, mounts);
        return MovePlanner::plan(scan, 12345, temp.filePath("libraryB"), {}, mounts);
    }

private slots:
    void initTestCase()
    {
        setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
            return ProcessUsage{};
        });
    }

    void cleanup()
    {
        fault = Fault::None;
        renameFault = RenameFault::None;
        failLinkEperm = false;
        injected = 0;
        linkFallbackCalls = 0;
        failSyncDir.clear();
        interruptPath.clear();
        watchedDirectory.clear();
        syncedDirs.clear();
        recordSyncedDirs = false;
        crossDeviceName.clear();
        plantBeforeLinkPath.clear();
        plantBeforeLinkData.clear();
        synced = advised = earlyAdvice = false;
        qunsetenv("SLM_MOUNTINFO_FILE");
    }

    void verificationBarrier_data()
    {
        QTest::addColumn<bool>("failSync");
        QTest::newRow("successful-sync") << false;
        QTest::newRow("writeback-error") << true;
    }

    void verificationBarrier()
    {
        QFETCH(bool, failSync);
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto plan = fixturePlan(temp);
        QVERIFY(!plan.hasBlocker());
        const auto *game = plan.findComponent(ComponentKind::Game);
        const auto *manifest = plan.findComponent(ComponentKind::Manifest);
        QVERIFY(game && manifest);
        watchedDirectory = game->destination;
        if (failSync)
            fault = Fault::Sync;
        const auto result = MoveExecutor().execute(plan, mounts);
        QCOMPARE(result.ok, !failSync);
        QVERIFY(!earlyAdvice);
        QCOMPARE(advised.load(), !failSync);
        if (failSync) {
            QCOMPARE(injected, 1);
            QVERIFY(QFileInfo::exists(game->source));
            QVERIFY(QFileInfo::exists(game->destination));
            QVERIFY(QFileInfo::exists(manifest->source));
            QVERIFY(!QFileInfo::exists(manifest->destination));
        }
    }

    void publication_data()
    {
        QTest::addColumn<bool>("metadata");
        QTest::addColumn<bool>("resume");
        QTest::newRow("resume-game") << false << true;
        QTest::newRow("rollback-game") << false << false;
        QTest::newRow("rollback-manifest") << true << false;
    }

    void publication()
    {
        QFETCH(bool, metadata);
        QFETCH(bool, resume);
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto plan = fixturePlan(temp);
        QVERIFY(!plan.hasBlocker());
        const auto *game = plan.findComponent(ComponentKind::Game);
        const auto *manifest = plan.findComponent(ComponentKind::Manifest);
        QVERIFY(game && manifest);
        const auto pid = fork();
        QVERIFY(pid >= 0);
        if (!pid) {
            interruptPath = QFile::encodeName((metadata ? manifest : game)->destination);
            MoveExecutor().execute(plan, mounts);
            _exit(1);
        }
        int status = 0;
        QCOMPARE(waitpid(pid, &status, 0), pid);
        QVERIFY(WIFEXITED(status));
        QCOMPARE(WEXITSTATUS(status), 77);
        const auto journals = MoveExecutor::unfinishedOperations();
        QCOMPARE(journals.size(), 1);
        QString error;
        if (resume) {
            const auto result = MoveExecutor().resumeOperation(journals.first(), mounts);
            QVERIFY2(result.ok, qPrintable(result.error));
            QVERIFY(QFileInfo::exists(game->destination + "/game.dat"));
            QVERIFY(QFileInfo::exists(manifest->destination));
        } else {
            QVERIFY2(MoveExecutor::rollbackOperation(journals.first(), &error), qPrintable(error));
            QVERIFY(QFileInfo::exists(game->source + "/game.dat"));
            QVERIFY(QFileInfo::exists(manifest->source));
            QVERIFY(!QFileInfo::exists(game->destination));
            QVERIFY(!QFileInfo::exists(manifest->destination));
        }
    }

    void manifestSync_data()
    {
        QTest::addColumn<bool>("rollback");
        QTest::newRow("source") << false;
        QTest::newRow("rollback") << true;
    }

    void manifestSync()
    {
        QFETCH(bool, rollback);
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto plan = fixturePlan(temp);
        QVERIFY(!plan.hasBlocker());
        const auto *game = plan.findComponent(ComponentKind::Game);
        const auto *manifest = plan.findComponent(ComponentKind::Manifest);
        QVERIFY(game && manifest);
        QByteArray committed;
        const auto result = MoveExecutor().execute(plan, mounts, [&](const MoveProgress &p) {
            if (p.phase != Phase::UpdatingVdf)
                return;
            if (rollback) {
                committed = testutil::readFile(plan.libraryFoldersPath);
                QVERIFY(testutil::writeFile(plan.libraryFoldersPath, committed + "\n"));
            } else {
                failSyncDir = QFileInfo(manifest->source).absolutePath();
            }
        });
        QVERIFY(QFileInfo::exists(game->source));
        QVERIFY(QFileInfo::exists(game->destination));
        if (!rollback) {
            QVERIFY(result.ok);
            QVERIFY(!result.cleanupErrors.isEmpty());
            QVERIFY(!QFileInfo::exists(manifest->source));
            QCOMPARE(injected, 1);
            return;
        }
        QVERIFY(!result.ok);
        QVERIFY(!committed.isEmpty());
        QVERIFY(testutil::writeFile(plan.libraryFoldersPath, committed));
        failSyncDir = QFileInfo(manifest->destination).absolutePath();
        const auto journals = MoveExecutor::unfinishedOperations();
        QCOMPARE(journals.size(), 1);
        QString error;
        QVERIFY(!MoveExecutor::rollbackOperation(journals.first(), &error));
        QCOMPARE(injected, 1);
        QVERIFY(!QFileInfo::exists(manifest->destination));
        QVERIFY(QFileInfo::exists(game->destination));
        failSyncDir.clear();
        QVERIFY2(MoveExecutor::rollbackOperation(journals.first(), &error), qPrintable(error));
        QVERIFY(!QFileInfo::exists(game->destination));
    }

    void sparse_data()
    {
        QTest::addColumn<bool>("unsupported");
        QTest::newRow("write-error") << false;
        QTest::newRow("unsupported-hole") << true;
    }

    void sparse()
    {
        QFETCH(bool, unsupported);
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto src = temp.filePath("src");
        const auto dst = temp.filePath("dst");
        QVERIFY(QDir().mkpath(src));
        QFile file(src + "/x");
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.seek(1024 * 1024));
        QCOMPARE(file.write("tail"), 4);
        file.close();
        fault = unsupported ? Fault::Hole : Fault::Write;
        QString error;
        CopyEngine::HashLookup hashes;
        const bool ok = CopyEngine::copyTree(src, dst, {}, {}, nullptr, &error, {}, &hashes);
        QCOMPARE(injected, 1);
        QCOMPARE(ok, unsupported);
        if (unsupported) {
            QCOMPARE(testutil::readFile(dst + "/x"), testutil::readFile(src + "/x"));
            QVERIFY(CopyEngine::verifyTree(src, dst, true, &error, {}, {}, &hashes));
        } else {
            QVERIFY(!error.isEmpty());
            QVERIFY(!QFileInfo::exists(dst + "/x"));
        }
    }

    void exclusiveRenameUnavailable_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("dir-unsupported-fails-early") << QStringLiteral("dir-unsupported");
        QTest::newRow("metadata-link-fallback") << QStringLiteral("metadata-link");
        QTest::newRow("metadata-no-clobber") << QStringLiteral("metadata-no-clobber");
        QTest::newRow("metadata-no-link-fails-early") << QStringLiteral("metadata-no-link");
    }

    void exclusiveRenameUnavailable()
    {
        QFETCH(QString, mode);
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto plan = fixturePlan(temp);
        QVERIFY(!plan.hasBlocker());
        const auto *game = plan.findComponent(ComponentKind::Game);
        const auto *manifest = plan.findComponent(ComponentKind::Manifest);
        QVERIFY(game && manifest);

        if (mode == QStringLiteral("dir-unsupported")) {
            renameFault = RenameFault::AllEinval;
            const auto result = MoveExecutor().execute(plan, mounts);
            QVERIFY(!result.ok);
            QVERIFY2(result.error.contains(QStringLiteral("RENAME_NOREPLACE")),
                     qPrintable(result.error));
            QVERIFY(!QFileInfo::exists(game->destination));
            QVERIFY(MoveExecutor::unfinishedOperations().isEmpty());
            return;
        }
        if (mode == QStringLiteral("metadata-no-link")) {
            renameFault = RenameFault::FilesOnlyEinval;
            failLinkEperm = true;
            const auto result = MoveExecutor().execute(plan, mounts);
            QVERIFY(!result.ok);
            QVERIFY2(result.error.contains(QStringLiteral("hard links")),
                     qPrintable(result.error));
            QVERIFY(!QFileInfo::exists(game->destination));
            QVERIFY(MoveExecutor::unfinishedOperations().isEmpty());
            return;
        }
        if (mode == QStringLiteral("metadata-link")) {
            renameFault = RenameFault::FilesOnlyEinval;
            const auto result = MoveExecutor().execute(plan, mounts);
            QVERIFY2(result.ok, qPrintable(result.error));
            QVERIFY(linkFallbackCalls > 0);
            QVERIFY(QFileInfo::exists(manifest->destination));
            QVERIFY(!QFileInfo::exists(manifest->source));
            return;
        }

        // metadata-no-clobber: renameat2 unsupported for files; a concurrent
        // file appearing right before ::link() must fail atomically with EEXIST
        // and never be overwritten.
        renameFault = RenameFault::FilesOnlyEinval;
        const QByteArray sentinel("do-not-overwrite");
        plantBeforeLinkPath = QFile::encodeName(manifest->destination);
        plantBeforeLinkData = sentinel;
        const auto result = MoveExecutor().execute(plan, mounts);
        QVERIFY(!result.ok);
        QVERIFY(linkFallbackCalls > 0);
        QCOMPARE(testutil::readFile(manifest->destination), sentinel);
        QVERIFY(QFileInfo::exists(manifest->source));
    }

    void staleReadOnlySnapshotDoesNotBlockMove()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto plan = fixturePlan(temp);
        QVERIFY(!plan.hasBlocker());
        auto stale = testutil::makeMount(temp.path());
        stale.readOnly = true;
        const auto result = MoveExecutor().execute(plan, MountTable::fromMounts({stale}));
        QVERIFY2(result.ok, qPrintable(result.error));
    }

    void changedDestination_data()
    {
        QTest::addColumn<QByteArray>("mount");
        QTest::newRow("read-only") << QByteArray(" ro - ext4 /dev/test ro");
        QTest::newRow("volatile") << QByteArray(" rw - tmpfs tmpfs rw");
        QTest::newRow("network") << QByteArray(" rw - nfs server:/library rw");
    }

    void changedDestination()
    {
        QFETCH(QByteArray, mount);
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto plan = fixturePlan(temp);
        QVERIFY(!plan.hasBlocker());
        const auto path = qEnvironmentVariable("SLM_MOUNTINFO_FILE");
        const auto updated = testutil::readFile(path) + "37 36 98:1 / "
            + QFile::encodeName(plan.destLibraryPath) + mount + "\n";
        bool changed = false;
        const auto result = MoveExecutor().execute(plan, mounts, [&](const MoveProgress &progress) {
            if (progress.phase == Phase::Syncing)
                changed = testutil::writeFile(path, updated);
        });
        QVERIFY(changed);
        QVERIFY(!result.ok);
        QVERIFY(QFileInfo::exists(plan.game.manifestPath));
        QVERIFY(QFileInfo::exists(plan.findComponent(ComponentKind::Game)->source));
        QVERIFY(!QFileInfo::exists(plan.findComponent(ComponentKind::Manifest)->destination));
    }

    void freshMountCheckpointsAndSyncGrouping()
    {
        // Part 1: Stale rw mount table passed to execute(), while live
        // mountinfo flips destination to read-only before commit.
        {
            QTemporaryDir temp;
            QVERIFY(temp.isValid());
            const QString mountFile = temp.filePath(QStringLiteral("slm-mountinfo"));
            const auto root = testutil::makeFixtureSteam(temp);
            const QString dest = temp.filePath(QStringLiteral("libraryB"));
            const QByteArray rwLine = QByteArrayLiteral("36 35 98:0 / ")
                + QFile::encodeName(QDir(temp.path()).absolutePath())
                + QByteArrayLiteral(" rw,relatime - ext4 /dev/slm-test rw\n");
            QVERIFY(testutil::writeFile(mountFile, rwLine));
            qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
            qputenv("SLM_MOUNTINFO_FILE", mountFile.toUtf8());

            const MountTable staleMounts = MountTable::load();
            const auto scan = scanSteam({root, InstallKind::Native}, staleMounts);
            const auto plan = MovePlanner::plan(scan, 12345, dest, {}, staleMounts);
            QVERIFY(!plan.hasBlocker());
            const auto *manifest = plan.findComponent(ComponentKind::Manifest);
            QVERIFY(manifest);

            bool flippedRo = false;
            const auto result = MoveExecutor().execute(plan, staleMounts, [&](const MoveProgress &p) {
                if (p.phase == Phase::Verifying && !flippedRo) {
                    const QByteArray roMount = rwLine
                        + QByteArrayLiteral("37 36 98:1 / ")
                        + QFile::encodeName(QDir(dest).absolutePath())
                        + QByteArrayLiteral(" ro,relatime - ext4 /dev/slm-dest ro\n");
                    flippedRo = testutil::writeFile(mountFile, roMount);
                }
            });
            QVERIFY(flippedRo);
            QVERIFY(!result.ok);
            QVERIFY2(result.error.contains(QStringLiteral("read-only")), qPrintable(result.error));
            QVERIFY(!QFileInfo::exists(manifest->destination));
            QVERIFY(QFileInfo::exists(manifest->source));
        }

        // Part 2: Fresh mount snapshot for sync grouping splits Game and Prefix
        // onto two separate mounts that were one mount in staleMounts.
        {
            QTemporaryDir temp;
            QVERIFY(temp.isValid());
            const QString mountFile = temp.filePath(QStringLiteral("slm-mountinfo"));
            const auto root = testutil::makeFixtureSteam(temp, false);
            const QString source = temp.filePath(QStringLiteral("libraryA"));
            const QString dest = temp.filePath(QStringLiteral("libraryB"));
            const QString sharedCompat = root + QStringLiteral("/steamapps/compatdata");
            QVERIFY(QDir().mkpath(source + QStringLiteral("/steamapps/compatdata/12345/pfx")));
            QVERIFY(testutil::writeFile(
                source + QStringLiteral("/steamapps/compatdata/12345/pfx/system.reg"), "pfx"));
            QVERIFY(QDir().mkpath(sharedCompat));
            QVERIFY(testutil::createSymlink(sharedCompat,
                                            dest + QStringLiteral("/steamapps/compatdata")));

            const QByteArray singleMount = QByteArrayLiteral("36 35 98:0 / ")
                + QFile::encodeName(QDir(temp.path()).absolutePath())
                + QByteArrayLiteral(" rw,relatime - ext4 /dev/slm-test rw\n");
            QVERIFY(testutil::writeFile(mountFile, singleMount));
            qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
            qputenv("SLM_MOUNTINFO_FILE", mountFile.toUtf8());

            const MountTable staleMounts = MountTable::load();
            const auto scan = scanSteam({root, InstallKind::Native}, staleMounts);
            const auto plan = MovePlanner::plan(scan, 12345, dest, {}, staleMounts);
            QVERIFY(!plan.hasBlocker());

            bool splitMounts = false;
            const auto result = MoveExecutor().execute(plan, staleMounts, [&](const MoveProgress &p) {
                if (p.phase == Phase::Verifying && !splitMounts) {
                    const QByteArray twoMounts = singleMount
                        + QByteArrayLiteral("37 36 98:1 / ")
                        + QFile::encodeName(QDir(dest).absolutePath())
                        + QByteArrayLiteral(" rw,relatime - ext4 /dev/slm-dest rw\n")
                        + QByteArrayLiteral("38 36 98:2 / ")
                        + QFile::encodeName(QDir(sharedCompat).absolutePath())
                        + QByteArrayLiteral(" rw,relatime - ext4 /dev/slm-pfx rw\n");
                    splitMounts = testutil::writeFile(mountFile, twoMounts);
                    syncedDirs.clear();
                    recordSyncedDirs = true;
                }
            });
            recordSyncedDirs = false;
            QVERIFY(splitMounts);
            QVERIFY2(result.ok, qPrintable(result.error));
            const bool syncedDest = std::any_of(syncedDirs.cbegin(), syncedDirs.cend(),
                                                [&](const QString &d) {
                                                    return d.startsWith(dest);
                                                });
            const bool syncedPrefix = std::any_of(syncedDirs.cbegin(), syncedDirs.cend(),
                                                  [&](const QString &d) {
                                                      return d.startsWith(sharedCompat);
                                                  });
            QVERIFY2(syncedDest, qPrintable(syncedDirs.join(QStringLiteral(", "))));
            QVERIFY2(syncedPrefix, qPrintable(syncedDirs.join(QStringLiteral(", "))));
        }
    }

    void crossDeviceScanAndModePreservationOnRemoveFailure()
    {
        if (::geteuid() == 0)
            QSKIP("Permission tests must run as a normal user");
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString root = temp.filePath(QStringLiteral("tree"));
        const QString roDir = root + QStringLiteral("/ro500");
        const QString mountDir = roDir + QStringLiteral("/nested-mount");
        QVERIFY(QDir().mkpath(mountDir));
        QVERIFY(testutil::writeFile(roDir + QStringLiteral("/removable.txt"), "hello"));
        QVERIFY(testutil::writeFile(mountDir + QStringLiteral("/inside.txt"), "other-dev"));

        // 1. FileTree::scan refuses crossing a filesystem boundary consistently with removeTree.
        crossDeviceName = QByteArrayLiteral("nested-mount");
        const FileTree tree = FileTree::scan(root);
        QVERIFY(!tree.ok);
        QVERIFY2(tree.error.contains(QStringLiteral("filesystem boundary")),
                 qPrintable(tree.error));

        // 2. removeTree fails on cross-device child inside a user-owned 0500 dir,
        //    reports a non-empty error, and restores the 0500 mode on failure.
        const auto restore = qScopeGuard([&] {
            ::chmod(QFile::encodeName(roDir).constData(), 0700);
        });
        QCOMPARE(::chmod(QFile::encodeName(roDir).constData(), 0500), 0);
        QString error;
        QVERIFY(!fsutil::removeTree(root, &error));
        QVERIFY2(error.contains(QStringLiteral("filesystem boundary")), qPrintable(error));
        struct stat st {};
        QCOMPARE(::lstat(QFile::encodeName(roDir).constData(), &st), 0);
        QCOMPARE(st.st_mode & 0777, mode_t(0500));
        QVERIFY(QFileInfo::exists(mountDir + QStringLiteral("/inside.txt")));
    }
};
QTEST_GUILESS_MAIN(TransferFaults)
#include "tst_transferfaults.moc"
