// Qt's platform plug-in for VEL OS (M41): a QWindow is a wm window (user/wm.h): its pixels in wm's shared memory,
// its events from wm's descriptor (a QSocketNotifier), presented row ranges acked by wm. Fonts are FreeType's from
// /usr/share/fonts, the palette is VEL OS's theme (the `theme` setting), the clipboard is libvui's text file and a
// window's menu bar goes to the panel (WM_REQ_MENU, M37b).
// shortcut: no drag and drop, no cursor shapes, no HiDPI scale, and popups open where wm puts them (at the pointer);
// global positions are window-local, since wm does not tell a window where it is
#include <QtCore/QFile>
#include <QtCore/QMimeData>
#include <QtCore/QSocketNotifier>
#include <QtGui/QAccessible>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtGui/QPainter>
#include <QtGui/QPalette>
#include <QtGui/QWindow>
#include <QtGui/qpa/qplatformaccessibility.h>
#include <QtGui/qpa/qplatformbackingstore.h>
#include <QtGui/qpa/qplatformclipboard.h>
#include <QtGui/qpa/qplatformintegration.h>
#include <QtGui/qpa/qplatformintegrationplugin.h>
#include <QtGui/qpa/qplatformmenu.h>
#include <QtGui/qpa/qplatformscreen.h>
#include <QtGui/qpa/qplatformtheme.h>
#include <QtGui/qpa/qplatformwindow.h>
#include <QtGui/qpa/qwindowsysteminterface.h>
#include <QtGui/private/qfreetypefontdatabase_p.h>
#include <QtGui/private/qgenericunixeventdispatcher_p.h>
#include <fcntl.h>
#include <unistd.h>

extern "C" {
#include <velos/reader.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include <velos/wm.h>
}

QT_BEGIN_NAMESPACE

static bool first_taken; // fds 3-6 are the program's first window

// ---- keys: Linux key codes to Qt's ----
static int qt_key(int code, const QString &text)
{
    switch (code) {
    case 1: return Qt::Key_Escape;
    case 14: return Qt::Key_Backspace;
    case 15: return Qt::Key_Tab;
    case 28: case 96: return Qt::Key_Return;
    case 29: case 97: return Qt::Key_Control;
    case 42: case 54: return Qt::Key_Shift;
    case 56: case 100: return Qt::Key_Alt;
    case 57: return Qt::Key_Space;
    case 58: return Qt::Key_CapsLock;
    case 102: return Qt::Key_Home;
    case 103: return Qt::Key_Up;
    case 104: return Qt::Key_PageUp;
    case 105: return Qt::Key_Left;
    case 106: return Qt::Key_Right;
    case 107: return Qt::Key_End;
    case 108: return Qt::Key_Down;
    case 109: return Qt::Key_PageDown;
    case 110: return Qt::Key_Insert;
    case 111: return Qt::Key_Delete;
    }
    if (code >= 59 && code <= 68)
        return Qt::Key_F1 + code - 59;
    static const char row1[] = "qwertyuiop", row2[] = "asdfghjkl", row3[] = "zxcvbnm";
    if (code >= 16 && code <= 25) // letters by their place on a US keyboard, so Ctrl+C is C in any layout
        return Qt::Key_A + row1[code - 16] - 'a';
    if (code >= 30 && code <= 38)
        return Qt::Key_A + row2[code - 30] - 'a';
    if (code >= 44 && code <= 50)
        return Qt::Key_A + row3[code - 44] - 'a';
    if (code >= 2 && code <= 11)
        return code == 11 ? Qt::Key_0 : Qt::Key_1 + code - 2;
    return text.isEmpty() ? Qt::Key_unknown : text.at(0).toUpper().unicode();
}

// ---- the screen ----
// ---- the screen reader (M64) ----
// Qt's widgets tell what they are through QAccessible; the reader hears it as it hears libvui's (vui_describe).
// shortcut: the roles are in English; a catalogue in the Qt programs when one of ours is written with Qt
static bool reader_typed; // this key's character was said: not the one the cursor moved to as well
static bool reader_title; // the window's title was just said: its focus comes after, not instead

class VelosAccessibility : public QPlatformAccessibility
{
public:
    VelosAccessibility() { setActive(true); }
    static QString describe(QAccessibleInterface *i)
    {
        const QAccessible::State s = i->state();
        QString role, value = s.passwordEdit ? QString() : i->text(QAccessible::Value);
        switch (i->role()) {
        case QAccessible::Button: role = QStringLiteral("button"); break;
        case QAccessible::CheckBox: role = QStringLiteral("switch"); break;
        case QAccessible::RadioButton: role = QStringLiteral("choice"); break;
        case QAccessible::EditableText: role = s.passwordEdit ? QStringLiteral("password field") : QStringLiteral("text field"); break;
        case QAccessible::Slider: case QAccessible::SpinBox: case QAccessible::Dial: role = QStringLiteral("slider"); break;
        case QAccessible::ComboBox: case QAccessible::List: case QAccessible::Tree: case QAccessible::Table: role = QStringLiteral("list"); break;
        case QAccessible::PageTab: role = QStringLiteral("tab"); break;
        case QAccessible::MenuItem: case QAccessible::ButtonMenu: role = QStringLiteral("menu"); break;
        default: break;
        }
        if (s.checkable)
            value = s.checked ? QStringLiteral("On") : QStringLiteral("Off");
        QStringList parts { i->text(QAccessible::Name), role, value };
        parts.removeAll(QString());
        return parts.join(QStringLiteral(", "));
    }
    void notifyAccessibilityUpdate(QAccessibleEvent *e) override
    {
        QAccessibleInterface *i = e->accessibleInterface();
        if (!i || !i->isValid() || (e->type() != QAccessible::Focus && !i->state().focused))
            return;
        const bool secret = i->state().passwordEdit, text = i->role() == QAccessible::EditableText;
        QString say;
        char how = READER_NOW;
        switch (e->type()) {
        case QAccessible::Focus:
            say = describe(i);
            how = reader_title ? READER_THEN : READER_NOW;
            reader_title = false;
            break;
        case QAccessible::TextInserted:
            say = secret ? QStringLiteral("star") : character(static_cast<QAccessibleTextInsertEvent *>(e)->textInserted());
            reader_typed = true;
            break;
        case QAccessible::TextRemoved:
            say = secret ? QStringLiteral("star") : character(static_cast<QAccessibleTextRemoveEvent *>(e)->textRemoved());
            reader_typed = true;
            break;
        case QAccessible::TextCaretMoved:
            if (QAccessibleTextInterface *t = i->textInterface(); t && !reader_typed) {
                const int at = t->cursorPosition();
                say = secret ? QStringLiteral("star") : character(at < t->characterCount() ? t->text(at, at + 1) : QString());
            }
            break;
        case QAccessible::ValueChanged: case QAccessible::StateChanged:
            if (!text)
                say = describe(i);
            break;
        default: break;
        }
        if (!say.isEmpty())
            reader_send(how, say.toUtf8().constData());
    }

private:
    static QString character(const QString &s)
    {
        return s.isEmpty() ? QStringLiteral("empty") : s == QLatin1String(" ") ? QStringLiteral("space") : s == QLatin1String("\n") ? QStringLiteral("new line") : s;
    }
};

class VelosScreen : public QPlatformScreen
{
public:
    VelosScreen()
    {
        struct { uint32_t width, height, pitch, bpp; } fb = { 1024, 768, 0, 32 };
        int fd = open("/dev/fbinfo", O_RDONLY);
        if (fd >= 0) {
            if (read(fd, &fb, sizeof(fb)) != sizeof(fb))
                fb.width = 1024, fb.height = 768;
            close(fd);
        }
        rect = QRect(0, 0, int(fb.width), int(fb.height));
    }
    QRect geometry() const override { return rect; }
    int depth() const override { return 32; }
    QImage::Format format() const override { return QImage::Format_RGB32; }
    QSizeF physicalSize() const override { return QSizeF(rect.width() * 0.26, rect.height() * 0.26); } // ~96 dpi
    QRect rect;
};

class VelosMenuItem;

// ---- a window ----
class VelosWindow : public QPlatformWindow
{
public:
    explicit VelosWindow(QWindow *w) : QPlatformWindow(w) {}
    ~VelosWindow() override { close_wm(); }

    bool open_wm()
    {
        if (px)
            return true;
        if (!first_taken && wm_window_pixels(&(win = wm_first()), &size)) {
            first_taken = true;
        } else if (wm_open_window(&win) < 0) {
            return false;
        }
        px = wm_window_pixels(&win, &size);
        if (!px)
            return false;
        Qt::WindowType type = window()->type();
        if (type == Qt::Popup || type == Qt::ToolTip)
            wm_window_send(&win, WM_REQ_POPUP, 0, nullptr); // before the first present: no bar, at the pointer
        set_title();
        notifier = new QSocketNotifier(win.events, QSocketNotifier::Read);
        QObject::connect(notifier, &QSocketNotifier::activated, [this] { read_events(); });
        return true;
    }

    void close_wm()
    {
        delete notifier;
        notifier = nullptr;
        if (px) {
            munmap(px, size);
            px = nullptr;
            wm_close_window(&win);
        }
    }

    void set_title()
    {
        if (px)
            wm_window_send(&win, WM_REQ_TITLE, 0, window()->title().toUtf8().constData());
    }

    void setWindowTitle(const QString &) override { set_title(); }
    void setGeometry(const QRect &rect) override
    {
        QRect r = rect;
        QRect screen = this->screen()->geometry();
        r.setSize(r.size().boundedTo(screen.size()));
        QPlatformWindow::setGeometry(r);
        QWindowSystemInterface::handleGeometryChange(window(), r);
    }
    void setVisible(bool visible) override
    {
        if (visible && open_wm()) {
            QWindowSystemInterface::handleExposeEvent(window(), QRect(QPoint(), geometry().size()));
            if (window()->type() != Qt::Popup && window()->type() != Qt::ToolTip)
                QWindowSystemInterface::handleFocusWindowChanged(window(), Qt::ActiveWindowFocusReason);
        } else if (!visible) {
            close_wm(); // wm takes the window away when its descriptors close
            QWindowSystemInterface::handleExposeEvent(window(), QRegion());
        }
    }
    bool isExposed() const override { return px != nullptr; }
    WId winId() const override { return WId(this); }

    // the backing store's picture: rows [y0, y1) changed
    void present(const QImage &img, int y0, int y1)
    {
        if (!px)
            return;
        int w = qMin(img.width(), geometry().width()), h = qMin(img.height(), geometry().height());
        if (size_t(w) * h * 4 > size || w <= 0 || h <= 0)
            return;
        bool same = w == shown_w && h == shown_h;
        if (!same)
            y0 = 0, y1 = h;
        y0 = qBound(0, y0, h), y1 = qBound(y0, y1, h);
        for (int y = y0; y < y1; y++)
            memcpy(px + size_t(y) * w, img.constScanLine(y), size_t(w) * 4);
        wm_window_present_rows(&win, w, h, same ? y0 : 0, same ? y1 : 0);
        shown_w = w, shown_h = h;
    }

    // the window's menus, for the panel (WM_REQ_MENU)
    void send_menus(const QList<QPair<QString, VelosMenuItem *>> &items)
    {
        menu_items.clear();
        if (!open_wm())
            return;
        for (int i = 0; i < items.size(); i++) {
            struct wm_request r = { WM_REQ_MENU, 0, uint32_t(i), i == 0 ? 1u : 0u, 0, {} };
            QByteArray t = items[i].first.toUtf8();
            memcpy(r.text, t.constData(), qMin<qsizetype>(t.size(), sizeof(r.text) - 1));
            if (write(win.requests, &r, sizeof(r)) != sizeof(r))
                return;
            menu_items.append(items[i].second);
        }
        if (items.isEmpty()) {
            struct wm_request r = { WM_REQ_MENU, 0, 0, 1, 0, {} };
            if (write(win.requests, &r, sizeof(r)) != sizeof(r))
                return;
        }
    }

    void read_events();

    struct wm_window win = { -1, -1, -1, -1 };
    uint32_t *px = nullptr;
    size_t size = 0;
    int shown_w = 0, shown_h = 0;
    QSocketNotifier *notifier = nullptr;
    QList<VelosMenuItem *> menu_items;
    Qt::KeyboardModifiers mods;
    Qt::MouseButtons buttons;
};

// ---- menus: the panel shows them ----
class VelosMenuItem : public QPlatformMenuItem
{
public:
    void setTag(quintptr t) override { tag_ = t; }
    quintptr tag() const override { return tag_; }
    void setText(const QString &t) override { text = t; }
    void setIcon(const QIcon &) override {}
    void setMenu(QPlatformMenu *m) override { menu = m; }
    void setVisible(bool v) override { visible = v; }
    void setIsSeparator(bool s) override { separator = s; }
    void setFont(const QFont &) override {}
    void setRole(MenuRole) override {}
    void setCheckable(bool) override {}
    void setChecked(bool) override {}
#if QT_CONFIG(shortcut)
    void setShortcut(const QKeySequence &) override {}
#endif
    void setEnabled(bool e) override { enabled = e; }
    void setIconSize(int) override {}
    quintptr tag_ = 0;
    QString text;
    QPlatformMenu *menu = nullptr;
    bool visible = true, separator = false, enabled = true;
};

class VelosMenuBar;

class VelosMenu : public QPlatformMenu
{
public:
    void insertMenuItem(QPlatformMenuItem *item, QPlatformMenuItem *before) override
    {
        auto *i = static_cast<VelosMenuItem *>(item);
        qsizetype at = before ? items.indexOf(static_cast<VelosMenuItem *>(before)) : -1;
        items.insert(at < 0 ? items.size() : at, i);
        changed();
    }
    void removeMenuItem(QPlatformMenuItem *item) override { items.removeAll(static_cast<VelosMenuItem *>(item)); changed(); }
    void syncMenuItem(QPlatformMenuItem *) override { changed(); }
    void syncSeparatorsCollapsible(bool) override {}
    void setTag(quintptr t) override { tag_ = t; }
    quintptr tag() const override { return tag_; }
    void setText(const QString &t) override { text = t; changed(); }
    void setIcon(const QIcon &) override {}
    void setEnabled(bool e) override { enabled = e; }
    bool isEnabled() const override { return enabled; }
    void setVisible(bool v) override { visible = v; }
    QPlatformMenuItem *menuItemAt(int position) const override { return position >= 0 && position < items.size() ? items[position] : nullptr; }
    QPlatformMenuItem *menuItemForTag(quintptr tag) const override
    {
        for (auto *i : items)
            if (i->tag() == tag)
                return i;
        return nullptr;
    }
    QPlatformMenuItem *createMenuItem() const override { return new VelosMenuItem; }
    QPlatformMenu *createSubMenu() const override { return new VelosMenu; }
    void changed();
    quintptr tag_ = 0;
    QString text;
    bool enabled = true, visible = true;
    QList<VelosMenuItem *> items;
    VelosMenuBar *bar = nullptr;
};

class VelosMenuBar : public QPlatformMenuBar
{
public:
    void insertMenu(QPlatformMenu *menu, QPlatformMenu *before) override
    {
        auto *m = static_cast<VelosMenu *>(menu);
        m->bar = this;
        qsizetype at = before ? menus.indexOf(static_cast<VelosMenu *>(before)) : -1;
        menus.insert(at < 0 ? menus.size() : at, m);
        send();
    }
    void removeMenu(QPlatformMenu *menu) override { menus.removeAll(static_cast<VelosMenu *>(menu)); send(); }
    void syncMenu(QPlatformMenu *) override { send(); }
    void handleReparent(QWindow *w) override { window = w; send(); }
    QWindow *parentWindow() const override { return window; }
    QPlatformMenu *menuForTag(quintptr tag) const override
    {
        for (auto *m : menus)
            if (m->tag() == tag)
                return m;
        return nullptr;
    }
    QPlatformMenu *createMenu() const override { return new VelosMenu; }

    static QString plain(QString s) { return s.remove(QLatin1Char('&')); }

    void send()
    {
        if (!window || !window->handle())
            return;
        QList<QPair<QString, VelosMenuItem *>> list;
        for (auto *m : menus)
            if (m->visible)
                for (auto *i : m->items)
                    if (i->visible && !i->separator && i->enabled && !i->menu)
                        list.append({ plain(m->text) + QLatin1Char('\t') + plain(i->text), i });
        static_cast<VelosWindow *>(window->handle())->send_menus(list);
    }
    QList<VelosMenu *> menus;
    QWindow *window = nullptr;
};

void VelosMenu::changed()
{
    if (bar)
        bar->send();
}

// ---- events ----
void VelosWindow::read_events()
{
    struct wm_event e;
    QWindow *w = window();
    while (px && wm_window_event(&win, &e)) {
        e.text[sizeof(e.text) - 1] = 0;
        switch (e.type) {
        case WM_KEY: {
            if (e.b) // the screen reader (below): a key stops what it says
                reader_send(READER_STOP, ""), reader_typed = false;
            QString text = e.c == 1 ? QString::fromUtf8(e.text) : QString();
            Qt::KeyboardModifier m = Qt::NoModifier;
            if (e.a == 29 || e.a == 97)
                m = Qt::ControlModifier;
            else if (e.a == 42 || e.a == 54)
                m = Qt::ShiftModifier;
            else if (e.a == 56 || e.a == 100)
                m = Qt::AltModifier;
            mods = e.b ? mods | m : mods & ~m;
            if (e.a == 0) { // the input method's commit (M39b)
                QWindowSystemInterface::handleKeyEvent(w, QEvent::KeyPress, 0, Qt::NoModifier, text);
                break;
            }
            if (mods & (Qt::ControlModifier | Qt::AltModifier) || (!text.isEmpty() && text.at(0).unicode() < 0x20))
                text.clear();
            QWindowSystemInterface::handleKeyEvent(w, e.b ? QEvent::KeyPress : QEvent::KeyRelease, qt_key(e.a, text), mods, text);
            break;
        }
        case WM_POINTER: {
            if (e.a < 0) {
                QWindowSystemInterface::handleLeaveEvent(w);
                break;
            }
            static const Qt::MouseButton order[] = { Qt::LeftButton, Qt::RightButton, Qt::MiddleButton };
            Qt::MouseButtons now;
            for (int i = 0; i < 3; i++)
                if (e.c & (1 << i))
                    now |= order[i];
            QPointF at(e.a, e.b);
            Qt::MouseButtons diff = now ^ buttons;
            if (!diff)
                QWindowSystemInterface::handleMouseEvent(w, at, at, now, Qt::NoButton, QEvent::MouseMove, mods);
            for (Qt::MouseButton b : order)
                if (diff & b)
                    QWindowSystemInterface::handleMouseEvent(w, at, at, now, b, now & b ? QEvent::MouseButtonPress : QEvent::MouseButtonRelease, mods);
            buttons = now;
            break;
        }
        case WM_SCROLL:
            QWindowSystemInterface::handleWheelEvent(w, QPointF(e.b, e.c), QPointF(e.b, e.c), QPoint(), QPoint(0, e.a * 120), mods);
            break;
        case WM_CLOSE:
            QWindowSystemInterface::handleCloseEvent(w);
            break;
        case WM_RESIZE: {
            QRect r(geometry().topLeft(), QSize(e.a, e.b));
            QPlatformWindow::setGeometry(r);
            QWindowSystemInterface::handleGeometryChange(w, r);
            QWindowSystemInterface::handleExposeEvent(w, QRect(QPoint(), r.size()));
            break;
        }
        case WM_FOCUS:
            if (e.a && w->type() != Qt::Popup)
                reader_send(READER_NOW, w->title().toUtf8().constData()), reader_title = true;
            if (w->type() != Qt::Popup)
                QWindowSystemInterface::handleFocusWindowChanged(e.a ? w : nullptr, Qt::ActiveWindowFocusReason);
            if (!e.a)
                mods = Qt::NoModifier;
            break;
        case WM_MENU:
            if (e.c == 1 && e.a >= 0 && e.a < menu_items.size())
                emit menu_items[e.a]->activated();
            break;
        case WM_RELOAD:
            QWindowSystemInterface::handleThemeChange();
            break;
        }
    }
    QWindowSystemInterface::flushWindowSystemEvents();
}

// ---- the backing store ----
class VelosBackingStore : public QPlatformBackingStore
{
public:
    using QPlatformBackingStore::QPlatformBackingStore;
    QPaintDevice *paintDevice() override { return &image; }
    void resize(const QSize &size, const QRegion &) override
    {
        if (image.size() != size)
            image = QImage(size, QImage::Format_RGB32);
    }
    void flush(QWindow *w, const QRegion &region, const QPoint &offset) override
    {
        auto *pw = static_cast<VelosWindow *>(w->handle());
        if (!pw)
            return;
        QRect r = region.boundingRect().translated(offset);
        if (offset.isNull() && w == window())
            pw->present(image, r.top(), r.bottom() + 1);
        else // a child window: its part of the picture
            pw->present(image.copy(QRect(offset, w->size())), 0, w->height());
    }
    QImage toImage() const override { return image; }
    QImage image;
};

// ---- the clipboard: libvui's (/tmp/clipboard-<uid>, text) ----
class VelosClipboard : public QPlatformClipboard
{
public:
    static QString path() { return QStringLiteral("/tmp/clipboard-%1").arg(getuid()); }
    QMimeData *mimeData(QClipboard::Mode mode) override
    {
        if (mode != QClipboard::Clipboard)
            return nullptr;
        QFile f(path());
        data.setText(f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.read(64 * 1024)) : QString());
        return &data;
    }
    void setMimeData(QMimeData *d, QClipboard::Mode mode) override
    {
        if (mode != QClipboard::Clipboard)
            return;
        QFile f(path());
        if (d && d->hasText() && f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            f.write(d->text().toUtf8().left(64 * 1024));
        }
        delete d;
        emitChanged(mode);
    }
    bool supportsMode(QClipboard::Mode mode) const override { return mode == QClipboard::Clipboard; }
    QMimeData data;
};

// ---- the theme: VEL OS's colours ----
class VelosTheme : public QPlatformTheme
{
public:
    VelosTheme() { load(); }
    void load()
    {
        char name[32];
        vel_setting("theme", name, sizeof(name), "dark");
        const struct vel_theme *t = vel_theme_named(name);
        auto c = [](uint32_t rgb) { return QColor(QRgb(0xFF000000 | rgb)); };
        pal = QPalette(c(t->text), c(t->window));
        pal.setColor(QPalette::Window, c(t->window));
        pal.setColor(QPalette::WindowText, c(t->text));
        pal.setColor(QPalette::Base, c(t->content_dark));
        pal.setColor(QPalette::AlternateBase, c(t->current_line));
        pal.setColor(QPalette::Text, c(t->text));
        pal.setColor(QPalette::Button, c(t->tile));
        pal.setColor(QPalette::ButtonText, c(t->text));
        pal.setColor(QPalette::Highlight, c(t->accent));
        pal.setColor(QPalette::HighlightedText, c(qGray(t->accent) > 140 ? 0x101010 : 0xFFFFFF));
        pal.setColor(QPalette::ToolTipBase, c(t->menu));
        pal.setColor(QPalette::ToolTipText, c(t->text));
        pal.setColor(QPalette::PlaceholderText, c(t->text_muted));
        pal.setColor(QPalette::Mid, c(t->outline));
        pal.setColor(QPalette::Light, c(t->hover));
        pal.setColor(QPalette::Dark, c(t->outline));
        pal.setColor(QPalette::Disabled, QPalette::Text, c(t->text_faint));
        pal.setColor(QPalette::Disabled, QPalette::WindowText, c(t->text_faint));
        pal.setColor(QPalette::Disabled, QPalette::ButtonText, c(t->text_faint));
        dark = qGray(t->window) < 128;
    }
    const QPalette *palette(Palette type) const override { return type == SystemPalette ? &pal : nullptr; }
    Qt::ColorScheme colorScheme() const override { return dark ? Qt::ColorScheme::Dark : Qt::ColorScheme::Light; }
    QPlatformMenuBar *createPlatformMenuBar() const override { return new VelosMenuBar; }
    QPlatformMenu *createPlatformMenu() const override { return nullptr; } // QMenu's own popups
    QVariant themeHint(ThemeHint hint) const override
    {
        if (hint == StyleNames)
            return QStringList{ QStringLiteral("Fusion") };
        return QPlatformTheme::themeHint(hint);
    }
    QPalette pal;
    bool dark = true;
};

// ---- the integration ----
class VelosIntegration : public QPlatformIntegration
{
public:
    VelosIntegration()
    {
        if (qEnvironmentVariableIsEmpty("QT_QPA_FONTDIR"))
            qputenv("QT_QPA_FONTDIR", "/usr/share/fonts");
        screen = new VelosScreen;
        QWindowSystemInterface::handleScreenAdded(screen);
    }
    ~VelosIntegration() override { QWindowSystemInterface::handleScreenRemoved(screen); }
    bool hasCapability(Capability cap) const override
    {
        return cap == ThreadedPixmaps || cap == MultipleWindows || cap == NonFullScreenWindows || cap == WindowManagement;
    }
    QPlatformWindow *createPlatformWindow(QWindow *window) const override
    {
        auto *w = new VelosWindow(window);
        QRect r = window->geometry();
        if (r.width() <= 0 || r.height() <= 0)
            r.setSize(QSize(320, 240));
        w->setGeometry(r);
        return w;
    }
    QPlatformBackingStore *createPlatformBackingStore(QWindow *window) const override { return new VelosBackingStore(window); }
    QAbstractEventDispatcher *createEventDispatcher() const override { return createUnixEventDispatcher(); }
    QPlatformFontDatabase *fontDatabase() const override { return &fonts; }
    QPlatformClipboard *clipboard() const override { return &clip; }
    QPlatformAccessibility *accessibility() const override { return &reader; }
    QStringList themeNames() const override { return { QStringLiteral("velos") }; }
    QPlatformTheme *createPlatformTheme(const QString &) const override { return new VelosTheme; }
    VelosScreen *screen;
    mutable QFreeTypeFontDatabase fonts;
    mutable VelosClipboard clip;
    mutable VelosAccessibility reader;
};

class VelosIntegrationPlugin : public QPlatformIntegrationPlugin
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QPlatformIntegrationFactoryInterface_iid FILE "velos.json")
public:
    QPlatformIntegration *create(const QString &key, const QStringList &) override
    {
        return key.compare(QLatin1String("velos"), Qt::CaseInsensitive) == 0 ? new VelosIntegration : nullptr;
    }
};

QT_END_NAMESPACE

#include "velos.moc"
