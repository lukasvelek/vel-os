#pragma once
// libvui: a small widget toolkit over the window server's protocol (wm.h). wm stays a pixel
// compositor: each program draws its own widgets into its window buffer. Installed as
// <velos/vui.h> with libvui.a (link it before libc); include <velos/wm.h> too if you use
// wm_event.
//
//   vui_window *win = vui_window_new("Login", 260, 0);     // height 0: as tall as the widgets
//   vui_widget *root = vui_root(win);                       // a vertical box
//   vui_label(root, "Password:");
//   vui_widget *pw = vui_textbox(root, 20);
//   vui_textbox_set_password(pw, true);
//   vui_button(root, "Log in", on_login, NULL);
//   return vui_run(win);                                    // the event loop; 0 when it ends
//
// Widgets form a retained tree. Every widget, built in or yours, is a struct that starts with a
// vui_widget and has four operations (struct vui_ops): measure (preferred size), layout (place
// the children), draw and event. Changing a widget invalidates the part of the window it covers;
// vui_run (or vui_update) draws only that and presents only the rows it touches.
// Coordinates are window pixels. Text is UTF-8, drawn in TrueType (Noto Sans, 13 pixels, lines of
// VUI_FONT_H = 16) when /usr/share/fonts has it (or DejaVu Sans), else in Flanterm's 8x16 bitmap font (ASCII).
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct wm_event;
typedef struct vui_widget vui_widget;
typedef struct vui_window vui_window;
typedef void (*vui_callback)(vui_widget *w, void *ctx);          // a widget's callback
typedef void (*vui_window_cb)(vui_window *win, void *ctx);       // a window's (close box, timers)

#define VUI_FONT_W 8
#define VUI_FONT_H 16

// ---- events a widget's `event` op gets ----
enum { VUI_KEY = 1,        // a key press (not releases, and not Tab: that moves the focus)
       VUI_POINTER_DOWN,   // a button went down over the widget (it then gets the pointer until the button is up)
       VUI_POINTER_UP,
       VUI_POINTER_MOVE,   // over the widget, or any move while it has the pointer
       VUI_POINTER_LEAVE,
       VUI_SCROLL };       // the wheel turned over the widget (or a child that didn't use it): `delta` notches, up positive
enum { VUI_SHIFT = 1, VUI_CTRL = 2, VUI_ALT = 4 };
struct vui_event {
    int type;
    int x, y;    // pointer events: the position in the window
    int button;  // pointer events: 0 left, 1 right, 2 middle
    int clicks;  // VUI_POINTER_DOWN: 1, or 2 for the second press of a double click (close in time and place)
    int delta;   // VUI_SCROLL
    int key;     // VUI_KEY: the Linux key code
    int ch;      // VUI_KEY: the character it types in wm's layout (a Unicode code point) or 0, whatever Ctrl and Alt are doing
    int mods;    // VUI_KEY, VUI_SCROLL: VUI_SHIFT | VUI_CTRL | VUI_ALT
};

// Linux key codes the toolkit knows about, for `key`
enum { VUI_KEY_ESC = 1, VUI_KEY_BACKSPACE = 14, VUI_KEY_TAB = 15, VUI_KEY_ENTER = 28, VUI_KEY_SPACE = 57,
       VUI_KEY_HOME = 102, VUI_KEY_UP = 103, VUI_KEY_LEFT = 105, VUI_KEY_RIGHT = 106, VUI_KEY_END = 107,
       VUI_KEY_DOWN = 108, VUI_KEY_DELETE = 111 };

// ---- translations (M63) ----
// The text in the user's language: $LANG (wm sets it from the `language` setting) picks /usr/share/locale/LANG/vel.po,
// one catalogue for all of VEL OS. A text it lacks comes back as it is, in English. The result stays valid.
const char *vui_tr(const char *text);
const char *vui_trn(const char *one, const char *many, long n); // the plural form for n; both hold the same %d
bool vui_week_sunday(void);     // $LANG's region starts the week on Sunday, not Monday
char *vui_decimal(char *text);  // text with its decimal point as the language has it (a comma in Czech)
bool vui_rtl(void);             // the language runs right to left: the layout is mirrored
int vui_cut_off(vui_widget *w); // how many labels, buttons and checkboxes under w are narrower than their text (tests)
#define _(text) vui_tr(text)
#define N_(text) text           // marks a text for tools/po-check.py that is translated where it is used

// ---- the screen reader (M64) ----
// The built-in widgets describe themselves (a control takes its name from the label before it), and libvui tells the
// reader about the focus, typed keys and changes. A widget of yours, or a button with only a picture, needs vui_name.
void vui_name(vui_widget *w, const char *name);
void vui_describe(vui_widget *w, char *out, size_t n); // "Volume, slider, 40"; "" for what has nothing to say (a box)
void vui_say(const char *text, int n); // n bytes, now, in place of what is being said: a line or character of a text
void vui_say_more(vui_widget *w, const char *text); // after what is being said, while w has the keys (the terminal's output)
                                       // the user moved to. Not a password.

// ---- widgets ----
struct vui_ops {
    // the preferred size (children, if any, are measured with vui_measure first)
    void (*measure)(vui_widget *w, int *width, int *height);
    // w->x, y, w, h are set: place the children with vui_place (may be NULL)
    void (*layout)(vui_widget *w);
    // draw w itself (not its children) with the vui_fill/vui_frame/vui_text calls; it is clipped
    // to what needs redrawing, and the background under w is already there (a box paints it)
    void (*draw)(vui_widget *w);
    // returns 1 if the event was used (may be NULL)
    int (*event)(vui_widget *w, const struct vui_event *e);
    void (*destroy)(vui_widget *w); // frees what w owns (not w itself)
};

enum { VUI_FOCUSABLE = 1, // Tab stops here and a click gives it the keys
       VUI_EXPAND = 2,    // takes the space left over in its box (shared with other expanding widgets)
       VUI_WANTS_TAB = 4, // Tab and Shift+Tab are keys for it while it has the focus, not a move of the focus
       VUI_HIDDEN = 8,    // (M32b) not measured, placed, drawn, hit or given the focus, with everything under it
       VUI_CLIP = 16,   // (M32b) what is under it is drawn only inside its box (a scroll area)
       VUI_DISABLED = 32 }; // vui_enable: Tab passes it

struct vui_widget {
    const struct vui_ops *ops;
    vui_window *win;
    vui_widget *parent, *first, *last, *next; // children in order
    int x, y, w, h;   // where it is, set by layout
    int pw, ph;       // what measure said
    unsigned flags;
    int cursor;       // the pointer's shape over it: 0 arrow, 1 text (wm.h's WM_CURSOR_*)
    char *name;       // (M64) what the screen reader calls it, or NULL: vui_name
    char *tip;        // (M32b) its tooltip, or NULL: vui_tooltip
};

// a widget of yours: `w` is zeroed memory of your struct (calloc) that starts with a vui_widget;
// it joins parent's children. Free it with vui_destroy.
void vui_widget_init(vui_widget *w, vui_widget *parent, const struct vui_ops *ops);
void vui_destroy(vui_widget *w);                  // w and everything under it leave the tree and are freed
void vui_measure(vui_widget *w);                  // measure op into w->pw, w->ph
void vui_place(vui_widget *w, int x, int y, int width, int height); // set its box and run its layout
void vui_invalidate(vui_widget *w);               // redraw it
void vui_invalidate_rect(vui_widget *w, int x, int y, int width, int height); // only that part of its window
void vui_changed(vui_widget *w);                  // its content changed: measures again, and lays out if its size did
void vui_focus(vui_widget *w);                    // gives it the keys (it must be focusable)
bool vui_has_focus(vui_widget *w);                // it has the keys, and the window is on top

// ---- built in ----
vui_widget *vui_root(vui_window *win);            // the window's vertical box
// Turns a button off (drawn faint, no clicks, no keys) or on again: for what can't work now.
void vui_enable(vui_widget *button, bool on);
// A button that shows an icon (vui_icon's names); `text` is its tooltip and its name for the screen reader. In a toolbar it
// has no face until the pointer is on it.
vui_widget *vui_tool(vui_widget *parent, const char *text, const char *icon, vui_callback on_click, void *ctx);
// A toolbar in the place of the title bar: call it before the window has any widget. It returns a horizontal box for buttons,
// beside the window controls; vui_root is then what is under it. A press where there is no button moves the window.
vui_widget *vui_toolbar(vui_window *win);
void vui_toolbar_title(vui_widget *toolbar);      // the window's title, where the bar stretches: what comes after it is at the right
vui_widget *vui_vbox(vui_widget *parent);         // children top to bottom, each as wide as the box
vui_widget *vui_hbox(vui_widget *parent);         // children left to right, each as tall as the box
void vui_box_set(vui_widget *box, int padding, int spacing); // default 8 and 6
void vui_box_least(vui_widget *box, int height); // it is at least so high
void vui_expand(vui_widget *w);                   // w.flags |= VUI_EXPAND
// a colour by its name in the palette (theme.h), so it follows the theme: vui_box_colour(box, VUI_COLOUR(chrome))
#define VUI_COLOUR(name) (int)offsetof(struct vel_theme, name)
void vui_box_colour(vui_widget *box, int colour);
vui_widget *vui_line(vui_widget *parent, int colour); // 1 px across a vertical box
vui_widget *vui_gap(vui_widget *parent, int size);    // so many empty pixels between a box's children

vui_widget *vui_label(vui_widget *parent, const char *text);
void vui_label_set_text(vui_widget *label, const char *text);
void vui_label_look(vui_widget *label, int style, int colour); // VUI_STRONG and so on, VUI_COLOUR(name)
void vui_label_centre(vui_widget *label);         // its lines are in the middle of it
void vui_wrap(char *out, size_t size, const char *text, int style, int width); // text with new lines between its words, so none is wider

vui_widget *vui_button(vui_widget *parent, const char *text, vui_callback on_click, void *ctx);
void vui_button_set_default(vui_widget *button); // the dialog's default: ACCENT_ON
void vui_button_set_text(vui_widget *button, const char *text);
void vui_button_key(vui_widget *button, int colour); // a round key of a keypad, with that face: VUI_COLOUR(name) or VUI_ORANGE
#define VUI_ORANGE -2
void vui_button_icon(vui_widget *button, const char *icon); // one of icons.h's in the place of its text, which becomes its tooltip

// One of n items: a button with the chosen one's text that opens a menu of them; on_change runs when another is picked.
// The items are copied, each as _() gives it
vui_widget *vui_choice(vui_widget *parent, const char *const *items, int n, int selected, vui_callback on_change, void *ctx);
int vui_choice_selected(vui_widget *choice);

vui_widget *vui_checkbox(vui_widget *parent, const char *text, bool checked, vui_callback on_toggle, void *ctx);
bool vui_checkbox_checked(vui_widget *checkbox);
void vui_checkbox_set(vui_widget *checkbox, bool checked); // does not call on_toggle (drawn as UI.md's toggle, right of the text)

// A slider from min to max (M37a); on_change runs as it moves (arrow keys move it a twentieth)
vui_widget *vui_slider(vui_widget *parent, int min, int max, int value, vui_callback on_change, void *ctx);
int vui_slider_value(vui_widget *slider);
void vui_slider_set(vui_widget *slider, int value); // does not call on_change

vui_widget *vui_textbox(vui_widget *parent, int columns); // a line of text, columns wide at least
void vui_textbox_set_password(vui_widget *tb, bool password); // shows * for each character
const char *vui_textbox_text(vui_widget *tb);
void vui_textbox_set_text(vui_widget *tb, const char *text);
void vui_textbox_placeholder(vui_widget *tb, const char *text, bool search); // shown while empty; a search icon before it
void vui_textbox_on_enter(vui_widget *tb, vui_callback cb, void *ctx);
void vui_textbox_on_change(vui_widget *tb, vui_callback cb, void *ctx);

// A folder's path in pieces to click ("…" is what there is no room for). A click beside them or on the last one, Enter and
// Ctrl+L make it a text field: a path from /, from ~ or from this folder; Esc gives up. go opens dir (absolute, no links in
// it), puts the focus where it belongs and calls vui_pathbar_set; name: a file in it was typed, else NULL. false: errno
// says why not. new_too: the file may be one that does not exist. One in a window.
typedef bool (*vui_path_go)(const char *dir, const char *name, void *ctx);
vui_widget *vui_pathbar(vui_widget *parent, bool new_too, vui_path_go go, void *ctx);
void vui_pathbar_set(vui_widget *bar, const char *path); // the path it has already: what is being typed stays
// While a path is typed, what its folder has that begins like it is in a popup under it: Up and Down choose, Tab completes
// (the first one, when none is chosen), Enter and a click open. The popup, or NULL, and its row i, or NULL:
vui_window *vui_pathbar_popup(vui_widget *bar);
const char *vui_pathbar_suggested(vui_widget *bar, int i);

// The text clipboard the textboxes use (Ctrl+C, Ctrl+X, Ctrl+V, Ctrl+A): a file in /tmp that all of a
// user's programs share. get returns a malloc'd string (empty if there is none).
void vui_clipboard_set(const char *text);
char *vui_clipboard_get(void);

// Desktop integration (M32b).
// An image on the clipboard too (0x00RRGGBB rows); get returns malloc'd pixels, or NULL if there is none.
void vui_clipboard_set_image(const uint32_t *pixels, int width, int height);
uint32_t *vui_clipboard_get_image(int *width, int *height);
// Other data by MIME type ("text/html"): get returns a malloc'd copy (with a 0 after it), or NULL if there is none.
void vui_clipboard_set_data(const char *mime, const void *data, size_t len);
void *vui_clipboard_get_data(const char *mime, size_t *len);
// File associations: the program for a file by its extension, from /usr/share/associations; "edit" if none matches.
// vui_open_file starts it with the file through wm (0, or -1).
const char *vui_association(const char *path);
int vui_open_file(const char *path);
// M54a: app bundles, NAME.app folders in /Applications (everyone's) and ~/Applications with an Info file of key=value
// lines: id (org.example.name), name, version, exec (the program's path in the bundle), types (extensions it opens,
// space separated), feed (where updates are announced, M54c), icon (a picture's path in the bundle, share/icon.png if it says
// nothing; vui_icon draws it by the bundle's path) and permissions (M54c: network, files). A bundle's types count
// where /usr/share/associations names none; bundles start through /bin/velrun, which applies the permissions.
struct vui_bundle
{
    char path[256], id[64], name[64], version[32], exec[320], types[128], feed[256], permissions[128]; // exec: absolute
};
int vui_bundles(struct vui_bundle *out, int max); // how many were found
// An image file made small, at most size on a side: malloc'd 0xAARRGGBB rows, or NULL. /bin/thumb decodes it in a sandbox (M38a)
uint32_t *vui_thumbnail(const char *file, int size, int *w, int *h);
// For a program that draws its first window itself (over <velos/wm.h>) and wants only libvui's dialogs, before the first
// (M34a: the browser). Run one with vui_run(dialog), then vui_window_close(dialog).
void vui_first_window_taken(void);
// Dialogs are windows of the program (they need vui_run to run) and return NULL if wm refuses another window.
vui_window *vui_message_box(const char *title, const char *text); // the text and an OK button
// A menu: a popup (wm's WM_REQ_POPUP) that gets the pointer and the keys. A pick (the button released on an item, or
// Enter) closes it and calls cb (once) with the item's id; a click elsewhere or Escape closes it and calls nothing.
typedef void (*vui_menu_cb)(int id, void *ctx);
enum { VUI_MENU_SECTION = 1, VUI_MENU_DISABLED = 2, VUI_MENU_CHECKED = 4, VUI_MENU_MUTED = 8 };
struct vui_menu_item
{
    const char *text;   // NULL: a separator
    int id;
    unsigned flags;     // a small label over a group, one that can't be picked, a check mark, a faded one
    const char *keys;   // its shortcut, "Ctrl Q", or NULL
    const char *icon;   // icons.h, or NULL
    const char *badge;  // "2 updates", or NULL
    const struct vui_menu_item *sub; // a submenu of nsub items, or NULL
    int nsub;
};
// The items are copied. It opens by the rectangle (x, y, w, h) of window `from`: `side` 'b' under it (over it if there is
// no room), 'r' beside it, 'a' over its middle; from = NULL: at the pointer
vui_window *vui_menu_open(vui_window *from, int x, int y, int w, int h, char side, const struct vui_menu_item *items, int count,
                          vui_menu_cb cb, void *ctx);
void vui_menu_on_close(vui_window *menu, vui_window_cb cb, void *ctx); // cb runs when it closes, before a pick's
// A menu at the pointer from texts, each an item whose id is its index: "Save\tCtrl S" has a shortcut, and one that
// starts with "-" has a separator before it. Mark the text alone: "-" N_("Save") "\tCtrl S"
vui_window *vui_menu(const char *title, const char *const *items, int count, vui_menu_cb cb, void *ctx);
// Fills out (room for 2 * count) with the items such texts mean; how many. They point into a buffer the next call reuses
int vui_menu_items(const char *const *texts, int count, struct vui_menu_item *out);
// A text or an icon that opens a menu when it is pressed (the panel's items): `open` makes it with vui_menu_under. While
// one is open, the pointer over another of the window's opens that one's instead. style: VUI_STRONG is TEXT_STRONG, the
// others TEXT_SECONDARY
typedef vui_window *(*vui_menu_opener)(vui_widget *button, void *ctx);
vui_widget *vui_menu_button(vui_widget *parent, int style, const char *text, const char *icon, vui_menu_opener open, void *ctx);
void vui_menu_button_set(vui_widget *button, const char *text, const char *icon);
void vui_menu_button_lead(vui_widget *button, const char *lead); // a text before its own, in TEXT_SECONDARY; "": none
void vui_menu_button_press(vui_widget *button); // opens or closes it, as a click does
vui_window *vui_menu_under(vui_widget *button, const struct vui_menu_item *items, int count, vui_menu_cb cb, void *ctx);
vui_window *vui_popup_under(vui_widget *button); // the same for other widgets than a menu: an empty popup to fill
// A menu bar (M32b): menus of texts as vui_menu's (static arrays), calling cb with the index. The panel shows them while
// the window has the keys (M37b); without a panel the window has a row of buttons.
vui_widget *vui_menubar(vui_widget *parent);
vui_widget *vui_menubar_add(vui_widget *bar, const char *label, const char *const *items, int count, vui_menu_cb cb, void *ctx);
vui_window *vui_menubar_menu(void); // the menu opened last, for tests

// the name calls cb with the full path (once), then the dialog closes; Cancel and the close box call nothing.
// `filter` is a list of suffixes separated by spaces (".png .jpg") that the files shown must end in, or NULL for all
// of them; folders always show. vui_filter_match tells whether a name passes.
bool vui_filter_match(const char *filter, const char *name);
typedef void (*vui_path_cb)(const char *path, void *ctx);
vui_window *vui_file_dialog(const char *title, bool save, const char *dir, const char *filter, vui_path_cb cb, void *ctx);
void vui_file_dialog_name(vui_window *dialog, const char *name); // right after vui_file_dialog: the name it suggests
// Modal dialogs (M32b): while a message box, confirm or file dialog of this program is open, its other windows get no
// pointer, key, wheel or drop events. vui_confirm has the buttons Cancel and action (what happens: "Delete"); Enter
// and Esc press Cancel, and action calls yes(ctx); the file dialog asks before it chooses a file that
// exists (Save As). shortcut: the blocked windows are not raised over the dialog.
vui_window *vui_confirm(const char *title, const char *text, const char *action, void (*yes)(void *ctx), void *ctx);
// M43: asks which printer (an ipp:// URI, $PRINTER or /etc/printer filled in); Print calls cb with it. Modal too
vui_window *vui_print_dialog(const char *title, vui_path_cb cb, void *ctx);
vui_window *vui_modal_window(void); // the dialog that blocks the others, or NULL

// Tabs (M32b): UI.md's strip of tabs over pages, one page shown. vui_tabs_add returns the page, a vertical box to fill
// (NULL after 16). A click on a tab, or vui_tabs_select, shows its page; with vui_tabs_on_close each has a ×.
vui_widget *vui_tabs(vui_widget *parent);
vui_widget *vui_tabs_add(vui_widget *tabs, const char *name);
int vui_tabs_selected(vui_widget *tabs);
void vui_tabs_select(vui_widget *tabs, int index);
void vui_tabs_on_close(vui_widget *tabs, void (*cb)(vui_widget *tabs, int index, void *ctx), void *ctx);
// the same tab for a program that keeps its own (28 px high)
enum { VUI_TAB_SHOWN = 1, VUI_TAB_UNSAVED = 2, VUI_TAB_CLOSES = 4, VUI_TAB_CLOSE_HOT = 8 };
int vui_tab_width(const char *name);
void vui_tab_draw(vui_window *win, int x, int y, const char *name, int state);
bool vui_tab_close_at(const char *name, int dx); // whether its × is at dx from its left
// A scroll area `height` pixels tall: returns the vertical box to put widgets in, which may be taller; the wheel over
// the area scrolls it (a widget that scrolls itself, like a list, gets the wheel first)
vui_widget *vui_scroll(vui_widget *parent, int height);
int vui_scroll_offset(vui_widget *content); // how far its content is scrolled up, in pixels
// A tooltip: the text shows over the widget after the pointer rests on it (or what is in it) for 600 ms
void vui_tooltip(vui_widget *w, const char *text);
const char *vui_tooltip_shown(vui_window *win); // its text while one is showing, else NULL
// The scale (M32c, `scale` in the settings; M37e): the scale in percent (100, 125, 150 or 200): fonts are drawn at that size and every logical pixel is that much
// bigger on the screen; widgets and programs keep working in logical pixels
int vui_scale(void);
void vui_scale_set(int percent); // saves it, applies it to this program's windows and tells the others (WM_REQ_RELOAD)
struct vel_theme;
const struct vel_theme *vui_palette(void); // the desktop palette in use (theme.h)
// Themes (M32c): "light", "dark" or (M37e) "contrast", `theme` in the settings; every libvui program follows a change (WM_RELOAD).
void vui_theme_set(const char *name);

vui_widget *vui_list(vui_widget *parent, int rows, vui_callback on_select, void *ctx); // `rows` visible at a time
int vui_list_add(vui_widget *list, const char *text);   // returns its index
void vui_list_sidebar(vui_widget *list);                // looks like UI.md's sidebar: 170 wide, rows of 30. Under a toolbar it goes up to
                                                        // the window's top: give its box and vui_root no padding
int vui_list_heading(vui_widget *list, const char *text); // a row that names those under it and can't be selected; returns its index
void vui_list_icon(vui_widget *list, int index, const char *icon); // icons.h; the name is kept, not copied
// Columns under a row of headings that stays when the list scrolls: a row's cells have a tab between them. width 0: the
// room the others leave (one column); numbers: at the column's end. columns must stay valid (a static array)
struct vui_column { const char *title; int width; bool numbers; };
void vui_list_columns(vui_widget *list, const struct vui_column *columns, int count);
void vui_list_clear(vui_widget *list);
int vui_list_count(vui_widget *list);
const char *vui_list_item(vui_widget *list, int index);
void vui_list_on_activate(vui_widget *list, vui_callback cb, void *ctx); // double click or Enter on the selected row
int vui_list_selected(vui_widget *list);                // -1: none
int vui_list_at(vui_widget *list, int y);               // the row at a pointer's y, -1: none
void vui_list_select(vui_widget *list, int index);      // does not call on_select

// Raw pixels and events, for programs that paint. The canvas keeps its own width x height pixels
// (0x00RRGGBB, cleared to white): draw into them and call vui_canvas_invalidate for the changed
// part. Pointer events arrive with x, y relative to the canvas, keys too (it is focusable).
// A canvas gets the pointer from button down to button up, wherever it goes.
typedef void (*vui_canvas_event)(vui_widget *canvas, const struct vui_event *e, void *ctx);
vui_widget *vui_canvas(vui_widget *parent, int width, int height, vui_canvas_event on_event, void *ctx);
uint32_t *vui_canvas_pixels(vui_widget *canvas, int *width, int *height); // rows of `width` pixels
void vui_canvas_invalidate(vui_widget *canvas, int x, int y, int width, int height); // a widget of yours too

// ---- drawing, for draw ops; clipped to the window and to what is being redrawn ----
struct vui_theme {
    uint32_t bg, fg, button, button_hot, button_down, border, field, field_fg, accent, accent_fg, disabled;
    uint32_t strong, accent_on, knob, knob_ring, icon; // M37a: default button, toggle on, knobs (ring = knob: none), knob off
};
extern struct vui_theme vui_theme; // change it before building the widgets, or call vui_changed on them
void vui_fill(vui_window *win, int x, int y, int width, int height, uint32_t colour);
void vui_frame(vui_window *win, int x, int y, int width, int height, uint32_t colour); // 1 pixel outline
void vui_tint(vui_window *win, int x, int y, int width, int height, uint32_t colour, int alpha); // over what is there; alpha to 255
void vui_fill_round(vui_window *win, int x, int y, int width, int height, int radius, uint32_t colour); // blended corners
void vui_text(vui_window *win, int x, int y, const char *text, uint32_t colour);       // top left of the line
void vui_text_n(vui_window *win, int x, int y, const char *text, int n, uint32_t colour); // n bytes
// UI.md's text: 13 px, the same in medium weight, 11 px, a 20 px heading, DejaVu Sans Mono 13 px (every character VUI_MONO_W
// wide) and the login screen's 44 px clock. y is the top of a line of VUI_FONT_H, the heading's, the title's and the key's of 26, the clock's of 54; n bytes at most
enum { VUI_NORMAL, VUI_STRONG, VUI_SMALL, VUI_HEADING, VUI_MONO, VUI_CLOCK, VUI_TITLE, VUI_KEYCAP }; // a dialog's 15 px title; a keypad's 20 px
#define VUI_MONO_W 7
void vui_text_as(vui_window *win, int style, int x, int y, const char *text, int n, uint32_t colour);
int vui_text_width_as(int style, const char *text, int n);
void vui_text_fit(vui_window *win, int style, int x, int y, const char *text, int width, uint32_t colour); // cut with … to fit
bool vui_icon(vui_window *win, const char *name, int x, int y, int size, uint32_t colour); // icons.h; false: no such icon
// the same in white on a tile of its own colour; "folder": a folder in the accent colour; a bundle's path: its picture. Without
// an icon of that name it is "app". In high contrast a plain icon
void vui_app_icon(vui_window *win, const char *name, int x, int y, int size);
void vui_blit(vui_window *win, int x, int y, const uint32_t *pixels, int width, int height); // 0x00RRGGBB rows of `width`
// the same with transparency (0xAARRGGBB), and each a pixel of the screen whatever the scale: width is vui_scale() % of its room
void vui_blit_alpha(vui_window *win, int x, int y, const uint32_t *pixels, int width, int height);
int vui_text_width(const char *text);
// M39a: where the character at byte starts on the screen (logical pixels; a right-to-left one's right edge, where a caret
// before it goes), and whether every character of text has a glyph in one of the fonts (Noto Sans, DejaVu Sans, then the other Noto ones)
int vui_text_x(const char *text, int byte);
bool vui_text_covered(const char *text);   // pixels

// ---- the window and the event loop ----
// Needs wm: NULL if the program was not started by it. A program's second and later windows (up to 8)
// come from wm over $WM_SOCKET (wm.h, wm_open_window); NULL if wm refuses.
// A width or height of 0 is what the widgets want. At most the screen's size. The window opens
// at the first vui_update (vui_run does it).
vui_window *vui_window_new(const char *title, int width, int height);
void vui_window_set_title(vui_window *win, const char *title);
void vui_window_screen_width(vui_window *win, int pixels); // as wide as so many pixels of the screen, whatever the scale (the panel)
void vui_on_close(vui_window *win, vui_window_cb cb, void *ctx); // the close box; the default quits the loop
bool vui_logging_out(void); // in that callback: a log out, restart or shut down asks, which a window that stays open cancels after 30 s
// keys no widget used (Escape, for one; Ctrl+W and Ctrl+Q then close the window and the program), with the same fields as VUI_KEY
typedef void (*vui_key_cb)(vui_window *win, const struct vui_event *e, void *ctx);
void vui_on_key(vui_window *win, vui_key_cb cb, void *ctx);
// wm events vui doesn't handle itself (the ones it doesn't know: the panel's WM_WINDOW)
typedef void (*vui_event_cb)(vui_window *win, const struct wm_event *e, void *ctx);
// Drag and drop between windows (M32b, wm's WM_REQ_DRAG and WM_DROP). A program starts a drag while the left button is
// down in its window: the label follows the pointer, and the window the button goes up over (another one) gets the drop
// callback with the position in it; vui_drop_payload then reads what was dragged (malloc'd; strings only).
typedef void (*vui_drop_cb)(vui_window *win, int x, int y, void *ctx);
void vui_drag_start(vui_window *win, const char *label, const char *payload);
char *vui_drop_payload(void);
void vui_on_drop(vui_window *win, vui_drop_cb cb, void *ctx);
void vui_list_on_context(vui_widget *list, vui_callback cb, void *ctx); // a right click: the row under it is selected, then cb (a context menu: vui_menu)
// a list's row dragged out of it (the pointer moved 6 pixels with the button down on it): cb gets the row's index
typedef void (*vui_list_drag_cb)(vui_widget *list, int index, void *ctx);
void vui_list_on_drag(vui_widget *list, vui_list_drag_cb cb, void *ctx);
void vui_on_event(vui_window *win, vui_event_cb cb, void *ctx);
// this window is the desktop's panel (WM_REQ_PANEL in wm.h): call it before the first vui_update
void vui_window_panel(vui_window *win);
void vui_window_dock(vui_window *win, bool autohide); // M37c: the dock (wm.h WM_REQ_DOCK); again to change auto-hide
// this window is the desktop (wm.h WM_REQ_DESKTOP): call it before the first vui_update. It is as big as the screen, and its
// root draws the wallpaper of the settings (what is in it must not paint its own background: no boxes)
// the panel's or (bottom) the dock's background is the wallpaper behind it, blurred, in a tint of CHROME that keeps text
// readable; in high contrast all CHROME. The boxes in it paint nothing
void vui_window_glass(vui_window *win, bool bottom);
void vui_window_card(vui_window *win); // before its first update: no bar, always in the middle of the screen (the login and the lock screen, a message or a question)
void vui_window_banner(vui_window *win); // before its first update: the panel's notifications (wm.h WM_REQ_POPUP)
void vui_window_desktop(vui_window *win);
void vui_window_minimize(vui_window *win); // hides it; its tile in the dock shows it again
void vui_window_fit(vui_window *win);   // its size follows its content again at the next update
void vui_window_overlay(vui_window *win); // the same, but in the middle of the screen, a fifth down, and with the keys: the search
// before its first update: all of the screen, under the panel and the dock, over the windows, with the keys and the wallpaper blurred
// as the panel's: the apps. Its own content keeps clear of the panel and the dock. It is gone for as long as a drag from it lasts
void vui_window_full(vui_window *win);
void vui_window_popup(vui_window *win); // before its first update: no bar, at the pointer, closed by a click elsewhere (M37b)

// call before a scroll changes what is in this rectangle of w: what moves up by dy (down: negative) then glides there. Nothing
// else changes: the widget is drawn, and gets its clicks, at the new place at once. Not if the `animations` setting is 0
void vui_glide(vui_widget *w, int x, int y, int width, int height, int dy);

// timers and descriptors, so that programs never write their own loop. Callbacks run from vui_run.
int vui_timer(vui_window *win, int ms, bool repeat, vui_window_cb cb, void *ctx); // returns an id, or -1 when full
void vui_timer_cancel(vui_window *win, int id);
int vui_watch_fd(vui_window *win, int fd, void (*cb)(vui_window *win, int fd, void *ctx), void *ctx); // 0, or -1 when full
void vui_unwatch_fd(vui_window *win, int fd);

int vui_run(vui_window *win);   // for all the program's windows: lays out, draws and presents what changed, sleeps in poll until the
                                // next event, descriptor or timer; returns 0 after vui_quit or the
                                // close box, -1 if wm went away
void vui_quit(vui_window *win);   // the window asks to close: vui_run returns if it is the one it runs for, and
                                  // closes any other window of the program
void vui_window_close(vui_window *win); // closes a window now (not the one given to vui_run); the pointer is gone after

// A window can be resized by the user (wm sends WM_RESIZE): the widgets are laid out again at the new
// size and a box's expanding widgets take the difference; nothing is smaller than 1 pixel and
// widgets that don't fit are clipped.

// the pieces of vui_run, for programs that drive the toolkit themselves and for tests
void vui_handle_event(vui_window *win, const struct wm_event *e); // as if wm had sent it
int vui_update(vui_window *win);   // layout if needed, redraw what is invalid, present those rows; 0, or -1 if wm went away
bool vui_last_present(vui_window *win, int *y0, int *y1); // the rows [y0, y1) the last present sent (the first sends all); false if none yet
int vui_presents(vui_window *win); // how many presents so far
