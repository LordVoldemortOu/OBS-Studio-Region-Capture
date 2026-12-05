/*
 * obs-region-capture - green-frame region selector overlay
 *
 * Copyright (C) 2026 obs-region-capture contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A fullscreen, frameless, always-on-top translucent Qt window covering the
 * union of all monitors. The desktop is dimmed with a semi-transparent black
 * mask, the selected rectangle is punched out (fully transparent) and framed
 * with a 2px green border plus 8 resize handles.
 *
 * Interaction:
 *   - drag to draw a new region, drag inside to move, drag a handle to resize
 *   - arrow keys nudge by 1px (Shift = 16px)
 *   - LEFT DOUBLE-CLICK confirms
 *   - RIGHT MOUSE BUTTON cancels (anywhere, incl. with nothing selected)
 *   - with no selection yet the overlay shows an instruction card, and a
 *     double-click then cancels too, so the user can never get stuck
 *
 * Coordinate spaces:
 *  - Qt logical pixels (widget/mouse coordinates) inside the overlay.
 *  - Virtual-desktop PHYSICAL pixels on the OBS/capture side. Conversion is
 *    done per-screen through QScreen::devicePixelRatio() paired with the
 *    native monitor rects from EnumDisplayMonitors (which is exactly the
 *    enumeration the internal monitor_capture sources use), so the saved
 *    region matches OBS capture coordinates 1:1 - including high DPI and
 *    selections that span several monitors.
 *
 * Must only be used from the UI thread (see region_capture_show_selector).
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <QAbstractNativeEventFilter>
#include <QApplication>
#include <QCoreApplication>
#include <QEventLoop>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QList>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QPen>
#include <QRect>
#include <QScreen>
#include <QSize>
#include <QWidget>

#include <vector>

#include <obs.h>
#include <obs-module.h>
#include <util/base.h>

#include "region-capture.h"

/* clang-format off */

#define LOG_PREFIX "[region capture] "

namespace {

/* Frame border / handle color: the classic capture-tool green */
const QColor kGreen = QColor(0, 255, 0, 255);
const QColor kMask = QColor(0, 0, 0, 110);
const int kHandleSize = 8;      /* logical px */
const int kHitMargin = 10;      /* logical px around the border */
const int kMinSizeLogical = 8;  /* logical px */

struct NativeMonitor {
	QRect phys;  /* physical px, virtual-desktop space */
	bool primary;
};

struct ScreenPair {
	QScreen *screen = nullptr;
	NativeMonitor mon;
	bool valid = false;
};

using ScreenPairs = std::vector<ScreenPair>;

/* ------------------------------------------------------------------------- */
/* Native monitor enumeration (same order as the capture side)               */
/* ------------------------------------------------------------------------- */

std::vector<NativeMonitor> enumNativeMonitors()
{
	std::vector<NativeMonitor> out;

	EnumDisplayMonitors(nullptr, nullptr,
			    [](HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM param) -> BOOL {
				    UNUSED_PARAMETER(hdc);
				    auto *v = (std::vector<NativeMonitor> *)param;

				    MONITORINFO mi;
				    mi.cbSize = sizeof(mi);
				    GetMonitorInfo(hmon, &mi);

				    NativeMonitor m;
				    m.phys = QRect(rect->left, rect->top, rect->right - rect->left,
						   rect->bottom - rect->top);
				    m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
				    v->push_back(m);
				    return TRUE;
			    },
			    (LPARAM)&out);

	return out;
}

/*
 * Pair Qt screens with native monitors. QGuiApplication::screens() follows
 * the same EnumDisplayMonitors order on Windows; we verify by matching the
 * DPI-scaled logical size against the native physical size and only fall
 * back to plain index order if that fails.
 */
ScreenPairs buildScreenPairs()
{
	const std::vector<NativeMonitor> native = enumNativeMonitors();
	const QList<QScreen *> screens = QGuiApplication::screens();
	const int numScreens = (int)screens.size();
	std::vector<bool> used((size_t)numScreens, false);
	ScreenPairs pairs(native.size());

	for (size_t i = 0; i < native.size(); ++i) {
		int best = -1;

		for (int j = 0; j < numScreens; ++j) {
			if (used[(size_t)j])
				continue;
			QScreen *s = screens[j];
			const qreal dpr = s->devicePixelRatio();
			const QSize scaled(qRound(s->geometry().width() * dpr),
					   qRound(s->geometry().height() * dpr));
			if (scaled == native[i].phys.size()) {
				best = j;
				break;
			}
		}
		if (best < 0) {
			for (int j = 0; j < numScreens; ++j) {
				if (!used[(size_t)j]) {
					best = j;
					break;
				}
			}
		}
		if (best < 0)
			continue;

		used[(size_t)best] = true;
		pairs[i].screen = screens[best];
		pairs[i].mon = native[i];
		pairs[i].valid = true;
	}

	return pairs;
}

/* ------------------------------------------------------------------------- */
/* Coordinate conversion logical (Qt) <-> physical (OBS capture)             */
/* ------------------------------------------------------------------------- */

/* Maps one logical X/Y of a point known to be on screen `p` to physical px.
 * Done per screen so mixed-DPI multi-monitor setups stay exact. */
qint32 mapXOn(const ScreenPair &p, qint32 lx)
{
	return p.mon.phys.x() + qRound((lx - p.screen->geometry().x()) * p.screen->devicePixelRatio());
}

qint32 mapYOn(const ScreenPair &p, qint32 ly)
{
	return p.mon.phys.y() + qRound((ly - p.screen->geometry().y()) * p.screen->devicePixelRatio());
}

ScreenPair pairForLogicalPoint(const ScreenPairs &pairs, const QPoint &logical)
{
	for (const ScreenPair &p : pairs)
		if (p.valid && p.screen->geometry().contains(logical))
			return p;
	for (const ScreenPair &p : pairs)
		if (p.valid)
			return p;
	return ScreenPair{};
}

ScreenPair pairForPhysicalPoint(const ScreenPairs &pairs, const QPoint &phys)
{
	for (const ScreenPair &p : pairs)
		if (p.valid && p.mon.phys.contains(phys))
			return p;
	for (const ScreenPair &p : pairs)
		if (p.valid)
			return p;
	return ScreenPair{};
}

/*
 * Logical -> physical for a rectangle that may span several monitors: every
 * edge is mapped through the screen it actually lies on, so the result stays
 * correct even when the monitors use different scale factors.
 */
QRect logicalSpanToPhysical(const QRect &logical, const ScreenPairs &pairs)
{
	const QPoint c = logical.center();

	ScreenPair pl = pairForLogicalPoint(pairs, QPoint(logical.left(), c.y()));
	ScreenPair pr = pairForLogicalPoint(pairs, QPoint(logical.right() + 1, c.y()));
	ScreenPair pt = pairForLogicalPoint(pairs, QPoint(c.x(), logical.top()));
	ScreenPair pb = pairForLogicalPoint(pairs, QPoint(c.x(), logical.bottom() + 1));

	if (!pl.valid)
		pl = pr;
	if (!pr.valid)
		pr = pl;
	if (!pt.valid)
		pt = pb;
	if (!pb.valid)
		pb = pt;
	if (!pl.valid || !pt.valid)
		return logical;

	const qint32 x1 = mapXOn(pl, logical.left());
	const qint32 x2 = mapXOn(pr, logical.right() + 1);
	const qint32 y1 = mapYOn(pt, logical.top());
	const qint32 y2 = mapYOn(pb, logical.bottom() + 1);

	return QRect(QPoint(x1, y1), QPoint(x2 - 1, y2 - 1)).normalized();
}

/* Same idea in reverse, used to preselect the currently saved region. */
QRect physicalSpanToLogical(const QRect &phys, const ScreenPairs &pairs)
{
	const QPoint c = phys.center();

	ScreenPair pl = pairForPhysicalPoint(pairs, QPoint(phys.left(), c.y()));
	ScreenPair pr = pairForPhysicalPoint(pairs, QPoint(phys.right(), c.y()));
	ScreenPair pt = pairForPhysicalPoint(pairs, QPoint(c.x(), phys.top()));
	ScreenPair pb = pairForPhysicalPoint(pairs, QPoint(c.x(), phys.bottom()));

	if (!pl.valid)
		pl = pr;
	if (!pr.valid)
		pr = pl;
	if (!pt.valid)
		pt = pb;
	if (!pb.valid)
		pb = pt;
	if (!pl.valid || !pt.valid)
		return phys;

	auto unmapX = [](const ScreenPair &p, qint32 px) -> qint32 {
		return p.screen->geometry().x() + qRound((px - p.mon.phys.x()) / p.screen->devicePixelRatio());
	};
	auto unmapY = [](const ScreenPair &p, qint32 py) -> qint32 {
		return p.screen->geometry().y() + qRound((py - p.mon.phys.y()) / p.screen->devicePixelRatio());
	};

	const qint32 x1 = unmapX(pl, phys.left());
	const qint32 x2 = unmapX(pr, phys.right() + 1);
	const qint32 y1 = unmapY(pt, phys.top());
	const qint32 y2 = unmapY(pb, phys.bottom() + 1);

	return QRect(QPoint(x1, y1), QPoint(x2 - 1, y2 - 1)).normalized();
}

/* ------------------------------------------------------------------------- */
/* The overlay widget                                                        */
/* ------------------------------------------------------------------------- */

enum Handle {
	H_None = 0,
	H_TopLeft,
	H_Top,
	H_TopRight,
	H_Right,
	H_BottomRight,
	H_Bottom,
	H_BottomLeft,
	H_Left,
};

/* Mode_PendingNew: left button pressed outside the selection. The current
 * selection is kept until the pointer actually moves, so that a double-click
 * outside it can still confirm (Qt sends Press/Release/DoubleClick) while a
 * plain drag starts a fresh region. */
enum Mode { Mode_Idle = 0, Mode_PendingNew, Mode_New, Mode_Move, Mode_Resize };

class RegionOverlay : public QWidget {
	Q_OBJECT

public:
	explicit RegionOverlay(const ScreenPairs &pairs, QWidget *parent = nullptr)
		: QWidget(parent),
		  pairs(pairs)
	{
		setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
			       Qt::Tool);
		setAttribute(Qt::WA_TranslucentBackground);
		setAttribute(Qt::WA_NoSystemBackground);
		setMouseTracking(true);
		setFocusPolicy(Qt::StrongFocus);
		setCursor(Qt::CrossCursor);

		QRect united;
		for (const ScreenPair &p : pairs) {
			if (!p.valid)
				continue;
			united = united.isNull() ? p.screen->geometry()
						 : united.united(p.screen->geometry());
		}
		if (united.isNull()) {
			QScreen *s = QGuiApplication::primaryScreen();
			united = s ? s->virtualGeometry() : QRect(0, 0, 1920, 1080);
		}
		virtualGeometry = united;
	}

	void start()
	{
		setGeometry(virtualGeometry);
		show();
		raise();
		activateWindow();
		setFocus(Qt::OtherFocusReason);

		blog(LOG_INFO,
		     LOG_PREFIX "overlay shown: virtual=(%d,%d %dx%d) hasSel=%d sel=(%d,%d %dx%d)",
		     virtualGeometry.x(), virtualGeometry.y(), virtualGeometry.width(),
		     virtualGeometry.height(), (int)hasSel, selRect.x(), selRect.y(), selRect.width(),
		     selRect.height());
	}

	void setInitialRect(const QRect &logical)
	{
		selRect = logical.normalized().intersected(virtualGeometry);
		hasSel = selRect.width() > 2 && selRect.height() > 2;
		initialSel = selRect;
		hasInitial = true;

		blog(LOG_INFO, LOG_PREFIX "overlay preset: logical=(%d,%d %dx%d) -> sel=(%d,%d %dx%d)",
		     logical.x(), logical.y(), logical.width(), logical.height(), selRect.x(),
		     selRect.y(), selRect.width(), selRect.height());
	}

	bool accepted() const { return isAccepted; }
	QRect resultRect() const { return selRect; }

	/* The selection this overlay was opened with, if any. Used to detect
	 * "confirmed without touching anything", which must return the caller's
	 * original physical rectangle untouched instead of a value that hopped
	 * through logical coordinates and lost a pixel to rounding. */
	bool hasInitialSelection() const { return hasInitial; }
	QRect initialSelection() const { return initialSel; }

signals:
	void finished();

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		const QPoint origin = virtualGeometry.topLeft();
		const QRect localRect = hasSel ? selRect.translated(-origin) : QRect();

		/* Dim the entire desktop */
		p.fillRect(QWidget::rect(), kMask);

		if (localRect.isValid()) {
			/* Make the selection see-through.
			 *
			 * IMPORTANT: the hole must never end up at alpha == 0. On
			 * Windows a layered window (which is what
			 * Qt::WA_TranslucentBackground creates) is hit-tested
			 * through its alpha channel, so fully transparent pixels
			 * are treated as "no window here" and mouse events fall
			 * through to whatever is behind - the selection could then
			 * never be dragged, moved or double-clicked, while the
			 * dimmed area around it kept working. An alpha of 1 is
			 * invisible to the eye but keeps the whole overlay
			 * clickable. (CompositionMode_Source replaces the pixels
			 * outright, so no Clear pass is needed.) */
			p.setCompositionMode(QPainter::CompositionMode_Source);
			p.fillRect(localRect, QColor(0, 0, 0, 1));

			/* 2px green border, drawn just inside the selection */
			QPen pen(kGreen, 2);
			pen.setJoinStyle(Qt::MiterJoin);
			p.setPen(pen);
			p.setBrush(Qt::NoBrush);
			p.drawRect(localRect.adjusted(1, 1, -1, -1));

			/* 8 resize handles */
			p.setPen(QPen(kGreen, 1));
			p.setBrush(QColor(255, 255, 255, 230));
			const QList<QRect> handles = handleRects(localRect);
			for (const QRect &h : handles)
				p.drawRect(h);
		}

		if (localRect.isValid())
			drawLabel(p, localRect);
		else
			drawEmptyHint(p);
	}

	void mousePressEvent(QMouseEvent *e) override
	{
		const QPoint localPos = e->pos();
		const QPoint globalPos = localPos + virtualGeometry.topLeft();

		blog(LOG_INFO, LOG_PREFIX "overlay: press btn=%d global=(%d,%d) hasSel=%d handle=%d mode=%d",
		     (int)e->button(), globalPos.x(), globalPos.y(), (int)hasSel, (int)handleAt(localPos),
		     mode);

		/* Right button cancels, from anywhere on screen. */
		if (e->button() == Qt::RightButton) {
			blog(LOG_INFO, LOG_PREFIX "overlay: cancel (right click)");
			isAccepted = false;
			e->accept();
			emit finished();
			return;
		}

		if (e->button() != Qt::LeftButton)
			return;

		const Handle h = handleAt(localPos);

		if (h != H_None && hasSel) {
			mode = Mode_Resize;
			activeHandle = h;
		} else if (hasSel && selRect.contains(globalPos)) {
			mode = Mode_Move;
			dragOffset = globalPos - selRect.topLeft();
		} else {
			/* Outside the selection: remember the anchor but DO NOT drop
			 * the current selection yet. A double-click here has to be
			 * able to confirm it, and Qt delivers that as
			 * Press/Release/DoubleClick - clearing on the first press
			 * would leave nothing to confirm. The new region starts on
			 * the first actual movement instead. */
			mode = Mode_PendingNew;
			dragAnchor = globalPos;
		}
		update();
	}

	void mouseMoveEvent(QMouseEvent *e) override
	{
		const QPoint localPos = e->pos();
		const QPoint globalPos = localPos + virtualGeometry.topLeft();

		switch (mode) {
		case Mode_PendingNew:
			/* First real movement outside the selection: start a new one. */
			mode = Mode_New;
			selRect = QRect(dragAnchor, globalPos).normalized().intersected(virtualGeometry);
			hasSel = selRect.width() > 2 && selRect.height() > 2;
			break;
		case Mode_New: {
			selRect = QRect(dragAnchor, globalPos).normalized();
			selRect = selRect.intersected(virtualGeometry);
			hasSel = selRect.width() > 2 && selRect.height() > 2;
			break;
		}
		case Mode_Move: {
			QPoint tl = globalPos - dragOffset;
			tl.setX(qBound(virtualGeometry.left(), tl.x(),
				       virtualGeometry.right() - selRect.width() + 1));
			tl.setY(qBound(virtualGeometry.top(), tl.y(),
				       virtualGeometry.bottom() - selRect.height() + 1));
			selRect.moveTo(tl);
			break;
		}
		case Mode_Resize:
			applyResize(globalPos);
			break;
		case Mode_Idle:
		default:
			updateCursor(localPos);
			return;
		}
		update();
	}

	void mouseReleaseEvent(QMouseEvent *e) override
	{
		if (e->button() != Qt::LeftButton)
			return;

		if (mode == Mode_New && !(selRect.width() > 2 && selRect.height() > 2)) {
			/* tiny click-drag: discard */
			selRect = QRect();
			hasSel = false;
		}
		mode = Mode_Idle;
		activeHandle = H_None;
		update();
	}

	/* Left double-click confirms, from anywhere on screen. */
	void mouseDoubleClickEvent(QMouseEvent *e) override
	{
		blog(LOG_INFO, LOG_PREFIX "overlay: double-click btn=%d hasSel=%d mode=%d", (int)e->button(),
		     (int)hasSel, mode);

		if (e->button() != Qt::LeftButton)
			return;

		/* Mode_PendingNew means the press outside the selection did not
		 * turn into a drag, so the previous selection is still intact. */
		if (mode == Mode_PendingNew)
			mode = Mode_Idle;

		if (hasSel) {
			confirm();
			return;
		}

		/* Nothing to confirm (the "Reselect" path starts empty). Ignoring
		 * the click would leave the user stranded in front of a dim screen
		 * with no visible way out, so treat it as "never mind" and close. */
		blog(LOG_INFO, LOG_PREFIX "overlay: cancel (double-click, nothing selected)");
		isAccepted = false;
		e->accept();
		emit finished();
	}

	void keyPressEvent(QKeyEvent *e) override
	{
		/* Esc also cancels. It is not advertised (the right mouse button is
		 * the documented way out) but it guarantees the user can never get
		 * stuck behind the full-screen overlay. */
		if (e->key() == Qt::Key_Escape) {
			blog(LOG_INFO, LOG_PREFIX "overlay: cancel (Esc)");
			isAccepted = false;
			e->accept();
			emit finished();
			return;
		}

		/* Arrow keys nudge the selection; confirm is the left
		 * double-click. */
		switch (e->key()) {
		case Qt::Key_Left:
		case Qt::Key_Right:
		case Qt::Key_Up:
		case Qt::Key_Down: {
			if (!hasSel)
				break;
			const int step = (e->modifiers() & Qt::ShiftModifier) ? 16 : 1;
			QPoint d(0, 0);
			switch (e->key()) {
			case Qt::Key_Left:
				d.setX(-step);
				break;
			case Qt::Key_Right:
				d.setX(step);
				break;
			case Qt::Key_Up:
				d.setY(-step);
				break;
			case Qt::Key_Down:
				d.setY(step);
				break;
			default:
				break;
			}
			selRect.translate(d);
			selRect = selRect.intersected(virtualGeometry);
			e->accept();
			update();
			return;
		}
		default:
			break;
		}
		QWidget::keyPressEvent(e);
	}

private:
	Handle handleAt(const QPoint &localPos) const
	{
		if (!hasSel)
			return H_None;
		const QRect localRect = selRect.translated(-virtualGeometry.topLeft());
		if (!localRect.adjusted(-kHitMargin, -kHitMargin, kHitMargin, kHitMargin)
			     .contains(localPos))
			return H_None;

		const QList<QRect> handles = handleRects(localRect);
		for (int i = 0; i < handles.size(); ++i) {
			if (handles[i].contains(localPos))
				return (Handle)(H_TopLeft + i);
		}
		return H_None;
	}

	QList<QRect> handleRects(const QRect &r) const
	{
		const QRect bounds = QWidget::rect();
		const int hs = kHandleSize;
		const int half = hs / 2;
		const int cx = r.center().x();
		const int cy = r.center().y();

		const QPoint pts[8] = {r.topLeft(),
				       QPoint(cx, r.top()),
				       r.topRight(),
				       QPoint(r.right(), cy),
				       r.bottomRight(),
				       QPoint(cx, r.bottom()),
				       r.bottomLeft(),
				       QPoint(r.left(), cy)};

		QList<QRect> out;
		out.reserve(8);
		for (const QPoint &pt : pts) {
			/* Keep every handle fully inside the widget. With a selection
			 * that reaches a screen edge (the "full monitor" preset makes
			 * it reach all four) a handle centred on the border would be
			 * half off-screen and very hard to grab, so pull it inside. */
			const int hx = qBound(bounds.left() + half, pt.x(), bounds.right() - half);
			const int hy = qBound(bounds.top() + half, pt.y(), bounds.bottom() - half);
			out.append(QRect(hx - half, hy - half, hs, hs));
		}
		return out;
	}

	void applyResize(const QPoint &globalPos)
	{
		int l = selRect.left();
		int t = selRect.top();
		int r = selRect.right();
		int b = selRect.bottom();
		const int MIN = kMinSizeLogical;

		switch (activeHandle) {
		case H_TopLeft:
			l = qMin(globalPos.x(), r - MIN);
			t = qMin(globalPos.y(), b - MIN);
			break;
		case H_Top:
			t = qMin(globalPos.y(), b - MIN);
			break;
		case H_TopRight:
			r = qMax(globalPos.x(), l + MIN);
			t = qMin(globalPos.y(), b - MIN);
			break;
		case H_Right:
			r = qMax(globalPos.x(), l + MIN);
			break;
		case H_BottomRight:
			r = qMax(globalPos.x(), l + MIN);
			b = qMax(globalPos.y(), t + MIN);
			break;
		case H_Bottom:
			b = qMax(globalPos.y(), t + MIN);
			break;
		case H_BottomLeft:
			l = qMin(globalPos.x(), r - MIN);
			b = qMax(globalPos.y(), t + MIN);
			break;
		case H_Left:
			l = qMin(globalPos.x(), r - MIN);
			break;
		default:
			return;
		}

		l = qMax(l, virtualGeometry.left());
		t = qMax(t, virtualGeometry.top());
		r = qMin(r, virtualGeometry.right());
		b = qMin(b, virtualGeometry.bottom());

		selRect = QRect(QPoint(l, t), QPoint(r, b));
		hasSel = selRect.width() > 2 && selRect.height() > 2;
	}

	void updateCursor(const QPoint &localPos)
	{
		const Handle h = handleAt(localPos);
		setCursor(h == H_None ? Qt::CrossCursor : cursorForHandle(h));
	}

	static QCursor cursorForHandle(Handle h)
	{
		switch (h) {
		case H_TopLeft:
		case H_BottomRight:
			return Qt::SizeFDiagCursor;
		case H_TopRight:
		case H_BottomLeft:
			return Qt::SizeBDiagCursor;
		case H_Top:
		case H_Bottom:
			return Qt::SizeVerCursor;
		case H_Left:
		case H_Right:
			return Qt::SizeHorCursor;
		default:
			return Qt::CrossCursor;
		}
	}

	void confirm()
	{
		if (hasSel) {
			blog(LOG_INFO, LOG_PREFIX "overlay: confirm (left double-click)");
			isAccepted = true;
			emit finished();
		}
	}

	void drawLabel(QPainter &p, const QRect &localRect)
	{
		if (!localRect.isValid())
			return;

		/* Display the region in OBS capture coordinates (physical px).
		 * For a multi-monitor selection show how many monitors it
		 * covers, which is what the capture side will actually do. */
		const QRect phys = logicalSpanToPhysical(selRect, pairs);

		int monitors = 0;
		for (const ScreenPair &sp : pairs)
			if (sp.valid && sp.mon.phys.intersects(phys))
				monitors++;

		const QString line1 = QStringLiteral("X: %1  Y: %2  W: %3  H: %4  (px)")
					      .arg(phys.x())
					      .arg(phys.y())
					      .arg(phys.width())
					      .arg(phys.height());
		QString line2 = QString::fromUtf8(obs_module_text("SelectorHint"));
		if (monitors > 1)
			line2 = QStringLiteral("%1 monitor(s)  |  %2")
					.arg(monitors)
					.arg(line2);

		QFont f = p.font();
		f.setPointSize(10);
		p.setFont(f);
		const QFontMetrics fm(p.font());

		const int w = qMax(fm.horizontalAdvance(line1), fm.horizontalAdvance(line2)) + 16;
		const int h = fm.height() * 2 + 12;

		QRect box(QPoint(localRect.left(), localRect.bottom() + 8), QSize(w, h));
		if (box.bottom() > QWidget::rect().bottom())
			box.moveBottom(localRect.top() - 8);
		box.moveLeft(qBound(QWidget::rect().left() + 4, box.left(),
				    QWidget::rect().right() - box.width() - 4));

		p.setCompositionMode(QPainter::CompositionMode_Source);
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0, 0, 0, 190));
		p.drawRoundedRect(box, 4, 4);

		p.setPen(kGreen);
		p.drawText(QRect(box.left() + 8, box.top() + 4, box.width() - 16, fm.height()),
			   Qt::AlignLeft | Qt::AlignVCenter, line1);
		p.setPen(QColor(255, 255, 255, 220));
		p.drawText(QRect(box.left() + 8, box.bottom() - 4 - fm.height(), box.width() - 16,
				 fm.height()),
			   Qt::AlignLeft | Qt::AlignVCenter, line2);
	}

	/* Shown while there is no selection yet - i.e. right after "Reselect",
	 * which deliberately starts from an empty canvas so a brand new region
	 * can be drawn. Bare that state is just a dim veil with no green
	 * anywhere, which reads as "the selector never opened" and leaves the
	 * user clicking at nothing, so spell out what to do. */
	void drawEmptyHint(QPainter &p)
	{
		QFont f = p.font();
		f.setPointSize(11);
		p.setFont(f);
		const QFontMetrics fm(p.font());

		const QString title = QString::fromUtf8(obs_module_text("SelectorEmptyTitle"));
		const QString hint = QString::fromUtf8(obs_module_text("SelectorEmptyHint"));

		const int w = qMax(fm.horizontalAdvance(title), fm.horizontalAdvance(hint)) + 48;
		const int h = fm.height() * 2 + 34;
		QRect box(QPoint((QWidget::width() - w) / 2, (QWidget::height() - h) / 2), QSize(w, h));

		p.setCompositionMode(QPainter::CompositionMode_Source);
		p.setPen(QPen(kGreen, 2));
		p.setBrush(QColor(0, 0, 0, 205));
		p.drawRoundedRect(box, 6, 6);

		p.setPen(kGreen);
		p.drawText(QRect(box.left(), box.top() + 8, box.width(), fm.height()),
			   Qt::AlignHCenter | Qt::AlignVCenter, title);
		p.setPen(QColor(255, 255, 255, 225));
		p.drawText(QRect(box.left(), box.bottom() - 8 - fm.height(), box.width(), fm.height()),
			   Qt::AlignHCenter | Qt::AlignVCenter, hint);
	}

	ScreenPairs pairs;
	QRect virtualGeometry;
	QRect selRect;    /* selection in global logical coordinates */
	QRect initialSel; /* the selection we were opened with, if any */
	bool hasSel = false;
	bool hasInitial = false;
	bool isAccepted = false;
	int mode = Mode_Idle;
	Handle activeHandle = H_None;
	QPoint dragOffset;
	QPoint dragAnchor;
};

/* ------------------------------------------------------------------------- */
/* Diagnostic: native mouse-message spy                                      */
/* ------------------------------------------------------------------------- */

/* Logs every mouse message the Windows event dispatcher hands to this thread,
 * together with the target HWND, so that "the click never reaches OBS at all"
 * can be told apart from "Qt receives it and drops it".
 *
 * Off by default - it is noisy and only useful when the selector stops
 * reacting. Start OBS with OBS_REGION_CAPTURE_DEBUG_INPUT=1 to enable it.
 * (This is what pinned down the modal-window blocking bug in 0.1.0: the
 * mouse messages arrived, Qt dropped them, and the reason was an
 * application-modal settings dialog.) */
static bool native_input_spy_enabled()
{
	static const bool on = !qEnvironmentVariableIsEmpty("OBS_REGION_CAPTURE_DEBUG_INPUT");
	return on;
}

class NativeMouseSpy : public QAbstractNativeEventFilter {
public:
	bool nativeEventFilter(const QByteArray &, void *message, qintptr *) override
	{
		if (!native_input_spy_enabled())
			return false;

		MSG *m = static_cast<MSG *>(message);

		switch (m->message) {
		case WM_LBUTTONDOWN:
		case WM_LBUTTONUP:
		case WM_LBUTTONDBLCLK:
		case WM_RBUTTONDOWN:
		case WM_RBUTTONUP:
		case WM_MOUSEACTIVATE:
		case WM_NCHITTEST:
			blog(LOG_INFO, LOG_PREFIX "native msg=%#x hwnd=%p", (unsigned)m->message,
			     (void *)m->hwnd);
			break;
		case WM_MOUSEMOVE:
			if (move_count++ % 64 == 0)
				blog(LOG_INFO, LOG_PREFIX "native msg=%#x hwnd=%p (move #%u)",
				     (unsigned)m->message, (void *)m->hwnd, move_count);
			break;
		default:
			break;
		}
		return false;
	}

private:
	unsigned move_count = 0;
};

} /* namespace */

/* ------------------------------------------------------------------------- */
/* C bridge                                                                  */
/* ------------------------------------------------------------------------- */

bool region_capture_show_selector(struct region_capture *rc, bool keep_current)
{
	static bool selector_open = false;

	if (!rc)
		return false;

	if (selector_open) {
		blog(LOG_WARNING, LOG_PREFIX "selector is already open");
		return false;
	}

	const ScreenPairs pairs = buildScreenPairs();
	if (pairs.empty()) {
		blog(LOG_ERROR, LOG_PREFIX "no monitors detected");
		return false;
	}

	/* A modal window anywhere in the process makes Qt block the overlay's
	 * input: the mouse messages still arrive at the native window but Qt
	 * drops them before mousePressEvent, so the green frame looks dead.
	 * Flag it loudly instead of silently misbehaving. */
	for (QWidget *w : QApplication::topLevelWidgets()) {
		if (w->windowModality() != Qt::NonModal)
			blog(LOG_WARNING, LOG_PREFIX "modal window blocks the overlay: '%s' (%s)",
			     qUtf8Printable(w->windowTitle()), w->metaObject()->className());
	}

	selector_open = true;
	rc->selecting = true; /* pause capture while the green frame is up */
	blog(LOG_INFO, LOG_PREFIX "region selector opened (capture paused)");

	/* The caller's current region, kept verbatim: on a display scaling of
	 * e.g. 150% a physical pixel does not survive a round trip through
	 * logical coordinates (100 px -> 66.67 -> 67 -> 100.5 -> 101), so a
	 * confirm that changed nothing would silently nudge the region. */
	const bool have_orig = rc->width >= REGION_MIN_SIZE && rc->height >= REGION_MIN_SIZE;
	const QRect orig(rc->x, rc->y, (int)rc->width, (int)rc->height);

	bool accepted = false;
	QRect phys;
	{
		NativeMouseSpy spy;
		if (QCoreApplication::instance())
			QCoreApplication::instance()->installNativeEventFilter(&spy);

		RegionOverlay overlay(pairs);

		/* "选择区域" preselects the saved region so it can be adjusted.
		 * A selection covering the whole monitor is fine now: the handles
		 * are drawn inside the widget (see handleRects) and a double-click
		 * confirms from anywhere, so the full-screen preset stays both
		 * visible and adjustable. */
		if (keep_current && have_orig)
			overlay.setInitialRect(physicalSpanToLogical(orig, pairs));

		QEventLoop loop;
		QObject::connect(&overlay, &RegionOverlay::finished, &loop, &QEventLoop::quit);
		overlay.start();
		loop.exec();

		if (QCoreApplication::instance())
			QCoreApplication::instance()->removeNativeEventFilter(&spy);

		accepted = overlay.accepted();
		const QRect logical = overlay.resultRect();
		/* `overlay` is destroyed at the end of this scope: the green
		 * frame is guaranteed to be gone before capture resumes. */

		if (accepted) {
			phys = logicalSpanToPhysical(logical, pairs);

			/* Untouched preset -> hand back exactly what came in. */
			if (have_orig && overlay.hasInitialSelection() &&
			    logical == overlay.initialSelection())
				phys = orig;

			blog(LOG_INFO, LOG_PREFIX "region confirmed: physical=(%d,%d %dx%d)",
			     phys.x(), phys.y(), phys.width(), phys.height());
		}
	}

	/* The overlay is gone by now. Resume capture and close the "selector
	 * open" latch BEFORE applying, so the first frame after the confirm is
	 * already drawn with the new region while nothing is paused. */
	rc->selecting = false;
	selector_open = false;

	if (!accepted) {
		blog(LOG_INFO, LOG_PREFIX "selection cancelled (capture resumed)");
		return false;
	}

	/* Applied only once the green frame has really been destroyed.
	 *
	 * Applying resizes the canvas (obs_frontend_reset_video ->
	 * OBSBasic::ResizePreview -> preview re-fit) and re-normalises the
	 * scene item against the new canvas size. Running that while a
	 * fullscreen topmost overlay still covers the preview leaves the
	 * visible re-fit for later - which is exactly why the canvas appeared
	 * to refresh only when the settings dialog was closed. */
	region_capture_apply_selection(rc, phys.x(), phys.y(), (uint32_t)phys.width(),
				       (uint32_t)phys.height());
	return true;
}

#include "region-selector.moc"

/* clang-format on */
