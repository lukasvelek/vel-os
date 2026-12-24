// sync: everything written so far is on the disks when it returns
#include <unistd.h>

int main(void)
{
    sync();
    return 0;
}
