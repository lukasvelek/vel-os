// date: prints the current time in UTC
#include <stdio.h>
#include <time.h>

int main(void)
{
    char buf[64];
    time_t now = time(NULL);
    struct tm tm;

    if (now == (time_t)-1 || gmtime_r(&now, &tm) == NULL
        || strftime(buf, sizeof(buf), "%a %b %e %H:%M:%S UTC %Y", &tm) == 0)
    {
        perror("date");
        return 1;
    }
    puts(buf);
    return 0;
}
