#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "arch/cpu.h"
#include "drivers/acpi.h"
#include "drivers/keyboard.h"

// PSCI: the firmware's calls to turn the machine off and restart it.

static void psci(uint32_t function)
{
    register uint64_t x0 __asm__("x0") = function;
    uint8_t *fadt = (uint8_t *)acpi_find("FACP");
    if (fadt == NULL || !(fadt[129] & 1)) // ARM_BOOT_ARCH: PSCI
        return;
    if (fadt[129] & 2)
        __asm__ volatile("hvc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
    else
        __asm__ volatile("smc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
}

void machine_off(void) { psci(0x84000008); }

void machine_reset(void)
{
    psci(0x84000009);
    halt();
}

void machine_test_exit(bool pass)
{
    (void)pass; // the log says it
    machine_off();
}

void keyboard_init(void) {} // no PS/2 here: USB
