// Qt side of Companion Surface. eMotion LV1 is a Qt 6.2 application and loads this driver
// into its own process, so the driver can use the same Qt to:
//   - put the Companion tile image on its entry in the Controls panel (eMotion only knows
//     its own images and shows a generic "Control" tile for third-party drivers);
//   - open a settings window from the gear button (WMSD_ShowConfigWindow).
// Everything here runs on eMotion's GUI thread (posted with QMetaObject::invokeMethod).

// Qt 6.2 headers use stdext::make_checked_array_iterator, which newer MSVC no longer has.
#include <cstddef>
namespace stdext {
template <class Ptr> inline Ptr make_checked_array_iterator(Ptr p, std::size_t, std::size_t = 0)
{
	return p;
}
template <class Ptr> inline Ptr make_unchecked_array_iterator(Ptr p)
{
	return p;
}
} // namespace stdext

#include <QtCore/QCoreApplication>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtGui/QPixmap>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkInterface>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QVBoxLayout>

#include <QtCore/QMetaMethod>
#include <QtCore/QMetaType>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QMap>
#include <QtCore/QMutex>
#include <QtCore/QFileInfo>
#include <QtCore/QUrl>
#include <QtGui/QDesktopServices>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtGui/QScreen>
#include <QtGui/QWindow>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QMessageBox>
#include <QtCore/QCryptographicHash>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QProcess>
#include <functional>

#ifdef _WIN32
#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#else
#include <QtGui/QGuiApplication>
#include <CoreGraphics/CoreGraphics.h>
// companion_surface_mac.mm: eMotion's Metal mixer view, captures of it, the view tree.
QWidget *csMacGlHost(QWidget *mainWnd, bool mixerOnly, bool allowHidden);
QImage csMacGrab(QWidget *window, const QRect &area, double &dpr);
QString csMacViewTree(QWidget *mainWnd);
unsigned csMacKeys(bool appKit);
void csMacPassive(QWidget *w, bool hideWhenInactive);
#endif
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "res/knob_tpl.h"
#include "res/tile_png.h"

extern "C" {
void cs_reply(unsigned client, const char *line);
void cs_thread_low(int background);
void cs_session_changed(const char *name);
void cs_broadcast(const char *line);
const char *cs_version(void);
int cs_port(void);
const char *cs_password(void);
int cs_debug(void);
int cs_listening(void);
const char *cs_ini_path(void);
int cs_clients(char *out, int cap);
int cs_apply_config(int port, const char *password, int debug);
void cs_log(const char *msg);
int cs_layout_strips(int *tt, int *track, int max, int *aux, int view);
int cs_ini_get(const char *section, const char *key, const char *def, char *out, int cap);
int cs_ini_set(const char *section, const char *key, const char *value);
void cs_set_keys(unsigned keys); // Mac only
void cs_pan_request(const int *tt, const int *track, int n, int aux);
int cs_pan_get(int tt, int track, int aux, double *width, double *rot, double *arcL, double *arcR, int *chans);
}
#include <cmath>

namespace {

const char *const kSurfaceName = "Companion Surface";
const char *const kOverlayName = "cs_tile_overlay";

QPointer<QTimer> g_tileTimer;
QPointer<QDialog> g_dialog;
bool g_dumped = false;

void logf(const QString &s)
{
	cs_log(s.toUtf8().constData());
}

/** Run on eMotion's GUI thread; blocking when asked (never from the GUI thread itself). */
template <typename F> void onGuiThread(F fn, bool wait = false)
{
	QCoreApplication *app = QCoreApplication::instance();
	if (!app)
		return;
	if (QThread::currentThread() == app->thread())
		fn();
	else
		QMetaObject::invokeMethod(app, fn, wait ? Qt::BlockingQueuedConnection : Qt::QueuedConnection);
}

void dumpTree(QWidget *w, int depth)
{
	if (depth > 6)
		return;
	QString line = QString(depth * 2, ' ') + w->metaObject()->className() + " '" + w->objectName() + "' " +
		       QString("%1,%2 %3x%4").arg(w->x()).arg(w->y()).arg(w->width()).arg(w->height());
	if (auto *l = qobject_cast<QLabel *>(w)) {
		line += " text='" + l->text().left(40) + "'";
		if (!l->pixmap().isNull())
			line += QString(" pixmap %1x%2").arg(l->pixmap().width()).arg(l->pixmap().height());
	}
	if (!w->styleSheet().isEmpty())
		line += " css='" + w->styleSheet().simplified().left(160) + "'";
	logf("QT " + line);
	for (QObject *o : w->children())
		if (auto *c = qobject_cast<QWidget *>(o))
			dumpTree(c, depth + 1);
}

/** "Companion Surface" and eMotion's shortened "CompnnSrfc" share their consonants. */
QString skeleton(const QString &name)
{
	QString out;
	for (QChar c : name.toLower())
		if (c.isLetterOrNumber() && !QString("aeiou").contains(c))
			out += c;
	return out;
}

QString deviceName(QWidget *tile)
{
	QWidget *name = tile->findChild<QWidget *>("m_pDevice_Name");
	if (!name)
		return QString();
	for (const char *prop : {"text", "plainText"}) {
		const QString t = name->property(prop).toString();
		if (!t.isEmpty())
			return t;
	}
	return QString();
}

/** The image frame of our entry in the Controls column (WCDeviceControl_Simple tiles). */
QWidget *findOurImageFrame()
{
	static const QString ours = skeleton(kSurfaceName);
	for (QWidget *w : QApplication::allWidgets()) {
		if (qstrcmp(w->metaObject()->className(), "WCDeviceControl_Simple") != 0)
			continue;
		if (skeleton(deviceName(w)) != ours)
			continue;
		if (!g_dumped) {
			g_dumped = true;
			logf("QT our tile: " + w->objectName() + " '" + deviceName(w) + "'");
		}
		return w->findChild<QWidget *>("m_pDeviceImageFrame");
	}
	return nullptr;
}

/** Cover the generic tile image with ours. Mouse events pass through, so a double click
 *  still reaches eMotion's frame. Overlays left on a tile that is no longer ours go away. */
void patchTile()
{
	QWidget *frame = findOurImageFrame();
	for (QWidget *w : QApplication::allWidgets())
		if (w->objectName() == kOverlayName && w->parentWidget() != frame)
			w->deleteLater();
	if (!frame)
		return;
	auto *overlay = frame->findChild<QLabel *>(kOverlayName, Qt::FindDirectChildrenOnly);
	if (!overlay) {
		overlay = new QLabel(frame);
		overlay->setObjectName(kOverlayName);
		overlay->setAttribute(Qt::WA_TransparentForMouseEvents);
		overlay->setStyleSheet("background: transparent; border: none;");
		logf(QString("QT tile image placed (%1x%2)").arg(frame->width()).arg(frame->height()));
	}
	if (overlay->geometry() != frame->rect() || overlay->pixmap().isNull()) {
		QPixmap src;
		src.loadFromData(kTilePng, sizeof kTilePng, "PNG");
		const qreal dpr = frame->devicePixelRatioF();
		QPixmap scaled = src.scaled(frame->size() * dpr, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
		scaled.setDevicePixelRatio(dpr);
		overlay->setGeometry(frame->rect());
		overlay->setPixmap(scaled);
	}
	overlay->raise();
	overlay->show();
}

QString addressList()
{
	QStringList out;
	for (const QNetworkInterface &nic : QNetworkInterface::allInterfaces()) {
		if (!(nic.flags() & QNetworkInterface::IsUp) || (nic.flags() & QNetworkInterface::IsLoopBack))
			continue;
		// WSL / Hyper-V / VM adapters cannot be reached from Companion's computer.
		if (nic.humanReadableName().contains(QRegularExpression("vEthernet|WSL|Hyper-V|VirtualBox|VMware|docker", QRegularExpression::CaseInsensitiveOption)))
			continue;
		for (const QNetworkAddressEntry &e : nic.addressEntries())
			if (e.ip().protocol() == QAbstractSocket::IPv4Protocol)
				out << e.ip().toString() + "   (" + nic.humanReadableName() + ")";
	}
	return out.isEmpty() ? QString("none") : out.join("\n");
}

// ── Lock screen image ─────────────────────────────────────────────────────────────────
// While eMotion is locked an image covers the mixer area (the widget holding the Waves
// OpenGL mixer view; the top bar with the lock button stays visible). It is a separate
// window owned by eMotion's main window, never a child of eMotion's widgets: eMotion takes
// the first child window of that area for its own OpenGL view (a child there crashed it on
// unlock). Mouse clicks pass through it. The image comes from
// a folder, by session name: "<session>.png", else the most specific pattern where % stands
// for any text ("Tour_%.png"), else "default.png". Settings: ini [lock] enabled / folder / fit.

QList<QObject *> objectsOf(const QByteArray &cls);

const char *const kLockOverlayName = "cs_lock_overlay";
bool g_locked = false;
QString g_sessionName; // from currentSessionNameChanged; the window title until then
QPointer<QWidget> g_lockOverlay;
QPointer<QWidget> g_lockHost; // the mixer area the overlay covers
QPointer<QObject> g_lockFilter;
QPointer<QTimer> g_lockPreview;

#ifdef _WIN32
std::wstring iniPathW()
{
	return QString::fromLocal8Bit(cs_ini_path()).toStdWString();
}

QString iniGet(const wchar_t *section, const wchar_t *key, const QString &def)
{
	wchar_t buf[2048];
	GetPrivateProfileStringW(section, key, def.toStdWString().c_str(), buf, 2048, iniPathW().c_str());
	return QString::fromWCharArray(buf);
}

bool iniSet(const wchar_t *section, const wchar_t *key, const QString &value)
{
	return WritePrivateProfileStringW(section, key, value.toStdWString().c_str(), iniPathW().c_str()) != 0;
}

QString defaultLockFolder()
{
	return QDir::toNativeSeparators(QString::fromLocal8Bit(qgetenv("ProgramData")) + "/Companion Surface/Lock Images");
}
#else
QString iniGet(const wchar_t *section, const wchar_t *key, const QString &def)
{
	char buf[2048];
	cs_ini_get(QString::fromWCharArray(section).toUtf8().constData(), QString::fromWCharArray(key).toUtf8().constData(),
		   def.toUtf8().constData(), buf, sizeof buf);
	return QString::fromUtf8(buf);
}

bool iniSet(const wchar_t *section, const wchar_t *key, const QString &value)
{
	return cs_ini_set(QString::fromWCharArray(section).toUtf8().constData(), QString::fromWCharArray(key).toUtf8().constData(),
			  value.toUtf8().constData()) != 0;
}

QString defaultLockFolder()
{
	return "/Users/Shared/Companion Surface/Lock Images";
}
#endif

bool lockEnabled()
{
	return iniGet(L"lock", L"enabled", "1") != "0";
}

QString lockFolder()
{
	const QString f = iniGet(L"lock", L"folder", "").trimmed();
	return f.isEmpty() ? defaultLockFolder() : f;
}

QString lockFit()
{
	return iniGet(L"lock", L"fit", "fit");
}

QString titleSessionName();
QString g_titleAtSignal; // the window title when currentSessionNameChanged came: a later title change wins over it

/** The session's name: the signal's, unless the window title changed since it came (a session restored at start shows
 *  only in the title: the signal had said "Untitled"), else the title's. */
QString sessionName()
{
	const QString t = titleSessionName();
	if (!g_sessionName.isEmpty() && (t.isEmpty() || t == g_titleAtSignal))
		return g_sessionName;
	return t.isEmpty() ? g_sessionName : t;
}

// eMotion's main window, found once: the name is read every second, and walking every widget of eMotion for it would
// cost the GUI thread each time (now: one title read and a compare)
QPointer<QWidget> g_mainWnd;

QString titleSessionName()
{
	if (!g_mainWnd)
		for (QObject *o : objectsOf("WCMixerAppMainWnd"))
			if (auto *w = qobject_cast<QWidget *>(o)) {
				g_mainWnd = w;
				break;
			}
	if (!g_mainWnd)
		return QString();
	QString t = g_mainWnd->window()->windowTitle();
	const int i = t.indexOf(" : ");
	if (i >= 0)
		t = t.mid(i + 3);
	t = t.trimmed();
	while (t.endsWith('*'))
		t.chop(1);
	return t.trimmed();
}

/** A file name pattern, % = any text, as an anchored case-insensitive expression. */
QRegularExpression lockPattern(const QString &base)
{
	QStringList parts = base.split('%');
	for (QString &part : parts)
		part = QRegularExpression::escape(part);
	return QRegularExpression("\\A" + parts.join(".*") + "\\z", QRegularExpression::CaseInsensitiveOption);
}

/** The image for a session: its exact name, else the most specific % pattern, else default. */
QString lockImageFor(const QString &folder, const QString &session)
{
	const QDir dir(folder);
	const QStringList files = dir.entryList({"*.png", "*.jpg", "*.jpeg", "*.bmp"}, QDir::Files, QDir::Name);
	QString best;
	int bestScore = -1;
	for (const QString &f : files) {
		const QString base = QFileInfo(f).completeBaseName();
		int score = -1;
		if (!session.isEmpty() && base.compare(session, Qt::CaseInsensitive) == 0)
			score = 1000000;
		else if (base.contains('%')) {
			if (!session.isEmpty() && lockPattern(base).match(session).hasMatch())
				score = 1000 + int(base.size() - base.count('%'));
		} else if (base.compare("default", Qt::CaseInsensitive) == 0)
			score = 0;
		if (score > bestScore) {
			bestScore = score;
			best = dir.filePath(f);
		}
	}
	return best;
}

class LockOverlay : public QWidget
{
public:
	QPixmap image;
	QString fit;

	LockOverlay()
		: QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus |
					   Qt::WindowTransparentForInput | Qt::NoDropShadowWindowHint)
	{
		setObjectName(kLockOverlayName);
		setAttribute(Qt::WA_ShowWithoutActivating);
		setAttribute(Qt::WA_OpaquePaintEvent);
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.fillRect(rect(), Qt::black);
		if (image.isNull())
			return;
		const Qt::AspectRatioMode mode = fit == "fill"      ? Qt::KeepAspectRatioByExpanding
						 : fit == "stretch" ? Qt::IgnoreAspectRatio
								    : Qt::KeepAspectRatio;
		QRect r(QPoint(0, 0), image.size().scaled(size(), mode));
		r.moveCenter(rect().center());
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		p.drawPixmap(r, image);
	}
};

/** Put the overlay exactly over the mixer area, in screen coordinates. */
void placeLockOverlay()
{
	if (g_lockOverlay && g_lockHost)
		g_lockOverlay->setGeometry(QRect(g_lockHost->mapToGlobal(QPoint(0, 0)), g_lockHost->size()));
}

/** Follows the mixer area and eMotion's main window when they move or resize. */
class LockGeometryFilter : public QObject
{
public:
	bool eventFilter(QObject *, QEvent *e) override
	{
		switch (e->type()) {
		case QEvent::Move:
		case QEvent::Resize:
		case QEvent::Show:
		case QEvent::WindowStateChange:
			placeLockOverlay();
			break;
		default:
			break;
		}
		return false;
	}
};

/** The widget holding eMotion's mixer view: the Qt parent of the biggest Waves OpenGL window
 *  inside eMotion's main window. Hidden ones count too (on the Setup page and while eMotion
 *  shows its lock screen the mixer view is hidden, in the same place); visible ones first. */
QWidget *lockHost()
{
	const QList<QObject *> mains = objectsOf("WCMixerAppMainWnd");
	if (mains.isEmpty())
		return nullptr;
	auto *mainWnd = qobject_cast<QWidget *>(mains.first());
	if (!mainWnd || !mainWnd->window()->internalWinId())
		return nullptr;
#ifndef _WIN32
	return csMacGlHost(mainWnd, false, true);
#else
	struct Best {
		HWND hwnd = nullptr;
		long long score = 0;
	} best;
	EnumChildWindows(
		HWND(mainWnd->window()->internalWinId()),
		[](HWND h, LPARAM lp) -> BOOL {
			auto *b = reinterpret_cast<Best *>(lp);
			wchar_t cls[256];
			if (!GetClassNameW(h, cls, 256) || !wcsstr(cls, L"Waves OpenGL Window Class"))
				return TRUE;
			RECT r;
			GetWindowRect(h, &r);
			const long long area = (long long)(r.right - r.left) * (long long)(r.bottom - r.top);
			const long long score = area + (IsWindowVisible(h) ? (1LL << 40) : 0);
			if (area > 0 && score > b->score) {
				b->score = score;
				b->hwnd = h;
			}
			return TRUE;
		},
		reinterpret_cast<LPARAM>(&best));
	for (HWND h = best.hwnd ? GetParent(best.hwnd) : nullptr; h; h = GetParent(h))
		if (QWidget *w = QWidget::find(WId(h)))
			return w;
	return nullptr;
#endif
}

void hideLockOverlay()
{
	if (g_lockOverlay)
		g_lockOverlay->hide();
}

/** Show or hide the image for the current lock state, session and settings. */
void updateLockOverlay()
{
	const bool preview = g_lockPreview && g_lockPreview->isActive();
	if (!(g_locked || preview) || !lockEnabled()) {
		hideLockOverlay();
		return;
	}
	const QString session = sessionName();
	const QString file = lockImageFor(lockFolder(), session);
	if (file.isEmpty()) {
		hideLockOverlay();
		logf("QT lock: no image for session '" + session + "' in " + lockFolder());
		return;
	}
	QWidget *host = lockHost();
	if (!host) {
		logf("QT lock: mixer area not found");
		return;
	}
	if (!g_lockFilter)
		g_lockFilter = new LockGeometryFilter();
	if (g_lockHost != host) {
		if (g_lockHost) {
			g_lockHost->removeEventFilter(g_lockFilter);
			g_lockHost->window()->removeEventFilter(g_lockFilter);
		}
		g_lockHost = host;
		host->installEventFilter(g_lockFilter);
		host->window()->installEventFilter(g_lockFilter);
	}
	if (!g_lockOverlay) {
		g_lockOverlay = new LockOverlay();
		g_lockOverlay->winId(); // creates the native window, for windowHandle()
#ifndef _WIN32
		csMacPassive(g_lockOverlay, false);
#endif
	}
	// Owned by eMotion's main window: above it, minimised with it, not above other programs.
	if (QWindow *w = g_lockOverlay->windowHandle())
		w->setTransientParent(host->window()->windowHandle());
	auto *overlay = static_cast<LockOverlay *>(g_lockOverlay.data());
	overlay->image = QPixmap(file);
	overlay->fit = lockFit();
	placeLockOverlay();
	overlay->show();
	overlay->raise();
	overlay->update();
	logf(QString("QT lock image %1 for session '%2' over %3 %4x%5 at %6,%7%8")
		     .arg(file, session, QString::fromLatin1(host->metaObject()->className()))
		     .arg(host->width())
		     .arg(host->height())
		     .arg(host->mapToGlobal(QPoint(0, 0)).x())
		     .arg(host->mapToGlobal(QPoint(0, 0)).y())
		     .arg(overlay->image.isNull() ? " (image could not be read)" : ""));
}

// eMotion takes its own lock screen away a moment after it reports the unlock: the image
// stays until that screen (its LockSurfaceFrame, found while locked) is hidden.
QPointer<QWidget> g_emotionLockFrame;
QPointer<QTimer> g_unlockWait;
QElapsedTimer g_unlockClock;

QWidget *findEmotionLockFrame()
{
	QWidget *best = nullptr;
	for (QWidget *w : QApplication::allWidgets()) {
		if (!w->isVisible() || w->objectName() == kLockOverlayName)
			continue;
		const QString id = QString::fromLatin1(w->metaObject()->className()) + " " + w->objectName();
		if (!id.contains("LockSurface", Qt::CaseInsensitive))
			continue;
		if (!best || w->width() * w->height() > best->width() * best->height())
			best = w;
	}
	return best;
}

void unlockTick()
{
	if (g_locked) {
		g_unlockWait->stop();
		return;
	}
	const bool gone = g_emotionLockFrame && !g_emotionLockFrame->isVisible();
	const qint64 limit = g_emotionLockFrame ? 3000 : 700;
	if (!gone && g_unlockClock.elapsed() < limit)
		return;
	g_unlockWait->stop();
	if (cs_debug())
		logf(QString("QT lock: image hidden %1 ms after the unlock (%2)")
			     .arg(g_unlockClock.elapsed())
			     .arg(gone ? "eMotion's lock screen went away" : "timeout"));
	updateLockOverlay();
}

void setLocked(bool locked)
{
	if (g_locked == locked)
		return;
	g_locked = locked;
	if (locked) {
		if (g_unlockWait)
			g_unlockWait->stop();
		updateLockOverlay();
		QTimer::singleShot(300, QCoreApplication::instance(), []() {
			if (!g_locked)
				return;
			g_emotionLockFrame = findEmotionLockFrame();
			if (cs_debug())
				logf(g_emotionLockFrame ? QString("QT lock: eMotion's lock screen is %1 '%2' %3x%4")
								  .arg(QString::fromLatin1(g_emotionLockFrame->metaObject()->className()),
								       g_emotionLockFrame->objectName())
								  .arg(g_emotionLockFrame->width())
								  .arg(g_emotionLockFrame->height())
							: QString("QT lock: eMotion's lock screen not found"));
		});
		return;
	}
	if (!g_lockOverlay || !g_lockOverlay->isVisible())
		return;
	if (!g_unlockWait) {
		auto *t = new QTimer(QCoreApplication::instance());
		t->setInterval(25);
		QObject::connect(t, &QTimer::timeout, t, []() { unlockTick(); });
		g_unlockWait = t;
	}
	g_unlockClock.start();
	g_unlockWait->start();
}

void previewLockImage()
{
	if (!g_lockPreview) {
		auto *t = new QTimer(QCoreApplication::instance());
		t->setSingleShot(true);
		QObject::connect(t, &QTimer::timeout, t, []() { updateLockOverlay(); });
		g_lockPreview = t;
	}
	g_lockPreview->start(5000);
	updateLockOverlay();
}

// ── Knob overlay: hold Ctrl to see every stereo strip's WIDTH on its pan knob, Ctrl+Alt for its
// ROTATE ─────────────────────────────────────────────────────────────────────────────────────
// eMotion draws the mixer view in one OpenGL window, so the knobs are found in a capture of it
// (template kKnobTpl, at the scale found last time first, else at several scales) and matched,
// left to right, to the strips of the layer eMotion says the view shows. The search runs on a
// worker thread, ahead of time when the mixer view appears or changes size, and the positions
// are kept across banks (only the strips change): a key press then only draws. An owned,
// see-through, click-through window draws over them while the keys are held.

struct KnobSpot {
	QPointF centre; // in the mixer area, logical pixels
	double scale;   // of the template (knob radius ~ 21 * scale)
};

/** Normalised cross-correlation of a zero-mean, unit-norm template over a grey image. */
QVector<float> nccMap(const QImage &img, const QVector<float> &tpl, int ts, int &mw, int &mh)
{
	const int W = img.width(), H = img.height();
	mw = W - ts + 1;
	mh = H - ts + 1;
	QVector<float> out;
	if (mw <= 0 || mh <= 0)
		return out;
	QVector<double> s1((W + 1) * (H + 1), 0.0), s2((W + 1) * (H + 1), 0.0);
	for (int y = 0; y < H; y++) {
		const uchar *row = img.constScanLine(y);
		double r1 = 0, r2 = 0;
		for (int x = 0; x < W; x++) {
			r1 += row[x];
			r2 += double(row[x]) * row[x];
			s1[(y + 1) * (W + 1) + x + 1] = s1[y * (W + 1) + x + 1] + r1;
			s2[(y + 1) * (W + 1) + x + 1] = s2[y * (W + 1) + x + 1] + r2;
		}
	}
	const double n = double(ts) * ts;
	out.resize(mw * mh);
	for (int y = 0; y < mh; y++)
		for (int x = 0; x < mw; x++) {
			double acc = 0;
			for (int ty = 0; ty < ts; ty++) {
				const uchar *row = img.constScanLine(y + ty) + x;
				const float *t = tpl.constData() + ty * ts;
				for (int tx = 0; tx < ts; tx++)
					acc += t[tx] * row[tx];
			}
			const int a = y * (W + 1) + x, b = a + ts, c = a + ts * (W + 1), d = c + ts;
			const double sum = s1[d] - s1[b] - s1[c] + s1[a];
			const double sum2 = s2[d] - s2[b] - s2[c] + s2[a];
			const double var = sum2 - sum * sum / n;
			out[y * mw + x] = var > 1.0 ? float(acc / std::sqrt(var)) : 0.f;
		}
	return out;
}

/** The knob template at a size, zero-mean and unit-norm. */
QVector<float> knobTemplate(int ts)
{
	static QImage base;
	if (base.isNull()) {
		base = QImage(kKnobTplSize, kKnobTplSize, QImage::Format_Grayscale8);
		for (int y = 0; y < kKnobTplSize; y++)
			memcpy(base.scanLine(y), kKnobTpl + y * kKnobTplSize, kKnobTplSize);
	}
	const QImage t = base.scaled(ts, ts, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
	QVector<float> v(ts * ts);
	double mean = 0;
	for (int y = 0; y < ts; y++)
		for (int x = 0; x < ts; x++)
			mean += v[y * ts + x] = t.constScanLine(y)[x];
	mean /= v.size();
	double norm = 0;
	for (float &f : v) {
		f = float(f - mean);
		norm += double(f) * f;
	}
	norm = std::sqrt(norm);
	for (float &f : v)
		f = float(f / (norm > 0 ? norm : 1));
	return v;
}

/** The best match of the template (size ts) around a point, if it scores at least thr. */
bool refineKnob(const QImage &grey, double cx, double cy, int ts, const QVector<float> &tpl, int pad, float thr, KnobSpot &out, float &score)
{
	const int x0 = qMax(0, int(cx - ts / 2.0) - pad), y0 = qMax(0, int(cy - ts / 2.0) - pad);
	const int w = qMin(grey.width() - x0, ts + 2 * pad), h = qMin(grey.height() - y0, ts + 2 * pad);
	if (w < ts || h < ts)
		return false;
	int ww, wh;
	const QVector<float> m = nccMap(grey.copy(x0, y0, w, h), tpl, ts, ww, wh);
	int bi = -1;
	for (int i = 0; i < m.size(); i++)
		if (bi < 0 || m[i] > m[bi])
			bi = i;
	if (bi < 0 || m[bi] < thr)
		return false;
	out.centre = QPointF(x0 + bi % ww + ts / 2.0, y0 + bi / ww + ts / 2.0);
	score = m[bi];
	return true;
}

/** Knobs at one template scale: candidates at a quarter of the size, each confirmed at full size. */
QVector<KnobSpot> knobsAtScale(const QImage &grey, const QImage &small, int q, double sc, double &total)
{
	const int tsq = qMax(6, int(std::lround(kKnobTplSize * sc / q)));
	int mw, mh;
	const QVector<float> m = nccMap(small, knobTemplate(tsq), tsq, mw, mh);
	QVector<int> order(m.size());
	for (int i = 0; i < m.size(); i++)
		order[i] = i;
	std::sort(order.begin(), order.end(), [&m](int x, int y) { return m[x] > m[y]; });
	QVector<QPoint> peaks;
	for (int i : order) {
		if (m[i] < 0.25f || peaks.size() >= 80)
			break;
		const QPoint pt(i % mw, i / mw);
		bool clash = false;
		for (const QPoint &o : peaks)
			clash = clash || (std::abs(o.x() - pt.x()) < tsq && std::abs(o.y() - pt.y()) < tsq);
		if (!clash)
			peaks << pt;
	}
	const int ts = int(std::lround(kKnobTplSize * sc));
	const QVector<float> tpl = knobTemplate(ts);
	QVector<KnobSpot> spots;
	total = 0;
	for (const QPoint &pk : peaks) {
		KnobSpot k{QPointF(), sc};
		float v;
		if (refineKnob(grey, pk.x() * q + ts / 2.0, pk.y() * q + ts / 2.0, ts, tpl, q + 2, 0.55f, k, v)) {
			spots << k;
			total += v;
		}
	}
	return spots;
}

/** Find the pan knobs in a grey capture of the mixer area (image pixels): the template scale
 *  with the best confirmed knobs, then each row completed by its pitch (gaps and ends, a lower
 *  threshold there: the selected strip's knob sits on a lighter background) up to `want`. */
QVector<KnobSpot> findKnobs(const QImage &grey, int want, double hint, double &scaleOut)
{
	const int q = 4;
	const QImage small = grey.scaled(grey.width() / q, grey.height() / q, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
	QVector<KnobSpot> spots;
	double bestScale = 0, bestTotal = 0;
	const auto tryScale = [&](double sc) {
		double total = 0;
		QVector<KnobSpot> found = knobsAtScale(grey, small, q, sc, total);
		if (total > bestTotal) {
			bestTotal = total;
			bestScale = sc;
			spots = found;
		}
	};
	if (hint > 0) // the scale of last time: one pass instead of eleven
		tryScale(hint);
	if (spots.size() < qMax(3, want / 2))
		for (double sc = 0.5; sc <= 2.001; sc += 0.1)
			tryScale(sc);
	scaleOut = bestScale;
	if (spots.isEmpty())
		return spots;
	const int ts = int(std::lround(kKnobTplSize * bestScale));
	const QVector<float> tpl = knobTemplate(ts);
	// rows: knobs within half a knob of the same height
	std::sort(spots.begin(), spots.end(), [](const KnobSpot &x, const KnobSpot &y) { return x.centre.y() < y.centre.y(); });
	QVector<QVector<KnobSpot>> rows;
	for (const KnobSpot &k : spots) {
		if (rows.isEmpty() || std::abs(rows.last().first().centre.y() - k.centre.y()) > ts / 2.0)
			rows.append(QVector<KnobSpot>());
		rows.last() << k;
	}
	int count = spots.size();
	for (QVector<KnobSpot> &row : rows) {
		std::sort(row.begin(), row.end(), [](const KnobSpot &x, const KnobSpot &y) { return x.centre.x() < y.centre.x(); });
		if (row.size() < 3)
			continue;
		QVector<double> gaps;
		for (int i = 1; i < row.size(); i++)
			gaps << row[i].centre.x() - row[i - 1].centre.x();
		std::sort(gaps.begin(), gaps.end());
		const double pitch = gaps[gaps.size() / 2];
		double y = 0;
		for (const KnobSpot &k : row)
			y += k.centre.y() / row.size();
		QVector<KnobSpot> filled;
		for (int i = 0; i < row.size(); i++) {
			filled << row[i];
			if (i + 1 == row.size())
				break;
			const int steps = int(std::lround((row[i + 1].centre.x() - row[i].centre.x()) / pitch));
			for (int j = 1; j < steps; j++) {
				// Between two knobs the strips are contiguous: a knob is there even when it does not
				// match well (turned far, a lit pointer), so it goes in at the pitch if not refined.
				KnobSpot k{QPointF(row[i].centre.x() + j * pitch, y), bestScale};
				float v;
				refineKnob(grey, row[i].centre.x() + j * pitch, y, ts, tpl, 4, 0.3f, k, v);
				filled << k;
				count++;
			}
		}
		for (int side = -1; side <= 1; side += 2)
			while (count < want) {
				const KnobSpot &edge = side < 0 ? filled.first() : filled.last();
				KnobSpot k{QPointF(), bestScale};
				float v;
				if (!refineKnob(grey, edge.centre.x() + side * pitch, y, ts, tpl, 4, 0.3f, k, v))
					break;
				if (side < 0)
					filled.prepend(k);
				else
					filled.append(k);
				count++;
			}
		row = filled;
	}
	spots.clear();
	for (const QVector<KnobSpot> &row : rows)
		spots += row;
	return spots;
}

class KnobOverlay : public QWidget
{
public:
	struct Item {
		QPointF centre;
		double scale; // of the knob template
		int tt, track;
	};
	QVector<Item> items;
	int mode = 0; // 1 = width (Ctrl), 2 = rotate (Ctrl+Alt)
	int aux = -1; // sends on fader: the knobs are the pans of the sends to this aux

	KnobOverlay()
		: QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus |
					   Qt::WindowTransparentForInput | Qt::NoDropShadowWindowHint)
	{
		setObjectName("cs_knob_overlay");
		setAttribute(Qt::WA_TranslucentBackground);
		setAttribute(Qt::WA_ShowWithoutActivating);
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		p.setCompositionMode(QPainter::CompositionMode_Source);
		p.fillRect(rect(), Qt::transparent);
		p.setCompositionMode(QPainter::CompositionMode_SourceOver);
		const QImage knob = knobImage();
		for (const Item &it : items) {
			double width = 0, rot = 0, arcL = 0, arcR = 0;
			int chans = 0;
			if (!cs_pan_get(it.tt, it.track, aux, &width, &rot, &arcL, &arcR, &chans) || chans < 2)
				continue; // mono strips have neither
			// eMotion's own look: the knob, its pointer on the rotation, and the L-R arc
			// around it (1.8 screen degrees per arc unit, clockwise from the top).
			const double s = it.scale;
			const QPointF c = it.centre;
			p.setPen(Qt::NoPen);
			p.setBrush(QColor(28, 28, 28));
			p.drawEllipse(c, 28.5 * s, 28.5 * s); // hides eMotion's knob and arc underneath
			p.save();
			p.translate(c);
			p.rotate(1.8 * rot);
			QPainterPath clip;
			clip.addEllipse(QPointF(0, 0), 23.0 * s, 23.0 * s);
			p.setClipPath(clip);
			p.drawImage(QRectF(-24.0 * s, -24.0 * s, 48.0 * s, 48.0 * s), knob);
			p.restore();
			const double from = qBound(-100.0, qMin(arcL, arcR), 100.0), to = qBound(-100.0, qMax(arcL, arcR), 100.0);
			const QRectF ring(c.x() - 25.5 * s, c.y() - 25.5 * s, 51.0 * s, 51.0 * s);
			p.setBrush(Qt::NoBrush);
			p.setPen(QPen(width < 0 ? QColor(239, 154, 154) : QColor(56, 201, 255), 2.8 * s, Qt::SolidLine, Qt::FlatCap));
			// Qt arcs: 0 = 3 o'clock, counter-clockwise; ours: 0 = top, clockwise
			p.drawArc(ring, int((90.0 - 1.8 * from) * 16), int(-1.8 * (to - from) * 16));
			const QString text = mode == 1 ? QString::number(width, 'f', 2) : QString::number(rot, 'f', 0) + QChar(0x00B0);
			QFont f = p.font();
			f.setPixelSize(qMax(9, int(11 * s)));
			f.setBold(true);
			p.setFont(f);
			p.setPen(Qt::white);
			p.drawText(QRectF(c.x() - 35 * s, c.y() + 21 * s, 70 * s, 14 * s), Qt::AlignCenter, text);
		}
	}

	/** The knob template as an image (grey, pointer at the top). */
	static QImage knobImage()
	{
		static QImage img;
		if (img.isNull()) {
			img = QImage(kKnobTplSize, kKnobTplSize, QImage::Format_Grayscale8);
			for (int y = 0; y < kKnobTplSize; y++)
				memcpy(img.scanLine(y), kKnobTpl + y * kKnobTplSize, kKnobTplSize);
		}
		return img;
	}
};

QPointer<KnobOverlay> g_knobOverlay;
QPointer<QTimer> g_knobTimer;
QVector<KnobSpot> g_knobSpots;
QRect g_knobArea;          // the mixer area (global) the spots were found in
int g_knobWant = 0;        // strips the rows were completed for
double g_knobScale = 0;    // template scale found last time (searched first next time)
QRect g_knobTried;         // area of the last search (the idle look-ahead tries each area once)
bool g_knobSearching = false;
std::atomic<int> g_knobWorkers{0};
std::atomic<bool> g_knobStopping{false};
QElapsedTimer g_knobIdle; // the idle look-ahead runs about once a second
int g_knobMode = 0;
// What the keys went down on: the strips shown, their knobs' area, the aux on the faders.
QVector<int> g_knobTt, g_knobTrack;
QRect g_knobShown;
int g_knobAux = -1;
QPointer<QWidget> g_knobHost;

/** A grey capture of the mixer area, and its device pixel ratio. */
QImage captureArea(QWidget *host, const QRect &area, double &dpr)
{
#ifndef _WIN32
	// Only eMotion's own window (no Screen Recording permission needed, our overlays left out).
	const QImage img = csMacGrab(host->window(), area, dpr);
	return img.isNull() ? img : img.convertToFormat(QImage::Format_Grayscale8);
#endif
	QScreen *screen = host->screen();
	if (!screen)
		return QImage();
	const QPixmap px = screen->grabWindow(0, area.x() - screen->geometry().x(), area.y() - screen->geometry().y(), area.width(), area.height());
	dpr = px.devicePixelRatio() > 0 ? px.devicePixelRatio() : 1.0;
	return px.toImage().convertToFormat(QImage::Format_Grayscale8);
}

/** Do the saved spots still look like knobs in this capture? */
bool knobsStillThere(const QImage &grey, double dpr)
{
	if (g_knobSpots.isEmpty())
		return false;
	// Spots and scales are in logical pixels; the capture is in device pixels (Retina: twice as many).
	const int ts = int(std::lround(kKnobTplSize * g_knobSpots.first().scale * dpr));
	const QVector<float> tpl = knobTemplate(ts);
	double sum = 0;
	for (const KnobSpot &k : g_knobSpots) {
		const QPointF c = k.centre * dpr;
		const QImage win = grey.copy(int(c.x() - ts / 2.0) - 2, int(c.y() - ts / 2.0) - 2, ts + 4, ts + 4);
		int ww, wh;
		const QVector<float> m = nccMap(win, tpl, ts, ww, wh);
		sum += m.isEmpty() ? 0 : *std::max_element(m.begin(), m.end());
	}
	return sum / g_knobSpots.size() > 0.55;
}

void hideKnobOverlay()
{
	if (g_knobOverlay && g_knobOverlay->isVisible())
		g_knobOverlay->hide();
}

/** Draw the knobs of the strips the keys went down on (the spots known now; none yet is fine). */
void showKnobOverlay()
{
	QWidget *host = g_knobHost;
	if (!host)
		return;
	if (!g_knobOverlay)
		g_knobOverlay = new KnobOverlay();
	g_knobOverlay->items.clear();
	g_knobOverlay->aux = g_knobAux;
	if (g_knobArea == g_knobShown)
		for (int i = 0; i < g_knobTt.size() && i < g_knobSpots.size(); i++)
			g_knobOverlay->items << KnobOverlay::Item{g_knobSpots[i].centre, g_knobSpots[i].scale, g_knobTt[i], g_knobTrack[i]};
	g_knobOverlay->winId();
#ifndef _WIN32
	csMacPassive(g_knobOverlay, true); // never takes the focus from eMotion
#endif
	if (QWindow *w = g_knobOverlay->windowHandle())
		w->setTransientParent(host->window()->windowHandle());
	g_knobOverlay->setGeometry(g_knobShown);
	g_knobOverlay->mode = g_knobMode;
	g_knobOverlay->show();
	g_knobOverlay->update();
}

/** Search the knobs in a capture of the mixer area on a worker thread; the result comes back to the
 *  GUI thread (dropped if the driver stops meanwhile: cs_qt_stop waits for the worker). */
void searchKnobs(const QImage &grey, double dpr, const QRect &area, int want)
{
	if (g_knobSearching || !g_knobTimer || grey.isNull())
		return;
	if (cs_debug()) { // what the search looks at, to check a search that found nothing
		static int shot = 0;
#ifdef _WIN32
		const QString file = QString("C:/Users/Public/knob_capture_%1.png").arg(shot++ % 3);
#else
		const QString file = QString("/Users/Shared/Companion Surface/knob_capture_%1.png").arg(shot++ % 3);
#endif
		grey.save(file);
		logf(QString("QT knobs: capture %1x%2 (dpr %3) of %4,%5 %6x%7 -> %8")
			     .arg(grey.width())
			     .arg(grey.height())
			     .arg(dpr)
			     .arg(area.x())
			     .arg(area.y())
			     .arg(area.width())
			     .arg(area.height())
			     .arg(file));
	}
	g_knobSearching = true;
	g_knobTried = area;
	const double hint = g_knobScale;
	QTimer *ctx = g_knobTimer;
	g_knobWorkers++;
	std::thread([grey, dpr, area, want, hint, ctx]() {
		cs_thread_low(0); // inside eMotion during a show: below everything else
		QElapsedTimer t;
		t.start();
		// Searched in logical pixels: a Retina capture (dpr 2) is brought down first, so the knobs have
		// the same size in pixels as on a normal screen (and the search costs a quarter).
		const bool hiDpi = dpr > 1.01;
		const QImage img = hiDpi ? grey.scaled(int(std::lround(grey.width() / dpr)), int(std::lround(grey.height() / dpr)),
						       Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
					 : grey;
		double scale = 0;
		QVector<KnobSpot> spots = findKnobs(img, want, hint, scale);
		if (!hiDpi)
			for (KnobSpot &k : spots)
				k.centre /= dpr;
		const qint64 ms = t.elapsed();
		if (!g_knobStopping)
			QMetaObject::invokeMethod(
				ctx,
				[spots, area, want, scale, ms, hint]() {
					g_knobSearching = false;
					g_knobSpots = spots;
					g_knobArea = area;
					g_knobWant = want;
					if (scale > 0 && scale != g_knobScale) {
						g_knobScale = scale;
						iniSet(L"knobs", L"scale", QString::number(scale, 'f', 2));
					}
					if (cs_debug())
						logf(QString("QT knobs: %1 found for %2 strips in %3 ms (scale %4, hint %5)")
							     .arg(spots.size())
							     .arg(want)
							     .arg(ms)
							     .arg(scale)
							     .arg(hint));
					if (g_knobMode)
						showKnobOverlay();
				},
				Qt::QueuedConnection);
		g_knobWorkers--;
	}).detach();
}

// Settings window, [shortcuts]: widthView / rotateView (and rotateDrag, read by the C side).
bool g_optWidthView = true, g_optRotateView = true;

void loadShortcutOptions()
{
	g_optWidthView = iniGet(L"shortcuts", L"widthView", "1") != "0";
	g_optRotateView = iniGet(L"shortcuts", L"rotateView", "1") != "0";
	g_knobScale = iniGet(L"knobs", L"scale", "0").toDouble(); // the first search after a start is quick too
}

/** The widget holding the mixer view when a mixer view is what eMotion shows: the biggest
 *  visible Waves OpenGL window must be a SurfaceDriver_App one (the Channel page and the
 *  others are drawn by other windows). */
QWidget *mixerHost()
{
	const QList<QObject *> mains = objectsOf("WCMixerAppMainWnd");
	if (mains.isEmpty())
		return nullptr;
	auto *mainWnd = qobject_cast<QWidget *>(mains.first());
	if (!mainWnd || !mainWnd->window()->internalWinId())
		return nullptr;
#ifndef _WIN32
	return csMacGlHost(mainWnd, true, false);
#else
	struct Best {
		HWND hwnd = nullptr;
		long long area = 0;
		bool mixer = false;
	} best;
	EnumChildWindows(
		HWND(mainWnd->window()->internalWinId()),
		[](HWND h, LPARAM lp) -> BOOL {
			auto *b = reinterpret_cast<Best *>(lp);
			wchar_t cls[256];
			if (!IsWindowVisible(h) || !GetClassNameW(h, cls, 256) || !wcsstr(cls, L"Waves OpenGL Window Class"))
				return TRUE;
			RECT r;
			GetWindowRect(h, &r);
			const long long area = (long long)(r.right - r.left) * (long long)(r.bottom - r.top);
			if (area > b->area) {
				b->area = area;
				b->hwnd = h;
				b->mixer = wcsstr(cls, L"SurfaceDriver_App") != nullptr;
			}
			return TRUE;
		},
		reinterpret_cast<LPARAM>(&best));
	if (!best.hwnd || !best.mixer)
		return nullptr;
	for (HWND h = GetParent(best.hwnd); h; h = GetParent(h))
		if (QWidget *w = QWidget::find(WId(h)))
			return w;
	return nullptr;
#endif
}

/** eMotion's top-bar page buttons: 0 / 1 when Mixer 1 / Mixer 2 is the page shown, -1 for another
 *  page, -2 when the buttons cannot tell (then the last mixer view eMotion reported is used). */
int shownMixerView(QWidget *top)
{
	int found = 0, checkable = 0;
	for (QAbstractButton *b : top->findChildren<QAbstractButton *>()) {
		const QString text = b->text().simplified();
		if (text != "Mixer 1" && text != "Mixer 2")
			continue;
		found++;
		if (b->isCheckable())
			checkable++;
		if (b->isChecked())
			return text == "Mixer 1" ? 0 : 1;
	}
	static bool told = false;
	if (!told && cs_debug()) {
		told = true;
		logf(QString("QT knobs: %1 Mixer page buttons found, %2 checkable, none checked").arg(found).arg(checkable));
	}
	return checkable ? -1 : -2;
}

/** The mixer view eMotion shows in front, if any: its host widget and view (0 / 1, -2 = unknown). */
/** Why the last frontMixer() call found no mixer view (verbose log). */
void frontMixerWhy(const char *why)
{
	static QByteArray last;
	if (cs_debug() && last != why) {
		last = why;
		logf(QString("QT knobs: no mixer view in front: ") + why);
	}
}

QWidget *frontMixer(int &view)
{
	view = -1;
	if (g_locked)
		return frontMixerWhy("locked"), nullptr;
	QWidget *host = mixerHost(); // only over a mixer view
	if (!host)
		return frontMixerWhy("no visible mixer view"), nullptr;
	if (!host->isVisible() || !host->window()->internalWinId())
		return frontMixerWhy("its widget is hidden"), nullptr;
#ifdef _WIN32
	if (GetForegroundWindow() != HWND(host->window()->internalWinId()))
		return frontMixerWhy("another window in front"), nullptr;
#else
	// eMotion is the program in front (its own popups, e.g. a knob's value while dragging, count).
	if (QGuiApplication::applicationState() != Qt::ApplicationActive)
		return frontMixerWhy("eMotion is not the active program"), nullptr;
#endif
	view = shownMixerView(host->window());
	if (view == -1) // another page (All, Channel...), not Mixer 1 / Mixer 2
		return frontMixerWhy("another page shown"), nullptr;
	frontMixerWhy("");
	return host;
}

/** The strips a mixer view shows (its first bank until eMotion sent the view). */
int shownStrips(int view, int *tt, int *track, int &aux)
{
	aux = -1;
	int n = cs_layout_strips(tt, track, 32, &aux, view);
	if (n < 0) {
		n = 16;
		for (int i = 0; i < n; i++) {
			tt[i] = 0;
			track[i] = i;
		}
	}
	return n;
}

/** No keys held: when a mixer view is in front in an area not searched yet, search it now. */
void knobLookAhead()
{
	if (!g_knobIdle.isValid() || g_knobIdle.elapsed() >= 1000)
		g_knobIdle.start();
	else
		return;
	if (g_knobSearching || (!g_optWidthView && !g_optRotateView))
		return;
	int view;
	QWidget *host = frontMixer(view);
	if (!host)
		return;
	const QRect area(host->mapToGlobal(QPoint(0, 0)), host->size());
	static QRect seen; // the same area a second later: eMotion has finished drawing the page
	const bool settled = area == seen;
	seen = area;
	if (!settled || area == g_knobArea || area == g_knobTried)
		return;
	int tt[32], track[32], aux;
	const int n = shownStrips(view, tt, track, aux);
	double dpr = 1;
	searchKnobs(captureArea(host, area, dpr), dpr, area, n);
}

void knobTick()
{
#ifdef _WIN32
	const bool ctrl = GetAsyncKeyState(VK_CONTROL) & 0x8000, alt = GetAsyncKeyState(VK_MENU) & 0x8000;
#else
	// eMotion's Ctrl shortcuts use Control on the Mac too (not Command); Alt is Option. Read from
	// AppKit and from CoreGraphics (either one may be the one that sees the keys).
	const unsigned ka = csMacKeys(true), kc = csMacKeys(false);
	if (cs_debug()) {
		static unsigned last = ~0u;
		if (((ka << 8) | kc) != last) {
			last = (ka << 8) | kc;
			logf(QString("QT keys appkit=%1 cg=%2 (1 Control, 2 Option, 4 Shift, 8 left button)").arg(ka).arg(kc));
		}
	}
	const bool ctrl = (ka | kc) & 1, alt = (ka | kc) & 2;
	cs_set_keys(ka | kc); // for the rotate drag on the driver thread
#endif
	if (cs_debug()) {
		static int lastKeys = -1;
		const int keys = (ctrl ? 1 : 0) | (alt ? 2 : 0);
		if (keys != lastKeys) {
			lastKeys = keys;
			int v = -1;
			QWidget *h = keys ? frontMixer(v) : nullptr;
			logf(QString("QT knobs: ctrl=%1 alt=%2 -> mixer view %3 (%4)").arg(ctrl).arg(alt).arg(v).arg(h ? "in front" : "not in front"));
		}
	}
	int mode = ctrl ? (alt ? 2 : 1) : 0;
	if ((mode == 1 && !g_optWidthView) || (mode == 2 && !g_optRotateView))
		mode = 0;
	int view = -1;
	QWidget *host = mode ? frontMixer(view) : nullptr;
	if (!host) {
		hideKnobOverlay();
		g_knobMode = 0;
		knobLookAhead();
		return;
	}
	if (!g_knobMode) {
		// Keys just went down: which strips the view shows, their values, where their knobs are.
		int tt[32], track[32], aux = -1;
		const int n = shownStrips(view, tt, track, aux);
		cs_pan_request(tt, track, n, aux);
		g_knobTt = QVector<int>(tt, tt + n);
		g_knobTrack = QVector<int>(track, track + n);
		g_knobAux = aux;
		g_knobHost = host;
		g_knobShown = QRect(host->mapToGlobal(QPoint(0, 0)), host->size());
		// The positions found before still hold for another bank; a quick look confirms them (the
		// fader mode may have moved them). Otherwise search again: the knobs appear when found.
		double dpr = 1;
		const QImage grey = captureArea(host, g_knobShown, dpr);
		const bool known = g_knobShown == g_knobArea && g_knobWant >= n && g_knobSpots.size() >= n && knobsStillThere(grey, dpr);
		if (!known) {
			g_knobSpots.clear();
			g_knobArea = QRect();
			searchKnobs(grey, dpr, g_knobShown, n);
		}
		g_knobMode = mode;
		showKnobOverlay();
	}
	g_knobMode = mode;
	g_knobOverlay->mode = mode;
	g_knobOverlay->update();
}

// ── Online updates ─────────────────────────────────────────────────────────────────────
// When this computer has internet: a minute after eMotion starts, then every 6 hours, the driver reads latest.json from
// this driver's repository, github.com/miglourenco/companion-surface-updates (its releases hold the installers):
//   {"version":"0.1.29","notes":"...","windows":{"url":".../CompanionSurface-Setup.exe","sha256":"..."},
//    "macos":{"url":".../CompanionSurface-Setup.pkg","sha256":"..."}}
// A newer version shows in the settings window and goes to the clients as `sig driverUpdate ["0.1.29"]`. Nothing
// installs by itself: "Download and install" (or `qt update install`) fetches the installer, checks its SHA-256 and runs
// it - the installer closes eMotion to replace the driver. HTTPS through the system (WinHTTP; curl on the Mac): the Qt
// eMotion ships has no TLS backend. ini [update] check=0 turns the online check off.
const char *const kUpdUrl = "https://raw.githubusercontent.com/miglourenco/companion-surface-updates/main/latest.json";
struct UpdState {
	QString latest, notes, url, sha, state; // state: "" not checked, checking, uptodate, available, offline: <why>,
	qint64 done = 0, total = -1;            //        downloading, installing, error: <why>
	bool busy = false;
};
QMutex g_updLock;
UpdState g_upd;
std::atomic<int> g_updWorkers{0};
std::atomic<bool> g_updStopping{false};
QPointer<QTimer> g_updTimer;
QString g_updAnnounced; // the newest version told to the clients (worker threads, one at a time)

UpdState updGet()
{
	QMutexLocker l(&g_updLock);
	return g_upd;
}

bool updEnabled()
{
	return iniGet(L"update", L"check", "1") != "0";
}

int verCmp(const QString &a, const QString &b)
{
	const QStringList pa = a.split('.'), pb = b.split('.');
	for (int i = 0; i < qMax(pa.size(), pb.size()); i++) {
		const int x = pa.value(i).toInt(), y = pb.value(i).toInt();
		if (x != y)
			return x < y ? -1 : 1;
	}
	return 0;
}

#ifdef _WIN32
/** GET over HTTP(S), redirects followed: into *out, or into the file when one is named; prog(done, total). */
bool httpGet(const QString &url, QByteArray *out, const QString &file, const std::function<void(qint64, qint64)> &prog, QString *err)
{
	const std::wstring w = url.toStdWString();
	wchar_t host[256] = {0}, path[2048] = {0};
	URL_COMPONENTS uc{};
	uc.dwStructSize = sizeof uc;
	uc.lpszHostName = host;
	uc.dwHostNameLength = 255;
	uc.lpszUrlPath = path;
	uc.dwUrlPathLength = 2047;
	if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc)) {
		*err = "a bad address";
		return false;
	}
	HINTERNET ses = WinHttpOpen(L"CompanionSurface", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!ses) {
		*err = "no network library";
		return false;
	}
	WinHttpSetTimeouts(ses, 10000, 10000, 15000, 60000);
	HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
	HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
						 uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
			    : nullptr;
	bool ok = req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
		  WinHttpReceiveResponse(req, nullptr);
	if (!ok)
		*err = QString("no answer (error %1)").arg(GetLastError());
	DWORD code = 0, sz = sizeof code;
	if (ok && WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz,
				      WINHTTP_NO_HEADER_INDEX) &&
	    code != 200) {
		*err = QString("HTTP %1").arg(code);
		ok = false;
	}
	qint64 total = -1;
	{
		wchar_t cl[32] = {0};
		DWORD cls = sizeof cl;
		if (ok && WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, cl, &cls, WINHTTP_NO_HEADER_INDEX))
			total = _wtoi64(cl);
	}
	QFile f(file);
	if (ok && !file.isEmpty() && !f.open(QIODevice::WriteOnly)) {
		*err = "cannot write " + file;
		ok = false;
	}
	qint64 done = 0;
	while (ok && !g_updStopping) {
		DWORD avail = 0;
		if (!WinHttpQueryDataAvailable(req, &avail)) {
			*err = "the download broke off";
			ok = false;
			break;
		}
		if (!avail)
			break;
		QByteArray buf(int(qMin<DWORD>(avail, 1u << 20)), 0);
		DWORD got = 0;
		if (!WinHttpReadData(req, buf.data(), DWORD(buf.size()), &got)) {
			*err = "the download broke off";
			ok = false;
			break;
		}
		if (!got)
			break;
		buf.resize(int(got));
		done += got;
		if (!file.isEmpty()) {
			if (f.write(buf) != buf.size()) {
				*err = "cannot write " + file;
				ok = false;
			}
		} else if (out)
			out->append(buf);
		if (prog)
			prog(done, total);
	}
	if (f.isOpen())
		f.close();
	if (req)
		WinHttpCloseHandle(req);
	if (con)
		WinHttpCloseHandle(con);
	WinHttpCloseHandle(ses);
	return ok && !g_updStopping;
}
#else
/** GET over HTTP(S) with the system's curl, redirects followed: into *out, or into the file; prog(done, -1). */
bool httpGet(const QString &url, QByteArray *out, const QString &file, const std::function<void(qint64, qint64)> &prog, QString *err)
{
	QProcess p;
	QStringList a{"-fsSL", "--max-time", "600", "-A", "CompanionSurface"};
	if (!file.isEmpty())
		a << "-o" << file;
	a << url;
	p.start("/usr/bin/curl", a);
	if (!p.waitForStarted(5000)) {
		*err = "curl did not start";
		return false;
	}
	while (p.state() != QProcess::NotRunning && !g_updStopping) {
		p.waitForFinished(250);
		if (prog && !file.isEmpty())
			prog(QFileInfo(file).size(), -1);
	}
	if (g_updStopping) {
		p.kill();
		p.waitForFinished(1000);
		return false;
	}
	if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
		*err = p.exitCode() == 6 || p.exitCode() == 7 || p.exitCode() == 28 ? QString("no connection (curl %1)").arg(p.exitCode())
										      : QString("curl error %1").arg(p.exitCode());
		return false;
	}
	if (file.isEmpty() && out)
		*out = p.readAllStandardOutput();
	return true;
}
#endif

void updCheckWorker()
{
	QByteArray js;
	QString err, ver, notes, url, sha, state;
	if (!httpGet(kUpdUrl, &js, QString(), nullptr, &err))
		state = "offline: " + err;
	else {
		const QJsonObject o = QJsonDocument::fromJson(js).object();
		ver = o.value("version").toString();
		notes = o.value("notes").toString();
#ifdef _WIN32
		const QJsonObject pl = o.value("windows").toObject();
#else
		const QJsonObject pl = o.value("macos").toObject();
#endif
		url = pl.value("url").toString();
		sha = pl.value("sha256").toString().toLower();
		if (ver.isEmpty() || url.isEmpty())
			state = "error: the updates site answered something unexpected";
		else
			state = verCmp(QString::fromLatin1(cs_version()), ver) < 0 ? "available" : "uptodate";
	}
	{
		QMutexLocker l(&g_updLock);
		g_upd.latest = ver;
		g_upd.notes = notes;
		g_upd.url = url;
		g_upd.sha = sha;
		g_upd.state = state;
		g_upd.busy = false;
	}
	logf("UPDATE check: " + state + (ver.isEmpty() ? QString() : " (latest " + ver + ", this " + cs_version() + ")"));
	if (state == "available" && ver != g_updAnnounced) {
		g_updAnnounced = ver;
		cs_broadcast(("sig driverUpdate [\"" + ver + "\"]").toUtf8().constData());
	}
}

void updCheck()
{
	{
		QMutexLocker l(&g_updLock);
		if (g_upd.busy || g_updStopping)
			return;
		g_upd.busy = true;
		g_upd.state = "checking";
	}
	g_updWorkers++;
	std::thread([]() {
		cs_thread_low(1);
		updCheckWorker();
		g_updWorkers--;
	}).detach();
}

void updInstallWorker()
{
	const UpdState u = updGet();
	const QString file = QDir(QDir::tempPath()).filePath("CompanionSurface-Setup-" + u.latest + "." + u.url.section('.', -1));
	QFile::remove(file);
	QString err;
	bool ok = httpGet(u.url, nullptr, file,
			  [](qint64 d, qint64 t) {
				  QMutexLocker l(&g_updLock);
				  g_upd.done = d;
				  g_upd.total = t;
			  },
			  &err);
	if (ok && !u.sha.isEmpty()) {
		QFile f(file);
		QCryptographicHash h(QCryptographicHash::Sha256);
		ok = f.open(QIODevice::ReadOnly) && h.addData(&f);
		f.close();
		if (!ok)
			err = "cannot read the download";
		else if (QString::fromLatin1(h.result().toHex()) != u.sha) {
			ok = false;
			err = "the download does not match its checksum";
		}
	}
	if (!ok) {
		QFile::remove(file);
		QMutexLocker l(&g_updLock);
		g_upd.state = "error: " + (err.isEmpty() ? QString("stopped") : err);
		g_upd.busy = false;
		logf("UPDATE download of " + u.latest + " failed: " + err);
		return;
	}
	{
		QMutexLocker l(&g_updLock);
		g_upd.state = "installing";
		g_upd.busy = false;
	}
	logf("UPDATE " + u.latest + " downloaded and checked: running " + file);
	if (g_updStopping)
		return;
	onGuiThread([file]() {
#ifdef _WIN32
		ShellExecuteW(nullptr, L"open", file.toStdWString().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
		QProcess::startDetached("/usr/bin/open", {file});
#endif
	});
}

void updInstall()
{
	{
		QMutexLocker l(&g_updLock);
		if (g_upd.busy || g_upd.state != "available" || g_updStopping)
			return;
		g_upd.busy = true;
		g_upd.state = "downloading";
		g_upd.done = 0;
		g_upd.total = -1;
	}
	g_updWorkers++;
	std::thread([]() {
		updInstallWorker();
		g_updWorkers--;
	}).detach();
}

QString updText()
{
	const UpdState u = updGet();
	if (u.state.isEmpty())
		return updEnabled() ? "Not checked yet (a minute after eMotion starts, then every 6 hours)" : "The online check is off";
	if (u.state == "checking")
		return "Checking...";
	if (u.state == "uptodate")
		return QString("Up to date: %1 is the latest version").arg(cs_version());
	if (u.state == "available")
		return QString("Version %1 is available (this is %2). Installing it restarts eMotion LV1.%3").arg(u.latest, cs_version(), u.notes.isEmpty() ? QString() : "\n" + u.notes);
	if (u.state == "downloading")
		return u.total > 0 ? QString("Downloading %1... %2%").arg(u.latest).arg(int(100.0 * double(u.done) / double(u.total)))
				   : QString("Downloading %1... %2 KB").arg(u.latest).arg(u.done / 1024);
	if (u.state == "installing")
		return "The installer is open: it closes eMotion LV1 to replace the driver. Restart eMotion LV1 when it finishes.";
	if (u.state.startsWith("offline"))
		return "The updates site could not be reached - no internet on this computer? (" + u.state.mid(9) + ")";
	return u.state;
}

void showConfig()
{
	if (g_dialog) {
		g_dialog->raise();
		g_dialog->activateWindow();
		return;
	}
	auto *dlg = new QDialog(QApplication::activeWindow());
	g_dialog = dlg;
	dlg->setAttribute(Qt::WA_DeleteOnClose);
	dlg->setWindowTitle("Companion Surface");
	dlg->setMinimumWidth(460);

	auto *logo = new QLabel;
	QPixmap px;
	px.loadFromData(kTilePng, sizeof kTilePng, "PNG");
	logo->setPixmap(px.scaledToHeight(64, Qt::SmoothTransformation));

	auto *title = new QLabel(QString("<b>Companion Surface</b><br>Version %1<br>Control eMotion LV1 from Bitfocus Companion over the network.")
					 .arg(cs_version()));
	title->setWordWrap(true);
	auto *head = new QHBoxLayout;
	head->addWidget(logo);
	head->addWidget(title, 1);

	auto *status = new QLabel;
	auto *clients = new QLabel;
	auto *addresses = new QLabel(addressList());
	addresses->setTextInteractionFlags(Qt::TextSelectableByMouse);
	clients->setTextInteractionFlags(Qt::TextSelectableByMouse);

	auto *port = new QSpinBox;
	port->setRange(1, 65535);
	port->setValue(cs_port());
	auto *password = new QLineEdit(QString::fromUtf8(cs_password()));
	password->setEchoMode(QLineEdit::PasswordEchoOnEdit);
#ifdef _WIN32
	auto *debug = new QCheckBox("Verbose log (C:\\Users\\Public\\companion_surface.log)");
#else
	auto *debug = new QCheckBox("Verbose log (/Users/Shared/Companion Surface/companion_surface.log)");
#endif
	debug->setChecked(cs_debug() != 0);

	auto *form = new QFormLayout;
	form->addRow("Status:", status);
	form->addRow("This computer:", addresses);
	form->addRow("Companion connected:", clients);
	form->addRow("TCP port:", port);
	form->addRow("Password (blank = none):", password);
	form->addRow("", debug);

	auto *lockOn = new QCheckBox("Show an image while eMotion is locked");
	lockOn->setChecked(lockEnabled());
	auto *lockDir = new QLineEdit(lockFolder());
	auto *browse = new QPushButton("Browse...");
	auto *openDir = new QPushButton("Open");
	auto *dirRow = new QHBoxLayout;
	dirRow->addWidget(lockDir, 1);
	dirRow->addWidget(browse);
	dirRow->addWidget(openDir);
	auto *fit = new QComboBox;
	fit->addItem("Fit (whole image)", "fit");
	fit->addItem("Fill (crop the edges)", "fill");
	fit->addItem("Stretch", "stretch");
	fit->setCurrentIndex(qMax(0, fit->findData(lockFit())));
	auto *lockNow = new QLabel;
	lockNow->setWordWrap(true);
	auto *preview = new QPushButton("Preview (5 s)");
	auto *lockHelp = new QLabel("Name an image after a session (My Show.png). % stands for any text: Tour_%.png is used for "
				    "every session whose name starts with Tour_. default.png is used for all other sessions. PNG, JPG or BMP.");
	lockHelp->setWordWrap(true);
	auto *lockForm = new QFormLayout;
	lockForm->addRow("", lockOn);
	lockForm->addRow("Images folder:", dirRow);
	lockForm->addRow("Image size:", fit);
	lockForm->addRow("Now:", lockNow);
	auto *lockBox = new QGroupBox("Lock screen image");
	auto *lockLayout = new QVBoxLayout(lockBox);
	lockLayout->addLayout(lockForm);
	lockLayout->addWidget(lockHelp);
	lockLayout->addWidget(preview, 0, Qt::AlignLeft);

	auto *rotDrag = new QCheckBox("Ctrl+Alt + drag on a pan knob changes the rotation");
	rotDrag->setChecked(iniGet(L"shortcuts", L"rotateDrag", "1") != "0");
	auto *widthView = new QCheckBox("Hold Ctrl: every stereo pan knob of the mixer view shows its width");
	widthView->setChecked(iniGet(L"shortcuts", L"widthView", "1") != "0");
	auto *rotView = new QCheckBox("Hold Ctrl+Alt: every stereo pan knob shows its rotation");
	rotView->setChecked(iniGet(L"shortcuts", L"rotateView", "1") != "0");
	auto *keysBox = new QGroupBox("Shortcuts");
	auto *keysLayout = new QVBoxLayout(keysBox);
	keysLayout->addWidget(rotDrag);
	keysLayout->addWidget(widthView);
	keysLayout->addWidget(rotView);

	auto *updOn = new QCheckBox("Check for updates online (when this computer has internet)");
	updOn->setChecked(updEnabled());
	auto *updNow = new QLabel;
	updNow->setWordWrap(true);
	auto *updCheckBtn = new QPushButton("Check now");
	auto *updInstallBtn = new QPushButton("Download and install");
	auto *updRow = new QHBoxLayout;
	updRow->addWidget(updCheckBtn);
	updRow->addWidget(updInstallBtn);
	updRow->addStretch(1);
	auto *updBox = new QGroupBox("Updates");
	auto *updLayout = new QVBoxLayout(updBox);
	updLayout->addWidget(updOn);
	updLayout->addWidget(updNow);
	updLayout->addLayout(updRow);

	auto *hint = new QLabel(QString("In Companion, set the Waves LV1 connection to \"Companion Surface\". Settings file: %1")
					.arg(QString::fromLocal8Bit(cs_ini_path())));
	hint->setWordWrap(true);

	auto *save = new QPushButton("Save");
	auto *close = new QPushButton("Close");
	auto *buttons = new QHBoxLayout;
	buttons->addStretch(1);
	buttons->addWidget(save);
	buttons->addWidget(close);

	auto *root = new QVBoxLayout(dlg);
	root->addLayout(head);
	root->addSpacing(8);
	root->addLayout(form);
	root->addWidget(lockBox);
	root->addWidget(keysBox);
	root->addWidget(updBox);
	root->addWidget(hint);
	root->addLayout(buttons);

	auto refresh = [status, clients, lockDir, lockNow]() {
		const QString folder = lockDir->text().trimmed();
		const QString session = sessionName();
		if (!QDir(folder).exists())
			lockNow->setText(QString("Session \"%1\": the folder does not exist yet (Open creates it)").arg(session));
		else {
			const QString file = lockImageFor(folder, session);
			lockNow->setText(file.isEmpty() ? QString("Session \"%1\": no image (add default.png)").arg(session)
							: QString("Session \"%1\" uses %2").arg(session, QFileInfo(file).fileName()));
		}
		status->setText(cs_listening() ? QString("Listening on TCP port %1").arg(cs_port())
					       : QString("Not listening (port %1 busy?)").arg(cs_port()));
		char buf[1024];
		int n = cs_clients(buf, sizeof buf);
		clients->setText(n ? QString::fromLatin1(buf) : QString("none"));
	};
	refresh();
	auto *timer = new QTimer(dlg);
	QObject::connect(timer, &QTimer::timeout, dlg, refresh);
	timer->start(1000);
	auto updRefresh = [updNow, updInstallBtn, updCheckBtn]() {
		const UpdState u = updGet();
		updNow->setText(updText());
		updInstallBtn->setEnabled(u.state == "available" && !u.busy);
		updCheckBtn->setEnabled(!u.busy);
	};
	updRefresh();
	auto *updTimer = new QTimer(dlg);
	QObject::connect(updTimer, &QTimer::timeout, dlg, updRefresh);
	updTimer->start(250);
	QObject::connect(updOn, &QCheckBox::toggled, dlg, [](bool on) { iniSet(L"update", L"check", on ? "1" : "0"); });
	QObject::connect(updCheckBtn, &QPushButton::clicked, dlg, [updRefresh]() {
		updCheck();
		updRefresh();
	});
	QObject::connect(updInstallBtn, &QPushButton::clicked, dlg, [dlg, updRefresh]() {
		const UpdState u = updGet();
		if (QMessageBox::question(dlg, "Update Companion Surface",
					  QString("Download Companion Surface %1 and run its installer?\n\nLV1 has to be restarted: the installer closes eMotion LV1 "
						  "to replace the driver, then start eMotion LV1 again. Not during a show.")
						  .arg(u.latest)) != QMessageBox::Yes)
			return;
		updInstall();
		updRefresh();
	});

	auto saveLock = [lockOn, lockDir, fit]() {
		const QString folder = lockDir->text().trimmed();
		if (!folder.isEmpty())
			QDir().mkpath(folder);
		return iniSet(L"lock", L"enabled", lockOn->isChecked() ? "1" : "0") && iniSet(L"lock", L"folder", folder) &&
		       iniSet(L"lock", L"fit", fit->currentData().toString());
	};
	QObject::connect(browse, &QPushButton::clicked, dlg, [dlg, lockDir]() {
		const QString d = QFileDialog::getExistingDirectory(dlg, "Lock screen images", lockDir->text());
		if (!d.isEmpty())
			lockDir->setText(QDir::toNativeSeparators(d));
	});
	QObject::connect(openDir, &QPushButton::clicked, dlg, [lockDir]() {
		const QString folder = lockDir->text().trimmed();
		QDir().mkpath(folder);
		QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
	});
	QObject::connect(preview, &QPushButton::clicked, dlg, [=]() {
		saveLock();
		previewLockImage();
	});
	QObject::connect(close, &QPushButton::clicked, dlg, &QDialog::close);
	QObject::connect(save, &QPushButton::clicked, dlg, [=]() {
		const QByteArray pw = password->text().toUtf8();
		const bool lockSaved = saveLock() && iniSet(L"shortcuts", L"rotateDrag", rotDrag->isChecked() ? "1" : "0") &&
				       iniSet(L"shortcuts", L"widthView", widthView->isChecked() ? "1" : "0") &&
				       iniSet(L"shortcuts", L"rotateView", rotView->isChecked() ? "1" : "0");
		loadShortcutOptions();
		if (!cs_apply_config(port->value(), pw.constData(), debug->isChecked()) || !lockSaved)
			status->setText("Could not save the settings file");
		else
			QTimer::singleShot(300, dlg, refresh);
		updateLockOverlay();
	});
	dlg->show();
}

// ── Calling eMotion's own Qt methods (the functions its GUI buttons and user keys run) ──

/** Every live QObject of a class (by class name), searched from the top-level widgets. */
QList<QObject *> objectsOf(const QByteArray &cls)
{
	QList<QObject *> out;
	for (QWidget *top : QApplication::topLevelWidgets()) {
		if (top->metaObject()->className() == cls)
			out << top;
		for (QObject *o : top->findChildren<QObject *>())
			if (o->metaObject()->className() == cls)
				out << o;
	}
	return out;
}

QString methodLine(const QMetaMethod &m)
{
	static const char *kinds[] = {"method", "signal", "slot", "ctor"};
	QString line = QString("%1 %2 %3").arg(m.methodIndex()).arg(kinds[int(m.methodType()) & 3], QString::fromLatin1(m.methodSignature()));
	QStringList sizes;
	for (int i = 0; i < m.parameterCount(); i++) {
		QMetaType t = m.parameterMetaType(i);
		sizes << QString("%1=%2").arg(QString::fromLatin1(m.parameterTypes().at(i))).arg(t.isValid() ? t.sizeOf() : -1);
	}
	if (!sizes.isEmpty())
		line += "  [" + sizes.join(", ") + "]";
	return line;
}

/** One argument of a "qt call": i:5 u:5 b:1 d:1.5 s:text x:<Type>:<hex bytes> */
struct Arg {
	QByteArray type;
	QByteArray storage;
	QString text;
	int i = 0;
	bool b = false;
	double d = 0;
	void *data = nullptr;
};

bool parseArg(const QString &spec, Arg &a, QString &err)
{
	const QString kind = spec.section(':', 0, 0), rest = spec.section(':', 1);
	if (kind == "i" || kind == "u") {
		a.type = kind == "i" ? "int" : "uint";
		a.i = rest.toInt();
		a.data = &a.i;
	} else if (kind == "b") {
		a.type = "bool";
		a.b = rest == "1" || rest == "true";
		a.data = &a.b;
	} else if (kind == "d") {
		a.type = "double";
		a.d = rest.toDouble();
		a.data = &a.d;
	} else if (kind == "s") {
		a.type = "QString";
		a.text = rest;
		a.data = &a.text;
	} else if (kind == "x") {
		a.type = rest.section(':', 0, 0).toLatin1();
		QByteArray bytes = QByteArray::fromHex(rest.section(':', 1).toLatin1());
		QMetaType t = QMetaType::fromName(a.type);
		const int size = t.isValid() ? int(t.sizeOf()) : bytes.size();
		a.storage = QByteArray(qMax(size, bytes.size()), '\0');
		memcpy(a.storage.data(), bytes.constData(), size_t(bytes.size()));
		a.data = a.storage.data();
	} else {
		err = "bad argument " + spec;
		return false;
	}
	return true;
}

QString qtCommand(const QString &cmd)
{
	const QStringList p = cmd.split(' ', Qt::SkipEmptyParts);
	if (p.isEmpty())
		return "err qt empty";
	if (p[0] == "update") { // the online update: "update <this> <latest|-> <state>"; update check / update install
		if (p.value(1) == "check") {
			updCheck();
			return "ok qt update check";
		}
		if (p.value(1) == "install") {
			updInstall();
			return "ok qt update install";
		}
		const UpdState u = updGet();
		return QString("update %1 %2 %3").arg(cs_version(), u.latest.isEmpty() ? QString("-") : u.latest,
						      u.state.isEmpty() ? QString("-") : u.state.section(':', 0, 0));
	}
	if (p[0] == "dump") {
		const QByteArray cls = p.value(1, "WCMixerAppMainWnd").toLatin1();
		const QList<QObject *> objs = objectsOf(cls);
		if (objs.isEmpty())
			return "err qt no object of class " + QString::fromLatin1(cls);
		const QMetaObject *mo = objs.first()->metaObject();
		logf(QString("QT dump %1 (%2 objects, %3 methods)").arg(QString::fromLatin1(cls)).arg(objs.size()).arg(mo->methodCount()));
		for (int i = mo->methodOffset(); i < mo->methodCount(); i++)
			logf("QT   " + methodLine(mo->method(i)));
		return QString("ok qt dump %1 %2").arg(QString::fromLatin1(cls)).arg(mo->methodCount() - mo->methodOffset());
	}
#ifndef _WIN32
	if (p[0] == "nsviews") { // the native view tree of eMotion's main window, to the log
		const QList<QObject *> mains = objectsOf("WCMixerAppMainWnd");
		if (mains.isEmpty())
			return "err qt no main window";
		const QString tree = csMacViewTree(qobject_cast<QWidget *>(mains.first()));
		for (const QString &line : tree.split('\n'))
			logf("QT view " + line);
		return QString("ok qt nsviews %1 lines").arg(tree.count('\n') + 1);
	}
#endif
	if (p[0] == "call" && p.size() >= 3) {
		const QList<QObject *> objs = objectsOf(p[1].toLatin1());
		if (objs.isEmpty())
			return "err qt no object of class " + p[1];
		QList<Arg> args(p.size() - 3);
		QString err;
		for (int i = 3; i < p.size(); i++)
			if (!parseArg(p[i], args[i - 3], err))
				return "err qt " + err;
		const QMetaObject *mo = objs.first()->metaObject();
		for (int i = 0; i < mo->methodCount(); i++) {
			QMetaMethod m = mo->method(i);
			if (m.name() != p[2].toLatin1() || m.parameterCount() != args.size())
				continue;
			QGenericArgument g[10];
			for (int k = 0; k < args.size() && k < 10; k++)
				g[k] = QGenericArgument(m.parameterTypes().at(k).constData(), args[k].data);
			const bool ok = m.invoke(objs.first(), Qt::DirectConnection, g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[9]);
			logf(QString("QT call %1 -> %2").arg(QString::fromLatin1(m.methodSignature()), ok ? "ok" : "failed"));
			return QString("%1 qt call %2").arg(ok ? "ok" : "err", QString::fromLatin1(m.methodSignature()));
		}
		return "err qt no method " + p[2] + " with " + QString::number(args.size()) + " arguments";
	}
	return "err qt unknown " + p[0];
}

} // namespace

extern "C" void cs_qt_command(const char *cmd, unsigned client)
{
	const QString c = QString::fromUtf8(cmd);
	onGuiThread([c, client]() {
		const QByteArray r = qtCommand(c).toUtf8();
		cs_reply(client, r.constData());
	});
}

// ── eMotion's own state signals (mute groups, TALK, lock, scenes, tempo…) forwarded to clients ──
// A QObject without moc that receives any signal through qt_metacall, the way QSignalSpy does,
// and sends `sig <name> <json args>` to the connected clients.

const char *const kNoisySignals[] = {"midiTimeCodeChanged", "clockTimeChanged", "midiIndecate", "updateCPUUsage", "updateMEMUsage",
				     "audioDropCount", "SMARTStatisticsUpdate"};

QString jsonArg(const QMetaType &t, const void *p)
{
	switch (t.id()) {
	case QMetaType::Bool:
		return *static_cast<const bool *>(p) ? "true" : "false";
	case QMetaType::Int:
		return QString::number(*static_cast<const int *>(p));
	case QMetaType::UInt:
		return QString::number(*static_cast<const uint *>(p));
	case QMetaType::Long:
		return QString::number(*static_cast<const long *>(p));
	case QMetaType::LongLong:
		return QString::number(*static_cast<const qint64 *>(p));
	case QMetaType::UShort:
		return QString::number(*static_cast<const quint16 *>(p));
	case QMetaType::Double:
		return QString::number(*static_cast<const double *>(p), 'g', 12);
	case QMetaType::QString: {
		QString s = *static_cast<const QString *>(p);
		s.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", " ").replace("\r", " ");
		return "\"" + s + "\"";
	}
	default:
		break;
	}
	// WSUserKeyData (151 bytes): action, selection index, track type, track index first.
	if (p && qstrcmp(t.name(), "WSUserKeyData") == 0) {
		const qint32 *d = static_cast<const qint32 *>(p);
		return QString("{\"action\":%1,\"sel\":%2,\"tt\":%3,\"ti\":%4}").arg(d[0]).arg(d[1]).arg(d[2]).arg(d[3]);
	}
	return "null";
}

// The last user key definitions eMotion announced, per (first, second) signal argument.
QMutex g_ukDataLock;
QMap<QString, QByteArray> g_ukData;

/** GUI thread: "session <name>" to the clients when the session's name changed - on eMotion's signal, and checked
 *  every second (a session restored at start changes only the window title). VSTHost units follow sessions by it. */
void announceSession()
{
	static QString last;
	const QString now = sessionName();
	if (now.isEmpty() || now == last)
		return;
	last = now;
	cs_session_changed(now.toUtf8().constData());
	if (g_locked)
		updateLockOverlay();
}

class SignalForwarder : public QObject
{
public:
	QList<QMetaMethod> signals_;

	int qt_metacall(QMetaObject::Call call, int id, void **a) override
	{
		id = QObject::qt_metacall(call, id, a);
		if (id < 0 || call != QMetaObject::InvokeMetaMethod)
			return id;
		if (id < signals_.size()) {
			const QMetaMethod &m = signals_[id];
			QStringList args;
			for (int i = 0; i < m.parameterCount(); i++)
				args << jsonArg(m.parameterMetaType(i), a[i + 1]);
			const QByteArray line = "sig " + m.name() + " [" + args.join(",").toUtf8() + "]";
			cs_broadcast(line.constData());
			const QByteArray name = m.name();
			if (name == "userKeyDataNotified" && args.size() >= 2) {
				QMutexLocker lock(&g_ukDataLock);
				g_ukData.insert(args[0] + "," + args[1], line);
			}
			if (name == "consoleLockStatus" && !args.isEmpty()) {
				const bool locked = args[0] == "true" || (args[0] != "false" && args[0].toInt() != 0);
				onGuiThread([locked]() { setLocked(locked); });
			} else if (name == "currentSessionNameChanged" && m.parameterCount() > 0 &&
				   m.parameterMetaType(0).id() == QMetaType::QString) {
				QString session = *static_cast<const QString *>(a[1]);
				if (session.contains('/') || session.contains('\\'))
					session = QFileInfo(session).completeBaseName();
				onGuiThread([session]() {
					g_sessionName = session;
					g_titleAtSignal = titleSessionName();
					announceSession();
					if (g_locked)
						updateLockOverlay();
				});
			}
			if (cs_debug() && name.toLower().contains("lock"))
				logf("QT signal " + QString::fromUtf8(line));
		}
		return -1;
	}
};

QPointer<SignalForwarder> g_forwarder;

void connectStateSignals()
{
	if (g_forwarder)
		return;
	const QList<QObject *> objs = objectsOf("WCMixerAppMainWnd");
	if (objs.isEmpty())
		return;
	QObject *wnd = objs.first();
	auto *fwd = new SignalForwarder();
	fwd->moveToThread(QCoreApplication::instance()->thread());
	const QMetaObject *mo = wnd->metaObject();
	const int base = QObject::staticMetaObject.methodCount();
	for (int i = mo->methodOffset(); i < mo->methodCount(); i++) {
		QMetaMethod m = mo->method(i);
		if (m.methodType() != QMetaMethod::Signal)
			continue;
		// Plain arguments only, and the user key definitions (WSUserKeyData, decoded by jsonArg).
		bool simple = true;
		for (int k = 0; k < m.parameterCount() && simple && m.name() != "userKeyDataNotified"; k++) {
			const int id = m.parameterMetaType(k).id();
			simple = id == QMetaType::Bool || id == QMetaType::Int || id == QMetaType::UInt || id == QMetaType::Long ||
				 id == QMetaType::LongLong || id == QMetaType::UShort || id == QMetaType::Double || id == QMetaType::QString;
		}
		bool noisy = false;
		for (const char *n : kNoisySignals)
			noisy = noisy || m.name() == n;
		if (!simple || noisy)
			continue;
		if (QMetaObject::connect(wnd, i, fwd, base + int(fwd->signals_.size()), Qt::DirectConnection))
			fwd->signals_ << m;
	}
	g_forwarder = fwd;
	logf(QString("QT forwarding %1 eMotion state signals").arg(fwd->signals_.size()));
}

/** Press / release a shortcut registered on our surface (ukreg), exactly like a surface key:
 *  WCMixerAppMainWnd::OnUserKeyPressed_OnMainThread(WSUserKeyIndex{surface, slot}, surface). */
// ── The page eMotion shows (top-bar page buttons): "sig pageShown ["Mixer 1"]" on every change ──
const char *const kPages[] = {"Mixer 1", "Mixer 2", "All", "Channel", "Show", "Patch", "Setup"};
QPointer<QObject> g_pageWatch; // context of the toggled() connections (deleted with the driver)

QList<QAbstractButton *> pageButtons()
{
	QList<QAbstractButton *> out;
	const QList<QObject *> mains = objectsOf("WCMixerAppMainWnd");
	if (mains.isEmpty())
		return out;
	auto *top = qobject_cast<QWidget *>(mains.first());
	if (!top)
		return out;
	for (QAbstractButton *b : top->window()->findChildren<QAbstractButton *>()) {
		const QString text = b->text().simplified();
		for (const char *p : kPages)
			if (b->isCheckable() && text == QLatin1String(p))
				out << b;
	}
	return out;
}

QString currentPage()
{
	for (QAbstractButton *b : pageButtons())
		if (b->isChecked())
			return b->text().simplified();
	return QString();
}

void broadcastPage(const QString &page)
{
	QString s = page;
	s.replace("\\", "\\\\").replace("\"", "\\\"");
	cs_broadcast(("sig pageShown [\"" + s + "\"]").toUtf8().constData());
}

/** Watch the page buttons once they exist (the tile timer calls this every second until then). */
void connectPageButtons()
{
	if (g_pageWatch)
		return;
	const QList<QAbstractButton *> buttons = pageButtons();
	if (buttons.size() < 4)
		return;
	auto *ctx = new QObject(QCoreApplication::instance());
	for (QAbstractButton *b : buttons)
		QObject::connect(b, &QAbstractButton::toggled, ctx, [b](bool on) {
			if (on)
				broadcastPage(b->text().simplified());
		});
	g_pageWatch = ctx;
	logf(QString("QT watching %1 page buttons").arg(buttons.size()));
}

extern "C" void cs_qt_ukdata(unsigned client)
{
	QList<QByteArray> lines;
	{
		QMutexLocker lock(&g_ukDataLock);
		lines = g_ukData.values();
	}
	for (const QByteArray &l : lines)
		cs_reply(client, l.constData());
	cs_reply(client, ("ukdata " + QByteArray::number(lines.size())).constData());
}

extern "C" void cs_qt_session(unsigned client)
{
	onGuiThread([client]() { cs_reply(client, ("session " + sessionName().toUtf8()).constData()); });
}

extern "C" void cs_qt_appinfo(unsigned client)
{
	onGuiThread([client]() {
		const QByteArray v = QCoreApplication::applicationVersion().toUtf8();
		cs_reply(client, ("appinfo " + (v.isEmpty() ? QByteArray("?") : v)).constData());
	});
}

extern "C" int cs_modes_dispatch(int i, int preset);
extern "C" int cs_modes_press(int i, int control);
extern "C" int cs_modes_event(int i, int control, int type, double value);

/** Research: one Modes panel event to mapper i, on the GUI thread. */
extern "C" void cs_qt_modes_event(int mapper, int control, int type, double value, unsigned client)
{
	onGuiThread([mapper, control, type, value, client]() {
		const int rc = cs_modes_event(mapper, control, type, value);
		cs_reply(client, (QString("%1 modes event %2 %3 %4 %5 rc=%6").arg(rc == 0 ? "ok" : "err").arg(mapper).arg(control).arg(type).arg(value).arg(rc)).toUtf8().constData());
	});
}
extern "C" int cs_modes_names(int i, char names[8][64]);
extern "C" int cs_modes_count(void);
extern "C" int cs_modes_mapper_for(int view);

/**
 * Modes presets on eMotion's GUI thread. op 0: research, hand mapper a preset b. op 1: the preset
 * names. op 2: recall preset b in view a. op 3: INPUTS (b 0) / MIX (b 1) in view a.
 */
extern "C" void cs_qt_modes(int op, int a, int b, unsigned client)
{
	onGuiThread([op, a, b, client]() {
		// Windows: companion_surface.c (the views found by a background search); macOS:
		// companion_surface_macmodes.cpp (found here by symbol, on this thread).
		if (op == 0) {
			const int rc = cs_modes_dispatch(a, b);
			cs_reply(client, (QString("%1 modes load %2 %3 rc=%4").arg(rc == 0 ? "ok" : "err").arg(a).arg(b).arg(rc)).toUtf8().constData());
			return;
		}
		if (op == 1) {
			char names[8][64] = {};
			int got = -1;
			for (int i = 0; i < cs_modes_count() && got <= 0; i++)
				got = cs_modes_names(i, names);
			for (int id = 1; id <= 8 && got > 0; id++)
				if (names[id - 1][0])
					cs_reply(client, (QByteArray("modename ") + QByteArray::number(id) + " " + names[id - 1]).constData());
			cs_reply(client, (QByteArray("modenames ") + QByteArray::number(got)).constData());
			return;
		}
		const int m = cs_modes_mapper_for(a);
		if (m < 0) {
			cs_reply(client, (QString("err %1 %2 %3 view-unknown").arg(op == 3 ? "mixlayer" : "modepreset").arg(a).arg(b)).toUtf8().constData());
			return;
		}
		const char *what = op == 3 ? "mixlayer" : "modepreset";
		const int rc = op == 3 ? cs_modes_press(m, b ? 5 : 4) : cs_modes_dispatch(m, b);
		cs_reply(client, (QString("%1 %2 %3 %4 rc=%5").arg(rc == 0 ? "ok" : "err", what).arg(a).arg(b).arg(rc)).toUtf8().constData());
	});
}

extern "C" void cs_qt_page(unsigned client)
{
	onGuiThread([client]() {
		QString s = currentPage();
		s.replace("\\", "\\\\").replace("\"", "\\\"");
		cs_reply(client, ("sig pageShown [\"" + s + "\"]").toUtf8().constData());
	});
}

extern "C" void cs_qt_userkey(int surface, int slot, int down, unsigned client)
{
	onGuiThread([surface, slot, down, client]() {
		const char *method = down ? "OnUserKeyPressed_OnMainThread" : "OnUserKeyReleased_OnMainThread";
		QByteArray reply = QByteArray("err ") + (down ? "ukdown" : "ukup") + " no main window";
		const QList<QObject *> objs = objectsOf("WCMixerAppMainWnd");
		if (!objs.isEmpty()) {
			const QMetaObject *mo = objs.first()->metaObject();
			const int idx = mo->indexOfMethod(QByteArray(method) + "(WSUserKeyIndex,WESurfaceDrivers)");
			if (idx >= 0) {
				char key[8] = {0};
				memcpy(key, &surface, 4);
				const quint16 s16 = quint16(slot);
				memcpy(key + 4, &s16, 2);
				int sender = surface;
				const bool ok = mo->method(idx).invoke(objs.first(), Qt::DirectConnection, QGenericArgument("WSUserKeyIndex", key),
								       QGenericArgument("WESurfaceDrivers", &sender));
				reply = QByteArray(ok ? "ok " : "err ") + (down ? "ukdown " : "ukup ") + QByteArray::number(slot);
			}
		}
		cs_reply(client, reply.constData());
	});
}

extern "C" void cs_qt_start(void)
{
	onGuiThread([]() {
		if (g_tileTimer)
			return;
		auto *t = new QTimer(QCoreApplication::instance());
		QObject::connect(t, &QTimer::timeout, t, []() {
			patchTile();
			connectStateSignals();
			connectPageButtons();
			announceSession();
		});
		t->start(1000);
		g_tileTimer = t;
		loadShortcutOptions();
		auto *k = new QTimer(QCoreApplication::instance());
		QObject::connect(k, &QTimer::timeout, k, []() { knobTick(); });
		k->start(40);
		g_knobTimer = k;
		g_knobStopping = false;
		g_updStopping = false;
		auto *u = new QTimer(QCoreApplication::instance());
		QObject::connect(u, &QTimer::timeout, u, [u]() {
			if (updEnabled())
				updCheck();
			u->setInterval(6 * 3600 * 1000);
		});
		u->start(60 * 1000);
		g_updTimer = u;
		logf("QT started (Qt " + QString(qVersion()) + ")");
	});
}

extern "C" void cs_qt_stop(void)
{
	// A knob search still running would post into a driver that is going away: let it finish.
	g_knobStopping = true;
	g_updStopping = true; // an update check / download in a worker thread stops at its next read
	for (int i = 0; i < 300 && (g_knobWorkers > 0 || g_updWorkers > 0); i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	onGuiThread(
		[]() {
			delete g_tileTimer.data();
			delete g_forwarder.data();
			delete g_pageWatch.data();
			delete g_dialog.data();
			delete g_lockOverlay.data();
			delete g_lockPreview.data();
			delete g_unlockWait.data();
			delete g_knobTimer.data();
			delete g_updTimer.data();
			delete g_knobOverlay.data();
			delete g_lockFilter.data();
			for (QWidget *w : QApplication::allWidgets())
				if (w->objectName() == kOverlayName)
					w->deleteLater();
		},
		true);
}

extern "C" void cs_qt_show_config(void)
{
	onGuiThread([]() { showConfig(); });
}
