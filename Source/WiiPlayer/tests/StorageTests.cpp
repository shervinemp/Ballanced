// Finding NTFS partitions on USB drives and SD cards: MBR primary and logical
// partitions, GPT (512-byte and 4 KB sectors), and a disc formatted whole.
// The discs are sparse images in memory behind a DISC_INTERFACE.

#include "TestFramework.h"

#include <map>
#include <string.h>
#include <vector>

#include "WiiPartitions.h"

namespace
{
    std::map<sec_t, std::vector<u8> > g_Sectors;
    u32 g_SectorSize = 512;

    u8 *Sector(sec_t lba)
    {
        std::vector<u8> &sector = g_Sectors[lba];
        sector.resize(g_SectorSize, 0);
        return &sector[0];
    }

    bool ReadSectors(sec_t sector, sec_t count, void *buffer)
    {
        for (sec_t i = 0; i < count; ++i)
        {
            u8 *out = (u8 *)buffer + i * g_SectorSize;
            std::map<sec_t, std::vector<u8> >::const_iterator it = g_Sectors.find(sector + i);
            if (it == g_Sectors.end())
                memset(out, 0, g_SectorSize);
            else
                memcpy(out, &it->second[0], g_SectorSize);
        }
        return true;
    }

    bool Yes() { return true; }
    bool WriteSectors(sec_t, sec_t, const void *) { return false; }

    const DISC_INTERFACE kDisc = {0, 0, Yes, Yes, ReadSectors, WriteSectors, Yes, Yes};

    void NewDisc(u32 sectorSize)
    {
        g_Sectors.clear();
        g_SectorSize = sectorSize;
    }

    void Le32(u8 *p, u32 value)
    {
        for (int i = 0; i < 4; ++i)
            p[i] = (u8)(value >> (8 * i));
    }

    void Le64(u8 *p, u64 value)
    {
        Le32(p, (u32)value);
        Le32(p + 4, (u32)(value >> 32));
    }

    void BootSector(sec_t lba, const char *oem)
    {
        u8 *sector = Sector(lba);
        memcpy(sector + 3, oem, 8);
        sector[510] = 0x55;
        sector[511] = 0xAA;
    }

    // An MBR or EBR entry: type and start sector.
    void Entry(sec_t table, int index, u8 type, u32 start)
    {
        u8 *sector = Sector(table);
        u8 *entry = sector + 446 + index * 16;
        entry[4] = type;
        Le32(entry + 8, start);
        Le32(entry + 12, 2048);
        sector[510] = 0x55;
        sector[511] = 0xAA;
    }

    // A GPT with its entries from sector 2; firsts[i] = 0 leaves entry i unused.
    void Gpt(const u64 *firsts, int count)
    {
        Entry(0, 0, 0xEE, 1);
        u8 *header = Sector(1);
        memcpy(header, "EFI PART", 8);
        Le64(header + 72, 2);
        Le32(header + 80, 128);
        Le32(header + 84, 128);
        const u32 perSector = g_SectorSize / 128;
        for (int i = 0; i < count; ++i)
        {
            if (!firsts[i])
                continue;
            u8 *entry = Sector(2 + i / perSector) + (i % perSector) * 128;
            entry[0] = 0xA2; // Basic data partition type, first byte
            Le64(entry + 32, firsts[i]);
        }
    }

    int Find(sec_t *starts, int capacity = 8)
    {
        return wiisystem::FindNtfsPartitions(&kDisc, g_SectorSize, starts, capacity);
    }
}

void RunStorageTests()
{
    wiitest::BeginSuite("Storage partitions");
    sec_t starts[8];

    NewDisc(512);
    WT_CHECK(Find(starts) == 0, "blank disc");

    // Formatted whole, as Windows does to some flash drives.
    BootSector(0, "NTFS    ");
    WT_CHECK(Find(starts) == 1 && starts[0] == 0, "NTFS without a partition table");

    // A FAT32 partition, then an NTFS one typed as FAT: the boot sector decides.
    NewDisc(512);
    Entry(0, 0, 0x0C, 2048);
    BootSector(2048, "MSDOS5.0");
    Entry(0, 1, 0x0C, 4096);
    BootSector(4096, "NTFS    ");
    int n = Find(starts);
    WT_CHECK(n == 1 && starts[0] == 4096, "MBR: %d found, first at %u", n, n ? (unsigned)starts[0] : 0);

    // Logical partitions in an extended partition: each relative to its EBR,
    // the link to the next EBR relative to the extended partition.
    NewDisc(512);
    Entry(0, 0, 0x0F, 8192);
    Entry(8192, 0, 0x07, 63);
    Entry(8192, 1, 0x05, 1000);
    BootSector(8192 + 63, "NTFS    ");
    Entry(9192, 0, 0x07, 63);
    BootSector(9192 + 63, "NTFS    ");
    n = Find(starts);
    WT_CHECK(n == 2 && starts[0] == 8255 && starts[1] == 9255, "logical: %d found", n);
    WT_CHECK(Find(starts, 1) == 1, "capacity not kept");
    // A chain that links back to itself ends.
    Entry(9192, 1, 0x05, 1000);
    n = Find(starts);
    WT_CHECK(n == 2, "looping chain: %d found", n);

    // GPT with 512-byte sectors: an NTFS and a FAT partition.
    NewDisc(512);
    const u64 gpt[] = {2048, 0, 100000};
    Gpt(gpt, 3);
    BootSector(2048, "NTFS    ");
    BootSector(100000, "MSDOS5.0");
    n = Find(starts);
    WT_CHECK(n == 1 && starts[0] == 2048, "GPT: %d found, first at %u", n, n ? (unsigned)starts[0] : 0);

    // GPT on a drive with 4 KB sectors: 32 entries to a sector.
    NewDisc(4096);
    u64 gpt4k[40] = {0};
    gpt4k[0] = 256;
    gpt4k[35] = 1000000;
    Gpt(gpt4k, 40);
    BootSector(256, "NTFS    ");
    BootSector(1000000, "NTFS    ");
    n = Find(starts);
    WT_CHECK(n == 2 && starts[0] == 256 && starts[1] == 1000000, "GPT, 4 KB sectors: %d found", n);

    g_Sectors.clear();
    wiitest::EndSuite();
}
