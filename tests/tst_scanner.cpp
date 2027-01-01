// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/library.h"
#include "core/mountinfo.h"
#include "core/scanner.h"
#include "core/vdf.h"

#include "test_helpers.h"

#include <QDir>
#include <QTemporaryDir>
#include <QtTest>

using namespace slm;

class ScannerTest : public QObject
{
    Q_OBJECT
private slots:
    void classifiesProtonAndSteamVrWithoutFalsePositives();
    void mixedCaseVdfAndCompatMapping();
    void detectSteamRootsLabelsSnap();
    void unavailableLibrarySkipsCompatDataWarnings();
};

void ScannerTest::classifiesProtonAndSteamVrWithoutFalsePositives()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steam = temp.path() + QStringLiteral("/steam");
    const QString library = temp.path() + QStringLiteral("/library");
    QDir().mkpath(steam + QStringLiteral("/steamapps"));
    QDir().mkpath(library + QStringLiteral("/steamapps/common"));

    struct Entry
    {
        quint32 appId;
        QString name;
        QString installDir;
        GameCategory expected;
    };
    const QVector<Entry> entries = {
        {2180100, QStringLiteral("Proton Hotfix"), QStringLiteral("Proton Hotfix"),
         GameCategory::SystemComponent},
        {1887720, QStringLiteral("Proton 7.0"), QStringLiteral("Proton 7.0"),
         GameCategory::SystemComponent},
        {250820, QStringLiteral("SteamVR"), QStringLiteral("SteamVR"),
         GameCategory::SystemComponent},
        {9000001, QStringLiteral("Proton 11.0"), QStringLiteral("Proton 11.0"),
         GameCategory::SystemComponent},
        {9000002, QStringLiteral("Proton - Experimental"), QStringLiteral("Proton - Experimental"),
         GameCategory::SystemComponent},
        {9000003, QStringLiteral("Proton Next"), QStringLiteral("Proton Next"),
         GameCategory::SystemComponent},
        {9000004, QStringLiteral("Proton 9.0 (Beta)"), QStringLiteral("Proton 9.0"),
         GameCategory::SystemComponent},
        {9000005, QStringLiteral("SteamVR"), QStringLiteral("SteamVR"),
         GameCategory::SystemComponent},
        {9000006, QStringLiteral("Proton BattlEye Runtime"), QStringLiteral("Proton BattlEye Runtime"),
         GameCategory::SystemComponent},
        // Unrelated games that share prefixes/words with system tools must stay Games.
        {9000101, QStringLiteral("Proton Bus Simulator"), QStringLiteral("Proton Bus Simulator"),
         GameCategory::Game},
        {9000102, QStringLiteral("Proton Pulse"), QStringLiteral("Proton Pulse"),
         GameCategory::Game},
        {9000103, QStringLiteral("Protonwar"), QStringLiteral("Protonwar"),
         GameCategory::Game},
        {9000104, QStringLiteral("Proton 2099"), QStringLiteral("Proton 2099"),
         GameCategory::Game},
        {9000105, QStringLiteral("SteamVR Adventure"), QStringLiteral("SteamVR Adventure"),
         GameCategory::Game},
    };

    QVector<quint32> appIds;
    for (const Entry &entry : entries) {
        appIds.append(entry.appId);
        QDir().mkpath(library + QStringLiteral("/steamapps/common/") + entry.installDir);
        QVERIFY(testutil::writeFile(
            library + QStringLiteral("/steamapps/appmanifest_%1.acf").arg(entry.appId),
            testutil::manifestText(entry.appId, entry.name, entry.installDir).toUtf8()));
    }
    QVERIFY(testutil::writeFile(
        steam + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steam, {{library, appIds}}).toUtf8()));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steam, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    for (const Entry &entry : entries) {
        const Game *game = scan.findGame(entry.appId);
        QVERIFY2(game != nullptr, qPrintable(entry.name));
        QCOMPARE(game->category, entry.expected);
    }
}

void ScannerTest::mixedCaseVdfAndCompatMapping()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steam = temp.path() + QStringLiteral("/steam");
    const QString libA = temp.path() + QStringLiteral("/libA");
    const QString libB = temp.path() + QStringLiteral("/libB");
    QDir().mkpath(steam + QStringLiteral("/steamapps"));
    QDir().mkpath(steam + QStringLiteral("/config"));
    QDir().mkpath(libA + QStringLiteral("/steamapps/common/Test Game"));
    QDir().mkpath(libB + QStringLiteral("/steamapps"));

    const QString vdfPath = steam + QStringLiteral("/steamapps/libraryfolders.vdf");
    const QString vdfText = QStringLiteral(
                                "\"LibraryFolders\"\n"
                                "{\n"
                                "\t\"0\"\n\t{\n\t\t\"Path\"\t\t\"%1\"\n\t\t\"Apps\"\n\t\t{\n\t\t}\n\t}\n"
                                "\t\"1\"\n\t{\n\t\t\"Path\"\t\t\"%2\"\n\t\t\"Apps\"\n\t\t{\n"
                                "\t\t\t\"12345\"\t\t\"1024\"\n"
                                "\t\t}\n\t}\n"
                                "\t\"2\"\n\t{\n\t\t\"Path\"\t\t\"%3\"\n\t\t\"Apps\"\n\t\t{\n\t\t}\n\t}\n"
                                "}\n")
                                .arg(steam, libA, libB);
    QVERIFY(testutil::writeFile(vdfPath, vdfText.toUtf8()));
    QVERIFY(testutil::writeFile(
        libA + QStringLiteral("/steamapps/appmanifest_12345.acf"),
        testutil::manifestText(12345, QStringLiteral("Test Game"), QStringLiteral("Test Game")).toUtf8()));
    QVERIFY(testutil::writeFile(
        steam + QStringLiteral("/config/config.vdf"),
        QByteArray(R"//("InstallConfigStore"
{
	"Software"
	{
		"Valve"
		{
			"Steam"
			{
				"compattoolmapping"
				{
					"12345"
					{
						"NAME"		"proton_experimental"
					}
				}
			}
		}
	}
}
)//")));

    const MountTable mounts = MountTable::fromMounts({testutil::makeMount(temp.path())});
    QString error;
    const SteamScan scan = scanSteam({steam, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const Game *game = scan.findGame(12345);
    QVERIFY(game != nullptr);
    QCOMPARE(game->runtime, RuntimeKind::Proton);
    QCOMPARE(game->protonVersion, QStringLiteral("Proton Experimental"));

    LibraryFoldersFile file;
    QVERIFY2(file.load(vdfPath, &error), qPrintable(error));
    QVERIFY2(file.moveApp(12345, libA, libB, 1024, &error), qPrintable(error));
    QVERIFY2(file.save(&error), qPrintable(error));
    const QByteArray saved = testutil::readFile(vdfPath);
    QVERIFY(saved.contains("\"LibraryFolders\""));
    QVERIFY(saved.contains("\"Path\""));
    QVERIFY(saved.contains("\"Apps\""));
}

void ScannerTest::detectSteamRootsLabelsSnap()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString snapRoot = temp.path() + QStringLiteral("/snap/steam/common/.local/share/Steam");
    QDir().mkpath(snapRoot + QStringLiteral("/steamapps"));

    QStringList notes;
    const QVector<SteamRoot> roots = detectSteamRoots(snapRoot, &notes);
    QVERIFY(!roots.isEmpty());
    QCOMPARE(roots.first().path, canonicalOrAbsolute(snapRoot));
    QCOMPARE(roots.first().kind, InstallKind::Snap);

    bool foundSnapNote = false;
    for (const QString &note : notes) {
        if (note.contains(roots.first().path)) {
            QVERIFY2(note.contains(QStringLiteral("(Snap)")), qPrintable(note));
            QVERIFY(!note.contains(QStringLiteral("(native)")));
            foundSnapNote = true;
        }
    }
    QVERIFY(foundSnapNote);
}

void ScannerTest::unavailableLibrarySkipsCompatDataWarnings()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steam = temp.path() + QStringLiteral("/steam");
    const QString missingNtfs = temp.path() + QStringLiteral("/missing-ntfs");
    QDir().mkpath(steam + QStringLiteral("/steamapps"));
    QVERIFY(testutil::writeFile(
        steam + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steam, {{missingNtfs, {12345}}}).toUtf8()));

    MountInfo ntfsMount =
        testutil::makeMount(missingNtfs, QStringLiteral("ntfs3"), FsClass::Ntfs);
    const MountTable mounts =
        MountTable::fromMounts({testutil::makeMount(temp.path()), ntfsMount});
    QString error;
    const SteamScan scan = scanSteam({steam, InstallKind::Native}, mounts, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    bool sawMissing = false;
    for (const Issue &issue : scan.issues) {
        if (issue.code == QStringLiteral("library-missing")
            || issue.code == QStringLiteral("steamapps-missing")) {
            sawMissing = true;
        }
        QVERIFY2(issue.code != QStringLiteral("compatdata-missing"), qPrintable(issue.message));
        QVERIFY2(issue.code != QStringLiteral("compatdata-broken"), qPrintable(issue.message));
    }
    QVERIFY(sawMissing);
    QVERIFY(scan.games.isEmpty());
}

QTEST_GUILESS_MAIN(ScannerTest)
#include "tst_scanner.moc"
