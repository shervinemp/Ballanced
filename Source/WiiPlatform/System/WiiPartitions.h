#ifndef BALLANCE_WII_PARTITIONS_H
#define BALLANCE_WII_PARTITIONS_H

#include <ogc/disc_io.h>

namespace wiisystem
{
    // Start sectors of the NTFS partitions on a disc: primary and logical MBR
    // partitions, GPT partitions (as Windows lays out larger drives), or a disc
    // formatted without a partition table. sectorSize is the disc's sector size
    // in bytes (512 or 4096). Returns how many were found, at most capacity.
    int FindNtfsPartitions(const DISC_INTERFACE *disc, u32 sectorSize, sec_t *starts, int capacity);
}

#endif // BALLANCE_WII_PARTITIONS_H
