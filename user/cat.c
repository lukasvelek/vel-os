// cat file...: prints files
#include "libc.h"

int main(int argc, char **argv)
{
    int status = 0;
    char buf[512];

    for (int i = 1; i < argc; i++)
    {
        uint64_t off = 0;
        long n;

        while ((n = read_file(argv[i], off, buf, sizeof(buf))) > 0)
        {
            write(buf, n);
            off += n;
        }
        if (n < 0)
        {
            printf("cat: %s: cannot read\n", argv[i]);
            status = 1;
        }
    }
    return status;
}
