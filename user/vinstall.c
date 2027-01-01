// vinstall (M61a): installs VEL OS from the live system (the ISO, `make iso`) onto a disk, asking on the terminal or
// from an answer file with no questions at all. It takes the whole disk, or only its free space next to another system,
// or puts a new copy of VEL OS over a broken one and keeps the users and their files (also from the recovery system
// that it puts on disks with room for it). Every file is read back from the disk and compared before the installation
// counts as done. The Installer app (user/installer.c) is a window in front of it.
// The network installation disk (`make iso-net`) has a small system; vpkg downloads the rest onto the disk, and checks it
// by its SHA-512. That the packages are there is made sure of before anything is erased.
// shortcut: UEFI machines only
#define _DEFAULT_SOURCE
#include <grp.h>
#include <pwd.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include "crypt.h"
#include "gpt.h"
#include "account.h"
#include "vcrypt.h"
#include "efiboot.h"

#define TARGET "/run/target"
#define BOOT_FILES "/usr/lib/vel-boot" // what goes on the EFI system partition; only the live system has it
#define NET_DISK (BOOT_FILES "/net") // it is there: the network installation disk, or a recovery system it made
#define ESP_BYTES (512ull << 20)

// the partitions' names: the kernel finds its root by them, and a reinstallation all of them
#define NAME_ESP      "VEL OS boot"
#define NAME_ROOT     "VEL OS"
#define NAME_RECOVERY "VEL OS recovery"
#define GIB           (1ull << 30)

static char disk[64], user[33], fullname[65], password[128], passphrase[VCRYPT_PASS_MAX + 1]; // passphrase "": not encrypted
static enum { ERASE, BESIDE, REINSTALL } mode;
static int with_recovery = -1; // -1: if the disk has 16 GiB or more to give
static bool oem;
static char locale[16], keymap[16];
static bool unattended, each_percent;
static char packages[16]; // on the network disk: "desktop" or "all", a set of vpkg's, or "minimal"
static int nget;          // how many packages it takes
static long get_mb;       // and their download

static void die(const char *what, const char *why)
{
    fprintf(stderr, "vinstall: %s: %s\n", what, why != NULL ? why : strerror(errno));
    exit(1);
}

static long call2(long n, const char *a, const char *b)
{
    return RAW2(n, a, b);
}

static void mount_on(const char *dev, const char *dir)
{
    if (mkdir(dir, 0755) < 0 && errno != EEXIST)
        die(dir, NULL);
    long r = call2(SYS_MOUNT, dev, dir);
    if (r < 0)
        die(dev, strerror((int)-r));
}

static void unmount(const char *dir)
{
    long r = call2(SYS_UMOUNT, dir, NULL);
    if (r < 0)
        die(dir, strerror((int)-r));
}

static void run_max(char *const argv[], int max) // exit statuses up to max are fine
{
    pid_t pid = fork();
    if (pid == 0)
    {
        execv(argv[0], argv);
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) > max)
        die(argv[0], "failed");
}

static void run(char *const argv[]) { run_max(argv, 0); }

// ---- packages from the network ----

static bool wants_packages(void) { return packages[0] != '\0' && strcmp(packages, "minimal") != 0; }

// asks the repository for its index: false if it can't give the packages (vpkg has said why). The live system is what
// will be copied, so what it lacks is what is to be downloaded
static bool plan_packages(void)
{
    char command[80], line[256];
    nget = -1;
    snprintf(command, sizeof(command), "/bin/vpkg --root / plan @%s", packages);
    fflush(stdout);
    FILE *f = popen(command, "re");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        sscanf(line, "to install: %d packages, %ld MB", &nget, &get_mb);
    return f != NULL && pclose(f) == 0 && nget >= 0;
}

static int count_packages(void) // on the target
{
    int n = 0;
    DIR *d = opendir(TARGET "/var/lib/vpkg");
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
    {
        char path[400];
        snprintf(path, sizeof(path), TARGET "/var/lib/vpkg/%s/PKGINFO", e->d_name);
        n += access(path, F_OK) == 0;
    }
    if (d != NULL)
        closedir(d);
    return n;
}

// a lost connection is tried again, and what is there already stays; without one the disk has the small system, which works
static void get_packages(void)
{
    char set[20];
    snprintf(set, sizeof(set), "@%s", packages);
    printf("Downloading %d packages, %ld MB\n", nget, get_mb);
    for (int tries = 0, had = count_packages(); tries < 5; tries++)
    {
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0)
        {
            execl("/bin/vpkg", "vpkg", "--root", TARGET, "install", set, (char *)NULL);
            _exit(127);
        }
        int status = -1, have;
        if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0)
            return;
        if ((have = count_packages()) > had)
            tries = 0, had = have;
        printf("The download stopped; trying again\n");
        fflush(stdout);
        sleep(10);
    }
    printf("Not all packages could be downloaded. VEL OS works without them; later: sudo vpkg install %s\n", set);
}

// ---- questions ----

static void ask(const char *prompt, char *out, size_t size, bool echo)
{
    struct termios saved, t;
    bool tty = tcgetattr(0, &saved) == 0;
    if (tty && !echo)
    {
        t = saved;
        t.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &t);
    }
    printf("%s", prompt);
    fflush(stdout);
    char *line = fgets(out, (int)size, stdin);
    if (tty && !echo)
    {
        tcsetattr(0, TCSANOW, &saved);
        printf("\n");
    }
    if (line == NULL)
        exit(1);
    out[strcspn(out, "\n")] = '\0';
}

static bool good_name(const char *s)
{
    for (; *s; s++)
        if (*s == ':' || *s == ',' || (unsigned char)*s < 32)
            return false;
    return true;
}

static bool disk_used(const char *dev)
{
    bool used = gpt_mounted(dev);
    for (int i = 1; i <= GPT_PARTS; i++)
    {
        char part[80];
        gpt_part_dev(dev, i, part, sizeof(part));
        used |= gpt_mounted(part);
    }
    return used;
}

static int find_part(const struct gpt *g, const char *name) // -> its number, 0: none
{
    for (int i = 0; i < GPT_PARTS; i++)
    {
        const uint16_t *n = g->part[i].name;
        size_t k = 0;
        while (gpt_used(&g->part[i]) && name[k] != '\0' && n[k] == (uint8_t)name[k])
            k++;
        if (gpt_used(&g->part[i]) && name[k] == '\0' && n[k] == 0)
            return i + 1;
    }
    return 0;
}

// what each way of installing has to work with on a disk
struct room { uint64_t bytes, free; bool used, others; int system; bool encrypted; };

static bool look_at(const char *dev, struct room *r) // free: the largest run; system: VEL OS's root; others: anything else
{
    static struct gpt g;
    *r = (struct room){ 0 };
    if (!gpt_open(&g, dev))
        return false;
    r->bytes = g.sectors * g.ss;
    r->used = disk_used(dev);
    if (gpt_load(&g))
    {
        uint64_t first, last;
        for (uint64_t from = 0; gpt_free_run(&g, from, &first, &last); from = last + 1)
            if ((last - first + 1) * g.ss > r->free)
                r->free = (last - first + 1) * g.ss;
        for (int i = 0; i < GPT_PARTS; i++)
            r->others |= gpt_used(&g.part[i]);
        r->system = find_part(&g, NAME_ROOT);
        char part[80];
        gpt_part_dev(dev, r->system, part, sizeof(part));
        r->encrypted = r->system != 0 && vcrypt_is(part);
    }
    close(g.fd);
    return true;
}

// why VEL OS can't be installed on dev in this way; NULL: it can
static const char *bad_disk(const char *dev)
{
    static char msg[128];
    struct room r;
    char part[80];
    if (!look_at(dev, &r))
        return strerror(errno);
    if (mode == REINSTALL)
    {
        gpt_part_dev(dev, r.system, part, sizeof(part));
        return r.system == 0 ? "VEL OS is not on it" : gpt_mounted(part) ? "that system is running" : NULL;
    }
    if (mode == ERASE && r.used)
        return "it is in use";
    if (mode == BESIDE && !r.others)
        return "there is no other system on it: use the whole disk";
    uint64_t have = mode == ERASE ? r.bytes : r.free;
    if (have < 2 * GIB)
    {
        snprintf(msg, sizeof(msg), "it has %llu MiB%s, and VEL OS needs 2 GiB", (unsigned long long)(have >> 20), mode == BESIDE ? " in one free piece" : "");
        return msg;
    }
    return NULL;
}

// --list, for the Installer app: "disk DEVICE BYTES FREE-BYTES flags": in-use, others, system, encrypted
static int list_disks(void)
{
    char disks[16][64];
    int n = gpt_disks(disks, 16);
    for (int i = 0; i < n; i++)
    {
        struct room r;
        if (strncmp(disks[i], "/dev/ram", 8) != 0 && look_at(disks[i], &r))
            printf("disk %s %llu %llu%s%s%s%s\n", disks[i], (unsigned long long)r.bytes, (unsigned long long)r.free, r.used ? " in-use" : "",
                   r.others ? " others" : "", r.system ? " system" : "", r.encrypted ? " encrypted" : "");
    }
    return 0;
}

static void ask_everything(void)
{
    char disks[16][64], line[128], again[128];
    printf("1. Use a whole disk; everything on it is erased\n2. Use the free space of a disk, next to another system\n"
           "3. Repair: VEL OS anew on a disk that has it; users and their files stay\n");
    do
        ask("What to do (1, 2 or 3): ", line, sizeof(line), true);
    while (line[0] < '1' || line[0] > '3' || line[1] != '\0');
    mode = (int)(line[0] - '1');
    int n = gpt_disks(disks, 16), good = 0;
    printf("\nDisks:\n");
    for (int i = 0; i < n; i++)
    {
        static struct gpt g;
        char size[32] = "?";
        const char *why = bad_disk(disks[i]);
        if (gpt_open(&g, disks[i]))
        {
            gpt_format_size(g.sectors * g.ss, size, sizeof(size));
            close(g.fd);
        }
        printf("  %d. %s, %s%s%s\n", i + 1, disks[i], size, why != NULL ? "  can't be used: " : "", why != NULL ? why : "");
        good += why == NULL;
    }
    if (good == 0)
        die("no disk", "none can be used for that");
    for (;;)
    {
        ask("Install on disk number: ", line, sizeof(line), true);
        int i = atoi(line);
        if (i >= 1 && i <= n && bad_disk(disks[i - 1]) == NULL)
        {
            snprintf(disk, sizeof(disk), "%s", disks[i - 1]);
            break;
        }
        printf("That is not one of the disks that can be used.\n");
    }
    struct room room;
    while (look_at(disk, &room) && mode == REINSTALL && room.encrypted)
    {
        char part[80];
        ask("The disk's passphrase: ", passphrase, sizeof(passphrase), false);
        gpt_part_dev(disk, room.system, part, sizeof(part));
        int fd = open(part, O_RDONLY | O_CLOEXEC);
        uint8_t key[64];
        bool right = fd >= 0 && vcrypt_key(fd, passphrase, key);
        crypto_wipe(key, sizeof(key));
        close(fd);
        if (right)
            break;
        printf("That is not it.\n");
    }
    while (mode != REINSTALL)
    {
        ask("A passphrase to encrypt the disk with (empty: not encrypted): ", passphrase, sizeof(passphrase), false);
        if (passphrase[0] == '\0')
            break;
        ask("The passphrase again: ", again, sizeof(again), false);
        if (strcmp(passphrase, again) == 0)
            break;
        printf("They differ.\n");
    }
    if (mode == REINSTALL)
        goto confirm;
    while (access(NET_DISK, F_OK) == 0 && packages[0] == '\0')
    {
        ask("Software: 1. minimal, 2. desktop (browser, documents, media, tools), 3. everything: ", line, sizeof(line), true);
        strcpy(packages, strcmp(line, "1") == 0 ? "minimal" : strcmp(line, "2") == 0 ? "desktop" : strcmp(line, "3") == 0 ? "all" : "");
        if (!wants_packages())
            continue;
        if (plan_packages())
            printf("%d packages, %ld MB to download.\n", nget, get_mb);
        else
            packages[0] = '\0', printf("They can't be downloaded now. Check the network, or choose minimal.\n");
    }
    // M61b: with no screen there is no assistant either
    ask("Make your account now? (yes, or no to be asked on the first start): ", line, sizeof(line), true);
    bool later = strcmp(line, "no") == 0 && access("/dev/fb0", F_OK) == 0;
    while (!later)
    {
        ask("Your full name: ", fullname, sizeof(fullname), true);
        if (good_name(fullname))
            break;
        printf("Without : and , please.\n");
    }
    while (!later)
    {
        ask("Your user name (small letters and digits): ", user, sizeof(user), true);
        if (account_name_ok(user))
            break;
        printf("It must start with a small letter, then small letters, digits, - or _.\n");
    }
    while (!later)
    {
        ask("A password: ", password, sizeof(password), false);
        ask("The password again: ", again, sizeof(again), false);
        if (strcmp(password, again) == 0 && password[0] != '\0')
            break;
        printf(password[0] == '\0' ? "It can't be empty.\n" : "They differ.\n");
    }
    memset(again, 0, sizeof(again));
confirm:
    printf(mode == ERASE ? "\nEverything on %s will be erased.\n" : mode == BESIDE ? "\nVEL OS goes into the free space of %s; what is there stays.\n"
           : "\nThe programs and system settings on %s are replaced; the users and their files stay.\n", disk);
    ask("Type yes to go on: ", line, sizeof(line), true);
    if (strcmp(line, "yes") != 0)
        die("stopped", "nothing was changed");
}

// lines of key=value; # comments. disk=/dev/vda; mode=erase (the default), beside or reinstall; user=, name=, password=;
// encrypt=PASSPHRASE (for reinstall: the disk's); recovery=yes or no; locale= and keymap=, as in /etc;
// oem=yes: for somebody else, who is asked for the account on the first start; packages=minimal, desktop (the default) or
// all: what the network installation disk downloads
static void read_answers(const char *path)
{
    char line[256], how[16] = "erase", rec[8] = "", other[8] = "";
    bool in = strcmp(path, "-") == 0;
    FILE *f = in ? stdin : fopen(path, "re");
    each_percent = in;
    if (f == NULL)
        die(path, NULL);
    while (fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\r\n")] = '\0';
        char *eq = strchr(line, '=');
        if (line[0] == '#' || line[0] == '\0')
            continue;
        if (eq == NULL)
            die(path, "a line without =");
        *eq = '\0';
        struct { const char *key; char *to; size_t size; } keys[] = {
            { "disk", disk, sizeof(disk) }, { "user", user, sizeof(user) },
            { "name", fullname, sizeof(fullname) }, { "password", password, sizeof(password) },
            { "encrypt", passphrase, sizeof(passphrase) }, { "mode", how, sizeof(how) }, { "recovery", rec, sizeof(rec) },
            { "oem", other, sizeof(other) }, { "locale", locale, sizeof(locale) }, { "keymap", keymap, sizeof(keymap) },
            { "packages", packages, sizeof(packages) },
        };
        bool known = false;
        for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
            if (strcmp(line, keys[i].key) == 0)
            {
                if ((size_t)snprintf(keys[i].to, keys[i].size, "%s", eq + 1) >= keys[i].size)
                    die(line, "too long");
                known = true;
            }
        if (!known)
            die(line, "not something the answer file can set");
    }
    fclose(f);
    memset(line, 0, sizeof(line));
    mode = strcmp(how, "beside") == 0 ? BESIDE : strcmp(how, "reinstall") == 0 ? REINSTALL : ERASE;
    if (mode == ERASE && strcmp(how, "erase") != 0)
        die(how, "mode= is erase, beside or reinstall");
    with_recovery = rec[0] == '\0' ? -1 : strcmp(rec, "yes") == 0;
    oem = strcmp(other, "yes") == 0;
    if (oem && user[0] != '\0')
        die(path, "oem=yes and user= exclude each other");
    if (strpbrk(locale, "/ ") || strpbrk(keymap, "/ "))
        die(path, "no such locale or keymap");
    // with neither user= nor password= the first start asks (M61b)
    if (disk[0] == '\0' || ((user[0] || password[0]) && (password[0] == '\0' || !account_name_ok(user))) || !good_name(fullname))
        die(path, "it must give disk=, and a good user= and password= or neither");
    const char *why = bad_disk(disk);
    if (why != NULL)
        die(disk, why);
    if (packages[0] != '\0' && strcmp(packages, "minimal") != 0 && strcmp(packages, "desktop") != 0 && strcmp(packages, "all") != 0)
        die(packages, "packages= is minimal, desktop or all");
    if (access(NET_DISK, F_OK) < 0 || mode == REINSTALL)
        packages[0] = '\0'; // this disk brings everything; a repair keeps what is installed
    else if (packages[0] == '\0')
        strcpy(packages, "desktop");
    if (wants_packages() && !plan_packages())
        die("the packages can't be downloaded", "check the network, or install the minimal system. Nothing was changed");
}

// ---- copying ----

static uint64_t total, done;
static dev_t root_dev;

static void progress(const char *what)
{
    static int shown = -1;
    int percent = total == 0 ? 0 : (int)(done * 100 / total);
    if (percent == shown)
        return;
    shown = percent;
    if (isatty(1))
        printf("\r%s: %3d %%", what, percent);
    else if (each_percent || percent % 25 == 0)
        printf("%s: %d %%\n", what, percent);
    fflush(stdout);
}

static bool recovery_copy; // what is being written is the recovery system: all of the live one

static bool one_of(const char *path, const char *const *list)
{
    for (; *list != NULL; list++)
        if (strcmp(path, *list) == 0)
            return true;
    return false;
}

// what belongs to the running live system and not to the new one; and what a reinstallation leaves as it is
static bool skipped(const char *path)
{
    static const char *const never[] = { "/var/log", "/var/crash", "/var/lib/auth", "/etc/dropbear", "/etc/machine-id", "/lost+found", NULL };
    static const char *const live[] = { BOOT_FILES, "/home/user", "/usr/share/apps/installer", NULL };
    static const char *const kept[] = { "/home", "/root", "/usr/local", "/etc/passwd", "/etc/group", "/etc/shadow", "/etc/swap", "/etc/hostname",
                                        "/etc/hosts", "/etc/localtime", "/etc/locale", "/etc/keymap", "/etc/welcome", NULL };
    return one_of(path, never) || (!recovery_copy && (one_of(path, live) || (mode == REINSTALL && one_of(path, kept))));
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return;
    if (S_ISDIR(st.st_mode))
    {
        DIR *d = opendir(path);
        for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
        {
            char sub[1100];
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if ((size_t)snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name) >= sizeof(sub))
                die(path, "its path is too long");
            remove_tree(sub);
        }
        if (d != NULL)
            closedir(d);
    }
    if ((S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path)) < 0)
        die(path, NULL);
}

// the files of the packages that the target has and the live system lacks, sorted: a repair leaves them, so it needs no
// network. shortcut: it does not mend them either; "vpkg remove" and "install" do
static char **owned;
static int nowned;

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static bool is_owned(const char *path) { return nowned > 0 && bsearch(&path, owned, (size_t)nowned, sizeof(*owned), by_name) != NULL; }

static void own(const char *path)
{
    if (nowned % 1024 == 0 && (owned = realloc(owned, (size_t)(nowned + 1024) * sizeof(*owned))) == NULL)
        die("memory", NULL);
    if ((owned[nowned++] = strdup(path)) == NULL)
        die("memory", NULL);
}

static void find_owned(void)
{
    static const char *const records[] = { "PKGINFO", "files", "journal" };
    DIR *d = opendir(TARGET "/var/lib/vpkg");
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
    {
        char path[400], line[600];
        snprintf(path, sizeof(path), "/var/lib/vpkg/%s", e->d_name);
        if (e->d_name[0] == '.' || access(path, F_OK) == 0)
            continue;
        for (int i = 0; i < 3; i++)
        {
            snprintf(path, sizeof(path), TARGET "/var/lib/vpkg/%s/%s", e->d_name, records[i]);
            FILE *f = fopen(path, "re");
            if (f == NULL)
                continue;
            own(path + strlen(TARGET));
            while (i > 0 && fgets(line, sizeof(line), f) != NULL)
                line[strcspn(line, "\n")] = '\0', own(line);
            fclose(f);
        }
    }
    if (d != NULL)
        closedir(d);
    if (nowned > 0)
        qsort(owned, (size_t)nowned, sizeof(*owned), by_name);
}

// a reinstallation: what is in the target's directory `path` and neither in the new system nor a package's goes
static void prune(const char *path)
{
    char there[1100], sub[1100];
    snprintf(there, sizeof(there), TARGET "%s", path);
    DIR *d = opendir(there);
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
    {
        struct stat a, b;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if ((size_t)snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name) >= sizeof(sub)
            || (size_t)snprintf(there, sizeof(there), TARGET "%s", sub) >= sizeof(there))
            die(path, "its path is too long");
        if (skipped(sub) || lstat(there, &a) < 0)
            continue;
        bool gone = lstat(sub, &b) < 0;
        if (S_ISDIR(a.st_mode) && (gone || S_ISDIR(b.st_mode)))
        {
            prune(sub);
            if (gone && rmdir(there) < 0 && errno != ENOTEMPTY) // not empty: a package's
                die(there, NULL);
        }
        else if (gone && !is_owned(sub))
            remove_tree(there);
    }
    if (d != NULL)
        closedir(d);
}

static void join(char *out, size_t size, const char *a, const char *b)
{
    if ((size_t)snprintf(out, size, "%s%s%s", a, strcmp(a, "/") == 0 || a[0] == '\0' ? "" : "/", b) >= size)
        die(b, "its path is too long");
}

enum step { COUNT, COPY, CHECK };

// a reinstallation: the file is there as it should be. Writing it again would take the journal several waits for the disk each
static bool same(const char *from, const char *to, const struct stat *st)
{
    static char a[65536], b[65536];
    struct stat t;
    if (lstat(to, &t) < 0 || !S_ISREG(t.st_mode) || t.st_size != st->st_size || t.st_mode != st->st_mode || t.st_uid != st->st_uid || t.st_gid != st->st_gid)
        return false;
    int x = open(from, O_RDONLY | O_CLOEXEC), y = open(to, O_RDONLY | O_CLOEXEC);
    bool ok = x >= 0 && y >= 0;
    for (ssize_t n = 1; ok && n > 0;)
    {
        n = read(x, a, sizeof(a));
        ok = n >= 0 && read(y, b, sizeof(b)) == n && memcmp(a, b, (size_t)n) == 0;
    }
    close(x), close(y);
    return ok;
}

static void do_file(const char *from, const char *to, const struct stat *st, enum step step)
{
    static char a[65536], b[65536];
    if (step == COPY && mode == REINSTALL && !recovery_copy)
    {
        if (same(from, to, st))
        {
            done += (uint64_t)st->st_size;
            progress("Copying");
            return;
        }
        remove_tree(to);
    }
    int in = open(from, O_RDONLY | O_CLOEXEC);
    int out = step == COPY ? open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) : open(to, O_RDONLY | O_CLOEXEC);
    if (in < 0 || out < 0)
        die(in < 0 ? from : to, NULL);
    for (ssize_t n; (n = read(in, a, sizeof(a))) != 0;)
    {
        if (n < 0)
            die(from, NULL);
        for (ssize_t at = 0; at < n;)
        {
            ssize_t k = step == COPY ? write(out, a + at, (size_t)(n - at)) : read(out, b, (size_t)(n - at));
            if (k < 0)
                die(to, NULL);
            if (k == 0 || (step == CHECK && memcmp(a + at, b, (size_t)k) != 0))
                die(to, "the disk doesn't give back what was written: it may be broken");
            at += k;
        }
        done += (uint64_t)n;
        progress(step == COPY ? "Copying" : "Checking");
    }
    // the owner before the mode: chown clears setuid
    if (step == COPY && (chown(to, st->st_uid, st->st_gid) < 0 || chmod(to, st->st_mode & 07777) < 0))
        die(to, NULL);
    close(in);
    if (close(out) < 0)
        die(to, NULL);
}

// shortcut: files with several names (hard links) become separate files; the image has none that matter
static void walk(const char *from, const char *to, enum step step)
{
    DIR *d = opendir(from);
    if (d == NULL)
        die(from, NULL);
    for (struct dirent *e; (e = readdir(d)) != NULL;)
    {
        char a[1024], b[1100], link[1024];
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        join(a, sizeof(a), from, e->d_name);
        join(b, sizeof(b), to, e->d_name);
        if (lstat(a, &st) < 0)
            die(a, NULL);
        if (skipped(a))
            continue;
        if (S_ISDIR(st.st_mode))
        {
            struct stat old = { 0 };
            if (step == COPY && lstat(b, &old) == 0 && !S_ISDIR(old.st_mode))
                remove_tree(b);
            if (step == COPY && mkdir(b, 0700) < 0 && errno != EEXIST)
                die(b, NULL);
            if (st.st_dev == root_dev) // /dev, /proc, /tmp and the like: only the empty directory
                walk(a, b, step);
            bool right = old.st_mode == st.st_mode && old.st_uid == st.st_uid && old.st_gid == st.st_gid;
            if (step == COPY && !right && (chown(b, st.st_uid, st.st_gid) < 0 || chmod(b, st.st_mode & 07777) < 0))
                die(b, NULL);
        }
        else if (S_ISLNK(st.st_mode) && step != COUNT)
        {
            ssize_t n = readlink(a, link, sizeof(link) - 1);
            if (n < 0)
                die(a, NULL);
            link[n] = '\0';
            char old[1024];
            if (step == COPY && mode == REINSTALL && !recovery_copy)
            {
                ssize_t k = readlink(b, old, sizeof(old) - 1);
                if (k == n && memcmp(old, link, (size_t)n) == 0)
                    continue;
                remove_tree(b);
            }
            if (step == COPY && symlink(link, b) < 0)
                die(b, NULL);
        }
        else if (S_ISREG(st.st_mode))
        {
            if (step == COUNT)
                total += (uint64_t)st.st_size;
            else
                do_file(a, b, &st, step);
        }
    }
    closedir(d);
}

// ---- this machine's own ----

static void write_text(const char *path, mode_t mode, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    size_t len = strlen(text);
    if (fd < 0 || write(fd, text, len) != (ssize_t)len || (fchmod(fd, mode) < 0 && errno != EPERM) || close(fd) < 0) // EPERM: FAT has no modes
        die(path, NULL);
}

static uint64_t memory_bytes(void)
{
    unsigned long kib = 0;
    FILE *f = fopen("/proc/meminfo", "re");
    if (f == NULL || fscanf(f, "MemTotal: %lu", &kib) != 1)
        kib = 1 << 20;
    if (f != NULL)
        fclose(f);
    return (uint64_t)kib << 10;
}

static void make_account(void)
{
    // root has no password: the first user is in wheel and uses sudo
    write_text(TARGET "/etc/passwd", 0644, "root:x:0:0:root:/root:/bin/sh\n");
    write_text(TARGET "/etc/group", 0644, "root:x:0:\nwheel:x:10:\n");
    write_text(TARGET "/etc/shadow", 0600, "root:*:20000:0:99999:7:::\n");
    if (user[0] == '\0') // M61b: the Welcome assistant asks on the first start
        write_text(TARGET "/etc/welcome", 0644, "");
    else
    {
        int uid = account_add(TARGET, user, fullname, password, true);
        if (uid < 0)
            die("the account", "it can't be made");
        account_settings(TARGET, user, uid, "wallpaper-image=" FIRST_PICTURE "\n"); // without it the desktop is plain
    }
    memset(password, 0, sizeof(password));
    char text[40];
    if (locale[0])
        snprintf(text, sizeof(text), "%s\n", locale), write_text(TARGET "/etc/locale", 0644, text);
    if (keymap[0])
        snprintf(text, sizeof(text), "%s\n", keymap), write_text(TARGET "/etc/keymap", 0644, text);

    uint8_t random[16];
    if (getentropy(random, sizeof(random)) != 0)
        die("random numbers", NULL);
    for (int i = 0; i < 16; i++)
        snprintf(text + 2 * i, 3, "%02x", random[i]);
    strcat(text, "\n");
    write_text(TARGET "/etc/machine-id", 0444, text);
}

// ---- the boot loader ----

static void guid_text(const uint8_t g[16], char out[37]) // as Limine and everybody else writes it
{
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
             g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

// a menu entry for every other system that starts from an EFI system partition of the disk
static void other_systems(const struct gpt *g, int ours, char *out, size_t size)
{
    static const char *const loaders[] = { "Boot/bootmgfw.efi", "shimx64.efi", "grubx64.efi", "systemd-bootx64.efi" }; // the first one there
    for (int i = 0; i < GPT_PARTS; i++)
    {
        char dev[80], guid[37], path[400];
        if (i + 1 == ours || memcmp(g->part[i].type, gpt_types[0].guid, 16) != 0) // 0: "efi"
            continue;
        gpt_part_dev(disk, i + 1, dev, sizeof(dev));
        guid_text(g->part[i].guid, guid);
        mkdir("/run/other", 0700);
        if (call2(SYS_MOUNT, dev, "/run/other") < 0)
            continue;
        DIR *d = opendir("/run/other/EFI");
        for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
            for (unsigned k = 0; k < sizeof(loaders) / sizeof(loaders[0]) && strcasecmp(e->d_name, "vel") != 0; k++)
            {
                size_t len = strlen(out);
                snprintf(path, sizeof(path), "/run/other/EFI/%s/%s", e->d_name, loaders[k]);
                if (e->d_name[0] == '.' || strpbrk(e->d_name, "\r\n") != NULL || access(path, F_OK) < 0)
                    continue;
                snprintf(out + len, size - len, "\n/%s\n    protocol: efi\n    path: guid(%s):/EFI/%s/%s\n", k == 0 ? "Windows" : e->d_name, guid, e->d_name, loaders[k]);
                printf("Found %s: it is in the menu\n", k == 0 ? "Windows" : e->d_name);
                break;
            }
        if (d != NULL)
            closedir(d);
        unmount("/run/other");
    }
}

static void boot_file(const char *from, const char *to)
{
    static char x[65536], y[65536];
    for (int step = COPY; step <= CHECK; step++)
    {
        int in = open(from, O_RDONLY | O_CLOEXEC), out = open(to, step == COPY ? O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC : O_RDONLY | O_CLOEXEC, 0644);
        if (in < 0)
            die(from, NULL);
        for (ssize_t n; out >= 0 && (n = read(in, x, sizeof(x))) != 0;)
            if (n < 0 || (step == COPY ? write(out, x, (size_t)n) : read(out, y, (size_t)n)) != n || (step == CHECK && memcmp(x, y, (size_t)n) != 0))
                die(to, "it can't be written");
        close(in);
        if (out < 0 || close(out) < 0)
            die(to, NULL);
    }
}

static void boot_loader(const struct gpt *g, int esp, bool rec)
{
    static const char *const dirs[] = { "EFI", "EFI/BOOT", "EFI/vel", "boot", "boot/limine" };
    static const char *const files[] = { "EFI/vel/limine.efi", "boot/kernel", "EFI/BOOT/BOOTX64.EFI" };
    static char conf[8192];
    char dev[80], at[64] = TARGET "/boot", a[256], b[256];
    gpt_part_dev(disk, esp, dev, sizeof(dev));
    bool here = gpt_mounted(dev); // the recovery system started from it
    if (here)
        strcpy(at, "/boot");
    else
        mount_on(dev, at);
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
    {
        snprintf(b, sizeof(b), "%s/%s", at, dirs[i]);
        if (mkdir(b, 0755) < 0 && errno != EEXIST)
            die(b, NULL);
    }
    // M36f: a live system with a signed set installs that, whose config can't be another one
    static const char *const set_files[] = { "limine.efi", "limine.conf", "kernel", "vboot.efi" };
    char set[33] = "";
    FILE *f = fopen(BOOT_FILES "/EFI/vel/current", "re");
    if (f != NULL)
    {
        if (fscanf(f, "%32s", set) != 1 || strchr(set, '/') != NULL)
            die(BOOT_FILES "/EFI/vel/current", "it names no set");
        fclose(f);
        snprintf(b, sizeof(b), "%s/EFI/vel/%s", at, set);
        if (mkdir(b, 0755) < 0 && errno != EEXIST)
            die(b, NULL);
        for (unsigned i = 0; i < sizeof(set_files) / sizeof(set_files[0]); i++)
        {
            snprintf(a, sizeof(a), BOOT_FILES "/EFI/vel/%s/%s", set, set_files[i]);
            snprintf(b, sizeof(b), "%s/EFI/vel/%s/%s", at, set, set_files[i]);
            boot_file(a, b);
        }
    }
    for (unsigned i = set[0] ? 2 : 0; i < sizeof(files) / sizeof(files[0]); i++)
    {
        snprintf(a, sizeof(a), BOOT_FILES "/%s", files[i]);
        snprintf(b, sizeof(b), "%s/%s", at, files[i]);
        boot_file(a, b);
    }
    // a repair starts with no update on trial and no older kernel
    static const char *const stale[] = { "trying", "kernel.old", "version", "version.old" };
    for (unsigned i = 0; i < sizeof(stale) / sizeof(stale[0]); i++)
    {
        snprintf(b, sizeof(b), "%s/boot/%s", at, stale[i]);
        unlink(b);
    }
    snprintf(b, sizeof(b), "%s/boot/version", at); // the installed kernel's, for vupdate and vpkg
    boot_file(BOOT_FILES "/boot/version", b);
    snprintf(b, sizeof(b), "%s/EFI/vel/previous", at);
    unlink(b);
    snprintf(b, sizeof(b), "%s/EFI/vel/current", at);
    if (set[0])
        write_text(b, 0644, set);
    else
        unlink(b); // vboot starts the files above then
    snprintf(conf, sizeof(conf), "timeout: %d\ndefault_entry: 1\n", mode == BESIDE ? 5 : 2);
    static const struct { const char *name, *kernel, *words; } entries[] = {
        { "VEL OS", "kernel", "" }, { "VEL OS (text mode)", "kernel", "    cmdline: text\n" }, { "VEL OS recovery", "kernel.recovery", "    cmdline: recovery\n" } };
    for (int i = 0; i < (rec ? 3 : 2); i++)
        snprintf(conf + strlen(conf), sizeof(conf) - strlen(conf), "\n/%s\n    protocol: limine\n    path: boot():/boot/%s\n    kaslr: yes\n%s",
                 entries[i].name, entries[i].kernel, entries[i].words);
    other_systems(g, esp, conf, sizeof(conf));
    snprintf(b, sizeof(b), "%s/boot/limine/limine.conf", at);
    if (!set[0])
        write_text(b, 0644, conf);
    if (rec && !set[0]) // a kernel of its own, which no update touches
    {
        snprintf(b, sizeof(b), "%s/boot/kernel.recovery", at);
        boot_file(BOOT_FILES "/boot/kernel", b);
    }
    if (!here)
        unmount(at);
    const struct gpt_part *p = &g->part[esp - 1];
    if (!efi_entry_add("VEL OS", "\\EFI\\BOOT\\BOOTX64.EFI", (uint32_t)esp, p->first, p->last - p->first + 1, p->guid))
        printf("The firmware did not take an entry for its boot menu (%s)%s\n", strerror(errno),
               mode == BESIDE ? ": choose this disk's VEL OS there yourself" : "; it finds the disk without one");
}

// formats, copies and checks. dev: the partition, or its plain text
static void copy_system(const char *dev, const char *label, const char *what)
{
    if (mode != REINSTALL || recovery_copy)
        // the journal comes last: with one, every small write waits for the disk several times, and a half-copied system
        // is no use after a power cut anyway
        run((char *[]){ "/usr/bin/mkfs.ext4", "-q", "-F", "-O", "^has_journal", "-L", (char *)label, (char *)dev, NULL });
    mount_on(dev, TARGET);
    if (mode == REINSTALL && !recovery_copy)
        find_owned(), prune("/bin"), prune("/usr"), prune("/etc"), prune("/lib"), prune("/var/lib/vpkg");
    printf("%s\n", what);
    walk("/", TARGET, COPY);
    unmount(TARGET); // the check reads the disk, not what is still in memory
    mount_on(dev, TARGET);
    walk("/", TARGET, CHECK);
    if (isatty(1))
        printf("\n");
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--answers") == 0)
        unattended = true;
    else if (argc != 1 && !(argc == 2 && strcmp(argv[1], "--list") == 0))
    {
        fprintf(stderr, "usage: vinstall [--answers FILE | --list]\n");
        return 2;
    }
    if (geteuid() != 0)
        die("not root", "run sudo vinstall");
    if (argc == 2)
        return list_disks();
    if (access(BOOT_FILES "/boot/kernel", R_OK) < 0)
        die("this is not the live system", "start the computer from the VEL OS installation disk");
    char cmdline[256] = "";
    int cl = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
    if (cl >= 0)
    {
        read(cl, cmdline, sizeof(cmdline) - 1);
        close(cl);
    }
    if (strstr(cmdline, "fw=BIOS")) // before anything is erased: the disk it makes starts with UEFI only
        die("this computer started in BIOS mode", "VEL OS installs on UEFI computers only: look for UEFI boot in the firmware's settings");
    umask(022);
    if (unattended)
        read_answers(argv[2]);
    else
        ask_everything();

    struct stat st;
    if (stat("/", &st) < 0)
        die("/", NULL);
    root_dev = st.st_dev;
    walk("/", TARGET, COUNT);
    uint64_t system = total;

    static struct gpt g;
    char esp[80], root[80], recovery[80] = "";
    int e, r, w = 0, rec = 0;
    if (!gpt_open(&g, disk) || (mode == ERASE ? !gpt_new(&g) : !gpt_load(&g)))
        die(disk, NULL);
    if (mode == REINSTALL)
    {
        r = find_part(&g, NAME_ROOT), e = find_part(&g, NAME_ESP), rec = find_part(&g, NAME_RECOVERY);
        for (int i = 0; e == 0 && i < GPT_PARTS; i++) // installed before the partitions had these names
            if (memcmp(g.part[i].type, gpt_types[0].guid, 16) == 0)
                e = i + 1;
        if (e == 0)
            die(disk, "it has no EFI system partition");
    }
    else
    {
        printf("Partitioning %s\n", disk);
        struct room room;
        if (!look_at(disk, &room))
            die(disk, NULL);
        // M65: with room there is swap, as large as the memory but at most 8 GiB, and a recovery system. The root stays partition 2
        uint64_t bytes = mode == ERASE ? room.bytes : room.free, swap = bytes >= 16 * GIB ? memory_bytes() : 0;
        swap = swap > 8 * GIB ? 8 * GIB : swap & ~(uint64_t)(GPT_ALIGN - 1);
        uint64_t extra = with_recovery > 0 || (with_recovery < 0 && bytes >= 16 * GIB) ? (system + system / 5 + (256 << 20)) & ~(uint64_t)(GPT_ALIGN - 1) : 0;
        // shortcut: packages take four times their download (3.3 when measured); the index does not say
        uint64_t more = wants_packages() ? 4 * ((uint64_t)get_mb * 1000000) : 0;
        if (bytes < ESP_BYTES + system + system / 5 + more + swap + extra + (512 << 20))
            die(disk, "there is not enough room");
        e = gpt_add(&g, ESP_BYTES, gpt_type("efi"), NAME_ESP);
        r = gpt_add(&g, swap || extra ? bytes - ESP_BYTES - swap - extra - 6 * GPT_ALIGN : 0, gpt_type("linux"), NAME_ROOT);
        w = swap ? gpt_add(&g, swap - GPT_ALIGN, gpt_type("swap"), "swap") : 0;
        rec = extra ? gpt_add(&g, 0, gpt_type("linux"), NAME_RECOVERY) : 0;
        if (e == 0 || r == 0 || (swap && w == 0) || (extra && rec == 0) || !gpt_save(&g))
            die(disk, NULL);
    }
    close(g.fd);
    gpt_part_dev(disk, e, esp, sizeof(esp));
    gpt_part_dev(disk, r, root, sizeof(root));
    gpt_part_dev(disk, rec, recovery, sizeof(recovery));
    bool write_recovery = rec != 0 && !gpt_mounted(recovery); // a repair from the installation disk renews it too
    total = system + (write_recovery ? system : 0);           // all of it is copied, then checked
    total *= 2;

    printf("Formatting\n");
    fflush(stdout);
    if (mode != REINSTALL)
        run((char *[]){ "/usr/bin/mkfs.fat", "-F", "32", "-n", "VELOS-ESP", esp, NULL });
    bool crypt = mode == REINSTALL ? vcrypt_is(root) : passphrase[0] != '\0';
    if (crypt)
    {
        if (mode != REINSTALL && !vcrypt_format(root, passphrase))
            die(root, NULL);
        if (!vcrypt_unlock(root, passphrase) && errno != EBUSY) // EBUSY: unlocked already
            die(root, errno == EACCES ? "wrong passphrase" : NULL);
        memset(passphrase, 0, sizeof(passphrase));
        strcat(root, "c");
    }
    if (mode == REINSTALL)
        run_max((char *[]){ "/usr/bin/e2fsck", "-p", root, NULL }, 1);
    copy_system(root, "velos-root", mode == REINSTALL ? "Installing the system anew" : "Installing the system");
    if (mode != REINSTALL || access(TARGET "/etc/passwd", F_OK) < 0 || access(TARGET "/etc/shadow", F_OK) < 0)
    {
        printf("Making your account\n");
        make_account();
    }
    if (w) // for swapon -a
    {
        char hex[34] = "";
        for (int i = 0; i < 16; i++)
            snprintf(hex + 2 * i, 3, "%02x", g.part[w - 1].guid[i]);
        strcat(hex, "\n");
        write_text(TARGET "/etc/swap", 0644, hex);
    }
    mkdir(TARGET "/var", 0755), mkdir(TARGET "/var/log", 0755);
    printf("Installing the boot loader\n");
    boot_loader(&g, e, rec != 0);
    if (wants_packages()) // last: from here on the disk starts, whatever becomes of the network
        get_packages();
    unmount(TARGET);
    if (mode != REINSTALL)
        run((char *[]){ "/usr/bin/tune2fs", "-O", "has_journal", root, NULL });
    if (crypt)
    {
        root[strlen(root) - 1] = '\0';
        vcrypt_lock(root);
    }
    if (write_recovery)
    {
        recovery_copy = true;
        copy_system(recovery, "velos-recovery", "Installing the recovery system");
        unmount(TARGET);
        recovery_copy = false;
    }
    sync();
    printf("VEL OS is installed on %s. Take the installation disk out and restart (reboot).\n", disk);
    return 0;
}
