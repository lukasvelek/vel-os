// vupdate (M36): replaces the kernel on the ESP from a signed update, keeping the old one to fall back to.
//
// An update is a directory (or a repository's `update/`): `manifest` (lines "version N" and "kernel SHA512HEX"),
// `manifest.sig` (the manifest's ed25519 signature, 64 raw bytes, by the update key: keys.h, M46b) and `kernel`.
// It may carry `keys` and `keys.sig`, a newer key list signed by the offline root key: installed first, so an update
// can rotate or revoke the package and update keys.
//
// On a machine with Secure Boot (M36f: \EFI\vel\current is there) an update is instead the vendor's signed set, the manifest's
// lines "set NAME SHA512HEX" for limine.efi, limine.conf, kernel and vboot.efi, in files called set-N-NAME: it goes into a folder
// of its own, EFI/vel/vN, EFI/vel/current names it and EFI/vel/previous the one before; vboot (boot/vboot.c) starts it.
//
//   vupdate install DIR   checks the signature and the kernel's hash, then writes the ESP's files:
//                         boot/kernel.old (what ran), boot/kernel (the new one), boot/version, and a marker
//                         boot/trying that starts the trial; adds a "previous kernel" entry to limine.conf
//   vupdate boot          run by init first thing: during a trial counts the attempt; the third attempt (two
//                         boots of the new kernel that were never confirmed) puts kernel.old back and reboots
//   vupdate confirm       run by init once the greeter is up: ends the trial, the new kernel stays
//   vupdate status        the version and whether a trial is running
//   vupdate keys URL|DIR  installs the update's key list, if the root key signed it and its serial is newer
//   vupdate check [URL|DIR]  prints "update available: N" if the signed manifest (the repo's update/ folder by default) is newer
//   vupdate fetch [URL]   downloads the update (default: "repo" in /etc/vpkg.conf plus /update), checks it as install does, installs it;
//                         once that kernel runs, a second fetch has vpkg renew the programs too (its package "base")
//
// The ESP is /boot, mounted at boot (its kernel is /boot/boot/kernel); $VUPDATE_BOOT names another folder and
// $VUPDATE_KEY another key file, for tests. shortcut: a kernel that dies before init runs is not counted, so only
// the Limine menu rescues that one; the ESP's files are replaced one by one, so a power cut between two of them can
// leave kernel.old without a matching kernel, which the old one still boots from.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "monocypher-ed25519.h"
#include "keys.h"

static const char *boot_dir(void)
{
    const char *d = getenv("VUPDATE_BOOT");
    return d ? d : "/boot/boot";
}

static void path_of(char *out, size_t size, const char *name)
{
    snprintf(out, size, "%s/%s", boot_dir(), name);
}

static char *read_file(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *buf = n >= 0 ? malloc(n + 1) : NULL;
    if (buf && fread(buf, 1, n, f) != (size_t)n)
    {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf)
        buf[n] = '\0';
    if (len)
        *len = n;
    return buf;
}

static int write_file(const char *path, const void *data, long len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    for (long done = 0; done < len;)
    {
        long n = write(fd, (const char *)data + done, len - done);
        if (n <= 0)
        {
            close(fd);
            return -1;
        }
        done += n;
    }
    fsync(fd);
    return close(fd);
}

static int hex_value(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int unhex(const char *hex, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++)
    {
        int hi = hex_value(hex[2 * i]), lo = hi >= 0 ? hex_value(hex[2 * i + 1]) : -1;
        if (lo < 0)
            return -1;
        out[i] = hi << 4 | lo;
    }
    return 0;
}

// DIR's key list (keys, keys.sig), if it has one: installed over /etc/vpkg.keys when the root key signed it and its
// serial is newer. 0 if there was none or it is in, -1 after saying why it was refused
static int install_keys(const char *dir)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/keys", dir);
    if (access(path, F_OK) != 0)
        return 0;
    long len = 0, sig_len = 0;
    char *list = keys_checked(path), *now = keys_checked(KEYS_LIST);
    if (!list)
    {
        fprintf(stderr, "vupdate: the update's key list is not signed by the root key: refusing the update\n");
        free(now);
        return -1;
    }
    long serial = keys_serial(list), installed = keys_serial(now);
    free(now);
    free(list);
    if (serial == installed)
        return 0; // the one already in
    if (serial < installed)
    {
        fprintf(stderr, "vupdate: the update's key list (serial %ld) is older than the installed one (%ld): refusing it\n", serial, installed);
        return -1;
    }
    list = read_file(path, &len); // checked above; the root key's signature goes with it
    snprintf(path, sizeof(path), "%s/keys.sig", dir);
    char *sig = read_file(path, &sig_len);
    int ok = list && sig && write_file(KEYS_LIST ".sig.new", sig, sig_len) == 0 && write_file(KEYS_LIST ".new", list, len) == 0
             && rename(KEYS_LIST ".sig.new", KEYS_LIST ".sig") == 0 && rename(KEYS_LIST ".new", KEYS_LIST) == 0;
    free(list);
    free(sig);
    if (!ok)
    {
        fprintf(stderr, "vupdate: cannot write " KEYS_LIST "\n");
        return -1;
    }
    printf("vupdate: key list %ld installed\n", serial);
    return 0;
}

// the manifest in DIR, if the update key signed it; NULL after saying why
static char *signed_manifest(const char *dir)
{
    char path[512];
    long len = 0, sig_len = 0;
    snprintf(path, sizeof(path), "%s/manifest", dir);
    char *manifest = read_file(path, &len);
    snprintf(path, sizeof(path), "%s/manifest.sig", dir);
    char *sig = read_file(path, &sig_len);
    const char *key_file = getenv("VUPDATE_KEY"); // tests: another key
    char *hex = key_file ? read_file(key_file, NULL) : NULL;
    uint8_t pub[32];
    if (key_file && (!hex || strlen(hex) < 64 || unhex(hex, pub, 32) < 0))
        fprintf(stderr, "vupdate: %s is not a 64-digit hex ed25519 key\n", key_file);
    else if (!key_file && !keys_get("vupdate", "update", pub))
        ;
    else if (!manifest || !sig || sig_len != 64)
        fprintf(stderr, "vupdate: %s has no manifest and manifest.sig\n", dir);
    else if (crypto_ed25519_check((const uint8_t *)sig, pub, (const uint8_t *)manifest, len) != 0)
        fprintf(stderr, "vupdate: the manifest is not signed by the update key: refusing the update\n");
    else
    {
        free(sig);
        free(hex);
        return manifest;
    }
    free(manifest);
    free(sig);
    free(hex);
    return NULL;
}

// the value of the manifest's line "key VALUE" (copied into out), or 0
static int manifest_get(const char *manifest, const char *key, char *out, size_t size)
{
    size_t klen = strlen(key);
    for (const char *p = manifest; *p;)
    {
        size_t n = strcspn(p, "\n");
        if (strncmp(p, key, klen) == 0 && p[klen] == ' ' && n - klen - 1 < size)
        {
            memcpy(out, p + klen + 1, n - klen - 1);
            out[n - klen - 1] = '\0';
            return 1;
        }
        p += n + (p[n] == '\n');
    }
    return 0;
}

static int installed_version(void)
{
    char path[512];
    path_of(path, sizeof(path), "version");
    char *v = read_file(path, NULL);
    int n = v ? atoi(v) : 0;
    free(v);
    return n;
}

// the version of the system's programs (tools/base.sh); as new as can be if there is no record, or for a test's folder
static int base_version(void)
{
    char *info = getenv("VUPDATE_BOOT") ? NULL : read_file("/var/lib/vpkg/base/PKGINFO", NULL);
    char *v = info ? strstr(info, "version = ") : NULL;
    int n = v ? atoi(v + 10) : INT_MAX;
    free(info);
    return n;
}

static int copy_file(const char *from, const char *to)
{
    long len;
    char *data = read_file(from, &len);
    if (!data)
        return -1;
    int r = write_file(to, data, len);
    free(data);
    return r;
}

// a limine.conf entry for the kernel that ran before the update, added once
static void add_previous_entry(void)
{
    char path[512];
    path_of(path, sizeof(path), "limine/limine.conf");
    char *conf = read_file(path, NULL);
    if (!conf || strstr(conf, "kernel.old"))
    {
        free(conf);
        return;
    }
    FILE *f = fopen(path, "a");
    if (f)
    {
        fputs("\n/VEL OS (previous kernel)\n    protocol: limine\n    path: boot():/boot/kernel.old\n    kaslr: yes\n", f);
        fclose(f);
    }
    free(conf);
}

// ---- signed sets (M36f) ----

static const char *const set_files[] = { "limine.efi", "limine.conf", "kernel", "vboot.efi" };
#define SET_FILES (int)(sizeof(set_files) / sizeof(set_files[0]))

static void vel_path(char *out, size_t size, const char *name) // under the ESP's EFI/vel
{
    snprintf(out, size, "%s/../EFI/vel/%s", boot_dir(), name);
}

static int pointer_get(const char *which, char *out, size_t size) // "current" or "previous": the set's name
{
    char path[512];
    vel_path(path, sizeof(path), which);
    char *text = read_file(path, NULL);
    snprintf(out, size, "%.*s", text ? (int)strcspn(text, "\r\n") : 0, text ? text : "");
    free(text);
    return out[0] != '\0' && strchr(out, '/') == NULL && out[0] != '.';
}

static int pointer_set(const char *which, const char *name) // the new one is there or the old one still is
{
    char path[512], tmp[520];
    vel_path(path, sizeof(path), which);
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    return write_file(tmp, name, (long)strlen(name)) < 0 ? -1 : rename(tmp, path);
}

static int on_sets(void)
{
    char name[40];
    return pointer_get("current", name, sizeof(name));
}

static void set_delete(const char *name)
{
    char path[512], file[40 + 32];
    for (int i = 0; i < SET_FILES; i++)
    {
        snprintf(file, sizeof(file), "%s/%s", name, set_files[i]);
        vel_path(path, sizeof(path), file);
        unlink(path);
    }
    vel_path(path, sizeof(path), name);
    rmdir(path);
}

static int install_set(const char *dir, const char *manifest, const char *version)
{
    char name[40], now[40], before[40], path[512], file[80], key[40], want[160];
    snprintf(name, sizeof(name), "v%d", atoi(version));
    pointer_get("current", now, sizeof(now));
    pointer_get("previous", before, sizeof(before));
    if (strcmp(name, now) == 0)
        return fprintf(stderr, "vupdate: %s runs already\n", name), 1;
    if (before[0] && strcmp(before, now) != 0)
        set_delete(before); // the machine runs the current one: room for the new one
    vel_path(path, sizeof(path), name);
    mkdir(path, 0755);
    int ok = 1;
    for (int i = 0; ok && i < SET_FILES; i++)
    {
        uint8_t hash[64], expect[64];
        long len = 0;
        snprintf(key, sizeof(key), "set %s", set_files[i]);
        snprintf(path, sizeof(path), "%s/set-%d-%s", dir, atoi(version), set_files[i]);
        char *data = read_file(path, &len);
        if (data)
            crypto_sha512(hash, (const uint8_t *)data, (size_t)len);
        if (!data || !manifest_get(manifest, key, want, sizeof(want)) || strlen(want) != 128 || unhex(want, expect, 64) < 0 || memcmp(hash, expect, 64) != 0)
        {
            fprintf(stderr, "vupdate: %s is not the one the signed manifest names: refusing it\n", set_files[i]);
            ok = 0;
        }
        else
        {
            snprintf(file, sizeof(file), "%s/%s", name, set_files[i]);
            vel_path(path, sizeof(path), file);
            if (write_file(path, data, len) < 0)
            {
                fprintf(stderr, "vupdate: cannot write the ESP: %s\n", strerror(errno));
                ok = 0;
            }
        }
        free(data);
    }
    if (!ok)
    {
        set_delete(name);
        return 1;
    }
    sync(); // the set is on the disk before anything names it
    char to[512];
    path_of(path, sizeof(path), "version");
    path_of(to, sizeof(to), "version.old");
    if (access(path, F_OK) != 0 || copy_file(path, to) < 0)
        write_file(to, "0\n", 2);
    if (pointer_set("previous", now) < 0)
        return fprintf(stderr, "vupdate: cannot write the ESP: %s\n", strerror(errno)), 1;
    path_of(to, sizeof(to), "trying"); // before the switch: a power cut in between counts boots of the old set, and ends with it
    write_file(to, "0\n", 2);
    sync();
    if (pointer_set("current", name) < 0)
        return fprintf(stderr, "vupdate: cannot write the ESP: %s\n", strerror(errno)), 1;
    write_file(path, version, (long)strlen(version));
    unlink("/var/cache/vupdate-check/result");
    sync();
    printf("vupdate: version %s is in place; reboot to try it (two unconfirmed boots put the old one back)\n", version);
    return 0;
}

// the set that runs has a newer vboot: it takes the firmware's place only now that the set is known to start
static void renew_vboot(void)
{
    char name[40], file[80], from[512], to[512], tmp[520];
    long a = 0, b = 0;
    if (!pointer_get("current", name, sizeof(name)))
        return;
    snprintf(file, sizeof(file), "%s/vboot.efi", name);
    vel_path(from, sizeof(from), file);
    vel_path(to, sizeof(to), "../BOOT/BOOTX64.EFI");
    snprintf(tmp, sizeof(tmp), "%s.new", to);
    char *new = read_file(from, &a), *old = read_file(to, &b);
    if (new && (!old || a != b || memcmp(new, old, (size_t)a) != 0) && write_file(tmp, new, a) == 0)
        rename(tmp, to);
    free(new);
    free(old);
}

static int do_install(const char *dir)
{
    if (install_keys(dir) < 0)
        return 1;
    char *manifest = signed_manifest(dir);
    if (!manifest)
        return 1;
    char version[16], want[160], path[512], to[512], tmp[512];
    if (on_sets() && manifest_get(manifest, "version", version, sizeof(version)) && atoi(version) > installed_version())
    {
        int r = 1;
        if (manifest_get(manifest, "set kernel", want, sizeof(want)))
            r = install_set(dir, manifest, version);
        else
            fprintf(stderr, "vupdate: this computer starts with Secure Boot, and the update has no signed set for that: refusing it\n");
        free(manifest);
        return r;
    }
    if (!manifest_get(manifest, "version", version, sizeof(version)) || !manifest_get(manifest, "kernel", want, sizeof(want))
        || strlen(want) != 128 || atoi(version) <= installed_version())
    {
        fprintf(stderr, "vupdate: the manifest has no newer version with a kernel hash (installed: %d)\n", installed_version());
        free(manifest);
        return 1;
    }
    long len = 0;
    char name[64] = "kernel";
    manifest_get(manifest, "file", name, sizeof(name));
    free(manifest);
    if (strchr(name, '/') != NULL || name[0] == '.') // the manifest is signed, but a path in it has no business leaving DIR
    {
        fprintf(stderr, "vupdate: the manifest names a file outside its folder: refusing it\n");
        return 1;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    char *kernel = read_file(path, &len);
    uint8_t hash[64], expect[64];
    if (kernel)
        crypto_sha512(hash, (const uint8_t *)kernel, len);
    if (!kernel || unhex(want, expect, 64) < 0 || memcmp(hash, expect, 64) != 0)
    {
        fprintf(stderr, "vupdate: the kernel is not the one the signed manifest names: refusing it\n");
        free(kernel);
        return 1;
    }
    path_of(path, sizeof(path), "kernel");
    path_of(to, sizeof(to), "kernel.old");
    path_of(tmp, sizeof(tmp), "kernel.new");
    if (copy_file(path, to) < 0 || write_file(tmp, kernel, len) < 0 || rename(tmp, path) < 0)
    {
        fprintf(stderr, "vupdate: cannot write the ESP: %s\n", strerror(errno));
        free(kernel);
        return 1;
    }
    free(kernel);
    path_of(path, sizeof(path), "version");
    path_of(to, sizeof(to), "version.old");
    if (access(path, F_OK) == 0)
        copy_file(path, to);
    else
        write_file(to, "0\n", 2);
    write_file(path, version, (long)strlen(version));
    path_of(path, sizeof(path), "trying");
    write_file(path, "0\n", 2);
    add_previous_entry();
    unlink("/var/cache/vupdate-check/result"); // it named this version; the next check writes it anew
    sync();
    printf("vupdate: version %s is in place; reboot to try it (two unconfirmed boots put the old kernel back)\n", version);
    return 0;
}

static int do_boot(void)
{
    char path[512];
    path_of(path, sizeof(path), "trying");
    char *t = read_file(path, NULL);
    if (!t)
        return 0; // no trial
    if (strchr(t, 'v') != NULL) // vboot, the UEFI stage before Limine, already counted this boot (M36d)
    {
        free(t);
        return 0;
    }
    int attempts = atoi(t) + 1;
    free(t);
    if (on_sets())
        return 0; // vboot counts, always: only it starts sets
    if (attempts <= 2)
    {
        char text[16];
        snprintf(text, sizeof(text), "%d\n", attempts);
        write_file(path, text, (long)strlen(text));
        return 0;
    }
    char kernel[512], old[512], version[512], version_old[512];
    path_of(kernel, sizeof(kernel), "kernel");
    path_of(old, sizeof(old), "kernel.old");
    path_of(version, sizeof(version), "version");
    path_of(version_old, sizeof(version_old), "version.old");
    if (copy_file(old, kernel) < 0)
    {
        fprintf(stderr, "vupdate: no kernel.old to go back to\n");
        return 1;
    }
    if (access(version_old, F_OK) == 0)
        rename(version_old, version);
    unlink(path);
    sync();
    printf("vupdate: the new kernel did not reach the greeter twice: the old one is back, restarting\n");
    if (!getenv("VUPDATE_BOOT")) // not in a test
        reboot(RB_AUTOBOOT);
    return 3;
}

static int do_confirm(void)
{
    char path[512];
    path_of(path, sizeof(path), "trying");
    int had = access(path, F_OK) == 0;
    unlink(path);
    path_of(path, sizeof(path), "version.old");
    unlink(path);
    if (on_sets())
        renew_vboot();
    sync();
    if (had)
        printf("vupdate: the new kernel is confirmed\n");
    return 0;
}

static int do_status(void)
{
    char path[512];
    path_of(path, sizeof(path), "trying");
    printf("version %d%s\n", installed_version(), access(path, F_OK) == 0 ? " (on trial)" : "");
    return 0;
}

// the repository's update folder: URL if it is one, else "repo" from /etc/vpkg.conf plus /update
static void update_url(const char *arg, char *out, size_t size)
{
    if (arg && strncmp(arg, "http", 4) == 0)
    {
        snprintf(out, size, "%s", arg);
        return;
    }
    char *conf = read_file("/etc/vpkg.conf", NULL);
    char *r = conf ? strstr(conf, "repo = ") : NULL;
    if (r == NULL)
    {
        fprintf(stderr, "vupdate: no 'repo = URL' line in /etc/vpkg.conf\n");
        exit(1);
    }
    r += 7;
    r[strcspn(r, "\r\n")] = '\0';
    size_t len = strlen(r);
    while (len > 0 && r[len - 1] == '/')
        r[--len] = '\0';
    snprintf(out, size, "%s/update", r);
    free(conf);
}

static void mkdir_p(const char *path)
{
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/')
        {
            *s = '\0';
            mkdir(p, 0755);
            *s = '/';
        }
    mkdir(p, 0755);
}

// url/name into dest through /bin/fetch (which also does https)
static int download_maybe(const char *url, const char *name, const char *dest, int quiet)
{
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", url, name);
    unlink(dest);
    pid_t pid = fork();
    if (pid == 0)
    {
        int fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0)
            _exit(126);
        execl("/bin/fetch", "fetch", full, (char *)NULL);
        _exit(127);
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        unlink(dest);
        if (!quiet)
            fprintf(stderr, "vupdate: cannot download %s\n", full);
        return -1;
    }
    return 0;
}

static int download(const char *url, const char *name, const char *dest) { return download_maybe(url, name, dest, 0); }

// the update's manifest and signature (and, once they check out, the kernel file) from url into dir
static int stage(const char *url, const char *dir, int with_kernel)
{
    char path[512];
    mkdir_p(dir);
    snprintf(path, sizeof(path), "%s/manifest", dir);
    if (download(url, "manifest", path) < 0)
        return -1;
    snprintf(path, sizeof(path), "%s/manifest.sig", dir);
    if (download(url, "manifest.sig", path) < 0)
        return -1;
    snprintf(path, sizeof(path), "%s/keys", dir); // a key list is optional (M46b)
    if (download_maybe(url, "keys", path, 1) == 0)
    {
        snprintf(path, sizeof(path), "%s/keys.sig", dir);
        download(url, "keys.sig", path);
    }
    if (!with_kernel)
        return 0;
    char *manifest = signed_manifest(dir);
    if (!manifest)
        return -1;
    char name[64] = "kernel", version[16] = "0", key[40], hash[160];
    manifest_get(manifest, "file", name, sizeof(name));
    manifest_get(manifest, "version", version, sizeof(version));
    int set = on_sets() && manifest_get(manifest, "set kernel", hash, sizeof(hash));
    for (int i = 0; set && i < SET_FILES; i++)
    {
        snprintf(key, sizeof(key), "set-%d-%s", atoi(version), set_files[i]);
        snprintf(path, sizeof(path), "%s/%s", dir, key);
        if (download(url, key, path) < 0)
        {
            free(manifest);
            return -1;
        }
    }
    free(manifest);
    if (set)
        return 0;
    if (strchr(name, '/') != NULL || name[0] == '.')
    {
        fprintf(stderr, "vupdate: the manifest names a file outside its folder: refusing it\n");
        return -1;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return download(url, name, path);
}

static int do_fetch(const char *arg)
{
    char url[256];
    update_url(arg, url, sizeof(url));
    if (stage(url, "/var/cache/vupdate", 0) < 0)
        return 1;
    char *manifest = signed_manifest("/var/cache/vupdate"), version[16];
    if (!manifest)
        return 1;
    bool kernel_there = manifest_get(manifest, "version", version, sizeof(version)) && atoi(version) <= installed_version();
    free(manifest);
    if (arg == NULL && kernel_there && base_version() < atoi(version))
    {
        execl("/bin/vpkg", "vpkg", "update", (char *)NULL);
        perror("vupdate: /bin/vpkg");
        return 1;
    }
    if (stage(url, "/var/cache/vupdate", 1) < 0)
        return 1;
    return do_install("/var/cache/vupdate");
}

static int do_check(const char *arg)
{
    char dir[256], url[256];
    if (arg == NULL || strncmp(arg, "http", 4) == 0)
    {
        if (getuid() == 0)
            snprintf(dir, sizeof(dir), "/var/cache/vupdate-check"); // the vupdate-check service's; the panel and the store read it
        else
            snprintf(dir, sizeof(dir), "/tmp/vupdate-%d", (int)getuid());
        update_url(arg, url, sizeof(url));
        if (stage(url, dir, 0) < 0)
            return 1;
    }
    else
        snprintf(dir, sizeof(dir), "%s", arg);
    char *manifest = signed_manifest(dir);
    if (!manifest)
        return 1;
    char version[16], line[96], date[24] = "0";
    if (manifest_get(manifest, "version", version, sizeof(version)) && (atoi(version) > installed_version() || atoi(version) > base_version()))
        snprintf(line, sizeof(line), "update available: %s\n", version);
    else
        snprintf(line, sizeof(line), "up to date: %d\n", installed_version());
    manifest_get(manifest, "date", date, sizeof(date)); // M46b: when the server last signed, for freeze detection
    free(manifest);
    fputs(line, stdout);
    if (arg == NULL || strncmp(arg, "http", 4) == 0) // the panel and the store read the answer from here
    {
        char result[300], text[140];
        snprintf(result, sizeof(result), "%s/result", dir);
        snprintf(text, sizeof(text), "%ssigned %s\n", line, date);
        write_file(result, text, (long)strlen(text));
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "install") == 0)
        return do_install(argv[2]);
    if ((argc == 2 || argc == 3) && strcmp(argv[1], "check") == 0)
        return do_check(argc == 3 ? argv[2] : NULL);
    if ((argc == 2 || argc == 3) && strcmp(argv[1], "fetch") == 0)
        return do_fetch(argc == 3 ? argv[2] : NULL);
    if (argc == 2 && strcmp(argv[1], "boot") == 0)
        return do_boot();
    if (argc == 2 && strcmp(argv[1], "confirm") == 0)
        return do_confirm();
    if (argc == 2 && strcmp(argv[1], "status") == 0)
        return do_status();
    if (argc == 3 && strcmp(argv[1], "keys") == 0)
    {
        char dir[256];
        snprintf(dir, sizeof(dir), "%s", argv[2]);
        if (strncmp(argv[2], "http", 4) == 0)
        {
            snprintf(dir, sizeof(dir), "/var/cache/vupdate-keys");
            mkdir_p(dir);
            char path[300];
            snprintf(path, sizeof(path), "%s/keys", dir);
            if (download(argv[2], "keys", path) < 0)
                return 1;
            snprintf(path, sizeof(path), "%s/keys.sig", dir);
            if (download(argv[2], "keys.sig", path) < 0)
                return 1;
        }
        return install_keys(dir) < 0 ? 1 : 0;
    }
    fprintf(stderr, "usage: vupdate install DIR | fetch [URL] | check [URL|DIR] | keys URL|DIR | boot | confirm | status\n");
    return 2;
}
