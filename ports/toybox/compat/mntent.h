// mount table entries from /proc/mounts (VEL OS's mlibc has no <mntent.h>), for df and mountpoint lookups
#pragma once
#include <stdio.h>
#include <string.h>

struct mntent {
    char *mnt_fsname, *mnt_dir, *mnt_type, *mnt_opts;
    int mnt_freq, mnt_passno;
};

static inline FILE *setmntent(const char *path, const char *mode)
{
    return fopen(path, mode);
}

static inline struct mntent *getmntent(FILE *f)
{
    static char line[1024];
    static struct mntent m;
    while (fgets(line, sizeof(line), f) != NULL)
    {
        char *save = NULL;
        m.mnt_fsname = strtok_r(line, " \t\n", &save);
        m.mnt_dir = strtok_r(NULL, " \t\n", &save);
        m.mnt_type = strtok_r(NULL, " \t\n", &save);
        m.mnt_opts = strtok_r(NULL, " \t\n", &save);
        m.mnt_freq = m.mnt_passno = 0;
        if (m.mnt_type != NULL)
        {
            if (m.mnt_opts == NULL)
                m.mnt_opts = "rw";
            return &m;
        }
    }
    return NULL;
}

static inline int endmntent(FILE *f)
{
    fclose(f);
    return 1;
}
