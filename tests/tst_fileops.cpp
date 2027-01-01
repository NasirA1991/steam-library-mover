// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/fileops.h"

#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <sys/stat.h>
#include <unistd.h>

using namespace slm;

class FileOpsTest : public QObject
{
    Q_OBJECT
private slots:
    void boundedMetadataReads();
    void removeTreeRemovesNestedTree();
    void removeTreeDoesNotFollowSymlinks();
    void removeTreeRemovesRootSymlinkOnly();
    void removeTreeRemovesRegularFile();
    void removeTreeRemovesUserOwnedReadOnlyDirs();
    void removeTreeRefusesReadOnlyParentWithoutChmod();
    void removeTreeDoesNotChmodSymlinkTarget();
    void removeTreeReportsFirstNestedError();
    void writeFileAtomicEnforcesPrivateModeAndPreservesNonPrivate();
};

void FileOpsTest::boundedMetadataReads()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = temp.filePath(QStringLiteral("metadata"));
    QString error;
    QVERIFY(fsutil::writeFileAtomic(path, "abc", 0600, &error));
    QCOMPARE(fsutil::readFile(path, 3).value_or(QByteArray()), QByteArray("abc"));
    QVERIFY(!fsutil::readFile(path, 2));
    QVERIFY(!fsutil::readFile(temp.path(), 1024));
    QVERIFY(QFile::remove(path));
    QCOMPARE(::mkfifo(QFile::encodeName(path).constData(), 0600), 0);
    QVERIFY(!fsutil::readFile(path, 1024));
}

void FileOpsTest::removeTreeRemovesNestedTree()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = temp.path() + QStringLiteral("/root");
    QVERIFY(QDir().mkpath(root + QStringLiteral("/a/b")));
    QFile file(root + QStringLiteral("/a/b/data.bin"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("payload");
    file.close();

    QString error;
    QVERIFY2(fsutil::removeTree(root, &error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(root));
}

void FileOpsTest::removeTreeDoesNotFollowSymlinks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = temp.path() + QStringLiteral("/root");
    const QString outside = temp.path() + QStringLiteral("/outside");
    QVERIFY(QDir().mkpath(root));
    QVERIFY(QDir().mkpath(outside));
    QFile keep(outside + QStringLiteral("/keep.txt"));
    QVERIFY(keep.open(QIODevice::WriteOnly));
    keep.write("do not delete");
    keep.close();
    QVERIFY(::symlink(QFile::encodeName(outside).constData(),
                      QFile::encodeName(root + QStringLiteral("/escape")).constData()) == 0);

    QString error;
    QVERIFY2(fsutil::removeTree(root, &error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(root));
    QVERIFY(QFileInfo::exists(outside + QStringLiteral("/keep.txt")));
}

void FileOpsTest::removeTreeRemovesRootSymlinkOnly()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString outside = temp.path() + QStringLiteral("/outside");
    QVERIFY(QDir().mkpath(outside));
    QFile keep(outside + QStringLiteral("/keep.txt"));
    QVERIFY(keep.open(QIODevice::WriteOnly));
    keep.write("do not delete");
    keep.close();
    const QString link = temp.path() + QStringLiteral("/link");
    QVERIFY(::symlink(QFile::encodeName(outside).constData(),
                      QFile::encodeName(link).constData()) == 0);

    QString error;
    QVERIFY2(fsutil::removeTree(link, &error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(link));
    QVERIFY(QFileInfo::exists(outside + QStringLiteral("/keep.txt")));
}

void FileOpsTest::removeTreeRemovesRegularFile()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = temp.path() + QStringLiteral("/file.txt");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("payload");
    file.close();

    QString error;
    QVERIFY2(fsutil::removeTree(path, &error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(path));
}

void FileOpsTest::removeTreeRemovesUserOwnedReadOnlyDirs()
{
    if (::geteuid() == 0)
        QSKIP("Read-only permission tests must run as a normal user");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = temp.path() + QStringLiteral("/root");
    const QString ro500 = root + QStringLiteral("/ro500");
    const QString nested555 = ro500 + QStringLiteral("/nested555");
    const QString ro000 = root + QStringLiteral("/ro000");
    const QString outside = temp.path() + QStringLiteral("/outside-ro");
    QVERIFY(QDir().mkpath(nested555));
    QVERIFY(QDir().mkpath(ro000));
    QVERIFY(QDir().mkpath(outside));

    auto write = [](const QString &path, const QByteArray &data) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    };
    QVERIFY(write(nested555 + QStringLiteral("/payload.bin"), "abc"));
    QVERIFY(write(ro000 + QStringLiteral("/hidden.bin"), "def"));
    QVERIFY(write(outside + QStringLiteral("/keep.txt"), "keep"));
    QCOMPARE(::symlink(QFile::encodeName(outside).constData(),
                       QFile::encodeName(ro500 + QStringLiteral("/escape")).constData()),
             0);

    const auto restore = qScopeGuard([&] {
        ::chmod(QFile::encodeName(outside).constData(), 0700);
        ::chmod(QFile::encodeName(root).constData(), 0700);
        ::chmod(QFile::encodeName(ro500).constData(), 0700);
        ::chmod(QFile::encodeName(nested555).constData(), 0700);
        ::chmod(QFile::encodeName(ro000).constData(), 0700);
    });
    QCOMPARE(::chmod(QFile::encodeName(outside).constData(), 0500), 0);
    QCOMPARE(::chmod(QFile::encodeName(nested555).constData(), 0555), 0);
    QCOMPARE(::chmod(QFile::encodeName(ro500).constData(), 0500), 0);
    QCOMPARE(::chmod(QFile::encodeName(ro000).constData(), 0000), 0);
    QCOMPARE(::chmod(QFile::encodeName(root).constData(), 0500), 0);

    QString error;
    QVERIFY2(fsutil::removeTree(root, &error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(root));
    QVERIFY(QFileInfo::exists(outside + QStringLiteral("/keep.txt")));
    struct stat outsideSt {};
    QCOMPARE(::lstat(QFile::encodeName(outside).constData(), &outsideSt), 0);
    QCOMPARE(outsideSt.st_mode & 0777, mode_t(0500));
}

void FileOpsTest::removeTreeRefusesReadOnlyParentWithoutChmod()
{
    if (::geteuid() == 0)
        QSKIP("Read-only permission tests must run as a normal user");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString parent = temp.path() + QStringLiteral("/ro-parent");
    const QString root = parent + QStringLiteral("/owned-root");
    const QString sub = root + QStringLiteral("/sub");
    QVERIFY(QDir().mkpath(sub));
    QFile file(sub + QStringLiteral("/file.txt"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("stay");
    file.close();

    const auto restore = qScopeGuard([&] {
        ::chmod(QFile::encodeName(parent).constData(), 0700);
        ::chmod(QFile::encodeName(root).constData(), 0700);
        ::chmod(QFile::encodeName(sub).constData(), 0700);
    });
    QCOMPARE(::chmod(QFile::encodeName(sub).constData(), 0500), 0);
    QCOMPARE(::chmod(QFile::encodeName(root).constData(), 0500), 0);
    QCOMPARE(::chmod(QFile::encodeName(parent).constData(), 0500), 0);

    QString error;
    QVERIFY(!fsutil::removeTree(root, &error));
    QVERIFY(!error.isEmpty());

    struct stat parentSt {};
    struct stat rootSt {};
    struct stat subSt {};
    QCOMPARE(::lstat(QFile::encodeName(parent).constData(), &parentSt), 0);
    QCOMPARE(::lstat(QFile::encodeName(root).constData(), &rootSt), 0);
    QCOMPARE(::lstat(QFile::encodeName(sub).constData(), &subSt), 0);
    QCOMPARE(parentSt.st_mode & 0777, mode_t(0500));
    QCOMPARE(rootSt.st_mode & 0777, mode_t(0500));
    QCOMPARE(subSt.st_mode & 0777, mode_t(0500));
    QVERIFY(QFileInfo::exists(sub + QStringLiteral("/file.txt")));
}

void FileOpsTest::removeTreeDoesNotChmodSymlinkTarget()
{
    if (::geteuid() == 0)
        QSKIP("Read-only permission tests must run as a normal user");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString outside = temp.path() + QStringLiteral("/outside");
    const QString link = temp.path() + QStringLiteral("/root-link");
    QVERIFY(QDir().mkpath(outside));
    QCOMPARE(::symlink(QFile::encodeName(outside).constData(),
                       QFile::encodeName(link).constData()),
             0);
    const auto restore = qScopeGuard([&] {
        ::chmod(QFile::encodeName(outside).constData(), 0700);
    });
    QCOMPARE(::chmod(QFile::encodeName(outside).constData(), 0500), 0);

    QString error;
    QVERIFY2(fsutil::removeTree(link, &error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(link));
    struct stat outsideSt {};
    QCOMPARE(::lstat(QFile::encodeName(outside).constData(), &outsideSt), 0);
    QCOMPARE(outsideSt.st_mode & 0777, mode_t(0500));
}

void FileOpsTest::removeTreeReportsFirstNestedError()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = temp.path() + QStringLiteral("/deep-root");
    QString firstDeep = root + QStringLiteral("/branch-a");
    QString secondDeep = root + QStringLiteral("/branch-b");
    for (int i = 0; i < 258; ++i) {
        firstDeep += QStringLiteral("/d");
        secondDeep += QStringLiteral("/d");
    }
    QVERIFY(QDir().mkpath(firstDeep));
    QVERIFY(QDir().mkpath(secondDeep));
    QFile sibling(root + QStringLiteral("/removable.txt"));
    QVERIFY(sibling.open(QIODevice::WriteOnly));
    sibling.write("ok");
    sibling.close();

    QString error;
    QVERIFY(!fsutil::removeTree(root, &error));
    QVERIFY2(!error.isEmpty(), "Expected first nested removal error to be reported");
    QVERIFY2(error.contains(QStringLiteral("too deep")), qPrintable(error));
    QVERIFY2(error.contains(QStringLiteral("branch-a"))
                 || error.contains(QStringLiteral("branch-b")),
             qPrintable(error));
    QVERIFY(!QFileInfo::exists(root + QStringLiteral("/removable.txt")));
}

void FileOpsTest::writeFileAtomicEnforcesPrivateModeAndPreservesNonPrivate()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dir = temp.path() + QStringLiteral("/pubdir");
    QVERIFY(QDir().mkpath(dir));
    QCOMPARE(::chmod(QFile::encodeName(dir).constData(), 0755), 0);

    const mode_t oldMask = ::umask(0022);
    const auto restoreMask = qScopeGuard([oldMask] { ::umask(oldMask); });

    const QString privatePath = dir + QStringLiteral("/journal.json");
    QString error;
    QVERIFY2(fsutil::writeFileAtomic(privatePath, "secret-1", 0600, &error), qPrintable(error));
    struct stat st {};
    QCOMPARE(::lstat(QFile::encodeName(privatePath).constData(), &st), 0);
    QCOMPARE(st.st_mode & 0777, mode_t(0600));

    // Overwriting an existing world-readable file with 0600 must enforce 0600
    // before QSaveFile::commit() rather than inheriting the old 0644 mode.
    QCOMPARE(::chmod(QFile::encodeName(privatePath).constData(), 0644), 0);
    QVERIFY2(fsutil::writeFileAtomic(privatePath, "secret-2", 0600, &error), qPrintable(error));
    QCOMPARE(::lstat(QFile::encodeName(privatePath).constData(), &st), 0);
    QCOMPARE(st.st_mode & 0777, mode_t(0600));
    QCOMPARE(fsutil::readFile(privatePath, 64).value_or(QByteArray()), QByteArray("secret-2"));

    // Non-private Steam metadata files preserve 0644 mode and compatibility.
    const QString vdfPath = dir + QStringLiteral("/libraryfolders.vdf");
    QVERIFY2(fsutil::writeFileAtomic(vdfPath, "vdf-1", 0644, &error), qPrintable(error));
    QCOMPARE(::lstat(QFile::encodeName(vdfPath).constData(), &st), 0);
    QCOMPARE(st.st_mode & 0777, mode_t(0644));

    QCOMPARE(::chmod(QFile::encodeName(vdfPath).constData(), 0600), 0);
    QVERIFY2(fsutil::writeFileAtomic(vdfPath, "vdf-2", 0644, &error), qPrintable(error));
    QCOMPARE(::lstat(QFile::encodeName(vdfPath).constData(), &st), 0);
    QCOMPARE(st.st_mode & 0777, mode_t(0644));

    QVERIFY2(fsutil::fsyncDir(dir, &error), qPrintable(error));
    error.clear();
    QVERIFY(!fsutil::fsyncDir(dir + QStringLiteral("/missing-dir"), &error));
    QVERIFY(!error.isEmpty());
}

QTEST_MAIN(FileOpsTest)
#include "tst_fileops.moc"
