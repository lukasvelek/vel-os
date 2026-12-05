// ps: lists the processes, from /proc/<pid>/status (M26f)
#include <ctype.h>
#include <dirent.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    DIR *proc = opendir("/proc");
    if (proc == NULL)
    {
        perror("ps: /proc");
        return 1;
    }
    printf("%5s %5s %-8s %s %s\n", "PID", "PPID", "USER", "S", "COMMAND");
    struct dirent *d;
    while ((d = readdir(proc)) != NULL)
    {
        if (!isdigit((unsigned char)d->d_name[0]))
            continue;
        char path[300], line[128], name[64] = "?", state = '?';
        long pid = 0, ppid = 0;
        unsigned uid = 0;
        snprintf(path, sizeof(path), "/proc/%s/status", d->d_name);
        FILE *f = fopen(path, "r");
        if (f == NULL)
            continue; // it exited since readdir
        while (fgets(line, sizeof(line), f) != NULL)
        {
            sscanf(line, "Name:\t%63[^\n]", name);
            sscanf(line, "State:\t%c", &state);
            sscanf(line, "Pid:\t%ld", &pid);
            sscanf(line, "PPid:\t%ld", &ppid);
            sscanf(line, "Uid:\t%u", &uid);
        }
        fclose(f);
        struct passwd *pw = getpwuid(uid);
        char user[16];
        if (pw != NULL)
            snprintf(user, sizeof(user), "%s", pw->pw_name);
        else
            snprintf(user, sizeof(user), "%u", uid);
        printf("%5ld %5ld %-8s %c %s\n", pid, ppid, user, state, name);
    }
    closedir(proc);
    return 0;
}
