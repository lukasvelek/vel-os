// vpkg: VEL OS's package manager (DESIGN.md, "M25 plan").
//   vpkg list               the installed packages
//   vpkg install name...    fetch the index, install the packages and what they depend on
//   vpkg remove name...     delete every file the packages installed
//   vpkg update             fetch the index, upgrade every installed package it has another version of
//   vpkg index              fetch the index and nothing else: the Store's list (the service vpkg-index)
//   vpkg plan name...       fetch the index, say how much an install would download
// @set stands for the packages that /usr/share/vpkg/set lists. --root DIR before the command: the system in DIR instead of
// the running one, whose repository and keys count (vinstall fills a new disk with it; "--root /" plans for a copy of this one).
// The package "base" is the system itself (tools/base.sh). A repository is one release's, so its base comes before its other
// packages, which were built with it; and a base only once a kernel of its version or a newer one has proved itself.
// The repository (repo = URL in /etc/vpkg.conf) is static files: an index, its ed25519 signature
// (index.sig, checked against the hex key in /etc/vpkg.pub) and name-version.vpkg packages, each a
// gzipped USTAR tar that starts with .PKGINFO and whose SHA-512 the index gives. Downloads go through
// /bin/fetch, over HTTP or HTTPS: the signature, not the transport, keeps tampering out.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <zlib.h>
#include "monocypher-ed25519.h"
#include "keys.h"

#define DB "/var/lib/vpkg"      // per installed package: <name>/PKGINFO and <name>/files
#define CACHE "/var/cache/vpkg" // the last index that checked, and downloads
#define SETS "/usr/share/vpkg"
#define MAX_PKGS 512
#define MAX_DEPS 16

struct pkg
{
    char name[64], version[64], desc[256], sha512[129];
    char deps[MAX_DEPS][64];
    int ndeps;
    long size;
    int state; // while planning an install: 0 not seen, 1 being visited, 2 done
};

struct list // of malloc'ed strings
{
    char **v;
    int n, cap;
};

static struct pkg idx[MAX_PKGS];
static int nidx;
static char repo[256];
static const char *root = ""; // before every path of the system that is changed
static int rooted;            // --root was given
static long all_bytes, have_bytes; // of the packages asked for, and of those that are there: for the progress

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("vpkg: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void list_add(struct list *l, const char *s)
{
    if (l->n == l->cap)
    {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = realloc(l->v, l->cap * sizeof(char *));
        if (l->v == NULL)
            die("out of memory");
    }
    l->v[l->n++] = strdup(s);
}

static int list_has(const struct list *l, const char *s)
{
    for (int i = 0; i < l->n; i++)
        if (strcmp(l->v[i], s) == 0)
            return 1;
    return 0;
}

// the whole file, NUL-terminated (*len without the NUL); NULL if it can't be read
static char *read_all(const char *path, long *len)
{
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0)
    {
        if (fd >= 0)
            close(fd);
        return NULL;
    }
    char *buf = malloc(st.st_size + 1);
    long got = 0, n;
    while (buf != NULL && got < st.st_size && (n = read(fd, buf + got, st.st_size - got)) > 0)
        got += n;
    close(fd);
    if (buf == NULL || got != st.st_size)
    {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    if (len != NULL)
        *len = got;
    return buf;
}

// writes path.vpkg-new and renames it over path, so a power cut leaves the old file or the new one
static void write_atomic(const char *path, const char *data, size_t len)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.vpkg-new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, data, len) != (long)len || close(fd) < 0 || rename(tmp, path) < 0)
        die("cannot write %s: %s", path, strerror(errno));
}

static void mkdir_parents(const char *path)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", path);
    for (char *p = buf + 1; (p = strchr(p, '/')) != NULL; p++)
    {
        *p = '\0';
        if (mkdir(buf, 0755) < 0 && errno != EEXIST)
            die("cannot make %s: %s", buf, strerror(errno));
        *p = '/';
    }
}

// a package's file and then every directory above it that this left empty
static void remove_file(const char *path)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s%s", root, path);
    if (unlink(buf) < 0 && errno != ENOENT)
        fprintf(stderr, "vpkg: cannot remove %s: %s\n", buf, strerror(errno));
    char *slash;
    while ((slash = strrchr(buf, '/')) != NULL && slash != buf)
    {
        *slash = '\0';
        if (rmdir(buf) < 0)
            break;
    }
}

// package names and versions also make file names: no slashes, no leading dot
static int valid_name(const char *s)
{
    if (*s == '\0' || *s == '.')
        return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || strchr("+-._", *s)))
            return 0;
    return 1;
}

static void set(char *dst, size_t size, const char *value)
{
    if (strlen(value) >= size)
        die("too long: %s", value);
    strcpy(dst, value);
}

// "key = value" lines, entries separated by empty lines (the index; a .PKGINFO is one entry).
// Fills at most max entries and returns how many; text is cut up.
static int parse(char *text, struct pkg *out, int max)
{
    int n = 0;
    memset(out, 0, sizeof(*out));
    for (char *line = text, *next; line != NULL && n < max; line = next)
    {
        next = strchr(line, '\n');
        if (next != NULL)
            *next++ = '\0';
        struct pkg *p = &out[n];
        char *eq = strstr(line, " = ");
        if (eq == NULL)
        {
            if (*line == '\0' && p->name[0] != '\0' && ++n < max) // an empty line ends the entry
                memset(&out[n], 0, sizeof(*out));
            continue;
        }
        *eq = '\0';
        const char *v = eq + 3;
        if (strcmp(line, "name") == 0)
            set(p->name, sizeof(p->name), v);
        else if (strcmp(line, "version") == 0)
            set(p->version, sizeof(p->version), v);
        else if (strcmp(line, "desc") == 0)
            set(p->desc, sizeof(p->desc), v);
        else if (strcmp(line, "sha512") == 0)
            set(p->sha512, sizeof(p->sha512), v);
        else if (strcmp(line, "size") == 0)
            p->size = atol(v);
        else if (strcmp(line, "depends") == 0 && p->ndeps < MAX_DEPS)
            set(p->deps[p->ndeps++], sizeof(p->deps[0]), v);
    }
    if (n < max && out[n].name[0] != '\0')
        n++;
    for (int i = 0; i < n; i++)
    {
        if (!valid_name(out[i].name) || !valid_name(out[i].version))
            die("bad package name or version: '%s' '%s'", out[i].name, out[i].version);
        for (int d = 0; d < out[i].ndeps; d++)
            if (!valid_name(out[i].deps[d]))
                die("%s: bad dependency '%s'", out[i].name, out[i].deps[d]);
    }
    return n;
}

static int installed(const char *name, struct pkg *p)
{
    char path[256];
    snprintf(path, sizeof(path), "%s" DB "/%s/PKGINFO", root, name);
    char *text = read_all(path, NULL);
    int found = text != NULL && parse(text, p, 1) == 1;
    free(text);
    return found;
}

// the package's files: its record, plus the journal of an install that was cut short (M46b)
static void read_files(const char *name, struct list *l)
{
    static const char *const lists[] = { "files", "journal" };
    for (int k = 0; k < 2; k++)
    {
        char path[256];
        snprintf(path, sizeof(path), "%s" DB "/%s/%s", root, name, lists[k]);
        char *text = read_all(path, NULL);
        for (char *line = text ? strtok(text, "\n") : NULL; line != NULL; line = strtok(NULL, "\n"))
            if (!list_has(l, line))
                list_add(l, line);
        free(text);
    }
}

// the names of the installed packages, sorted
static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static struct list installed_names(void)
{
    struct list l = { 0 };
    char path[256];
    snprintf(path, sizeof(path), "%s" DB, root);
    DIR *dir = opendir(path);
    struct dirent *d;
    struct pkg p;
    while (dir != NULL && (d = readdir(dir)) != NULL)
        if (d->d_name[0] != '.' && installed(d->d_name, &p))
            list_add(&l, d->d_name);
    if (dir != NULL)
        closedir(dir);
    if (l.n > 0)
        qsort(l.v, l.n, sizeof(char *), cmp_str);
    return l;
}

// repo/rel into dest through /bin/fetch; dies if the server doesn't give it
static void download(const char *rel, const char *dest)
{
    char url[512];
    snprintf(url, sizeof(url), "%s/%s", repo, rel);
    unlink(dest);
    int pid = fork();
    if (pid == 0)
    {
        int fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0)
            _exit(126);
        execl("/bin/fetch", "fetch", url, (char *)NULL);
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        unlink(dest);
        die("cannot download %s", url);
    }
}

static void read_conf(void)
{
    char *conf = read_all("/etc/vpkg.conf", NULL);
    char *r = conf ? strstr(conf, "repo = ") : NULL;
    if (r == NULL)
        die("no 'repo = URL' line in /etc/vpkg.conf");
    r += 7;
    r[strcspn(r, "\r\n")] = '\0';
    size_t len = strlen(r);
    while (len > 0 && r[len - 1] == '/')
        r[--len] = '\0';
    set(repo, sizeof(repo), r);
    free(conf);
}

// fetches the index and keeps it only if the package key signed it (keys.h: the root key's list, M46b)
static void load_index(void)
{
    char at[4][256];
    static const char *const names[] = { "index.new", "index.sig.new", "index", "index.sig" };
    for (int i = 0; i < 4; i++)
        snprintf(at[i], sizeof(at[i]), "%s" CACHE "/%s", root, names[i]);
    mkdir_parents(at[0]);
    char lock[256];
    snprintf(lock, sizeof(lock), "%s" CACHE "/lock", root);
    int alone = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600); // the service and the user may fetch it at once
    if (alone < 0 || flock(alone, LOCK_EX) < 0)
        die("cannot lock the index: %s", strerror(errno));
    download("index", at[0]);
    download("index.sig", at[1]);
    long len, sig_len;
    char *index = read_all(at[0], &len), *sig = read_all(at[1], &sig_len);
    uint8_t pub[32];
    if (!keys_get("vpkg", "package", pub))
        exit(1);
    if (index == NULL || sig == NULL || sig_len != 64
        || crypto_ed25519_check((const uint8_t *)sig, pub, (const uint8_t *)index, len) != 0)
    {
        unlink(at[0]);
        unlink(at[1]);
        if (index != NULL && sig != NULL && sig_len == 64 && keys_signed_by_revoked((const uint8_t *)sig, index, len))
            die("the repository's index is signed by a revoked key: refusing it");
        die("the repository's index is not signed by the package key: refusing it");
    }
    if (rename(at[0], at[2]) < 0 || rename(at[1], at[3]) < 0)
        die("cannot keep the index: %s", strerror(errno));
    close(alone);
    nidx = parse(index, idx, MAX_PKGS);
    free(index);
    free(sig);
}

static struct pkg *find(const char *name)
{
    for (int i = 0; i < nidx; i++)
        if (strcmp(idx[i].name, name) == 0)
            return &idx[i];
    return NULL;
}

static int same_sha512(const char *path, const struct pkg *p)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    crypto_sha512_ctx ctx;
    crypto_sha512_init(&ctx);
    static uint8_t buf[65536];
    long n, total = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
    {
        crypto_sha512_update(&ctx, buf, n);
        total += n;
    }
    close(fd);
    uint8_t hash[64];
    crypto_sha512_final(&ctx, hash);
    char hex[129];
    for (int i = 0; i < 64; i++)
        sprintf(hex + 2 * i, "%02x", hash[i]);
    return n == 0 && total == p->size && strcmp(hex, p->sha512) == 0;
}

// ---- reading a package: a gzipped USTAR tar ----

struct entry
{
    char path[260]; // as installed: "/" + the name in the tar
    char file[390]; // where that is: under root
    long size;
    int mode, is_dir, is_link;
    char link[101]; // a symlink's target: a name in the same directory (M47a, toybox's commands)
};

static long octal(const unsigned char *field, int width)
{
    long v = 0;
    for (int i = 0; i < width && field[i] >= '0' && field[i] <= '7'; i++)
        v = v * 8 + field[i] - '0';
    return v;
}

// the next entry's header (its data follows); 0 at the end of the tar. Names must stay under /.
static int next_entry(gzFile gz, struct entry *e, const char *pkg)
{
    unsigned char h[512];
    if (gzread(gz, h, sizeof(h)) != sizeof(h))
        die("%s: the package is damaged", pkg);
    if (h[0] == '\0')
        return 0;
    if (memcmp(h + 257, "ustar", 5) != 0)
        die("%s: not a USTAR tar", pkg);
    char name[260];
    if (h[345] != '\0')
        snprintf(name, sizeof(name), "%.155s/%.100s", (char *)h + 345, (char *)h);
    else
        snprintf(name, sizeof(name), "%.100s", (char *)h);
    const char *n = strncmp(name, "./", 2) == 0 ? name + 2 : name;
    e->size = octal(h + 124, 12);
    e->mode = octal(h + 100, 8) & 04755; // never writable by others
    e->is_dir = h[156] == '5';
    e->is_link = h[156] == '2';
    snprintf(e->link, sizeof(e->link), "%.100s", (char *)h + 157);
    if (!e->is_dir && !e->is_link && h[156] != '0' && h[156] != '\0')
        die("%s: %s is neither a file, a directory nor a link", pkg, n);
    // a link may only name a file next to it: one to elsewhere could lead later entries out of the tree
    if (e->is_link && (e->link[0] == '\0' || strchr(e->link, '/') != NULL || strcmp(e->link, "..") == 0))
        die("%s: %s links outside its directory", pkg, n);
    if (strcmp(n, ".PKGINFO") != 0)
    {
        // relative, no "." or ".." parts, no empty ones (a directory's trailing slash aside)
        char copy[260];
        snprintf(copy, sizeof(copy), "%s", n);
        size_t len = strlen(copy);
        if (e->is_dir && len > 0 && copy[len - 1] == '/')
            copy[len - 1] = '\0';
        for (char *part = copy, *next; part != NULL; part = next)
        {
            next = strchr(part, '/');
            if (next != NULL)
                *next++ = '\0';
            if (*part == '\0' || strcmp(part, ".") == 0 || strcmp(part, "..") == 0)
            {
                if (e->is_dir && copy[0] == '\0') // "./" itself
                    break;
                die("%s: bad file name %s", pkg, n);
            }
        }
    }
    snprintf(e->path, sizeof(e->path), "/%s", n);
    snprintf(e->file, sizeof(e->file), "%s%s", root, e->path);
    return 1;
}

static void seek_ahead(gzFile gz, long n)
{
    if (gzseek(gz, n, SEEK_CUR) < 0)
        die("the package is damaged");
}

static long padded(long size)
{
    return (size + 511) / 512 * 512;
}

static void skip_data(gzFile gz, const struct entry *e)
{
    seek_ahead(gz, padded(e->size));
}

// a list of paths, a line each, written whole or not at all
static void write_list(const char *path, const struct list *l)
{
    size_t len = 0;
    for (int i = 0; i < l->n; i++)
        len += strlen(l->v[i]) + 1;
    char *text = malloc(len + 1), *w = text;
    if (text == NULL)
        die("out of memory");
    for (int i = 0; i < l->n; i++)
        w += sprintf(w, "%s\n", l->v[i]);
    write_atomic(path, text, len);
    free(text);
}

static void install_one(const struct pkg *p)
{
    char rel[160], file[256];
    snprintf(rel, sizeof(rel), "%s-%s.vpkg", p->name, p->version);
    snprintf(file, sizeof(file), "%s" CACHE "/%s", root, rel);
    if (rooted)
        printf("Downloading: %ld %%\n", all_bytes > 0 ? have_bytes * 100 / all_bytes : 0); // as vinstall's other steps
    printf("fetching %s\n", rel);
    download(rel, file);
    if (!same_sha512(file, p))
    {
        unlink(file);
        die("%s: the package is not the one the index signed for: refusing it", rel);
    }

    gzFile gz = gzopen(file, "rb");
    struct entry e;
    if (gz == NULL || !next_entry(gz, &e, rel) || strcmp(e.path, "/.PKGINFO") != 0 || e.size >= 65536)
        die("%s: does not start with .PKGINFO", rel);
    char *pkginfo = malloc(e.size + 1), *copy = malloc(e.size + 1);
    if (pkginfo == NULL || copy == NULL || gzread(gz, pkginfo, e.size) != e.size)
        die("%s: the package is damaged", rel);
    pkginfo[e.size] = '\0';
    seek_ahead(gz, padded(e.size) - e.size);
    strcpy(copy, pkginfo);
    struct pkg info;
    if (parse(copy, &info, 1) != 1 || strcmp(info.name, p->name) != 0 || strcmp(info.version, p->version) != 0)
        die("%s: its .PKGINFO does not match the index", rel);

    // first pass: the file list, and no file of the system's or another package's in it
    struct list old = { 0 }, new = { 0 };
    read_files(p->name, &old); // a package's own files may be overwritten, a half-installed one's too
    struct stat st;
    uint64_t need = 0;
    while (next_entry(gz, &e, rel))
    {
        if (!e.is_dir)
        {
            need += (uint64_t)(e.size + 4095) / 4096 * 4096;
            if (lstat(e.file, &st) == 0 && !list_has(&old, e.path))
                die("%s: %s already exists and is not %s's: refusing to install it", rel, e.path, p->name);
            list_add(&new, e.path);
        }
        skip_data(gz, &e);
    }

    // a full disk halfway would leave files of two versions. shortcut: as if no old file made room; count those if small disks matter
    struct statvfs disk;
    if (statvfs(root[0] ? root : "/", &disk) == 0 && (uint64_t)disk.f_bavail * disk.f_frsize < need)
    {
        unlink(file);
        die("%s needs %llu MB of free space, and the disk has %llu", p->name, (unsigned long long)(need >> 20) + 1,
            (unsigned long long)((uint64_t)disk.f_bavail * disk.f_frsize >> 20));
    }

    // M46b: the journal names every file before any is written, so a power cut leaves files the package owns
    char journal[256];
    snprintf(journal, sizeof(journal), "%s" DB "/%s/", root, p->name);
    mkdir_parents(journal);
    snprintf(journal, sizeof(journal), "%s" DB "/%s/journal", root, p->name);
    write_list(journal, &new);

    // second pass: each file goes to a temporary name and is renamed into place
    gzrewind(gz);
    next_entry(gz, &e, rel); // .PKGINFO again
    skip_data(gz, &e);
    static char buf[65536];
    while (next_entry(gz, &e, rel))
    {
        if (e.is_dir)
        {
            mkdir_parents(e.file); // an empty one the package needs (nginx's /var/log/nginx); its name ends in '/'
            continue;
        }
        char tmp[400];
        snprintf(tmp, sizeof(tmp), "%s.vpkg-new", e.file);
        mkdir_parents(e.file);
        unlink(tmp); // left by a power cut: O_TRUNC would keep its mode
        if (e.is_link)
        {
            if (symlink(e.link, tmp) < 0 || rename(tmp, e.file) < 0)
                die("cannot install %s: %s", e.path, strerror(errno));
            continue; // a link has no data
        }
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, e.mode & 0755);
        if (fd < 0)
            die("cannot write %s: %s", tmp, strerror(errno));
        for (long left = e.size; left > 0;)
        {
            int chunk = left < (long)sizeof(buf) ? left : (long)sizeof(buf);
            if (gzread(gz, buf, chunk) != chunk || write(fd, buf, chunk) != chunk)
                die("cannot write %s", e.path);
            left -= chunk;
        }
        // sudo and the like: only the system's, and the helper that shuts Chromium's pages in
        if ((e.mode & 04000) && (strcmp(p->name, "base") == 0 || strcmp(e.path, "/compat/linux/opt/chromium/chrome-sandbox") == 0)
            && fchmod(fd, e.mode) < 0)
            die("cannot install %s: %s", e.path, strerror(errno));
        if (close(fd) < 0 || rename(tmp, e.file) < 0)
            die("cannot install %s: %s", e.path, strerror(errno));
        seek_ahead(gz, padded(e.size) - e.size);
    }
    gzclose(gz);
    unlink(file);

    for (int i = 0; i < old.n; i++) // files the new version no longer has
        if (!list_has(&new, old.v[i]))
            remove_file(old.v[i]);

    char path[256];
    snprintf(path, sizeof(path), "%s" DB "/%s/files", root, p->name);
    write_list(path, &new);
    snprintf(path, sizeof(path), "%s" DB "/%s/PKGINFO", root, p->name);
    write_atomic(path, pkginfo, strlen(pkginfo));
    unlink(journal); // the record has it all now
    printf("installed %s %s\n", p->name, p->version);
    have_bytes += p->size;
    free(pkginfo);
    free(copy);
}

// ---- commands ----

static const struct pkg *plan[MAX_PKGS];
static int nplan;

// adds name, after what it depends on, to the plan if it isn't installed in the index's version
static void want(const char *name, int asked)
{
    struct pkg *p = find(name), current;
    if (p == NULL)
        die("there is no package %s in the repository", name);
    if (p->state == 2)
        return;
    if (p->state == 1)
        die("%s depends on itself", name);
    p->state = 1;
    for (int i = 0; i < p->ndeps; i++)
        want(p->deps[i], 0);
    p->state = 2;
    all_bytes += p->size;
    if (!installed(name, &current) || strcmp(current.version, p->version) != 0)
    {
        plan[nplan++] = p;
        return;
    }
    have_bytes += p->size;
    if (asked && !rooted)
        printf("%s %s is already installed\n", name, p->version);
}

// name, or for @set every package of it
static void want_arg(const char *name)
{
    if (name[0] != '@')
        return want(name, 1);
    char path[256];
    snprintf(path, sizeof(path), "%s" SETS "/%s", root, name + 1);
    char *text = valid_name(name + 1) ? read_all(path, NULL) : NULL;
    if (text == NULL)
        die("there is no set of packages %s", name);
    for (char *line = strtok(text, "\n"); line != NULL; line = strtok(NULL, "\n"))
        want(line, 0);
    free(text);
}

// base goes first into the plan, if the repository has a newer one
static void want_base(void)
{
    struct pkg *p = find("base"), current;
    if (p == NULL || !installed("base", &current))
        return;
    p->state = 2; // never an older one
    if (atoi(p->version) <= atoi(current.version))
        return;
    if (rooted) // the kernel that goes with it can't come from here
        die("the repository is for system %s, and this is %s: use the installation disk of that release", p->version, current.version);
    char *v = read_all("/boot/boot/version", NULL); // vupdate's: the kernel installed last, on trial until it has started well
    if (v != NULL && atoi(v) >= atoi(p->version) && access("/boot/boot/trying", F_OK) == 0)
        die("the new kernel is still on trial: try again in a minute");
    if (v == NULL || atoi(v) < atoi(p->version))
        die("the repository is for system %s, which needs its kernel first: sudo vupdate fetch, restart, and try again", p->version);
    free(v);
    plan[nplan++] = p;
}

static void cmd_remove(int n, char **names)
{
    for (int i = 0; i < n; i++)
        if (strcmp(names[i], "base") == 0)
            die("base is the system itself: it can't be removed");
    struct list all = installed_names();
    struct pkg p;
    for (int i = 0; i < n; i++)
    {
        if (!installed(names[i], &p))
            die("%s is not installed", names[i]);
        for (int j = 0; j < all.n; j++) // needed by a package that stays?
        {
            int leaving = 0;
            for (int k = 0; k < n; k++)
                leaving |= strcmp(all.v[j], names[k]) == 0;
            struct pkg q;
            if (!leaving && installed(all.v[j], &q))
                for (int d = 0; d < q.ndeps; d++)
                    if (strcmp(q.deps[d], names[i]) == 0)
                        die("%s is needed by %s", names[i], q.name);
        }
    }
    for (int i = 0; i < n; i++)
    {
        struct list files = { 0 };
        read_files(names[i], &files);
        for (int j = 0; j < files.n; j++)
            remove_file(files.v[j]);
        char path[256];
        snprintf(path, sizeof(path), "%s" DB "/%s/files", root, names[i]);
        unlink(path);
        snprintf(path, sizeof(path), "%s" DB "/%s/PKGINFO", root, names[i]);
        unlink(path);
        snprintf(path, sizeof(path), "%s" DB "/%s", root, names[i]);
        rmdir(path);
        printf("removed %s\n", names[i]);
    }
}

int main(int argc, char **argv)
{
    if (argc > 3 && strcmp(argv[1], "--root") == 0)
    {
        rooted = 1;
        root = strcmp(argv[2], "/") == 0 ? "" : argv[2];
        if (argv[2][0] != '/' || strlen(argv[2]) > 100)
            die("--root needs an absolute path, of at most 100 letters");
        setvbuf(stdout, NULL, _IOLBF, 0); // vinstall and its window follow it
        argv += 2;
        argc -= 2;
    }
    const char *cmd = argc >= 2 ? argv[1] : "";
    if (strcmp(cmd, "list") == 0 && argc == 2)
    {
        struct list names = installed_names();
        struct pkg p;
        for (int i = 0; i < names.n; i++)
            if (installed(names.v[i], &p))
                printf("%s %s\n", p.name, p.version);
        return 0;
    }
    int update = strcmp(cmd, "update") == 0 && argc == 2, index = strcmp(cmd, "index") == 0 && argc == 2;
    if (!update && !index && !((strcmp(cmd, "install") == 0 || strcmp(cmd, "remove") == 0 || strcmp(cmd, "plan") == 0) && argc >= 3))
    {
        fprintf(stderr, "usage: vpkg [--root DIR] list | install name... | remove name... | plan name... | update | index\n");
        return 2;
    }
    if (geteuid() != 0)
        die("%s needs root: sudo vpkg %s", cmd, cmd);
    umask(022);
    if (strcmp(cmd, "remove") == 0)
    {
        cmd_remove(argc - 2, argv + 2);
        return 0;
    }

    read_conf();
    load_index();
    if (index)
        return 0;
    want_base();
    if (update)
    {
        struct list names = installed_names();
        for (int i = 0; i < names.n; i++)
            if (find(names.v[i]) != NULL) // installed from elsewhere (or no longer offered): kept
                want(names.v[i], 0);
        if (nplan == 0)
            printf("everything is up to date\n");
    }
    else
        for (int i = 2; i < argc; i++)
            want_arg(argv[i]);
    if (strcmp(cmd, "plan") == 0)
    {
        printf("to install: %d packages, %ld MB to download\n", nplan, (all_bytes - have_bytes + 999999) / 1000000);
        return 0;
    }
    for (int i = 0; i < nplan; i++)
        install_one(plan[i]);
    if (nplan > 0 && strcmp(plan[0]->name, "base") == 0)
        printf("the system is now version %s: restart to use all of it\n", plan[0]->version);
    return 0;
}
