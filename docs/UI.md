# vel-os UI design

Dec 13, 2026 · @Lukas Velek

## Overview

The vel-os desktop puts things where macOS does, with a look of its own: slate grays, round corners, one accent color, and color only where it helps you find something.

- **Layout like macOS.** A panel across the top has the vel menu, the focused app's menus and a clock. A floating dock sits at the bottom. Window controls are on the left of the title bar.
- **Look of its own.** Cool slate grays. Soft, desaturated control colors that show only on the focused window. Windows and menus are opaque; the wallpaper shows, blurred, only through the panel and the dock.
- **Easy on a software compositor.** `user/wm.c` draws every pixel on the CPU and copies only changed rows to `/dev/fb0`. Everything here is solid fills, 1px lines, rounded corners and one optional shadow. The blur is not computed: it is the wallpaper in 48 pixels, scaled up once for the panel and the dock.
- **Dark and light.** The Dark mode toggle in Settings switches to the light palette. Dark is the default.

All sizes are in pixels at 1× scale. The Interface size setting multiplies them (see Settings).

## Screen layout

The screen has three layers, drawn bottom to top: the desktop, the windows, then the panel and the dock. Menus and the pointer go above everything.

| Layer | Position | Size | Notes |
| --- | --- | --- | --- |
| Panel | Top edge, full width | Height 26 (25 + 1px bottom line) | Always on top. Windows can't be moved under it. |
| Work area | Between the panel and the dock zone | Screen height − 26 − 76 | Maximized windows fill this exactly. |
| Dock zone | Bottom 76px (64px on a narrow screen) | Dock height 66 (54), 10px from the bottom edge | Centered horizontally, width fits its icons. |
| Desktop | Whole screen, under everything | — | Solid color or wallpaper image. A new user has the picture `glow`. |

- **New windows** open at the centre of the work area. Each next one is offset 24px right and down. It wraps back to the start when it would go past the work area.
- **Window placement:** a title bar can't go above the panel's bottom line (y ≥ 26). At least 40px of every title bar stays on screen horizontally, so a window can always be dragged back.
- **Hidden dock** (setting): the dock slides out of view and the work area grows to the bottom edge. Moving the pointer to the bottom 2px shows it again.
- **Smallest supported screen:** 1024 × 768. At 800 × 600 the panel drops the app's menus and shows only the vel menu, the app name, the sound icon (the control center) and the clock.

## Color palette

The whole palette has 30 colors: mostly slate grays, three soft control colors and four muted accents. Values are `0x00RRGGBB`, the pixel format `wm.h` already uses. Put them in one shared header (for example `<velos/theme.h>`) as named constants, so `wm`, the panel and apps match.

The tables have the values of `theme.h`, from which ports are built too. libvui and wm change a few of them (`vel_look` in `user/vui/toolbar.h`), but not in high contrast:

| Token | Dark | Light | |
| --- | --- | --- | --- |
| `WINDOW` | `#24272D` | as below | Darker, so that what is in a window stands out without a frame |
| `TITLE_UNFOCUSED` | `#2C3038` | as below | Sidebars are lighter than the window |
| `TITLE_LINE` | `WINDOW` | `WINDOW` | No line under a bar |
| `CLOSE`, `MINIMIZE`, `MAXIMIZE` | `#FF6159`, `#FEBC2E`, `#2BC840` | the same | |

### Surfaces

| Token | Hex | Used for |
| --- | --- | --- |
| `DESKTOP` | `#2B3038` | Desktop background when there's no wallpaper |
| `CHROME` | `#1F2329` | The tint of the panel and the dock, search fields |
| `OUTLINE` | `#15181C` | 1px outline of windows, dock and menus, panel bottom line, tab dividers |
| `WINDOW` | `#2F343C` | Window content background (default) |
| `TITLE_FOCUSED` | `#363B44` | The face behind a toolbar's icons |
| `TITLE_UNFOCUSED` | `#2A2F36` | Sidebars, tab strip, status bars |
| `TITLE_LINE` | `#2A2E35` | 1px line under a title bar |
| `CONTENT_DARK` | `#1C1F24` | Terminal and editor text area, active tab |
| `CURRENT_LINE` | `#252A31` | Editor's current-line highlight |
| `MENU` | `#262A31` | Menu background |
| `HOVER` | `#3B414B` | Menu item hover, selected sidebar item, pressed panel item |
| `SEPARATOR` | `#353A42` | Menu separators |
| `ROW_LINE` | `#383D46` | Lines between Settings rows |
| `TILE` | `#353A43` | Buttons |
| `TILE_PRESSED` | `#454B55` | Dock tile while pressed or while its menu is open |
| `CONTROL_OFF` | `#4A505A` | Unfocused window controls, toggle and slider track when off |

### Text and icons

| Token | Hex | Used for |
| --- | --- | --- |
| `TEXT_STRONG` | `#ECEEF1` | Focused window title, app name in the panel, clock, headings |
| `TEXT` | `#D4D7DC` | Body text, menu items, terminal and editor text |
| `TEXT_SECONDARY` | `#A3A8B0` | Panel menus, status icons, date, labels |
| `TEXT_MUTED` | `#7E848D` | Unfocused titles, shortcuts in menus, status bar, placeholders |
| `TEXT_FAINT` | `#5C626B` | Editor line numbers |
| `ICON` | `#C4C8CF` | App icons in high contrast, toggle knob when off |
| `DOT` | `#AEB3BB` | Running-app dot under the dock, unsaved-tab dot |

### Window controls (focused window only)

| Token | Hex | Glyph shown on hover |
| --- | --- | --- |
| `CLOSE` | `#C9706A` | × in `#5A2420` |
| `MINIMIZE` | `#C9A55E` | – in `#5A4313` |
| `MAXIMIZE` | `#7FA97A` | + in `#2D4A2A` |

### Accents

Accents mark small things only: states, icons and syntax. They never fill a large area.

| Token | Hex | Used for |
| --- | --- | --- |
| `ACCENT` | `#62A8FF` | Focus and selection outline, slider fill, links, terminal prompt, editor types and keywords |
| `ACCENT_ON` | `#1467D2` | What is on or the default: a toggle's track, a dialog's default button, today. Text on it is white |
| `SAND` | `#B9A27A` | Editor preprocessor and control keywords |
| `SAGE` | `#9DB89A` | Editor strings |

The user chooses the accent in Settings → Appearance (`accent` in the settings; `vel_accents` in `theme.h`). White text on
`ACCENT_ON` and `ACCENT` on `WINDOW` have a contrast of 4.5 to 1 or more in each. High contrast keeps its own.

| Accent | `ACCENT_ON`, and `ACCENT` in the light palette | `ACCENT` in the dark palette |
| --- | --- | --- |
| `blue` (default) | `#1467D2` | `#62A8FF` |
| `purple` | `#8A46C4` | `#C594F5` |
| `pink` | `#C2317A` | `#F58CBA` |
| `red` | `#C93C37` | `#FF8A84` |
| `orange` | `#B4560A` | `#F2A35E` |
| `green` | `#2B7D3E` | `#7CC98B` |
| `slate` | `#5A7592` | `#8FA9C4` |

### Shadow

`SHADOW` = black at 35% alpha (see Shapes and depth).

### Glass

The panel's and the dock's background is the wallpaper behind them, blurred, under `CHROME` at 75%. On any wallpaper `TEXT` has a contrast of 4.5 to 1 or more there; `TEXT_SECONDARY` does not, so it is not used on them. In high contrast they are solid `CHROME` (`vui_window_glass`).

### Light palette

The light palette uses the same token names, so code switches palettes, not colors. Dark stays the default. Setting theme=light in the settings file selects light, and wm, the panel and apps redraw on WM\_RELOAD. Accents are darker here, so text in them still reads at 4.5:1 or better on white.

| Surface token | Light hex |
| --- | --- |
| `DESKTOP` | `#C9CED6` |
| `CHROME` | `#ECEEF1` |
| `OUTLINE` | `#B4BAC3` |
| `WINDOW` | `#F7F8FA` |
| `TITLE_FOCUSED` | `#E3E6EA` |
| `TITLE_UNFOCUSED` | `#EEF0F3` |
| `TITLE_LINE` | `#D5D9DF` |
| `CONTENT_DARK` | `#FFFFFF` |
| `CURRENT_LINE` | `#F0F3F7` |
| `MENU` | `#FBFBFC` |
| `HOVER` | `#DDE2E8` |
| `SEPARATOR` | `#E1E4E8` |
| `ROW_LINE` | `#E4E7EB` |
| `TILE` | `#E0E4E9` |
| `TILE_PRESSED` | `#CDD3DA` |
| `CONTROL_OFF` | `#C3C9D1` |

| Text, control and accent token | Light hex |
| --- | --- |
| `TEXT_STRONG` | `#1B1F24` |
| `TEXT` | `#2B3038` |
| `TEXT_SECONDARY` | `#555C66` |
| `TEXT_MUTED` | `#6E757F` |
| `TEXT_FAINT` | `#A4AAB2` |
| `ICON` | `#4A515B` |
| `DOT` | `#6B727C` |
| `CLOSE` | `#D9746D` |
| `MINIMIZE` | `#D6AE5E` |
| `MAXIMIZE` | `#7FAE79` |
| `ACCENT` | `#1467D2` |
| `ACCENT_ON` | `#1467D2` |
| `SAND` | `#8A6C38` |
| `SAGE` | `#4F7A4B` |

- **Editor and terminal** text area (CONTENT\_DARK) is white in light mode. TEXT\_FAINT is for line numbers only, never body text.
- **Window controls** keep the same glyph colors as in dark mode.
- **Knobs and thumbs:** the toggle knob (on) and slider thumb are white with a 1px OUTLINE ring, instead of TEXT\_STRONG.
- **Shadow:** black at 18% instead of 35%, because a stronger shadow looks dirty on light surfaces.
- **Selection** in the editor: ACCENT at 20% instead of 30%.
- The wallpaper stays as the user picked it. Only the solid DESKTOP color changes.

## Typography, shapes and depth

The UI uses one sans-serif font at three sizes and one monospace font. Shapes come from a few corner radii and one shadow.

### Fonts

| Role | Font | Size | Weight | Used for |
| --- | --- | --- | --- | --- |
| UI | Noto Sans (OFL) | 13px | Regular | Menus, panel, labels, body text |
| UI strong | Same | 13px | Medium (500) | Window titles, app name in the panel, the vel menu |
| Small | Same | 11px | Regular | Status bars, section labels in menus, badges |
| Heading | Same | 20px, line height 26px | Medium | Section headings inside apps |
| Dialog title | Same | 15px, line height 26px | Medium | The question of a dialog |
| Key | Same | 20px, line height 26px | Regular | A keypad's keys |
| Clock | Same | 44px, line height 54px | Regular | The login screen's clock, the Calculator's number |
| Mono | JetBrains Mono or DejaVu Sans Mono | 13px, line height 20px | Regular | Terminal, editor |

- Render with grayscale anti-aliasing, blended in linear light onto the background. Letters start at quarters of a pixel. Cache each glyph per size and quarter.
- DejaVu Sans is there for the symbols Noto Sans lacks, and is the UI font where the Noto port is not installed.
- **Until fonts land:** use one built-in 8×16 bitmap font (the one flanterm uses is fine) for everything. Layouts below leave enough height for it.
- Text is always sentence case: "Show all windows", not "Show All Windows".
- Menu and button labels use an ellipsis (…) when the action opens a dialog or needs confirmation, as in "Shut down…".

### Motion

Short, and never in the way: a window or a list is at its new place at once for clicks and keys, only the picture follows. Everything starts fast and slows down.

| What | How | Time |
| --- | --- | --- |
| A window opens or comes back | Fades in, 12px up | 160ms |
| A window closes | Fades out, 8px down | 120ms |
| A window is minimized | Fades out, 56px down | 180ms |
| A menu or tooltip opens | Fades in | 90ms |
| The dock hides itself or comes back | Slides | 160ms |
| The wheel scrolls (lists, scroll areas, Files, Editor) | Glides | 130ms |

**Settings → Appearance → Animations** turns all of it off (`animations=0`). Windows shown over the network (VNC, Remote Desktop) do not move: each step would be a picture to send.

### Corner radii

| Element | Radius |
| --- | --- |
| Windows | 12; 8 when lower than 120 |
| Menus | 10 |
| Dock | 18 |
| Text fields, choices | 8 |
| Buttons, the face behind a toolbar's icons | Half their height |
| Menu item highlight, sidebar item, panel item highlight, wallpaper thumbnails | 5 or 6 |
| Window controls, dots, toggle knobs | Full circle |

Draw rounded corners with a precomputed coverage mask per radius (a small table of alpha values for one corner, mirrored to the other three). Only the outer corner pixels need blending.

### Spacing

The base unit is 4px. Common gaps are 4, 8, 12 and 16. Padding inside windows is 12 to 18px. Space between related items (icons in the dock, controls in the title bar) is 7 to 9px.

### Depth

- Every floating surface (window, dock, menu) has a 1px `OUTLINE` border. That border alone already separates it from what's behind.
- **Shadow** (the setting `shadow`, on by default): black at 35%, offset 4px down, which fades out over 14px around the window in one pass over its pixels. Menus use a slightly stronger one.
- Mark the shadow area as dirty when a window moves, or trails stay on screen.
- Stacking is shown by the title and the controls: the focused window has a stronger title and colored controls. There is no glow. The widget with the keys has a 1px `ACCENT` ring.

## Windows

Every window has a 30px title bar with three round controls on the left and a centred title. Focus shows in the title's color and the controls' color.

### Title bar

| Part | Measure |
| --- | --- |
| Title bar height | 30, plus a 1px `TITLE_LINE` under it. In the window's color |
| Controls | 12px circles, centres at x = 18, 37, 56 from the window's left edge, vertically centred |
| Control hit area | 20 × 20 around each centre, so they're easy to click |
| Title | Centred on the whole window width, UI strong 13px. Reserved space: 70px on each side. A long title is cut with … |
| Window outline | 1px `OUTLINE` all round, radius 12. Content is clipped to the inner rounded shape |

### States

| State | Title bar | Controls | Title text |
| --- | --- | --- | --- |
| Focused | `WINDOW` | `CLOSE`, `MINIMIZE`, `MAXIMIZE` | `TEXT_STRONG` |
| Focused, pointer over the control group | Same | Same, plus × – + glyphs on all three | Same |
| Pressed control | Same | That control darkened 15% | Same |
| Unfocused | `WINDOW` | All `CONTROL_OFF` | `TEXT_MUTED` |
| Unfocused, pointer over the control group | Same | Colored with glyphs, so you can close a back window without raising it | Same |

### Behavior

- **Click anywhere** in a window to raise and focus it. A click on a control of a back window acts without raising it.
- **Drag the title bar** to move. The window keeps the placement limits from Screen layout.
- **Double-click the title bar** to maximize or restore.
- **Close** sends `WM_CLOSE` to the program, as today. The program decides whether to exit or ask to save.
- **Minimize** hides the window. Its app keeps the running dot in the dock. Click the dock tile, or pick the window in the dock menu, to bring it back.
- **Maximize** fills the work area exactly (between panel and dock). Clicking again restores the previous size and place. Dragging a maximized window's title bar restores it under the pointer.
- **Halves:** a window dropped at the left or right edge of the screen fills that half of the work area, at the top all of it; an outline shows where it would go. Super+Left, Right and Up do the same, Super+Down goes back, then minimizes. Super alone opens the vel menu when it is let go.
- **Resize** from any edge or corner. The grab area is 6px wide, half outside and half inside the outline. Minimum window size: 200 × 120. The pointer changes to a resize arrow over the grab area.
- **The desktop** is a window under all the others: a click on it gives it the keys but raises nothing, and Alt+Tab goes back to the window that had them. It can't be closed, moved or minimized. It has the keys too when no window is open.
- **Keyboard:** Alt+Tab cycles windows, Alt+F4 or Ctrl+W asks the focused window to close, Ctrl+Q quits the focused app.

### Desktop icons

`files --desktop`, which `wm` starts with every session, shows `~/Desktop` (made if it isn't there) on the wallpaper.

- **Grid:** tiles of 104 × 100, as in Files' grid, between the panel and the dock zone, 8px from the side. The columns go from the right edge to the left (from the left edge in a right-to-left language).
- **Nothing is sorted.** Every icon has a cell of its own and keeps it when others come, go or are renamed. A new one gets the first free cell, down and then to the next column. A deleted one leaves its cell empty.
- **Drag** an icon to another cell to move it; if that is taken, it gets the nearest free one. Several keep their places to each other. Onto a folder, it goes into it. What comes from another window lands where it is dropped.
- **Apps:** a link to a program in `/usr/share/apps` or to an installed `.app` bundle is that app: it has the app's icon, and opening it starts the app (a bundle through `velrun`). An app dropped on the desktop from the dock, the search's results or Applications in Files, or an installed bundle dragged from its folder, becomes such a link under the app's name; the app itself stays where it is. An app that has a link there already gets no second one, the icon moves to the drop. Moving a link to the trash leaves the app installed.
- **The cells** are kept in `~/.config/desktop-icons`, a line each: column, row, name. On a screen too small for a cell, its icon is shown in a free one, and goes back on a larger screen. When there are more icons than cells, the last cell says "3 more…"; a double click there opens `~/Desktop` in Files.
- **A drag that begins beside the icons** draws a net (`ACCENT` at 25%, with a 1px `ACCENT` outline) and selects what it touches. Files' windows have it too: from the space between the tiles, or beside the names in the list, where it scrolls when the pointer goes above or below the folder.
- **Names** are white in a dark outline, so any wallpaper can be under them. A selected icon has a `HOVER` rectangle behind it.
- **Keys and menus** are those of Files: a double click or Enter opens (a folder in a window of its own), Ctrl or Shift and click select more, F2 renames, Delete moves to the trash, the arrows go to the nearest icon that way. A right click on an icon has Open, Cut, Copy, Rename and Move to the trash; beside them New folder, New file (an empty one, "New file.txt" unless it is given another name), Paste and Show the trash. While the desktop or a Files window has the keys, the panel has a File menu with these too.

## Top panel and vel menu

The panel is a solid 26px strip across the top. The left side holds the vel menu, the focused app's name and its menus. The right side holds status icons, the date and the clock.

### Panel layout

| Part | Detail |
| --- | --- |
| Background | Glass, 1px `OUTLINE` line at the bottom |
| Padding | 12px left and right. 16px between items |
| vel menu | The word "vel", UI strong, `TEXT_STRONG` |
| App name | Name of the focused window's app, UI strong, `TEXT_STRONG`. "Desktop" when the desktop or nothing has focus |
| App menus | File, Edit, View, Window and the app's own menus, UI 13px, `TEXT` |
| Status icons | Sound and network, 15px icons, `TEXT`, 16px apart. Both open the control center. More later (battery in M29) |
| Date | "Sat 5 Dec", `TEXT`. Hidden when "Show date in panel" is off |
| Clock | "21:08", 24-hour, `TEXT_STRONG`. Updates once a minute, on the minute. The date and the clock are one item: a click on either opens the calendar |

- **Hover and press:** a pressed or open item gets a `HOVER` rounded rectangle (radius 5) behind it, 8px wider than the text on each side and 2px taller. There's no hover color without a press.
- **Opening menus:** a click opens the item's menu under it, top edge 4px below the panel. While one menu is open, moving the pointer over another panel item switches to its menu. A click outside or Esc closes it.
- **Control center:** the network's name and address with a button for its settings, the volume, Silent mode and Dark mode, a row each. On a screen narrower than 1024px the sound icon stays for it.
- Clicking the clock opens a small calendar for the month. A day with events has a 4px dot.

### vel menu

The vel menu opens from the top-left corner (x = 6, y = 30), about 220px wide. Items, top to bottom:

1. About vel-os
2. Keyboard shortcuts
3. *separator*
4. Search (search icon) with the shortcut Alt Space, then All apps (grid icon) with Super A
5. Settings… (settings icon)
6. Packages… (package icon), with a badge such as "2 updates" on the right when updates are waiting
7. *separator*
8. Recent apps › (submenu of the last 5 apps started)
9. *separator*
10. Force quit… with the shortcut Ctrl Alt Esc
11. *separator*
12. Lock screen
13. Switch user
14. Log out lukas… (the user's name)
15. Restart…
16. Shut down…

Log out, Restart and Shut down ask for confirmation in a dialog (see Dialogs). Any app with unsaved work can cancel it.

**Badge:** `HOVER` pill (radius 7), Small 11px text in `ICON`, 6px side padding, aligned right.

## Dock

### Color icons

An app's icon is a white glyph (three fifths of the size) on a rounded tile of the app's own color, a little lighter at the top and darker at the bottom, with a bright upper edge, or the picture of an installed bundle. A folder is two rounded shapes in the accent color. They are in the dock, the desktop (56px), lists (18px), search results and notifications. The colors are in `vui/icons.h`; an app without one has a gray tile. In high contrast they are plain `ICON` glyphs. A sidebar's icons are only the lines, in the tile's color. Icons in buttons, menus and the panel stay plain.

The dock is a floating bar of rounded icon tiles, centred 10px above the bottom edge. A small dot under a tile means that app is running: one for each open window, three at most.

### Dock layout

| Part | Detail |
| --- | --- |
| Bar | Glass, 1px `OUTLINE`, radius 18, shadow like a window. Padding 7px top and bottom, 9px left and right |
| Tile | 50 × 50, 9px apart; 38 × 38 on a screen narrower than 1000px (at its interface size) |
| Icon | The app's color icon, which is the tile. Pressed: 2px smaller on each side |
| Running dot | 4px circle, `DOT`, centred 6px below the tile; two or three are 3px apart |
| Order | Pinned apps in the order the user set, then running apps that aren't pinned. Settings is last |
| All apps | After Settings and a 1px `TEXT_MUTED` line: a `TILE` with nine squares in `TEXT_STRONG`. It isn't an app: it can't be moved, unpinned or right-clicked |

### Dock behavior

- **Click** a tile: if the app isn't running, start it. If it is, raise its most recent window. If all its windows are minimized, bring them back.
- **Press:** the tile turns `TILE_PRESSED` while the mouse button is down.
- **Hover** for 600ms shows the app's name in a small tooltip 8px above the tile (`MENU` background, 1px `OUTLINE`, radius 6, UI 13px).
- **Starting feedback:** the running dot blinks every 400ms until the app's first window appears, for at most 10 seconds.
- **Drag** a tile along the dock to move it, or well off the dock (more than a tile's size) to unpin it; a running app's tile stays until it quits. Dropped on the desktop, the app gets a link there and stays in the dock as it was. A running app's tile dragged along the dock is pinned there. Settings stays last, but can be dragged to the desktop.
- **Drop** an app on the dock to pin it at that place: from Applications in Files, from the search's results, its link on the desktop, or an installed `.app` bundle from its folder. While an app is over the dock, a 3px `ACCENT` line in the gap between two tiles shows where it would go.
- **Install:** an `.app` bundle dropped on Applications in Files goes to the user's `~/Applications`; one that is there already is not replaced.
- No magnification and no bouncing.
- The pinned list lives in a plain text file, one app id per line, for example `~/.config/dock`. The app list comes from `/usr/share/apps`, as the M27 plan says.

### All apps

The dock's last tile, Super+A or All apps in the vel menu fills the screen with every app. The windows go out of sight; the panel and the dock stay on top and work as always.

- **Background:** the wallpaper, blurred as the panel's, under `CHROME` at 67%; `TEXT_STRONG` keeps a contrast of 4.5 to 1 on it. In high contrast all `CHROME`.
- **Grid:** six columns at most of 160 × 144 with icons of 76px, or of 112 × 104 with icons of 52px where three rows of the large ones have no room (at 200%, say). By the alphabet of the names shown. More rows than fit scroll, a row at a time.
- **Search:** the field on top has the keys. Typing leaves the apps whose name has the text, accents or not, the best match first and selected; Enter opens it.
- **Keys:** Down goes to the grid, where the arrows, Home, End and Enter work; any other key goes back to the field. Esc closes the view.
- **Mouse:** a click opens an app. A click beside the apps, on the panel or on the dock closes the view.
- **Drag:** the view goes out of sight while an app is dragged, so it can be dropped on the desktop (a link) or on the dock (pinned; the view is then back).

### Dock icon menu (right-click)

Right-click on a tile opens a menu above it. The menu's bottom edge sits 6px above the dock and it's centred on the tile, but kept on screen. The tile stays `TILE_PRESSED` while the menu is open.

Items for a running app, top to bottom:

1. "Windows" section label (Small, `TEXT_MUTED`), then one item per open window with its title. The focused window has a check mark, minimized windows are shown in `TEXT_MUTED`.
2. *separator*
3. New window with the shortcut Ctrl N
4. Show all windows
5. *separator*
6. Keep in dock (pin icon when pinned), toggles pinning
7. Open at login, toggles
8. *separator*
9. Quit with the shortcut Ctrl Q

For an app that isn't running, show only Open, a separator, Keep in dock, Open at login.

Apps that support only one window hide New window. Before M28's several windows per program, the Windows section has one item.

## Notifications

Banners come up under the panel's right end, 10px from the screen's edge and 8px below the panel: `MENU` background, 1px
`OUTLINE`, radius 10, the dock's shadow. The newest is on top, three at most, with a `SEPARATOR` line between them.

| Part | Detail |
| --- | --- |
| Banner | 320 wide, 10px above and below the text, 12px at the sides. While the pointer is over it: a `HOVER` rectangle, radius 6 |
| Icon | The app's color icon, 24px |
| Text | From 42px: the app's name (small, `TEXT_SECONDARY`), the title (strong, `TEXT_STRONG`), then up to three lines of text (`TEXT`), cut with … |
| Close | × in the top right corner, shown while the pointer is over the banner |

- A banner goes away after 6 seconds, not while the pointer is over it. An urgent one stays until it is clicked or closed.
- A click opens what the notification is about, or the app that sent it.
- The bell at the panel's right end has the number of new ones before it, and a line through it while silent mode is on. It
  opens the center: a popup with "Clear all", the silent mode switch and the last 100, the newest first. Each shows when it
  came, or the × while the pointer is over it.
- Silent mode, by hand or every day between two times: no banners, the center still gets everything. A finished timer, or
  another urgent one of the system's apps, shows all the same. By hand counts until the daily hours next begin or end.
- Settings, Notifications has a switch for each app that has sent one. The system's own always reach the center.
- Banners never take the keyboard, and they are not shown on the lock screen. The screen reader reads them.

## Live activities

What an app is doing now, such as a running timer, in the middle of the panel until it is over.

- In the panel: 20px high, radius 10, `TILE`: the app's icon (14px), a few words (`TEXT`) and the time left (strong,
  `TEXT_STRONG`), 260px wide at most. The newest shows; "+1" (small, `TEXT_SECONDARY`) says how many others there are.
- It stays clear of the app's menus: it moves to the right of them, then loses its text, then goes away until there is room.
- A click opens a popup, 280 wide: the app's name and an Open button, a line for each thing with its time left and a 4px
  progress bar (`ACCENT` on `CONTROL_OFF`), and under a separator the other apps' activities. A click on one of those, or the
  wheel over the panel's, shows that one instead. An app can ask that a click opens its window at once.
- None on the lock screen.

## Welcome

One page for each subject: its icon on a 40px tile, its name as a heading and a line in `TEXT_SECONDARY`, all in the middle; under them rows as in Settings, whose fields show what is chosen now. At the bottom a dot for each page (`ACCENT`: this one), Back (not on the first page) and Next.

## Toolbars

A program can have its buttons in the title bar's place (`vui_toolbar`): the window then has one bar, not two.

| Part | Detail |
| --- | --- |
| Bar | 44px, in the window's color, 6px around the buttons and between them. Icons that are side by side share a round face, `TITLE_FOCUSED` |
| Sidebar | Goes up to the window's top, behind the controls; the title and the buttons are beside it. What the window is about has no frame (a list, Files' icons) |
| Controls | The same three circles at the same distance from the left edge, in the middle of the bar. wm draws them and takes their clicks |
| Title | Medium weight, `TEXT_STRONG` (`TEXT_MUTED` in a window behind), after the buttons that go somewhere (Up, Back). Buttons that do something are at the right end |
| Empty places | Do what a title bar does: drag the window, and a double click maximizes it. Also while a dialog of the program is open |

Programs that don't ask for one, and all ports, keep wm's title bar. How libvui and wm agree on it is in `user/vui/toolbar.h`.

### The apps' toolbars

Files, Settings, Disks, Disk usage, Archives, Tasks, Logs, Virtual machines, Paint and the image viewer have all their buttons there, as icons with a
tooltip, and none at the bottom. A button whose action can't work now (nothing is selected, nothing to undo) is disabled.

- **Store:** Install, Remove, Update (the system first, then the packages), Reload and a search field; a list with the name, what it is, its version and
  Installed or Update. The list comes by itself (the service `vpkg-index`).
- **Calculator:** one button, which shows or hides the scientific keys. No title. The number is as large as a clock (20px when it is long), its digits in groups of three. The keys are round, 44px: digits `HOVER`, the others `CONTROL_OFF`, the operators and `=` white on `#D9700F`. Where nine rows have no room they are 30px high (`vui_button_key`).
- **Virtual machines:** the machines in a sidebar; the chosen one's state in the middle, with a Start button while it is off.
- **Files:** Back and Forward through the folders shown before (Alt+Left and Alt+Right); Backspace, or the path, goes up. The sidebar has two headings: Favorites, and Locations with the trash and the disks. Icons at first; List in the toolbar shows names in rows. How many items there are, and how much room the disk has, is in the middle at the bottom.
- **Calendar:** the month before, Today, the next month, the month as a heading, and at the end Calendars… and New event.
- **Timer** keeps wm's title bar: a running timer's row has its name, the time as a heading, and Pause and Stop as icons.

## Dialogs

A message or a question (`vui_message_box`, `vui_confirm`) is a card of the panel's glass in the middle of the screen, without a title bar: the app's icon (48px; the panel has a power sign for a question and an i for a message), the question in 15px medium, the rest of the text under it, all centred and at most 300px wide. Cancel has the keys; the other button says what happens and is white on `#C93C37`, as it can't be undone. In high contrast both look alike. Text with lines of its own, such as the keyboard shortcuts, stays at the left.

## Open and save dialog

660px wide, with a title bar. From the top:

| Part | Detail |
| --- | --- |
| Path | Up, the path bar, and an eye button that shows the files whose names start with a dot. They are hidden at first |
| Places | The sidebar list with Files' favorites, without the trash and the applications |
| Files | A list with icons, folders first. Only files that the program can open |
| Preview | 168px: the selected picture, else a 64px icon; its size under it |
| Name | A text field, Cancel, and Open or Save as the default button, which is off while nothing is named or selected |

Dialogs for a picture (the desktop's, the user's) start in Pictures.

## Windows on a small screen

A window that opens larger than the room between the panel and the dock (at 200 %, say) is asked by wm to be as large as that. In libvui what can grow (`vui_expand`: lists, scroll areas) then gets smaller, down to 48px, so that buttons stay in the window.

## Login and lock screen

Both are one card in the middle of the wallpaper: a window without a bar, which can't be moved (`vui_window_card`, `user/logincard.h`).

| Part | Detail |
| --- | --- |
| Card | `WINDOW`, 1px `OUTLINE`, radius 12, a window's shadow, padding 20, 300px inside |
| Clock | 44px, `TEXT_STRONG`, and under it the date in `TEXT_SECONDARY` |
| Who | The user's picture in a 72px circle (Settings → Users), without one a circle in `ACCENT_ON` with the first letter of the name, or a person while there is no name; the name as a heading |
| Field | One at a time, the whole width: the name, then Enter or Next, then its password. Back asks for another name. Messages are under it |

- **The login screen** has the new users' wallpaper, and Restart and Shut down while it asks for the name (not over the network). It never lists the users or says whether a name exists, but for who chose a picture: it is shown once their name is typed (not over the network). The picture is read as that user, in a sandbox (`user/face.h`). After a wrong password it asks for the password again.
- **The lock screen** has the user's own wallpaper, drawn by wm. No windows, no files on the desktop, no notifications: nothing private but the name and that picture.

## Menus

The vel menu, the app menus, the dock menu and right-click menus inside apps are all one component.

| Part | Detail |
| --- | --- |
| Box | `MENU`, 1px `OUTLINE`, radius 10, padding 5, shadow (35% black, 8px down, spread 22). Minimum width 180, grows to fit the longest label plus its shortcut |
| Item | Height 24, 10px side padding, 8px between icon and label. Text UI 13px `TEXT` |
| Icon (optional) | 14px, `TEXT`, left of the label. In a menu where some items have icons, items without one get 13px of empty space so labels line up |
| Shortcut | Right-aligned, `TEXT_MUTED`, written as keys with spaces: "Ctrl Q", "Ctrl Alt Esc" |
| Submenu arrow | 13px chevron, right-aligned, `TEXT_MUTED` |
| Hover | `HOVER` rounded rectangle (radius 5) filling the item inside the padding |
| Disabled item | Label in `TEXT_FAINT`, no hover |
| Separator | 1px `SEPARATOR`, 6px inset from each side, 4px space above and below |
| Section label | Small 11px, `TEXT_MUTED`, not clickable |
| Check mark | 13px check in place of the icon |

- **Opening:** the menu fades in over 90 ms (at once with animations off) and takes clicks from the first. It flips to the other side when it would go off screen.
- **Mouse:** an item acts on button release, so press-drag-release works. A submenu opens after 200ms of hovering, or at once on click.
- **Keyboard:** Up and Down move the highlight, Enter picks, Right opens a submenu, Left or Esc closes one level.
- Only one menu tree is open at a time. Opening another closes the first.

## Widgets

Apps need nine widgets for everything in these mockups. Build them in libvui (M26g), styled with the palette above.

| Widget | Size | Look |
| --- | --- | --- |
| Toggle | 30 × 16, knob 12px, 2px inset | Off: track `CONTROL_OFF`, knob `ICON` on the left. On: track `ACCENT_ON`, knob `TEXT_STRONG` on the right. Click anywhere on the row to flip it |
| Slider | Track 4px high, radius 2. Thumb 14px circle | Track `CONTROL_OFF`, filled part `ACCENT`, thumb `TEXT_STRONG`. Can have a small and a large "A" at each end for size settings |
| Button | Height 32, 12px side padding, round ends. One with an icon (15px, `TEXT`) has 8px, and its text as the tooltip | `TILE` background, `TEXT`. Pressed: `TILE_PRESSED`. The default button in a dialog: `ACCENT_ON` background, `TEXT_STRONG` |
| Icon button in a toolbar (`vui_tool`) | 31 × 32, icon 17px | On the face it shares with the ones beside it. Under the pointer and pressed it has a smaller one of its own. `TEXT_MUTED` in a window behind. Its text is the tooltip and what the screen reader says |
| A button turned off (`vui_enable`) | As when it is on | `TEXT_FAINT`, no hover. Tab passes it, and the screen reader says it is unavailable. What can't work now is turned off, not hidden |
| List | Row height 22 | Radius 8, 1px outline, which stays grey; in a window with a toolbar neither outline nor background. The selected row: `HOVER` rounded rectangle (radius 6). With the keys: 1px `ACCENT` around that row, or the first one when none is selected |
| Text field | Height 32, 8px side padding, radius 8 | `CHROME` background, `TEXT`. Placeholder `TEXT_MUTED`. Focused: 1px `ACCENT` outline. Search fields start with a 12px search icon |
| Path bar | Height 32, radius 8, 5px each side of a name, an 11px chevron between two | A text field's background, in a toolbar the window's. Names `TEXT`, the open folder `TEXT_STRONG`, under the pointer a `HOVER` rounded rectangle (radius 6), chevrons `TEXT_MUTED`. What there is no room for is one "…" at the start. A click beside the names or on the open folder, Enter, or Ctrl+L makes it a text field with everything selected; Esc gives up. While a path is typed, a popup under it (a menu's look, as wide as the bar) has up to 8 names that begin like its last piece, folders first: Up and Down choose, Tab completes, Enter or a click opens, Esc closes it |
| Sidebar list | Item height 30, 8px side padding, 8px between icon and label | Background `TITLE_UNFOCUSED`, width 170. Selected item: `HOVER` rounded rectangle (radius 6). In Files it has the favorite folders (`~/.config/favorites`, a path on each line; without it Home, Desktop, Documents, Downloads, Pictures, Music, Applications, Trash and Computer). "Add to the favorites" in Actions or a folder dropped under them adds one; a right click removes one or brings the usual ones back; a deleted folder leaves them |
| Settings row | Height 36, label left, control right | 1px `ROW_LINE` under each row except the last |
| Tabs | Strip height 28 | Strip `TITLE_UNFOCUSED`, 1px `OUTLINE` line under it and between tabs. Active tab `CONTENT_DARK` with `TEXT_STRONG`. Others `TEXT_MUTED` with an 11px × to close. Unsaved: a 6px `DOT` circle where the × would be, which turns into × on hover |
| Status bar | Height 22 | `TITLE_UNFOCUSED`, 1px `OUTLINE` line on top, Small 11px `TEXT_MUTED`, 16px between items, 12px side padding |
| Thumbnail picker | 64 × 40 tiles, radius 5, 8px apart | Selected: 2px `ACCENT` outline 1px outside the tile. Last tile is a dashed `CONTROL_OFF` box with a + to add one |

Focus for keyboard users is the same 1px `ACCENT` outline on any widget; a list has it on a row. Tab and Shift+Tab move it.

## Apps: Settings and Editor

Settings and Editor are the two apps designed so far. Both use only the widgets above.

### Settings

Settings has a section list on the left and rows of options on the right. The window title is the name of the selected section.

- **Window:** default 720 × 480, minimum 560 × 380. Content background `WINDOW`.
- **Toolbar:** the section's name, and at its end the search field.
- **Sidebar** (150px): the sections, each with an 18px color icon: Display, Appearance, Keyboard, Mouse, Sound, Network, Users, About.
- **Search** filters both sections and row labels as you type. A matching row's section is shown and the row gets a brief `HOVER` flash.
- **Content:** 12px top and 18px side padding. A label in `TEXT_SECONDARY` above a group, then settings rows.
- Changes apply at once. There is no Apply or OK button.

| Section | Rows | Milestone |
| --- | --- | --- |
| Display | Resolution (list), Scale | M28 (virtio-gpu) |
| Appearance | Wallpaper (thumbnail picker: the colors, and under them the pictures in `/usr/share/images`, the user's own and "+"), Dark mode (toggle), Accent color, Show date in panel (toggle), Hide dock automatically (toggle), Interface size (slider: 100%, 125%, 150%, 200%) | M28 |
| Keyboard | Layout (English US, Czech), Key repeat delay and rate (sliders) | M28 |
| Mouse | Pointer speed (slider), Double-click speed (slider), Natural scrolling (toggle) | M28 |
| Sound | Output volume (slider), Output device (list) | M28 |
| Network | Interface, address, DNS (read-only at first) | M28 |
| Users | Change password, Full name | M28 |
| About | vel-os version, kernel build, CPU, memory, disk | M28 (reads `/proc`) |

Settings are saved per user in `~/.config/vel/settings`, one `key=value` per line. `wm` and the panel reread it when Settings sends a reload message.

### Editor

Editor is a plain text editor with tabs, line numbers, light syntax colors and a status bar.

- **Window:** default 760 × 520. Title: "file name — folder", for example "hello.c — \~/user". The panel shows "Editor" and the menus File, Edit, View, Window.
- **Layout from top:** title bar, tab strip (28px), text area (`CONTENT_DARK`), status bar (22px).
- **Text area:** Mono 13px with 20px lines. Line numbers right-aligned in a gutter in `TEXT_FAINT`, 10px padding each side. 8px top padding.
- **Current line:** `CURRENT_LINE` full width. Cursor: a 2px `TEXT_STRONG` bar, blinking every 530ms. Selection: `ACCENT` at 30% over the background.
- **Status bar,** left: "Ln 5, Col 34". Right: indentation ("Spaces: 4"), encoding ("UTF-8"), line ending ("LF"), language ("C"). Clicking one of the right items opens a menu to change it.
- **Syntax colors** (C, shell and Lua at first):

| Kind | Color |
| --- | --- |
| Plain text, punctuation | `TEXT` |
| Types (`int`, `void`, `struct`) | `ACCENT` |
| Control keywords (`return`, `if`, `for`), preprocessor (`#include`) | `SAND` |
| Strings and characters | `SAGE` |
| Comments | `TEXT_MUTED` |
| Numbers | `TEXT` |

- **Files:** Ctrl N new, Ctrl O open, Ctrl S save, Ctrl Shift S save as, Ctrl W close tab. Closing a tab with unsaved changes asks "Save changes to hello.c?" with Don't save, Cancel and Save buttons, where Save is the default.
- **Edit:** undo and redo (Ctrl Z, Ctrl Shift Z), cut, copy and paste with M28's clipboard, find (Ctrl F, a bar under the tabs), go to line (Ctrl G).

## Implementation plan

The design is scheduled as M37a to M37f in `docs/DESIGN.md` §5. Those rows are written against what exists now (libvui, M28's wm, the `WM_REQ_*` requests); where they and the steps below differ, the rows win. The steps were written first and follow the roadmap of that time. The first step needs no new protocol and can start now.

### Step 1: restyle `wm.c` (now, no fonts needed)

1. Add `<velos/theme.h>` with the palette constants and the sizes from this doc (`BAR 30`, `PANEL_H 26`, `DOCK_ZONE 64`, radii).
2. In `wm.c`, change `BAR` from 18 to 30. Draw the title bar in `TITLE_FOCUSED` or `TITLE_UNFOCUSED`, then the 1px `TITLE_LINE` and the window outline.
3. Move the close box from the right end of the bar to the left. Draw three 12px circles at x = 18, 37, 56. Change the click test (now `px >= c->x + c->w - CLOSE - 3`) to a 20 × 20 box around the first circle. Minimize and maximize are drawn but do nothing yet.
4. Add rounded corners with a coverage mask, and the hover glyphs.
5. Set the background to `DESKTOP` (now `0x204060`).
6. Optional: the shadow. Measure dragging speed in QEMU without KVM before keeping it.

### Step 2: panel and dock (M27)

1. Add a built-in 8×16 bitmap font to draw the clock, titles and labels until real fonts land.
2. Write `panel` as one client that draws both the top panel and the dock. `wm` starts it as in `wm panel term`.
3. Add the protocol requests below that let the panel be a fixed, always-on-top surface without a title bar, and tell it which app has focus.
4. vel menu actions: Log out ends `wm` (init restarts the greeter). Restart and Shut down run the existing `/bin/reboot` and `/bin/shutdown`. Starting apps uses `WM_SPAWN`.
5. Keep the work area (between panel and dock) in `wm`, so new and dragged windows respect it.

### Step 3: complete window manager and apps (M28)

1. Fonts (libschrift or stb\_truetype) and the UI library with the widgets above.
2. Window titles, minimize, maximize, resize, Alt+Tab, cursor shapes, double-click, several windows per program.
3. App menus in the panel, the dock's window list, Force quit.
4. Settings and Editor apps. A settings file and a reload message.

### Protocol additions

Today's protocol has one request (`wm_present`) and three events (`WM_KEY`, `WM_POINTER`, `WM_CLOSE`). The design needs these additions, all in `user/wm.h`:

| Message | Direction | Purpose | Step |
| --- | --- | --- | --- |
| `WM_ROLE` | client → wm | Ask to be a `panel` surface: fixed position, always on top, no title bar, reserves screen space | 2 |
| `WM_FOCUS` | wm → panel | Which app is focused now (its name), so the panel can show it | 2 |
| `WM_SPAWN` | panel → wm | Start an app (already planned in M27) | 2 |
| `WM_RUNNING` | wm → panel | An app started or exited, for the dock's running dots | 2 |
| `WM_TITLE` | client → wm | Set the window title | 3 |
| `WM_MINIMIZE`, `WM_MAXIMIZE`, `WM_RAISE` | panel → wm | Dock and menus act on windows | 3 |
| `WM_RESIZE` | wm → client | The user resized or maximized the window, here is the new size | 3 |
| `WM_WINDOWS` | wm → panel | List of an app's windows with title and state, for the dock menu | 3 |
| `WM_MENUS` | client → wm → panel | The app's menu tree, so the panel can draw File, Edit, View | 3 |
| `WM_KILL` | panel → wm | Force quit an app | 3 |
| `WM_RELOAD` | settings → wm, panel | Reread the settings file | 3 |

As M26e lands, these messages can move from pipes to AF\_UNIX sockets without changing their contents.

### Open questions

None. Noto Sans, DejaVu Sans and DejaVu Sans Mono are shipped, and the shadow is on by default: a dragged frame takes about 0.7 ms more in QEMU without KVM (`shadow=0` in `~/.config/vel/settings` turns it off).
