#pragma once
#include <stdbool.h>
#include <stdint.h>

// UEFI's runtime services (M61a): the firmware's variables, which hold its boot menu. Everything else about UEFI ends
// before the kernel starts.

void efi_init(uint64_t system_table, const void *memmap, uint64_t size, uint64_t desc_size); // physical address; after vmm_init

// names are ASCII; guid as stored (the first three fields little-endian). -ENODEV: not started by UEFI
int64_t efi_get_variable(const char *name, const uint8_t guid[16], uint32_t *attrs, void *data, uint64_t size); // -> its length
int64_t efi_set_variable(const char *name, const uint8_t guid[16], uint32_t attrs, const void *data, uint64_t size); // size 0 deletes it
int64_t efi_next_variable(char *name, uint64_t name_size, uint8_t guid[16]); // name "" starts; -ENOENT after the last
uint64_t efi_seconds(void); // the firmware's clock: seconds since 1970, or 0
