// efiboot (M61a): the firmware's boot menu. Root only. vinstall makes VEL OS's entry.
#include <stdlib.h>
#include "efiboot.h"

int main(int argc, char **argv)
{
    char *end = "";
    unsigned long n = argc == 3 ? strtoul(argv[2], &end, 16) : 0;
    bool number = argc == 3 && argv[2][0] != '\0' && *end == '\0' && n <= 0xFFFF, ok = false;
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "list") == 0))
    {
        uint16_t order[256];
        errno = 0;
        int count = efi_order(order, 256);
        for (int i = 0; i < count; i++)
        {
            struct efi_entry e;
            if (efi_entry_read(order[i], &e))
                printf("%04X  %s\n", e.number, e.label);
        }
        ok = count > 0 || errno == ENOENT;
    }
    else if (number && strcmp(argv[1], "first") == 0)
    {
        struct efi_entry e;
        ok = efi_entry_read((uint16_t)n, &e) && efi_entry_first((uint16_t)n);
    }
    else if (number && strcmp(argv[1], "delete") == 0)
        ok = efi_entry_delete((uint16_t)n);
    else
    {
        fprintf(stderr, "usage: efiboot [list]        the entries, in the order they are tried\n"
                        "       efiboot first NUMBER  that one is tried first\n"
                        "       efiboot delete NUMBER\n");
        return 2;
    }
    if (!ok)
        fprintf(stderr, "efiboot: %s\n", errno == ENODEV ? "this computer did not start with UEFI" : strerror(errno));
    return !ok;
}
