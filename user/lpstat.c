// lpstat [-d PRINTER] (M43): the printer's jobs that are not done yet, a line each: "ID STATE NAME".
#include <stdio.h>
#include <string.h>
#include "ipp.h"

int main(int argc, char **argv)
{
    char uri[256] = "";
    if (argc == 3 && strcmp(argv[1], "-d") == 0)
        snprintf(uri, sizeof(uri), "%s", argv[2]);
    else if (argc != 1)
    {
        fprintf(stderr, "usage: lpstat [-d ipp://host[:port]/path]\n");
        return 2;
    }
    if (!uri[0] && !ipp_default(uri, sizeof(uri)))
    {
        fprintf(stderr, "lpstat: no printer: give -d, or set $PRINTER or /etc/printer\n");
        return 1;
    }
    static struct ipp_jobs jobs;
    if (ipp_get_jobs(uri, &jobs) < 0)
        return 1;
    for (int i = 0; i < jobs.n; i++)
        printf("%d %s %s\n", jobs.v[i].id, ipp_state_name(jobs.v[i].state), jobs.v[i].name);
    return 0;
}
