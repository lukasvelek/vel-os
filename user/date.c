// date: prints the current local time (the time zone in /etc/localtime, or TZ)
#include <stdio.h>
#include <time.h>

int main(void)
{
    char buf[64];
    time_t now = time(NULL);
    struct tm tm;

    if (now == (time_t)-1 || localtime_r(&now, &tm) == NULL
        || strftime(buf, sizeof(buf), "%a %b %e %H:%M:%S %Z %Y", &tm) == 0)
    {
        perror("date");
        return 1;
    }
    puts(buf);
    return 0;
}
