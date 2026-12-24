// Calendar (M37f): the panel's month calendar at full size. Previous and Next (or Page Up and Page Down, and the
// arrow keys a day or a week at a time) move through the months; Today goes back. The week starts as the region has it.
// calendar --selftest checks the month arithmetic (make test).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <velos/vui.h>

#define CELL_W 56
#define CELL_H 40

static int year, month, day;       // the day selected (month 0 to 11)
static int today_y, today_m, today_d;
static vui_widget *grid, *title;

static int days_in(int y, int m)
{
    static const int n[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return n[m] + (m == 1 && y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
}

static int weekday(int y, int m, int d) // 0 Monday (Sakamoto's method)
{
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    y -= m < 2;
    return ((y + y / 4 - y / 100 + y / 400 + t[m] + d) % 7 + 6) % 7;
}

static int column(int y, int m, int d) { return (weekday(y, m, d) + vui_week_sunday()) % 7; } // in the grid

static void move_days(int n) // the selection n days on, across months and years
{
    day += n;
    while (day < 1)
    {
        if (--month < 0)
            month = 11, year--;
        day += days_in(year, month);
    }
    while (day > days_in(year, month))
    {
        day -= days_in(year, month);
        if (++month > 11)
            month = 0, year++;
    }
}

static void move_months(int n)
{
    month += n;
    year += month < 0 ? -1 : month > 11 ? 1 : 0;
    month = (month + 12) % 12;
    if (day > days_in(year, month))
        day = days_in(year, month);
}

static void refresh(void)
{
    static const char *const names[] = { "January", "February", "March", "April", "May ", "June", "July", "August",
                                         "September", "October", "November", "December" };
    char text[48];
    snprintf(text, sizeof(text), "%s %d", _(names[month]), year);
    vui_label_set_text(title, text);
    vui_invalidate(grid);
}

static void grid_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = 7 * CELL_W; *ph = 7 * CELL_H; }

static void grid_draw(vui_widget *w)
{
    static const char *const names[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
    vui_fill(w->win, w->x, w->y, w->w, w->h, vui_theme.bg);
    int cw = w->w / 7;
    for (int d = 0; d < 7; d++)
    {
        const char *name = _(names[(d + 7 - vui_week_sunday()) % 7]);
        vui_text(w->win, w->x + d * cw + (cw - vui_text_width(name)) / 2, w->y + 12, name, vui_theme.disabled);
    }
    int col = column(year, month, 1);
    for (int d = 1, row = 1; d <= days_in(year, month); d++)
    {
        int x = w->x + col * cw, y = w->y + row * CELL_H;
        char text[4];
        snprintf(text, sizeof(text), "%d", d);
        bool today = year == today_y && month == today_m && d == today_d;
        if (d == day)
            vui_fill_round(w->win, x + 4, y + 4, cw - 8, CELL_H - 8, 6, vui_theme.button_hot);
        if (today)
            vui_fill_round(w->win, x + cw / 2 - 14, y + 6, 28, CELL_H - 12, 6, vui_theme.accent_on);
        vui_text(w->win, x + (cw - vui_text_width(text)) / 2, y + (CELL_H - VUI_FONT_H) / 2, text, today ? vui_theme.strong : vui_theme.fg);
        if (++col == 7)
            col = 0, row++;
    }
}

static int grid_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        vui_focus(w);
        int cw = w->w / 7, col = (e->x - w->x) / cw, row = (e->y - w->y) / CELL_H;
        int d = (row - 1) * 7 + col - column(year, month, 1) + 1;
        if (row >= 1 && d >= 1 && d <= days_in(year, month))
            day = d, refresh();
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    switch (e->key)
    {
    case VUI_KEY_LEFT: move_days(-1); break;
    case VUI_KEY_RIGHT: move_days(1); break;
    case VUI_KEY_UP: move_days(-7); break;
    case VUI_KEY_DOWN: move_days(7); break;
    case 104: move_months(-1); break; // Page Up
    case 109: move_months(1); break;  // Page Down
    default: return 0;
    }
    refresh();
    return 1;
}

static const struct vui_ops grid_ops = { grid_measure, NULL, grid_draw, grid_event, NULL };

static void on_prev(vui_widget *w, void *ctx) { (void)w, (void)ctx; move_months(-1); refresh(); }
static void on_next(vui_widget *w, void *ctx) { (void)w, (void)ctx; move_months(1); refresh(); }
static void on_today(vui_widget *w, void *ctx) { (void)w, (void)ctx; year = today_y, month = today_m, day = today_d; refresh(); }

static int selftest(void)
{
    int failed = 0;
#define CCHECK(c) do { if (!(c)) { printf("calendar-selftest: %s\n", #c); failed++; } } while (0)
    CCHECK(weekday(2026, 11, 14) == 0); // 14 December 2026 is a Monday
    CCHECK(weekday(2000, 0, 1) == 5);   // 1 January 2000 was a Saturday
    setenv("LANG", "he_IL.UTF-8", 1);
    CCHECK(column(2026, 11, 13) == 0 && column(2026, 11, 14) == 1); // where the week starts on Sunday
    setenv("LANG", "cs_CZ.UTF-8", 1);
    char number[] = "1.5 GB";
    CCHECK(column(2026, 11, 14) == 0 && strcmp(vui_decimal(number), "1,5 GB") == 0);
    CCHECK(days_in(2024, 1) == 29 && days_in(1900, 1) == 28 && days_in(2000, 1) == 29);
    year = 2026, month = 11, day = 30;
    move_days(7);
    CCHECK(year == 2027 && month == 0 && day == 6);
    year = 2026, month = 0, day = 31;
    move_months(1);
    CCHECK(month == 1 && day == 28);
    move_months(-2);
    CCHECK(year == 2025 && month == 11);
    printf(failed ? "calendar-selftest: %d failed\n" : "calendar-selftest: ok\n", failed);
    return failed != 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    year = today_y = tm.tm_year + 1900, month = today_m = tm.tm_mon, day = today_d = tm.tm_mday;
    vui_window *win = vui_window_new(_("Calendar"), 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    vui_widget *bar = vui_hbox(root);
    vui_button(bar, "‹", on_prev, NULL);
    vui_button(bar, _("Today"), on_today, NULL);
    vui_button(bar, "›", on_next, NULL);
    title = vui_label(bar, "");
    grid = calloc(1, sizeof(vui_widget));
    vui_widget_init(grid, root, &grid_ops);
    grid->flags |= VUI_FOCUSABLE | VUI_EXPAND;
    refresh();
    vui_focus(grid);
    return vui_run(win);
}
