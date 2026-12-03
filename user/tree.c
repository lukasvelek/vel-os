#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>

static int render(int size)
{
    // size is the width of the bottom row; each row is 2 wider, centered
    for (int render = 1, skip = (size - 1) / 2; render <= size; render += 2, skip--)
    {
        for (int s = 0; s < skip; s++)
            putchar(' ');

        for (int r = 0; r < render; r++)
            putchar('*');

        putchar('\n');
    }

    // trunk
    for (int render = 0; render < (size - 1) / 3; render++)
    {
        for (int s = 0; s < (size - 1) / 2; s++)
            putchar(' ');

        putchar('*');
        putchar('\n');
    }

    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        dprintf(STDERR_FILENO, "tree: size has to be present\n");
        return 1;
    }

    char *end;
    long size = strtol(argv[1], &end, 10);

    if (*end != '\0' || size <= 0 || size > 100)
    {
        dprintf(STDERR_FILENO, "tree: invalid size\n");
        return 1;
    }

    if (size % 2 == 0)
    {
        dprintf(STDERR_FILENO, "tree: size has to be an odd number\n");
        return 1;
    }

    return render((int)size);
}
