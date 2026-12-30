// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/mountinfo.h"

#include "test_helpers.h"

#include <QtTest>

using namespace slm;

class MountInfoTest : public QObject
{
    Q_OBJECT
private slots:
    void decodeEscapes();
    void classify();
    void parseMountInfo();
    void longestPrefix();
    void stackedMountsAreLazy();
    void loadHonorsEnvOverride();
};

void MountInfoTest::decodeEscapes()
{
    QCOMPARE(decodeMountInfoEscapes("/mnt/My\\040Games"), QStringLiteral("/mnt/My Games"));
    QCOMPARE(decodeMountInfoEscapes("/a\\011b\\134c"), QStringLiteral("/a\tb\\c"));
}

void MountInfoTest::classify()
{
    QCOMPARE(classifyFilesystem(QStringLiteral("ext4")), FsClass::Posix);
    QCOMPARE(classifyFilesystem(QStringLiteral("btrfs")), FsClass::Posix);
    QCOMPARE(classifyFilesystem(QStringLiteral("ntfs3")), FsClass::Ntfs);
    QCOMPARE(classifyFilesystem(QStringLiteral("ntfs")), FsClass::Ntfs);
    QCOMPARE(classifyFilesystem(QStringLiteral("fuseblk")), FsClass::Ntfs);
    QCOMPARE(classifyFilesystem(QStringLiteral("exfat")), FsClass::Exfat);
    QCOMPARE(classifyFilesystem(QStringLiteral("vfat")), FsClass::Fat32);
    QCOMPARE(classifyFilesystem(QStringLiteral("nfs4")), FsClass::Network);
    QVERIFY(isWindowsCompatibleClass(FsClass::Ntfs));
    QVERIFY(!isWindowsCompatibleClass(FsClass::Posix));
}

void MountInfoTest::parseMountInfo()
{
    const QByteArray data = R"(36 35 98:0 /mnt1 /mnt/My\040Games rw,noatime master:1 - ntfs3 /dev/sda1 rw,uid=1000
37 36 0:32 / /home rw,relatime - btrfs /dev/sda2 rw,compress=zstd
)";
    QString error;
    const QVector<MountInfo> mounts = MountTable::parseMountInfo(data, &error);
    QCOMPARE(mounts.size(), 2);
    bool foundGames = false;
    bool foundHome = false;
    for (const MountInfo &mount : mounts) {
        if (mount.mountPoint == QStringLiteral("/mnt/My Games")) {
            foundGames = true;
            QCOMPARE(mount.fsType, QStringLiteral("ntfs3"));
            QCOMPARE(mount.fsClass, FsClass::Ntfs);
            QVERIFY(mount.options.contains(QStringLiteral("rw")));
        }
        if (mount.mountPoint == QStringLiteral("/home")) {
            foundHome = true;
            QCOMPARE(mount.fsClass, FsClass::Posix);
        }
    }
    QVERIFY(foundGames);
    QVERIFY(foundHome);
}

void MountInfoTest::stackedMountsAreLazy()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray path = QFile::encodeName(temp.path());
    const auto mounts = MountTable::parseMountInfo(
        "29 37 8:1 / " + path + " rw - ext4 /dev/test rw\n"
        "37 1 0:32 / " + path + " rw - autofs systemd rw\n");
    QCOMPARE(mounts.size(), 1);
    QCOMPARE(mounts.first().mountId, 29ULL);
    QCOMPARE(mounts.first().totalBytes, 0ULL);
    const auto selected = MountTable::fromMounts(mounts).forPath(temp.path());
    QCOMPARE(selected.fsType, QStringLiteral("ext4"));
    QVERIFY(selected.totalBytes > 0);
}

void MountInfoTest::longestPrefix()
{
    MountInfo root = testutil::makeMount(QStringLiteral("/"));
    MountInfo tmpfs = testutil::makeMount(QStringLiteral("/mnt/games"));
    MountInfo nested = testutil::makeMount(QStringLiteral("/mnt/games/ntfs"));
    nested.fsType = QStringLiteral("ntfs3");
    nested.fsClass = FsClass::Ntfs;
    const MountTable table = MountTable::fromMounts({root, tmpfs, nested});
    QCOMPARE(table.forPath(QStringLiteral("/mnt/games/x")).mountPoint, QStringLiteral("/mnt/games"));
    QCOMPARE(table.forPath(QStringLiteral("/mnt/games/ntfs/Library")).mountPoint,
             QStringLiteral("/mnt/games/ntfs"));
    QCOMPARE(table.forPath(QStringLiteral("/elsewhere")).mountPoint, QStringLiteral("/"));
}

// SLM_MOUNTINFO_FILE swaps the real /proc/self/mountinfo for a deterministic
// file, so tests get a persistent ext4 mount regardless of the filesystem the
// machine happens to use for its temporary directories.
void MountInfoTest::loadHonorsEnvOverride()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString fake = testutil::writeMountInfoFile(temp.path());
    QVERIFY(!fake.isEmpty());
    qputenv("SLM_MOUNTINFO_FILE", fake.toUtf8());
    QString error;
    const MountTable table = MountTable::load(&error);
    qunsetenv("SLM_MOUNTINFO_FILE");
    QVERIFY2(table.isValid(), qPrintable(error));
    const MountInfo mount = table.forPath(temp.path() + QStringLiteral("/library"));
    QCOMPARE(mount.mountPoint, QDir(temp.path()).absolutePath());
    QCOMPARE(mount.fsType, QStringLiteral("ext4"));
    QCOMPARE(mount.fsClass, FsClass::Posix);
    QVERIFY(!mount.readOnly);
    QVERIFY(mount.freeBytes > 0);
}

QTEST_GUILESS_MAIN(MountInfoTest)
#include "tst_mountinfo.moc"
