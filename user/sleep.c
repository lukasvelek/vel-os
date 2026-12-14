// sleep SECONDS: waits that many seconds (whole or with a fraction, like 0.5)
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        fprintf(stderr, "usage: sleep SECONDS\n");
        return 1;
    }
    double s = atof(argv[1]);
    struct timespec t = { (time_t)s, (long)((s - (time_t)s) * 1e9) };
    while (nanosleep(&t, &t) != 0)
        ; // a signal (a stop and continue): sleep the rest
    return 0;
}
