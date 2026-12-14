#!/usr/bin/env python3
# An empty exFAT filesystem (M45c) for make test, as mkfs.exfat makes one, for a build machine
# without exfatprogs: 512-byte sectors, 4 KiB clusters, one FAT, an allocation bitmap, an up-case
# table for ASCII and an empty root directory.
# usage: mkexfat.py <file> <size in MiB>
#        mkexfat.py check <file> <path> <expected contents>: the file VEL OS wrote reads back, every
#        entry set's checksum and name hash are right, the bitmap has every used cluster, the volume is clean
import struct
import sys

SECTOR, CLUSTER = 512, 4096
SPC = CLUSTER // SECTOR


def boot_checksum(sectors):
    c = 0
    for i, b in enumerate(b"".join(sectors)):
        if i in (106, 107, 112):  # VolumeFlags and PercentInUse change without a new checksum
            continue
        c = ((c >> 1) | ((c & 1) << 31)) + b & 0xFFFFFFFF
    return c


def main():
    path, mib = sys.argv[1], int(sys.argv[2])
    total = mib * 1024 * 1024 // SECTOR
    fat_offset = 128  # sectors: after both boot regions, aligned
    clusters = (total - fat_offset) // (SPC + 4 / SECTOR)  # each cluster costs SPC sectors and 4 FAT bytes
    fat_length = (int(clusters) * 4 + 8 + SECTOR - 1) // SECTOR
    heap = (fat_offset + fat_length + SPC - 1) // SPC * SPC
    clusters = (total - heap) // SPC

    upcase = b"".join(struct.pack("<H", ord(chr(i).upper()) if i < 128 else i) for i in range(128))
    up_sum = 0
    for b in upcase:
        up_sum = ((up_sum >> 1) | ((up_sum & 1) << 31)) + b & 0xFFFFFFFF
    bitmap_bytes = (clusters + 7) // 8
    bitmap_clusters = (bitmap_bytes + CLUSTER - 1) // CLUSTER
    bitmap_first, upcase_first = 2, 2 + bitmap_clusters
    root_first = upcase_first + 1
    used = root_first - 1  # clusters 2 .. root_first are in use

    boot = bytearray(SECTOR)
    boot[0:3] = b"\xEB\x76\x90"
    boot[3:11] = b"EXFAT   "
    struct.pack_into("<QQIIIIIIHHBBBBB", boot, 64, 0, total, fat_offset, fat_length, heap, clusters,
                     root_first, 0x56454C21, 0x0100, 0, 9, SPC.bit_length() - 1, 1, 0x80, 0)
    boot[510:512] = b"\x55\xAA"
    ext = bytearray(SECTOR)
    ext[508:512] = b"\x00\x00\x55\xAA"
    region = [bytes(boot)] + [bytes(ext)] * 8 + [bytes(SECTOR)] * 2
    region.append(struct.pack("<I", boot_checksum(region)) * (SECTOR // 4))

    fat = bytearray(fat_length * SECTOR)
    struct.pack_into("<II", fat, 0, 0xFFFFFFF8, 0xFFFFFFFF)
    for c in range(bitmap_first, bitmap_first + bitmap_clusters):
        struct.pack_into("<I", fat, c * 4, c + 1 if c + 1 < upcase_first else 0xFFFFFFFF)
    struct.pack_into("<I", fat, upcase_first * 4, 0xFFFFFFFF)
    struct.pack_into("<I", fat, root_first * 4, 0xFFFFFFFF)

    bitmap = bytearray(bitmap_clusters * CLUSTER)
    for c in range(used):
        bitmap[c // 8] |= 1 << (c % 8)

    root = bytearray(CLUSTER)
    struct.pack_into("<BB18xIQ", root, 0, 0x81, 0, bitmap_first, bitmap_bytes)
    struct.pack_into("<B3xI12xIQ", root, 32, 0x82, up_sum, upcase_first, len(upcase))

    with open(path, "wb") as f:
        f.truncate(total * SECTOR)
        for base in (0, 12):  # the boot region and its backup
            f.seek(base * SECTOR)
            f.write(b"".join(region))
        f.seek(fat_offset * SECTOR)
        f.write(fat)
        for first, data in ((bitmap_first, bitmap), (upcase_first, upcase), (root_first, root)):
            f.seek((heap + (first - 2) * SPC) * SECTOR)
            f.write(data)


def check(path, want_path, want):
    img = open(path, "rb").read()
    u32 = lambda o: struct.unpack_from("<I", img, o)[0]
    sector = 1 << img[108]
    cb = sector << img[109]
    fat, heap, clusters, root = u32(80) * sector, u32(88) * sector, u32(92), u32(96)
    problems = []
    if struct.unpack_from("<H", img, 106)[0] & 2:
        problems.append("the volume is marked dirty (not unmounted)")
    if boot_checksum([img[i * 512:(i + 1) * 512] for i in range(11)]) != u32(11 * 512):
        problems.append("bad boot region checksum")
    used = set()

    def chain(first, size, nochain):
        out, c = [], first
        for _ in range((size + cb - 1) // cb):
            if not 2 <= c < clusters + 2:
                problems.append("a chain leaves the disk")
                break
            out.append(c)
            c = c + 1 if nochain else u32(fat + c * 4)
        return out

    def data(cl, size):
        return b"".join(img[heap + (c - 2) * cb:heap + (c - 1) * cb] for c in cl)[:size]

    bitmap = None

    def walk(cl, prefix):
        nonlocal bitmap
        raw = data(cl, len(cl) * cb)
        found = {}
        i = 0
        while i < len(raw) // 32:
            e = raw[i * 32:(i + 1) * 32]
            if e[0] == 0:
                break
            if e[0] in (0x81, 0x82):  # the bitmap, the up-case table
                first, size = struct.unpack_from("<I", e, 20)[0], struct.unpack_from("<Q", e, 24)[0]
                used.update(chain(first, size, False))
                if e[0] == 0x81:
                    bitmap = data(chain(first, size, False), size)
            if e[0] != 0x85:
                i += 1
                continue
            n = 1 + e[1]
            st = raw[i * 32:(i + n) * 32]
            s16 = 0
            for k, b in enumerate(st):
                if k not in (2, 3):
                    s16 = ((s16 >> 1) | ((s16 & 1) << 15)) + b & 0xFFFF
            if s16 != struct.unpack_from("<H", st, 2)[0]:
                problems.append("bad entry set checksum at %s slot %d" % (prefix, i))
            flags, nlen, nhash = st[33], st[35], struct.unpack_from("<H", st, 36)[0]
            valid, first, size = struct.unpack_from("<Q", st, 40)[0], struct.unpack_from("<I", st, 52)[0], struct.unpack_from("<Q", st, 56)[0]
            name = "".join(st[64 + k * 32 + 2:64 + k * 32 + 32].decode("utf-16-le") for k in range(n - 2))[:nlen]
            h = 0
            for ch in name.upper().encode("utf-16-le"):
                h = ((h >> 1) | ((h & 1) << 15)) + ch & 0xFFFF
            if h != nhash:
                problems.append("bad name hash for " + prefix + name)
            cl2 = chain(first, size, flags & 2) if flags & 1 else []
            used.update(cl2)
            if struct.unpack_from("<H", st, 4)[0] & 0x10:
                walk(cl2, prefix + name + "/")
            else:
                found[prefix + name] = data(cl2, valid) + bytes(size - valid)
            i += n
        files.update(found)

    files = {}
    rc, c = [], root
    while 2 <= c < clusters + 2 and len(rc) < clusters:
        rc.append(c)
        c = u32(fat + c * 4)
    used.update(rc)
    walk(rc, "/")
    for c in used:
        if bitmap is None or not bitmap[(c - 2) // 8] & (1 << ((c - 2) % 8)):
            problems.append("cluster %d is used but free in the bitmap" % c)
            break
    if files.get(want_path) != want.encode():
        problems.append("%s reads %r" % (want_path, files.get(want_path)))
    for p in problems:
        print("mkexfat check: " + p)
    sys.exit(1 if problems else 0)


if sys.argv[1] == "check":
    check(sys.argv[2], sys.argv[3], sys.argv[4])
else:
    main()
