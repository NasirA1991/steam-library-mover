// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/copyengine.h"
#include "test_helpers.h"
#include <QtTest>
#include <fcntl.h>
#include <unistd.h>

using namespace slm;

namespace {
enum class Fault { None, Write, Hole };
Fault fault;
int injected;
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

class TransferFaults : public QObject
{
    Q_OBJECT
private slots:
    void cleanup() { fault = Fault::None; injected = 0; }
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
