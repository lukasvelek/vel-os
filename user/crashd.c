// crashd (M53c): crash reports. A root service (/etc/vsvc/crashd) that follows the kernel log; for each program the
// kernel killed ("[NAME killed (pid P, uid U): what at RIP=...]") it writes /var/crash/NAME-P.txt, owned by that
// user, which the panel shows once.
// shortcut: the report is the kernel's line (the fault and where), no backtrace; one from the frame pointers when
// someone needs to read reports from the field
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void report(const char *line)
{
    char full[64], what[256];
    long pid;
    unsigned uid;
    if (sscanf(line, "[%63s killed (pid %ld, uid %u): %255[^]]", full, &pid, &uid, what) != 4)
        return;
    const char *name = strrchr(full, '/') ? strrchr(full, '/') + 1 : full; // the kernel gives the path it ran
    if (name[0] == '\0' || name[0] == '.')
        return;
    char path[128], tmp[136], when[32];
    snprintf(path, sizeof(path), "/var/crash/%s-%ld.txt", name, pid);
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    time_t t = time(NULL);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", gmtime(&t));
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return;
    dprintf(fd, "%s (pid %ld) quit unexpectedly at %s UTC\n%s\n", name, pid, when, what);
    fchown(fd, uid, (gid_t)-1);
    close(fd);
    rename(tmp, path); // the panel watches for the name to appear whole
}

int main(void)
{
    mkdir("/var", 0755);
    mkdir("/var/crash", 0755);
    int fd = open("/dev/kmsg", O_RDONLY);
    if (fd < 0)
    {
        perror("crashd: /dev/kmsg");
        return 1;
    }
    char buf[4096], line[512];
    size_t used = 0;
    int skipping = 1; // a fresh start reports only what happens from now on
    for (;;)
    {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0)
        {
            skipping = 0;
            sleep(1);
            continue;
        }
        for (ssize_t i = 0; i < n; i++)
        {
            if (buf[i] != '\n')
            {
                if (used < sizeof(line) - 1)
                    line[used++] = buf[i];
                continue;
            }
            line[used] = '\0';
            used = 0;
            if (!skipping && line[0] == '[')
                report(line);
        }
    }
}
