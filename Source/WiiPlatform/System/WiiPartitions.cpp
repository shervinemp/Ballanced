#include "WiiPartitions.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

namespace wiisystem
{
    namespace
    {
        const u32 kMaxSectorSize = 4096;
        const int kMaxLogicalPartitions = 64; // Ends a corrupt or looping EBR chain
        const u32 kMaxGptEntries = 128;

        enum
        {
            PARTITION_EMPTY = 0x00,
            PARTITION_EXTENDED_CHS = 0x05,
            PARTITION_EXTENDED_LBA = 0x0F,
            PARTITION_EXTENDED_LINUX = 0x85,
            PARTITION_GPT_PROTECTIVE = 0xEE,
        };

        u32 Le32(const u8 *p)
        {
            return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
        }

        u64 Le64(const u8 *p)
        {
            return (u64)Le32(p) | ((u64)Le32(p + 4) << 32);
        }

        bool IsExtended(u8 type)
        {
            return type == PARTITION_EXTENDED_CHS || type == PARTITION_EXTENDED_LBA ||
                   type == PARTITION_EXTENDED_LINUX;
        }

        struct Finder
        {
            const DISC_INTERFACE *Disc;
            u32 SectorSize;
            u8 *Buffer; // One sector; every read replaces it
            sec_t *Starts;
            int Capacity;
            int Count;

            bool Read(u64 sector)
            {
                // libogc addresses discs with 32-bit sector numbers.
                return sector <= 0xFFFFFFFFull && Disc->readSectors((sec_t)sector, 1, Buffer);
            }

            // Partition types are not trusted: a partition is NTFS when its boot
            // sector says so.
            void AddIfNtfs(u64 sector)
            {
                if (Count >= Capacity || sector == 0 || !Read(sector) || memcmp(Buffer + 3, "NTFS    ", 8) != 0)
                    return;
                for (int i = 0; i < Count; ++i)
                {
                    if (Starts[i] == (sec_t)sector)
                        return;
                }
                Starts[Count++] = (sec_t)sector;
            }

            void ScanGpt()
            {
                if (!Read(1) || memcmp(Buffer, "EFI PART", 8) != 0)
                    return;
                const u64 entriesSector = Le64(Buffer + 72);
                u32 entryCount = Le32(Buffer + 80);
                const u32 entrySize = Le32(Buffer + 84);
                if (entrySize < 128 || entrySize > SectorSize || SectorSize % entrySize != 0)
                    return;
                if (entryCount > kMaxGptEntries)
                    entryCount = kMaxGptEntries;

                // Gather the start sectors first: checking them reads over the buffer.
                static const u8 kUnused[16] = {0};
                const u32 perSector = SectorSize / entrySize;
                u64 firsts[kMaxGptEntries];
                u32 found = 0;
                for (u32 i = 0; i < entryCount; ++i)
                {
                    if (i % perSector == 0 && !Read(entriesSector + i / perSector))
                        break;
                    const u8 *entry = Buffer + (i % perSector) * entrySize;
                    if (memcmp(entry, kUnused, sizeof(kUnused)) != 0)
                        firsts[found++] = Le64(entry + 32);
                }
                for (u32 i = 0; i < found; ++i)
                    AddIfNtfs(firsts[i]);
            }

            // Logical partitions: each EBR holds one partition, relative to the
            // EBR, and a link to the next EBR, relative to the extended partition.
            void ScanExtended(u64 extendedStart)
            {
                u64 ebr = extendedStart;
                for (int i = 0; i < kMaxLogicalPartitions; ++i)
                {
                    if (!Read(ebr) || Buffer[510] != 0x55 || Buffer[511] != 0xAA)
                        return;
                    const u8 *logical = Buffer + 446;
                    const u8 *link = Buffer + 462;
                    const u64 partition = logical[4] != PARTITION_EMPTY ? ebr + Le32(logical + 8) : 0;
                    const u32 next = IsExtended(link[4]) ? Le32(link + 8) : 0;
                    AddIfNtfs(partition);
                    if (next == 0)
                        return;
                    ebr = extendedStart + next;
                }
            }
        };
    }

    int FindNtfsPartitions(const DISC_INTERFACE *disc, u32 sectorSize, sec_t *starts, int capacity)
    {
        if (!disc || !disc->readSectors || !starts || capacity <= 0 || sectorSize < 512 ||
            sectorSize > kMaxSectorSize || (sectorSize & (sectorSize - 1)) != 0)
            return 0;

        // USB transfers need 32-byte aligned buffers.
        u8 *buffer = (u8 *)memalign(32, kMaxSectorSize);
        if (!buffer)
            return 0;
        Finder finder = {disc, sectorSize, buffer, starts, capacity, 0};

        if (finder.Read(0))
        {
            if (memcmp(buffer + 3, "NTFS    ", 8) == 0)
            {
                // Formatted as a whole, without a partition table.
                starts[finder.Count++] = 0;
            }
            else if (buffer[510] == 0x55 && buffer[511] == 0xAA)
            {
                // The four primary entries; scanning them reads over the buffer.
                u8 table[64];
                memcpy(table, buffer + 446, sizeof(table));
                for (int i = 0; i < 4; ++i)
                {
                    const u8 *entry = table + i * 16;
                    const u32 start = Le32(entry + 8);
                    if (entry[4] == PARTITION_EMPTY)
                        continue;
                    if (entry[4] == PARTITION_GPT_PROTECTIVE)
                        finder.ScanGpt();
                    else if (IsExtended(entry[4]))
                        finder.ScanExtended(start);
                    else
                        finder.AddIfNtfs(start);
                }
            }
        }

        free(buffer);
        return finder.Count;
    }
}
