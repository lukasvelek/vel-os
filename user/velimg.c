// velimg (M54b): app images, one file to download that installs a bundle (M54a). An image is "VELIMG1\n", the signer's
// ed25519 public key (32 bytes, zeros when unsigned), the signature of the rest (64 bytes) and the rest: Name.app as a
// USTAR tar compressed with zstd. It is read here, never mounted, and only files, directories and links to a name
// next to them, all under Name.app/, come out of it.
//   velimg make OUT.velimg DIR/Name.app [SEED]   SEED: a file whose first 32 bytes are the signing key's seed
//   velimg check IMG                             who signed it: 0 a known key, 3 unknown or unsigned, 1 a bad signature
//   velimg install IMG DEST [--accept]           unpacks Name.app into DEST; an unknown key or none needs --accept
//   velimg update IMG BUNDLE                     M54c: replaces BUNDLE by the image's app if the key that signed the
//                                                installed one (its Signer file) signed it too; 4 while it is open
//   velimg IMG                                   the installer window (the file manager opens .velimg with it)
// Known keys: lines "HEX NAME" in /etc/velimg/keys and ~/.config/velimg/keys.
// The window shows the app's icon (and share/background.png behind it, 480 x 200, if the app has one): dragged onto one of the two
// folders it is installed there, as the buttons do. An image that fetch downloaded says where from (user.xdg.origin.url); an app
// installed from it for one person keeps that, and velrun asks before its first start.
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "trash.h"
#include "monocypher-ed25519.h"

#define MAGIC "VELIMG1\n"
#define HEADER (8 + 32 + 64)
#define MAX_IMAGE (512L << 20)

static unsigned char *image;
static long image_len;
static char signer[160], app[128], image_path[PATH_MAX], signer_hex[65]; // signer_hex: "" unless validly signed
static int trust; // 0 known, 3 unknown or unsigned, 1 bad
static const char *only_app; // update: the image must hold this app
static char origin[256];     // where the image was downloaded from, or ""
static int progress_fd = -1; // unpack writes how much of the image is done (0 to 100, a byte each) here

#define ORIGIN "user.xdg.origin.url" // as curl --xattr and the browsers on Linux name it

static int read_all(int fd, unsigned char **out, long max)
{
    long cap = 1 << 16, len = 0;
    unsigned char *buf = malloc(cap);
    ssize_t n;
    while (buf != NULL && (n = read(fd, buf + len, cap - len)) > 0)
        if ((len += n) == cap)
        {
            unsigned char *more = cap * 2 <= max ? realloc(buf, cap * 2) : NULL;
            if (more == NULL)
                return free(buf), -1;
            buf = more, cap *= 2;
        }
    *out = buf;
    return buf == NULL ? -1 : len;
}

static int load(const char *path)
{
    int fd = open(path, O_RDONLY);
    image_len = fd < 0 ? -1 : read_all(fd, &image, MAX_IMAGE);
    ssize_t n = fd < 0 ? -1 : fgetxattr(fd, ORIGIN, origin, sizeof(origin) - 1);
    origin[n > 0 ? n : 0] = '\0';
    for (char *p = origin; *p; p++)
        if (*p < ' ' || *p == 127)
            *p = '?';
    if (fd >= 0)
        close(fd);
    if (image_len < HEADER || memcmp(image, MAGIC, 8) != 0)
        return fprintf(stderr, "velimg: %s is not an app image\n", path), -1;
    snprintf(image_path, sizeof(image_path), "%s", path);
    return 0;
}

static void known_name(const char *hex, const char *file, char *name, size_t size)
{
    char line[256], key[80], who[128];
    FILE *f = fopen(file, "r");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (sscanf(line, "%79s %127[^\n]", key, who) == 2 && strcmp(key, hex) == 0)
            snprintf(name, size, "%s", who);
    if (f != NULL)
        fclose(f);
}

// sets signer and trust from the loaded image
static void check_image(void)
{
    const unsigned char *pub = image + 8, *sig = image + 40;
    static const unsigned char zero[32];
    if (memcmp(pub, zero, 32) == 0)
    {
        snprintf(signer, sizeof(signer), "%s", _("Not signed: nobody vouches for this app"));
        trust = 3;
        return;
    }
    if (crypto_ed25519_check(sig, pub, image + HEADER, image_len - HEADER) != 0)
    {
        snprintf(signer, sizeof(signer), "%s", _("The signature is bad: the image was changed"));
        trust = 1;
        return;
    }
    char hex[65], name[128] = "", mine[PATH_MAX];
    for (int i = 0; i < 32; i++)
        sprintf(hex + 2 * i, "%02x", pub[i]);
    memcpy(signer_hex, hex, sizeof(hex));
    known_name(hex, "/etc/velimg/keys", name, sizeof(name));
    snprintf(mine, sizeof(mine), "%s/.config/velimg/keys", getenv("HOME") ? getenv("HOME") : "");
    known_name(hex, mine, name, sizeof(name));
    if (name[0])
        snprintf(signer, sizeof(signer), _("Signed by %s"), name), trust = 0;
    else
        snprintf(signer, sizeof(signer), _("Signed by an unknown developer (key %.16s...)"), hex), trust = 3;
}

// ---- the tar inside: zstd -d of the payload, read here ----

static long octal(const unsigned char *field, int width)
{
    long v = 0;
    for (int i = 0; i < width && field[i] >= '0' && field[i] <= '7'; i++)
        v = v * 8 + field[i] - '0';
    return v;
}

static int read_full(int fd, void *buf, size_t len)
{
    for (size_t done = 0; done < len;)
    {
        ssize_t n = read(fd, (char *)buf + done, len - done);
        if (n <= 0)
            return -1;
        done += n;
    }
    return 0;
}

// a name inside Name.app: relative, no empty, "." or ".." parts; sets app from the first; 0 or -1
static int good_name(char *name, int is_dir)
{
    size_t len = strlen(name);
    if (is_dir && len > 1 && name[len - 1] == '/')
        name[--len] = '\0';
    char copy[260], *part, *next;
    snprintf(copy, sizeof(copy), "%s", name);
    int first = 1;
    for (part = copy; part != NULL; part = next, first = 0)
    {
        if ((next = strchr(part, '/')) != NULL)
            *next++ = '\0';
        if (*part == '\0' || strcmp(part, ".") == 0 || strcmp(part, "..") == 0)
            return -1;
        if (first)
        {
            size_t pl = strlen(part);
            if (pl < 5 || strcmp(part + pl - 4, ".app") != 0 || part[0] == '.' || (app[0] && strcmp(app, part) != 0)
                || (only_app && strcmp(only_app, part) != 0))
                return -1;
            snprintf(app, sizeof(app), "%s", part);
        }
    }
    return 0;
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode))
    {
        DIR *d = opendir(path);
        for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            {
                char sub[PATH_MAX];
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                remove_tree(sub);
            }
        if (d != NULL)
            closedir(d);
        rmdir(path);
    }
    else
        unlink(path);
}

// unpacks the payload into dest/.Name.app.part (part: that directory), then renames it into place (replace: over the
// app of that name, which must be there); NULL or an error message
// the image's tar as a pipe from zstd (*pid), which reads *in; -1 on failure
static int open_tar(pid_t *pid, int *in)
{
    char tmp[] = "/tmp/velimg-XXXXXX";
    int pipefd[2];
    *in = mkstemp(tmp);
    if (*in < 0 || write(*in, image + HEADER, image_len - HEADER) != image_len - HEADER || lseek(*in, 0, SEEK_SET) < 0 || pipe(pipefd) < 0)
        return -1;
    unlink(tmp);
    if ((*pid = fork()) == 0)
    {
        dup2(*in, 0);
        dup2(pipefd[1], 1);
        close(pipefd[0]); // or, when the tar ends before zstd's output does, zstd never gets EPIPE and waits for us
        execl("/usr/bin/zstd", "zstd", "-d", "-q", "-c", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    return pipefd[0];
}

// the app's file `wanted` (a path in the bundle, at most max bytes) into a temporary file whose path goes to out; 0, or -1
static int peek(const char *wanted, long max, char *out, size_t size)
{
    pid_t pid;
    int in, tar = open_tar(&pid, &in), found = -1;
    if (tar < 0)
        return -1;
    unsigned char h[512];
    char buf[4096];
    while (found < 0 && read_full(tar, h, 512) == 0 && h[0] != '\0')
    {
        char name[101];
        long len = octal(h + 124, 12);
        snprintf(name, sizeof(name), "%.100s", (char *)h);
        const char *rest = strchr(name, '/');
        bool it = rest != NULL && strcmp(rest + 1, wanted) == 0 && (h[156] == '0' || h[156] == '\0') && len <= max;
        snprintf(out, size, "/tmp/velimg-XXXXXX");
        int fd = it ? mkstemp(out) : -1;
        long left = (len + 511) / 512 * 512, data = len;
        while (left > 0)
        {
            long n = left < (long)sizeof(buf) ? left : (long)sizeof(buf);
            if (read_full(tar, buf, (size_t)n) < 0)
                break;
            if (fd >= 0 && data > 0 && write(fd, buf, (size_t)(data < n ? data : n)) < 0)
                break;
            left -= n, data -= n;
        }
        if (fd >= 0)
            close(fd), found = left <= 0 ? 0 : (unlink(out), -2);
        if (left > 0 || len < 0)
            break;
    }
    close(tar), close(in);
    waitpid(pid, NULL, 0);
    return found == 0 ? 0 : -1;
}

static const char *unpack(const char *dest, char *part, size_t part_size, int replace)
{
    pid_t pid;
    int in, tar = open_tar(&pid, &in), last = -1;
    if (tar < 0)
        return N_("cannot write a temporary file");
    const char *err = NULL;
    app[0] = '\0';
    part[0] = '\0';
    unsigned char h[512];
    char buf[65536];
    while (err == NULL)
    {
        int done = (int)(lseek(in, 0, SEEK_CUR) * 100 / (image_len - HEADER + 1)); // zstd's place in it: the descriptor is the same
        if (progress_fd >= 0 && done != last && write(progress_fd, &(char){ (char)(last = done) }, 1) < 0)
            progress_fd = -1;
        if (read_full(tar, h, 512) < 0)
        {
            err = N_("the image is damaged");
            break;
        }
        if (h[0] == '\0')
            break;
        if (memcmp(h + 257, "ustar", 5) != 0)
        {
            err = N_("the image holds no USTAR tar");
            break;
        }
        char name[260], target[101], path[PATH_MAX];
        if (h[345] != '\0')
            snprintf(name, sizeof(name), "%.155s/%.100s", (char *)h + 345, (char *)h);
        else
            snprintf(name, sizeof(name), "%.100s", (char *)h);
        long size = octal(h + 124, 12);
        int type = h[156], mode = octal(h + 100, 8) & 0755; // never setuid, never writable by others
        snprintf(target, sizeof(target), "%.100s", (char *)h + 157);
        if (good_name(name, type == '5') < 0)
        {
            err = N_("a file in the image is outside its app");
            break;
        }
        if (part[0] == '\0')
        {
            snprintf(part, part_size, "%s/.%s.part", dest, app);
            remove_tree(part);
            if (mkdir(part, 0755) < 0)
            {
                err = N_("cannot write into the folder");
                break;
            }
        }
        // the name without its "Name.app" part, under part
        const char *rest = name + strlen(app);
        snprintf(path, sizeof(path), "%s%s", part, rest);
        if (type == '5')
        {
            if (*rest && mkdir(path, mode | 0700) < 0)
                err = N_("cannot make a folder");
        }
        else if (type == '2')
        {
            // a link may only name a file next to it: one to elsewhere could lead later entries out of the app
            if (target[0] == '\0' || strchr(target, '/') != NULL || strcmp(target, "..") == 0 || symlink(target, path) < 0)
                err = N_("a link in the image leads outside its folder");
        }
        else if (type == '0' || type == '\0')
        {
            int out = *rest ? open(path, O_WRONLY | O_CREAT | O_EXCL, mode) : -1;
            if (out < 0)
                err = N_("cannot write a file");
            for (long left = size; err == NULL && left > 0;)
            {
                size_t n = left < (long)sizeof(buf) ? (size_t)left : sizeof(buf);
                if (read_full(tar, buf, n) < 0 || write(out, buf, n) != (ssize_t)n)
                    err = N_("the image is damaged");
                left -= n;
            }
            if (out >= 0)
                close(out);
            if (err == NULL && size % 512 && read_full(tar, buf, 512 - size % 512) < 0)
                err = N_("the image is damaged");
            continue;
        }
        else
            err = N_("the image holds something that is neither a file, a folder nor a link");
    }
    close(tar);
    close(in);
    int status;
    waitpid(pid, &status, 0);
    if (err == NULL && part[0] == '\0')
        err = N_("the image is empty");
    char final[PATH_MAX], old[PATH_MAX + 8], signer_file[PATH_MAX + 8];
    if (err == NULL && signer_hex[0]) // M54c: the key an update must be signed by
    {
        snprintf(signer_file, sizeof(signer_file), "%s/Signer", part);
        FILE *f = fopen(signer_file, "w");
        if (f == NULL || fprintf(f, "%s\n", signer_hex) < 0 || fclose(f) != 0)
            err = N_("cannot write the app's Signer");
    }
    if (err == NULL && origin[0] && !replace && strcmp(dest, "/Applications") != 0) // for everyone: who gave the password has read it in the window
        setxattr(part, ORIGIN, origin, strlen(origin), 0);
    if (err == NULL)
    {
        snprintf(final, sizeof(final), "%s/%s", dest, app);
        snprintf(old, sizeof(old), "%s/.%s.old", dest, app);
        struct stat st;
        int there = lstat(final, &st) == 0;
        if (there != replace)
            err = there ? N_("an app of that name is there already") : N_("the image holds another app");
        else if (replace && (remove_tree(old), rename(final, old) < 0))
            err = N_("cannot move the old app away");
        else if (rename(part, final) < 0)
            err = N_("cannot put the app in place"), replace ? rename(old, final) : 0;
        else if (replace)
            remove_tree(old);
    }
    if (err != NULL && part[0])
        remove_tree(part);
    return err;
}

static int install(const char *dest, int accept)
{
    check_image();
    if (trust == 1 || (trust == 3 && !accept))
    {
        fprintf(stderr, "velimg: %s%s\n", signer, trust == 3 ? " (--accept installs it anyway)" : "");
        return trust;
    }
    char part[PATH_MAX];
    const char *err = unpack(dest, part, sizeof(part), 0);
    if (err != NULL)
        return fprintf(stderr, "velimg: %s\n", err), 1;
    printf("velimg: installed %s/%s\n", dest, app);
    return 0;
}

// 1 if a program of the bundle runs (its Path in /proc/PID/status, which keeps 63 characters, starts with the bundle's)
static int running(const char *bundle)
{
    char prefix[PATH_MAX + 2];
    snprintf(prefix, sizeof(prefix), "%s/", bundle);
    size_t len = strlen(prefix) < 63 ? strlen(prefix) : 63;
    DIR *d = opendir("/proc");
    int found = 0;
    for (struct dirent *e; d != NULL && !found && (e = readdir(d)) != NULL;)
    {
        char path[300], line[300];
        snprintf(path, sizeof(path), "/proc/%s/status", e->d_name);
        FILE *f = e->d_name[0] >= '0' && e->d_name[0] <= '9' ? fopen(path, "r") : NULL;
        int zombie = 0, mine = 0;
        while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        {
            if (strncmp(line, "Path:\t", 6) == 0)
                mine = strncmp(line + 6, prefix, len) == 0;
            zombie |= strncmp(line, "State:\tZ", 9) == 0;
        }
        if (f != NULL)
            fclose(f);
        found = mine && !zombie;
    }
    if (d != NULL)
        closedir(d);
    return found;
}

static int update(const char *bundle)
{
    check_image();
    char want[80] = "", file[PATH_MAX + 8], dest[PATH_MAX];
    snprintf(file, sizeof(file), "%s/Signer", bundle);
    FILE *f = fopen(file, "r");
    if (f == NULL || fscanf(f, "%79s", want) != 1)
        want[0] = '\0';
    if (f != NULL)
        fclose(f);
    if (want[0] == '\0' || strcmp(want, signer_hex) != 0)
        return fprintf(stderr, "velimg: the update is not signed by the key that signed %s\n", bundle), 1;
    if (running(bundle))
        return fprintf(stderr, "velimg: %s is open; it updates once it is closed\n", bundle), 4;
    snprintf(dest, sizeof(dest), "%s", bundle);
    char *slash = strrchr(dest, '/');
    if (slash == NULL)
        return 2;
    *slash = '\0';
    char part[PATH_MAX];
    only_app = slash + 1;
    const char *err = unpack(dest, part, sizeof(part), 1);
    if (err != NULL)
        return fprintf(stderr, "velimg: %s\n", err), 1;
    printf("velimg: updated %s\n", bundle);
    return 0;
}

static int make(const char *out, const char *bundle, const char *seed_file)
{
    char dir[PATH_MAX], name[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", bundle);
    char *slash = strrchr(dir, '/');
    snprintf(name, sizeof(name), "%s", slash ? slash + 1 : dir);
    if (slash)
        *slash = '\0';
    else
        strcpy(dir, ".");
    int pipefd[2];
    if (pipe(pipefd) < 0)
        return 1;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(pipefd[1], 1);
        close(pipefd[0]);
        execl("/bin/dash", "sh", "-c", "/usr/bin/tar --format=ustar -C \"$1\" -cf - \"$2\" | /usr/bin/zstd -q -c", "sh", dir,
              name, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    unsigned char *payload;
    long len = read_all(pipefd[0], &payload, MAX_IMAGE);
    close(pipefd[0]);
    int status;
    waitpid(pid, &status, 0);
    if (len <= 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return fprintf(stderr, "velimg: could not pack %s\n", bundle), 1;
    unsigned char header[HEADER] = MAGIC, seed[32], secret[64];
    if (seed_file != NULL)
    {
        int fd = open(seed_file, O_RDONLY);
        if (fd < 0 || read_full(fd, seed, 32) < 0)
            return fprintf(stderr, "velimg: %s holds no key\n", seed_file), 1;
        close(fd);
        crypto_ed25519_key_pair(secret, header + 8, seed);
        crypto_ed25519_sign(header + 40, secret, payload, len);
    }
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, header, HEADER) != HEADER || write(fd, payload, len) != len || close(fd) < 0)
        return fprintf(stderr, "velimg: cannot write %s\n", out), 1;
    return 0;
}

// ---- the installer window ----

#define STAGE_W 480
#define STAGE_H 200
#define ICON    96
#define FOLDER  72

static struct
{
    vui_window *win;
    vui_widget *stage, *status, *buttons, *after;
    uint32_t *icon, *back;
    int iw, ih, bw, bh;      // their sizes
    char name[64];           // Name.app
    char dest[PATH_MAX];     // where it is being installed
    int percent;             // -1: not installing
    bool dragging, installed;
    int x, y;                // the pointer while the icon is dragged
    pid_t pid;               // who unpacks
} ui = { .percent = -1 };

static void show(vui_widget *w, bool on)
{
    w->flags = on ? w->flags & ~(unsigned)VUI_HIDDEN : w->flags | VUI_HIDDEN;
    vui_changed(w);
}

static int over(int x, int y) // the folder at a point of the stage: 0 mine, 1 everyone's, -1
{
    for (int i = 0; i < 2; i++)
        if (x >= 250 + i * 110 && x < 250 + i * 110 + FOLDER + 20 && y >= 40 && y < 150)
            return i;
    return -1;
}

static void stage_measure(vui_widget *w, int *width, int *height)
{
    (void)w;
    *width = STAGE_W, *height = STAGE_H;
}

static void picture(vui_widget *w, const uint32_t *px, int pw, int ph, int x, int y)
{
    for (int yy = 0; yy < ph; yy++)
        for (int xx = 0; xx < pw; xx++)
            if (px[yy * pw + xx] >> 24 >= 128) // shortcut: an edge is drawn or not, for smooth ones when vui_picture exists
                vui_fill(w->win, x + xx, y + yy, 1, 1, px[yy * pw + xx] & 0xFFFFFF);
}

static void stage_draw(vui_widget *w)
{
    if (ui.back)
        picture(w, ui.back, ui.bw, ui.bh, w->x + (w->w - ui.bw) / 2, w->y);
    const char *const names[] = { _("My apps"), _("Everyone's apps") };
    for (int i = 0; i < 2; i++)
    {
        int x = w->x + 260 + i * 110, y = w->y + 44;
        bool to = ui.dragging && over(ui.x - w->x, ui.y - w->y) == i;
        vui_icon(w->win, "files", x, y, FOLDER, to ? vui_theme.accent : vui_theme.icon);
        vui_text(w->win, x + (FOLDER - vui_text_width(names[i])) / 2, y + FOLDER + 8, names[i], vui_theme.fg);
    }
    vui_icon(w->win, "right", w->x + 180, w->y + 64, 32, vui_theme.disabled);
    int x = ui.dragging ? ui.x - ICON / 2 : w->x + 40, y = ui.dragging ? ui.y - ICON / 2 : w->y + 32;
    if (ui.icon)
        picture(w, ui.icon, ui.iw, ui.ih, x + (ICON - ui.iw) / 2, y + (ICON - ui.ih) / 2);
    else
        vui_icon(w->win, "app", x, y, ICON, vui_theme.icon);
    if (!ui.dragging)
        vui_text(w->win, x + (ICON - vui_text_width(ui.name)) / 2, y + ICON + 8, ui.name, vui_theme.fg);
    if (ui.percent >= 0)
    {
        vui_fill_round(w->win, w->x + 40, w->y + STAGE_H - 14, STAGE_W - 80, 6, 3, vui_theme.border);
        vui_fill_round(w->win, w->x + 40, w->y + STAGE_H - 14, (STAGE_W - 80) * ui.percent / 100, 6, 3, vui_theme.accent);
    }
}

static void finished(const char *err)
{
    char path[PATH_MAX + 80];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", ui.dest, ui.name);
    ui.percent = -1;
    ui.installed = err[0] == '\0' && stat(path, &st) == 0;
    vui_label_set_text(ui.status, ui.installed ? _("Installed. It is in the dock's apps.") : err[0] ? _(err) : _("It was not installed."));
    show(ui.after, ui.installed);
    show(ui.buttons, !ui.installed);
    vui_invalidate(ui.stage);
}

static void on_progress(vui_window *win, int fd, void *ctx)
{
    (void)ctx;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = '\0';
    char *end = memchr(buf, 101, n > 0 ? (size_t)n : 0); // after 101: why it failed, "" if it did not
    if (n > 0 && end == NULL)
    {
        ui.percent = buf[n - 1];
        vui_invalidate(ui.stage);
        return;
    }
    vui_unwatch_fd(win, fd);
    close(fd);
    waitpid(ui.pid, NULL, 0);
    finished(end ? end + 1 : "the image is damaged");
}

static void wait_everyone(vui_window *win, void *ctx) // vauth and its velimg are wm's children, not ours: the app itself tells
{
    char path[PATH_MAX + 80];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", ui.dest, ui.name);
    if (stat(path, &st) == 0)
        finished("");
    else if ((long)ctx < 600)
        vui_timer(win, 500, false, wait_everyone, (void *)((long)ctx + 1));
}

static void install_here(int everyone)
{
    if (trust == 1 || ui.percent >= 0 || ui.installed)
        return;
    if (everyone) // /Applications is root's: vauth asks for the administrator password (M53c)
    {
        char cmd[PATH_MAX * 2 + 64], word[PATH_MAX * 2];
        struct stat st;
        snprintf(ui.dest, sizeof(ui.dest), "/Applications");
        snprintf(cmd, sizeof(cmd), "%s/%s", ui.dest, ui.name);
        if (stat(cmd, &st) == 0)
            return finished(N_("an app of that name is there already"));
        snprintf(cmd, sizeof(cmd), "vauth /bin/velimg install %s /Applications --accept", wm_quote(word, sizeof(word), image_path));
        wm_spawn(cmd);
        vui_label_set_text(ui.status, _("Installing for everyone once the password is given."));
        vui_timer(ui.win, 500, false, wait_everyone, NULL);
        return;
    }
    snprintf(ui.dest, sizeof(ui.dest), "%s/Applications", getenv("HOME") ? getenv("HOME") : "");
    mkdir(ui.dest, 0755);
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0)
        return;
    ui.percent = 0;
    if ((ui.pid = fork()) == 0)
    {
        char part[PATH_MAX];
        progress_fd = fds[1];
        const char *err = unpack(ui.dest, part, sizeof(part), 0);
        dprintf(fds[1], "%c%s", 101, err ? err : "");
        _exit(0);
    }
    close(fds[1]);
    vui_label_set_text(ui.status, _("Installing\u2026"));
    vui_watch_fd(ui.win, fds[0], on_progress, NULL);
}

static int stage_event(vui_widget *w, const struct vui_event *e)
{
    int x = e->x - w->x, y = e->y - w->y;
    if (e->type == VUI_POINTER_DOWN && e->button == 0 && x >= 40 && x < 40 + ICON && y >= 32 && y < 32 + ICON && trust != 1 && ui.percent < 0 && !ui.installed)
        ui.dragging = true;
    else if (ui.dragging && e->type == VUI_POINTER_UP)
    {
        ui.dragging = false;
        if (over(x, y) >= 0)
            install_here(over(x, y));
    }
    else if (!ui.dragging)
        return 0;
    ui.x = e->x, ui.y = e->y;
    vui_invalidate(w);
    return 1;
}

static const struct vui_ops stage_ops = { stage_measure, NULL, stage_draw, stage_event, NULL };

static void on_mine(vui_widget *w, void *ctx) { (void)w, (void)ctx; install_here(0); }
static void on_everyone(vui_widget *w, void *ctx) { (void)w, (void)ctx; install_here(1); }

static void on_open(vui_widget *w, void *ctx)
{
    (void)ctx;
    char path[PATH_MAX + 100], word[2 * sizeof(path)], cmd[sizeof(word) + 16];
    snprintf(path, sizeof(path), "%s/%s", ui.dest, ui.name);
    snprintf(cmd, sizeof(cmd), "velrun %s", wm_quote(word, sizeof(word), path));
    wm_spawn(cmd);
    vui_quit(w->win);
}

static void on_trash(vui_widget *w, void *ctx)
{
    (void)ctx;
    if (trash_move(image_path) < 0)
        vui_label_set_text(ui.status, _("Cannot move that to the trash."));
    else
        vui_quit(w->win);
}

// "Name.app": the first entry of the tar
static void app_name(void)
{
    pid_t pid;
    int in, tar = open_tar(&pid, &in);
    unsigned char h[512];
    if (tar < 0)
        return;
    if (read_full(tar, h, 512) == 0)
        snprintf(ui.name, sizeof(ui.name), "%.*s", (int)strcspn((char *)h, "/"), (char *)h);
    close(tar), close(in);
    waitpid(pid, NULL, 0);
}

static vui_window *window(void)
{
    check_image();
    ui.win = vui_window_new(_("Install app"), 0, 0);
    if (ui.win == NULL)
        return NULL;
    char tmp[32];
    app_name();
    if (trust != 1 && peek("share/icon.png", 4L << 20, tmp, sizeof(tmp)) == 0)
        ui.icon = vui_thumbnail(tmp, ICON, &ui.iw, &ui.ih), unlink(tmp);
    if (trust != 1 && peek("share/background.png", 8L << 20, tmp, sizeof(tmp)) == 0)
        ui.back = vui_thumbnail(tmp, STAGE_W, &ui.bw, &ui.bh), unlink(tmp);
    if (ui.bh > STAGE_H)
        ui.bh = STAGE_H;
    vui_widget *root = vui_root(ui.win);
    vui_widget_init(ui.stage = calloc(1, sizeof(vui_widget)), root, &stage_ops);
    vui_name(ui.stage, ui.name);
    vui_label(root, signer);
    if (origin[0])
    {
        char text[320];
        snprintf(text, sizeof(text), _("Downloaded from %s"), origin);
        vui_label(root, text);
    }
    if (trust == 3)
        vui_label(root, _("Install it only if you trust where it came from."));
    ui.buttons = vui_hbox(root);
    if (trust != 1)
    {
        vui_button(ui.buttons, _("Install for me"), on_mine, NULL);
        vui_button(ui.buttons, _("Install for everyone"), on_everyone, NULL);
    }
    ui.after = vui_hbox(root);
    vui_button(ui.after, _("Open"), on_open, NULL);
    vui_button(ui.after, _("Move the image to the trash"), on_trash, NULL);
    show(ui.after, false);
    ui.status = vui_label(root, "");
    return ui.win;
}

static void selftest_done(vui_window *win, void *ctx)
{
    if (ui.percent < 0 || (long)ctx >= 200)
        vui_quit(win);
    else
        vui_timer(win, 100, false, selftest_done, (void *)((long)ctx + 1));
}

// for make test: the icon is dragged past the folders (nothing happens), then onto the first one; 0 if the app is in ~/Applications then
static int selftest(void)
{
    static const int to[][2] = { { 200, 190 }, { 290, 90 } };
    if (window() == NULL || vui_update(ui.win) < 0)
        return 1;
    for (int i = 0; i < 2; i++)
    {
        struct wm_event e = { .type = WM_POINTER, .a = ui.stage->x + 80, .b = ui.stage->y + 80, .c = 1 };
        vui_handle_event(ui.win, &e);
        e.a = ui.stage->x + to[i][0], e.b = ui.stage->y + to[i][1];
        vui_handle_event(ui.win, &e);
        e.c = 0;
        vui_handle_event(ui.win, &e);
        if ((ui.percent >= 0) != (i == 1))
            return printf("velimg-selftest: drag %d\n", i), 1;
    }
    selftest_done(ui.win, NULL);
    vui_run(ui.win);
    printf("velimg-selftest: %s icon, %s\n", ui.icon ? "an" : "no", ui.installed ? "installed" : "not installed");
    return ui.installed && ui.icon ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--selftest") == 0)
        return load(argv[2]) < 0 ? 1 : selftest();
    if (argc >= 4 && argc <= 5 && strcmp(argv[1], "make") == 0)
        return make(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    if (argc == 3 && strcmp(argv[1], "check") == 0)
    {
        if (load(argv[2]) < 0)
            return 1;
        check_image();
        printf("%s\n", signer);
        return trust;
    }
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "install") == 0)
        return load(argv[2]) < 0 ? 1 : install(argv[3], argc == 5 && strcmp(argv[4], "--accept") == 0);
    if (argc == 4 && strcmp(argv[1], "update") == 0)
        return load(argv[2]) < 0 ? 1 : update(argv[3]);
    if (argc == 2 && argv[1][0] != '-')
        return load(argv[1]) < 0 || window() == NULL ? 1 : vui_run(ui.win);
    fprintf(stderr, "usage: velimg make OUT BUNDLE [SEED] | check IMG | install IMG DEST [--accept] | IMG\n");
    return 2;
}
