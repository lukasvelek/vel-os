// shutdown: powers the machine off (ACPI S5)
#include <stdio.h>
#include <sys/reboot.h>

int main(void)
{
    reboot(RB_POWER_OFF); // returns only if it failed
    perror("shutdown");
    return 1;
}
