// M54a: the test bundle's program (Hello.app/bin/hello), linked against its lib/libgreet.so through $ORIGIN
#include <stdio.h>

const char *greet(void);

int main(int argc, char **argv)
{
    printf("%s\n", greet());
    if (argc > 1)
        printf("opened %s\n", argv[1]);
    return 0;
}
