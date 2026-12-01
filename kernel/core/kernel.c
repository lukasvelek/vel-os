#include <stdint.h>

void kernel_main(void)
{
    volatile uint16_t* vga =
        (volatile uint16_t*)0xB8000;

    const char* message = "VEL OS - FIRST BOOT";

    for(uint32_t i = 0; message[i] != '\0'; i++)
    {
        vga[i] = (uint16_t)message[i] | 0x0F00;
    }

    while(1)
    {
        __asm__ volatile ("hlt");
    }
}