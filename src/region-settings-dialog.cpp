/*
 * obs-region-capture - custom Qt settings dialog
 *
 * Copyright (C) 2026 obs-region-capture contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * libobs renders every source property on its own row and gives plugins no
 * way to build a custom layout, so all controls live here instead:
 *
 *   +-------------------------------------------------------+
 *   |   [选择区域] [重新选择] [恢复默认预设]  [x] 捕捉光标    |   <- centred
 *   |  显示器  [ 显示器 1: 3840x2160 @ 0,0              v ]  |
 *   |  宽度 [ 3840 ]                高度 [ 2160 ]            |   <- share a row
 *   |  X    [ 0    ]                Y    [ 0    ]            |   <- share a row
 *   |   [x] 画布跟随区域（录制分辨率 = 区域大小，无黑边）     |
 *   |                                              [关闭]    |
 *   +-------------------------------------------------------+
 *
 * Values are written back through obs_source_get_settings()/obs_source_update().
 * That is the very same obs_data_t the OBS properties dialog holds (it is a
 * reference, not a copy), so writing here keeps the OBS UI in sync and the
 * scene collection persists the result.
 *
 * Must only be used from the UI thread.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <atomic>
#include <functional>
#include <memory>

#include <obs-module.h>
#include <util/base.h>

#include "region-capture.h"/* clang-format off */

#define LOG_PREFIX "[region capture] "

/* clang-format on */

namespace {

QString T(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

/* Set while the source that the open dialog edits is being destroyed.
 *
 * The dialog keeps a plain `struct region_capture *`, and region_destroy()
 * runs on OBS's destruction task thread - it cannot touch Qt. So it only
 * raises this flag and asks the UI thread to close the window; every place
 * the dialog would dereference `rc` checks the flag first. */
std::atomic<bool> g_owner_gone{false};

/* Coordinate spin boxes: generous but bounded, so the dialog stays sane even
 * on exotic multi-monitor layouts without allowing absurd values. */
const int kCoordMin = -100000;
const int kCoordMax = 100000;
const int kSizeMin = REGION_MIN_SIZE;
const int kSizeMax = 100000;

class RegionSettingsDialog : public QDialog {
	Q_OBJECT

public:
	explicit RegionSettingsDialog(struct region_capture *rc, QWidget *parent = nullptr)
		: QDialog(parent),
		  rc(rc)
	{
		setWindowTitle(T("SettingsTitle"));

		/* Deliberately NOT modal.
		 *
		 * A modal window makes Qt mark every other top-level window of the
		 * process as blocked by modal (QWindowsWindow::
		 * setBlockedByModalWindow -> EnableWindow(hwnd, FALSE)) and keep
		 * dropping their mouse input until the modal dialog is actually
		 * closed. That also hits the full-screen selector overlay: its
		 * mouse messages still arrive on the native queue but never reach
		 * mousePressEvent, so double-click-to-confirm and
		 * right-click-to-cancel look completely dead - and pressing Esc
		 * (which closes the modal dialog) appears to "fix" them. Keeping
		 * this dialog non-modal keeps the whole process input-enabled. */
		setMinimumWidth(540);

		/* ---- row 1: buttons + cursor checkbox, centred ----
		 * [选择区域] keeps (and lets the user nudge) the current region,
		 * [重新选择] starts from nothing, [恢复默认预设] jumps straight
		 * back to the built-in preset (primary monitor, full screen). */
		btnSelect = new QPushButton(T("SelectRegion"), this);
		btnReselect = new QPushButton(T("ReselectRegion"), this);
		btnDefaults = new QPushButton(T("Defaults"), this);
		btnDefaults->setToolTip(T("DefaultsTip"));
		chkCursor = new QCheckBox(T("CaptureCursor"), this);

		auto *topRow = new QHBoxLayout();
		topRow->addStretch(1);
		topRow->addWidget(btnSelect);
		topRow->addWidget(btnReselect);
		topRow->addWidget(btnDefaults);
		topRow->addSpacing(18);
		topRow->addWidget(chkCursor);
		topRow->addStretch(1);

		/* ---- row 2: monitor ---- */
		cmbMonitor = new QComboBox(this);
		auto *monRow = new QHBoxLayout();
		monRow->addWidget(new QLabel(T("Monitor"), this));
		monRow->addWidget(cmbMonitor, 1);

		/* ---- row 3: width | height (share the full row) ---- */
		spnW = makeSpin(kSizeMax, true);
		spnH = makeSpin(kSizeMax, true);
		auto *sizeRow = new QHBoxLayout();
		sizeRow->addWidget(new QLabel(T("RegionWidth"), this));
		sizeRow->addWidget(spnW, 1);
		sizeRow->addSpacing(12);
		sizeRow->addWidget(new QLabel(T("RegionHeight"), this));
		sizeRow->addWidget(spnH, 1);

		/* ---- row 4: X | Y (share the full row) ---- */
		spnX = makeSpin(kCoordMax, false);
		spnY = makeSpin(kCoordMax, false);
		auto *posRow = new QHBoxLayout();
		posRow->addWidget(new QLabel(T("RegionX"), this));
		posRow->addWidget(spnX, 1);
		posRow->addSpacing(12);
		posRow->addWidget(new QLabel(T("RegionY"), this));
		posRow->addWidget(spnY, 1);

		/* ---- row 5: canvas sync ---- */
		chkSyncCanvas = new QCheckBox(T("SyncCanvas"), this);
		chkSyncCanvas->setToolTip(T("SyncCanvasTip"));

		/* ---- dialog buttons ----
		 * Every edit is written through immediately (see scheduleApply),
		 * so there is no OK/Cancel pair - just a way to dismiss. */
		auto *buttons = new QDialogButtonBox(this);
		buttons->addButton(T("Close"), QDialogButtonBox::AcceptRole);

		auto *main = new QVBoxLayout(this);
		main->addLayout(topRow);
		main->addSpacing(6);
		main->addLayout(monRow);
		main->addLayout(sizeRow);
		main->addLayout(posRow);
		main->addSpacing(6);
		main->addWidget(chkSyncCanvas);
		main->addSpacing(6);
		main->addWidget(buttons);

		/* Coalesces rapid edits (typing, spin arrows) into a single write.
		 * Created before reloadFromState() so an early signal can never
		 * reach a null timer. */
		applyTimer = new QTimer(this);
		applyTimer->setSingleShot(true);
		applyTimer->setInterval(400);
		connect(applyTimer, &QTimer::timeout, this, &RegionSettingsDialog::applyNow);

		/* Populating the widgets must not look like a user edit: adding
		 * the first item to an empty combo box fires
		 * currentIndexChanged(0), which would otherwise be mistaken for
		 * "user picked monitor 0" and reset the region to that monitor's
		 * full extent - silently turning a 1720x980 region into the whole
		 * screen every time the dialog opens. */
		loading = true;
		fillMonitors();
		reloadFromState(); /* clears `loading` */

		connect(btnSelect, &QPushButton::clicked, this, &RegionSettingsDialog::onSelect);
		connect(btnReselect, &QPushButton::clicked, this, &RegionSettingsDialog::onReselect);
		connect(btnDefaults, &QPushButton::clicked, this, &RegionSettingsDialog::onDefaults);
		connect(cmbMonitor, &QComboBox::currentIndexChanged, this,
			&RegionSettingsDialog::onMonitorChanged);
		connect(spnX, qOverload<int>(&QSpinBox::valueChanged), this,
			&RegionSettingsDialog::scheduleApply);
		connect(spnY, qOverload<int>(&QSpinBox::valueChanged), this,
			&RegionSettingsDialog::scheduleApply);
		connect(spnW, qOverload<int>(&QSpinBox::valueChanged), this,
			&RegionSettingsDialog::scheduleApply);
		connect(spnH, qOverload<int>(&QSpinBox::valueChanged), this,
			&RegionSettingsDialog::scheduleApply);
		connect(chkCursor, &QCheckBox::toggled, this, &RegionSettingsDialog::scheduleApply);
		connect(chkSyncCanvas, &QCheckBox::toggled, this, &RegionSettingsDialog::scheduleApply);
		connect(buttons, &QDialogButtonBox::accepted, this, &RegionSettingsDialog::onClose);
	}

	/* Escape / window close: make sure nothing is left pending. */
	void reject() override
	{
		applyNow();
		QDialog::reject();
	}

protected:
	/* Keeps the dialog from being minimised together with the OBS main
	 * window.
	 *
	 * Qt gives any window that has a parent a native *owner* on Windows
	 * (GWLP_HWNDPARENT), and Windows hides every owned window the moment
	 * the owner is minimised - which is why this dialog used to disappear
	 * along with OBS even though it is a separate top-level window.
	 * Clearing the owner right after the window is shown keeps the Qt
	 * parent (so lifetime stays tied to OBS) while making the window
	 * independent as far as minimise / restore is concerned. */
	void showEvent(QShowEvent *event) override
	{
		QDialog::showEvent(event);

		HWND hwnd = (HWND)winId();
		if (hwnd)
			SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, 0);
	}

private:
	/* True once the source being edited is gone: `rc` must not be touched. */
	static bool ownerGone() { return g_owner_gone.load(std::memory_order_relaxed); }

	QSpinBox *makeSpin(int max, bool positiveOnly)
	{
		auto *spin = new QSpinBox(this);
		spin->setRange(positiveOnly ? kSizeMin : kCoordMin, max);
		spin->setSingleStep(1);
		return spin;
	}

	void fillMonitors()
	{
		struct region_monitor_info mons[REGION_MAX_MONITORS];
		const int n = region_capture_enum_monitors(mons, REGION_MAX_MONITORS);

		const QSignalBlocker block(cmbMonitor);
		cmbMonitor->clear();

		for (int i = 0; i < n; i++) {
			QString label = QStringLiteral("%1 %2: %3x%4 @ %5,%6")
						.arg(T("Monitor"))
						.arg(i + 1)
						.arg(mons[i].cx)
						.arg(mons[i].cy)
						.arg(mons[i].x)
						.arg(mons[i].y);
			if (mons[i].primary)
				label += QStringLiteral(" (%1)").arg(T("PrimaryMonitor"));

			cmbMonitor->addItem(label, i);
		}
	}

	void reloadFromState()
	{
		if (ownerGone())
			return;

		const QSignalBlocker b1(cmbMonitor);
		const QSignalBlocker b2(spnX);
		const QSignalBlocker b3(spnY);
		const QSignalBlocker b4(spnW);
		const QSignalBlocker b5(spnH);
		const QSignalBlocker b6(chkCursor);
		const QSignalBlocker b7(chkSyncCanvas);

		loading = true;

		if (cmbMonitor->count() > 0) {
			const int idx = qBound(0, rc->monitor_index, cmbMonitor->count() - 1);
			cmbMonitor->setCurrentIndex(idx);
		}

		spnX->setValue(rc->x);
		spnY->setValue(rc->y);
		spnW->setValue((int)rc->width);
		spnH->setValue((int)rc->height);
		chkCursor->setChecked(rc->capture_cursor);
		chkSyncCanvas->setChecked(rc->sync_canvas);

		loading = false;

		blog(LOG_INFO, LOG_PREFIX "dialog loaded state: mon=%d (%d,%d %ux%u) cursor=%d sync=%d",
		     rc->monitor_index, rc->x, rc->y, rc->width, rc->height, (int)rc->capture_cursor,
		     (int)rc->sync_canvas);
	}

	/* Runs the full-screen selector with this dialog out of the way.
	 *
	 * The dialog is non-modal (see the constructor), so it can no longer
	 * block the overlay's input; hiding it here is purely cosmetic - so the
	 * green frame is not crowded by the dialog - and it comes back
	 * afterwards. */
	bool runSelector(bool keep_current)
	{
		applyNow(); /* flush pending edits before the selector reads rc */
		hide();

		const bool accepted = region_capture_show_selector(rc, keep_current);

		show();
		raise();
		activateWindow();

		if (accepted)
			reloadFromState();

		return accepted;
	}

	void onSelect() { runSelector(true); }

	void onReselect() { runSelector(false); }

	/* Restores the built-in preset: the primary monitor, full screen.
	 *
	 * The values come from region_capture_default_region(), which is the very
	 * same helper get_defaults() uses - so this button can never restore
	 * something different from what a freshly added source starts with. */
	void onDefaults()
	{
		int monitor_index = 0;
		int32_t x = 0, y = 0;
		uint32_t w = 0, h = 0;

		region_capture_default_region(&monitor_index, &x, &y, &w, &h);

		blog(LOG_INFO, LOG_PREFIX "default preset -> mon=%d (%d,%d %ux%u)", monitor_index, x, y, w,
		     h);

		{
			const QSignalBlocker b1(cmbMonitor);
			const QSignalBlocker b2(spnX);
			const QSignalBlocker b3(spnY);
			const QSignalBlocker b4(spnW);
			const QSignalBlocker b5(spnH);

			if (cmbMonitor->count() > 0)
				cmbMonitor->setCurrentIndex(
					qBound(0, monitor_index, cmbMonitor->count() - 1));

			spnX->setValue(x);
			spnY->setValue(y);
			spnW->setValue((int)w);
			spnH->setValue((int)h);
		}

		applyNow(); /* discrete action: save right away */
	}

	/* Picking a monitor resets the region to that monitor's full extent -
	 * this is also how the "primary monitor, full screen" preset is
	 * reachable at any time. */
	void onMonitorChanged(int index)
	{
		if (index < 0)
			return;

		if (loading)
			return;

		blog(LOG_INFO, LOG_PREFIX "monitor combo changed -> %d", index);

		struct region_monitor_info mons[REGION_MAX_MONITORS];
		const int n = region_capture_enum_monitors(mons, REGION_MAX_MONITORS);
		if (index >= n)
			return;

		{
			const QSignalBlocker b1(spnX);
			const QSignalBlocker b2(spnY);
			const QSignalBlocker b3(spnW);
			const QSignalBlocker b4(spnH);

			spnX->setValue(mons[index].x);
			spnY->setValue(mons[index].y);
			spnW->setValue((int)mons[index].cx);
			spnH->setValue((int)mons[index].cy);
		}

		applyNow(); /* discrete action: save right away */
	}

	/* --- live saving ----------------------------------------------------
	 * Every control writes through to the source, so the user never has to
	 * press a save button. Rapid edits are coalesced by applyTimer. */
	void scheduleApply()
	{
		if (!loading && !ownerGone())
			applyTimer->start();
	}

	void applyNow()
	{
		applyTimer->stop();

		/* The source (and with it `rc`) may have been destroyed while the
		 * dialog was still up - see region_capture_close_settings(). */
		if (ownerGone())
			return;

		blog(LOG_INFO, LOG_PREFIX "dialog applying: mon=%d (%d,%d %dx%d) cursor=%d sync=%d",
		     cmbMonitor->currentIndex(), spnX->value(), spnY->value(), spnW->value(),
		     spnH->value(), (int)chkCursor->isChecked(), (int)chkSyncCanvas->isChecked());

		region_capture_apply_settings(rc, cmbMonitor->currentIndex(), spnX->value(), spnY->value(),
					      (uint32_t)spnW->value(), (uint32_t)spnH->value(),
					      chkCursor->isChecked(), chkSyncCanvas->isChecked());
	}

	void onClose()
	{
		applyNow(); /* flush anything still pending */
		accept();
	}

	struct region_capture *rc;

	QTimer *applyTimer = nullptr;

	/* True while reloadFromState() is populating the widgets, so their
	 * change signals do not bounce straight back into applyNow(). */
	bool loading = false;

	QPushButton *btnSelect = nullptr;
	QPushButton *btnReselect = nullptr;
	QPushButton *btnDefaults = nullptr;
	QCheckBox *chkCursor = nullptr;
	QCheckBox *chkSyncCanvas = nullptr;
	QComboBox *cmbMonitor = nullptr;
	QSpinBox *spnW = nullptr;
	QSpinBox *spnH = nullptr;
	QSpinBox *spnX = nullptr;
	QSpinBox *spnY = nullptr;
};

/* ------------------------------------------------------------------------- */
/* Auto-open: replace the OBS properties window with our own dialog          */
/* ------------------------------------------------------------------------- */

/* OBS keeps at most one OBSBasicProperties window at a time (creating one
 * closes the previous), so matching by moc class name is unambiguous. The
 * title is only set after the properties view is built - i.e. after our
 * get_properties() ran - so it cannot be used for the first, synchronous
 * pass; it is used for the later, asynchronous fallback. */
static const char *kObsPropertiesClass = "OBSBasicProperties";
static const char *kObsMainWindowClass = "OBSBasic";

static QPointer<QDialog> g_dialog; /* our dialog, while it is open */
static std::shared_ptr<int> g_generation = std::make_shared<int>(0);

/* The OBS main window. Our dialog must be parented to it, never to the
 * properties window (which we suppress and OBS deletes on close). */
static QWidget *obs_main_window()
{
	for (QWidget *w : QApplication::topLevelWidgets()) {
		if (qstrcmp(w->metaObject()->className(), kObsMainWindowClass) == 0)
			return w;
	}
	return nullptr;
}

/* OBS's properties window, if one exists right now.
 * @param source_name  when non-empty, require the title to mention it
 * @param need_visible when true, only consider an on-screen window */
static QWidget *find_obs_properties_window(const QString &source_name, bool need_visible)
{
	QList<QWidget *> candidates = QApplication::topLevelWidgets();

	/* A dialog created with a parent may not be reported as a top-level
	 * widget by every Qt version, so also look among the main window's
	 * children. */
	if (QWidget *main = obs_main_window()) {
		for (QWidget *w : main->findChildren<QWidget *>()) {
			if (w->isWindow() && !candidates.contains(w))
				candidates.append(w);
		}
	}

	for (QWidget *w : candidates) {
		if (qstrcmp(w->metaObject()->className(), kObsPropertiesClass) != 0)
			continue;
		if (need_visible && !w->isVisible())
			continue;
		if (!source_name.isEmpty() && !w->windowTitle().contains(source_name))
			continue;
		return w;
	}
	return nullptr;
}

} /* namespace */

void region_capture_open_settings(struct region_capture *rc)
{
	if (!rc || !rc->source)
		return;

	if (g_dialog) {
		g_dialog->raise();
		g_dialog->activateWindow();
		return;
	}

	/* Heap allocated + shown, never exec()'d.
	 *
	 * exec() would make the dialog application-modal, which makes Qt block -
	 * and keep blocking - input to every other top-level window of the
	 * process, including the selector overlay (see the comment in the
	 * constructor). A plain show() keeps OBS usable behind the dialog and
	 * leaves the overlay clickable. */
	auto *dlg = new RegionSettingsDialog(rc, obs_main_window());
	dlg->setAttribute(Qt::WA_DeleteOnClose, true);
	/* Closing the dialog must never take the whole application down: OBS
	 * owns the lifetime of its windows, this one is ours. */
	dlg->setAttribute(Qt::WA_QuitOnClose, false);
	g_dialog = dlg;
	g_owner_gone = false; /* fresh owner: the dialog may touch rc again */

	QObject::connect(dlg, &QDialog::finished, [](int) {
		blog(LOG_INFO, LOG_PREFIX "settings dialog closed");
	});

	blog(LOG_INFO, LOG_PREFIX "settings dialog opened");

	dlg->show();
	dlg->raise();
	dlg->activateWindow();
}

void region_capture_close_settings(void)
{
	if (!g_dialog)
		return;

	/* Called from region_destroy(), i.e. from OBS's destruction task
	 * thread, so Qt must not be touched here directly. Raise the flag
	 * first (the dialog checks it before every dereference of `rc`) and
	 * ask the UI thread to close the window. */
	g_owner_gone = true;

	auto *dlg = g_dialog.data();
	if (!dlg)
		return;

	blog(LOG_INFO, LOG_PREFIX "settings dialog closed by source destruction");
	QMetaObject::invokeMethod(
		dlg,
		[]() {
			if (g_dialog)
				g_dialog->close();
		},
		Qt::QueuedConnection);
}

void region_capture_request_auto_open(struct region_capture *rc)
{
	obs_source_t *source;
	bool intercepted = false;

	/* get_properties() is also called outside the UI (scripts, WebSocket,
	 * introspection). Only react when the UI thread is building the
	 * properties window. */
	if (!rc || !rc->source || !obs_in_task_thread(OBS_TASK_UI))
		return;

	if (g_dialog)
		return; /* our dialog is already up (button path) */

	source = rc->source;

	/* A shared_ptr with the right deleter, NOT a bare obs_weak_source_t *.
	 *
	 * The retry below runs from a timer, i.e. long after this function has
	 * returned, and it needs the weak source to still be alive. Releasing
	 * it by hand at the end of this function (which is what the code used
	 * to do) left the lambda holding a dangling pointer. Every copy of
	 * this shared_ptr keeps one reference, so the handle lives exactly as
	 * long as somebody can still use it. */
	std::shared_ptr<obs_weak_source_t> weak(
		obs_source_get_weak_source(source),
		[](obs_weak_source_t *w) {
			if (w)
				obs_weak_source_release(w);
		});

	/* ---- pass 1, synchronous -------------------------------------------
	 * We are inside OBSBasicProperties' constructor: the window object
	 * exists but OBS has not called show() yet. Marking it
	 * WA_DontShowOnScreen keeps it off the screen entirely, so the user
	 * never sees the native properties window at all. */
	if (QWidget *props = find_obs_properties_window(QString(), false)) {
		props->setAttribute(Qt::WA_DontShowOnScreen, true);
		intercepted = true;
		blog(LOG_INFO, LOG_PREFIX "suppressed OBS properties window");
	}

	if (!intercepted) {
		/* Not a properties-window build (some other caller asked for
		 * our properties). Nothing to do. */
		return;
	}

	/* ---- pass 2, asynchronous ------------------------------------------
	 * OBS has run show() by now. hide() it for real: a hidden dialog is
	 * closed later by OBS without running reject(), which is what would
	 * otherwise pop OBS's "settings were modified, save?" prompt. */
	auto generation = std::make_shared<int>(++(*g_generation));
	auto attempt = std::make_shared<std::function<void(int)>>();
	*attempt = [rc, weak, generation, attempt](int tries) {
		QWidget *props;
		obs_source_t *alive;

		if (g_dialog || *generation != *g_generation)
			return;

		alive = obs_weak_source_get_source(weak.get());
		if (!alive)
			return; /* source destroyed: rc must not be touched */
		obs_source_release(alive);

		props = find_obs_properties_window(QString(), false);
		if (props)
			props->hide();

		if (!props && tries > 0) {
			QTimer::singleShot(60, [attempt, tries]() { (*attempt)(tries - 1); });
			return;
		}

		region_capture_open_settings(rc);
	};

	QTimer::singleShot(60, [attempt]() { (*attempt)(10); });
}

#include "region-settings-dialog.moc"
