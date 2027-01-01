// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/doctor.h"
#include "core/process_check.h"
#include "core/library.h"
#include "core/mountinfo.h"

#include "test_helpers.h"

#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <sys/stat.h>
#include <QTemporaryDir>
#include <QtTest>

#include <unistd.h>

using namespace slm;

class DoctorTest : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase();
    void createsMissingSymlink();
    void replacesEmptyDirectory();
    void refusesNonEmptyDirectory();
    void refusesWindowsTarget();
    void sameTargetIsNoOp();
    void refusesNestedOrReplacedTarget();
    void refusesMissingDescendantUnderSymlinkToWindows();
    void refusesBrokenSymlinkAncestorInTarget();
    void refusesReadOnlyNetworkAndVolatileTargets_data();
    void refusesReadOnlyNetworkAndVolatileTargets();
    void refusesHiddenAndSystemFilesInOldTargetAndRealDir();
    void validatesCurrentOnDiskStateNotStaleLibrary();
    void preservesExistingLinkOnFailureAndReplacesAtomically();
};

static Library makeLibrary(const QString &path)
{
    Library library;
    library.path = QDir::cleanPath(path);
    library.rawPath = library.path;
    library.mount = testutil::makeMount(path);
    library.compatdata = inspectCompatData(library, MountTable::fromMounts({library.mount}));
    return library;
}

void DoctorTest::initTestCase()
{
    if (::geteuid() == 0)
        QSKIP("Doctor write tests must run as a normal user");
    slm::setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
        return slm::ProcessUsage{};
    });
}

void DoctorTest::createsMissingSymlink()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps"));
    Library library = makeLibrary(libraryPath);
    const QString target = temp.path() + QStringLiteral("/prefixes");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    QVERIFY2(NtfsDoctor::fixCompatData(library, target, mounts, true, &error), qPrintable(error));
    QVERIFY(QFileInfo(library.compatdataPath()).isSymLink());
    QCOMPARE(QFileInfo(library.compatdataPath()).symLinkTarget(), target);
}

void DoctorTest::replacesEmptyDirectory()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps/compatdata"));
    Library library = makeLibrary(libraryPath);
    QCOMPARE(library.compatdata.state, CompatDataState::Directory);
    const QString target = temp.path() + QStringLiteral("/prefixes");
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    QVERIFY2(NtfsDoctor::fixCompatData(library, target, mounts, true, &error), qPrintable(error));
    QVERIFY(QFileInfo(library.compatdataPath()).isSymLink());
}

void DoctorTest::refusesNonEmptyDirectory()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps/compatdata/12345"));
    Library library = makeLibrary(libraryPath);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(library, temp.path() + QStringLiteral("/prefixes"), mounts,
                                       true, &error));
    QVERIFY(error.contains(QStringLiteral("non-empty")));
}

void DoctorTest::refusesWindowsTarget()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps"));
    Library library = makeLibrary(libraryPath);
    MountInfo windows = testutil::makeMount(temp.path() + QStringLiteral("/ntfs"),
                                            QStringLiteral("ntfs3"), FsClass::Ntfs);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path()), windows});
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(library, temp.path() + QStringLiteral("/ntfs/prefixes"),
                                       mounts, true, &error));
    QVERIFY(error.contains(QStringLiteral("Linux filesystem")));
}

void DoctorTest::refusesNestedOrReplacedTarget()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto old = temp.filePath("old");
    const auto lib = temp.filePath("library");
    const auto path = lib + "/steamapps/compatdata";
    QVERIFY(QDir().mkpath(old));
    QVERIFY(testutil::createSymlink(old, path));
    const auto library = makeLibrary(lib);
    const auto mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    for (const auto &target : {path + "/child", old + "/child", QString()}) {
        QVERIFY(!NtfsDoctor::fixCompatData(library, target, mounts, true, &error));
        QCOMPARE(QFileInfo(path).symLinkTarget(), old);
        QVERIFY(!QFileInfo::exists(old + "/child"));
    }
    QVERIFY(QFile::remove(path));
    QVERIFY(testutil::writeFile(path, "keep"));
    QVERIFY(!NtfsDoctor::fixCompatData(library, temp.filePath("other"), mounts, true, &error));
    QCOMPARE(testutil::readFile(path), QByteArray("keep"));
}

void DoctorTest::sameTargetIsNoOp()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    const QString target = temp.path() + QStringLiteral("/prefixes");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps"));
    QDir().mkpath(target);
    QVERIFY(testutil::createSymlink(target, libraryPath + QStringLiteral("/steamapps/compatdata")));
    Library library = makeLibrary(libraryPath);
    QCOMPARE(library.compatdata.state, CompatDataState::Symlink);
    struct stat before {};
    QCOMPARE(::lstat(QFile::encodeName(library.compatdataPath()).constData(), &before), 0);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    QVERIFY2(NtfsDoctor::fixCompatData(library, target, mounts, true, &error), qPrintable(error));
    struct stat after {};
    QCOMPARE(::lstat(QFile::encodeName(library.compatdataPath()).constData(), &after), 0);
    QCOMPARE(after.st_ino, before.st_ino);
    QCOMPARE(QFileInfo(library.compatdataPath()).symLinkTarget(), target);
}

void DoctorTest::refusesMissingDescendantUnderSymlinkToWindows()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    const QString ntfsDir = temp.path() + QStringLiteral("/ntfs");
    const QString aliasLink = temp.path() + QStringLiteral("/ext4-alias");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps"));
    QDir().mkpath(ntfsDir);
    QVERIFY(testutil::createSymlink(ntfsDir, aliasLink));
    Library library = makeLibrary(libraryPath);
    MountInfo windows = testutil::makeMount(ntfsDir, QStringLiteral("ntfs3"), FsClass::Ntfs);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path()), windows});
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(library, aliasLink + QStringLiteral("/missing/prefixes"),
                                       mounts, true, &error));
    QVERIFY2(error.contains(QStringLiteral("Linux filesystem")), qPrintable(error));
    QVERIFY(!QFileInfo::exists(library.compatdataPath()));
    QVERIFY(!QFileInfo::exists(ntfsDir + QStringLiteral("/missing")));
}

void DoctorTest::refusesBrokenSymlinkAncestorInTarget()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    const QString broken = temp.path() + QStringLiteral("/broken-link");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps"));
    QVERIFY(testutil::createSymlink(temp.path() + QStringLiteral("/does-not-exist"), broken));
    Library library = makeLibrary(libraryPath);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(library, broken + QStringLiteral("/prefixes"),
                                       mounts, true, &error));
    QVERIFY2(error.contains(QStringLiteral("symlink")), qPrintable(error));
}

void DoctorTest::refusesReadOnlyNetworkAndVolatileTargets_data()
{
    QTest::addColumn<QString>("fsType");
    QTest::addColumn<int>("fsClass");
    QTest::addColumn<bool>("readOnly");
    QTest::addColumn<QString>("expectedSubstring");
    QTest::newRow("read-only") << QStringLiteral("ext4") << static_cast<int>(FsClass::Posix)
                               << true << QStringLiteral("read-only");
    QTest::newRow("network-nfs4") << QStringLiteral("nfs4") << static_cast<int>(FsClass::Network)
                                  << false << QStringLiteral("network");
    QTest::newRow("volatile-tmpfs") << QStringLiteral("tmpfs") << static_cast<int>(FsClass::Posix)
                                    << false << QStringLiteral("volatile");
    QTest::newRow("volatile-overlay") << QStringLiteral("overlay") << static_cast<int>(FsClass::Posix)
                                      << false << QStringLiteral("volatile");
    QTest::newRow("volatile-ramfs") << QStringLiteral("ramfs") << static_cast<int>(FsClass::Other)
                                    << false << QStringLiteral("volatile");
    QTest::newRow("other-autofs") << QStringLiteral("autofs") << static_cast<int>(FsClass::Other)
                                  << false << QStringLiteral("local Linux");
}

void DoctorTest::refusesReadOnlyNetworkAndVolatileTargets()
{
    QFETCH(QString, fsType);
    QFETCH(int, fsClass);
    QFETCH(bool, readOnly);
    QFETCH(QString, expectedSubstring);

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    const QString mountDir = temp.path() + QStringLiteral("/special");
    const QString aliasLink = temp.path() + QStringLiteral("/alias");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps"));
    QDir().mkpath(mountDir);
    QVERIFY(testutil::createSymlink(mountDir, aliasLink));

    Library library = makeLibrary(libraryPath);
    MountInfo special = testutil::makeMount(mountDir, fsType, static_cast<FsClass>(fsClass));
    special.readOnly = readOnly;
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path()), special});
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(library, aliasLink + QStringLiteral("/new/compatdata"),
                                       mounts, true, &error));
    QVERIFY2(error.contains(expectedSubstring, Qt::CaseInsensitive), qPrintable(error));
    QVERIFY(!QFileInfo::exists(library.compatdataPath()));
}

void DoctorTest::refusesHiddenAndSystemFilesInOldTargetAndRealDir()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});

    // 1. Existing symlink target containing only a hidden file.
    const QString lib1 = temp.path() + QStringLiteral("/lib1");
    const QString old1 = temp.path() + QStringLiteral("/old1");
    QDir().mkpath(lib1 + QStringLiteral("/steamapps"));
    QVERIFY(testutil::writeFile(old1 + QStringLiteral("/.hidden-state"), "keep"));
    QVERIFY(testutil::createSymlink(old1, lib1 + QStringLiteral("/steamapps/compatdata")));
    Library library1 = makeLibrary(lib1);
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(library1, temp.path() + QStringLiteral("/new1"),
                                       mounts, true, &error));
    QVERIFY(QFileInfo(library1.compatdataPath()).isSymLink());
    QCOMPARE(QFileInfo(library1.compatdataPath()).symLinkTarget(), old1);

    // 2. Existing symlink target containing only a dangling symlink (system entry).
    const QString lib2 = temp.path() + QStringLiteral("/lib2");
    const QString old2 = temp.path() + QStringLiteral("/old2");
    QDir().mkpath(lib2 + QStringLiteral("/steamapps"));
    QDir().mkpath(old2);
    QVERIFY(testutil::createSymlink(QStringLiteral("/nonexistent/dangling"),
                                    old2 + QStringLiteral("/dangling")));
    QVERIFY(testutil::createSymlink(old2, lib2 + QStringLiteral("/steamapps/compatdata")));
    Library library2 = makeLibrary(lib2);
    QVERIFY(!NtfsDoctor::fixCompatData(library2, temp.path() + QStringLiteral("/new2"),
                                       mounts, true, &error));
    QCOMPARE(QFileInfo(library2.compatdataPath()).symLinkTarget(), old2);

    // 3. Real compatdata directory containing only a hidden file or dangling symlink.
    const QString lib3 = temp.path() + QStringLiteral("/lib3");
    QVERIFY(testutil::writeFile(lib3 + QStringLiteral("/steamapps/compatdata/.hidden"), "x"));
    Library library3 = makeLibrary(lib3);
    QVERIFY(!NtfsDoctor::fixCompatData(library3, temp.path() + QStringLiteral("/new3"),
                                       mounts, true, &error));
    QVERIFY(error.contains(QStringLiteral("non-empty")));
    QVERIFY(QFileInfo::exists(lib3 + QStringLiteral("/steamapps/compatdata/.hidden")));

    const QString lib4 = temp.path() + QStringLiteral("/lib4");
    QDir().mkpath(lib4 + QStringLiteral("/steamapps/compatdata"));
    QVERIFY(testutil::createSymlink(QStringLiteral("/nonexistent/dangling"),
                                    lib4 + QStringLiteral("/steamapps/compatdata/dangling")));
    Library library4 = makeLibrary(lib4);
    QVERIFY(!NtfsDoctor::fixCompatData(library4, temp.path() + QStringLiteral("/new4"),
                                       mounts, true, &error));
    QVERIFY(error.contains(QStringLiteral("non-empty")));
    QVERIFY(pathExistsNoFollow(lib4 + QStringLiteral("/steamapps/compatdata/dangling")));
}

void DoctorTest::validatesCurrentOnDiskStateNotStaleLibrary()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    QDir().mkpath(libraryPath + QStringLiteral("/steamapps"));
    Library staleLibrary = makeLibrary(libraryPath);
    QCOMPARE(staleLibrary.compatdata.state, CompatDataState::Missing);

    // Populate compatdata AFTER scanning the library so staleLibrary is outdated.
    QVERIFY(testutil::writeFile(
        libraryPath + QStringLiteral("/steamapps/compatdata/.late-prefix"), "data"));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(staleLibrary, temp.path() + QStringLiteral("/prefixes"),
                                       mounts, true, &error));
    QVERIFY2(error.contains(QStringLiteral("non-empty")), qPrintable(error));
    QVERIFY(QFileInfo::exists(libraryPath + QStringLiteral("/steamapps/compatdata/.late-prefix")));
}

void DoctorTest::preservesExistingLinkOnFailureAndReplacesAtomically()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString libraryPath = temp.path() + QStringLiteral("/lib");
    const QString steamapps = libraryPath + QStringLiteral("/steamapps");
    const QString oldTarget = temp.path() + QStringLiteral("/old-empty");
    const QString newTarget = temp.path() + QStringLiteral("/new-target");
    QDir().mkpath(steamapps);
    QDir().mkpath(oldTarget);
    QVERIFY(testutil::createSymlink(oldTarget, steamapps + QStringLiteral("/compatdata")));
    Library library = makeLibrary(libraryPath);
    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});

    // Make steamapps read-only so creating the replacement link fails; the
    // existing compatdata symlink must remain intact.
    QCOMPARE(::chmod(QFile::encodeName(steamapps).constData(), 0500), 0);
    const auto restorePerms = qScopeGuard([&] {
        ::chmod(QFile::encodeName(steamapps).constData(), 0700);
    });
    QString error;
    QVERIFY(!NtfsDoctor::fixCompatData(library, newTarget, mounts, true, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(QFileInfo(library.compatdataPath()).isSymLink());
    QCOMPARE(QFileInfo(library.compatdataPath()).symLinkTarget(), oldTarget);

    // Restore write permission and verify atomic replacement succeeds cleanly.
    QCOMPARE(::chmod(QFile::encodeName(steamapps).constData(), 0700), 0);
    QVERIFY2(NtfsDoctor::fixCompatData(library, newTarget, mounts, true, &error), qPrintable(error));
    QVERIFY(QFileInfo(library.compatdataPath()).isSymLink());
    QCOMPARE(QFileInfo(library.compatdataPath()).symLinkTarget(), newTarget);
    const QStringList stray = QDir(steamapps).entryList(
        {QStringLiteral(".slm-compatdata-*")},
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    QVERIFY(stray.isEmpty());
}

QTEST_GUILESS_MAIN(DoctorTest)
#include "tst_doctor.moc"
