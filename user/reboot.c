// reboot: restarts the machine
#include <stdio.h>
#include <sys/reboot.h>

int main(void)
{
    reboot(RB_AUTOBOOT); // returns only if it failed
    perror("reboot");
    return 1;
}
