// vboot (M36d): the boot stage that runs before Limine on UEFI machines, as \EFI\BOOT\BOOTX64.EFI.
//
// vupdate (M36a) leaves \boot\trying on the ESP while a new kernel is on trial. Only code that runs *before* the
// kernel can count a boot that never gets far enough to count itself, so vboot does it: each start adds one to the
// number in \boot\trying (written "N v\n", the "v" telling `vupdate boot` in init not to count it again), and when the
// third boot starts without `vupdate confirm` having removed the file, it puts \boot\kernel.old back over
// \boot\kernel (and version.old over version) and removes the marker. Then it starts Limine, which Makefile keeps as
// \EFI\vel\limine.efi.
//
// With Secure Boot (M36f) an update is a signed set of files, each in a folder of its own: \EFI\vel\current names the one to
// start (\EFI\vel\NAME\limine.efi, with its limine.conf and kernel) and \EFI\vel\previous the one before it, which the third
// unconfirmed boot goes back to. Without \EFI\vel\current there are no sets and the kernel is what is rolled back.
//
// shortcut: any error reading or writing the ESP is ignored: Limine starts regardless, so a bug here cannot stop the
// machine booting.
//
// Freestanding: the UEFI structures are declared here, only as far as used (the UEFI specification's layouts).
#include <stdint.h>

typedef uint64_t UINTN;
typedef UINTN EFI_STATUS;
typedef void *EFI_HANDLE;
typedef uint16_t CHAR16;

#define EFIAPI __attribute__((ms_abi))
#define EFI_FILE_MODE_READ   1ULL
#define EFI_FILE_MODE_WRITE  2ULL
#define EFI_FILE_MODE_CREATE 0x8000000000000000ULL

typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } EFI_GUID;

struct EFI_FILE;
typedef struct EFI_FILE EFI_FILE;
struct EFI_FILE
{
    uint64_t Revision;
    EFI_STATUS(EFIAPI *Open)(EFI_FILE *, EFI_FILE **, const CHAR16 *, uint64_t, uint64_t);
    EFI_STATUS(EFIAPI *Close)(EFI_FILE *);
    EFI_STATUS(EFIAPI *Delete)(EFI_FILE *);
    EFI_STATUS(EFIAPI *Read)(EFI_FILE *, UINTN *, void *);
    EFI_STATUS(EFIAPI *Write)(EFI_FILE *, UINTN *, const void *);
    EFI_STATUS(EFIAPI *GetPosition)(EFI_FILE *, uint64_t *);
    EFI_STATUS(EFIAPI *SetPosition)(EFI_FILE *, uint64_t);
    EFI_STATUS(EFIAPI *GetInfo)(EFI_FILE *, const EFI_GUID *, UINTN *, void *);
    EFI_STATUS(EFIAPI *SetInfo)(EFI_FILE *, const EFI_GUID *, UINTN, void *);
    EFI_STATUS(EFIAPI *Flush)(EFI_FILE *);
};

typedef struct { uint64_t Revision; EFI_STATUS(EFIAPI *OpenVolume)(void *, EFI_FILE **); } EFI_SIMPLE_FILE_SYSTEM;

typedef struct
{
    uint32_t Revision;
    EFI_HANDLE ParentHandle;
    void *SystemTable;
    EFI_HANDLE DeviceHandle;
} EFI_LOADED_IMAGE; // only up to DeviceHandle

typedef struct { uint8_t Type, SubType, Length[2]; } EFI_DEVICE_PATH;

typedef struct
{
    char hdr[24];
    void *RaiseTPL, *RestoreTPL;
    void *AllocatePages, *FreePages, *GetMemoryMap;
    EFI_STATUS(EFIAPI *AllocatePool)(int type, UINTN size, void **buffer);
    EFI_STATUS(EFIAPI *FreePool)(void *);
    void *CreateEvent, *SetTimer, *WaitForEvent, *SignalEvent, *CloseEvent, *CheckEvent;
    void *InstallProtocolInterface, *ReinstallProtocolInterface, *UninstallProtocolInterface;
    EFI_STATUS(EFIAPI *HandleProtocol)(EFI_HANDLE, const EFI_GUID *, void **);
    void *Reserved, *RegisterProtocolNotify, *LocateHandle, *LocateDevicePath, *InstallConfigurationTable;
    EFI_STATUS(EFIAPI *LoadImage)(uint8_t, EFI_HANDLE, EFI_DEVICE_PATH *, void *, UINTN, EFI_HANDLE *);
    EFI_STATUS(EFIAPI *StartImage)(EFI_HANDLE, UINTN *, CHAR16 **);
} EFI_BOOT_SERVICES;

typedef struct
{
    char hdr[24];
    CHAR16 *FirmwareVendor;
    uint32_t FirmwareRevision;
    EFI_HANDLE ConsoleInHandle;
    void *ConIn;
    EFI_HANDLE ConsoleOutHandle;
    void *ConOut;
    EFI_HANDLE StandardErrorHandle;
    void *StdErr;
    void *RuntimeServices;
    EFI_BOOT_SERVICES *BootServices;
} EFI_SYSTEM_TABLE;

static const EFI_GUID loaded_image_guid = { 0x5B1B31A1, 0x9562, 0x11d2, { 0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };
static const EFI_GUID file_system_guid = { 0x964E5B22, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };
static const EFI_GUID device_path_guid = { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };

static EFI_BOOT_SERVICES *bs;
static EFI_FILE *root;

// the compiler may call these even in freestanding code
void *memcpy(void *d, const void *s, UINTN n)
{
    uint8_t *dd = d;
    const uint8_t *ss = s;
    while (n--)
        *dd++ = *ss++;
    return d;
}

void *memset(void *d, int c, UINTN n)
{
    uint8_t *dd = d;
    while (n--)
        *dd++ = (uint8_t)c;
    return d;
}

static EFI_FILE *open_file(const CHAR16 *name, uint64_t mode)
{
    EFI_FILE *f = 0;
    return root->Open(root, &f, name, mode, 0) == 0 ? f : 0;
}

// reads a whole file into a pool buffer (NULL if it is missing or too big: a kernel is a few MiB)
static uint8_t *read_all(const CHAR16 *name, UINTN *size, UINTN cap)
{
    EFI_FILE *f = open_file(name, EFI_FILE_MODE_READ);
    if (!f)
        return 0;
    UINTN n = cap;
    uint8_t *buf = 0;
    if (bs->AllocatePool(2 /* EfiLoaderData */, cap, (void **)&buf) != 0)
    {
        f->Close(f);
        return 0;
    }
    if (f->Read(f, &n, buf) != 0 || n >= cap)
        buf = 0;
    f->Close(f);
    *size = n;
    return buf;
}

// replaces the file's content: delete, then write a new one
static int write_all(const CHAR16 *name, const void *data, UINTN size)
{
    EFI_FILE *old = open_file(name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE);
    if (old)
        old->Delete(old); // closes it
    EFI_FILE *f = open_file(name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE);
    if (!f)
        return -1;
    UINTN n = size;
    int ok = f->Write(f, &n, data) == 0 && n == size && f->Flush(f) == 0;
    f->Close(f);
    return ok ? 0 : -1;
}

static void remove_file(const CHAR16 *name)
{
    EFI_FILE *f = open_file(name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE);
    if (f)
        f->Delete(f);
}

// \boot\NAME.old over \boot\NAME; the .old file stays (the same kernel can be tried again after another update)
static void restore(const CHAR16 *old, const CHAR16 *name)
{
    UINTN size = 0;
    uint8_t *data = read_all(old, &size, 64 * 1024 * 1024);
    if (data)
    {
        write_all(name, data, size);
        bs->FreePool(data);
    }
}

static const CHAR16 current[] = L"\\EFI\\vel\\current", previous[] = L"\\EFI\\vel\\previous";

// the path of the Limine in the set that file names, or 0
static int set_path(const CHAR16 *file, CHAR16 *out)
{
    static const CHAR16 before[] = L"\\EFI\\vel\\", after[] = L"\\limine.efi";
    UINTN size = 0, n = 0, at = 0;
    uint8_t *name = read_all(file, &size, 64);
    for (; name && n < size && n < 32; n++)
        if (!((name[n] >= 'a' && name[n] <= 'z') || (name[n] >= '0' && name[n] <= '9') || name[n] == '-'))
            break;
    if (n == 0)
        return 0;
    for (const CHAR16 *c = before; *c; c++)
        out[at++] = *c;
    for (UINTN i = 0; i < n; i++)
        out[at++] = name[i];
    for (const CHAR16 *c = after; *c; c++)
        out[at++] = *c;
    out[at] = 0;
    return 1;
}

static void count_boot(void)
{
    static const CHAR16 trying[] = L"\\boot\\trying";
    UINTN size = 0;
    uint8_t *t = read_all(trying, &size, 64);
    if (!t || size == 0 || t[0] < '0' || t[0] > '9')
        return; // no trial (or a marker we do not understand)
    int attempts = t[0] - '0' + 1;
    if (attempts <= 2)
    {
        uint8_t text[5] = { (uint8_t)('0' + attempts), ' ', 'v', '\n', 0 };
        write_all(trying, text, 4);
        return;
    }
    CHAR16 path[64];
    if (set_path(current, path))
        restore(previous, current);
    else
        restore(L"\\boot\\kernel.old", L"\\boot\\kernel");
    restore(L"\\boot\\version.old", L"\\boot\\version");
    remove_file(trying);
    remove_file(L"\\boot\\version.old");
}

static EFI_STATUS start_limine(EFI_HANDLE image, EFI_HANDLE device, const CHAR16 *path)
{
    EFI_DEVICE_PATH *base = 0;
    EFI_STATUS s = bs->HandleProtocol(device, &device_path_guid, (void **)&base);
    if (s != 0)
        return s;
    UINTN base_len = 0;
    for (EFI_DEVICE_PATH *n = base; !(n->Type == 0x7f && n->SubType == 0xff); n = (EFI_DEVICE_PATH *)((uint8_t *)n + (n->Length[0] | n->Length[1] << 8)))
        base_len += n->Length[0] | n->Length[1] << 8;
    UINTN name_bytes = sizeof(CHAR16); // with the terminating zero
    for (const CHAR16 *c = path; *c; c++)
        name_bytes += sizeof(CHAR16);
    UINTN file_node = 4 + name_bytes;
    uint8_t *full = 0;
    s = bs->AllocatePool(2, base_len + file_node + 4, (void **)&full);
    if (s != 0)
        return s;
    memcpy(full, base, base_len);
    uint8_t *p = full + base_len;
    p[0] = 4; // media
    p[1] = 4; // file path
    p[2] = (uint8_t)file_node;
    p[3] = (uint8_t)(file_node >> 8);
    memcpy(p + 4, path, name_bytes);
    p += file_node;
    p[0] = 0x7f; // end of the device path
    p[1] = 0xff;
    p[2] = 4;
    p[3] = 0;
    EFI_HANDLE limine = 0;
    s = bs->LoadImage(0, image, (EFI_DEVICE_PATH *)full, 0, 0, &limine);
    if (s != 0)
        return s;
    return bs->StartImage(limine, 0, 0);
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    bs = st->BootServices;
    EFI_LOADED_IMAGE *li = 0;
    if (bs->HandleProtocol(image, &loaded_image_guid, (void **)&li) != 0)
        return 1;
    EFI_SIMPLE_FILE_SYSTEM *fs = 0;
    if (bs->HandleProtocol(li->DeviceHandle, &file_system_guid, (void **)&fs) == 0 && fs->OpenVolume(fs, &root) == 0)
    {
        CHAR16 path[64];
        count_boot();
        if (set_path(current, path))
            start_limine(image, li->DeviceHandle, path); // returns only if there is none, or the firmware refuses its signature
        if (set_path(previous, path))
            start_limine(image, li->DeviceHandle, path);
    }
    return start_limine(image, li->DeviceHandle, L"\\EFI\\vel\\limine.efi");
}
