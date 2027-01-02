// Disk utility (M59a): the disks and what is on them, drawn to scale; make, format, enlarge, check, mount and delete
// partitions, encrypt them (M36g), save and restore images, and what the disk says of its health. A window in front of
// vpart, mkfs, fsck, mount and vcrypt, which run as root behind one password (admin.h).
// disks --selftest: the parsing, the commands and whether every text fits, on made-up disks.
// shortcut: no exFAT (VEL OS has no mkfs for it) and no shrinking, as vpart
#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "admin.h"

struct part {           // or a free run: number 0
    int number;
    unsigned long long start, bytes;
    char dev[64], type[16], fs[16], mount[256], name[40];
    char plain[64];     // unlocked: its plain text's device; fs and mount are that one's then
    bool encrypted;
};
struct disk { char dev[64]; unsigned long long bytes; bool table; int first, count; };

static struct disk disks[16];
static struct part parts[256];
static int ndisks, nparts, disk = 0, row = -1; // row: of the selected disk's
static vui_window *win, *form;
static vui_widget *side, *bar, *list, *details, *status, *buttons[12];
static bool busy;

static void human(unsigned long long n, char *out, size_t size)
{
    const char *unit = "MB";
    double v = (double)n / 1048576;
    if (v >= 1024)
        v /= 1024, unit = "GB";
    if (v >= 1024)
        v /= 1024, unit = "TB";
    snprintf(out, size, v < 10 && unit[0] != 'M' ? "%.1f %s" : "%.0f %s", v, unit);
    vui_decimal(out);
}

static struct part *chosen(void)
{
    return ndisks > 0 && row >= 0 && row < disks[disk].count ? &parts[disks[disk].first + row] : NULL;
}

// ---- reading `vpart raw` ----

static int by_start(const void *a, const void *b)
{
    unsigned long long x = ((const struct part *)a)->start, y = ((const struct part *)b)->start;
    return x < y ? -1 : x > y;
}

static void parse(const char *text)
{
    char line[512];
    ndisks = nparts = 0;
    for (const char *s = text; *s; s += strcspn(s, "\n"), s += *s == '\n')
    {
        snprintf(line, sizeof(line), "%.*s", (int)strcspn(s, "\n"), s);
        struct disk *d = ndisks > 0 ? &disks[ndisks - 1] : NULL;
        struct part p = { 0 }, *last = nparts > 0 ? &parts[nparts - 1] : NULL;
        char word[16];
        int at = 0;
        if (strncmp(line, "disk ", 5) == 0 && ndisks < 16)
        {
            d = &disks[ndisks];
            *d = (struct disk){ .first = nparts };
            if (sscanf(line, "disk %63s %llu %15s", d->dev, &d->bytes, word) == 3)
                d->table = strcmp(word, "gpt") == 0, ndisks++;
        }
        else if (d != NULL && sscanf(line, "part %63s %d %llu %llu %15s %15s %255s %n", p.dev, &p.number, &p.start, &p.bytes, p.type, p.fs, p.mount, &at) == 7 && nparts < 256)
        {
            snprintf(p.name, sizeof(p.name), "%s", line + at);
            p.encrypted = strcmp(p.fs, "encrypted") == 0;
            parts[nparts++] = p, d->count++;
        }
        else if (last != NULL && sscanf(line, "plain %63s %15s %255s", p.plain, p.fs, p.mount) == 3)
        {
            strcpy(last->plain, p.plain), strcpy(last->fs, p.fs), strcpy(last->mount, p.mount);
        }
        else if (d != NULL && sscanf(line, "free %llu %llu", &p.start, &p.bytes) == 2 && nparts < 256)
            parts[nparts++] = p, d->count++;
    }
    for (int i = 0; i < ndisks; i++)
        qsort(&parts[disks[i].first], (size_t)disks[i].count, sizeof(parts[0]), by_start);
}

// ---- showing it ----

static bool mounted(const struct part *p) { return strcmp(p->mount, "-") != 0; }
static const char *kind(const struct part *p)
{
    return p->number == 0 ? _("Free space") : strcmp(p->type, "efi") == 0 ? _("Starts the computer (EFI)") : strcmp(p->type, "swap") == 0 ? _("Swap")
         : p->encrypted && !p->plain[0] ? _("Encrypted, locked") : strcmp(p->fs, "-") == 0 ? _("Not formatted")
         : strcmp(p->fs, "fat") == 0 ? "FAT32" : strcmp(p->fs, "exfat") == 0 ? "exFAT" : strcmp(p->fs, "ntfs") == 0 ? "NTFS" : p->fs;
}

enum { NEW, FORMAT, DELETE, GROW, CHECK, MOUNT, LOCK, PASSPHRASE, SAVE, RESTORE, ERASE, HEALTH };

// what the selected disk and partition allow; the rest is turned off
static bool can(int what)
{
    const struct part *p = chosen();
    bool part = p != NULL && p->number, idle = part && !mounted(p) && !p->plain[0];
    switch (what)
    {
    case NEW:        return !busy && p != NULL && !p->number;
    case FORMAT: case DELETE: case GROW: case SAVE: case RESTORE: return !busy && idle;
    case CHECK:      return !busy && part && !mounted(p);
    case MOUNT:      return !busy && part;
    case LOCK:       return !busy && part && p->encrypted && !(p->plain[0] && mounted(p));
    case PASSPHRASE: return !busy && part && p->encrypted;
    default:         return !busy && ndisks > 0;
    }
}

static void enable_tools(void)
{
    for (int i = 0; i <= HEALTH; i++)
        if (buttons[i])
            vui_enable(buttons[i], can(i));
}

static void set_busy(bool on)
{
    busy = on;
    enable_tools();
}

static void show_details(void)
{
    char text[700], size[32];
    struct part *p = chosen();
    enable_tools();
    if (ndisks == 0)
        return vui_label_set_text(details, " ");
    if (p == NULL)
    {
        human(disks[disk].bytes, size, sizeof(size));
        snprintf(text, sizeof(text), "%s, %s%s", disks[disk].dev, size, disks[disk].table ? "" : _(": no partition table. Erase the disk to use it"));
    }
    else
    {
        human(p->bytes, size, sizeof(size));
        snprintf(text, sizeof(text), "%s%s%s, %s%s%s%s", p->number ? p->dev : "", p->number ? ": " : "", kind(p), size,
                 p->encrypted && p->plain[0] ? _(", encrypted") : "", p->number && mounted(p) ? _(", in use at ") : "", p->number && mounted(p) ? p->mount : "");
    }
    vui_label_set_text(details, text);
    if (p != NULL && p->number)
    {
        vui_button_set_text(buttons[MOUNT], mounted(p) ? _("Eject") : _("Mount"));
        vui_button_set_text(buttons[LOCK], p->encrypted && !p->plain[0] ? _("Unlock…") : _("Lock"));
    }
}

static void show_parts(void)
{
    char line[400], size[32];
    vui_list_clear(list);
    for (int i = 0; ndisks > 0 && i < disks[disk].count; i++)
    {
        const struct part *p = &parts[disks[disk].first + i];
        human(p->bytes, size, sizeof(size));
        snprintf(line, sizeof(line), "%s  ·  %s  ·  %s%s%s", p->name[0] ? p->name : p->number ? p->dev + 5 : "", kind(p), size, p->number && mounted(p) ? "  ·  " : "",
                 p->number && mounted(p) ? p->mount : "");
        vui_list_add(list, p->name[0] || p->number ? line : line + strlen("  ·  "));
    }
    if (row >= 0)
        vui_list_select(list, row);
    vui_invalidate(bar);
    show_details();
}

static void show_disks(void)
{
    char line[120], size[32];
    if (disk >= ndisks)
        disk = 0;
    if (ndisks == 0 || row >= disks[disk].count)
        row = -1;
    vui_list_clear(side);
    for (int i = 0; i < ndisks; i++)
    {
        human(disks[i].bytes, size, sizeof(size));
        snprintf(line, sizeof(line), "%s  %s", disks[i].dev + 5, size);
        vui_list_icon(side, vui_list_add(side, line), "diskuse");
    }
    vui_list_select(side, disk);
    show_parts();
}

// the partitions side by side, each as wide as its share but wide enough to click
static void bar_boxes(int w, int *x, int *width)
{
    int n = disks[disk].count, least = 18;
    double total = (double)disks[disk].bytes;
    for (int i = 0; i < n; i++)
        width[i] = least + (int)((w - n * least) * ((double)parts[disks[disk].first + i].bytes / total));
    for (int i = 0, at = 0; i < n; at += width[i++])
        x[i] = at;
}

static void bar_draw(vui_widget *w)
{
    static const uint32_t colours[] = { 0x6F8BA8, 0x7FA97A, 0xC9A55E, 0xA07FB0, 0xC9706A, 0x6AA5A5 };
    int x[256], width[256];
    vui_fill_round(w->win, w->x, w->y, w->w, w->h, 6, vui_theme.field);
    if (ndisks == 0)
        return;
    bar_boxes(w->w, x, width);
    for (int i = 0; i < disks[disk].count; i++)
    {
        const struct part *p = &parts[disks[disk].first + i];
        const char *name = p->name[0] ? p->name : p->number ? p->dev + 5 : _("Free space");
        if (p->number)
            vui_fill_round(w->win, w->x + x[i] + 1, w->y + 2, width[i] - 2, w->h - 4, 5, colours[(p->number - 1) % 6]);
        if (i == row)
            vui_frame(w->win, w->x + x[i], w->y, width[i], w->h, vui_theme.accent);
        if (width[i] > 40)
            vui_text_fit(w->win, 0, w->x + x[i] + 8, w->y + (w->h - VUI_FONT_H) / 2, name, width[i] - 16, p->number ? 0x101418 : vui_theme.disabled);
    }
}

static int bar_event(vui_widget *w, const struct vui_event *e)
{
    int x[256], width[256];
    if (e->type != VUI_POINTER_DOWN || ndisks == 0)
        return 0;
    bar_boxes(w->w, x, width);
    for (int i = 0; i < disks[disk].count; i++)
        if (e->x - w->x >= x[i] && e->x - w->x < x[i] + width[i])
            row = i;
    show_parts();
    return 1;
}

static void bar_measure(vui_widget *w, int *width, int *height) { (void)w, *width = 480, *height = 56; }
static const struct vui_ops bar_ops = { .measure = bar_measure, .draw = bar_draw, .event = bar_event };

static void on_disk(vui_widget *w, void *ctx) { (void)ctx; disk = vui_list_selected(w), row = -1; show_parts(); }
static void on_row(vui_widget *w, void *ctx) { (void)ctx; row = vui_list_selected(w); vui_invalidate(bar); show_details(); }

// ---- doing it ----

static void refreshed(int code, const char *out, void *ctx)
{
    (void)ctx;
    if (code != 0)
        return vui_label_set_text(status, code < 0 ? _("Only an administrator can look at the disks") : _("The disks can't be read"));
    parse(out);
    show_disks();
}
static void refresh(void) { admin_run(refreshed, NULL, "vpart raw"); }

static void finished(int code, const char *out, void *ctx) // ctx: what to say when it went well
{
    char last[200] = "";
    set_busy(false);
    for (const char *s = out; *s; s += strcspn(s, "\n"), s += *s == '\n') // the last line says it best
        if (*s != '\n')
            snprintf(last, sizeof(last), "%.*s", (int)strcspn(s, "\n"), s);
    vui_label_set_text(status, code == 0 ? _((const char *)ctx) : code < 0 ? _("Stopped: that needs an administrator") : last[0] ? last : _("That did not work"));
    if (code != 0 && strchr(out, '\n') != NULL && strchr(out, '\n')[1] != '\0')
        vui_message_box(_("Disk utility"), out);
    refresh();
}

static bool ready(void)
{
    if (busy)
        vui_label_set_text(status, _("Wait until this is done"));
    return !busy;
}

#define DO(said, wait, ...) (set_busy(true), vui_label_set_text(status, wait), admin_run(finished, said, __VA_ARGS__))

static char target[64];      // what the open question is about, which the selection may leave meanwhile
static int target_number;
static struct part target_part;

static bool take_target(bool need_free, bool idle) // the selected partition (or free space); says why not
{
    struct part *p = chosen();
    if (!ready())
        return false;
    if (p == NULL || (p->number == 0) != need_free)
        return vui_label_set_text(status, need_free ? _("Choose free space first") : _("Choose a partition first")), false;
    if (idle && p->number && (mounted(p) || p->plain[0]))
        return vui_label_set_text(status, mounted(p) ? _("It is in use: eject it first") : _("Lock it first")), false;
    target_part = *p;
    snprintf(target, sizeof(target), "%s", disks[disk].dev);
    target_number = p->number;
    return true;
}

// the form for a new partition and for formatting one
static vui_widget *size_box, *name_box, *pass_box, *pass_again, *format_choice, *form_message;
static bool form_new;
static const char *const formats[] = { N_("ext4: for VEL OS and Linux"), N_("FAT32: for every computer") };

static vui_widget *form_row(vui_widget *root, const char *label)
{
    vui_widget *r = vui_hbox(root);
    vui_expand(vui_label(r, label));
    return r;
}

static void form_close(vui_widget *w, void *ctx) { (void)w, (void)ctx; vui_window_close(form); form = NULL; }
static void form_closed(vui_window *w, void *ctx) { (void)ctx; vui_window_close(w); form = NULL; }

// the commands that put a filesystem on $P; freed by the caller
static char *mkfs_script(int format, const char *pass, uid_t uid, gid_t gid)
{
    char *q = admin_quote(pass), *out = NULL;
    const char *plain = "";
    char *crypt = NULL;
    if (pass[0])
    {
        plain = "c";
        if (asprintf(&crypt, "printf '%%s\\n%%s\\n' %s %s | vcrypt format $P --yes && printf '%%s\\n' %s | vcrypt open $P && ", q, q, q) < 0)
            abort();
    }
    int n = format == 0 ? asprintf(&out, "%smkfs.ext4 -q -F -E root_owner=%u:%u $P%s", crypt ? crypt : "", uid, gid, plain)
                        : asprintf(&out, "%smkfs.fat -F 32 $P%s", crypt ? crypt : "", plain);
    if (n < 0)
        abort();
    free(crypt);
    free(q);
    return out;
}

static void form_ok(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    const char *pass = vui_textbox_text(pass_box), *size = size_box ? vui_textbox_text(size_box) : "";
    unsigned long long mib = strtoull(size, NULL, 10);
    int format = vui_choice_selected(format_choice);
    if (strcmp(pass, vui_textbox_text(pass_again)) != 0)
        return vui_label_set_text(form_message, _("The passphrases differ"));
    if (strlen(pass) > 127)
        return vui_label_set_text(form_message, _("The passphrase is too long"));
    if (form_new && size[0] && (mib < 8 || mib > target_part.bytes >> 20 || size[strspn(size, "0123456789")]))
        return vui_label_set_text(form_message, _("The size is not between 8 and the free space"));
    char *mk = mkfs_script(format, pass, getuid(), getgid());
    if (form_new)
    {
        char *name = admin_quote(vui_textbox_text(name_box)), bytes[32] = "max";
        if (size[0] && mib < target_part.bytes >> 20)
            snprintf(bytes, sizeof(bytes), "%lluM", mib);
        DO(N_("The partition is ready"), _("Making the partition…"), "P=$(vpart add %s %s %s %s) && %s", target, bytes, format == 0 ? "linux" : "data", name, mk);
        free(name);
    }
    else
        DO(N_("Formatted"), _("Formatting…"), "P=%s; %s", target_part.dev, mk);
    memset(mk, 0, strlen(mk));
    free(mk);
    form_close(NULL, NULL);
}

static void open_form(bool is_new)
{
    static const char *shown[2];
    char text[64];
    if (form != NULL)
        return;
    form_new = is_new;
    form = vui_window_new(is_new ? _("New partition") : _("Format"), 460, 0);
    if (form == NULL)
        return;
    vui_on_close(form, form_closed, NULL);
    vui_widget *root = vui_root(form);
    size_box = NULL;
    if (is_new)
    {
        name_box = vui_textbox(form_row(root, _("Name")), 22);
        size_box = vui_textbox(form_row(root, _("Size in MB")), 22);
        snprintf(text, sizeof(text), "%llu", target_part.bytes >> 20);
        vui_textbox_placeholder(size_box, text, false);
    }
    else
    {
        char warn[200];
        snprintf(warn, sizeof(warn), _("Everything on %s (%s) will be erased."), target_part.dev, target_part.name[0] ? target_part.name : kind(&target_part));
        vui_label(root, warn);
    }
    for (int i = 0; i < 2; i++)
        shown[i] = _(formats[i]);
    format_choice = vui_choice(form_row(root, _("Format")), shown, 2, 0, NULL, NULL);
    pass_box = vui_textbox(form_row(root, _("Passphrase to encrypt it")), 22);
    vui_textbox_set_password(pass_box, true);
    vui_textbox_placeholder(pass_box, _("not encrypted"), false);
    pass_again = vui_textbox(form_row(root, _("The passphrase again")), 22);
    vui_textbox_set_password(pass_again, true);
    form_message = vui_label(root, " ");
    vui_widget *r = vui_hbox(root);
    vui_expand(vui_label(r, ""));
    vui_button(r, _("Cancel"), form_close, NULL);
    vui_button_set_default(vui_button(r, is_new ? _("Make it") : _("Erase and format"), form_ok, NULL));
}

// one or three passphrases: unlock, or change it
static vui_widget *old_box;
static void unlock_ok(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char *q = admin_quote(vui_textbox_text(old_box));
    DO(N_("Unlocked"), _("Unlocking…"), "printf '%%s\\n' %s | vcrypt open %s", q, target_part.dev);
    free(q);
    form_close(NULL, NULL);
}
static void passwd_ok(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (strcmp(vui_textbox_text(pass_box), vui_textbox_text(pass_again)) != 0 || !vui_textbox_text(pass_box)[0])
        return vui_label_set_text(form_message, _("The passphrases differ"));
    char *q = admin_quote(vui_textbox_text(old_box)), *n = admin_quote(vui_textbox_text(pass_box));
    DO(N_("The passphrase is changed"), _("Changing the passphrase…"), "printf '%%s\\n%%s\\n%%s\\n' %s %s %s | vcrypt passwd %s", q, n, n, target_part.dev);
    free(q), free(n);
    form_close(NULL, NULL);
}
static void open_pass(bool change)
{
    if (form != NULL || (form = vui_window_new(change ? _("Change the passphrase") : _("Unlock"), 420, 0)) == NULL)
        return;
    vui_on_close(form, form_closed, NULL);
    vui_widget *root = vui_root(form);
    old_box = vui_textbox(form_row(root, change ? _("Passphrase now") : _("Passphrase")), 22);
    vui_textbox_set_password(old_box, true);
    if (change)
    {
        vui_textbox_set_password(pass_box = vui_textbox(form_row(root, _("New passphrase")), 22), true);
        vui_textbox_set_password(pass_again = vui_textbox(form_row(root, _("The passphrase again")), 22), true);
    }
    else
        vui_textbox_on_enter(old_box, unlock_ok, NULL);
    form_message = vui_label(root, " ");
    vui_widget *r = vui_hbox(root);
    vui_expand(vui_label(r, ""));
    vui_button(r, _("Cancel"), form_close, NULL);
    vui_button_set_default(vui_button(r, _("OK"), change ? passwd_ok : unlock_ok, NULL));
    vui_focus(old_box);
}

static void yes_delete(void *ctx) { (void)ctx; DO(N_("Deleted"), _("Deleting…"), "vpart delete %s %d --yes", target, target_number); }
static void yes_erase(void *ctx) { (void)ctx; DO(N_("The disk is empty"), _("Erasing…"), "vpart new %s --yes", target); }
static char image[1024];
static void yes_restore(void *ctx)
{
    (void)ctx;
    char *q = admin_quote(image);
    // a larger image would be cut off, so it is refused; a shorter one leaves the rest as it is
    DO(N_("The image is on the partition"), _("Writing the image…"), "test $(stat -c %%s %s) -le %llu || { echo 'The image is larger than the partition'; false; } && dd if=%s of=%s bs=1M 2>/dev/null && sync",
       q, target_part.bytes, q, target_part.dev);
    free(q);
}
static void on_save_path(const char *path, void *ctx)
{
    (void)ctx;
    char *q = admin_quote(path);
    // made by the user first, so that root writes only where they may
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        vui_label_set_text(status, _("The image can't be written there"));
    else
        DO(N_("The image is saved"), _("Saving the image…"), "dd if=%s of=%s bs=1M 2>/dev/null && sync", target_part.dev, q);
    if (fd >= 0)
        close(fd);
    free(q);
}
static void on_restore_path(const char *path, void *ctx)
{
    (void)ctx;
    char text[400];
    snprintf(image, sizeof(image), "%s", path);
    snprintf(text, sizeof(text), _("Everything on %s will be replaced by the image."), target_part.dev);
    vui_confirm(_("Restore an image"), text, _("Restore"), yes_restore, NULL);
}

static void health_shown(int code, const char *out, void *ctx)
{
    (void)ctx;
    set_busy(false);
    vui_label_set_text(status, " ");
    vui_message_box(_("Health"), code < 0 ? _("Stopped: that needs an administrator") : out);
}

static void on_button(vui_widget *w, void *which)
{
    (void)w;
    char text[300];
    struct part *p = &target_part;
    switch ((int)(long)which)
    {
        case NEW:
            if (take_target(true, false))
                open_form(true);
            break;
        case FORMAT:
            if (take_target(false, true))
                open_form(false);
            break;
        case DELETE:
            if (!take_target(false, true))
                break;
            snprintf(text, sizeof(text), _("Everything on %s (%s) will be lost."), p->dev, p->name[0] ? p->name : kind(p));
            vui_confirm(_("Delete"), text, _("Delete"), yes_delete, NULL);
            break;
        case GROW:
            if (take_target(false, true))
                DO(N_("It is as large as it can be"), _("Making it larger…"), "vpart grow %s %d max", target, target_number);
            break;
        case CHECK:
            if (!take_target(false, false))
                break;
            if (mounted(p))
                vui_label_set_text(status, _("It is in use: eject it first"));
            else if (strcmp(p->fs, "fat") == 0)
                DO(N_("Checked: it is in order"), _("Checking…"), "fsck.fat -a %s || test $? = 1", p->plain[0] ? p->plain : p->dev);
            else
                DO(N_("Checked: it is in order"), _("Checking…"), "e2fsck -f -p %s || test $? = 1", p->plain[0] ? p->plain : p->dev);
            break;
        case MOUNT:
            if (!take_target(false, false))
                break;
            if (mounted(p))
            {
                char *q = admin_quote(p->mount);
                DO(N_("It can be taken out"), _("Ejecting…"), "umount %s && sync", q);
                free(q);
            }
            else
                DO(N_("Its files are in /media"), _("Mounting…"), "mkdir -p /media/%s && mount %s /media/%s", p->dev + 5, p->plain[0] ? p->plain : p->dev, p->dev + 5);
            break;
        case LOCK:
            if (!take_target(false, false))
                break;
            if (!p->encrypted)
                vui_label_set_text(status, _("It is not encrypted"));
            else if (p->plain[0])
                DO(N_("Locked"), _("Locking…"), "%s vcrypt close %s", mounted(p) ? "echo in use; false;" : "", p->dev);
            else
                open_pass(false);
            break;
        case PASSPHRASE:
            if (!take_target(false, false))
                break;
            if (p->encrypted)
                open_pass(true);
            else
                vui_label_set_text(status, _("It is not encrypted"));
            break;
        case SAVE:
            if (take_target(false, true))
            {
                vui_window *d = vui_file_dialog(_("Save an image"), true, getenv("HOME"), NULL, on_save_path, NULL);
                snprintf(text, sizeof(text), "%s.img", p->dev + 5);
                if (d)
                    vui_file_dialog_name(d, text);
            }
            break;
        case RESTORE:
            if (take_target(false, true))
                vui_file_dialog(_("Restore an image"), false, getenv("HOME"), "*.img", on_restore_path, NULL);
            break;
        case ERASE:
            if (!ready() || ndisks == 0)
                break;
            snprintf(target, sizeof(target), "%s", disks[disk].dev);
            snprintf(text, sizeof(text), _("Every partition on %s and everything on them will be lost."), target);
            vui_confirm(_("Erase the disk"), text, _("Erase"), yes_erase, NULL);
            break;
        case HEALTH:
            if (ready() && ndisks > 0)
            {
                set_busy(true);
                admin_run(health_shown, NULL, "vpart health %s", disks[disk].dev);
            }
            break;
    }
}

static void on_menu(int id, void *ctx) { (void)ctx; on_button(NULL, (void *)(long)id); }

static void on_more(vui_widget *w, void *ctx)
{
    (void)ctx;
    static const struct { const char *text; int id; } rest[] = { { N_("Format…"), FORMAT }, { N_("Make larger"), GROW }, { N_("Passphrase…"), PASSPHRASE },
        { NULL, 0 }, { N_("Save an image…"), SAVE }, { N_("Restore an image…"), RESTORE }, { NULL, 0 }, { N_("Erase the disk…"), ERASE } };
    struct vui_menu_item items[8] = { 0 };
    for (int i = 0; i < 8; i++)
        if (rest[i].text)
            items[i] = (struct vui_menu_item){ .text = _(rest[i].text), .id = rest[i].id, .flags = can(rest[i].id) ? 0 : VUI_MENU_DISABLED };
    vui_menu_open(win, w->x, w->y, w->w, w->h, 'b', items, 8, on_menu, NULL);
}

static void build(void)
{
    static const struct { const char *text, *icon; int id; } tools[] = { { N_("New partition…"), "plus", NEW }, { N_("Delete…"), "trash", DELETE },
        { N_("Mount"), "eject", MOUNT }, { N_("Unlock…"), "lock", LOCK }, { N_("Check"), "check", CHECK }, { N_("Health"), "taskman", HEALTH } };
    vui_widget *top = vui_toolbar(win);
    vui_toolbar_title(top);
    for (int i = 0; i < 6; i++)
        buttons[tools[i].id] = vui_tool(top, _(tools[i].text), tools[i].icon, on_button, (void *)(long)tools[i].id);
    vui_tool(top, _("More"), "more", on_more, NULL);
    vui_widget *both = vui_hbox(vui_root(win));
    vui_expand(both);
    vui_box_set(vui_root(win), 0, 0);
    vui_box_set(both, 0, 0);
    side = vui_list(both, 12, on_disk, NULL);
    vui_list_sidebar(side);
    vui_name(side, _("Disks"));
    vui_widget *right = vui_vbox(both);
    vui_box_set(right, 12, 8);
    vui_expand(right);
    bar = calloc(1, sizeof(*bar));
    vui_widget_init(bar, right, &bar_ops);
    list = vui_list(right, 8, on_row, NULL);
    vui_name(list, _("Partitions"));
    details = vui_label(right, " ");
    status = vui_label(right, " ");
}

static int selftest(void)
{
    int bad = 0;
    parse("disk /dev/vda 17179869184 gpt\npart /dev/vda2 2 538968064 12884901888 linux encrypted - VEL OS\nplain /dev/vda2c ext4 /\n"
          "part /dev/vda1 1 1048576 536870912 efi fat /boot VEL OS boot\nfree 13423869952 3755999232\ndisk /dev/sda 1048576000 none\n");
    bad += ndisks != 2 || nparts != 3 || disks[0].count != 3 || parts[0].number != 1 || strcmp(parts[1].mount, "/") != 0 || !parts[1].encrypted
           || strcmp(parts[1].fs, "ext4") != 0 || strcmp(parts[1].name, "VEL OS") != 0 || parts[2].number != 0;
    if (bad)
        printf("disks-selftest: parsing\n");
    char *q = admin_quote("it's; rm $HOME"), *mk = mkfs_script(0, "a'b", 1000, 1000);
    if (strcmp(q, "'it'\\''s; rm $HOME'") != 0 || strstr(mk, "vcrypt open $P && mkfs.ext4 -q -F -E root_owner=1000:1000 $Pc") == NULL)
        printf("disks-selftest: quoting: %s %s\n", q, mk), bad++;
    for (row = -1; row < 3; row++)
    {
        show_disks();
        vui_update(win);
        if (vui_cut_off(vui_root(win)))
            printf("disks-selftest: a text is cut off (%d)\n", row), bad++;
    }
    row = 2;
    take_target(true, false);
    for (int i = 0; i < 2; i++)
    {
        open_form(i == 0);
        vui_update(form);
        bad += vui_cut_off(vui_root(form));
        form_close(NULL, NULL);
        open_pass(i == 0);
        vui_update(form);
        bad += vui_cut_off(vui_root(form));
        form_close(NULL, NULL);
    }
    printf(bad ? "disks-selftest: FAILED\n" : "disks-selftest: ok\n");
    return bad != 0;
}

int main(int argc, char **argv)
{
    admin_helper(argc, argv);
    win = vui_window_new(_("Disk utility"), 760, 0);
    if (win == NULL)
        return fprintf(stderr, "disks: run me from wm\n"), 1;
    admin.win = win;
    admin.program = "/bin/disks";
    build();
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    show_disks();
    refresh();
    return vui_run(win) < 0;
}
