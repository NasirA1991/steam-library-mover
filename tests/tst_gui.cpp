// SPDX-License-Identifier: GPL-3.0-or-later
#include "gui/dragsupport.h"
#include "gui/gamemodel.h"
#include "gui/gamegrid.h"
#include <QMenu>
#include <QContextMenuEvent>
#include "gui/mainwindow.h"
#include "gui/reviewdialog.h"
#include "gui/uiformat.h"
#include "core/scancache.h"
#include "core/executor.h"
#include "core/scanner.h"
#include "core/planner.h"
#include <QScopeGuard>

#include "core/process_check.h"

#include "test_helpers.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFrame>
#include <QMimeData>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QHeaderView>
#include <QProgressBar>
#include "gui/theme.h"
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSemaphore>
#include <QSettings>
#include <QStandardItemModel>
#include <QThread>
#include <QTableView>
#include <QTableWidget>
#include <QTextBrowser>
#include <QToolButton>
#include <QTimer>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <memory>

#include <unistd.h>

class GuiTest : public QObject
{
    Q_OBJECT
private:
    std::unique_ptr<QTemporaryDir> m_configDir;

private slots:
    void initTestCase();
    void closeDuringBackgroundWork();
    void closeDuringActiveMove_data();
    void closeDuringActiveMove();
    void startupAndSelection();
    void checkboxesDetailsAndTransferStrip();
    void gridAndFilteredSelection();
    void themeRefreshKeepsDriveIcons();
    void capacityShortfall();
    void gridActions();
    void duplicateDriveLabels();
    void dragDropTarget();
    void healthDialogOpens();
    void recoverInterruptedMove_data();
    void recoverInterruptedMove();
    void batchMoveFlow();
    void batchMoveUsesFreshMountsBetweenGames();
    void restoreDriveSortModeDoesNotCrash();
    void reviewDialogRecomputesSpaceAndKeepBackup();
    void unavailableLibraryDisabledInUi();
    void cachedStartupSuppressesUnverifiedSpace();
};

void GuiTest::initTestCase()
{
    if (::geteuid() == 0)
        QSKIP("GUI move tests must run as a normal user");
    m_configDir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_configDir->isValid());
    qputenv("XDG_CONFIG_HOME", m_configDir->path().toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_configDir->path());
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, m_configDir->path());
    QCoreApplication::setOrganizationName(QStringLiteral("SteamLibraryMoverTests"));
    QCoreApplication::setApplicationName(QStringLiteral("tst_gui"));
    slm::setProcessInspectorForTesting([](const QStringList &, const QStringList &) { return slm::ProcessUsage{}; });
}

void GuiTest::closeDuringBackgroundWork()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");

    QSemaphore release;
    MainWindow window;
    window.show();
    // Simulate slow I/O that cannot return until after the close request.
    auto *worker = QThread::create([&release] { release.tryAcquire(1, 3000); });
    worker->setParent(&window);
    worker->start();
    const bool closedImmediately = window.close();
    const bool interrupted = worker->isInterruptionRequested();
    release.release();
    QVERIFY(worker->wait(4000));
    QVERIFY(!closedImmediately);
    QVERIFY(interrupted);
    QTRY_VERIFY(!window.isVisible());
}

void GuiTest::startupAndSelection()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");

    MainWindow window;
    window.show();
    auto *table = window.findChild<QTableView *>();
    QVERIFY(table);
    QTRY_VERIFY_WITH_TIMEOUT(table->model()
                                 && table->model()->rowCount() > 0,
                             8000);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);
    QCOMPARE(table->model()->rowCount(), 1);
    auto *search = window.findChild<QLineEdit *>(QStringLiteral("search"));
    QVERIFY(search);
    table->setFocus();
    QTest::keyClick(table, Qt::Key_F, Qt::ControlModifier);
    QTRY_VERIFY(search->hasFocus());
    QTest::keyClicks(search, "missing game");
    QCOMPARE(table->model()->rowCount(), 0);
    QTest::keyClick(search, Qt::Key_Escape);
    QVERIFY(search->text().isEmpty());
    QCOMPARE(table->model()->rowCount(), 1);
    auto *model = qobject_cast<GameTableModel *>(table->model());
    QCOMPARE(model->index(0, GameTableModel::StatusColumn).data().toString(), QString());
    QVERIFY(model);
    model->setRuntimeFilter(GameTableModel::RuntimeFilter::Proton);
    QCOMPARE(model->rowCount(), 0);
    model->setRuntimeFilter(GameTableModel::RuntimeFilter::Native);
    QCOMPARE(model->rowCount(), 0);
    model->setRuntimeFilter(GameTableModel::RuntimeFilter::Auto);
    QCOMPARE(model->rowCount(), 1);
    model->setStatusFilter(GameTableModel::StatusFilter::Blocked);
    QCOMPARE(model->rowCount(), 0);
    model->setStatusFilter(GameTableModel::StatusFilter::All);
    QCOMPARE(model->rowCount(), 1);

    const QModelIndex driveIndex =
        table->model()->index(0, GameTableModel::DriveColumn);
    QVERIFY(!driveIndex.data(Qt::DisplayRole).toString().isEmpty());
    QVERIFY(driveIndex.data(Qt::ToolTipRole).toString().contains(QStringLiteral("libraryA")));
    QComboBox *destination = nullptr;
    for (QComboBox *combo : window.findChildren<QComboBox *>()) {
        if (combo->findData(slm::canonicalOrAbsolute(destLibrary)) >= 0) {
            destination = combo;
            break;
        }
    }
    QVERIFY(destination);
    QCOMPARE(destination->currentData().toString(), QString());
    table->selectRow(0);
    QVERIFY(!window.findChild<QPushButton *>()->isEnabled());
    destination->setCurrentIndex(
        destination->findData(slm::canonicalOrAbsolute(destLibrary)));
    QTRY_VERIFY(window.findChild<QPushButton *>()
                && window.findChild<QPushButton *>()->isEnabled());
    QVERIFY(destination->currentText().contains(QStringLiteral("free")));
    bool sizeDetailsReady = false;
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
            for (QLabel *label : window.findChildren<QLabel *>()) {
                if (label->text().contains(QStringLiteral("prefix"))
                    && !label->text().contains(QStringLiteral("calculating"))) {
                    sizeDetailsReady = true;
                    return true;
                }
            }
            return false;
        }(),
        5000);
    QVERIFY(sizeDetailsReady);
    QVERIFY(window.grab().save(QDir::currentPath() + QStringLiteral("/tst_gui.png")));
    window.close();
    QVERIFY(QFileInfo::exists(
        slm::ScanCache::cachePath({steamRoot, slm::InstallKind::Native})));
}


void GuiTest::checkboxesDetailsAndTransferStrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");

    MainWindow window;
    window.show();
    auto *table = window.findChild<QTableView *>();
    QVERIFY(table);
    QTRY_VERIFY_WITH_TIMEOUT(table->model() && table->model()->rowCount() == 1, 8000);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);
    auto *model = qobject_cast<GameTableModel *>(table->model());
    QVERIFY(model);

    const QModelIndex check = model->index(0, GameTableModel::CheckColumn);
    QCOMPARE(check.data(Qt::CheckStateRole).toInt(), static_cast<int>(Qt::Unchecked));
    table->scrollTo(check);
    const auto indicatorPoint = [&]() {
        const QRect rect = table->visualRect(check);
        return QPoint(rect.left() + 9, rect.center().y());
    };
    QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::NoModifier, indicatorPoint());
    QTRY_COMPARE(check.data(Qt::CheckStateRole).toInt(), static_cast<int>(Qt::Checked));
    QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::NoModifier, indicatorPoint());
    QTRY_COMPARE(check.data(Qt::CheckStateRole).toInt(), static_cast<int>(Qt::Unchecked));
    QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::NoModifier, indicatorPoint());
    QTRY_COMPARE(check.data(Qt::CheckStateRole).toInt(), static_cast<int>(Qt::Checked));

    auto *summary = window.findChild<QLabel *>(QStringLiteral("transferSummary"));
    QVERIFY(summary);
    QVERIFY(summary->text().contains(QStringLiteral("1 game selected")));
    auto *full = window.findChild<QLabel *>(QStringLiteral("detailsFull"));
    auto *toggle = window.findChild<QToolButton *>(QStringLiteral("detailsToggle"));
    QVERIFY(full && toggle);
    QVERIFY(!full->isVisible());
    toggle->click();
    QTRY_VERIFY(full->isVisible());
    toggle->click();
    QTRY_VERIFY(!full->isVisible());

    QVERIFY(model->setData(check, Qt::Unchecked, Qt::CheckStateRole));
    QCOMPARE(model->checkedAppIds().size(), 0);
    QVERIFY(summary->text().contains(QStringLiteral("Select games")));

    QVERIFY(model->setData(check, Qt::Checked, Qt::CheckStateRole));
    QCOMPARE(model->checkedAppIds().size(), 1);
    QVERIFY(summary->text().contains(QStringLiteral("1 game selected")));

    QComboBox *destination = nullptr;
    for (QComboBox *combo : window.findChildren<QComboBox *>()) {
        if (combo->findData(slm::canonicalOrAbsolute(destLibrary)) >= 0) {
            destination = combo;
            break;
        }
    }
    QVERIFY(destination);
    destination->setCurrentIndex(destination->findData(slm::canonicalOrAbsolute(destLibrary)));
    auto *review = window.findChild<QPushButton *>(QStringLiteral("reviewButton"));
    QVERIFY(review);
    QTRY_VERIFY(review->isEnabled());

    auto *clear = window.findChild<QToolButton *>(QStringLiteral("clearSelection"));
    QVERIFY(clear);
    clear->click();
    QCOMPARE(model->checkedAppIds().size(), 0);
    QVERIFY(summary->text().contains(QStringLiteral("Select games")));
    window.close();
}

void GuiTest::duplicateDriveLabels()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto root = testutil::makeFixtureSteam(temp);
    qputenv("SLM_STEAM_ROOT", root.toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath("cache").toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    const auto a = temp.filePath("a/Games");
    const auto b = temp.filePath("b/Games");
    QVERIFY(QDir().mkpath(a + "/steamapps"));
    QVERIFY(QDir().mkpath(b + "/steamapps"));
    auto vdf = testutil::libraryFoldersText(root, {{a, {}}, {b, {}}});
    vdf.replace("\"label\"\t\t\"\"", "\"label\"\t\t\"SSD\"");
    QVERIFY(testutil::writeFile(root + "/steamapps/libraryfolders.vdf", vdf.toUtf8()));
    MainWindow window;
    window.show();
    auto *dest = window.findChild<QComboBox *>("destination");
    QVERIFY(dest);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning() && dest->count() == 4, 8000);
    const auto first = dest->itemText(dest->findData(a));
    const auto second = dest->itemText(dest->findData(b));
    QVERIFY(first != second);
    QVERIFY(first.contains(" (2)") || second.contains(" (2)"));
}

void GuiTest::gridActions()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STEAM_ROOT", testutil::makeFixtureSteam(temp).toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath("cache").toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    MainWindow window;
    window.show();
    auto *grid = window.findChild<GameGrid *>("gameGrid");
    QVERIFY(grid && grid->dragEnabled());
    window.findChild<QToolButton *>("gridView")->click();
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning() && grid->model()->rowCount() == 1, 8000);
    const auto tile = grid->model()->index(0, GameTableModel::NameColumn);
    QTRY_VERIFY(grid->visualRect(tile).isValid());
    const auto point = grid->visualRect(tile).center();
    bool hasOpenFolder = false;
    QTimer::singleShot(0, &window, [&] {
        if (auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget())) {
            for (auto *action : menu->actions())
                hasOpenFolder |= action->text() == "Open install folder";
            menu->close();
        }
    });
    QContextMenuEvent context(QContextMenuEvent::Mouse, point, grid->viewport()->mapToGlobal(point));
    QApplication::sendEvent(grid->viewport(), &context);
    QVERIFY(hasOpenFolder);
    QCOMPARE(tile.siblingAtColumn(0).data(Qt::CheckStateRole).toInt(), int(Qt::Unchecked));
    QSignalSpy review(grid, &GameGrid::reviewRequested);
    const auto closePrompt = [] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            box->accept();
    };
    QTest::mouseClick(grid->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    QTimer::singleShot(0, &window, closePrompt);
    QTest::mouseDClick(grid->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    QTest::mouseRelease(grid->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    QCOMPARE(review.count(), 1);
    QCOMPARE(tile.siblingAtColumn(0).data(Qt::CheckStateRole).toInt(), int(Qt::Checked));
    QTimer::singleShot(0, &window, closePrompt);
    QTest::keyClick(grid, Qt::Key_Return);
    QCOMPARE(review.count(), 2);
    window.findChild<QToolButton *>("listView")->click();
}

void GuiTest::capacityShortfall()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STEAM_ROOT", testutil::makeFixtureSteam(temp).toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath("cache").toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    QVERIFY(testutil::writeFile(temp.filePath("libraryA/steamapps/appmanifest_12345.acf"),
        testutil::manifestText(12345, "Test Game", "Test Game", 4, 1ULL << 60).toUtf8()));
    MainWindow window;
    window.show();
    auto *table = window.findChild<QTableView *>("gameTable");
    auto *dest = window.findChild<QComboBox *>("destination");
    auto *projection = window.findChild<QLabel *>("transferProjection");
    auto *review = window.findChild<QPushButton *>("reviewButton");
    QVERIFY(table && dest && projection && review);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning() && table->model()->rowCount() == 1, 8000);
    dest->setCurrentIndex(dest->findData(temp.filePath("libraryB")));
    table->selectRow(0);
    QVERIFY2(projection->text().contains("short by"), qPrintable(projection->text()));
    QVERIFY(!review->isEnabled());
    window.findChild<QToolButton *>("clearSelection")->click();
    QVERIFY(projection->text().contains("free"));
}

void GuiTest::themeRefreshKeepsDriveIcons()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("SLM_STEAM_ROOT", testutil::makeFixtureSteam(temp).toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath("cache").toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    MainWindow window;
    window.show();
    auto *list = window.findChild<QListWidget *>("libraryList");
    auto *dest = window.findChild<QComboBox *>("destination");
    QVERIFY(list && dest);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning() && list->count() > 1, 8000);
    dest->setCurrentIndex(1);
    const auto path = dest->currentData();
    for (auto theme : {ui::Theme::Dark, ui::Theme::Light, ui::Theme::System}) {
        const auto key = dest->itemIcon(1).cacheKey();
        ui::applyTheme(theme);
        QVERIFY(QMetaObject::invokeMethod(&window, "refreshTheme"));
        QVERIFY(!list->item(1)->icon().isNull());
        QCOMPARE(dest->currentData(), path);
        QVERIFY(!dest->itemIcon(1).isNull());
        QVERIFY(key != dest->itemIcon(1).cacheKey());
    }
}

void GuiTest::gridAndFilteredSelection()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString root = testutil::makeFixtureSteam(temp);
    qputenv("SLM_STEAM_ROOT", root.toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath("cache").toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    const QString library = temp.filePath("libraryA/steamapps");
    QVERIFY(testutil::writeFile(library + "/common/Second/file", "demo"));
    QVERIFY(testutil::writeFile(library + "/appmanifest_12346.acf",
                                testutil::manifestText(12346, "Second", "Second", 4, 4).toUtf8()));
    QSettings().setValue("window/grid", false);
    {
        MainWindow window;
        window.show();
        auto *table = window.findChild<QTableView *>("gameTable");
        auto *grid = window.findChild<QListView *>("gameGrid");
        auto *search = window.findChild<QLineEdit *>("search");
        auto *gridButton = window.findChild<QToolButton *>("gridView");
        auto *listButton = window.findChild<QToolButton *>("listView");
        auto *summary = window.findChild<QLabel *>("transferSummary");
        auto *count = window.findChild<QLabel *>("selectionCount");
        QVERIFY(table && grid && search && gridButton && listButton && summary && count);
        QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning() && table->model()->rowCount() == 2, 8000);
        auto *model = qobject_cast<GameTableModel *>(table->model());
        QVERIFY(model && grid->model() == model);
        gridButton->click();
        QVERIFY(grid->isVisible());
        const auto first = model->index(0, GameTableModel::NameColumn);
        QTRY_VERIFY(grid->visualRect(first).isValid());
        QTest::mouseClick(grid->viewport(), Qt::LeftButton, Qt::NoModifier,
                          grid->visualRect(first).center());
        QCOMPARE(model->checkedAppIds(), QVector<quint32>{12346});
        QVERIFY(first.data(Qt::AccessibleTextRole).toString().endsWith(", checked"));
        auto *all = window.findChild<QCheckBox *>("allVisible");
        QVERIFY(all && all->isVisible());
        QCOMPARE(all->checkState(), Qt::PartiallyChecked);
        all->click();
        QCOMPARE(model->checkedAppIds().size(), 2);
        all->click();
        QVERIFY(model->checkedAppIds().isEmpty());
        QTest::keyClick(grid, Qt::Key_Space);
        QTest::keyClick(grid, Qt::Key_Space);
        QVERIFY(model->checkedAppIds().isEmpty());
        listButton->click();
        table->selectRow(0);
        QVERIFY(table->selectionModel()->hasSelection());
        gridButton->click();
        QTest::keyClick(grid, Qt::Key_Space);
        QVERIFY(model->checkedAppIds().isEmpty());
        QVERIFY(!table->selectionModel()->hasSelection());
        QTest::keyClick(grid, Qt::Key_Space);
        listButton->click();
        search->setText("Test Game");
        QCOMPARE(model->rowCount(), 1);
        QCOMPARE(model->hiddenCheckedCount(), 1);
        QVERIFY(count->text().contains("1 hidden"));
        auto *header = table->horizontalHeader();
        QTest::mouseClick(header->viewport(), Qt::LeftButton, Qt::NoModifier,
                          QPoint(header->sectionViewportPosition(0) + 10, header->height() / 2));
        QCOMPARE(model->checkedAppIds().size(), 2);
        QVERIFY(summary->text().contains("2 games selected"));
        auto *dest = window.findChild<QComboBox *>("destination");
        QVERIFY(dest);
        dest->setCurrentIndex(dest->findData(temp.filePath("libraryB")));
        auto *capacity = window.findChild<QProgressBar *>("capacity");
        QVERIFY(capacity && capacity->isVisible());
        QVERIFY(capacity->toolTip().contains("Payload only"));
        QVERIFY(window.findChild<QLabel *>("transferProjection")->text().contains("during payload copy"));
        all->click();
        QCOMPARE(model->checkedAppIds(), QVector<quint32>{12346});
        QCOMPARE(model->hiddenCheckedCount(), 1);
        window.findChild<QToolButton *>("clearSelection")->click();
        search->clear();
        QVERIFY(model->checkedAppIds().isEmpty());
        gridButton->click();
        window.close();
    }
    MainWindow restored;
    restored.show();
    QTRY_VERIFY_WITH_TIMEOUT(!restored.isScanning(), 8000);
    QVERIFY(restored.findChild<QListView *>("gameGrid")->isVisible());
    restored.findChild<QToolButton *>("listView")->click();
}

void GuiTest::dragDropTarget()
{
    LibraryListWidget list;
    list.resize(320, 240);
    auto *item = new QListWidgetItem(QStringLiteral("Library B"));
    item->setData(Qt::UserRole, QStringLiteral("/tmp/libraryB"));
    list.addItem(item);
    list.show();
    QTest::qWait(30);

    QString receivedPath;
    QList<quint32> receivedIds;
    QObject::connect(&list, &LibraryListWidget::gamesDroppedOnLibrary, &list,
                     [&](const QString &path, const QList<quint32> &ids) {
                         receivedPath = path;
                         receivedIds = ids;
                     });

    QMimeData mime;
    mime.setData("application/x-steam-library-mover-appids", "12345,67890");
    const QPointF pos = list.visualItemRect(item).center();
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
    QDragEnterEvent enter(pos, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    QDragMoveEvent move(pos, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
#else
    // Qt before 6.12 only provides the QPoint constructors.
    QDragEnterEvent enter(pos.toPoint(), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    QDragMoveEvent move(pos.toPoint(), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
#endif
    QApplication::sendEvent(list.viewport(), &enter);
    QApplication::sendEvent(list.viewport(), &move);
    QDropEvent event(pos, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(list.viewport(), &event);
    QCOMPARE(receivedPath, QStringLiteral("/tmp/libraryB"));
    QCOMPARE(receivedIds, QList<quint32>({12345, 67890}));
}

void GuiTest::healthDialogOpens()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");

    MainWindow window;
    window.show();
    auto *table = window.findChild<QTableView *>();
    QVERIFY(table);
    QTRY_VERIFY_WITH_TIMEOUT(table->model() && table->model()->rowCount() == 1, 8000);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);

    bool opened = false;
    QTimer watcher;
    watcher.setInterval(25);
    QObject::connect(&watcher, &QTimer::timeout, [&]() {
        for (QWidget *widget : QApplication::topLevelWidgets()) {
            auto *dialog = qobject_cast<QDialog *>(widget);
            if (dialog && dialog->isVisible()
                && dialog->windowTitle() == QStringLiteral("Library Health")) {
                opened = true;
                dialog->accept();
            }
        }
    });
    watcher.start();
    QVERIFY(QMetaObject::invokeMethod(&window, "showLibraryHealth", Qt::DirectConnection));
    QTRY_VERIFY_WITH_TIMEOUT(opened, 5000);
    watcher.stop();
    window.close();
}

void GuiTest::recoverInterruptedMove_data()
{
    QTest::addColumn<bool>("resume");
    QTest::addColumn<bool>("closeDuringResume");
    QTest::newRow("resume") << true << false;
    QTest::newRow("rollback") << false << false;
    QTest::newRow("close") << true << true;
}

void GuiTest::recoverInterruptedMove()
{
    QFETCH(bool, resume);
    QFETCH(bool, closeDuringResume);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto root = testutil::makeFixtureSteam(temp);
    const auto source = temp.filePath("libraryA/steamapps");
    const auto dest = temp.filePath("libraryB");
    // Exercise parallel copy and verification callbacks.
    for (int i = 0; i < 6; ++i)
        QVERIFY(testutil::writeFile(source + QStringLiteral("/common/Test Game/data%1").arg(i),
                                    QByteArray(2 * 1024 * 1024, 'a' + i)));
    qputenv("SLM_STEAM_ROOT", root.toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath("state").toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath("cache").toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    qputenv("SLM_MOUNTINFO_FILE", testutil::writeMountInfoFile(temp.path()).toUtf8());
    // Hold the recovery worker in preflight until the GUI handles close.
    QSemaphore entered, release;
    auto *guiThread = QThread::currentThread();
    slm::setProcessInspectorForTesting([&](const QStringList &, const QStringList &games) {
        if (closeDuringResume && !games.isEmpty() && QThread::currentThread() != guiThread) {
            entered.release();
            release.tryAcquire(1, 3000);
        }
        return slm::ProcessUsage{};
    });
    const auto cleanup = qScopeGuard([] {
        qunsetenv("SLM_MOUNTINFO_FILE");
        slm::setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
            return slm::ProcessUsage{};
        });
    });
    MainWindow window;
    window.show();
    QTRY_VERIFY(!window.isScanning());

    const auto mounts = slm::MountTable::load();
    const auto scan = slm::scanSteam({root, slm::InstallKind::Native}, mounts);
    const auto plan = slm::MovePlanner::plan(scan, 12345, dest, {}, mounts);
    QVERIFY(!plan.hasBlocker());
    slm::MoveExecutor executor;
    const auto interrupted = executor.execute(plan, mounts, {}, [] { return true; });
    QVERIFY2(interrupted.cancelled, qPrintable(interrupted.error));

    const auto action = resume ? QStringLiteral("Resume selected") : QStringLiteral("Roll back selected");
    bool invoked = false;
    bool completed = false;
    bool closeRequested = false;
    QString failure;
    QElapsedTimer elapsed;
    elapsed.start();
    QTimer watcher;
    connect(&watcher, &QTimer::timeout, &window, [&] {
        if (entered.tryAcquire()) {
            closeRequested = true;
            window.close();
            release.release();
            return;
        }
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        if (elapsed.elapsed() > 10000 || !failure.isEmpty()) {
            dialog->reject();
            return;
        }
        if (auto *box = qobject_cast<QMessageBox *>(dialog)) {
            if (auto *yes = box->button(QMessageBox::Yes)) {
                yes->click();
                return;
            }
            completed = box->windowTitle() == (resume ? QStringLiteral("Resumed")
                                                       : QStringLiteral("Rolled back"));
            if (!completed)
                failure = box->text();
            box->accept();
        } else if (!invoked && dialog->windowTitle() == QStringLiteral("Recovery")) {
            for (auto *button : dialog->findChildren<QPushButton *>()) {
                if (button->text() == action && button->isEnabled()) {
                    invoked = true;
                    QTimer::singleShot(0, button, &QPushButton::click);
                    break;
                }
            }
        }
    });
    watcher.start(10);
    QVERIFY(QMetaObject::invokeMethod(&window, "showRecovery", Qt::DirectConnection));
    watcher.stop();
    QVERIFY(invoked);
    if (closeDuringResume) {
        QVERIFY(closeRequested);
        QTRY_VERIFY(!window.isVisible());
        QVERIFY(QFileInfo::exists(source + "/appmanifest_12345.acf"));
        QVERIFY(!QFileInfo::exists(dest + "/steamapps/appmanifest_12345.acf"));
        QCOMPARE(slm::MoveExecutor::unfinishedOperations().size(), 1);
        return;
    }
    QVERIFY2(completed, qPrintable(failure));
    QCOMPARE(QFileInfo::exists(dest + "/steamapps/appmanifest_12345.acf"), resume);
    QCOMPARE(QFileInfo::exists(source + "/appmanifest_12345.acf"), !resume);
    QVERIFY(slm::MoveExecutor::unfinishedOperations().isEmpty());
}

void GuiTest::closeDuringActiveMove_data()
{
    QTest::addColumn<bool>("confirmClose");
    QTest::addColumn<bool>("finishDuringPrompt");

    QTest::newRow("reject_keeps_moving") << false << false;
    QTest::newRow("reject_after_deferred_finish") << false << true;
    QTest::newRow("confirm_cancels_and_defers_close") << true << false;
    QTest::newRow("confirm_after_deferred_finish") << true << true;
}

void GuiTest::closeDuringActiveMove()
{
    QFETCH(bool, confirmClose);
    QFETCH(bool, finishDuringPrompt);

    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceManifest =
        temp.filePath(QStringLiteral("libraryA/steamapps/appmanifest_12345.acf"));
    const QString destLibrary = temp.filePath(QStringLiteral("libraryB"));
    const QString destManifest =
        destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf");
    const QString mountInfoFile = testutil::writeMountInfoFile(temp.path());
    QVERIFY(!mountInfoFile.isEmpty());

    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath(QStringLiteral("cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    qputenv("SLM_MOUNTINFO_FILE", mountInfoFile.toUtf8());

    QSemaphore entered;
    QSemaphore release;
    std::atomic_bool holdMove{false};
    std::atomic_bool heldOnce{false};
    auto *guiThread = QThread::currentThread();
    slm::setProcessInspectorForTesting([&](const QStringList &, const QStringList &games) {
        if (holdMove.load(std::memory_order_acquire) && !games.isEmpty()
            && QThread::currentThread() != guiThread && !heldOnce.exchange(true)) {
            entered.release();
            release.tryAcquire(1, 5000);
        }
        return slm::ProcessUsage{};
    });
    const auto cleanup = qScopeGuard([&] {
        holdMove.store(false, std::memory_order_release);
        release.release(4);
        qunsetenv("SLM_MOUNTINFO_FILE");
        slm::setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
            return slm::ProcessUsage{};
        });
    });

    struct TestWindow : MainWindow {
        using MainWindow::handleCloseRequest;
    } window;
    window.show();
    auto *table = window.findChild<QTableView *>();
    QVERIFY(table);
    QTRY_VERIFY_WITH_TIMEOUT(table->model() && table->model()->rowCount() == 1, 8000);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);

    QComboBox *destination = nullptr;
    for (QComboBox *combo : window.findChildren<QComboBox *>()) {
        if (combo->findData(slm::canonicalOrAbsolute(destLibrary)) >= 0) {
            destination = combo;
            break;
        }
    }
    QVERIFY(destination);
    destination->setCurrentIndex(destination->findData(slm::canonicalOrAbsolute(destLibrary)));
    table->selectAll();
    QCOMPARE(table->selectionModel()->selectedRows().size(), 1);
    QVERIFY(QMetaObject::invokeMethod(&window, "reviewMove", Qt::DirectConnection));

    auto hasRunningWorker = [&window] {
        for (auto *worker : window.findChildren<QThread *>(QString(), Qt::FindDirectChildrenOnly)) {
            if (worker->isRunning())
                return true;
        }
        return false;
    };

    bool reviewAccepted = false;
    bool promptPhase = false;
    bool sawPrompt = false;
    bool reentrantClosed = true;
    bool releasedDuringPrompt = false;
    bool deferredSettled = false;
    bool promptAnswered = false;
    bool summaryClosed = false;
    QString failure;
    QElapsedTimer promptTimer;

    QTimer watcher;
    watcher.setInterval(15);
    connect(&watcher, &QTimer::timeout, &window, [&] {
        if (promptPhase && !promptAnswered) {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (box && (box->windowTitle() == QStringLiteral("Move in progress")
                        || box->windowTitle() == QStringLiteral("Commit in progress"))) {
                if (!sawPrompt) {
                    sawPrompt = true;
                    // Re-entrant close during nested prompt must be ignored.
                    QCloseEvent nested;
                    QApplication::sendEvent(&window, &nested);
                    reentrantClosed = nested.isAccepted();
                    if (finishDuringPrompt) {
                        releasedDuringPrompt = true;
                        release.release();
                        return;
                    }
                }
                if (finishDuringPrompt) {
                    if (promptTimer.elapsed() > 10000) {
                        failure = QStringLiteral("Timed out waiting for move to finish during prompt");
                        box->reject();
                        return;
                    }
                    if (hasRunningWorker() || !QFileInfo::exists(destManifest))
                        return;
                    // Wait one extra tick so queued onMoveFinished populates m_deferredResult.
                    if (!deferredSettled) {
                        deferredSettled = true;
                        return;
                    }
                }
                auto *btn = box->button(confirmClose ? QMessageBox::Yes : QMessageBox::No);
                if (!btn) {
                    failure = QStringLiteral("Missing Yes/No button on close confirmation dialog");
                    box->reject();
                    return;
                }
                promptAnswered = true;
                btn->click();
                return;
            }
        }

        for (QWidget *widget : QApplication::topLevelWidgets()) {
            auto *dialog = qobject_cast<QDialog *>(widget);
            if (!dialog || !dialog->isVisible())
                continue;
            if (!reviewAccepted && dialog->windowTitle() == QStringLiteral("Review transfer")) {
                auto *start = dialog->findChild<QPushButton *>(QStringLiteral("startTransfer"));
                if (start && start->isEnabled()) {
                    holdMove.store(true, std::memory_order_release);
                    reviewAccepted = true;
                    start->click();
                }
                continue;
            }
            if (auto *box = qobject_cast<QMessageBox *>(dialog)) {
                const QString title = box->windowTitle();
                if (title == QStringLiteral("Move in progress")
                    || title == QStringLiteral("Commit in progress")) {
                    continue;
                }
                if (title == QStringLiteral("Steam Library Mover")) {
                    if (!summaryClosed) {
                        if (auto *closeBtn = box->button(QMessageBox::Close))
                            closeBtn->click();
                        else
                            box->accept();
                        summaryClosed = true;
                    }
                } else {
                    // Dismiss non-fatal environment or shutdown-report dialogs.
                    box->accept();
                }
            }
        }
    });
    watcher.start();

    QTRY_VERIFY_WITH_TIMEOUT(reviewAccepted, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(entered.available() > 0, 10000);

    QCloseEvent logout;
    window.handleCloseRequest(&logout, true);
    QVERIFY(!logout.isAccepted());
    QVERIFY(window.isEnabled());
    QVERIFY(window.isVisible());

    promptPhase = true;
    promptTimer.start();
    const bool closedImmediately = window.close();

    QVERIFY2(failure.isEmpty(), qPrintable(failure));
    QVERIFY(sawPrompt);
    QVERIFY(promptAnswered);
    QVERIFY(!reentrantClosed);

    if (confirmClose && !finishDuringPrompt) {
        QVERIFY(!closedImmediately);
        QVERIFY(!window.isEnabled());
        QVERIFY(window.isVisible());
        release.release();
        QTRY_VERIFY_WITH_TIMEOUT(!window.isVisible(), 8000);
        QVERIFY(QFileInfo::exists(sourceManifest));
        QVERIFY(!QFileInfo::exists(destManifest));
    } else if (confirmClose && finishDuringPrompt) {
        QVERIFY(releasedDuringPrompt);
        QTRY_VERIFY_WITH_TIMEOUT(!window.isVisible(), 8000);
        QVERIFY(QFileInfo::exists(destManifest));
        QVERIFY(!QFileInfo::exists(sourceManifest));
    } else {
        QVERIFY(!closedImmediately);
        if (!finishDuringPrompt)
            release.release();
        QTRY_VERIFY_WITH_TIMEOUT(summaryClosed, 10000);
        QVERIFY(window.isVisible());
        QVERIFY(window.isEnabled());
        QVERIFY(QFileInfo::exists(destManifest));
        QVERIFY(!QFileInfo::exists(sourceManifest));
        QVERIFY(slm::MoveExecutor::unfinishedOperations().isEmpty());
    }

    watcher.stop();
    if (window.isVisible()) {
        window.close();
        QTRY_VERIFY_WITH_TIMEOUT(!window.isVisible(), 8000);
    }
}

void GuiTest::batchMoveFlow()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    QDir().mkpath(sourceLibrary + QStringLiteral("/steamapps/common/Test Game 2"));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/common/Test Game 2/game.dat"),
                                QByteArray(4096, 'B')));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf"),
                                testutil::manifestText(12346, "Test Game 2", "Test Game 2", 4, 4096)
                                    .toUtf8()));
    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    // The fixture lives under the machine's temporary directory, which may be
    // tmpfs (Arch default, /dev/shm, ...). The planner correctly refuses
    // tmpfs/overlay destinations, which would disable the transfer button and
    // hang the modal review dialog below. Use a deterministic ext4 mount table.
    const QString mountInfoFile = testutil::writeMountInfoFile(temp.path());
    QVERIFY(!mountInfoFile.isEmpty());
    qputenv("SLM_MOUNTINFO_FILE", mountInfoFile.toUtf8());

    MainWindow window;
    window.show();
    auto *table = window.findChild<QTableView *>();
    QVERIFY(table);
    QTRY_VERIFY_WITH_TIMEOUT(table->model() && table->model()->rowCount() == 2, 8000);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);

    QComboBox *destination = nullptr;
    for (QComboBox *combo : window.findChildren<QComboBox *>()) {
        if (combo->findData(slm::canonicalOrAbsolute(destLibrary)) >= 0) {
            destination = combo;
            break;
        }
    }
    QVERIFY(destination);
    destination->setCurrentIndex(destination->findData(slm::canonicalOrAbsolute(destLibrary)));
    table->selectAll();
    QVERIFY(table->selectionModel()->selectedRows().size() == 2);
    QVERIFY(QMetaObject::invokeMethod(&window, "reviewMove", Qt::DirectConnection));

    bool reviewAccepted = false;
    bool reviewHasScroll = false;
    bool reviewToggled = false;
    bool reviewSelectionWorks = false;
    bool summaryClosed = false;
    QTimer watcher;
    watcher.setInterval(25);
    QObject::connect(&watcher, &QTimer::timeout, [&]() {
        for (QWidget *widget : QApplication::topLevelWidgets()) {
            auto *dialog = qobject_cast<QDialog *>(widget);
            if (!dialog || !dialog->isVisible())
                continue;
            if (!reviewAccepted && dialog->windowTitle() == QStringLiteral("Review transfer")) {
                reviewHasScroll = dialog->findChild<QScrollArea *>() != nullptr;
                auto *start = dialog->findChild<QPushButton *>(QStringLiteral("startTransfer"));
                if (start && !reviewToggled) {
                    auto *reviewTable = dialog->findChild<QTableWidget *>();
                    if (reviewTable && reviewTable->rowCount() >= 2) {
                        auto *check =
                            qobject_cast<QCheckBox *>(reviewTable->cellWidget(0, 0));
                        if (check) {
                            check->setChecked(false);
                            QCoreApplication::processEvents();
                            for (QLabel *label : dialog->findChildren<QLabel *>()) {
                                if (label->text().contains(QStringLiteral("Move 1 game")))
                                    reviewSelectionWorks = true;
                            }
                            reviewSelectionWorks = reviewSelectionWorks && start->isEnabled();
                            check->setChecked(true);
                            QCoreApplication::processEvents();
                            reviewToggled = true;
                        }
                    }
                }
                if (start && start->isEnabled()) {
                    start->click();
                    reviewAccepted = true;

                }
            }
            if (auto *message = qobject_cast<QMessageBox *>(dialog)) {
                if (message->windowTitle() == QStringLiteral("Steam Library Mover")) {
                    if (!summaryClosed) {
                        if (QAbstractButton *close = message->button(QMessageBox::Close))
                            close->click();
                        else
                            message->accept();
                        summaryClosed = true;
                    }
                } else {
                    // Dismiss environment-dependent warnings (e.g. no sleep
                    // inhibitor) so the move can proceed, without mistaking
                    // them for the final queue summary.
                    message->accept();
                }
            }
        }
    });
    watcher.start();
    QTRY_VERIFY_WITH_TIMEOUT(reviewAccepted, 10000);
    QVERIFY(reviewHasScroll);
    QVERIFY(reviewToggled);
    QVERIFY(reviewSelectionWorks);
    QTRY_VERIFY_WITH_TIMEOUT(summaryClosed, 15000);
    watcher.stop();

    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/common/Test Game/game.dat")));
    QVERIFY(QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/common/Test Game 2/game.dat")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf")));
    QVERIFY(!QFileInfo::exists(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf")));
    // The fake mount table goes away with the temporary directory; later tests
    // must not try to load it.
    qunsetenv("SLM_MOUNTINFO_FILE");
    window.close();
}

void GuiTest::batchMoveUsesFreshMountsBetweenGames()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.path() + QStringLiteral("/libraryA");
    const QString destLibrary = temp.path() + QStringLiteral("/libraryB");
    QDir().mkpath(sourceLibrary + QStringLiteral("/steamapps/common/Test Game 2"));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/common/Test Game 2/game.dat"),
                                QByteArray(4096, 'B')));
    QVERIFY(testutil::writeFile(sourceLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf"),
                                testutil::manifestText(12346, "Test Game 2", "Test Game 2", 4, 4096)
                                    .toUtf8()));
    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    const QString mountInfoFile = testutil::writeMountInfoFile(temp.path());
    QVERIFY(!mountInfoFile.isEmpty());
    qputenv("SLM_MOUNTINFO_FILE", mountInfoFile.toUtf8());
    std::atomic_bool flippedRo{false};
    // Deterministically flip destination to read-only right after Game 1
    // commits its manifest (during Game 1's cleanup process check) so Game 2
    // must fail preflight using fresh mounts rather than scan-era state.
    slm::setProcessInspectorForTesting([&](const QStringList &, const QStringList &) {
        if (!flippedRo.load(std::memory_order_relaxed)
            && (QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf"))
                || QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf")))) {
            const QByteArray roData = QByteArrayLiteral("36 35 98:0 / ")
                + QFile::encodeName(QDir(temp.path()).absolutePath())
                + QByteArrayLiteral(" rw,relatime - ext4 /dev/slm-test rw\n")
                + QByteArrayLiteral("37 36 98:1 / ")
                + QFile::encodeName(QDir(destLibrary).absolutePath())
                + QByteArrayLiteral(" ro,relatime - ext4 /dev/slm-dest ro\n");
            if (testutil::writeFile(mountInfoFile, roData))
                flippedRo.store(true, std::memory_order_relaxed);
        }
        return slm::ProcessUsage{};
    });
    const auto envCleanup = qScopeGuard([] {
        qunsetenv("SLM_MOUNTINFO_FILE");
        slm::setProcessInspectorForTesting([](const QStringList &, const QStringList &) {
            return slm::ProcessUsage{};
        });
    });

    MainWindow window;
    window.show();
    auto *table = window.findChild<QTableView *>();
    QVERIFY(table);
    QTRY_VERIFY_WITH_TIMEOUT(table->model() && table->model()->rowCount() == 2, 8000);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);

    QComboBox *destination = nullptr;
    for (QComboBox *combo : window.findChildren<QComboBox *>()) {
        if (combo->findData(slm::canonicalOrAbsolute(destLibrary)) >= 0) {
            destination = combo;
            break;
        }
    }
    QVERIFY(destination);
    destination->setCurrentIndex(destination->findData(slm::canonicalOrAbsolute(destLibrary)));
    table->selectAll();
    QVERIFY(QMetaObject::invokeMethod(&window, "reviewMove", Qt::DirectConnection));

    bool reviewAccepted = false;
    bool summaryClosed = false;
    QString summaryText;
    QTimer watcher;
    watcher.setInterval(20);
    QObject::connect(&watcher, &QTimer::timeout, [&]() {
        for (QWidget *widget : QApplication::topLevelWidgets()) {
            auto *dialog = qobject_cast<QDialog *>(widget);
            if (!dialog || !dialog->isVisible())
                continue;
            if (!reviewAccepted && dialog->windowTitle() == QStringLiteral("Review transfer")) {
                if (auto *start = dialog->findChild<QPushButton *>(QStringLiteral("startTransfer"));
                    start && start->isEnabled()) {
                    start->click();
                    reviewAccepted = true;
                }
            }
            if (auto *message = qobject_cast<QMessageBox *>(dialog)) {
                if (message->windowTitle() == QStringLiteral("Steam Library Mover")) {
                    summaryText = message->text() + QLatin1Char('\n')
                        + message->informativeText() + QLatin1Char('\n')
                        + message->detailedText();
                    if (!summaryClosed) {
                        if (QAbstractButton *close = message->button(QMessageBox::Close))
                            close->click();
                        else
                            message->accept();
                        summaryClosed = true;
                    }
                } else {
                    message->accept();
                }
            }
        }
    });
    watcher.start();
    QTRY_VERIFY_WITH_TIMEOUT(reviewAccepted, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(summaryClosed, 15000);
    watcher.stop();

    QVERIFY(flippedRo.load());
    const bool moved1 = QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12345.acf"));
    const bool moved2 = QFileInfo::exists(destLibrary + QStringLiteral("/steamapps/appmanifest_12346.acf"));
    QVERIFY2(moved1 != moved2, "Expected exactly one game to finish before read-only remount stopped the second");
    QVERIFY2(summaryText.contains(QStringLiteral("read-only"), Qt::CaseInsensitive),
             qPrintable(summaryText));
    window.close();
}

void GuiTest::restoreDriveSortModeDoesNotCrash()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", (temp.path() + QStringLiteral("/state")).toUtf8());
    qputenv("SLM_CACHE_DIR", (temp.path() + QStringLiteral("/cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");

    QSettings settings;
    settings.setValue(QStringLiteral("window/sortMode"),
                      static_cast<int>(GameTableModel::SortMode::Drive));
    settings.sync();

    {
        MainWindow window;
        window.show();
        QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);

        QComboBox *sortCombo = nullptr;
        for (QComboBox *combo : window.findChildren<QComboBox *>()) {
            if (combo->findData(static_cast<int>(GameTableModel::SortMode::Drive)) >= 0) {
                sortCombo = combo;
                break;
            }
        }
        QVERIFY(sortCombo);
        QCOMPARE(sortCombo->currentData().toInt(),
                 static_cast<int>(GameTableModel::SortMode::Drive));
    }

    settings.remove(QStringLiteral("window/sortMode"));
    settings.sync();
}

void GuiTest::reviewDialogRecomputesSpaceAndKeepBackup()
{
    constexpr quint64 kMiB = 1024ull * 1024ull;
    const quint64 freeBytes = 600 * kMiB;
    const quint64 totalBytes = 1000 * kMiB;

    auto makePlan = [&](quint32 appId, const QString &name, quint64 bytes) {
        slm::MovePlan plan;
        plan.game.appId = appId;
        plan.game.name = name;
        plan.game.sizeOnDisk = bytes;
        plan.game.libraryPath = QStringLiteral("/mnt/src/SteamLibrary");
        plan.sourceLibraryPath = plan.game.libraryPath;
        plan.destLibraryPath = QStringLiteral("/mnt/dest/SteamLibrary");
        plan.bytesPerMount.insert(QStringLiteral("/mnt/dest"), bytes);
        plan.requiredPerMount.insert(QStringLiteral("/mnt/dest"),
                                     bytes + slm::MovePlanner::reserveBytesFor(bytes));
        plan.freePerMount.insert(QStringLiteral("/mnt/dest"), freeBytes);
        plan.totalBytes = bytes;
        plan.snapshot.sourceMountId = QStringLiteral("10");
        plan.snapshot.destinationMountId = QStringLiteral("20");
        return plan;
    };

    const QHash<QString, QString> sourceNames{
        {QStringLiteral("/mnt/src/SteamLibrary"), QStringLiteral("Source SSD")},
    };

    // 1. Two 200 MiB games exceed 600 MiB free with per-game reserves (912 > 600),
    //    but unchecking Game 1 clears the stale insufficient-space blocker on Game 2.
    {
        slm::MovePlan plan1 = makePlan(101, QStringLiteral("Game One"), 200 * kMiB);
        slm::MovePlan plan2 = makePlan(102, QStringLiteral("Game Two"), 200 * kMiB);
        plan2.issues.append({slm::Severity::Blocker, QStringLiteral("insufficient-space"),
                             QStringLiteral("Not enough free space on /mnt/dest"),
                             QStringLiteral("Need 456.0 MiB including reserve; 144.0 MiB free.")});

        ReviewDialog dialog({plan1, plan2}, QStringLiteral("Dest Drive"), freeBytes, totalBytes,
                            sourceNames, slm::MoveOptions{});
        auto *start = dialog.findChild<QPushButton *>(QStringLiteral("startTransfer"));
        auto *blocked = dialog.findChild<QFrame *>(QStringLiteral("blockedBanner"));
        auto *table = dialog.findChild<QTableWidget *>();
        auto *keepBackup = dialog.findChild<QCheckBox *>(QStringLiteral("keepSourceBackup"));
        auto *spaceAfterNote = dialog.findChild<QLabel *>(QStringLiteral("spaceAfterNote"));
        auto *issues = dialog.findChild<QTextBrowser *>();
        QVERIFY(start && blocked && table && keepBackup && spaceAfterNote && issues);
        QVERIFY(!start->isEnabled());
        QVERIFY(!blocked->isHidden());

        auto *check0 = qobject_cast<QCheckBox *>(table->cellWidget(0, 0));
        QVERIFY(check0);
        check0->setChecked(false);

        QVERIFY(start->isEnabled());
        QVERIFY(blocked->isHidden());
        QVERIFY(spaceAfterNote->text().contains(QStringLiteral("source recovers")));

        const QVector<slm::MovePlan> accepted = dialog.acceptedPlans();
        QCOMPARE(accepted.size(), 1);
        QCOMPARE(accepted.first().game.appId, 102u);
        QVERIFY(!accepted.first().hasBlocker());
        QVERIFY(!accepted.first().options.keepSourceBackup);

        // Toggling keepSourceBackup updates both recovery text and accepted plan options.
        keepBackup->setChecked(true);
        QVERIFY(!spaceAfterNote->text().contains(QStringLiteral("source recovers")));
        QVERIFY(spaceAfterNote->text().contains(QStringLiteral("backup")));
        QVERIFY(issues->toPlainText().contains(QStringLiteral("backup")));
        const QVector<slm::MovePlan> withBackup = dialog.acceptedPlans();
        QCOMPARE(withBackup.size(), 1);
        QVERIFY(withBackup.first().options.keepSourceBackup);

        keepBackup->setChecked(false);
        QVERIFY(spaceAfterNote->text().contains(QStringLiteral("source recovers")));

        // Re-selecting Game 1 restores the cumulative capacity blocker.
        check0->setChecked(true);
        QVERIFY(!start->isEnabled());
        QVERIFY(!blocked->isHidden());
    }

    // 2. Unrelated blockers must never be lost when stale insufficient-space clears.
    {
        slm::MovePlan plan1 = makePlan(201, QStringLiteral("Game One"), 200 * kMiB);
        slm::MovePlan plan2 = makePlan(202, QStringLiteral("Game Two"), 200 * kMiB);
        plan2.issues.append({slm::Severity::Blocker, QStringLiteral("insufficient-space"),
                             QStringLiteral("Not enough free space on /mnt/dest"),
                             QStringLiteral("stale")});
        plan2.issues.append({slm::Severity::Blocker, QStringLiteral("prefix-conflict"),
                             QStringLiteral("A different Proton prefix already exists at the destination"),
                             QStringLiteral("/mnt/dest/compatdata/202")});

        ReviewDialog dialog({plan1, plan2}, QStringLiteral("Dest Drive"), freeBytes, totalBytes,
                            sourceNames, slm::MoveOptions{});
        auto *start = dialog.findChild<QPushButton *>(QStringLiteral("startTransfer"));
        auto *table = dialog.findChild<QTableWidget *>();
        auto *issues = dialog.findChild<QTextBrowser *>();
        QVERIFY(start && table && issues);
        auto *check0 = qobject_cast<QCheckBox *>(table->cellWidget(0, 0));
        QVERIFY(check0);
        check0->setChecked(false);

        QVERIFY(!start->isEnabled());
        QVERIFY(issues->toPlainText().contains(QStringLiteral("Proton prefix")));
        QVERIFY(!issues->toPlainText().contains(QStringLiteral("Not enough free space")));
    }

    // 3. NTFS acknowledgement still gates Start, and cumulative space still blocks even when ticked.
    {
        slm::MovePlan plan1 = makePlan(301, QStringLiteral("Game One"), 200 * kMiB);
        slm::MovePlan plan2 = makePlan(302, QStringLiteral("Game Two"), 200 * kMiB);
        const slm::Issue ntfsAck{slm::Severity::Blocker, QStringLiteral("windows-filesystem-ack"),
                                 QStringLiteral("Acknowledge the Windows-filesystem warning first"),
                                 QStringLiteral("Native games may not run.")};
        plan1.issues.append(ntfsAck);
        plan2.issues.append(ntfsAck);

        ReviewDialog dialog({plan1, plan2}, QStringLiteral("NTFS Drive"), freeBytes, totalBytes,
                            sourceNames, slm::MoveOptions{});
        auto *start = dialog.findChild<QPushButton *>(QStringLiteral("startTransfer"));
        auto *table = dialog.findChild<QTableWidget *>();
        auto *ack = dialog.findChild<QCheckBox *>(QStringLiteral("ntfsAck"));
        QVERIFY(start && table && ack);

        QVERIFY(!start->isEnabled());
        ack->setChecked(true);
        QVERIFY(!start->isEnabled()); // Still blocked by cumulative space.
        ack->setChecked(false);

        auto *check0 = qobject_cast<QCheckBox *>(table->cellWidget(0, 0));
        QVERIFY(check0);
        check0->setChecked(false);
        QVERIFY(!start->isEnabled()); // Still blocked by NTFS acknowledgement.

        ack->setChecked(true);
        QVERIFY(start->isEnabled());
        const QVector<slm::MovePlan> accepted = dialog.acceptedPlans();
        QCOMPARE(accepted.size(), 1);
        QVERIFY(accepted.first().options.allowNtfsNative);
        QVERIFY(!accepted.first().hasBlocker());
    }

    // 4. Small games each fitting (10 + 256 = 266 <= 500 MiB) must still block when
    //    combined per-game reserves exceed free space (266 + 266 = 532 > 500 MiB),
    //    and unblock once one game is deselected.
    {
        const quint64 smallFree = 500 * kMiB;
        slm::MovePlan small1 = makePlan(401, QStringLiteral("Tiny One"), 10 * kMiB);
        slm::MovePlan small2 = makePlan(402, QStringLiteral("Tiny Two"), 10 * kMiB);
        small1.freePerMount.insert(QStringLiteral("/mnt/dest"), smallFree);
        small2.freePerMount.insert(QStringLiteral("/mnt/dest"), smallFree);

        ReviewDialog dialog({small1, small2}, QStringLiteral("Dest Drive"), smallFree, totalBytes,
                            sourceNames, slm::MoveOptions{});
        auto *start = dialog.findChild<QPushButton *>(QStringLiteral("startTransfer"));
        auto *blocked = dialog.findChild<QFrame *>(QStringLiteral("blockedBanner"));
        auto *table = dialog.findChild<QTableWidget *>();
        QVERIFY(start && blocked && table);
        QVERIFY(!start->isEnabled());
        QVERIFY(!blocked->isHidden());

        auto *check0 = qobject_cast<QCheckBox *>(table->cellWidget(0, 0));
        QVERIFY(check0);
        check0->setChecked(false);
        QVERIFY(start->isEnabled());
        QVERIFY(blocked->isHidden());
    }

    // Identical deficits on separate filesystems must name both affected mounts.
    {
        auto plan = makePlan(450, QStringLiteral("Split Game"), 400 * kMiB);
        const QString prefix = QStringLiteral("/mnt/prefix");
        plan.bytesPerMount.insert(prefix, 400 * kMiB);
        plan.freePerMount.insert(prefix, freeBytes);
        plan.totalBytes += 400 * kMiB;
        ReviewDialog dialog({plan}, QStringLiteral("Dest Drive"), freeBytes, totalBytes,
                            sourceNames, slm::MoveOptions{});
        auto *issues = dialog.findChild<QTextBrowser *>();
        QVERIFY(issues);
        const QString findings = issues->toPlainText();
        QVERIFY(findings.contains(QStringLiteral("Not enough free space on /mnt/dest")));
        QVERIFY(findings.contains(QStringLiteral("Not enough free space on /mnt/prefix")));
    }

    // Shared capacity findings belong to the queue, other findings to each game.
    {
        auto first = makePlan(451, QStringLiteral("First Game"), 400 * kMiB);
        auto second = makePlan(452, QStringLiteral("Second Game"), 400 * kMiB);
        const slm::Issue warning{slm::Severity::Warning, QStringLiteral("test-warning"),
                                 QStringLiteral("Check game settings"), {}};
        first.issues.append(warning);
        second.issues.append(warning);
        ReviewDialog dialog({first, second}, QStringLiteral("Dest Drive"), freeBytes, totalBytes,
                            sourceNames, slm::MoveOptions{});
        auto *issues = dialog.findChild<QTextBrowser *>();
        QVERIFY(issues);
        const QString findings = issues->toPlainText();
        QCOMPARE(findings.count(QStringLiteral("Not enough free space on /mnt/dest")), 1);
        QVERIFY(findings.contains(QStringLiteral("Selected queue")));
        QVERIFY(findings.contains(QStringLiteral("First Game — Warning: Check game settings")));
        QVERIFY(findings.contains(QStringLiteral("Second Game — Warning: Check game settings")));
    }

    // 5. Same-mount move reflects keepSourceBackup in both spaceAfter and spaceAfterNote.
    {
        slm::MovePlan sameMount = makePlan(501, QStringLiteral("Same Drive Game"), 200 * kMiB);
        sameMount.snapshot.sourceMountId = QStringLiteral("42");
        sameMount.snapshot.destinationMountId = QStringLiteral("42");

        ReviewDialog dialog({sameMount}, QStringLiteral("Same SSD"), freeBytes, totalBytes,
                            sourceNames, slm::MoveOptions{});
        auto *keepBackup = dialog.findChild<QCheckBox *>(QStringLiteral("keepSourceBackup"));
        auto *spaceAfter = dialog.findChild<QLabel *>(QStringLiteral("spaceAfter"));
        auto *spaceAfterNote = dialog.findChild<QLabel *>(QStringLiteral("spaceAfterNote"));
        QVERIFY(keepBackup && spaceAfter && spaceAfterNote);
        QVERIFY(spaceAfter->text().contains(slm::formatBytes(freeBytes)));
        QVERIFY(spaceAfterNote->text().contains(QStringLiteral("same drive: recovers")));

        keepBackup->setChecked(true);
        QVERIFY(spaceAfter->text().contains(slm::formatBytes(freeBytes - 200 * kMiB)));
        QVERIFY(spaceAfterNote->text().contains(QStringLiteral("backup")));
        QVERIFY(!spaceAfterNote->text().contains(QStringLiteral("recovers")));
    }
}

void GuiTest::unavailableLibraryDisabledInUi()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.filePath(QStringLiteral("libraryA"));
    const QString destLibrary = temp.filePath(QStringLiteral("libraryB"));
    const QString missingLibrary = temp.filePath(QStringLiteral("unmountedDrive/SteamLibrary"));
    QVERIFY(testutil::writeFile(
        steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steamRoot,
                                     {{sourceLibrary, {12345}},
                                      {destLibrary, {}},
                                      {missingLibrary, {}}}).toUtf8()));

    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath(QStringLiteral("cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    const QString mountInfoFile = testutil::writeMountInfoFile(temp.path());
    QVERIFY(!mountInfoFile.isEmpty());
    qputenv("SLM_MOUNTINFO_FILE", mountInfoFile.toUtf8());
    const auto cleanup = qScopeGuard([] { qunsetenv("SLM_MOUNTINFO_FILE"); });

    MainWindow window;
    window.show();
    auto *list = window.findChild<QListWidget *>(QStringLiteral("libraryList"));
    auto *dest = window.findChild<QComboBox *>(QStringLiteral("destination"));
    QVERIFY(list && dest);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning() && dest->count() >= 5, 8000);

    const QString canonicalMissing = slm::canonicalOrAbsolute(missingLibrary);
    QListWidgetItem *missingSidebarItem = nullptr;
    for (int i = 0; i < list->count(); ++i) {
        if (list->item(i)->data(Qt::UserRole).toString() == canonicalMissing) {
            missingSidebarItem = list->item(i);
            break;
        }
    }
    QVERIFY(missingSidebarItem);
    const QString sidebarSubtitle = missingSidebarItem->data(ui::SubtitleRole).toString();
    QVERIFY2(sidebarSubtitle.contains(QStringLiteral("Unavailable")), qPrintable(sidebarSubtitle));
    QVERIFY2(!sidebarSubtitle.contains(QStringLiteral("free")), qPrintable(sidebarSubtitle));
    QCOMPARE(missingSidebarItem->data(ui::UsagePercentRole).toInt(), -1);

    const int missingDestIndex = dest->findData(canonicalMissing);
    QVERIFY(missingDestIndex > 0);
    QVERIFY2(dest->itemText(missingDestIndex).contains(QStringLiteral("unavailable")),
             qPrintable(dest->itemText(missingDestIndex)));
    QVERIFY2(!dest->itemText(missingDestIndex).contains(QStringLiteral("free")),
             qPrintable(dest->itemText(missingDestIndex)));
    auto *comboModel = qobject_cast<QStandardItemModel *>(dest->model());
    QVERIFY(comboModel);
    QVERIFY(!(comboModel->item(missingDestIndex)->flags() & Qt::ItemIsEnabled));

    const int validDestIndex = dest->findData(slm::canonicalOrAbsolute(destLibrary));
    QVERIFY(validDestIndex > 0);
    QVERIFY(comboModel->item(validDestIndex)->flags() & Qt::ItemIsEnabled);
    window.close();
}

void GuiTest::cachedStartupSuppressesUnverifiedSpace()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString steamRoot = testutil::makeFixtureSteam(temp);
    const QString sourceLibrary = temp.filePath(QStringLiteral("libraryA"));
    const QString destLibrary = temp.filePath(QStringLiteral("libraryB"));
    const QString missingLibrary = temp.filePath(QStringLiteral("unmountedDrive/SteamLibrary"));
    QVERIFY(testutil::writeFile(
        steamRoot + QStringLiteral("/steamapps/libraryfolders.vdf"),
        testutil::libraryFoldersText(steamRoot,
                                     {{sourceLibrary, {12345}},
                                      {destLibrary, {}},
                                      {missingLibrary, {}}}).toUtf8()));

    qputenv("SLM_STEAM_ROOT", steamRoot.toUtf8());
    qputenv("SLM_STATE_DIR", temp.filePath(QStringLiteral("state")).toUtf8());
    qputenv("SLM_CACHE_DIR", temp.filePath(QStringLiteral("cache")).toUtf8());
    qputenv("SLM_DISABLE_ARTWORK", "1");
    const QString mountInfoFile = testutil::writeMountInfoFile(temp.path());
    QVERIFY(!mountInfoFile.isEmpty());
    qputenv("SLM_MOUNTINFO_FILE", mountInfoFile.toUtf8());
    const auto cleanup = qScopeGuard([] { qunsetenv("SLM_MOUNTINFO_FILE"); });

    // Capture a valid v2 cache where libraryB was mounted and missingLibrary was unavailable.
    const slm::MountTable mounts = slm::MountTable::load();
    QString scanError;
    const slm::SteamScan initialScan =
        slm::scanSteam({steamRoot, slm::InstallKind::Native}, mounts, &scanError);
    QVERIFY2(scanError.isEmpty(), qPrintable(scanError));
    QVERIFY(slm::ScanCache::save(initialScan, &scanError));

    // Unmount libraryB (remove steamapps) before launching the window.
    QVERIFY(QDir(destLibrary + QStringLiteral("/steamapps")).removeRecursively());

    slm::SteamScan cached;
    QVERIFY2(slm::ScanCache::load(initialScan.root, &cached, &scanError), qPrintable(scanError));

    MainWindow window;
    window.show();
    auto *list = window.findChild<QListWidget *>(QStringLiteral("libraryList"));
    auto *dest = window.findChild<QComboBox *>(QStringLiteral("destination"));
    auto *table = window.findChild<QTableView *>(QStringLiteral("gameTable"));
    auto *capacity = window.findChild<QProgressBar *>(QStringLiteral("capacity"));
    auto *projection = window.findChild<QLabel *>(QStringLiteral("transferProjection"));
    QVERIFY(list && dest && table && capacity && projection);
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);

    // Apply the cached scan to verify cached-startup display deterministically:
    // unverified space is suppressed, while known-missing libraries remain Unavailable.
    QVERIFY(QMetaObject::invokeMethod(&window, "applyCachedScan", Qt::DirectConnection,
                                      Q_ARG(slm::SteamScan, cached)));

    const QString canonicalSource = slm::canonicalOrAbsolute(sourceLibrary);
    const QString canonicalDest = slm::canonicalOrAbsolute(destLibrary);
    const QString canonicalMissing = slm::canonicalOrAbsolute(missingLibrary);

    auto findSidebar = [&](const QString &path) -> QListWidgetItem * {
        for (int i = 0; i < list->count(); ++i) {
            if (list->item(i)->data(Qt::UserRole).toString() == path)
                return list->item(i);
        }
        return nullptr;
    };

    QListWidgetItem *cachedSourceItem = findSidebar(canonicalSource);
    QListWidgetItem *cachedDestItem = findSidebar(canonicalDest);
    QListWidgetItem *cachedMissingItem = findSidebar(canonicalMissing);
    QVERIFY(cachedSourceItem && cachedDestItem && cachedMissingItem);

    QVERIFY(cachedSourceItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("Refreshing")));
    QVERIFY(!cachedSourceItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("free")));
    QCOMPARE(cachedSourceItem->data(ui::UsagePercentRole).toInt(), -1);
    QVERIFY(cachedSourceItem->toolTip().contains(QStringLiteral("refreshing")));

    QVERIFY(cachedDestItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("Refreshing")));
    QVERIFY(!cachedDestItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("free")));
    QCOMPARE(cachedDestItem->data(ui::UsagePercentRole).toInt(), -1);

    QVERIFY(cachedMissingItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("Unavailable")));
    QVERIFY(!cachedMissingItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("free")));
    QCOMPARE(cachedMissingItem->data(ui::UsagePercentRole).toInt(), -1);

    auto *comboModel = qobject_cast<QStandardItemModel *>(dest->model());
    QVERIFY(comboModel);
    const int cachedDestIdx = dest->findData(canonicalDest);
    const int cachedMissingIdx = dest->findData(canonicalMissing);
    QVERIFY(cachedDestIdx > 0 && cachedMissingIdx > 0);
    QVERIFY(dest->itemText(cachedDestIdx).contains(QStringLiteral("refreshing")));
    QVERIFY(!dest->itemText(cachedDestIdx).contains(QStringLiteral("free")));
    QVERIFY(!(comboModel->item(cachedDestIdx)->flags() & Qt::ItemIsEnabled));
    QVERIFY(dest->itemText(cachedMissingIdx).contains(QStringLiteral("unavailable")));
    QVERIFY(!(comboModel->item(cachedMissingIdx)->flags() & Qt::ItemIsEnabled));

    QVERIFY(!capacity->isVisible());
    QVERIFY(projection->text().contains(QStringLiteral("Refreshing")));
    const QModelIndex driveIdx = table->model()->index(0, GameTableModel::DriveColumn);
    QVERIFY(driveIdx.data(Qt::ToolTipRole).toString().contains(QStringLiteral("refreshing")));

    // After a fresh rescan, libraryA shows live free space and unmounted libraryB is Unavailable.
    QVERIFY(QMetaObject::invokeMethod(&window, "rescan", Qt::DirectConnection));
    QTRY_VERIFY_WITH_TIMEOUT(!window.isScanning(), 8000);

    QListWidgetItem *liveSourceItem = findSidebar(canonicalSource);
    QListWidgetItem *liveDestItem = findSidebar(canonicalDest);
    QVERIFY(liveSourceItem && liveDestItem);
    QVERIFY(liveSourceItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("free")));
    QVERIFY(liveDestItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("Unavailable")));
    QVERIFY(!liveDestItem->data(ui::SubtitleRole).toString().contains(QStringLiteral("free")));
    const int liveDestIdx = dest->findData(canonicalDest);
    QVERIFY(liveDestIdx > 0);
    QVERIFY(dest->itemText(liveDestIdx).contains(QStringLiteral("unavailable")));
    QVERIFY(!(comboModel->item(liveDestIdx)->flags() & Qt::ItemIsEnabled));
    window.close();
}

QTEST_MAIN(GuiTest)
#include "tst_gui.moc"
