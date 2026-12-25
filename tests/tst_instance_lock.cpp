// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/instance_lock.h"

#include <QTemporaryDir>
#include <QtTest>

#include <QFile>
#include <sys/stat.h>

using namespace slm;

class InstanceLockTest : public QObject
{
    Q_OBJECT
private slots:
    void secondLockIsRejected();
    void lockIsReusableAfterRelease();
    void readOnlyLockFileStillDetectsHeldLock();
};

void InstanceLockTest::secondLockIsRejected()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = temp.path() + QStringLiteral("/instance.lock");

    InstanceLock first;
    QString error;
    QVERIFY2(first.acquire(&error, path), qPrintable(error));

    InstanceLock second;
    error.clear();
    QVERIFY(!second.acquire(&error, path));
    QVERIFY2(error.contains(QStringLiteral("already running")), qPrintable(error));
}

void InstanceLockTest::lockIsReusableAfterRelease()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = temp.path() + QStringLiteral("/instance.lock");
    {
        InstanceLock first;
        QString error;
        QVERIFY2(first.acquire(&error, path), qPrintable(error));
    }
    InstanceLock second;
    QString error;
    QVERIFY2(second.acquire(&error, path), qPrintable(error));
}

// A lock file the current user cannot open read-write (e.g. created by
// another user, mode 0600, in a shared lock directory) must still be
// detectable: flock works on read-only descriptors, so a held lock is
// reported instead of silently falling back to a different lock file.
void InstanceLockTest::readOnlyLockFileStillDetectsHeldLock()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = temp.path() + QStringLiteral("/instance.lock");
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write("lock") == 4);
        file.close();
    }
    QVERIFY(::chmod(QFile::encodeName(path).constData(), 0400) == 0);

    InstanceLock first;
    QString error;
    QVERIFY2(first.acquire(&error, path), qPrintable(error));

    InstanceLock second;
    error.clear();
    QVERIFY(!second.acquire(&error, path));
    QVERIFY2(error.contains(QStringLiteral("already running")), qPrintable(error));
}

QTEST_MAIN(InstanceLockTest)
#include "tst_instance_lock.moc"
