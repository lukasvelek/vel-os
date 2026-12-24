// crashd (M53c): crash reports. A root service (/etc/vsvc/crashd) that follows the kernel log; for each program the
// kernel killed ("[NAME killed (pid P, uid U): what at RIP=...]") it writes /var/crash/NAME-P.txt, owned by that
// user, which the panel shows once. The calls that led there come just before, one line each ("[pid P #N
// path+0xoffset]", a file offset), and get their function's name from the file's symbols (M62).
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// the frames of the crash the log is telling about. shortcut: one crash at a time; when two programs crash at
// once and their lines mix, the report of one lacks its frames
static char frames[4096];
static long frames_pid;

static int read_at(int fd, void *buf, size_t len, uint64_t off)
{
    return off <= INT64_MAX && pread(fd, buf, len, (off_t)off) == (ssize_t)len;
}

// the function that holds file offset off of the program or library at path, and off's distance from its start; 0 if
// unknown. The file may be anything a user made: nothing in it is trusted
static int function_at(const char *path, uint64_t off, char *name, size_t size, uint64_t *plus)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC), found = 0; // O_NONBLOCK: a FIFO must not hold crashd up
    struct stat st;
    Elf64_Ehdr eh;
    if (fd < 0)
        return 0;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || !read_at(fd, &eh, sizeof(eh), 0) || memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0
        || eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_shentsize != sizeof(Elf64_Shdr))
        goto out;

    uint64_t addr = 0;
    int mapped = 0;
    for (int i = 0; i < eh.e_phnum && !mapped; i++)
    {
        Elf64_Phdr ph;
        if (!read_at(fd, &ph, sizeof(ph), eh.e_phoff + (uint64_t)i * sizeof(ph)))
            goto out;
        if (ph.p_type == PT_LOAD && off >= ph.p_offset && off - ph.p_offset < ph.p_filesz)
        {
            addr = ph.p_vaddr + (off - ph.p_offset);
            mapped = 1;
        }
    }
    // .symtab names every function, .dynsym (what a stripped file keeps) only the exported ones
    for (int want = SHT_SYMTAB; mapped && !found; want = SHT_DYNSYM)
    {
        for (int i = 0; i < eh.e_shnum && !found; i++)
        {
            Elf64_Shdr sh, str;
            if (!read_at(fd, &sh, sizeof(sh), eh.e_shoff + (uint64_t)i * sizeof(sh)) || sh.sh_type != (uint32_t)want
                || sh.sh_link >= eh.e_shnum || !read_at(fd, &str, sizeof(str), eh.e_shoff + (uint64_t)sh.sh_link * sizeof(str)))
                continue;
            static Elf64_Sym syms[512];
            for (uint64_t at = 0; at < sh.sh_size && !found; at += sizeof(syms))
            {
                ssize_t n = pread(fd, syms, sh.sh_size - at < sizeof(syms) ? sh.sh_size - at : sizeof(syms), (off_t)(sh.sh_offset + at));
                if (n < (ssize_t)sizeof(syms[0]))
                    break;
                for (size_t k = 0; k < (size_t)n / sizeof(syms[0]) && !found; k++)
                {
                    if (ELF64_ST_TYPE(syms[k].st_info) != STT_FUNC || addr < syms[k].st_value || addr - syms[k].st_value >= syms[k].st_size)
                        continue;
                    ssize_t len = pread(fd, name, size - 1, (off_t)(str.sh_offset + syms[k].st_name));
                    if (len <= 0)
                        continue;
                    name[len] = '\0'; // the string's own NUL comes sooner, unless the name is cut off
                    for (char *c = name; *c; c++)
                        if (*c < ' ' || *c > '~')
                            *c = '?';
                    *plus = addr - syms[k].st_value;
                    found = name[0] != '\0';
                }
            }
        }
        if (want == SHT_DYNSYM)
            break;
    }
out:
    close(fd);
    return found;
}

static void frame(const char *line)
{
    long pid;
    int n;
    char where[300], name[128];
    if (sscanf(line, "[pid %ld #%d %299[^]]", &pid, &n, where) != 3)
        return;
    if (n == 0 || pid != frames_pid)
        frames[0] = '\0';
    frames_pid = pid;
    uint64_t plus;
    char *off = strrchr(where, '+');
    size_t used = strlen(frames);
    if (off != NULL && where[0] == '/')
    {
        *off = '\0';
        if (function_at(where, strtoull(off + 1, NULL, 16), name, sizeof(name), &plus))
        {
            snprintf(frames + used, sizeof(frames) - used, "  #%d %s+0x%lx (%s)\n", n, name, (unsigned long)plus, where);
            return;
        }
        *off = '+';
    }
    snprintf(frames + used, sizeof(frames) - used, "  #%d %s\n", n, where);
}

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
    dprintf(fd, "%s (pid %ld) quit unexpectedly at %s UTC\n%s\n%s%s", name, pid, when, what,
            frames[0] && frames_pid == pid ? "Calls, the last one first:\n" : "", frames_pid == pid ? frames : "");
    fchown(fd, uid, (gid_t)-1);
    close(fd);
    rename(tmp, path); // the panel watches for the name to appear whole
}

int main(void)
{
    mkdir("/var", 0755);
    mkdir("/var/crash", 0755);
    mkdir("/var/crash/core", 0700); // the kernel puts core dumps there, with the rights of the program's user
    chmod("/var/crash/core", 01777);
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
            if (!skipping && strncmp(line, "[pid ", 5) == 0)
                frame(line);
            else if (!skipping && line[0] == '[')
                report(line);
        }
    }
}
