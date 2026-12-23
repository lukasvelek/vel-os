// vinstall (M61a): installs VEL OS from the live system (the ISO, `make iso`) onto a disk, asking on the terminal or
// from an answer file with no questions at all. The whole disk is used: an EFI system partition with the boot files and
// an ext4 root. Every file is read back from the disk and compared before the installation counts as done.
// shortcut: UEFI machines only, the whole disk only and no encryption: installing next to another system needs a boot
// entry of our own (UEFI's SetVariable, which the kernel doesn't call yet)
#define _DEFAULT_SOURCE
#include <grp.h>
#include <pwd.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include "crypt.h"
#include "gpt.h"
#include "account.h"

#define VELOS_LIBC
#include <velos/syscall.h>

#define TARGET "/run/target"
#define BOOT_FILES "/usr/lib/vel-boot" // what goes on the EFI system partition; only the live system has it
#define ESP_BYTES (512ull << 20)

static char disk[64], user[33], fullname[65], password[128];
static bool unattended;

static void die(const char *what, const char *why)
{
    fprintf(stderr, "vinstall: %s: %s\n", what, why != NULL ? why : strerror(errno));
    exit(1);
}

static long call2(long n, const char *a, const char *b)
{
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return r;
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

static void run(char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0)
    {
        execv(argv[0], argv);
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        die(argv[0], "failed");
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

// a disk to install on: big enough, and nothing on it mounted
static const char *bad_disk(const char *dev)
{
    static struct gpt g;
    static char msg[96];
    if (!gpt_open(&g, dev))
        return strerror(errno);
    uint64_t bytes = g.sectors * g.ss;
    bool used = gpt_mounted(dev);
    for (int i = 1; i <= GPT_PARTS; i++)
    {
        char part[80];
        gpt_part_dev(dev, i, part, sizeof(part));
        used |= gpt_mounted(part);
    }
    close(g.fd);
    if (used)
        return "it is in use";
    if (bytes < (2ull << 30))
    {
        snprintf(msg, sizeof(msg), "it has %llu MiB, and VEL OS needs 2 GiB", (unsigned long long)(bytes >> 20));
        return msg;
    }
    return NULL;
}

static void ask_everything(void)
{
    char disks[16][64], line[128], again[128];
    int n = gpt_disks(disks, 16), good = 0;
    printf("This installs VEL OS on a disk of this computer.\n\nDisks:\n");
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
        die("no disk to install on", "it needs one of 2 GiB or more");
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
    printf("\nEverything on %s will be erased.\n", disk);
    ask("Type yes to go on: ", line, sizeof(line), true);
    if (strcmp(line, "yes") != 0)
        die("stopped", "nothing was changed");
}

// disk=/dev/vda, user=, name= and password= lines; # comments
static void read_answers(const char *path)
{
    char line[256];
    FILE *f = fopen(path, "re");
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
            die(line, "not something the answer file can set (disk, user, name, password)");
    }
    fclose(f);
    memset(line, 0, sizeof(line));
    // with neither user= nor password= the first start asks (M61b)
    if (disk[0] == '\0' || ((user[0] || password[0]) && (password[0] == '\0' || !account_name_ok(user))) || !good_name(fullname))
        die(path, "it must give disk=, and a good user= and password= or neither");
    const char *why = bad_disk(disk);
    if (why != NULL)
        die(disk, why);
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
    else if (percent % 25 == 0)
        printf("%s: %d %%\n", what, percent);
    fflush(stdout);
}

// what belongs to the running live system and not to the new one
static bool skipped(const char *path)
{
    static const char *const skip[] = { BOOT_FILES, "/home/user", "/var/log", "/var/crash", "/var/lib/auth", "/etc/dropbear", "/etc/machine-id", "/lost+found" };
    for (unsigned i = 0; i < sizeof(skip) / sizeof(skip[0]); i++)
        if (strcmp(path, skip[i]) == 0)
            return true;
    return false;
}

static void join(char *out, size_t size, const char *a, const char *b)
{
    if ((size_t)snprintf(out, size, "%s%s%s", a, strcmp(a, "/") == 0 || a[0] == '\0' ? "" : "/", b) >= size)
        die(b, "its path is too long");
}

enum step { COUNT, COPY, CHECK };

static void do_file(const char *from, const char *to, const struct stat *st, enum step step)
{
    static char a[65536], b[65536];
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
            if (step == COPY && mkdir(b, 0700) < 0 && errno != EEXIST)
                die(b, NULL);
            if (st.st_dev == root_dev) // /dev, /proc, /tmp and the like: only the empty directory
                walk(a, b, step);
            if (step == COPY && (chown(b, st.st_uid, st.st_gid) < 0 || chmod(b, st.st_mode & 07777) < 0))
                die(b, NULL);
        }
        else if (S_ISLNK(st.st_mode) && step != COUNT)
        {
            ssize_t n = readlink(a, link, sizeof(link) - 1);
            if (n < 0)
                die(a, NULL);
            link[n] = '\0';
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
    if (fd < 0 || write(fd, text, len) != (ssize_t)len || fchmod(fd, mode) < 0 || close(fd) < 0)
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
    else if (account_add(TARGET, user, fullname, password, true) < 0)
        die("the account", "it can't be made");
    memset(password, 0, sizeof(password));

    char text[40];
    uint8_t random[16];
    if (getentropy(random, sizeof(random)) != 0)
        die("random numbers", NULL);
    for (int i = 0; i < 16; i++)
        snprintf(text + 2 * i, 3, "%02x", random[i]);
    strcat(text, "\n");
    write_text(TARGET "/etc/machine-id", 0444, text);
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--answers") == 0)
        unattended = true;
    else if (argc != 1)
    {
        fprintf(stderr, "usage: vinstall [--answers FILE]\n");
        return 2;
    }
    if (geteuid() != 0)
        die("not root", "run sudo vinstall");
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

    static struct gpt g;
    char esp[80], root[80];
    printf("Partitioning %s\n", disk);
    if (!gpt_open(&g, disk) || !gpt_new(&g))
        die(disk, NULL);
    // M65: a disk with room gets swap, as large as the memory but at most 8 GiB. The root stays partition 2
    uint64_t bytes = g.sectors * g.ss, swap = bytes >= 16ull << 30 ? memory_bytes() : 0;
    swap = swap > 8ull << 30 ? 8ull << 30 : swap & ~(uint64_t)(GPT_ALIGN - 1);
    int e = gpt_add(&g, ESP_BYTES, gpt_type("efi"), "EFI system"), r = gpt_add(&g, swap ? bytes - ESP_BYTES - swap - 4 * GPT_ALIGN : 0, gpt_type("linux"), "VEL OS");
    int w = swap ? gpt_add(&g, 0, gpt_type("swap"), "swap") : 0;
    if (e == 0 || r == 0 || (swap && w == 0) || !gpt_save(&g))
        die(disk, NULL);
    close(g.fd);
    gpt_part_dev(disk, e, esp, sizeof(esp));
    gpt_part_dev(disk, r, root, sizeof(root));
    printf("Formatting\n");
    fflush(stdout);
    run((char *[]){ "/usr/bin/mkfs.fat", "-F", "32", "-n", "VELOS-ESP", esp, NULL });
    // the journal comes last: with one, every small write waits for the disk several times, and a half-copied system is
    // no use after a power cut anyway
    run((char *[]){ "/usr/bin/mkfs.ext4", "-q", "-F", "-O", "^has_journal", "-L", "velos-root", root, NULL });

    struct stat st;
    if (stat("/", &st) < 0)
        die("/", NULL);
    root_dev = st.st_dev;
    mount_on(root, TARGET);
    walk("/", TARGET, COUNT);
    walk("/", TARGET, COPY);
    unmount(TARGET); // the check reads the disk, not what is still in memory
    mount_on(root, TARGET);
    done = 0;
    walk("/", TARGET, CHECK);
    printf("\nMaking your account\n");
    make_account();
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
    mount_on(esp, TARGET "/boot");
    root_dev = st.st_dev;
    static const char *const dirs[] = { "EFI", "EFI/BOOT", "EFI/vel", "boot", "boot/limine" };
    static const char *const files[] = { "EFI/vel/limine.efi", "boot/kernel", "boot/limine/limine.conf", "EFI/BOOT/BOOTX64.EFI" };
    char a[256], b[256];
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
    {
        snprintf(b, sizeof(b), TARGET "/boot/%s", dirs[i]);
        if (mkdir(b, 0755) < 0 && errno != EEXIST)
            die(b, NULL);
    }
    for (int step = COPY; step <= CHECK; step++)
        for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        {
            struct stat fst;
            snprintf(a, sizeof(a), BOOT_FILES "/%s", files[i]);
            snprintf(b, sizeof(b), TARGET "/boot/%s", files[i]);
            if (stat(a, &fst) < 0)
                die(a, NULL);
            total = 0; // no progress lines for these
            int in = open(a, O_RDONLY | O_CLOEXEC), out = open(b, step == COPY ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0644);
            static char x[65536], y[65536];
            for (ssize_t n; in >= 0 && out >= 0 && (n = read(in, x, sizeof(x))) != 0;)
                if (n < 0 || (step == COPY ? write(out, x, (size_t)n) : read(out, y, (size_t)n)) != n || (step == CHECK && memcmp(x, y, (size_t)n) != 0))
                    die(b, "it can't be written");
            if (in < 0 || out < 0 || close(in) < 0 || close(out) < 0)
                die(b, NULL);
        }
    unmount(TARGET "/boot");
    unmount(TARGET);
    run((char *[]){ "/usr/bin/tune2fs", "-O", "has_journal", root, NULL });
    sync();
    printf("VEL OS is installed on %s. Take the installation disk out and restart (reboot).\n", disk);
    return 0;
}
