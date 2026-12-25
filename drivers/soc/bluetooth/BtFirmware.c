/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119 */
/* Sm8750Bluetooth level 4: read-only FAT reader over NativeUfs (`bluetooth_a` / `bluetooth_b`, plus optional
 * `modem_a` / `modem_b` for TB322FC WCN7861 `tmel_peach_20.elf`). */
#include "BtFirmware.h"
#include "FatVolume.h"
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <string.h>

extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

static const char *const kPartitions[] = {"bluetooth_a", "bluetooth_b"};
static const char *const kModemPartitions[] = {"modem_a", "modem_b"};
static const char *const kDirectory = "image";

struct partition {
    uint32_t lun;
    uint64_t first;
    uint64_t cached;
    uint8_t block[4096];
};

static struct partition *gPart;
static FatVolume *gVolume;
static const char *gPartitionName;

static struct partition *gModemPart;
static FatVolume *gModemVolume;
static const char *gModemPartitionName;

static int partitionRead(void *context, uint64_t offset, void *to, size_t length)
{
    struct partition *p = context;
    uint8_t *out = to;
    while (length) {
        const uint64_t lba = offset / 4096;
        const size_t within = (size_t)(offset % 4096);
        if (!within && length >= 4096) {
            const uint32_t n = length / 4096 > 256 ? 256 : (uint32_t)(length / 4096);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return EIO;
            out += (size_t)n * 4096;
            offset += (uint64_t)n * 4096;
            length -= (size_t)n * 4096;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) return EIO;
            p->cached = lba;
        }
        {
            const size_t take = 4096 - within < length ? 4096 - within : length;
            memcpy(out, p->block + within, take);
            out += take;
            offset += take;
            length -= take;
        }
    }
    return 0;
}

static int mount_candidate_list(const char *const *names, size_t count,
                                struct partition **partOut, FatVolume **volOut, const char **nameOut)
{
    struct partition *p = IOMallocType(struct partition);
    FatVolume *v = IOMallocType(FatVolume);
    int rc = Sm8750BtFwNoPartition;
    size_t i;
    if (!p || !v) {
        if (p) IOFreeType(p, struct partition);
        if (v) IOFreeType(v, FatVolume);
        return Sm8750BtFwNoMemory;
    }
    for (i = 0; i < count && rc; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(names[i], &p->lun, &p->first, &blocks)) {
            rc = Sm8750BtFwNotReady;
            continue;
        }
        p->cached = UINT64_MAX;
        const int fat = fat_mount_prefix(v, blocks * 4096, partitionRead, p);
        rc = fat == FatReadError ? Sm8750BtFwReadError : fat ? Sm8750BtFwNotFat : Sm8750BtFwOk;
        IOLog("Sm8750Bluetooth: bt-path3: firmware candidate %s (LUN %u, %llu blocks of 4 KiB): FAT status %d, result %d\n",
              names[i], p->lun, (unsigned long long)blocks, fat, rc);
        if (!rc) {
            *nameOut = names[i];
            IOLog("Sm8750Bluetooth: firmware partition %s (LUN %u, %llu blocks of 4 KiB)\n", names[i], p->lun,
                  (unsigned long long)blocks);
            IOLog("Sm8750Bluetooth: bt-path3: bounded FAT%u prefix: sector %u, cluster %u, reachable clusters %u\n",
                  v->fat32 ? 32 : 16, v->sector_bytes, v->cluster_bytes, v->clusters);
        }
    }
    if (rc) {
        IOFreeType(p, struct partition);
        IOFreeType(v, FatVolume);
        return rc;
    }
    *partOut = p;
    *volOut = v;
    return Sm8750BtFwOk;
}

int sm8750_bt_firmware_open(const char **partition)
{
    int rc;
    if (gVolume) {
        if (partition) *partition = gPartitionName;
        return Sm8750BtFwOk;
    }
    rc = mount_candidate_list(kPartitions, sizeof kPartitions / sizeof kPartitions[0],
                              &gPart, &gVolume, &gPartitionName);
    if (rc) return rc;
    if (!gModemVolume) {
        (void)mount_candidate_list(kModemPartitions, sizeof kModemPartitions / sizeof kModemPartitions[0],
                                   &gModemPart, &gModemVolume, &gModemPartitionName);
    }
    if (partition) *partition = gPartitionName;
    return Sm8750BtFwOk;
}

static int try_open_in(FatVolume *vol, const char *dir, const char *name, FatFile *file)
{
    char path[96];
    size_t n = 0, k;
    if (!vol || !dir || !name) return Sm8750BtFwNotFound;
    for (k = 0; dir[k] && n + 1 < sizeof path; ++k) path[n++] = dir[k];
    if (n + 1 >= sizeof path) return Sm8750BtFwNotFound;
    path[n++] = '/';
    for (k = 0; name[k] && n + 1 < sizeof path; ++k) path[n++] = name[k];
    path[n] = 0;
    if (fat_open(vol, path, file) || file->directory) return Sm8750BtFwNotFound;
    return Sm8750BtFwOk;
}

static int open_file(const char *name, FatVolume **volOut, FatFile *file)
{
    if (!gVolume || !name) return Sm8750BtFwNoPartition;
    if (try_open_in(gVolume, kDirectory, name, file) == Sm8750BtFwOk) {
        *volOut = gVolume;
        return Sm8750BtFwOk;
    }
    if (gModemVolume) {
        if (try_open_in(gModemVolume, kDirectory, name, file) == Sm8750BtFwOk ||
            try_open_in(gModemVolume, "image/peach", name, file) == Sm8750BtFwOk) {
            *volOut = gModemVolume;
            return Sm8750BtFwOk;
        }
    }
    return Sm8750BtFwNotFound;
}

int sm8750_bt_firmware_stat(const char *name, uint32_t *bytes)
{
    FatVolume *vol = NULL;
    FatFile file;
    int rc = open_file(name, &vol, &file);
    if (rc) return rc;
    if (bytes) *bytes = file.size;
    return Sm8750BtFwOk;
}

int sm8750_bt_firmware_read(const char *name, uint64_t offset, void *to, size_t length)
{
    FatVolume *vol = NULL;
    FatFile file;
    int rc;
    if (!to) return Sm8750BtFwNoPartition;
    rc = open_file(name, &vol, &file);
    if (rc) return rc;
    if (offset > file.size || length > file.size - offset) return Sm8750BtFwRange;
    return fat_read(vol, &file, offset, to, length) ? Sm8750BtFwReadError : Sm8750BtFwOk;
}

void sm8750_bt_firmware_close(void)
{
    if (gModemVolume) IOFreeType(gModemVolume, FatVolume);
    if (gModemPart) IOFreeType(gModemPart, struct partition);
    gModemVolume = NULL;
    gModemPart = NULL;
    gModemPartitionName = NULL;
    if (gVolume) IOFreeType(gVolume, FatVolume);
    if (gPart) IOFreeType(gPart, struct partition);
    gVolume = NULL;
    gPart = NULL;
    gPartitionName = NULL;
}
