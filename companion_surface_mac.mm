// macOS part of the Qt side. eMotion's mixer view is a Metal view (MTKView) that WavesLib puts
// inside eMotion's Qt main window (on Windows: a "Waves OpenGL Window Class" child window). These
// find it, capture eMotion's own window (no Screen Recording permission needed: only our own
// process' window, and our overlay windows are left out), and dump the native view tree (qt nsviews).

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <functional>
#include <objc/runtime.h>

#include <QtCore/QRect>
#include <QtCore/QString>
#include <QtGui/QImage>
#include <QtWidgets/QApplication>
#include <QtWidgets/QWidget>

namespace {

NSView *viewOf(QWidget *w)
{
	return w ? (NSView *)(void *)w->winId() : nil;
}

/** The file that defines a class' own methods (WavesLib makes its view classes at run time, so the
 *  class may have no image name): tells which eMotion module made a view. */
QString classImage(Class cls)
{
	if (const char *img = class_getImageName(cls))
		return QString::fromUtf8(img).section('/', -1);
	unsigned n = 0;
	Method *m = class_copyMethodList(cls, &n);
	QString out;
	Dl_info di;
	if (m && n && dladdr((const void *)method_getImplementation(m[0]), &di) && di.dli_fname)
		out = QString::fromUtf8(di.dli_fname).section('/', -1);
	free(m);
	return out;
}

bool gpuView(NSView *v)
{
	static Class mtk = NSClassFromString(@"MTKView"), gl = NSClassFromString(@"NSOpenGLView");
	return (mtk && [v isKindOfClass:mtk]) || (gl && [v isKindOfClass:gl]) || [v.layer isKindOfClass:[CAMetalLayer class]];
}

/** The view's rectangle in global Qt / CoreGraphics coordinates (points, top-left of the main screen). */
QRect globalRect(NSView *v)
{
	NSWindow *win = v.window;
	if (!win)
		return QRect();
	const NSRect inWin = [v convertRect:v.bounds toView:nil];
	const NSRect s = [win convertRectToScreen:inWin];
	const CGFloat top = NSScreen.screens.count ? NSMaxY(NSScreen.screens[0].frame) : 0;
	return QRect(int(s.origin.x), int(top - NSMaxY(s)), int(s.size.width), int(s.size.height));
}

/** The Qt widget a native view belongs to: the nearest ancestor that is a native QWidget, else the
 *  widget covering exactly the same rectangle. */
QWidget *widgetFor(NSView *gpu)
{
	for (NSView *v = gpu.superview; v; v = v.superview)
		if (QWidget *w = QWidget::find(WId(v)))
			return w;
	const QRect r = globalRect(gpu);
	QWidget *best = nullptr;
	for (QWidget *w : QApplication::allWidgets()) {
		const QRect g(w->mapToGlobal(QPoint(0, 0)), w->size());
		if (qAbs(g.x() - r.x()) <= 2 && qAbs(g.y() - r.y()) <= 2 && qAbs(g.width() - r.width()) <= 2 && qAbs(g.height() - r.height()) <= 2)
			if (!best || w->isVisible())
				best = w;
	}
	return best;
}

} // namespace

/** The widget holding eMotion's biggest Metal view (visible ones first; hidden ones only with
 *  allowHidden). mixerOnly: only when that view is a mixer view (made by SurfaceDriver). */
QWidget *csMacGlHost(QWidget *mainWnd, bool mixerOnly, bool allowHidden)
{
	NSView *root = viewOf(mainWnd ? mainWnd->window() : nullptr);
	NSView *content = root.window ? root.window.contentView : root;
	if (!content)
		return nullptr;
	NSView *best = nil;
	long long bestScore = 0;
	std::function<void(NSView *)> walk = [&](NSView *v) {
		if (gpuView(v)) {
			const NSRect b = v.bounds;
			const long long area = (long long)b.size.width * (long long)b.size.height;
			const bool visible = !v.isHiddenOrHasHiddenAncestor && v.window.isVisible;
			const long long score = area + (visible ? (1LL << 40) : 0);
			if (area > 0 && (visible || allowHidden) && score > bestScore) {
				bestScore = score;
				best = v;
			}
		}
		for (NSView *s in v.subviews)
			walk(s);
	};
	walk(content);
	if (!best)
		return nullptr;
	QWidget *host = widgetFor(best);
	if (mixerOnly) {
		// A mixer view: made by SurfaceDriver ([v class], not object_getClass: once something observes
		// the view, KVO swaps in an NSKVONotifying_ subclass from Foundation), or on a mixer page
		// (WCOverviewTab MIXER1 / MIXER2 / ALL; the Channel page is a WCChannelTab).
		bool mixer = classImage([best class]).contains("SurfaceDriver", Qt::CaseInsensitive);
		for (QWidget *w = host; w && !mixer; w = w->parentWidget())
			mixer = qstrcmp(w->metaObject()->className(), "WCOverviewTab") == 0;
		if (!mixer)
			return nullptr;
	}
	return host;
}

/** eMotion's own window over a global rectangle, as an image (device pixels; dpr = pixels per point). */
QImage csMacGrab(QWidget *window, const QRect &area, double &dpr)
{
	NSWindow *win = viewOf(window).window;
	if (!win || area.isEmpty())
		return QImage();
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	CGImageRef img = CGWindowListCreateImage(CGRectMake(area.x(), area.y(), area.width(), area.height()), kCGWindowListOptionIncludingWindow,
						 (CGWindowID)win.windowNumber, kCGWindowImageBestResolution | kCGWindowImageBoundsIgnoreFraming);
#pragma clang diagnostic pop
	if (!img)
		return QImage();
	const size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
	QImage out(int(w), int(h), QImage::Format_ARGB32_Premultiplied);
	out.fill(Qt::black);
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(out.bits(), w, h, 8, size_t(out.bytesPerLine()), cs,
						 kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
	if (ctx) {
		CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
		CGContextRelease(ctx);
	}
	CGColorSpaceRelease(cs);
	CGImageRelease(img);
	dpr = area.width() > 0 ? double(w) / area.width() : 1.0;
	return out;
}

/** An overlay window that never takes the focus or the mouse from eMotion; hidden while another
 *  program is in front only when asked (the knob views; the lock image stays). */
void csMacPassive(QWidget *w, bool hideWhenInactive)
{
	NSWindow *win = viewOf(w).window;
	if (!win)
		return;
	win.ignoresMouseEvents = YES;
	win.hidesOnDeactivate = hideWhenInactive;
	if ([win isKindOfClass:[NSPanel class]])
		((NSPanel *)win).becomesKeyOnlyIfNeeded = YES;
}

/** Modifier keys and the left mouse button now: bit 0 Control, 1 Option, 2 Shift, 3 left button;
 *  from AppKit (NSEvent) or from CoreGraphics' combined session state. GUI thread. */
unsigned csMacKeys(bool appKit)
{
	unsigned s = 0;
	if (appKit) {
		const NSEventModifierFlags f = [NSEvent modifierFlags];
		s |= (f & NSEventModifierFlagControl) ? 1 : 0;
		s |= (f & NSEventModifierFlagOption) ? 2 : 0;
		s |= (f & NSEventModifierFlagShift) ? 4 : 0;
		s |= ([NSEvent pressedMouseButtons] & 1) ? 8 : 0;
	} else {
		const CGEventFlags f = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
		s |= (f & kCGEventFlagMaskControl) ? 1 : 0;
		s |= (f & kCGEventFlagMaskAlternate) ? 2 : 0;
		s |= (f & kCGEventFlagMaskShift) ? 4 : 0;
		s |= CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft) ? 8 : 0;
	}
	return s;
}

/** The native view tree of a window: class (superclasses), defining image, rectangle, hidden, Qt widget. */
QString csMacViewTree(QWidget *mainWnd)
{
	NSView *root = viewOf(mainWnd ? mainWnd->window() : nullptr);
	NSView *content = root.window ? root.window.contentView : root;
	QStringList lines;
	std::function<void(NSView *, int)> walk = [&](NSView *v, int depth) {
		if (lines.size() > 400)
			return;
		QString chain;
		for (Class c = object_getClass(v); c; c = class_getSuperclass(c)) {
			chain += (chain.isEmpty() ? "" : " < ") + QString::fromUtf8(class_getName(c));
			if (c == [NSView class])
				break;
		}
		const QRect r = globalRect(v);
		QWidget *w = QWidget::find(WId(v));
		lines << QString(depth * 2, ' ') + chain + " [" + classImage(object_getClass(v)) + "] " +
				 QString("%1,%2 %3x%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height()) + (v.isHidden ? " hidden" : "") +
				 (gpuView(v) ? " GPU" : "") + (v.layer ? QString(" layer=") + QString::fromUtf8(class_getName(object_getClass(v.layer))) : QString()) +
				 (w ? QString(" qt=%1 '%2'").arg(QString::fromLatin1(w->metaObject()->className()), w->objectName()) : QString());
		for (NSView *s in v.subviews)
			walk(s, depth + 1);
	};
	if (content)
		walk(content, 0);
	return lines.join('\n');
}
