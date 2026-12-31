// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/copyengine.h"
#include "core/executor.h"
#include "core/planner.h"
#include "core/process_check.h"
#include "core/scanner.h"
#include "test_helpers.h"
#include <QtTest>
#include <atomic>
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>

using namespace slm;

namespace {
enum class Fault { None, Write, Hole, Sync };
Fault fault;
int injected;
QString failSyncDir;
QByteArray interruptPath;
QString watchedDirectory;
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
    const int rc = __real_renameat2(fromDir, from, toDir, to, flags);
    if (rc == 0 && interruptPath == to)
        _exit(77);
    return rc;
}

extern "C" int __real_syncfs(int);
extern "C" int __wrap_syncfs(int fd)
{
    if (!watchedDirectory.isEmpty()
        && QFile::symLinkTarget(QString("/proc/self/fd/%1").arg(fd)) == watchedDirectory) {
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
        injected = 0;
        failSyncDir.clear();
        watchedDirectory.clear();
        synced = advised = earlyAdvice = false;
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
};
QTEST_GUILESS_MAIN(TransferFaults)
#include "tst_transferfaults.moc"
