// SPDX-License-Identifier: GPL-3.0-or-later
#include "mainwindow.h"

#include "core/doctor.h"
#include "core/executor.h"
#include "core/journal.h"
#include "core/library.h"
#include "core/mountinfo.h"
#include "core/planner.h"
#include "core/process_check.h"
#include "core/scancache.h"
#include "core/scanner.h"
#include "core/types.h"
#include "artworkprovider.h"
#include "core/filetree.h"
#include "core/health.h"
#include "desktopnotification.h"
#include "dragsupport.h"
#include "gamemodel.h"
#include "gamegrid.h"
#include <QStackedWidget>
#include <QProgressBar>
#include <QButtonGroup>
#include "librarydelegate.h"
#include "moveprogressdialog.h"
#include "reviewdialog.h"
#include "sleepinhibitor.h"
#include "theme.h"
#include "uiformat.h"
#include "workers.h"

#include <QAction>
#include <QApplication>
#include <algorithm>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QLocale>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEventLoop>
#include <QFileInfo>
#include <QFrame>
#include <QFont>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QSignalBlocker>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QShortcut>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPalette>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QScreen>
#include <QScrollArea>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QSplitter>
#include <QStatusBar>
#include <QUrl>
#include <QTableWidget>
#include <QTextBrowser>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QToolBar>
#include <QVBoxLayout>

#include <algorithm>

namespace {

void reportShutdownResult(const slm::MoveResult &result)
{
    if (result.cancelled || (result.ok && result.cleanupErrors.isEmpty()
                             && result.backupPaths.isEmpty() && result.error.isEmpty()))
        return;
    QStringList details = result.cleanupErrors + result.backupPaths;
    if (!result.error.isEmpty())
        details.prepend(result.error);
    if (!result.logPath.isEmpty())
        details.append(result.logPath);
    const QString message = details.join(QLatin1Char('\n'));
    qWarning().noquote() << message;
    ui::sendDesktopNotification(QStringLiteral("Steam Library Mover"), message);
}

void setMutedLabel(QLabel *label)
{
    QPalette palette = label->palette();
    palette.setColor(QPalette::WindowText,
                     ui::isDarkTheme() ? QColor(QStringLiteral("#9aa4af"))
                                       : QColor(QStringLiteral("#6b7480")));
    label->setPalette(palette);
}

QString compatDataDescription(const slm::Library &library)
{
    switch (library.compatdata.state) {
    case slm::CompatDataState::Missing:
        return QStringLiteral("missing");
    case slm::CompatDataState::Directory:
        return QStringLiteral("real directory");
    case slm::CompatDataState::Symlink:
        return QStringLiteral("symlink → %1").arg(library.compatdata.target);
    case slm::CompatDataState::BrokenSymlink:
        return QStringLiteral("broken symlink");
    }
    return QStringLiteral("unknown");
}

QString compatDataDoctorCell(const slm::Library &library)
{
    if (!library.mount.isWindowsCompatible())
        return compatDataDescription(library);
    switch (library.compatdata.state) {
    case slm::CompatDataState::Symlink:
        if (library.compatdata.targetOnWindowsFs)
            return QStringLiteral("⚠ target on Windows FS");
        return QStringLiteral("✔ configured (shared symlink)");
    case slm::CompatDataState::Missing:
        return QStringLiteral("⚠ not configured");
    case slm::CompatDataState::BrokenSymlink:
        return QStringLiteral("⛔ broken symlink");
    case slm::CompatDataState::Directory:
        return QStringLiteral("⚠ real directory on Windows FS");
    }
    return compatDataDescription(library);
}

// Multiple Steam folders can share a volume or display label. Keep source
// and destination distinguishable without changing the on-disk VDF.
void distinguishLibraries(slm::SteamScan &scan)
{
    QHash<QString, int> counts;
    for (const auto &library : std::as_const(scan.libraries))
        ++counts[ui::driveDisplayName(library)];
    QSet<QString> used;
    for (auto &library : scan.libraries) {
        const QString name = ui::driveDisplayName(library);
        if (counts.value(name) > 1) {
            const QString base = name + QStringLiteral(" · ") + QFileInfo(library.path).fileName();
            library.label = base;
            int suffix = 2;
            while (used.contains(library.label) || counts.contains(library.label))
                library.label = base + QStringLiteral(" (%1)").arg(suffix++);
            used.insert(library.label);
        }
    }
}

QString issueLines(const QVector<slm::Issue> &issues)
{
    QStringList lines;
    for (const slm::Issue &issue : issues) {
        lines << QStringLiteral("%1 — %2")
                     .arg(issue.isBlocker() ? QStringLiteral("BLOCKER") : QStringLiteral("Warning"),
                          issue.message);
        if (!issue.detail.isEmpty())
            lines << QStringLiteral("    %1").arg(issue.detail);
    }
    return lines.join(QLatin1Char('\n'));
}


} // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
{
    buildUi();
    populateRoots();
    m_statusTimer = new QTimer(this);
    m_statusTimer->setInterval(5000);
    connect(m_statusTimer, &QTimer::timeout, this, &MainWindow::updateSteamBanner);
    m_statusTimer->start();
    rescan();
}

MainWindow::~MainWindow()
{
    // QApplication can destroy the window without a closeEvent (for example on
    // session logout or app.quit()). Never let a QThread child be destroyed
    // while it is still running.
    stopWorkers();
    for (auto *worker : findChildren<QThread *>(QString(), Qt::FindDirectChildrenOnly))
        worker->wait();
}

void MainWindow::stopWorkers()
{
    m_closing = true;
    m_statusTimer->stop();
    m_artwork->setEnabled(false);
    if (m_recoveryThread)
        m_recoveryThread->cancel();
    if (m_moveThread && !m_commitStarted)
        m_moveThread->cancel();
    // Signal all scans before waiting for any one of them.
    for (auto *worker : findChildren<QThread *>(QString(), Qt::FindDirectChildrenOnly))
        worker->requestInterruption();
}

void MainWindow::buildUi()
{
    setWindowTitle(QStringLiteral("Steam Library Mover"));
    setMinimumSize(900, 560);
    QSettings settings;
    if (!restoreGeometry(settings.value(QStringLiteral("window/geometry")).toByteArray()))
        resize(1280, 820);

    auto *fileMenu = menuBar()->addMenu(QStringLiteral("&File"));
    m_rescanAction = fileMenu->addAction(QIcon::fromTheme(QStringLiteral("view-refresh")),
                                         QStringLiteral("&Rescan"), this, &MainWindow::rescan);
    m_rescanAction->setShortcut(QKeySequence::Refresh);
    fileMenu->addSeparator();
    auto *quitAction = fileMenu->addAction(QStringLiteral("&Quit"));
    quitAction->setShortcut(QKeySequence::Quit);
    connect(quitAction, &QAction::triggered, this, &QWidget::close);

    auto *toolsMenu = menuBar()->addMenu(QStringLiteral("&Tools"));
    toolsMenu->addAction(QStringLiteral("Library Health…"), this, &MainWindow::showLibraryHealth);
    toolsMenu->addAction(QStringLiteral("NTFS Doctor…"), this, &MainWindow::showDoctor);
    toolsMenu->addAction(QStringLiteral("Recovery…"), this, &MainWindow::showRecovery);
    toolsMenu->addSeparator();
    toolsMenu->addAction(QStringLiteral("Settings…"), this, &MainWindow::showSettings);

    auto *viewMenu = menuBar()->addMenu(QStringLiteral("&View"));
    m_sidebarAction = viewMenu->addAction(QStringLiteral("Library sidebar"));
    m_sidebarAction->setCheckable(true);
    m_sidebarAction->setChecked(true);
    m_sidebarAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+B")));
    m_sidebarAction->setToolTip(
        QStringLiteral("Show or hide the library sidebar (Ctrl+B)"));
    connect(m_sidebarAction, &QAction::toggled, this, [this](bool visible) {
        if (!m_libraryPane)
            return;
        m_libraryPane->setVisible(visible);
        // A splitter persists a zero width for a hidden pane. If the pane was
        // hidden when the window closed, give it a useful width again rather
        // than leaving an invisible handle at the edge.
        if (visible && m_splitter && m_splitter->sizes().value(0) < 50) {
            const int width = qMax(310, m_splitter->width());
            m_splitter->setSizes({310, qMax(1, width - 310)});
        }
    });

    auto *helpMenu = menuBar()->addMenu(QStringLiteral("&Help"));
    helpMenu->addAction(QStringLiteral("&About"), this, &MainWindow::showAbout);

    m_toolbar = addToolBar(QStringLiteral("Main"));
    m_toolbar->setMovable(false);
    m_toolbar->setStyleSheet(QStringLiteral("QToolBar { spacing: 6px; padding: 3px 8px; }"));
    m_toolbar->setIconSize(QSize(16, 16));
    m_toolbar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_toolbar->addAction(m_rescanAction);
    m_quitSteamAction = m_toolbar->addAction(
        QIcon::fromTheme(QStringLiteral("application-exit")), QStringLiteral("Quit Steam"), this,
        &MainWindow::quitSteam);
    viewMenu->addSeparator();
    m_showToolsAction = viewMenu->addAction(QStringLiteral("Show tools"));
    m_showToolsAction->setCheckable(true);
    connect(m_showToolsAction, &QAction::toggled, this, &MainWindow::onShowToolsToggled);
    m_rootCombo = new QComboBox(m_toolbar);
    m_rootCombo->setMinimumWidth(280);
    m_rootCombo->setToolTip(QStringLiteral("Steam installation"));
    m_rootCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_rootCombo->setAccessibleName(QStringLiteral("Steam installation"));
    m_rootAction = m_toolbar->addWidget(m_rootCombo);
    connect(m_rootCombo, &QComboBox::currentIndexChanged, this, &MainWindow::onRootChanged);


    auto *central = new QWidget(this);
    auto *outer = new QVBoxLayout(central);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    m_heading = new QLabel(QStringLiteral("All games"), central);
    m_heading->setTextFormat(Qt::PlainText);
    m_heading->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_headingSubtitle = new QLabel(central);
    setMutedLabel(m_headingSubtitle);

    m_banner = new QLabel(central);
    m_banner->setWordWrap(true);
    m_banner->setTextFormat(Qt::PlainText);
    m_banner->setContentsMargins(12, 8, 12, 8);
    setBannerMessage(QStringLiteral("Checking Steam…"), QStringLiteral("#2d6cdf"));
    auto *space = new QWidget(m_toolbar);
    space->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    m_toolbar->addWidget(space);
    m_closedStatus = new QLabel(QStringLiteral("✓ Steam is closed"), m_toolbar);
    m_closedStatus->setContentsMargins(8, 0, 14, 0);
    m_closedStatus->setMinimumWidth(m_closedStatus->sizeHint().width());
    m_toolbar->addWidget(m_closedStatus);
    m_closedStatus->clear();
    outer->addWidget(m_banner);

    central->setStyleSheet(QStringLiteral(
        "QTableView#gameTable { border: none; selection-background-color: palette(highlight); }"
        "QTableView#gameTable QHeaderView::section { background: palette(window); border: none; "
        "border-bottom: 1px solid palette(mid); padding: 7px 8px; font-weight: 600; }"
        "QListWidget#libraryList { border: none; background: palette(window); padding: 2px; }"
        "QListWidget#libraryList::item { padding: 7px 5px; border-radius: 4px; }"
        "QListWidget#libraryList::item:selected { background: palette(highlight); color: palette(highlighted-text); }"
        "QListWidget#libraryList::item:selected:!active { background: palette(midlight); color: palette(text); }"
        "QLineEdit#search { border: 1px solid palette(mid); border-radius: 6px; padding: 7px 9px; }"
        "QPushButton#reviewButton { padding: 9px 16px; font-weight: 600; border-radius: 5px; "
        "background: palette(highlight); color: palette(highlighted-text); }"
        "QToolButton#listView, QToolButton#gridView { padding: 4px 10px; border: 1px solid palette(mid); "
        "border-radius: 4px; background: palette(button); }"
        "QToolButton#listView:checked, QToolButton#gridView:checked { background: palette(highlight); "
        "color: palette(highlighted-text); }"
        "QPushButton#reviewButton:disabled { background: palette(button); color: palette(button-text); }"
        "QPushButton#reviewButton:focus { border: 1px solid palette(link); }"
        "QProgressBar#capacity { border: none; background: palette(mid); }"
        "QWidget#detailsPanel { background: palette(window); border-top: 1px solid palette(mid); }"
        "QToolButton#detailsToggle { border: none; color: palette(link); padding: 2px 4px; }"
        "QToolButton#detailsToggle:hover { background: palette(midlight); border-radius: 3px; }"
        "QFrame#transferStrip { background: palette(window); border-top: 1px solid palette(mid); }"
        "QLabel#transferSummary { font-size: 13px; font-weight: 600; }"
        "QLabel#transferSource { font-size: 12px; }"
        "QToolButton#clearSelection { border: none; color: palette(link); padding: 4px 6px; }"
        "QToolButton#clearSelection:hover { background: palette(midlight); border-radius: 3px; }"));

    m_splitter = new QSplitter(Qt::Horizontal, central);
    outer->addWidget(m_splitter, 1);

    auto *left = new QWidget(m_splitter);
    m_libraryPane = left;
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(9, 16, 6, 0);
    auto *librariesLabel = new QLabel(QStringLiteral("  LIBRARIES"), left);
    setMutedLabel(librariesLabel);
    leftLayout->addWidget(librariesLabel);
    m_libraryList = new LibraryListWidget(left);
    m_libraryList->setObjectName(QStringLiteral("libraryList"));
    m_libraryList->setItemDelegate(new LibraryItemDelegate(m_libraryList));
    m_libraryList->setWordWrap(true);
    m_libraryList->setAlternatingRowColors(false);
    m_libraryList->setIconSize(QSize(26, 26));
    m_libraryList->setSpacing(2);
    leftLayout->addWidget(m_libraryList, 1);
    connect(m_libraryList, &QListWidget::itemSelectionChanged, this,
            &MainWindow::onLibrarySelected);
    connect(m_libraryList, &LibraryListWidget::gamesDroppedOnLibrary, this,
            &MainWindow::onGamesDroppedOnLibrary);
    m_splitter->addWidget(left);

    auto *right = new QWidget(m_splitter);
    auto *rightLayout = new QVBoxLayout(right);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(0);
    m_search = new QLineEdit(right);
    m_search->setObjectName(QStringLiteral("search"));
    m_search->setAccessibleName(QStringLiteral("Search games"));
    m_search->setPlaceholderText(QStringLiteral("Search games    Ctrl+F"));
    m_search->setToolTip(QStringLiteral("Ctrl+F to search, Esc to clear"));
    auto *findGames = new QShortcut(QKeySequence::Find, this);
    connect(findGames, &QShortcut::activated, this, [this] {
        m_search->setFocus(Qt::ShortcutFocusReason);
        m_search->selectAll();
    });
    auto *clearSearch = new QShortcut(QKeySequence(Qt::Key_Escape), m_search);
    clearSearch->setContext(Qt::WidgetShortcut);
    connect(clearSearch, &QShortcut::activated, m_search, &QLineEdit::clear);
    m_search->setClearButtonEnabled(true);
    connect(m_search, &QLineEdit::textChanged, this, &MainWindow::onSearchChanged);
    auto *top = new QHBoxLayout();
    top->setContentsMargins(12, 12, 12, 8);
    top->setSpacing(6);
    top->addWidget(m_heading, 1);
    m_search->setMinimumWidth(175);
    m_search->setMaximumWidth(320);
    top->addWidget(m_search, 1);
    rightLayout->addLayout(top);
    m_headingSubtitle->setContentsMargins(12, 0, 12, 0);
    rightLayout->addWidget(m_headingSubtitle);

    auto *filterRow = new QHBoxLayout();
    filterRow->setSpacing(6);
    filterRow->setContentsMargins(12, 0, 12, 9);
    m_statusFilter = new QComboBox(right);
    m_statusFilter->setAccessibleName(QStringLiteral("Filter by status"));
    m_statusFilter->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_statusFilter->addItems({QStringLiteral("All statuses"), QStringLiteral("Ready"),
                              QStringLiteral("Blocked"), QStringLiteral("Warnings")});
    m_runtimeFilter = new QComboBox(right);
    m_runtimeFilter->setAccessibleName(QStringLiteral("Filter by runtime"));
    m_runtimeFilter->addItems({QStringLiteral("All runtimes"), QStringLiteral("Proton"),
                               QStringLiteral("Native"), QStringLiteral("Unknown")});
    m_sortMode = new QComboBox(right);
    m_sortMode->setAccessibleName(QStringLiteral("Sort games"));
    m_sortMode->addItem(QStringLiteral("Sort: name"), static_cast<int>(GameTableModel::SortMode::Name));
    m_sortMode->addItem(QStringLiteral("Sort: largest first"),
                        static_cast<int>(GameTableModel::SortMode::SizeLargest));
    m_sortMode->addItem(QStringLiteral("Sort: recently played"),
                        static_cast<int>(GameTableModel::SortMode::LastPlayed));
    m_sortMode->addItem(QStringLiteral("Sort: runtime"),
                        static_cast<int>(GameTableModel::SortMode::Runtime));
    m_sortMode->addItem(QStringLiteral("Sort: drive"),
                        static_cast<int>(GameTableModel::SortMode::Drive));
    m_sortMode->addItem(QStringLiteral("Sort: status"),
                        static_cast<int>(GameTableModel::SortMode::Status));
    filterRow->addWidget(m_statusFilter);
    filterRow->addWidget(m_runtimeFilter);
    top->addWidget(m_sortMode);
    auto *views = new QButtonGroup(this);
    auto makeButton = [&](const QString &name, const QString &text) {
        auto *button = new QToolButton(right);
        button->setObjectName(name);
        button->setText(text);
        button->setCheckable(true);
        button->setMinimumHeight(m_search->sizeHint().height());
        views->addButton(button);
        top->addWidget(button);
        return button;
    };
    auto *listButton = makeButton(QStringLiteral("listView"), QStringLiteral("List"));
    auto *gridButton = makeButton(QStringLiteral("gridView"), QStringLiteral("Grid"));
    m_allVisible = new QCheckBox(QStringLiteral("All visible"), right);
    m_allVisible->setObjectName(QStringLiteral("allVisible"));
    m_allVisible->setToolTip(QStringLiteral("Check or uncheck all visible games. Hidden games keep their checks."));
    connect(m_allVisible, &QCheckBox::clicked, this, [this] {
        onHeaderClicked(GameTableModel::CheckColumn);
    });
    filterRow->addWidget(m_allVisible);
    filterRow->addStretch();
    m_selectionCount = new QLabel(right);
    m_selectionCount->setObjectName(QStringLiteral("selectionCount"));
    setMutedLabel(m_selectionCount);
    filterRow->addWidget(m_selectionCount);
    rightLayout->addLayout(filterRow);
    connect(m_statusFilter, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_model->setStatusFilter(static_cast<GameTableModel::StatusFilter>(index));
        onSelectionChanged();
    });
    connect(m_runtimeFilter, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_model->setRuntimeFilter(static_cast<GameTableModel::RuntimeFilter>(index));
        onSelectionChanged();
    });
    connect(m_sortMode, &QComboBox::currentIndexChanged, this, [this](int) {
        const auto mode = static_cast<GameTableModel::SortMode>(m_sortMode->currentData().toInt());
        m_model->setSortMode(mode);
        updateSortIndicator();
        onSelectionChanged();
    });

    m_table = new GameTableView(right);
    m_table->setObjectName(QStringLiteral("gameTable"));
    m_model = new GameTableModel(this);
    m_table->setModel(m_model);
    connect(m_model, &GameTableModel::checkStateChanged, this, [this]() {
        auto *selection = m_table->selectionModel();
        for (const auto &index : selection->selectedRows(GameTableModel::CheckColumn)) {
            if (index.data(Qt::CheckStateRole).toInt() != Qt::Checked)
                selection->select(index, QItemSelectionModel::Deselect | QItemSelectionModel::Rows);
        }
        updateDestinationProjections();
        updateDetails();
        updateSummary();
    });
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setAlternatingRowColors(false);
    m_table->setSortingEnabled(false);
    m_table->setShowGrid(false);
    m_table->setWordWrap(false);
    m_table->setTextElideMode(Qt::ElideRight);
    m_table->setFrameShape(QFrame::NoFrame);
    m_table->verticalHeader()->setVisible(false);
    m_table->verticalHeader()->setDefaultSectionSize(76);
    m_table->horizontalHeader()->setStretchLastSection(false);
    m_table->horizontalHeader()->setMinimumSectionSize(32);
    m_table->horizontalHeader()->setHighlightSections(false);
    m_table->horizontalHeader()->setSectionsClickable(true);
    m_table->horizontalHeader()->setResizeContentsPrecision(80);
    m_table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_table->horizontalHeader()->setSortIndicatorShown(true);
    connect(m_table->horizontalHeader(), &QHeaderView::sectionClicked, this,
            &MainWindow::onHeaderClicked);
    m_table->horizontalHeader()->setSectionResizeMode(GameTableModel::CheckColumn,
                                                       QHeaderView::Fixed);
    m_table->setColumnWidth(GameTableModel::CheckColumn, 30);
    m_table->horizontalHeader()->setSectionResizeMode(GameTableModel::NameColumn,
                                                       QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(GameTableModel::SizeColumn,
                                                       QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(GameTableModel::DriveColumn,
                                                       QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(GameTableModel::RuntimeColumn,
                                                       QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(GameTableModel::LastPlayedColumn,
                                                       QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(GameTableModel::StatusColumn,
                                                       QHeaderView::Interactive);
    m_table->setColumnWidth(GameTableModel::DriveColumn, 150);
    m_table->setColumnWidth(GameTableModel::StatusColumn, 100);
    m_table->setIconSize(QSize(48, 64));

    QSettings savedSettings;
    const QByteArray headerState =
        savedSettings.value(QStringLiteral("window/tableHeader")).toByteArray();
    if (!headerState.isEmpty())
        m_table->horizontalHeader()->restoreState(headerState);
    // Upgrade the old default order without resetting saved widths or custom orders.
    auto *header = m_table->horizontalHeader();
    if (!header->sectionsMoved())
        header->moveSection(header->visualIndex(GameTableModel::SizeColumn), header->count() - 1);
    const int savedSort = savedSettings.value(QStringLiteral("window/sortMode"),
                                              static_cast<int>(GameTableModel::SortMode::Name)).toInt();
    const bool savedAscending =
        savedSettings.value(QStringLiteral("window/sortAscending"), true).toBool();
    m_model->setSort(static_cast<GameTableModel::SortMode>(savedSort), savedAscending);
    const int sortIndex = m_sortMode->findData(savedSort);
    if (sortIndex >= 0) {
        // Do not emit currentIndexChanged yet: its slot calls
        // onSelectionChanged(), which touches widgets (m_destination,
        // m_summary, ...) that are created later in buildUi().
        const QSignalBlocker blocker(m_sortMode);
        m_sortMode->setCurrentIndex(sortIndex);
    }
    updateSortIndicator();
    // Only add newly highlighted rows. Re-reading a stale row selection on
    // every filter change would silently re-check games unchecked in the grid.
    connect(m_table->selectionModel(), &QItemSelectionModel::selectionChanged, this,
            [this](const QItemSelection &added) {
        if (!added.isEmpty()) {
            const auto ids = checkedAppIds();
            QSet<quint32> checked(ids.begin(), ids.end());
            for (const auto &range : added) {
                for (int row = range.top(); row <= range.bottom(); ++row) {
                    const auto id = m_model->gameAt(row).appId;
                    if (id != 0)
                        checked.insert(id);
                }
            }
            m_model->setCheckedAppIds(checked);
        }
        onSelectionChanged();
    });
    connect(m_table, &QTableView::doubleClicked, this, &MainWindow::reviewMove);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_table, &QWidget::customContextMenuRequested, this,
            &MainWindow::showGameContextMenu);

    m_detailsPanel = new QWidget(right);
    m_detailsPanel->setObjectName(QStringLiteral("detailsPanel"));
    auto *detailsLayout = new QVBoxLayout(m_detailsPanel);
    detailsLayout->setContentsMargins(9, 5, 9, 5);
    detailsLayout->setSpacing(3);
    auto *detailsHeader = new QHBoxLayout();
    detailsHeader->setSpacing(8);
    m_detailsSummary = new QLabel(m_detailsPanel);
    m_detailsSummary->setObjectName(QStringLiteral("detailsSummary"));
    m_detailsSummary->setTextFormat(Qt::PlainText);
    m_detailsSummary->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_detailsSummary->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    detailsHeader->addWidget(m_detailsSummary, 1);
    m_detailsToggle = new QToolButton(m_detailsPanel);
    m_detailsToggle->setObjectName(QStringLiteral("detailsToggle"));
    m_detailsToggle->setCheckable(true);
    m_detailsToggle->setText(QStringLiteral("Details ▾"));
    m_detailsToggle->setToolButtonStyle(Qt::ToolButtonTextOnly);
    detailsHeader->addWidget(m_detailsToggle);
    detailsLayout->addLayout(detailsHeader);
    m_details = new QLabel(m_detailsPanel);
    m_details->setObjectName(QStringLiteral("detailsFull"));
    m_details->setWordWrap(true);
    m_details->setTextFormat(Qt::RichText);
    m_details->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_details->setVisible(false);
    m_details->setMinimumHeight(0);
    detailsLayout->addWidget(m_details);

    auto *contentSplitter = new QSplitter(Qt::Vertical, right);
    auto *stack = new QStackedWidget(contentSplitter);
    stack->addWidget(m_table);
    m_grid = new GameGrid(m_model, stack);
    stack->addWidget(m_grid);
    m_grid->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_grid, &QWidget::customContextMenuRequested, this, &MainWindow::showGameContextMenu);
    connect(m_grid, &GameGrid::reviewRequested, this, [this](const QModelIndex &tile) {
        if (!tile.isValid())
            return;
        m_model->setData(tile.siblingAtColumn(GameTableModel::CheckColumn), Qt::Checked,
                         Qt::CheckStateRole);
        reviewMove();
    });
    connect(m_grid->selectionModel(), &QItemSelectionModel::currentChanged,
            this, [this](const QModelIndex &current) {
        if (current.isValid()) {
            m_table->selectionModel()->setCurrentIndex(current, QItemSelectionModel::NoUpdate);
            updateDetails();
        }
    });
    connect(views, &QButtonGroup::buttonToggled, this,
            [this, gridButton, stack](QAbstractButton *button, bool checked) {
        if (!checked)
            return;
        const bool grid = button == gridButton;
        stack->setCurrentIndex(grid ? 1 : 0);
        const auto current = m_table->currentIndex();
        if (current.isValid()) {
            if (grid)
                m_grid->setCurrentIndex(current.siblingAtColumn(GameTableModel::NameColumn));
            else
                m_table->scrollTo(current);
        }
        stack->currentWidget()->setFocus();
        QSettings().setValue(QStringLiteral("window/grid"), grid);
    });
    contentSplitter->addWidget(stack);
    contentSplitter->addWidget(m_detailsPanel);
    contentSplitter->setStretchFactor(0, 4);
    contentSplitter->setStretchFactor(1, 1);
    contentSplitter->setChildrenCollapsible(false);
    contentSplitter->setSizes({540, 48});
    rightLayout->addWidget(contentSplitter, 1);
    connect(m_detailsToggle, &QToolButton::toggled, this, [this, contentSplitter](bool open) {
        m_details->setVisible(open);
        m_detailsToggle->setText(open ? QStringLiteral("Details ▴")
                                      : QStringLiteral("Details ▾"));
        contentSplitter->setSizes(open ? QList<int>{420, 260} : QList<int>{540, 48});
    });

    auto *transfer = new QFrame(central);
    transfer->setObjectName(QStringLiteral("transferStrip"));
    auto *transferLayout = new QHBoxLayout(transfer);
    transferLayout->setContentsMargins(12, 8, 12, 8);
    transferLayout->setSpacing(14);
    auto *transferText = new QVBoxLayout();
    transferText->setSpacing(1);
    m_summary = new QLabel(transfer);
    m_summary->setObjectName(QStringLiteral("transferSummary"));
    m_summary->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_sourceSummary = new QLabel(transfer);
    setMutedLabel(m_sourceSummary);
    m_sourceSummary->setTextFormat(Qt::PlainText);
    m_sourceSummary->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_sourceSummary->setObjectName(QStringLiteral("transferSource"));
    m_sourceSummary->setTextInteractionFlags(Qt::TextSelectableByMouse);
    transferText->addWidget(m_summary);
    transferText->addWidget(m_sourceSummary);
    transferLayout->addLayout(transferText, 1);

    auto *destinationLabel = new QLabel(QStringLiteral("Move to"), transfer);
    transferLayout->addWidget(destinationLabel);
    m_destination = new QComboBox(transfer);
    m_destination->setObjectName(QStringLiteral("destination"));
    m_destination->setAccessibleName(QStringLiteral("Destination library"));
    m_destination->setMinimumWidth(200);
    m_destination->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_destination->setMinimumContentsLength(24);
    connect(m_destination, &QComboBox::currentIndexChanged, this, [this](int) {
        updateSummary();
    });
    transferLayout->addWidget(m_destination);
    auto *destinationBox = new QVBoxLayout();
    destinationBox->setSpacing(4);
    m_projectionLabel = new QLabel(transfer);
    m_projectionLabel->setObjectName(QStringLiteral("transferProjection"));
    destinationBox->addWidget(m_projectionLabel);
    m_capacity = new QProgressBar(transfer);
    m_capacity->setAccessibleName(QStringLiteral("Estimated destination usage during payload copy"));
    m_capacity->setObjectName(QStringLiteral("capacity"));
    m_capacity->setTextVisible(false);
    m_capacity->setFixedHeight(5);
    destinationBox->addWidget(m_capacity);
    transferLayout->addLayout(destinationBox);

    m_clearSelection = new QToolButton(transfer);
    m_clearSelection->setObjectName(QStringLiteral("clearSelection"));
    m_clearSelection->setText(QStringLiteral("Clear"));
    m_clearSelection->setToolTip(QStringLiteral("Clear all checked games, including hidden games"));
    connect(m_clearSelection, &QToolButton::clicked, this, [this]() {
        m_table->clearSelection();
        m_model->setCheckedAppIds({});
        updateDestinationProjections();
        updateDetails();
        updateSummary();
    });
    transferLayout->insertWidget(1, m_clearSelection);

    m_reviewButton = new QPushButton(QStringLiteral("Review transfer →"), transfer);
    m_reviewButton->setObjectName(QStringLiteral("reviewButton"));
    m_reviewButton->setDefault(true);
    connect(m_reviewButton, &QPushButton::clicked, this, &MainWindow::reviewMove);
    transferLayout->addWidget(m_reviewButton);
    outer->addWidget(transfer);
    (savedSettings.value(QStringLiteral("window/grid"), false).toBool()
        ? gridButton : listButton)->setChecked(true);

    m_splitter->addWidget(right);
    m_splitter->setStretchFactor(0, 0);
    m_splitter->setStretchFactor(1, 1);
    m_splitter->setSizes({240, 1020});
    const QByteArray splitterState =
        savedSettings.value(QStringLiteral("window/splitter")).toByteArray();
    if (!splitterState.isEmpty())
        m_splitter->restoreState(splitterState);
    const bool sidebarVisible =
        savedSettings.value(QStringLiteral("window/sidebarVisible"), true).toBool();
    m_sidebarAction->setChecked(sidebarVisible);
    m_libraryPane->setVisible(sidebarVisible);

    m_artwork = new ArtworkProvider(this);
    connect(m_artwork, &ArtworkProvider::artworkReady, this, &MainWindow::onArtworkReady);

    setCentralWidget(central);
    statusBar()->showMessage(QStringLiteral("Ready"));
    updateSortIndicator();
    applyDensity();
    updateSteamBanner();
}

void MainWindow::populateRoots()
{
    QStringList notes;
    QSettings settings;
    const QString overrideRoot = settings.value(QStringLiteral("steam/root")).toString();
    const QVector<slm::SteamRoot> roots = slm::detectSteamRoots(overrideRoot, &notes);
    if (roots.isEmpty()) {
        if (m_roots.isEmpty())
            setBannerMessage(QStringLiteral("No Steam installation was found. Install Steam, or "
                                            "start the app with a Steam root override."),
                             QStringLiteral("#c0392b"));
        return;
    }
    QString previous;
    if (m_rootCombo->currentIndex() >= 0 && m_rootCombo->currentIndex() < m_roots.size())
        previous = m_roots.at(m_rootCombo->currentIndex()).path;

    m_roots = roots;
    QSignalBlocker blocker(m_rootCombo);
    m_rootCombo->clear();
    for (const slm::SteamRoot &root : m_roots) {
        m_rootCombo->addItem(QStringLiteral("%1 (%2)").arg(root.path, root.kindName()), root.path);
    }
    int index = 0;
    if (!previous.isEmpty()) {
        for (int i = 0; i < m_roots.size(); ++i) {
            if (m_roots.at(i).path == previous) {
                index = i;
                break;
            }
        }
    }
    m_rootCombo->setCurrentIndex(index);
    m_rootAction->setVisible(m_roots.size() > 1);
}

void MainWindow::rescan()
{
    if (m_closing)
        return;
    if (m_moveThread || m_moveProgress) {
        statusBar()->showMessage(QStringLiteral("Cannot rescan while a move queue is running."));
        return;
    }
    if (m_scanThread || m_scanInProgress) {
        statusBar()->showMessage(QStringLiteral("A scan is already running…"));
        return;
    }
    populateRoots();
    if (m_roots.isEmpty()) {
        setBannerMessage(QStringLiteral("No Steam installation was found."), QStringLiteral("#c0392b"));
        return;
    }
    startScan();
}

void MainWindow::startScan()
{
    if (m_closing || m_roots.isEmpty() || m_scanInProgress)
        return;
    const int index = qBound(0, m_rootCombo->currentIndex(), m_roots.size() - 1);
    const slm::SteamRoot root = m_roots.at(index);
    if (!m_model->hasScan() || m_scan.root.path != root.path) {
        slm::SteamScan cached;
        QString cacheError;
        if (slm::ScanCache::load(root, &cached, &cacheError)) {
            applyCachedScan(cached);
        } else if (m_scan.root.path != root.path) {
            resetSizes();
            m_scan = slm::SteamScan{};
            m_model->setScan(m_scan);
            populateLibraries();
            populateDestinations();
        }
    }
    m_scanIsCached = true;
    m_scanInProgress = true;
    setCursor(Qt::BusyCursor);
    const bool showingCache = m_model->rowCount() > 0;
    m_headingSubtitle->setText(
        showingCache ? QStringLiteral("Showing cached library · refreshing…")
                     : QStringLiteral("Scanning %1…").arg(root.path));
    setBannerMessage(showingCache
                         ? QStringLiteral("Showing cached library data · refreshing in background…")
                         : QStringLiteral("Scanning %1…").arg(root.path),
                     QStringLiteral("#2d6cdf"));
    m_reviewButton->setEnabled(false);

    auto *thread = new ScanThread(root, this);
    m_scanThread = thread;
    connect(thread, &ScanThread::scanReady, this, &MainWindow::onScanReady);
    connect(thread, &QThread::finished, this, [this, thread]() {
        if (m_scanThread == thread)
            m_scanThread = nullptr;
        m_scanInProgress = false;
        unsetCursor();
        updateSteamBanner();
        thread->deleteLater();
    });
    thread->start();
}

void MainWindow::resetSizes()
{
    ++m_scanGeneration;
    m_sizeCache.clear();
    if (m_sizeThread)
        m_sizeThread->requestInterruption();
}

void MainWindow::applyCachedScan(const slm::SteamScan &scan)
{
    m_scan = scan;
    m_scanIsCached = true;
    resetSizes();
    distinguishLibraries(m_scan);
    m_model->setScan(m_scan, true);
    m_libraryFilter.clear();
    populateLibraries();
    populateDestinations();
    requestArtworkForScan();
    onSelectionChanged();
}

void MainWindow::onScanReady(const slm::SteamScan &scan, const QString &error)
{
    if (m_closing)
        return;
    if (!error.isEmpty()) {
        QMessageBox::critical(this, QStringLiteral("Scan failed"), error);
        m_headingSubtitle->setText(QStringLiteral("Scan failed"));
        setBannerMessage(QStringLiteral("Scan failed: %1").arg(error), QStringLiteral("#c0392b"));
        return;
    }
    m_scan = scan;
    m_scanIsCached = false;
    QString cacheError;
    if (!slm::ScanCache::save(scan, &cacheError)) {
        // Cache is a startup convenience only; failure is not fatal.
    }
    resetSizes();
    distinguishLibraries(m_scan);
    m_model->setScan(m_scan);
    m_libraryFilter.clear();
    populateLibraries();
    populateDestinations();
    updateSteamBanner();
    onSelectionChanged();

    int games = 0;
    for (const slm::Game &game : scan.games) {
        if (game.category == slm::GameCategory::Game)
            ++games;
    }
    updateFilterCounts();
    const QString subtitle = QStringLiteral("%1 · %2 libraries · %3 games")
                                 .arg(scan.root.kindName())
                                 .arg(scan.libraries.size())
                                 .arg(games);
    m_headingSubtitle->setText(subtitle);
    statusBar()->showMessage(QStringLiteral("%1 · root %2").arg(subtitle, scan.root.path));
    requestArtworkForScan();

    if (m_firstScan) {
        m_firstScan = false;
        promptUnfinishedOperations();
    }
}

void MainWindow::populateLibraries()
{
    QSignalBlocker blocker(m_libraryList);
    m_libraryList->clear();
    m_heading->setText(QStringLiteral("All games"));

    int gameCount = 0;
    for (const slm::Game &game : m_scan.games) {
        if (game.category == slm::GameCategory::Game)
            ++gameCount;
    }
    auto *all = new QListWidgetItem(QStringLiteral("All games"));
    all->setData(Qt::UserRole, QString());
    all->setData(ui::SubtitleRole, gameCount == 1 ? QStringLiteral("1 game")
                                                : QStringLiteral("%1 games").arg(gameCount));
    all->setData(ui::UsagePercentRole, -1);
    all->setIcon(ui::allLibrariesIcon());
    all->setToolTip(QStringLiteral("Show games from every library"));
    all->setSizeHint(QSize(0, 70));
    m_libraryList->addItem(all);

    for (const slm::Library &library : m_scan.libraries) {
        int count = 0;
        for (const slm::Game &game : m_scan.games) {
            if (game.category == slm::GameCategory::Game
                && slm::canonicalOrAbsolute(game.libraryPath)
                    == slm::canonicalOrAbsolute(library.path))
                ++count;
        }
        auto *item = new QListWidgetItem(ui::driveDisplayName(library));
        item->setData(Qt::UserRole, library.path);
        if (!ui::isLibraryAvailable(library)) {
            item->setData(ui::SubtitleRole,
                          QStringLiteral("Unavailable · %1 %2")
                              .arg(count)
                              .arg(count == 1 ? QStringLiteral("game") : QStringLiteral("games")));
            item->setData(ui::UsagePercentRole, -1);
        } else if (m_scanIsCached) {
            const QString fs = library.mount.fsType.isEmpty()
                ? QString()
                : QStringLiteral(" · %1").arg(library.mount.fsType);
            item->setData(ui::SubtitleRole,
                          QStringLiteral("Refreshing space…%1 · %2 %3")
                              .arg(fs)
                              .arg(count)
                              .arg(count == 1 ? QStringLiteral("game") : QStringLiteral("games")));
            item->setData(ui::UsagePercentRole, -1);
        } else {
            item->setData(ui::SubtitleRole, QStringLiteral("%1 free · %2 · %3 %4")
                              .arg(slm::formatBytes(library.mount.freeBytes), library.mount.fsType)
                              .arg(count).arg(count == 1 ? QStringLiteral("game") : QStringLiteral("games")));
            const int usage = library.mount.totalBytes > 0
                ? static_cast<int>(((library.mount.totalBytes - library.mount.freeBytes) * 100)
                                   / library.mount.totalBytes)
                : -1;
            item->setData(ui::UsagePercentRole, qBound(-1, usage, 100));
        }
        item->setIcon(ui::driveIcon(library));
        item->setToolTip(ui::driveTooltip(library, !m_scanIsCached));
        item->setSizeHint(QSize(0, 70));
        m_libraryList->addItem(item);
    }
    if (m_libraryList->count() > 0)
        m_libraryList->setCurrentRow(0);
}

void MainWindow::populateDestinations()
{
    const QString previous = m_destination->currentData().toString();
    QSignalBlocker blocker(m_destination);
    m_destination->clear();
    m_destination->addItem(QStringLiteral("Choose destination…"), QString());
    for (const slm::Library &library : m_scan.libraries) {
        const QString label = !ui::isLibraryAvailable(library)
            ? QStringLiteral("%1 — unavailable").arg(ui::driveDisplayName(library))
            : m_scanIsCached
                ? QStringLiteral("%1 — refreshing…").arg(ui::driveDisplayName(library))
                : QStringLiteral("%1 — %2")
                      .arg(ui::driveDisplayName(library),
                           library.mount.fsType.isEmpty() ? QStringLiteral("?")
                                                          : library.mount.fsType.toUpper());
        m_destination->addItem(ui::driveIcon(library), label, library.path);
        m_destination->setItemData(m_destination->count() - 1,
                                   ui::driveTooltip(library, !m_scanIsCached),
                                   Qt::ToolTipRole);
    }
    if (!previous.isEmpty()) {
        const int index = m_destination->findData(previous);
        if (index >= 0)
            m_destination->setCurrentIndex(index);
    }
    if (m_destination->currentIndex() < 0)
        m_destination->setCurrentIndex(0);
    m_destination->setEnabled(m_destination->count() > 1);
    updateDestinationProjections();
}

void MainWindow::updateDestinationProjections()
{
    const QVector<quint32> selected = checkedAppIds();
    quint64 payload = 0;
    QSet<QString> selectedLibraries;
    for (quint32 appId : selected) {
        const slm::Game *game = m_scan.findGame(appId);
        if (!game)
            continue;
        payload += game->sizeOnDisk;
        selectedLibraries.insert(slm::canonicalOrAbsolute(game->libraryPath));
    }
    auto *model = qobject_cast<QStandardItemModel *>(m_destination->model());
    for (int i = 0; i < m_destination->count(); ++i) {
        const QString path = m_destination->itemData(i).toString();
        if (path.isEmpty()) {
            m_destination->setItemText(i, QStringLiteral("Choose destination…"));
            continue;
        }
        const slm::Library *library = libraryFor(path);
        if (!library)
            continue;
        QString label = ui::driveDisplayName(*library);
        bool blocked = false;
        QString reason;
        if (!ui::isLibraryAvailable(*library)) {
            blocked = true;
            label += QStringLiteral(" · unavailable");
            reason = QStringLiteral("This Steam library is not available (path or steamapps "
                                    "directory is missing). Mount the drive, then rescan.");
        } else if (m_scanIsCached) {
            blocked = true;
            label += QStringLiteral(" · refreshing…");
            reason = QStringLiteral("Refreshing drive mounts and free space in background…");
        } else if (selectedLibraries.contains(slm::canonicalOrAbsolute(library->path))) {
            blocked = true;
            label += QStringLiteral(" · current library");
            reason = QStringLiteral("This is the source library of at least one selected game.");
        } else if (payload > 0 && payload > library->mount.freeBytes) {
            blocked = true;
            label += QStringLiteral(" — needs %1, only %2 free")
                         .arg(slm::formatBytes(payload),
                              slm::formatBytes(library->mount.freeBytes));
            reason = QStringLiteral("Not enough free space for the selected game payload.");
        } else {
            label += QStringLiteral(" — %1 free").arg(slm::formatBytes(library->mount.freeBytes));
        }
        m_destination->setItemText(i, label);
        QString tooltip = ui::driveTooltip(*library, !m_scanIsCached);
        if (!reason.isEmpty())
            tooltip += QStringLiteral("\n\n%1").arg(reason);
        if (payload > 0 && ui::isLibraryAvailable(*library) && !m_scanIsCached) {
            tooltip += QStringLiteral("\nPayload to copy: %1. Review checks additional space for "
                                      "prefixes, shader caches and Workshop files.")
                           .arg(slm::formatBytes(payload));
        }
        m_destination->setItemData(i, tooltip, Qt::ToolTipRole);
        if (model) {
            if (QStandardItem *item = model->item(i)) {
                Qt::ItemFlags flags = item->flags() | Qt::ItemIsEnabled;
                if (blocked)
                    flags &= ~Qt::ItemIsEnabled;
                item->setFlags(flags);
            }
        }
    }
    if (m_destination->currentIndex() > 0) {
        const QModelIndex current = m_destination->model()->index(m_destination->currentIndex(), 0);
        const slm::Library *currentLibrary = libraryFor(selectedDestination());
        const bool unavailable = currentLibrary && !ui::isLibraryAvailable(*currentLibrary);
        // Keep an over-capacity destination visible so the user can see the shortfall,
        // but reset if the destination is unavailable or is a source library.
        if (!(current.flags() & Qt::ItemIsEnabled)
            && (unavailable || m_scanIsCached
                || selectedLibraries.contains(slm::canonicalOrAbsolute(selectedDestination())))) {
            const QSignalBlocker blocker(m_destination);
            m_destination->setCurrentIndex(0);
        }
    }
}

void MainWindow::onRootChanged(int index)
{
    Q_UNUSED(index);
    if (m_moveThread || m_moveProgress)
        return;
    if (m_scanInProgress || m_roots.isEmpty())
        return;
    startScan();
}

void MainWindow::onLibrarySelected()
{
    const QListWidgetItem *item = m_libraryList->currentItem();
    if (!item)
        return;
    m_libraryFilter = item->data(Qt::UserRole).toString();
    m_heading->setText(item->text());
    m_model->setLibraryFilter(m_libraryFilter);
    onSelectionChanged();
}

void MainWindow::onSelectionChanged()
{
    updateDestinationProjections();
    updateDetails();
    updateSummary();
}

void MainWindow::onSearchChanged(const QString &text)
{
    m_model->setSearchText(text);
    onSelectionChanged();
}

void MainWindow::onShowToolsToggled(bool show)
{
    m_model->setShowTools(show);
    updateFilterCounts();
    onSelectionChanged();
}

void MainWindow::showGameContextMenu(const QPoint &pos)
{
    QAbstractItemView *view = m_table;
    if (sender() == m_grid)
        view = m_grid;
    const QModelIndex clicked = view->indexAt(pos);
    if (!clicked.isValid())
        return;
    bool ok = false;
    const quint32 clickedAppId = clicked.data(GameTableModel::AppIdRole).toUInt(&ok);
    if (!ok || clickedAppId == 0)
        return;
    const slm::Game *game = m_scan.findGame(clickedAppId);
    if (!game)
        return;
    const slm::Library *library = libraryFor(game->libraryPath);
    if (!library)
        return;

    QMenu menu(this);
    // Opening a folder or inspecting a game must not edit the transfer batch.
    auto selected = checkedAppIds();
    if (!selected.contains(clickedAppId))
        selected.append(clickedAppId);
    const QString moveLabel = selected.size() > 1
        ? QStringLiteral("Move %1 selected games to").arg(selected.size())
        : QStringLiteral("Move to");
    QMenu *moveMenu = menu.addMenu(moveLabel);
    bool anyDestination = false;
    for (int i = 0; i < m_destination->count(); ++i) {
        const QString path = m_destination->itemData(i).toString();
        if (path.isEmpty())
            continue;
        if (slm::canonicalOrAbsolute(path) == slm::canonicalOrAbsolute(library->path))
            continue;
        const slm::Library *destLib = libraryFor(path);
        if (!destLib || !ui::isLibraryAvailable(*destLib))
            continue;
        anyDestination = true;
        QAction *action = moveMenu->addAction(m_destination->itemText(i));
        connect(action, &QAction::triggered, this, [this, selected, path]() {
            m_model->setCheckedAppIds(QSet<quint32>(selected.begin(), selected.end()));
            onSelectionChanged();
            m_destination->setCurrentIndex(m_destination->findData(path));
            reviewMove();
        });
    }
    moveMenu->setEnabled(anyDestination);
    menu.addSeparator();

    const QString payload = library->steamappsPath()
        + QStringLiteral("/common/") + game->installDir;
    QAction *openGame = menu.addAction(QStringLiteral("Open install folder"));
    connect(openGame, &QAction::triggered, this,
            [payload]() { QDesktopServices::openUrl(QUrl::fromLocalFile(payload)); });

    bool prefixExists = false;
    const QString prefix = slm::resolvePrefixPath(*library, game->appId, &prefixExists);
    QAction *openPrefix = menu.addAction(QStringLiteral("Open Proton prefix"));
    openPrefix->setEnabled(prefixExists);
    connect(openPrefix, &QAction::triggered, this,
            [prefix]() { QDesktopServices::openUrl(QUrl::fromLocalFile(prefix)); });

    QAction *openManifest = menu.addAction(QStringLiteral("Open manifest folder"));
    const QString manifestDir = QFileInfo(game->manifestPath).absolutePath();
    connect(openManifest, &QAction::triggered, this, [manifestDir]() {
        QDesktopServices::openUrl(QUrl::fromLocalFile(manifestDir));
    });
    menu.addSeparator();
    QAction *copyAppId = menu.addAction(QStringLiteral("Copy appid %1").arg(clickedAppId));
    connect(copyAppId, &QAction::triggered, this, [clickedAppId]() {
        QApplication::clipboard()->setText(QString::number(clickedAppId));
    });
    QAction *steamDb = menu.addAction(QStringLiteral("Open on SteamDB"));
    connect(steamDb, &QAction::triggered, this, [clickedAppId]() {
        QDesktopServices::openUrl(
            QUrl(QStringLiteral("https://steamdb.info/app/%1/").arg(clickedAppId)));
    });
    if (game->category == slm::GameCategory::Game
        && game->runtime != slm::RuntimeKind::Native) {
        QAction *protonDb = menu.addAction(QStringLiteral("Open on ProtonDB"));
        connect(protonDb, &QAction::triggered, this, [clickedAppId]() {
            QDesktopServices::openUrl(
                QUrl(QStringLiteral("https://www.protondb.com/app/%1").arg(clickedAppId)));
        });
    }
    menu.exec(view->viewport()->mapToGlobal(pos));
}

void MainWindow::applyDensity()
{
    const bool compact =
        QSettings().value(QStringLiteral("appearance/compact"), true).toBool();
    m_table->verticalHeader()->setDefaultSectionSize(compact ? 54 : 76);
    m_table->setIconSize(compact ? QSize(62, 44) : QSize(84, 64));
    m_headingSubtitle->setVisible(!compact);
    QFont headingFont = QApplication::font();
    headingFont.setPointSizeF(headingFont.pointSizeF() + (compact ? 4.0 : 8.0));
    headingFont.setBold(true);
    m_heading->setFont(headingFont);
    if (m_detailsPanel)
        m_detailsPanel->setMinimumHeight(compact ? 36 : 42);
}

void MainWindow::onHeaderClicked(int section)
{
    GameTableModel::SortMode mode = GameTableModel::SortMode::Name;
    switch (section) {
    case GameTableModel::CheckColumn: {
        const auto ids = checkedAppIds();
        QSet<quint32> checked(ids.begin(), ids.end());
        const bool all = ids.size() - m_model->hiddenCheckedCount() == m_model->rowCount();
        for (int row = 0; row < m_model->rowCount(); ++row) {
            const auto id = m_model->gameAt(row).appId;
            if (all)
                checked.remove(id);
            else
                checked.insert(id);
        }
        m_table->clearSelection();
        m_model->setCheckedAppIds(checked);
        updateDestinationProjections();
        updateSummary();
        return;
    }
    case GameTableModel::NameColumn:
        mode = GameTableModel::SortMode::Name;
        break;
    case GameTableModel::SizeColumn:
        mode = GameTableModel::SortMode::SizeLargest;
        break;
    case GameTableModel::DriveColumn:
        mode = GameTableModel::SortMode::Drive;
        break;
    case GameTableModel::RuntimeColumn:
        mode = GameTableModel::SortMode::Runtime;
        break;
    case GameTableModel::LastPlayedColumn:
        mode = GameTableModel::SortMode::LastPlayed;
        break;
    case GameTableModel::StatusColumn:
        mode = GameTableModel::SortMode::Status;
        break;
    default:
        return;
    }
    bool ascending = true;
    if (m_model->sortMode() == mode)
        ascending = !m_model->sortAscending();
    else if (mode == GameTableModel::SortMode::SizeLargest
             || mode == GameTableModel::SortMode::LastPlayed)
        ascending = false;
    m_model->setSort(mode, ascending);
    const QSignalBlocker blocker(m_sortMode);
    const int comboIndex = m_sortMode->findData(static_cast<int>(mode));
    if (comboIndex >= 0)
        m_sortMode->setCurrentIndex(comboIndex);
    m_table->horizontalHeader()->setSortIndicator(
        section, ascending ? Qt::AscendingOrder : Qt::DescendingOrder);
    onSelectionChanged();
}

void MainWindow::updateSortIndicator()
{
    int section = GameTableModel::NameColumn;
    switch (m_model->sortMode()) {
    case GameTableModel::SortMode::Name:
        section = GameTableModel::NameColumn;
        break;
    case GameTableModel::SortMode::SizeLargest:
        section = GameTableModel::SizeColumn;
        break;
    case GameTableModel::SortMode::Drive:
        section = GameTableModel::DriveColumn;
        break;
    case GameTableModel::SortMode::Runtime:
        section = GameTableModel::RuntimeColumn;
        break;
    case GameTableModel::SortMode::LastPlayed:
        section = GameTableModel::LastPlayedColumn;
        break;
    case GameTableModel::SortMode::Status:
        section = GameTableModel::StatusColumn;
        break;
    }
    m_table->horizontalHeader()->setSortIndicator(
        section, m_model->sortAscending() ? Qt::AscendingOrder : Qt::DescendingOrder);
}

void MainWindow::updateFilterCounts()
{
    int ready = 0;
    int blocked = 0;
    int warnings = 0;
    for (const slm::Game &game : m_scan.games) {
        if (!m_showToolsAction->isChecked()
            && (game.category == slm::GameCategory::Tool
                || game.category == slm::GameCategory::SystemComponent
                || game.category == slm::GameCategory::Broken))
            continue;
        bool blocker = false;
        bool warning = false;
        for (const slm::Issue &issue : game.issues) {
            blocker = blocker || issue.isBlocker();
            warning = warning || !issue.isBlocker();
        }
        if (blocker)
            ++blocked;
        else if (warning)
            ++warnings;
        else
            ++ready;
    }
    m_statusFilter->setItemText(0, QStringLiteral("All statuses (%1)").arg(ready + blocked + warnings));
    m_statusFilter->setItemText(1, QStringLiteral("Ready (%1)").arg(ready));
    m_statusFilter->setItemText(2, QStringLiteral("Blocked (%1)").arg(blocked));
    m_statusFilter->setItemText(3, QStringLiteral("Warnings (%1)").arg(warnings));
}

void MainWindow::onGamesDroppedOnLibrary(const QString &libraryPath,
                                         const QList<quint32> &appIds)
{
    if (libraryPath.isEmpty() || appIds.isEmpty())
        return;
    if (const slm::Library *target = libraryFor(libraryPath);
        target && !ui::isLibraryAvailable(*target)) {
        QMessageBox::warning(this, QStringLiteral("Destination unavailable"),
                             QStringLiteral("The destination Steam library (%1) is not available. "
                                            "Mount the drive, then rescan.")
                                 .arg(ui::driveDisplayName(*target)));
        return;
    }
    selectGamesByIds(appIds);
    const int index = m_destination->findData(libraryPath);
    if (index >= 0)
        m_destination->setCurrentIndex(index);
    updateSummary();
    reviewMove();
}

void MainWindow::selectGamesByIds(const QList<quint32> &appIds)
{
    if (!m_table->selectionModel() || !m_model)
        return;
    QSet<quint32> wanted;
    for (quint32 appId : appIds)
        wanted.insert(appId);
    m_table->clearSelection();
    m_model->setCheckedAppIds({});
    QModelIndex first;
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const QModelIndex nameIndex = m_model->index(row, GameTableModel::NameColumn);
        bool ok = false;
        const quint32 appId = nameIndex.data(GameTableModel::AppIdRole).toUInt(&ok);
        if (!ok || !wanted.contains(appId))
            continue;
        m_table->selectionModel()->select(
            nameIndex, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        if (!first.isValid())
            first = nameIndex;
    }
    if (first.isValid()) {
        m_table->setCurrentIndex(first);
        m_table->scrollTo(first);
    } else {
        QMessageBox::information(this, QStringLiteral("Games not visible"),
                                 QStringLiteral("The dropped games are hidden by the current filter."));
    }
}

QVector<quint32> MainWindow::checkedAppIds() const
{
    return m_model ? m_model->checkedAppIds() : QVector<quint32>();
}

const slm::Game *MainWindow::selectedGame() const
{
    const QModelIndex index = m_table->currentIndex();
    if (!index.isValid())
        return nullptr;
    return &m_model->gameAt(index.row());
}

const slm::Library *MainWindow::libraryFor(const QString &path) const
{
    const QString canonical = slm::canonicalOrAbsolute(path);
    for (const slm::Library &library : m_scan.libraries) {
        if (slm::canonicalOrAbsolute(library.path) == canonical)
            return &library;
    }
    return nullptr;
}

QString MainWindow::selectedDestination() const
{
    return m_destination->currentData().toString();
}

void MainWindow::updateDetails()
{
    const QString muted = ui::isDarkTheme() ? QStringLiteral("#aab4c0")
                                            : QStringLiteral("#66717d");
    const slm::Game *game = selectedGame();
    if (!game) {
        QString summary;
        QString html;
        if (!m_libraryFilter.isEmpty()) {
            const slm::Library *library = libraryFor(m_libraryFilter);
            if (library) {
                int count = 0;
                quint64 total = 0;
                const slm::Game *largest = nullptr;
                for (const slm::Game &candidate : m_scan.games) {
                    if (candidate.category != slm::GameCategory::Game)
                        continue;
                    if (slm::canonicalOrAbsolute(candidate.libraryPath)
                        != slm::canonicalOrAbsolute(library->path))
                        continue;
                    ++count;
                    total += candidate.sizeOnDisk;
                    if (!largest || candidate.sizeOnDisk > largest->sizeOnDisk)
                        largest = &candidate;
                }
                if (!ui::isLibraryAvailable(*library)) {
                    html = QStringLiteral("<b>%1</b> <span style='color:%2'>· unavailable · "
                                          "%3 game%4</span><br>")
                               .arg(ui::driveDisplayName(*library).toHtmlEscaped(), muted)
                               .arg(count)
                               .arg(count == 1 ? QString() : QStringLiteral("s"));
                    html += QStringLiteral("Library path or steamapps directory is missing. "
                                           "Mount the drive, then rescan.<br><br>");
                    summary = QStringLiteral("%1 · unavailable · %2 %3")
                                  .arg(ui::driveDisplayName(*library))
                                  .arg(count)
                                  .arg(count == 1 ? QStringLiteral("game") : QStringLiteral("games"));
                } else if (m_scanIsCached) {
                    html = QStringLiteral("<b>%1</b> <span style='color:%2'>· %3 · refreshing "
                                          "space… · %4 game%5</span><br>")
                               .arg(ui::driveDisplayName(*library).toHtmlEscaped(), muted,
                                    library->mount.fsType.toHtmlEscaped())
                               .arg(count)
                               .arg(count == 1 ? QString() : QStringLiteral("s"));
                    html += QStringLiteral("Installed: <b>%1</b>")
                                .arg(slm::formatBytes(total));
                    if (largest) {
                        html += QStringLiteral(" &nbsp; Largest: <b>%1</b> (%2)")
                                    .arg(largest->name.toHtmlEscaped(),
                                         slm::formatBytes(largest->sizeOnDisk));
                    }
                    html += QStringLiteral("<br>%1<br><br>")
                                .arg(compatDataDescription(*library).toHtmlEscaped());
                    summary = QStringLiteral("%1 · %2 %3 · refreshing space…")
                                  .arg(ui::driveDisplayName(*library))
                                  .arg(count)
                                  .arg(count == 1 ? QStringLiteral("game") : QStringLiteral("games"));
                } else {
                    html = QStringLiteral("<b>%1</b> <span style='color:%2'>· %3 · %4 free · "
                                          "%5 game%6</span><br>")
                               .arg(ui::driveDisplayName(*library).toHtmlEscaped(), muted,
                                    library->mount.fsType.toHtmlEscaped(),
                                    slm::formatBytes(library->mount.freeBytes))
                               .arg(count)
                               .arg(count == 1 ? QString() : QStringLiteral("s"));
                    html += QStringLiteral("Installed: <b>%1</b>")
                                .arg(slm::formatBytes(total));
                    if (largest) {
                        html += QStringLiteral(" &nbsp; Largest: <b>%1</b> (%2)")
                                    .arg(largest->name.toHtmlEscaped(),
                                         slm::formatBytes(largest->sizeOnDisk));
                    }
                    html += QStringLiteral("<br>%1<br><br>")
                                .arg(compatDataDescription(*library).toHtmlEscaped());
                    summary = QStringLiteral("%1 · %2 games · %3 free")
                                  .arg(ui::driveDisplayName(*library))
                                  .arg(count)
                                  .arg(slm::formatBytes(library->mount.freeBytes));
                }
            }
        }
        if (html.isEmpty()) {
            int count = 0;
            quint64 total = 0;
            for (const slm::Game &candidate : m_scan.games) {
                if (candidate.category != slm::GameCategory::Game)
                    continue;
                ++count;
                total += candidate.sizeOnDisk;
            }
            html = QStringLiteral("<b>All libraries</b><br>");
            html += QStringLiteral("%1 games across %2 libraries · %3 installed<br>")
                        .arg(count)
                        .arg(m_scan.libraries.size())
                        .arg(slm::formatBytes(total));
            if (!m_scan.root.path.isEmpty())
                html += QStringLiteral("%1 · %2<br>")
                            .arg(m_scan.root.kindName(), m_scan.root.path.toHtmlEscaped());
            summary = QStringLiteral("All libraries · %1 games · %2 installed")
                          .arg(count)
                          .arg(slm::formatBytes(total));
        }
        html += QStringLiteral("<br><span style='color:%1'>Select a game for details, or drag "
                               "games onto a library to move them.</span>")
                    .arg(muted);
        if (m_detailsSummary)
            m_detailsSummary->setText(summary.isEmpty() ? QStringLiteral("Select a game")
                                                         : summary);
        m_details->setText(html);
        return;
    }
    const slm::Library *library = libraryFor(game->libraryPath);
    QString html = QStringLiteral("<b>%1</b> &nbsp; <span style='color:%2'>appid %3</span><br>")
                       .arg(game->name.toHtmlEscaped(), muted)
                       .arg(game->appId);
    if (library) {
        html += QStringLiteral("Drive: <b>%1</b> <span style='color:%3'>%2</span><br>")
                    .arg(ui::driveDisplayName(*library).toHtmlEscaped(),
                         library->rawPath.toHtmlEscaped(), muted);
        if (!ui::isLibraryAvailable(*library)) {
            html += QStringLiteral("Filesystem: unavailable (library path or steamapps missing)<br>");
        } else if (m_scanIsCached) {
            html += QStringLiteral("Filesystem: %1 (refreshing space…)<br>")
                        .arg(library->mount.fsType.toHtmlEscaped());
        } else {
            html += QStringLiteral("Filesystem: %1 (%2) &nbsp; free: %3<br>")
                        .arg(library->mount.fsType,
                             library->mount.readOnly ? QStringLiteral("read-only")
                                                     : QStringLiteral("read-write"),
                             slm::formatBytes(library->mount.freeBytes));
        }
        html += QStringLiteral("compatdata: %1<br>").arg(compatDataDescription(*library).toHtmlEscaped());
    } else {
        html += QStringLiteral("Library: %1<br>").arg(game->libraryPath.toHtmlEscaped());
    }
    const QString runtime = slm::runtimeKindName(game->runtime);
    html += QStringLiteral("Runtime: <b>%1</b>").arg(runtime);
    if (!game->protonVersion.isEmpty())
        html += QStringLiteral(" <span style='color:%1'>(%2)</span>")
                    .arg(muted, game->protonVersion.toHtmlEscaped());
    html += QStringLiteral("<br>");
    const QString lastPlayed = game->lastPlayed > 0
        ? QLocale().toString(QDateTime::fromSecsSinceEpoch(game->lastPlayed),
                             QLocale::ShortFormat)
        : QStringLiteral("Never");
    html += QStringLiteral("Last played: %1 &nbsp; Build ID: %2<br>")
                .arg(lastPlayed,
                     game->buildId == 0 ? QStringLiteral("—") : QString::number(game->buildId));
    html += QStringLiteral("Install directory: %1<br>").arg(game->installDir.toHtmlEscaped());
    html += QStringLiteral("Manifest: %1<br>").arg(game->manifestPath.toHtmlEscaped());

    const auto cachedSizes = m_sizeCache.constFind(game->appId);
    if (cachedSizes != m_sizeCache.constEnd() && cachedSizes->ready) {
        html += QStringLiteral("Payload: %1 &nbsp; prefix %2 &nbsp; shader %3 &nbsp; workshop %4<br>")
                    .arg(game->sizeOnDisk == 0 ? QStringLiteral("unknown")
                                               : slm::formatBytes(game->sizeOnDisk),
                         slm::formatBytes(cachedSizes->prefix), slm::formatBytes(cachedSizes->shader),
                         slm::formatBytes(cachedSizes->workshop));
    } else {
        html += QStringLiteral("Payload: %1 &nbsp; <span style='color:%2'>prefix/shadercache/"
                               "workshop: calculating…</span><br>")
                    .arg(game->sizeOnDisk == 0 ? QStringLiteral("unknown")
                                               : slm::formatBytes(game->sizeOnDisk), muted);
        // Only the current selection needs a size scan. Coalesce rapid changes
        // by consulting the latest selection again when the old worker exits.
        if (m_sizeThread && m_sizeAppId != game->appId)
            m_sizeThread->requestInterruption();
        if (!m_closing && library && !m_sizeThread) {
            auto *thread = new SizeThread(*library, *game, this);
            m_sizeThread = thread;
            m_sizeAppId = game->appId;
            connect(thread, &SizeThread::sizesReady, this,
                    [this, generation = m_scanGeneration](quint32 id, quint64 prefix,
                                                          quint64 shader, quint64 workshop) {
                if (generation == m_scanGeneration)
                    onSizesReady(id, prefix, shader, workshop);
            });
            connect(thread, &QThread::finished, this, [this, thread] {
                m_sizeThread = nullptr;
                thread->deleteLater();
                if (!m_closing)
                    updateDetails();
            });
            thread->start();
        }
    }
    if (!game->issues.isEmpty()) {
        html += QStringLiteral("<br>");
        for (const slm::Issue &issue : game->issues) {
            const QString issueColor = issue.isBlocker()
                ? (ui::isDarkTheme() ? QStringLiteral("#ff6b6b") : QStringLiteral("#b72b2b"))
                : (ui::isDarkTheme() ? QStringLiteral("#ffb84d") : QStringLiteral("#9a6500"));
            html += QStringLiteral("<span style='color:%1'>%2:</span> %3")
                        .arg(issueColor,
                             issue.isBlocker() ? QStringLiteral("Blocker") : QStringLiteral("Warning"),
                             issue.message.toHtmlEscaped());
            if (!issue.detail.isEmpty())
                html += QStringLiteral(" — <span style='color:%1'>%2</span>")
                            .arg(muted, issue.detail.toHtmlEscaped());
            html += QStringLiteral("<br>");
        }
    }
    if (m_detailsSummary) {
        QStringList summary;
        summary << game->name;
        summary << slm::runtimeKindName(game->runtime);
        summary << (game->sizeOnDisk == 0 ? QStringLiteral("unknown size")
                                          : slm::formatBytes(game->sizeOnDisk));
        if (library)
            summary << ui::driveDisplayName(*library);
        const auto issueCount = game->issues.size();
        if (issueCount > 0)
            summary << QStringLiteral("%1 finding%2").arg(issueCount).arg(issueCount == 1 ? QString() : QStringLiteral("s"));
        m_detailsSummary->setText(summary.join(QStringLiteral(" · ")));
    }
    m_details->setText(html);
}

quint64 MainWindow::selectedPayloadBytes() const
{
    quint64 total = 0;
    for (quint32 appId : checkedAppIds()) {
        if (const slm::Game *game = m_scan.findGame(appId))
            total += game->sizeOnDisk;
    }
    return total;
}

QString MainWindow::reviewBlockReason() const
{
    if (m_scanInProgress || !m_scanThread.isNull())
        return QStringLiteral("Scanning the Steam libraries…");
    if (m_scanIsCached)
        return QStringLiteral("Showing cached library data; wait for the refresh to finish.");
    if (m_moveThread || (m_moveProgress && !m_queueFinished))
        return QStringLiteral("A move queue is already running.");
    const QVector<quint32> appIds = checkedAppIds();
    if (appIds.isEmpty())
        return QStringLiteral("Select one or more games first.");
    const QString destination = selectedDestination();
    if (destination.isEmpty())
        return QStringLiteral("Choose a destination library first.");
    for (quint32 appId : appIds) {
        const slm::Game *game = m_scan.findGame(appId);
        if (!game)
            continue;
        if (const slm::Library *sourceLib = libraryFor(game->libraryPath);
            sourceLib && !ui::isLibraryAvailable(*sourceLib)) {
            return QStringLiteral("The source library of %1 is not available.").arg(game->name);
        }
        if (slm::canonicalOrAbsolute(game->libraryPath)
            == slm::canonicalOrAbsolute(destination)) {
            return QStringLiteral("The destination is the current library of %1.")
                .arg(game->name);
        }
    }
    if (const slm::Library *library = libraryFor(destination)) {
        if (!ui::isLibraryAvailable(*library)) {
            return QStringLiteral("The destination library is not available. Mount the drive, "
                                  "then rescan.");
        }
        const quint64 payload = selectedPayloadBytes();
        if (payload > library->mount.freeBytes) {
            return QStringLiteral("Not enough free space: %1 needed, %2 available.")
                .arg(slm::formatBytes(payload), slm::formatBytes(library->mount.freeBytes));
        }
    }
    if (m_steamRunning)
        return QStringLiteral("Steam is running. Quit Steam before moving files.");
    return {};
}

void MainWindow::updateSummary()
{
    const QVector<quint32> appIds = checkedAppIds();
    const quint64 payload = selectedPayloadBytes();
    if (appIds.isEmpty()) {
        m_summary->setText(QStringLiteral("Select games to transfer"));
    } else {
        m_summary->setText(
            QStringLiteral("%1 game%2 selected · %3 payload")
                .arg(appIds.size())
                .arg(appIds.size() == 1 ? QString() : QStringLiteral("s"))
                .arg(payload == 0 ? QStringLiteral("unknown size")
                                  : slm::formatBytes(payload)));
    }
    const int hidden = m_model->hiddenCheckedCount();
    const int visible = m_model->rowCount();
    const int checkedVisible = appIds.size() - hidden;
    m_allVisible->setEnabled(visible > 0);
    m_allVisible->setCheckState(checkedVisible == 0 ? Qt::Unchecked
        : checkedVisible == visible ? Qt::Checked : Qt::PartiallyChecked);
    QString count = visible == 1 ? QStringLiteral("1 game") : QStringLiteral("%1 games").arg(visible);
    if (!appIds.isEmpty())
        count += QStringLiteral(" · %1 selected").arg(appIds.size());
    if (hidden > 0)
        count += QStringLiteral(" · %1 hidden by filters").arg(hidden);
    m_selectionCount->setText(count);
    QStringList sources;
    for (quint32 appId : appIds) {
        if (const slm::Game *game = m_scan.findGame(appId)) {
            const slm::Library *source = libraryFor(game->libraryPath);
            const QString name = source ? ui::driveDisplayName(*source) : game->libraryPath;
            if (!sources.contains(name))
                sources.append(name);
        }
    }
    if (m_sourceSummary) {
        if (appIds.isEmpty())
            m_sourceSummary->setText(QStringLiteral("Check games in the list or grid."));
        else
            m_sourceSummary->setText(
                QStringLiteral("From %1").arg(sources.join(QStringLiteral(" + "))));
    }
    m_sourceSummary->setToolTip(m_sourceSummary->text());
    const slm::Library *destinationLibrary = libraryFor(selectedDestination());
    const bool destAvailable = destinationLibrary && ui::isLibraryAvailable(*destinationLibrary);
    m_capacity->setVisible(destAvailable && !m_scanIsCached
                           && destinationLibrary->mount.totalBytes > 0);
    if (!destinationLibrary) {
        m_projectionLabel->setText(m_scanIsCached ? QStringLiteral("Refreshing drive space…")
                                                  : QStringLiteral("No drive selected"));
    } else if (!destAvailable) {
        m_projectionLabel->setText(QStringLiteral("Drive unavailable"));
    } else if (m_scanIsCached) {
        m_projectionLabel->setText(QStringLiteral("Refreshing drive space…"));
    } else {
        // Even a same-volume transfer copies before removing the original.
        const auto &mount = destinationLibrary->mount;
        const quint64 left = mount.freeBytes - qMin(payload, mount.freeBytes);
        const bool over = payload > mount.freeBytes;
        if (over)
            m_projectionLabel->setText(QStringLiteral("Payload short by %1")
                                           .arg(slm::formatBytes(payload - mount.freeBytes)));
        else if (payload)
            m_projectionLabel->setText(QStringLiteral("~%1 free during payload copy")
                                           .arg(slm::formatBytes(left)));
        else
            m_projectionLabel->setText(QStringLiteral("%1 free").arg(slm::formatBytes(left)));
        if (mount.totalBytes) {
            const int used = qBound(0, qRound(100.0 * (1.0 - double(left) / mount.totalBytes)), 100);
            m_capacity->setValue(used);
            const QString color = over || used >= 95 ? QStringLiteral("#ce4545")
                : used >= 80 ? QStringLiteral("#c68b19") : QStringLiteral("palette(link)");
            m_capacity->setStyleSheet(QStringLiteral("QProgressBar::chunk { background: %1; }").arg(color));
        }
    }
    if (m_clearSelection)
        m_clearSelection->setEnabled(!appIds.isEmpty());
    QStringList details;
    details << QStringLiteral("%1 selected").arg(appIds.size());
    details << QStringLiteral("Payload: %1")
                   .arg(selectedPayloadBytes() == 0
                            ? QStringLiteral("unknown")
                            : slm::formatBytes(selectedPayloadBytes()));
    if (!sources.isEmpty())
        details << QStringLiteral("Source libraries: %1").arg(sources.join(QStringLiteral(", ")));
    if (destinationLibrary) {
        if (destAvailable && !m_scanIsCached) {
            details << QStringLiteral("Destination: %1 (%2 free)")
                           .arg(ui::driveDisplayName(*destinationLibrary),
                                slm::formatBytes(destinationLibrary->mount.freeBytes));
            details << m_projectionLabel->text();
            details << QStringLiteral("Payload only. Review checks prefixes, shader caches and Workshop "
                                      "files. Same-drive copies need space until the source is cleaned up.");
        } else if (destAvailable) {
            details << QStringLiteral("Destination: %1 (refreshing drive space…)")
                           .arg(ui::driveDisplayName(*destinationLibrary));
        } else {
            details << QStringLiteral("Destination: %1 (unavailable)")
                           .arg(ui::driveDisplayName(*destinationLibrary));
        }
    }
    const QString blockReason = reviewBlockReason();
    m_reviewButton->setEnabled(blockReason.isEmpty());
    m_reviewButton->setToolTip(blockReason.isEmpty()
                                   ? QStringLiteral("Review the selected move")
                                   : blockReason);
    if (!blockReason.isEmpty())
        details.prepend(blockReason);
    const auto tooltip = details.join(QLatin1Char('\n'));
    m_capacity->setToolTip(tooltip);
    m_projectionLabel->setToolTip(tooltip);
    m_summary->setToolTip(tooltip);
}

void MainWindow::updateSteamBanner()
{
    if (m_closing)
        return;
    if (m_scanInProgress || !m_scanThread.isNull() || m_processThread)
        return;

    // Scanning /proc can be slow on a busy desktop. Keep it off the GUI thread
    // and skip a poll if the previous one is still running.
    auto running = std::make_shared<bool>(false);
    auto *thread = QThread::create([running]() {
        *running = slm::inspectProcesses({}, {}, [] {
            return QThread::currentThread()->isInterruptionRequested();
        }).steamRunning;
    });
    thread->setParent(this);
    m_processThread = thread;
    connect(thread, &QThread::finished, this, [this, thread, running]() {
        m_processThread = nullptr;
        thread->deleteLater();
        applySteamStatus(*running);
    });
    thread->start();
}

void MainWindow::applySteamStatus(bool running)
{
    if (m_closing)
        return;
    m_steamRunning = running;
    m_quitSteamAction->setVisible(running);
    if (running) {
        setBannerMessage(
            QStringLiteral("Steam is running. It must be completely closed before moving files. "
                           "Use “Quit Steam” and wait for it to exit."),
            QStringLiteral("#c0392b"));
        m_quitSteamAction->setEnabled(true);
    } else if (m_scan.root.path.isEmpty()) {
        setBannerMessage(QStringLiteral("No Steam installation loaded yet."),
                         QStringLiteral("#7f8c8d"));
        m_quitSteamAction->setEnabled(false);
    } else {
        setBannerMessage(
            QStringLiteral("✓ Steam is closed"),
            QStringLiteral("#2e8b57"), true);
        m_closedStatus->setToolTip(
            QStringLiteral("Steam is closed. Moves copy and verify the game, then switch the "
                           "manifest atomically. Close all Proton/Wine games before starting."));
        m_quitSteamAction->setEnabled(false);
    }
    updateSummary();
}

void MainWindow::setBannerMessage(const QString &text, const QString &accent, bool compact)
{
    if (m_closedStatus) {
        m_closedStatus->setText(compact ? text : QString());
        m_closedStatus->setToolTip(QString());
        m_closedStatus->setStyleSheet(compact ? QStringLiteral("color: %1").arg(
            ui::isDarkTheme() ? QStringLiteral("#78dba1") : QStringLiteral("#19673b")) : QString());
    }
    m_banner->setHidden(compact);
    m_banner->setText(text);
    m_banner->setContentsMargins(compact ? 8 : 12, compact ? 1 : 8, compact ? 8 : 12,
                                 compact ? 1 : 8);
    if (compact) {
        const int compactHeight = qMax(26, m_banner->fontMetrics().height() + 8);
        m_banner->setMinimumHeight(compactHeight);
        m_banner->setMaximumHeight(compactHeight);
    } else {
        m_banner->setMinimumHeight(0);
        m_banner->setMaximumHeight(QWIDGETSIZE_MAX);
    }
    const QPalette palette = this->palette();
    const QString padding = compact ? QStringLiteral("2px 8px") : QStringLiteral("8px 12px");
    m_banner->setStyleSheet(
        QStringLiteral("QLabel { background-color: %1; color: %2; border: 1px solid %3; "
                       "border-left: 4px solid %4; border-radius: 6px; padding: %5; }")
            .arg(palette.color(QPalette::Base).name(), palette.color(QPalette::Text).name(),
                 palette.color(QPalette::Mid).name(), accent, padding));
    m_banner->setToolTip(QString());
}

void MainWindow::refreshTheme()
{
    const QPalette palette = QApplication::palette();
    for (QWidget *widget : QApplication::allWidgets()) {
        widget->setPalette(palette);
        widget->update();
    }
    if (QWidget *central = centralWidget()) {
        const QString sheet = central->styleSheet();
        central->setStyleSheet(QString());
        central->setStyleSheet(sheet);
    }
    setMutedLabel(m_selectionCount);
    setMutedLabel(m_sourceSummary);
    if (m_headingSubtitle) {
        QPalette subtitlePalette = m_headingSubtitle->palette();
        subtitlePalette.setColor(QPalette::WindowText,
                                 ui::isDarkTheme() ? QColor(QStringLiteral("#9aa4af"))
                                                   : QColor(QStringLiteral("#6b7480")));
        m_headingSubtitle->setPalette(subtitlePalette);
    }
    if (m_rescanAction)
        m_rescanAction->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh")));
    if (m_quitSteamAction)
        m_quitSteamAction->setIcon(QIcon::fromTheme(QStringLiteral("application-exit")));
    for (int i = 0; i < m_libraryList->count(); ++i) {
        QListWidgetItem *item = m_libraryList->item(i);
        if (!item)
            continue;
        const QString path = item->data(Qt::UserRole).toString();
        if (path.isEmpty()) {
            item->setIcon(ui::allLibrariesIcon());
        } else if (const slm::Library *library = libraryFor(path)) {
            item->setIcon(ui::driveIcon(*library));
        }
    }
    for (int i = 1; i < m_destination->count(); ++i) {
        if (const auto *library = libraryFor(m_destination->itemData(i).toString()))
            m_destination->setItemIcon(i, ui::driveIcon(*library));
    }
    setWindowIcon(QIcon::fromTheme(QStringLiteral("steam-library-mover")));
    updateSteamBanner();
    updateDetails();
    update();
}

void MainWindow::requestArtworkForScan()
{
    if (!m_artwork)
        return;
    QSettings settings;
    m_artwork->setEnabled(settings.value(QStringLiteral("artwork/download"), true).toBool());
    if (!m_artwork->isEnabled())
        return;
    for (const slm::Game &game : m_scan.games) {
        if (game.appId == 0)
            continue;
        m_artwork->request(game.appId, game.artworkPath);
    }
}

void MainWindow::onArtworkReady(quint32 appId, const QString &path)
{
    m_model->setArtwork(appId, path);
}

void MainWindow::onSizesReady(quint32 appId, quint64 prefixBytes, quint64 shaderBytes,
                              quint64 workshopBytes)
{
    if (m_closing)
        return;
    GameSizes sizes;
    sizes.prefix = prefixBytes;
    sizes.shader = shaderBytes;
    sizes.workshop = workshopBytes;
    sizes.ready = true;
    m_sizeCache.insert(appId, sizes);
}

slm::MoveOptions MainWindow::optionsFromSettings() const
{
    QSettings settings;
    slm::MoveOptions options;
    options.moveShaderCache = settings.value(QStringLiteral("components/shadercache"), true).toBool();
    options.moveWorkshop = settings.value(QStringLiteral("components/workshop"), true).toBool();
    options.fullVerify = settings.value(QStringLiteral("verify/full"), true).toBool();
    options.allowNtfsNative = false; // set only after the review acknowledgement
    return options;
}

void MainWindow::reviewMove()
{
    if (m_closing || m_recoveryThread || m_scanThread || m_planThread || m_moveThread
        || m_planProgress || m_moveProgress)
        return;
    if (m_scanIsCached) {
        QMessageBox::information(this, QStringLiteral("Refreshing library"),
                                 QStringLiteral("The library view is from a cached scan. Wait "
                                                "for the background refresh to finish before moving "
                                                "games."));
        return;
    }
    const QVector<quint32> appIds = checkedAppIds();
    if (appIds.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("No games selected"),
                                 QStringLiteral("Select one or more games first."));
        return;
    }
    const QString destination = selectedDestination();
    if (destination.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("No destination"),
                                 QStringLiteral("No destination Steam library is available."));
        return;
    }
    if (const slm::Library *destLib = libraryFor(destination);
        !destLib || !ui::isLibraryAvailable(*destLib)) {
        QMessageBox::warning(this, QStringLiteral("Destination unavailable"),
                             QStringLiteral("The destination Steam library is not available. "
                                            "Mount the drive, then rescan."));
        return;
    }
    if (m_steamRunning) {
        QMessageBox::warning(this, QStringLiteral("Steam is running"),
                             QStringLiteral("Quit Steam completely before moving games."));
        updateSteamBanner();
        return;
    }

    m_planAppIds = appIds;
    m_batchDestination = destination;
    m_batchReserved.clear();
    m_batchPlans.clear();
    m_planIndex = 0;
    m_batchOptions = optionsFromSettings();
    m_batchStopReason.clear();
    m_batchResults.clear();

    auto *progress = new QProgressDialog(
        QStringLiteral("Planning game 1 of %1…").arg(appIds.size()), QString(), 0, appIds.size(),
        this);
    progress->setWindowTitle(QStringLiteral("Steam Library Mover"));
    progress->setWindowModality(Qt::WindowModal);
    progress->setCancelButton(nullptr);
    progress->setMinimumDuration(0);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
    progress->show();
    m_planProgress = progress;
    planNextGame();
}

void MainWindow::planNextGame()
{
    if (m_closing)
        return;
    if (m_planIndex >= m_planAppIds.size()) {
        if (m_planProgress) {
            m_planProgress->close();
            m_planProgress->deleteLater();
            m_planProgress = nullptr;
        }
        showBatchReview();
        return;
    }

    const quint32 appId = m_planAppIds.at(m_planIndex);
    const slm::Game *game = m_scan.findGame(appId);
    if (!game) {
        if (m_planProgress) {
            m_planProgress->close();
            m_planProgress->deleteLater();
            m_planProgress = nullptr;
        }
        QMessageBox::critical(this, QStringLiteral("Planning failed"),
                              QStringLiteral("App %1 is no longer in the scan.").arg(appId));
        return;
    }
    if (m_planProgress) {
        m_planProgress->setLabelText(
            QStringLiteral("Planning game %1 of %2: %3")
                .arg(m_planIndex + 1)
                .arg(m_planAppIds.size())
                .arg(game->name));
        m_planProgress->setValue(m_planIndex);
    }

    if (m_closing) // Modal progress updates can process a close event.
        return;
    auto *thread = new PlanThread(m_scan, appId, m_batchDestination, m_batchOptions,
                                  m_batchReserved, this);
    m_planThread = thread;
    connect(thread, &PlanThread::planReady, this, &MainWindow::onPlanReady);
    connect(thread, &QThread::finished, this, [this, thread]() {
        if (m_planThread == thread)
            m_planThread = nullptr;
        thread->deleteLater();
    });
    thread->start();
}

void MainWindow::onPlanReady(const slm::MovePlan &plan, const QString &error)
{
    if (m_closing)
        return;
    if (!error.isEmpty()) {
        if (m_planProgress) {
            m_planProgress->close();
            m_planProgress->deleteLater();
            m_planProgress = nullptr;
        }
        m_batchPlans.clear();
        m_planAppIds.clear();
        QMessageBox::critical(this, QStringLiteral("Cannot plan move"), error);
        return;
    }

    m_batchPlans.append(plan);
    bool hasNonAckBlocker = false;
    for (const slm::Issue &issue : plan.issues) {
        if (issue.isBlocker() && issue.code != QStringLiteral("windows-filesystem-ack")) {
            hasNonAckBlocker = true;
            break;
        }
    }
    if (!hasNonAckBlocker) {
        for (auto it = plan.requiredPerMount.constBegin();
             it != plan.requiredPerMount.constEnd(); ++it)
            m_batchReserved[it.key()] += it.value();
    }
    ++m_planIndex;
    if (m_planProgress) {
        m_planProgress->setValue(m_planIndex);
        m_planProgress->setLabelText(
            QStringLiteral("Planning %1 of %2…")
                .arg(qMin(m_planIndex + 1, m_planAppIds.size()))
                .arg(m_planAppIds.size()));
    }
    planNextGame();
}

void MainWindow::showBatchReview()
{
    if (m_batchPlans.isEmpty())
        return;

    const slm::Library *destLibrary = libraryFor(m_batchDestination);
    const QString destinationName = destLibrary ? ui::driveDisplayName(*destLibrary)
                                                 : m_batchDestination;
    const quint64 destinationFree = destLibrary ? destLibrary->mount.freeBytes : 0;
    const quint64 destinationTotal = destLibrary ? destLibrary->mount.totalBytes : 0;

    QHash<QString, QString> sourceNames;
    for (const slm::MovePlan &plan : m_batchPlans) {
        const slm::Library *sourceLibrary = libraryFor(plan.game.libraryPath);
        sourceNames.insert(plan.game.libraryPath,
                           sourceLibrary ? ui::driveDisplayName(*sourceLibrary)
                                         : plan.game.libraryPath);
    }

    ReviewDialog dialog(m_batchPlans, destinationName, destinationFree, destinationTotal,
                        sourceNames, m_batchOptions, this);
    if (dialog.exec() != QDialog::Accepted)
        return;

    const QVector<slm::MovePlan> accepted = dialog.acceptedPlans();
    if (accepted.isEmpty())
        return;
    m_batchPlans = accepted;
    startMoveQueue(accepted);
}

void MainWindow::startMoveQueue(const QVector<slm::MovePlan> &plans)
{
    if (m_closing || plans.isEmpty())
        return;
    m_batchPlans = plans;
    m_queueTotalBytes = 0;
    m_queueBaseBytes = 0;
    for (const slm::MovePlan &plan : plans)
        m_queueTotalBytes += plan.totalBytes;
    m_moveIndex = 0;
    m_batchResults.clear();
    m_queueFinished = false;
    m_queueCancelled = false;
    m_queuePaused = false;
    m_batchStopReason.clear();

    m_sleepInhibitor = std::make_unique<SleepInhibitor>();
    if (!m_sleepInhibitor->inhibit(QStringLiteral("Moving Steam games"))) {
        // Not fatal, but the user should know the system may suspend mid-move.
        QMessageBox::warning(this, QStringLiteral("Sleep inhibition unavailable"),
                             QStringLiteral("Could not acquire a sleep inhibitor: %1\n\n"
                                            "The move will continue, but the system may suspend "
                                            "while copying. Consider keeping the machine awake.")
                                 .arg(m_sleepInhibitor->error()));
    }

    m_moveProgress = new MoveProgressDialog(plans.size(), this);
    connect(m_moveProgress, &MoveProgressDialog::pauseToggled, this,
            &MainWindow::onPauseToggled);
    connect(m_moveProgress, &MoveProgressDialog::cancelRequested, this,
            &MainWindow::onCancelQueueRequested);
    m_moveProgress->show();
    startNextMove();
}

void MainWindow::startNextMove()
{
    if (m_closing || m_queueFinished || m_moveThread)
        return;
    if (m_queueCancelled || m_moveIndex >= m_batchPlans.size()) {
        finishMoveQueue(m_queueCancelled ? QStringLiteral("Queue cancelled")
                                         : m_batchStopReason);
        return;
    }
    if (m_queuePaused) {
        m_moveProgress->setQueueMessage(
            QStringLiteral("Paused before the next game. Resume when ready."));
        return;
    }

    QString refreshError;
    if (!refreshRemainingSnapshots(&refreshError)) {
        m_batchStopReason = QStringLiteral("Could not refresh the library database snapshot: %1")
                                .arg(refreshError);
        finishMoveQueue(m_batchStopReason);
        return;
    }

    const slm::MovePlan &plan = m_batchPlans.at(m_moveIndex);
    m_queueBaseBytes = 0;
    for (int i = 0; i < m_moveIndex; ++i)
        m_queueBaseBytes += m_batchPlans.at(i).totalBytes;
    m_moveProgress->setPauseEnabled(true);
    const slm::Library *sourceLibrary = libraryFor(plan.game.libraryPath);
    const slm::Library *destLibrary = libraryFor(plan.destLibraryPath);
    m_moveProgress->setGame(
        m_moveIndex, m_batchPlans.size(), plan.game.name,
        sourceLibrary ? ui::driveDisplayName(*sourceLibrary) : plan.game.libraryPath,
        destLibrary ? ui::driveDisplayName(*destLibrary) : plan.destLibraryPath,
        plan.game.artworkPath);

    m_commitStarted = false;
    auto *thread = new MoveThread(plan, this);
    m_moveThread = thread;
    connect(thread, &MoveThread::progressChanged, this, &MainWindow::onMoveProgress);
    connect(thread, &MoveThread::moveFinished, this, &MainWindow::onMoveFinished);
    connect(thread, &QThread::finished, this, [this, thread]() {
        if (m_moveThread == thread)
            m_moveThread = nullptr;
        thread->deleteLater();
    });
    thread->start();
}

bool MainWindow::refreshRemainingSnapshots(QString *error)
{
    for (int i = m_moveIndex; i < m_batchPlans.size(); ++i) {
        QString refreshError;
        if (!slm::MovePlanner::refreshVdfSnapshot(m_batchPlans[i], &refreshError)) {
            if (error)
                *error = refreshError;
            return false;
        }
    }
    if (error)
        error->clear();
    return true;
}

void MainWindow::onMoveProgress(const slm::MoveProgress &progress)
{
    if (!m_moveProgress)
        return;
    m_moveProgress->setProgress(progress);
    m_moveProgress->setQueueProgress(m_queueBaseBytes + progress.bytesDone,
                                     m_queueTotalBytes);
    const bool commitPhase = progress.phase == slm::Phase::Verifying
        || progress.phase == slm::Phase::Syncing
        || progress.phase == slm::Phase::WritingManifest
        || progress.phase == slm::Phase::UpdatingVdf
        || progress.phase == slm::Phase::RemovingSourceManifest
        || progress.phase == slm::Phase::RemovingSourcePayload;
    if (commitPhase && m_queuePaused) {
        m_queuePaused = false;
        if (m_moveThread)
            m_moveThread->resume();
    }
    m_moveProgress->setPauseEnabled(!commitPhase);
    // From WritingManifest on, the executor intentionally ignores cancel;
    // say so instead of implying the move can still be stopped.
    const bool commitStarted = progress.phase == slm::Phase::WritingManifest
        || progress.phase == slm::Phase::UpdatingVdf
        || progress.phase == slm::Phase::RemovingSourceManifest
        || progress.phase == slm::Phase::RemovingSourcePayload
        || progress.phase == slm::Phase::Done;
    if (commitStarted) {
        m_commitStarted = true;
        m_moveProgress->setCommitStarted();
    }
}

void MainWindow::onMoveFinished(const slm::MoveResult &result)
{
    // A modal close prompt processes events. Do not advance the batch until
    // the user has decided whether to leave.
    if (m_closePrompt) {
        m_deferredResult = result;
        return;
    }
    if (m_closing) {
        reportShutdownResult(result);
        return;
    }
    m_batchResults.append(result);
    m_moveThread = nullptr;
    ++m_moveIndex;

    if (!result.ok) {
        if (result.cancelled)
            m_queueCancelled = true;
        else
            m_batchStopReason = result.error;
    }
    if (m_queueCancelled || !result.ok) {
        finishMoveQueue(m_queueCancelled ? QStringLiteral("Queue cancelled")
                                         : m_batchStopReason);
        return;
    }

    QString refreshError;
    if (!refreshRemainingSnapshots(&refreshError)) {
        m_batchStopReason = QStringLiteral("Could not refresh the library database after the move: %1")
                                .arg(refreshError);
        finishMoveQueue(m_batchStopReason);
        return;
    }
    if (m_moveIndex >= m_batchPlans.size()) {
        finishMoveQueue(QString());
        return;
    }
    if (m_queuePaused) {
        m_moveProgress->setQueueMessage(
            QStringLiteral("Paused before the next game. Resume when ready."));
        return;
    }
    startNextMove();
}

void MainWindow::onPauseToggled(bool paused)
{
    m_queuePaused = paused;
    if (m_moveThread) {
        if (paused)
            m_moveThread->pause();
        else
            m_moveThread->resume();
    }
    if (m_moveProgress)
        m_moveProgress->setPaused(paused);
    if (!paused && !m_moveThread && !m_queueFinished && !m_queueCancelled)
        startNextMove();
}

void MainWindow::onCancelQueueRequested()
{
    if (m_queueFinished)
        return;
    m_queueCancelled = true;
    if (m_moveThread) {
        m_moveThread->cancel();
        if (m_moveProgress) {
            m_moveProgress->setQueueMessage(m_commitStarted
                ? QStringLiteral("The commit has started, so the current game will finish; "
                                "remaining games in the queue are cancelled.")
                : QStringLiteral("Cancelling safely — source files are kept until the commit starts."));
        }
    } else {
        finishMoveQueue(QStringLiteral("Queue cancelled"));
    }
}

void MainWindow::finishMoveQueue(const QString &stopReason)
{
    if (m_queueFinished)
        return;
    m_queueFinished = true;

    if (m_moveProgress) {
        m_moveProgress->finish();
        m_moveProgress->deleteLater();
        m_moveProgress = nullptr;
    }
    m_sleepInhibitor.reset();
    slm::JournalStore::pruneFinished(20);

    int succeeded = 0;
    int warnings = 0;
    int failed = 0;
    int cancelled = 0;
    QStringList errors;
    QStringList details;
    QStringList backups;
    for (const slm::MoveResult &result : m_batchResults) {
        if (result.ok) {
            ++succeeded;
            if (!result.cleanupErrors.isEmpty())
                ++warnings;
        } else if (result.cancelled)
            ++cancelled;
        else
            ++failed;
        if (!result.error.isEmpty())
            errors << result.error;
        if (!result.logPath.isEmpty())
            details << QStringLiteral("Log: %1").arg(result.logPath);
        if (!result.journalPath.isEmpty())
            details << QStringLiteral("Journal: %1").arg(result.journalPath);
        for (const QString &backup : result.backupPaths)
            backups << backup;
    }

    const slm::Library *destLibrary = libraryFor(m_batchDestination);
    const QString destinationName = destLibrary ? ui::driveDisplayName(*destLibrary)
                                                 : m_batchDestination;
    const int attempted = m_batchResults.size();
    const int total = m_batchPlans.size();
    QString summary;
    if (succeeded == total && failed == 0 && cancelled == 0) {
        summary = QStringLiteral("Moved %1 game%2 to %3.")
                      .arg(succeeded)
                      .arg(succeeded == 1 ? QString() : QStringLiteral("s"))
                      .arg(destinationName);
    } else if (succeeded > 0) {
        summary = QStringLiteral("Moved %1 of %2 games to %3.")
                      .arg(succeeded)
                      .arg(total)
                      .arg(destinationName);
    } else {
        summary = QStringLiteral("No games were moved.");
    }
    if (cancelled > 0 && attempted < total)
        summary += QStringLiteral(" The queue was cancelled; %1 game(s) were not attempted.")
                       .arg(total - attempted);
    if (failed > 0)
        summary += QStringLiteral(" %1 move(s) failed.").arg(failed);
    if (!stopReason.isEmpty() && failed == 0 && cancelled == 0)
        summary += QStringLiteral(" %1").arg(stopReason);

    if (!backups.isEmpty())
        details << QStringLiteral("Source backups:") << backups;

    if (warnings)
        summary += QStringLiteral(" Check the cleanup or journal warnings in Show Details.");
    const QString notificationBody = summary;
    ui::sendDesktopNotification(QStringLiteral("Steam Library Mover"), notificationBody);

    QMessageBox box(this);
    box.setWindowTitle(QStringLiteral("Steam Library Mover"));
    box.setIcon(failed || warnings ? QMessageBox::Warning : QMessageBox::Information);
    box.setText(summary);
    if (!errors.isEmpty())
        box.setDetailedText((details + errors).join(QLatin1Char('\n')));
    else if (!details.isEmpty())
        box.setDetailedText(details.join(QLatin1Char('\n')));
    QPushButton *startSteamButton = nullptr;
    if (succeeded > 0)
        startSteamButton = box.addButton(QStringLiteral("Start Steam"), QMessageBox::ActionRole);
    box.addButton(QMessageBox::Close);
    box.exec();
    if (startSteamButton && box.clickedButton() == startSteamButton) {
        QString error;
        if (!slm::startSteam(m_scan.root.kind, &error))
            QMessageBox::warning(this, QStringLiteral("Could not start Steam"), error);
    }
    rescan();
}

void MainWindow::quitSteam()
{
    if (m_moveThread || m_moveProgress) {
        QMessageBox::information(this, QStringLiteral("Move in progress"),
                                 QStringLiteral("Do not start or stop Steam while a move queue is running."));
        return;
    }
    if (!m_steamRunning) {
        QMessageBox::information(this, QStringLiteral("Steam is not running"),
                                 QStringLiteral("Steam is already closed."));
        updateSteamBanner();
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("Quit Steam"),
                              QStringLiteral("Ask Steam to shut down gracefully? Save any open games first."))
        != QMessageBox::Yes) {
        return;
    }
    if (m_closing || m_shutdownThread)
        return;

    auto *progress = new QProgressDialog(QStringLiteral("Asking Steam to shut down…"), QString(),
                                         0, 0, this);
    progress->setWindowTitle(QStringLiteral("Steam Library Mover"));
    progress->setWindowModality(Qt::WindowModal);
    progress->setCancelButton(nullptr);
    progress->setMinimumDuration(0);
    progress->show();
    m_quitSteamAction->setEnabled(false);

    const slm::InstallKind kind = m_scan.root.kind;
    auto result = std::make_shared<QPair<bool, QString>>();
    auto *thread = QThread::create([kind, result]() {
        QString error;
        result->first = slm::requestSteamShutdown(kind, &error, [] {
            return QThread::currentThread()->isInterruptionRequested();
        });
        result->second = error;
    });
    thread->setParent(this);
    m_shutdownThread = thread;
    connect(thread, &QThread::finished, this, [this, thread, result, progress]() {
        if (m_shutdownThread == thread)
            m_shutdownThread = nullptr;
        progress->close();
        progress->deleteLater();
        if (!m_closing && !result->first)
            QMessageBox::warning(this, QStringLiteral("Could not quit Steam"), result->second);
        updateSteamBanner();
        thread->deleteLater();
    });
    thread->start();
}

void MainWindow::showLibraryHealth()
{
    if (m_scanInProgress || m_scanIsCached) {
        QMessageBox::information(this, QStringLiteral("Refreshing library"),
                                 QStringLiteral("Wait for the cached library refresh to finish "
                                                "before running Library Health."));
        return;
    }
    if (m_moveThread || m_moveProgress) {
        QMessageBox::information(this, QStringLiteral("Move in progress"),
                                 QStringLiteral("Finish or cancel the move queue before running "
                                                "Library Health."));
        return;
    }
    if (m_scan.libraries.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Library Health"),
                                 QStringLiteral("Scan a Steam installation first."));
        return;
    }

    QVector<slm::HealthFinding> findings;
    QString scanError;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    findings = slm::LibraryHealth::scan(m_scan, &scanError);
    QApplication::restoreOverrideCursor();
    if (!scanError.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Library Health"), scanError);
        return;
    }

    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Library Health"));
    dialog.resize(1160, 680);
    auto *layout = new QVBoxLayout(&dialog);
    auto *intro = new QLabel(&dialog);
    intro->setWordWrap(true);
    intro->setTextFormat(Qt::RichText);
    layout->addWidget(intro);

    auto *table = new QTableWidget(&dialog);
    table->setColumnCount(5);
    table->setHorizontalHeaderLabels({QStringLiteral("Severity"), QStringLiteral("Type"),
                                      QStringLiteral("Library"), QStringLiteral("Path"),
                                      QStringLiteral("Detail")});
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table->verticalHeader()->setVisible(false);
    table->setWordWrap(false);
    table->verticalHeader()->setDefaultSectionSize(28);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    layout->addWidget(table, 1);

    auto *note = new QLabel(
        QStringLiteral("Quarantine moves selected lock/temp files into a hidden "
                       "<code>.slm-quarantine</code> folder next to the original. Nothing is "
                       "deleted. Steam and all Proton/Wine games must be closed."),
        &dialog);
    note->setWordWrap(true);
    note->setTextFormat(Qt::RichText);
    setMutedLabel(note);
    layout->addWidget(note);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *rescanButton = buttons->addButton(QStringLiteral("Rescan"), QDialogButtonBox::ActionRole);
    auto *selectSafeButton =
        buttons->addButton(QStringLiteral("Select lock/temp files"), QDialogButtonBox::ActionRole);
    auto *quarantineButton =
        buttons->addButton(QStringLiteral("Quarantine selected…"), QDialogButtonBox::ActionRole);
    layout->addWidget(buttons);

    const auto severityColor = [](slm::HealthSeverity severity) {
        if (severity == slm::HealthSeverity::Critical)
            return ui::isDarkTheme() ? QColor(255, 107, 107) : QColor(180, 30, 30);
        if (severity == slm::HealthSeverity::Warning)
            return ui::isDarkTheme() ? QColor(255, 184, 77) : QColor(160, 100, 0);
        return QColor();
    };
    const auto populate = [&]() {
        int critical = 0;
        int warnings = 0;
        int infos = 0;
        int actionable = 0;
        for (const slm::HealthFinding &finding : findings) {
            if (finding.severity == slm::HealthSeverity::Critical)
                ++critical;
            else if (finding.severity == slm::HealthSeverity::Warning)
                ++warnings;
            else
                ++infos;
            if (finding.quarantineable)
                ++actionable;
        }
        intro->setText(
            QStringLiteral("<b>%1 critical, %2 warnings, %3 informational findings</b><br>"
                           "%4 lock/temp file(s) can be quarantined. Source backups are listed "
                           "for visibility and are never deleted automatically.")
                .arg(critical)
                .arg(warnings)
                .arg(infos)
                .arg(actionable));
        table->clearContents();
        table->setRowCount(findings.size());
        for (int row = 0; row < findings.size(); ++row) {
            const slm::HealthFinding &finding = findings.at(row);
            auto *severityItem =
                new QTableWidgetItem(slm::LibraryHealth::severityName(finding.severity));
            if (severityColor(finding.severity).isValid())
                severityItem->setForeground(severityColor(finding.severity));
            table->setItem(row, 0, severityItem);
            table->setItem(row, 1, new QTableWidgetItem(slm::LibraryHealth::kindName(finding.kind)));
            const slm::Library *library = libraryFor(finding.libraryPath);
            table->setItem(row, 2, new QTableWidgetItem(
                library ? ui::driveDisplayName(*library) : finding.libraryPath));
            auto *pathItem = new QTableWidgetItem(finding.path);
            pathItem->setToolTip(finding.path);
            table->setItem(row, 3, pathItem);
            auto *detailItem = new QTableWidgetItem(finding.title
                                                    + (finding.detail.isEmpty()
                                                           ? QString()
                                                           : QStringLiteral(" — ") + finding.detail));
            detailItem->setToolTip(finding.detail);
            table->setItem(row, 4, detailItem);
            for (int column = 0; column < 5; ++column)
                table->item(row, column)->setData(Qt::UserRole, row);
        }
        quarantineButton->setEnabled(false);
        selectSafeButton->setEnabled(actionable > 0);
    };
    const auto selectedQuarantinable = [&]() {
        QVector<slm::HealthFinding> selected;
        if (!table->selectionModel())
            return selected;
        const QModelIndexList rows = table->selectionModel()->selectedRows();
        QSet<QString> seen;
        for (const QModelIndex &index : rows) {
            const int row = index.row();
            if (row < 0 || row >= findings.size() || !findings.at(row).quarantineable)
                continue;
            const QString path = findings.at(row).path;
            if (seen.contains(path))
                continue;
            seen.insert(path);
            selected.append(findings.at(row));
        }
        return selected;
    };
    populate();
    QObject::connect(table->selectionModel(), &QItemSelectionModel::selectionChanged, &dialog,
                     [&]() { quarantineButton->setEnabled(!selectedQuarantinable().isEmpty()); });
    QObject::connect(selectSafeButton, &QPushButton::clicked, &dialog, [&]() {
        if (!table->selectionModel())
            return;
        table->clearSelection();
        for (int row = 0; row < findings.size(); ++row) {
            if (!findings.at(row).quarantineable)
                continue;
            const QModelIndex index = table->model()->index(row, 0);
            table->selectionModel()->select(index,
                                            QItemSelectionModel::Select | QItemSelectionModel::Rows);
        }
    });
    QObject::connect(quarantineButton, &QPushButton::clicked, &dialog, [&]() {
        const QVector<slm::HealthFinding> selected = selectedQuarantinable();
        if (selected.isEmpty()) {
            QMessageBox::information(&dialog, QStringLiteral("Nothing selected"),
                                     QStringLiteral("Select one or more lock or temp files."));
            return;
        }
        if (QMessageBox::question(
                &dialog, QStringLiteral("Quarantine files"),
                QStringLiteral("Move %1 selected file(s) into hidden .slm-quarantine folders?\n\n"
                               "Steam and all Proton/Wine games must be closed. Nothing is deleted; "
                               "you can restore a file from its quarantine folder.")
                    .arg(selected.size()),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
            return;
        QString error;
        QApplication::setOverrideCursor(Qt::WaitCursor);
        const bool ok = slm::LibraryHealth::quarantine(m_scan, selected, &error);
        QApplication::restoreOverrideCursor();
        if (!ok)
            QMessageBox::warning(&dialog, QStringLiteral("Quarantine"), error);
        else
            QMessageBox::information(
                &dialog, QStringLiteral("Quarantine"),
                QStringLiteral("Moved %1 file(s) into .slm-quarantine folders.").arg(selected.size()));
        scanError.clear();
        findings = slm::LibraryHealth::scan(m_scan, &scanError);
        if (!scanError.isEmpty())
            QMessageBox::warning(&dialog, QStringLiteral("Library Health"), scanError);
        populate();
    });
    QObject::connect(rescanButton, &QPushButton::clicked, &dialog, [&]() {
        QString error;
        QApplication::setOverrideCursor(Qt::WaitCursor);
        findings = slm::LibraryHealth::scan(m_scan, &error);
        QApplication::restoreOverrideCursor();
        if (!error.isEmpty())
            QMessageBox::warning(&dialog, QStringLiteral("Library Health"), error);
        populate();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.exec();
}

void MainWindow::showDoctor()
{
    if (m_scanInProgress || m_scanIsCached) {
        QMessageBox::information(this, QStringLiteral("Refreshing library"),
                                 QStringLiteral("Wait for the cached library refresh to finish "
                                                "before opening NTFS Doctor."));
        return;
    }
    if (m_moveThread || m_moveProgress) {
        QMessageBox::information(this, QStringLiteral("Move in progress"),
                                 QStringLiteral("Close the move queue before changing library configuration."));
        return;
    }
    if (m_scan.libraries.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("NTFS Doctor"),
                                 QStringLiteral("Scan a Steam installation first."));
        return;
    }
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("NTFS Doctor"));
    dialog.resize(1120, 620);
    dialog.setMinimumWidth(1000);
    int windowsLibraries = 0;
    int configuredSymlinks = 0;
    int missingSymlinks = 0;
    int brokenSymlinks = 0;
    int realDirectories = 0;
    int wrongTargets = 0;
    QStringList compatTargets;
    for (const slm::Library &library : m_scan.libraries) {
        if (!library.mount.isWindowsCompatible())
            continue;
        ++windowsLibraries;
        switch (library.compatdata.state) {
        case slm::CompatDataState::Symlink:
            if (library.compatdata.targetOnWindowsFs) {
                ++wrongTargets;
            } else {
                ++configuredSymlinks;
                if (!compatTargets.contains(library.compatdata.target))
                    compatTargets.append(library.compatdata.target);
            }
            break;
        case slm::CompatDataState::Missing:
            ++missingSymlinks;
            break;
        case slm::CompatDataState::BrokenSymlink:
            ++brokenSymlinks;
            break;
        case slm::CompatDataState::Directory:
            ++realDirectories;
            break;
        }
    }
    QString introText;
    if (windowsLibraries == 0) {
        introText = QStringLiteral(
            "No Windows-compatible Steam libraries were found. No compatdata symlink is required.");
    } else if (configuredSymlinks == windowsLibraries) {
        QString targetHtml;
        for (const QString &target : compatTargets) {
            if (!targetHtml.isEmpty())
                targetHtml += QStringLiteral("<br>");
            targetHtml += QStringLiteral("<code>%1</code>").arg(target.toHtmlEscaped());
        }
        introText = QStringLiteral(
                        "<b>✔ All %1 Windows-filesystem libraries already use a compatdata "
                        "symlink.</b><br>Proton prefixes are stored on the Linux filesystem at "
                        "%2. No compatdata action is needed; the warnings below are only about "
                        "executable bits and mount options.")
                        .arg(windowsLibraries)
                        .arg(targetHtml);
    } else {
        introText =
            QStringLiteral("<b>⚠ %1 of %2 Windows-filesystem libraries need compatdata "
                           "attention.</b><br>%3 missing, %4 broken, %5 real directories, %6 "
                           "targets on a Windows filesystem. Use <i>Fix selected compatdata</i>.")
                .arg(configuredSymlinks)
                .arg(windowsLibraries)
                .arg(missingSymlinks)
                .arg(brokenSymlinks)
                .arg(realDirectories)
                .arg(wrongTargets);
    }
    auto *layout = new QVBoxLayout(&dialog);
    auto *intro = new QLabel(&dialog);
    intro->setTextFormat(Qt::RichText);
    intro->setWordWrap(true);
    intro->setText(introText);
    layout->addWidget(intro);

    auto *table = new QTableWidget(&dialog);
    table->setColumnCount(5);
    table->setHorizontalHeaderLabels({QStringLiteral("Library"), QStringLiteral("Filesystem"),
                                      QStringLiteral("Compatdata"), QStringLiteral("Writable"),
                                      QStringLiteral("Mount options")});
    table->setRowCount(m_scan.libraries.size());
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->horizontalHeader()->setStretchLastSection(true);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Interactive);
    table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    table->setColumnWidth(0, 330);
    table->setColumnWidth(2, 220);
    for (int row = 0; row < m_scan.libraries.size(); ++row) {
        const slm::Library &library = m_scan.libraries.at(row);
        auto *libraryItem = new QTableWidgetItem(library.rawPath);
        libraryItem->setToolTip(library.rawPath);
        table->setItem(row, 0, libraryItem);
        const bool available = ui::isLibraryAvailable(library);
        table->setItem(row, 1, new QTableWidgetItem(available ? library.mount.fsType
                                                              : QStringLiteral("unavailable")));
        auto *compatItem = new QTableWidgetItem(available ? compatDataDoctorCell(library)
                                                          : QStringLiteral("unavailable"));
        compatItem->setToolTip(available ? compatDataDescription(library)
                                         : QStringLiteral("Library path or steamapps is missing"));
        table->setItem(row, 2, compatItem);
        auto *writableItem = new QTableWidgetItem(library.writeAccess ? QStringLiteral("yes")
                                                                      : QStringLiteral("no"));
        writableItem->setToolTip(library.writeAccess
                                     ? QStringLiteral("Writable")
                                     : QStringLiteral("Not writable; check mount uid/gid/umask"));
        table->setItem(row, 3, writableItem);
        auto *optionsItem =
            new QTableWidgetItem(library.mount.options.join(QStringLiteral(", ")));
        optionsItem->setToolTip(library.mount.options.join(QStringLiteral(", ")));
        table->setItem(row, 4, optionsItem);
    }
    layout->addWidget(table, 1);

    auto *issues = new QTextBrowser(&dialog);
    issues->setPlainText(issueLines(slm::NtfsDoctor::inspect(m_scan)));
    layout->addWidget(new QLabel(QStringLiteral("<b>Findings</b>"), &dialog));
    layout->addWidget(issues);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *fix = buttons->addButton(QStringLiteral("Fix selected compatdata…"),
                                   QDialogButtonBox::ActionRole);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(fix, &QPushButton::clicked, &dialog, [&, this]() {
        const int row = table->currentRow();
        if (row < 0) {
            QMessageBox::information(&dialog, QStringLiteral("NTFS Doctor"),
                                     QStringLiteral("Select a library first."));
            return;
        }
        const slm::Library &library = m_scan.libraries.at(row);
        if (!ui::isLibraryAvailable(library)) {
            QMessageBox::information(
                &dialog, QStringLiteral("NTFS Doctor"),
                QStringLiteral("This library is not available. Mount the drive and rescan first."));
            return;
        }
        if (!library.mount.isWindowsCompatible()) {
            QMessageBox::information(
                &dialog, QStringLiteral("NTFS Doctor"),
                QStringLiteral("This library is already on a Linux filesystem; compatdata does "
                               "not need a symlink here."));
            return;
        }
        if (library.compatdata.state == slm::CompatDataState::Symlink
            && !library.compatdata.targetOnWindowsFs) {
            QMessageBox::information(
                &dialog, QStringLiteral("Already configured"),
                QStringLiteral("This library already uses a valid shared compatdata symlink:\n%1\n\n"
                               "No changes are needed.")
                    .arg(library.compatdata.target));
            return;
        }
        const QString target = QInputDialog::getText(
            &dialog, QStringLiteral("Compatdata target"),
            QStringLiteral("Symlink\n%1\nto a directory on a Linux filesystem:")
                .arg(library.compatdataPath()),
            QLineEdit::Normal, slm::NtfsDoctor::defaultCompatDataTarget(m_scan));
        if (target.isEmpty())
            return;
        if (m_steamRunning) {
            QMessageBox::warning(&dialog, QStringLiteral("Steam is running"),
                                 QStringLiteral("Quit Steam before changing the library configuration."));
            return;
        }
        QString error;
        const slm::MountTable liveMounts = slm::MountTable::load(&error);
        if (!liveMounts.isValid()) {
            QMessageBox::critical(&dialog, QStringLiteral("Could not inspect mounts"), error);
            return;
        }
        if (!slm::NtfsDoctor::fixCompatData(library, target, liveMounts, true, &error)) {
            QMessageBox::critical(&dialog, QStringLiteral("Could not fix compatdata"), error);
            return;
        }
        QMessageBox::information(&dialog, QStringLiteral("Compatdata configured"),
                                 QStringLiteral("%1 -> %2").arg(library.compatdataPath(), target));
        dialog.accept();
    });
    layout->addWidget(buttons);
    dialog.exec();
    rescan();
}

void MainWindow::showRecovery()
{
    if (m_closing || m_recoveryThread)
        return;
    if (m_moveThread || m_moveProgress) {
        QMessageBox::information(this, QStringLiteral("Move in progress"),
                                 QStringLiteral("Finish or cancel the current queue before opening Recovery."));
        return;
    }
    const QList<QJsonObject> operations = slm::MoveExecutor::unfinishedOperations();
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Recovery"));
    dialog.resize(900, 480);
    auto *layout = new QVBoxLayout(&dialog);
    auto *intro = new QLabel(QStringLiteral(
                                 "These operations did not reach a clean finished state. An interrupted copy "
                                 "can often be resumed; a rollback is only safe before the source manifest "
                                 "was removed. Review the log first."),
                             &dialog);
    intro->setWordWrap(true);
    layout->addWidget(intro);

    auto *table = new QTableWidget(&dialog);
    table->setColumnCount(6);
    table->setHorizontalHeaderLabels({QStringLiteral("Operation"), QStringLiteral("State"),
                                      QStringLiteral("Phase"), QStringLiteral("App"),
                                      QStringLiteral("Name"), QStringLiteral("Updated")});
    table->setRowCount(operations.size());
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->horizontalHeader()->setStretchLastSection(true);
    for (int row = 0; row < operations.size(); ++row) {
        const QJsonObject &operation = operations.at(row);
        table->setItem(row, 0, new QTableWidgetItem(operation.value(QStringLiteral("opId")).toString()));
        table->setItem(row, 1, new QTableWidgetItem(operation.value(QStringLiteral("state")).toString()));
        table->setItem(row, 2, new QTableWidgetItem(operation.value(QStringLiteral("phase")).toString()));
        table->setItem(row, 3, new QTableWidgetItem(QString::number(
            operation.value(QStringLiteral("appId")).toInteger())));
        table->setItem(row, 4, new QTableWidgetItem(operation.value(QStringLiteral("name")).toString()));
        table->setItem(row, 5, new QTableWidgetItem(operation.value(QStringLiteral("updatedAt")).toString()));
    }
    layout->addWidget(table, 1);
    if (operations.isEmpty())
        intro->setText(QStringLiteral("No unfinished operations were found."));

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *resume = buttons->addButton(QStringLiteral("Resume selected"),
                                       QDialogButtonBox::ActionRole);
    auto *rollback = buttons->addButton(QStringLiteral("Roll back selected"),
                                         QDialogButtonBox::ActionRole);
    auto *viewLog = buttons->addButton(QStringLiteral("View log"),
                                       QDialogButtonBox::ActionRole);
    auto *openFolder = buttons->addButton(QStringLiteral("Open folder"),
                                          QDialogButtonBox::ActionRole);
    auto *forget = buttons->addButton(QStringLiteral("Forget"),
                                      QDialogButtonBox::ActionRole);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    const auto selectedOperation = [&]() -> QJsonObject {
        const int row = table->currentRow();
        return (row >= 0 && row < operations.size()) ? operations.at(row) : QJsonObject{};
    };
    auto *recoveryStatus = new QLabel(&dialog);
    recoveryStatus->setWordWrap(true);
    recoveryStatus->setTextFormat(Qt::PlainText);
    recoveryStatus->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(recoveryStatus);
    const auto refreshActions = [&]() {
        const QJsonObject operation = selectedOperation();
        QString reason;
        const bool canResume = !operation.isEmpty()
            && slm::MoveExecutor::canResume(operation, &reason);
        rollback->setEnabled(!operation.isEmpty());
        recoveryStatus->setText(reason.isEmpty() ? QString()
            : QStringLiteral("Cannot resume: %1").arg(reason));
        resume->setEnabled(canResume);
        resume->setToolTip(canResume ? QStringLiteral("Reuse verified files and continue this operation")
                                     : reason);
    };
    connect(table, &QTableWidget::itemSelectionChanged, &dialog, refreshActions);
    if (!operations.isEmpty())
        table->selectRow(0);
    refreshActions();
    connect(viewLog, &QPushButton::clicked, &dialog, [&]() {
        const QJsonObject operation = selectedOperation();
        if (operation.isEmpty()) {
            QMessageBox::information(&dialog, QStringLiteral("Recovery"),
                                     QStringLiteral("Select an operation first."));
            return;
        }
        QDesktopServices::openUrl(QUrl::fromLocalFile(
            slm::JournalStore::logPath(operation.value(QStringLiteral("opId")).toString())));
    });
    connect(openFolder, &QPushButton::clicked, &dialog, [&]() {
        const QJsonObject operation = selectedOperation();
        if (operation.isEmpty()) {
            QMessageBox::information(&dialog, QStringLiteral("Recovery"),
                                     QStringLiteral("Select an operation first."));
            return;
        }
        QDesktopServices::openUrl(QUrl::fromLocalFile(slm::JournalStore::operationDir(
            operation.value(QStringLiteral("opId")).toString())));
    });
    connect(forget, &QPushButton::clicked, &dialog, [&]() {
        const QJsonObject operation = selectedOperation();
        if (operation.isEmpty()) {
            QMessageBox::information(&dialog, QStringLiteral("Recovery"),
                                     QStringLiteral("Select an operation first."));
            return;
        }
        const QString opId = operation.value(QStringLiteral("opId")).toString();
        if (QMessageBox::question(&dialog, QStringLiteral("Forget operation"),
                                  QStringLiteral("Remove the journal and log for this operation? "
                                                 "This does not delete any game files."))
            != QMessageBox::Yes)
            return;
        QString error;
        if (!slm::JournalStore::removeOperation(opId, &error)) {
            QMessageBox::critical(&dialog, QStringLiteral("Recovery"), error);
            return;
        }
        dialog.accept();
    });
    const auto runRecovery = [&](RecoveryThread::Action action, const QJsonObject &operation) {
        const bool resuming = action == RecoveryThread::Action::Resume;
        QProgressDialog progress(resuming ? QStringLiteral("Resuming operation…")
                                          : QStringLiteral("Checking source files and rolling back…"),
                                 resuming ? QStringLiteral("Cancel") : QStringLiteral("Cancel checks"),
                                 0, resuming ? 100 : 0, &dialog);
        progress.setWindowModality(Qt::WindowModal);
        progress.setAutoClose(false);
        progress.setAutoReset(false);
        RecoveryThread worker(action, operation, this);
        m_recoveryThread = &worker;
        QEventLoop loop;
        connect(&worker, &RecoveryThread::progressChanged, &progress,
                [&progress](const slm::MoveProgress &update) {
            if (progress.wasCanceled())
                return;
            if (update.phase == slm::Phase::WritingManifest)
                progress.setCancelButton(nullptr);
            progress.setLabelText(update.message.isEmpty() ? slm::phaseName(update.phase)
                                                           : update.message);
            if (update.bytesTotal > 0)
                progress.setValue(static_cast<int>(qMin<quint64>(
                    100, update.bytesDone * 100 / update.bytesTotal)));
        }, Qt::QueuedConnection);
        connect(&progress, &QProgressDialog::canceled, &worker, &RecoveryThread::cancel);
        connect(&worker, &QThread::finished, &loop, &QEventLoop::quit, Qt::QueuedConnection);
        buttons->setEnabled(false);
        table->setEnabled(false);
        progress.show();
        worker.start();
        loop.exec();
        // Application shutdown can unwind the loop before finished arrives.
        if (worker.isRunning())
            worker.cancel();
        worker.wait();
        m_recoveryThread = nullptr;
        progress.close();
        table->setEnabled(true);
        buttons->setEnabled(true);
        return worker.result();
    };
    connect(resume, &QPushButton::clicked, &dialog, [&]() {
        const QJsonObject operation = selectedOperation();
        if (operation.isEmpty()) {
            QMessageBox::information(&dialog, QStringLiteral("Recovery"),
                                     QStringLiteral("Select an operation first."));
            return;
        }
        QString reason;
        if (!slm::MoveExecutor::canResume(operation, &reason)) {
            QMessageBox::information(&dialog, QStringLiteral("Cannot resume"), reason);
            return;
        }
        if (QMessageBox::question(&dialog, QStringLiteral("Resume operation"),
                                  QStringLiteral("Continue copying this operation? Verified files at the "
                                                 "destination are reused; incomplete or corrupt files are "
                                                 "copied again. The source remains untouched until commit."))
            != QMessageBox::Yes)
            return;
        if (m_closing)
            return;
        const auto result = runRecovery(RecoveryThread::Action::Resume, operation);
        if (m_closing) {
            reportShutdownResult(result);
            dialog.reject();
            return;
        }
        if (!result.ok) {
            QMessageBox::critical(&dialog, result.cancelled ? QStringLiteral("Resume cancelled")
                                                            : QStringLiteral("Resume failed"),
                                  result.error);
            return;
        }
        if (result.error.isEmpty())
            QMessageBox::information(&dialog, QStringLiteral("Resumed"),
                                     QStringLiteral("The interrupted operation was resumed and completed."));
        else
            QMessageBox::warning(&dialog, QStringLiteral("Resumed with warnings"), result.error);
        dialog.accept();
    });
    connect(rollback, &QPushButton::clicked, &dialog, [&]() {
        const int row = table->currentRow();
        if (row < 0 || row >= operations.size()) {
            QMessageBox::information(&dialog, QStringLiteral("Recovery"),
                                     QStringLiteral("Select an operation first."));
            return;
        }
        if (QMessageBox::question(&dialog, QStringLiteral("Roll back"),
                                  QStringLiteral("Remove the partial destination data and restore the "
                                                 "original library database? Source data is never removed "
                                                 "by a rollback."))
            != QMessageBox::Yes)
            return;
        const auto operation = operations.at(row);
        if (m_closing)
            return;
        const auto result = runRecovery(RecoveryThread::Action::Rollback, operation);
        if (m_closing) {
            reportShutdownResult(result);
            dialog.reject();
            return;
        }
        if (!result.ok) {
            recoveryStatus->setText(result.error + QStringLiteral(
                "\nKeep both copies and the journal. Use View log and Open folder to inspect the "
                "operation. Check which library has the game manifest before manual cleanup."));
            return;
        }
        QMessageBox::information(&dialog, QStringLiteral("Rolled back"),
                                 QStringLiteral("The partial operation was rolled back."));
        dialog.accept();
    });
    layout->addWidget(buttons);
    dialog.exec();
    rescan();
}

void MainWindow::promptUnfinishedOperations()
{
    if (slm::MoveExecutor::unfinishedOperations().isEmpty())
        return;
    QMessageBox::warning(this, QStringLiteral("Unfinished operation found"),
                         QStringLiteral("A previous move did not finish cleanly. Open Recovery to resume "
                                        "or roll it back."));
    showRecovery();
}

void MainWindow::showSettings()
{
    QSettings settings;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Settings"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *themeCombo = new QComboBox(&dialog);
    themeCombo->addItem(QStringLiteral("Follow system theme"), QStringLiteral("system"));
    themeCombo->addItem(QStringLiteral("Light"), QStringLiteral("light"));
    themeCombo->addItem(QStringLiteral("Dark"), QStringLiteral("dark"));
    const QString currentTheme =
        settings.value(QStringLiteral("appearance/theme"), QStringLiteral("system")).toString();
    const int themeIndex = themeCombo->findData(currentTheme);
    if (themeIndex >= 0)
        themeCombo->setCurrentIndex(themeIndex);
    auto *rootEdit = new QLineEdit(&dialog);
    rootEdit->setPlaceholderText(QStringLiteral("Automatic detection"));
    rootEdit->setText(settings.value(QStringLiteral("steam/root")).toString());
    auto *rootForm = new QFormLayout();
    rootForm->addRow(QStringLiteral("Theme:"), themeCombo);
    auto *themeNote = new QLabel(
        QStringLiteral("The window title bar is drawn by KDE and follows your system window "
                       "decoration. The app's menus, toolbar and content follow the selected "
                       "theme."),
        &dialog);
    themeNote->setWordWrap(true);
    setMutedLabel(themeNote);
    rootForm->addRow(QString(), themeNote);
    rootForm->addRow(QStringLiteral("Steam root override:"), rootEdit);
    layout->addLayout(rootForm);
    auto *compact = new QCheckBox(
        QStringLiteral("Compact game rows (smaller artwork and title, more games visible)"), &dialog);
    compact->setChecked(settings.value(QStringLiteral("appearance/compact"), true).toBool());
    layout->addWidget(compact);
    auto *verify = new QCheckBox(
        QStringLiteral("Use full SHA-256 verification by default (recommended)"), &dialog);
    verify->setChecked(settings.value(QStringLiteral("verify/full"), true).toBool());
    auto *shader = new QCheckBox(QStringLiteral("Move shader cache when present"), &dialog);
    shader->setChecked(settings.value(QStringLiteral("components/shadercache"), true).toBool());
    auto *workshop = new QCheckBox(QStringLiteral("Move Workshop content and manifest when present"),
                                   &dialog);
    workshop->setChecked(settings.value(QStringLiteral("components/workshop"), true).toBool());
    auto *artwork = new QCheckBox(
        QStringLiteral("Download missing box art from Steam's public CDN (cached locally)"), &dialog);
    const bool artworkForcedOff = qEnvironmentVariableIsSet("SLM_DISABLE_ARTWORK");
    artwork->setChecked(!artworkForcedOff
                        && settings.value(QStringLiteral("artwork/download"), true).toBool());
    if (artworkForcedOff) {
        artwork->setEnabled(false);
        artwork->setToolTip(QStringLiteral("Disabled by the SLM_DISABLE_ARTWORK environment variable."));
    }
    layout->addWidget(verify);
    layout->addWidget(shader);
    layout->addWidget(workshop);
    layout->addWidget(artwork);
    auto *note = new QLabel(QStringLiteral(
                                "Steam must be closed for every move. The mover never runs Steam's own "
                                "move operation and never deletes source data before verification."),
                            &dialog);
    note->setWordWrap(true);
    layout->addWidget(note);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() == QDialog::Accepted) {
        settings.setValue(QStringLiteral("appearance/theme"), themeCombo->currentData().toString());
        ui::applyTheme(ui::themeFromName(themeCombo->currentData().toString()));
        refreshTheme();
        settings.setValue(QStringLiteral("steam/root"), rootEdit->text().trimmed());
        settings.setValue(QStringLiteral("appearance/compact"), compact->isChecked());
        applyDensity();
        settings.setValue(QStringLiteral("verify/full"), verify->isChecked());
        settings.setValue(QStringLiteral("components/shadercache"), shader->isChecked());
        settings.setValue(QStringLiteral("components/workshop"), workshop->isChecked());
        if (!artworkForcedOff)
            settings.setValue(QStringLiteral("artwork/download"), artwork->isChecked());
        requestArtworkForScan();
    }
}

void MainWindow::showAbout()
{
    QMessageBox box(this);
    box.setWindowTitle(QStringLiteral("About Steam Library Mover"));
    box.setIconPixmap(windowIcon().pixmap(64, 64));
    box.setTextFormat(Qt::RichText);
    box.setText(QStringLiteral(
        "<h3>Steam Library Mover %1</h3>"
        "<p>Move installed Steam games between Steam libraries without using Steam's "
        "own “Move install folder” operation.</p>"
        "<p>Requires Steam to be closed. Supports native and Flatpak Steam libraries, "
        "NTFS compatdata symlinks, journaled moves and verification.</p>"
        "<p><b>Project:</b> <a href=\"https://github.com/NasirA1991/steam-library-mover\">"
        "github.com/NasirA1991/steam-library-mover</a><br>"
        "<b>AUR:</b> <a href=\"https://aur.archlinux.org/packages/steam-library-mover\">"
        "aur.archlinux.org/packages/steam-library-mover</a><br>"
        "<b>Issues:</b> <a href=\"https://github.com/NasirA1991/steam-library-mover/issues\">"
        "github.com/NasirA1991/steam-library-mover/issues</a></p>"
        "<p>GPL-3.0-or-later. Not affiliated with Valve Corporation. Steam is a "
        "trademark of Valve Corporation.</p>")
                  .arg(QApplication::applicationVersion()));
    box.setTextInteractionFlags(Qt::TextBrowserInteraction);
    if (auto *label = box.findChild<QLabel *>(QStringLiteral("qt_msgbox_label"))) {
        label->setOpenExternalLinks(false);
        connect(label, &QLabel::linkActivated, this, [](const QString &url) {
            QDesktopServices::openUrl(QUrl(url));
        });
    }
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    handleCloseRequest(event, qApp->isSavingSession());
}

void MainWindow::handleCloseRequest(QCloseEvent *event, bool savingSession)
{
    // A session shutdown cannot safely wait in a nested confirmation dialog.
    // Leave active work intact when declining the session close.
    if (savingSession && (m_moveThread || m_recoveryThread)) {
        event->ignore();
        return;
    }
    if (m_closePrompt) {
        event->ignore();
        return;
    }
    if (!m_closing) {
        if (m_moveThread) {
            const QString title = m_commitStarted ? QStringLiteral("Commit in progress")
                                                  : QStringLiteral("Move in progress");
            const QString message = m_commitStarted
                ? QStringLiteral("The final commit to Steam's library database has started. "
                                 "Closing will wait for the current game to finish. Close now?")
                : QStringLiteral("A move is running. Cancel it and close? The source data "
                                 "will not be removed, but a partial destination copy may remain.");
            m_closePrompt = true;
            const auto answer = QMessageBox::question(this, title, message);
            m_closePrompt = false;
            if (answer != QMessageBox::Yes) {
                event->ignore();
                if (m_deferredResult) {
                    const auto result = *m_deferredResult;
                    m_deferredResult.reset();
                    onMoveFinished(result);
                }
                return;
            }
        }
        stopWorkers();
        if (m_deferredResult)
            reportShutdownResult(*m_deferredResult);
        if (m_planProgress)
            m_planProgress->hide();
    }

    // A filesystem call or a commit may still be in progress. Keep Qt processing
    // events until it is safe to destroy the window and its worker children.
    bool pending = m_moveThread || m_recoveryThread;
    for (auto *worker : findChildren<QThread *>(QString(), Qt::FindDirectChildrenOnly))
        pending = pending || worker->isRunning();
    // Ignoring a session close for a background scan can veto desktop logout.
    // The destructor still joins the interrupted workers on session exit.
    if (pending && !savingSession) {
        event->ignore();
        setEnabled(false);
        m_headingSubtitle->setText(QStringLiteral("Closing safely…"));
        if (!m_closeRetryPending) {
            m_closeRetryPending = true;
            QTimer::singleShot(50, this, [this] {
                m_closeRetryPending = false;
                close();
            });
        }
        return;
    }
    if (m_moveProgress)
        m_moveProgress->finish();
    QSettings settings;
    settings.setValue(QStringLiteral("window/geometry"), saveGeometry());
    settings.setValue(QStringLiteral("window/splitter"), m_splitter->saveState());
    settings.setValue(QStringLiteral("window/tableHeader"), m_table->horizontalHeader()->saveState());
    settings.setValue(QStringLiteral("window/sortMode"), static_cast<int>(m_model->sortMode()));
    settings.setValue(QStringLiteral("window/sortAscending"), m_model->sortAscending());
    settings.setValue(QStringLiteral("window/sidebarVisible"), m_libraryPane->isVisible());
    event->accept();
}
