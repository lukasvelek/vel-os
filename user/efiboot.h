// The firmware's boot menu (UEFI boot entries, M61a), for the installer and efiboot. Entries are the variables Boot0000
// to BootFFFF, tried in the order BootOrder gives. Every function: false with errno (ENODEV: this machine didn't start with UEFI).
#pragma once
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define VELOS_LIBC
#include <velos/syscall.h>

static const uint8_t efi_global[16] = { 0x61, 0xDF, 0xE4, 0x8B, 0xCA, 0x93, 0xD2, 0x11, 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C };

static long efi_call(long op, struct sys_efivar *v)
{
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(SYS_EFIVAR), "D"(op), "S"(v) : "rcx", "r11", "memory");
    if (r < 0)
        errno = (int)-r;
    return r < 0 ? -1 : r;
}

static long efi_get(const char *name, void *data, size_t size) // -> its length, or -1
{
    struct sys_efivar v = { .size = (uint32_t)size, .data = (uint64_t)data };
    snprintf(v.name, sizeof(v.name), "%s", name);
    memcpy(v.guid, efi_global, 16);
    return efi_call(SYS_EFIVAR_GET, &v);
}

static bool efi_set(const char *name, const void *data, size_t size) // size 0 deletes it
{
    struct sys_efivar v = { .attrs = 7, .size = (uint32_t)size, .data = (uint64_t)data }; // kept, for boot and runtime
    snprintf(v.name, sizeof(v.name), "%s", name);
    memcpy(v.guid, efi_global, 16);
    return efi_call(SYS_EFIVAR_SET, &v) == 0;
}

struct efi_entry {
    uint16_t number;
    char label[64];
    uint8_t partition[16]; // of the disk it starts from; zero if it names none
};

static bool efi_entry_read(uint16_t number, struct efi_entry *e)
{
    uint8_t data[2048];
    char name[16];
    snprintf(name, sizeof(name), "Boot%04X", number);
    long n = efi_get(name, data, sizeof(data));
    if (n < 6)
        return false;
    *e = (struct efi_entry){ .number = number };
    size_t at = 6, k = 0;
    for (; at + 1 < (size_t)n && (data[at] | data[at + 1]) != 0; at += 2)
        if (k + 1 < sizeof(e->label))
            e->label[k++] = data[at + 1] == 0 && data[at] >= 32 && data[at] < 127 ? (char)data[at] : '?';
    for (at += 2; at + 4 <= (size_t)n && data[at] != 0x7F;) // the device path: its "hard drive" node has the partition
    {
        size_t len = data[at + 2] | data[at + 3] << 8;
        if (len < 4 || at + len > (size_t)n)
            break;
        if (data[at] == 4 && data[at + 1] == 1 && len >= 42 && data[at + 41] == 2)
            memcpy(e->partition, data + at + 24, 16);
        at += len;
    }
    return true;
}

static int efi_order(uint16_t *order, int max) // -> how many; 0 without one
{
    long n = efi_get("BootOrder", order, (size_t)max * 2);
    return n < 0 ? 0 : (int)(n / 2);
}

static bool efi_entry_delete(uint16_t number)
{
    uint16_t order[256];
    char name[16];
    int n = efi_order(order, 256), k = 0;
    for (int i = 0; i < n; i++)
        if (order[i] != number)
            order[k++] = order[i];
    snprintf(name, sizeof(name), "Boot%04X", number);
    return (k == n || efi_set("BootOrder", order, (size_t)k * 2)) && efi_set(name, NULL, 0);
}

static bool efi_entry_first(uint16_t number)
{
    uint16_t order[257] = { number }, old[256];
    int n = efi_order(old, 256), k = 1;
    for (int i = 0; i < n; i++)
        if (old[i] != number)
            order[k++] = old[i];
    return efi_set("BootOrder", order, (size_t)k * 2);
}

// a new entry, tried first, that starts `path` ("\\EFI\\vel\\vboot.efi") from a GPT partition (sectors: first and count).
// One with this label for this partition is replaced
static bool efi_entry_add(const char *label, const char *path, uint32_t part, uint64_t first, uint64_t count, const uint8_t guid[16])
{
    uint8_t data[1024] = { 1 }; // LOAD_OPTION_ACTIVE
    size_t at = 6;
    int number = -1;
    for (int i = 0; i < 256; i++) // shortcut: Boot0000 to Boot00FF; firmware counts up from 0
    {
        struct efi_entry e;
        errno = 0;
        if (efi_entry_read((uint16_t)i, &e))
        {
            if (strcmp(e.label, label) != 0 || memcmp(e.partition, guid, 16) != 0)
                continue;
            efi_entry_delete((uint16_t)i);
        }
        else if (errno == ENODEV || errno == EPERM)
            return false;
        else if (errno != ENOENT)
            continue; // something is there
        number = number < 0 ? i : number;
    }
    if (number < 0 || strlen(label) > 63 || strlen(path) > 255)
    {
        errno = ENOSPC;
        return false;
    }
    for (const char *s = label; ; s++, at += 2)
        if (data[at] = (uint8_t)*s, *s == '\0')
            break;
    at += 2;
    size_t start = at, len = 4 + 2 * (strlen(path) + 1);
    uint8_t disk[42] = { 4, 1, 42, 0 }; // "hard drive": the partition's number, place and GUID
    memcpy(disk + 4, &part, 4), memcpy(disk + 8, &first, 8), memcpy(disk + 16, &count, 8), memcpy(disk + 24, guid, 16);
    disk[40] = 2, disk[41] = 2; // GPT, named by its GUID
    memcpy(data + at, disk, 42), at += 42;
    data[at] = 4, data[at + 1] = 4, data[at + 2] = (uint8_t)len, data[at + 3] = (uint8_t)(len >> 8);
    for (size_t i = 0; path[i] != '\0'; i++)
        data[at + 4 + 2 * i] = (uint8_t)path[i];
    at += len;
    memcpy(data + at, (uint8_t[]){ 0x7F, 0xFF, 4, 0 }, 4), at += 4;
    data[4] = (uint8_t)(at - start), data[5] = (uint8_t)((at - start) >> 8);
    char name[16];
    snprintf(name, sizeof(name), "Boot%04X", number);
    return efi_set(name, data, at) && efi_entry_first((uint16_t)number);
}
