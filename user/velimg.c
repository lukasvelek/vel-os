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
// shortcut: Install buttons instead of dragging the icon onto the folder, no progress bar, no background picture, and
// no "downloaded from" mark (needs ext2 extended attributes in the kernel); when the installer gets used for real
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "monocypher-ed25519.h"

#define MAGIC "VELIMG1\n"
#define HEADER (8 + 32 + 64)
#define MAX_IMAGE (512L << 20)

static unsigned char *image;
static long image_len;
static char signer[160], app[128], image_path[PATH_MAX], signer_hex[65]; // signer_hex: "" unless validly signed
static int trust; // 0 known, 3 unknown or unsigned, 1 bad
static const char *only_app; // update: the image must hold this app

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
        snprintf(signer, sizeof(signer), "Not signed: nobody vouches for this app");
        trust = 3;
        return;
    }
    if (crypto_ed25519_check(sig, pub, image + HEADER, image_len - HEADER) != 0)
    {
        snprintf(signer, sizeof(signer), "The signature is bad: the image was changed");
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
        snprintf(signer, sizeof(signer), "Signed by %s", name), trust = 0;
    else
        snprintf(signer, sizeof(signer), "Signed by an unknown developer (key %.16s...)", hex), trust = 3;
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
static const char *unpack(const char *dest, char *part, size_t part_size, int replace)
{
    char tmp[] = "/tmp/velimg-XXXXXX";
    int in = mkstemp(tmp), pipefd[2];
    if (in < 0 || write(in, image + HEADER, image_len - HEADER) != image_len - HEADER || lseek(in, 0, SEEK_SET) < 0
        || pipe(pipefd) < 0)
        return "cannot write a temporary file";
    unlink(tmp);
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(in, 0);
        dup2(pipefd[1], 1);
        close(pipefd[0]); // or, when the tar ends before zstd's output does, zstd never gets EPIPE and waits for us
        execl("/usr/bin/zstd", "zstd", "-d", "-q", "-c", (char *)NULL);
        _exit(127);
    }
    close(in);
    close(pipefd[1]);
    int tar = pipefd[0];
    const char *err = NULL;
    app[0] = '\0';
    part[0] = '\0';
    unsigned char h[512];
    char buf[65536];
    while (err == NULL)
    {
        if (read_full(tar, h, 512) < 0)
        {
            err = "the image is damaged";
            break;
        }
        if (h[0] == '\0')
            break;
        if (memcmp(h + 257, "ustar", 5) != 0)
        {
            err = "the image holds no USTAR tar";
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
            err = "a file in the image is outside its app";
            break;
        }
        if (part[0] == '\0')
        {
            snprintf(part, part_size, "%s/.%s.part", dest, app);
            remove_tree(part);
            if (mkdir(part, 0755) < 0)
            {
                err = "cannot write into the folder";
                break;
            }
        }
        // the name without its "Name.app" part, under part
        const char *rest = name + strlen(app);
        snprintf(path, sizeof(path), "%s%s", part, rest);
        if (type == '5')
        {
            if (*rest && mkdir(path, mode | 0700) < 0)
                err = "cannot make a folder";
        }
        else if (type == '2')
        {
            // a link may only name a file next to it: one to elsewhere could lead later entries out of the app
            if (target[0] == '\0' || strchr(target, '/') != NULL || strcmp(target, "..") == 0 || symlink(target, path) < 0)
                err = "a link in the image leads outside its folder";
        }
        else if (type == '0' || type == '\0')
        {
            int out = *rest ? open(path, O_WRONLY | O_CREAT | O_EXCL, mode) : -1;
            if (out < 0)
                err = "cannot write a file";
            for (long left = size; err == NULL && left > 0;)
            {
                size_t n = left < (long)sizeof(buf) ? (size_t)left : sizeof(buf);
                if (read_full(tar, buf, n) < 0 || write(out, buf, n) != (ssize_t)n)
                    err = "the image is damaged";
                left -= n;
            }
            if (out >= 0)
                close(out);
            if (err == NULL && size % 512 && read_full(tar, buf, 512 - size % 512) < 0)
                err = "the image is damaged";
            continue;
        }
        else
            err = "the image holds something that is neither a file, a folder nor a link";
    }
    close(tar);
    int status;
    waitpid(pid, &status, 0);
    if (err == NULL && part[0] == '\0')
        err = "the image is empty";
    char final[PATH_MAX], old[PATH_MAX + 8], signer_file[PATH_MAX + 8];
    if (err == NULL && signer_hex[0]) // M54c: the key an update must be signed by
    {
        snprintf(signer_file, sizeof(signer_file), "%s/Signer", part);
        FILE *f = fopen(signer_file, "w");
        if (f == NULL || fprintf(f, "%s\n", signer_hex) < 0 || fclose(f) != 0)
            err = "cannot write the app's Signer";
    }
    if (err == NULL)
    {
        snprintf(final, sizeof(final), "%s/%s", dest, app);
        snprintf(old, sizeof(old), "%s/.%s.old", dest, app);
        struct stat st;
        int there = lstat(final, &st) == 0;
        if (there != replace)
            err = there ? "an app of that name is there already" : "the image holds another app";
        else if (replace && (remove_tree(old), rename(final, old) < 0))
            err = "cannot move the old app away";
        else if (rename(part, final) < 0)
            err = "cannot put the app in place", replace ? rename(old, final) : 0;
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

static vui_widget *status;

static void install_here(const char *dest, int everyone)
{
    if (trust == 1)
        return;
    char cmd[PATH_MAX * 2];
    if (everyone) // /Applications is root's: vauth asks for the administrator password (M53c)
    {
        snprintf(cmd, sizeof(cmd), "vauth /bin/velimg install %s /Applications --accept", image_path);
        wm_spawn(cmd);
        vui_label_set_text(status, "Installing for everyone once the password is given.");
        return;
    }
    char part[PATH_MAX];
    mkdir(dest, 0755);
    const char *err = unpack(dest, part, sizeof(part), 0);
    vui_label_set_text(status, err ? err : "Installed. It is in the dock's apps.");
}

static void on_mine(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char dest[PATH_MAX];
    snprintf(dest, sizeof(dest), "%s/Applications", getenv("HOME") ? getenv("HOME") : "");
    install_here(dest, 0);
}

static void on_everyone(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    install_here("/Applications", 1);
}

static int window(void)
{
    check_image();
    vui_window *win = vui_window_new("Install app", 420, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    const char *base = strrchr(image_path, '/') ? strrchr(image_path, '/') + 1 : image_path;
    vui_label(root, base);
    vui_label(root, signer);
    if (trust == 3)
        vui_label(root, "Install it only if you trust where it came from.");
    if (trust != 1)
    {
        vui_widget *bar = vui_hbox(root);
        vui_button(bar, "Install for me", on_mine, NULL);
        vui_button(bar, "Install for everyone", on_everyone, NULL);
    }
    status = vui_label(root, "");
    return vui_run(win);
}

int main(int argc, char **argv)
{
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
        return load(argv[1]) < 0 ? 1 : window();
    fprintf(stderr, "usage: velimg make OUT BUNDLE [SEED] | check IMG | install IMG DEST [--accept] | IMG\n");
    return 2;
}
