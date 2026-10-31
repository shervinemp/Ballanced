#include "WiiSystem.h"

#include "WiiPartitions.h"

#include <fat.h>
#include <ogc/usbstorage.h>
#include <wiiuse/wpad.h>
#if defined(BALLANCE_WII_NTFS)
#include <ntfs.h>
#include <sdcard/wiisd_io.h>
#endif

#include <errno.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(BALLANCE_WII_NTFS)
// libntfs's logging API is not exposed through its public header.
typedef int (NtfsLogHandler)(const char *function, const char *file, int line,
                             unsigned int level, void *data, const char *format,
                             va_list arguments);
extern "C" void ntfsInit(void);
extern "C" void ntfs_log_set_handler(NtfsLogHandler *handler);
extern "C" unsigned int ntfs_log_set_levels(unsigned int levels);
extern "C" unsigned int ntfs_log_get_levels(void);
extern "C" int ntfs_log_redirect(const char *function, const char *file, int line,
                                 unsigned int level, void *data, const char *format, ...);

#define NTFS_LOG_QUIET    (1u << 2)
#define NTFS_LOG_INFO     (1u << 3)
#define NTFS_LOG_VERBOSE  (1u << 4)
#define NTFS_LOG_PROGRESS (1u << 5)
#define NTFS_LOG_WARNING  (1u << 6)
#define NTFS_LOG_ERROR    (1u << 7)
#define NTFS_LOG_PERROR   (1u << 8)
#define NTFS_LOG_CRITICAL (1u << 9)
#endif

namespace wiisystem
{
    namespace
    {
        // The game renders a 640x480 picture everywhere; PAL 50 Hz modes stretch
        // it vertically when the frame buffer is copied out.
        const int kRenderWidth = 640;
        const int kRenderHeight = 480;

        GXRModeObj *g_VideoMode = NULL;
        bool g_Widescreen = false;
        bool g_StorageMounted = false;
        char g_GamePath[256] = "";
        char g_StorageReport[512] = "";
#if defined(BALLANCE_WII_NTFS)
        char g_NtfsLog[768] = "";
#endif
        volatile QuitAction g_QuitRequest = QUIT_NONE;
        bool g_HomeMenuRequested = false;
        bool g_TiltControls = true;
        // 1.0 is the value WiiTilt was tuned for; a little less makes the ball
        // controllable without holding the remote near a strained angle.
        float g_TiltSensitivity = 0.7f;
        bool g_DisplayLists = true;
        bool g_VertexArrays = true;
        bool g_Lighting = true;
        bool g_Textures = true;
        bool g_Fog = true;
        bool g_AlphaTest = true;
        bool g_Cull = true;
        bool g_DepthTest = true;
        bool g_DiagnosticOverlay = false;
        int g_DiagnosticMode = 0;
        int g_DiagnosticHold = 0;
        wiisystem::TraceCallback g_TraceCallback = NULL;

        // Where MEM2 started before the heap reached it: libogc's sbrk moves the
        // heap from MEM1 to MEM2 once MEM1 is used up, and never moves back.
        void *g_Arena2Start = NULL;

        u64 g_GpuWait = 0;
        u64 g_VsyncWait = 0;

        const int kMaxOverlayItems = 64;
        OverlayItem g_Overlay[OVERLAY_LAYER_COUNT][kMaxOverlayItems];
        int g_OverlayCount[OVERLAY_LAYER_COUNT];

        bool g_PointerVisible = false;
        float g_PointerX = 0.0f;
        float g_PointerY = 0.0f;
        float g_PointerAngle = 0.0f;

        // Button callbacks run in interrupt context: only record the request.
        void OnPowerButton()
        {
            g_QuitRequest = QUIT_POWER_OFF;
        }

        void OnResetButton(u32 irq, void *ctx)
        {
            (void)irq;
            (void)ctx;
            if (g_QuitRequest == QUIT_NONE)
                g_QuitRequest = QUIT_TO_LOADER;
        }

        void OnWiimotePowerButton(s32 channel)
        {
            (void)channel;
            g_QuitRequest = QUIT_POWER_OFF;
        }

        bool FileExists(const char *path)
        {
            struct stat st;
            return stat(path, &st) == 0 && S_ISREG(st.st_mode);
        }

        bool IsGameFolder(const char *folder)
        {
            char path[300];
            snprintf(path, sizeof(path), "%sbase.cmo", folder);
            return FileExists(path);
        }

        bool UseGameFolder(const char *folder)
        {
            if (!folder || !*folder || strlen(folder) + 1 >= sizeof(g_GamePath))
                return false;

            char candidate[sizeof(g_GamePath)];
            strcpy(candidate, folder);
            const size_t length = strlen(candidate);
            if (candidate[length - 1] != '/')
                strcat(candidate, "/");

            if (!IsGameFolder(candidate))
                return false;
            strcpy(g_GamePath, candidate);
            return true;
        }

        // NTFS partitions mounted as "ntfs0:", "ntfs1:", ...
        const int kMaxNtfsVolumes = 8;
        char g_NtfsVolumes[kMaxNtfsVolumes][8];
        int g_NtfsVolumeCount = 0;
        int g_LastNtfsError = 0;
        char g_NtfsFailure[192] = "";

#if defined(BALLANCE_WII_NTFS)
        void Report(const char *text)
        {
            const size_t length = strlen(g_StorageReport);
            snprintf(g_StorageReport + length, sizeof(g_StorageReport) - length, "%s%s", length ? "; " : "", text);
        }

        void AddNtfsLog(const char *text)
        {
            const size_t length = strlen(g_NtfsLog);
            snprintf(g_NtfsLog + length, sizeof(g_NtfsLog) - length, "%s%s", length ? " | " : "", text);
        }

        unsigned int ReadLe16(const u8 *p)
        {
            return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
        }

        unsigned int ReadLe32(const u8 *p)
        {
            return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
                   ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
        }

        unsigned long long ReadLe64(const u8 *p)
        {
            unsigned long long value = 0;
            for (int i = 7; i >= 0; --i)
                value = (value << 8) | p[i];
            return value;
        }

        // Record the NTFS geometry before the mount.  If libntfs cannot even
        // identify the volume, this separates a bad boot sector from a driver
        // or cache failure.
        void LogBootSector(const DISC_INTERFACE *disc, sec_t start)
        {
            // The interface may report 4 KiB logical sectors, so size the
            // buffer for the largest sector the partition finder accepts.
            const u32 bufferSize = 4096;
            u8 *buffer = (u8 *)memalign(32, bufferSize);
            if (!buffer)
            {
                AddNtfsLog("boot sector: out of memory");
                return;
            }
            if (!disc->readSectors(start, 1, buffer))
            {
                AddNtfsLog("boot sector: read failed");
                free(buffer);
                return;
            }
            char line[192];
            snprintf(line, sizeof(line),
                     "boot sector %.8s: %u bytes/sector, %u sectors/cluster, %llu sectors, MFT LCN %llu",
                     buffer + 3, ReadLe16(buffer + 11), (unsigned int)buffer[13],
                     ReadLe64(buffer + 40), ReadLe64(buffer + 48));
            AddNtfsLog(line);
            free(buffer);

            // Compare the boot sector's idea of the volume size with the MBR
            // partition length.  ntfs-3g validates the last sector of the
            // volume, so a stale/oversized boot-sector count fails the mount
            // even though Windows, which trusts the partition table, is happy.
            u8 *mbr = (u8 *)memalign(32, bufferSize);
            if (mbr)
            {
                if (disc->readSectors(0, 1, mbr) && mbr[510] == 0x55 && mbr[511] == 0xAA)
                {
                    for (int i = 0; i < 4; ++i)
                    {
                        const u8 *entry = mbr + 446 + i * 16;
                        if (!entry[4] || ReadLe32(entry + 8) != (unsigned int)start)
                            continue;
                        snprintf(line, sizeof(line),
                                 "MBR entry %d: type 0x%02x, start %u, length %u",
                                 i, entry[4], ReadLe32(entry + 8), ReadLe32(entry + 12));
                        AddNtfsLog(line);
                        break;
                    }
                }
                else
                {
                    AddNtfsLog("MBR: read failed or signature missing");
                }
                free(mbr);
            }
        }

        int CaptureNtfsLog(const char *function, const char *file, int line,
                           unsigned int level, void *data, const char *format, va_list arguments)
        {
            (void)file;
            (void)line;
            (void)data;
            char message[256];
            vsnprintf(message, sizeof(message), format, arguments);
            size_t length = strlen(message);
            while (length > 0 && (message[length - 1] == '\n' || message[length - 1] == '\r'))
                message[--length] = '\0';
            const char *kind = (level & NTFS_LOG_CRITICAL) ? "critical" :
                               (level & NTFS_LOG_ERROR) ? "error" :
                               (level & NTFS_LOG_PERROR) ? "perror" :
                               (level & NTFS_LOG_WARNING) ? "warning" : "info";
            char entry[320];
            snprintf(entry, sizeof(entry), "%s(%s): %s", kind, function ? function : "ntfs", message);
            AddNtfsLog(entry);
            return 1;
        }

        const char *NtfsErrorText(int error)
        {
            switch (error)
            {
            case EHIBERNATED: return "Windows hibernated it";
            case EDIRTY: return "it was not safely removed";
            case EINVALPART: return "the partition is corrupt";
            case EPERM:
            case EACCES: return "access was denied";
            case ENOMEM: return "there was not enough memory";
            case EBUSY: return "the drive is busy";
            case EADDRINUSE: return "the mount name is already in use";
            case EADDRNOTAVAIL: return "no mount slot is free";
            case EIO: return "the drive could not be read";
            case EINVAL: return "the boot sector is invalid";
            case ENOENT: return "the volume was not found";
            case ENODEV: return "the drive is not present";
            case EBADF: return "the drive handle is invalid";
            case EROFS: return "the drive is read-only";
            case EOPNOTSUPP: return "the operation is not supported";
            default: return "the error is unknown";
            }
        }
#endif

        bool MountNtfs(const DISC_INTERFACE *disc, u32 sectorSize, const char *where)
        {
#if defined(BALLANCE_WII_NTFS)
            g_LastNtfsError = 0;
            g_NtfsFailure[0] = '\0';

            // ntfsInit installs the default log sink; take it over afterwards so
            // ntfsMount's own ntfsInit call keeps this handler.  The Wii port
            // leaves errno at zero on several mount failures, so its log is the
            // only place the real reason appears.
            static bool loggingReady = false;
            if (!loggingReady)
            {
                ntfsInit();
                ntfs_log_set_handler(CaptureNtfsLog);
                ntfs_log_set_levels(NTFS_LOG_WARNING | NTFS_LOG_ERROR | NTFS_LOG_PERROR | NTFS_LOG_CRITICAL);
                // Prove the handler is wired up before the mount: if this line
                // does not reach the error screen or Player.log, the problem is
                // the logging channel, not libntfs.
                ntfs_log_redirect("selftest", __FILE__, __LINE__, NTFS_LOG_ERROR, NULL,
                                  "log handler online (levels=0x%08x)", ntfs_log_get_levels());
                loggingReady = true;
            }

            sec_t starts[kMaxNtfsVolumes];
            const int found = FindNtfsPartitions(disc, sectorSize, starts, kMaxNtfsVolumes - g_NtfsVolumeCount);
            if (found == 0)
                return false;

            static bool bootInfoLogged = false;
            for (int i = 0; i < found; ++i)
            {
                char name[8];
                snprintf(name, sizeof(name), "ntfs%d", g_NtfsVolumeCount);

                if (!bootInfoLogged)
                {
                    LogBootSector(disc, starts[i]);
                    bootInfoLogged = true;
                }

                // Mount read-only, like the reVC Wii port: the game only reads
                // its data, a read-only mount accepts dirty and hibernated
                // volumes, and no recovery writes reach a volume Windows still
                // owns.  IGNORE_CASE matches the game's Windows-style names.
                const u32 flags = NTFS_FORCE | NTFS_READ_ONLY | NTFS_IGNORE_CASE;
                ntfsUnmount(name, true); // drop a half-mounted device from a retry
                // Keep the cache small (4 pages x 32 sectors = 64 KiB).  The
                // default 512 KiB is a lot of contiguous memory for this port,
                // and a 32-sector page starts on this volume's partition
                // boundary instead of at the MBR.
                const bool mounted = ntfsMount(name, disc, starts[i], 4, 32, flags);
                char line[192];
                if (!mounted)
                {
                    const int error = errno;
                    g_LastNtfsError = error;
                    snprintf(g_NtfsFailure, sizeof(g_NtfsFailure),
                             "NTFS on %s, sector %u, could not be mounted (errno %d: %s)",
                             where, (unsigned)starts[i], error, NtfsErrorText(error));
                    continue;
                }

                g_NtfsFailure[0] = '\0';
                g_LastNtfsError = 0;
                snprintf(g_NtfsVolumes[g_NtfsVolumeCount], sizeof(g_NtfsVolumes[0]), "%s", name);
                snprintf(line, sizeof(line), "%s: NTFS on %s, read-only", name, where);
                Report(line);
                ++g_NtfsVolumeCount;
                g_StorageMounted = true;
                return true;
            }
            return false;
#else
            (void)disc;
            (void)sectorSize;
            (void)where;
            return false;
#endif
        }

        bool MountUsbNtfs()
        {
#if defined(BALLANCE_WII_NTFS)
            // USB mass storage registers a beat behind the SD, especially after
            // a launch straight out of the Homebrew Channel.  Retry tightly so a
            // slow stick does not look like a mount failure.
            for (int attempt = 0; attempt < 50; ++attempt)
            {
                if (attempt > 0)
                    usleep(100000);
                if (!__io_usbstorage.isInserted())
                    continue;
                if (MountNtfs(&__io_usbstorage,
                              __io_usbstorage_sector_size ? __io_usbstorage_sector_size : 512,
                              "the USB drive"))
                    return true;

                const int error = g_LastNtfsError;
                const bool transient = error == EIO || error == ENODEV ||
                                       error == EBUSY || error == EAGAIN ||
                                       error == ETIMEDOUT;
                // A corrupt boot sector, a bad mount name, or an out-of-memory
                // failure will not fix itself; stop so the first real error is
                // the one on screen instead of a later retry's secondary error.
                if (!transient && (error != 0 || g_NtfsFailure[0]))
                    break;
            }
            if (g_NtfsFailure[0])
                Report(g_NtfsFailure);
#endif
            return false;
        }

        void UnmountNtfs()
        {
#if defined(BALLANCE_WII_NTFS)
            for (int i = 0; i < g_NtfsVolumeCount; ++i)
                ntfsUnmount(g_NtfsVolumes[i], true);
            g_NtfsVolumeCount = 0;
#endif
        }

        bool LocateGameFolder(int argc, char **argv)
        {
            // The Homebrew Channel passes the DOL path, e.g. "sd:/apps/ballance/boot.dol".
            if (argc > 0 && argv && argv[0])
            {
                char folder[sizeof(g_GamePath)];
                strncpy(folder, argv[0], sizeof(folder) - 1);
                folder[sizeof(folder) - 1] = '\0';
                char *slash = strrchr(folder, '/');
                if (slash)
                {
                    slash[1] = '\0';
                    if (UseGameFolder(folder))
                        return true;
                }
            }

            static const char *const kCandidates[] = {
                "sd:/apps/ballance/",
                "usb:/apps/ballance/",
                "sd:/ballance/",
                "usb:/ballance/",
            };
            for (size_t i = 0; i < sizeof(kCandidates) / sizeof(kCandidates[0]); ++i)
            {
                if (UseGameFolder(kCandidates[i]))
                    return true;
            }
            // The Homebrew Channel only starts programs from FAT, so boot.dol
            // can be on the SD card while the game is on an NTFS drive.
            for (int i = 0; i < g_NtfsVolumeCount; ++i)
            {
                static const char *const kFolders[] = {"apps/ballance/", "ballance/"};
                for (size_t j = 0; j < sizeof(kFolders) / sizeof(kFolders[0]); ++j)
                {
                    char candidate[sizeof(g_GamePath)];
                    snprintf(candidate, sizeof(candidate), "%s:/%s", g_NtfsVolumes[i], kFolders[j]);
                    if (UseGameFolder(candidate))
                        return true;
                }
            }

            // Nothing found: keep the default so error messages name a real place.
            strcpy(g_GamePath, "sd:/apps/ballance/");
            return false;
        }

        void ScanControllers()
        {
            WPAD_ScanPads();
            PAD_ScanPads();
        }

        bool AnyButtonPressed()
        {
            for (int chan = 0; chan < 4; ++chan)
            {
                if (WPAD_ButtonsDown(chan) || PAD_ButtonsDown(chan))
                    return true;
            }
            return false;
        }
    }

    bool Init(int argc, char **argv)
    {
        g_Arena2Start = SYS_GetArena2Lo();
        VIDEO_Init();
        WPAD_Init();
        PAD_Init();
        // Log output goes to the OSReport UART: Dolphin shows it in its log
        // window, and on a console the write is ignored.
        SYS_STDIO_Report(true);

        SYS_SetPowerCallback(OnPowerButton);
        SYS_SetResetCallback(OnResetButton);
        WPAD_SetPowerButtonCallback(OnWiimotePowerButton);

        g_VideoMode = VIDEO_GetPreferredMode(NULL);
        g_Widescreen = CONF_GetAspectRatio() == CONF_ASPECT_16_9;
        if (g_Widescreen)
        {
            // Fill the width of a 16:9 set; the render engine widens its view to
            // match (VxWiiSetPixelAspect).
            g_VideoMode->viWidth = 678;
            g_VideoMode->viXOrigin = (VI_MAX_WIDTH_NTSC - 678) / 2;
        }

        // FAT partitions mount as "sd:" and "usb:", NTFS ones as "ntfs0:" and on.
        g_StorageMounted = fatInitDefault();
#if defined(BALLANCE_WII_NTFS)
        // An NTFS SD card is unusual, but mounting it here costs nothing and
        // keeps the same storage rules on both slots.
        MountNtfs(&__io_wiisd, 512, "the SD card");
#endif
        // The DOL can be on the SD card while the data is on a USB stick, in
        // either FAT or NTFS. fatInitDefault already tried the FAT side; retry
        // the USB slot and fall back to NTFS, which libfat cannot read.
        if (!LocateGameFolder(argc, argv))
        {
            if (fatMountSimple("usb", &__io_usbstorage))
                g_StorageMounted = true;
            MountUsbNtfs();
            LocateGameFolder(argc, argv);
        }
        if (g_StorageMounted)
        {
            // chdir also makes the game folder the default device, so the
            // game's relative Database.tdb opens resolve beside the data.  A
            // trailing slash is legal but some path walkers dislike it, so try
            // the plain folder as a fallback.
            if (chdir(g_GamePath) != 0)
            {
                char folder[sizeof(g_GamePath)];
                strcpy(folder, g_GamePath);
                size_t length = strlen(folder);
                while (length > 1 && folder[length - 1] == '/')
                    folder[--length] = '\0';
                if (chdir(folder) != 0)
                {
#if defined(BALLANCE_WII_NTFS)
                    char line[128];
                    snprintf(line, sizeof(line), "could not chdir to the game folder (errno %d)", errno);
                    AddNtfsLog(line);
#endif
                }
            }
        }
        return g_StorageMounted;
    }

    GXRModeObj *GetVideoMode()
    {
        return g_VideoMode;
    }

    int GetRenderWidth()
    {
        return kRenderWidth;
    }

    int GetRenderHeight()
    {
        return kRenderHeight;
    }

    bool IsWidescreen()
    {
        return g_Widescreen;
    }

    const char *GetGamePath()
    {
        return g_GamePath;
    }

    QuitAction GetQuitRequest()
    {
        return g_QuitRequest;
    }

    void RequestQuit(QuitAction action)
    {
        // A power-off request always wins.
        if (g_QuitRequest != QUIT_POWER_OFF)
            g_QuitRequest = action;
    }

    void Exit()
    {
        const QuitAction action = g_QuitRequest;

        // Go to black rather than leave the last frame up while the loader starts.
        VIDEO_SetBlack(TRUE);
        VIDEO_Flush();
        VIDEO_WaitVSync();

        // Flush pending writes (saved scores, settings, logs) before leaving.
        fflush(NULL);
        if (g_StorageMounted)
        {
            fatUnmount("sd:");
            fatUnmount("usb:");
            UnmountNtfs();
        }
        WPAD_Shutdown();

        switch (action)
        {
        case QUIT_POWER_OFF:
            SYS_ResetSystem(SYS_POWEROFF, 0, 0);
            break;
        case QUIT_TO_MENU:
            SYS_ResetSystem(SYS_RETURNTOMENU, 0, 0);
            break;
        default:
            break;
        }
        // Returns to the loader (the Homebrew Channel) when one is present.
        exit(0);
    }

    void RequestHomeMenu()
    {
        g_HomeMenuRequested = true;
    }

    bool ConsumeHomeMenuRequest()
    {
        const bool requested = g_HomeMenuRequested;
        g_HomeMenuRequested = false;
        return requested;
    }

    const char *GetStorageReport()
    {
        return g_StorageReport;
    }

    const char *GetNtfsLog()
    {
#if defined(BALLANCE_WII_NTFS)
        return g_NtfsLog;
#else
        return "";
#endif
    }

    bool GetTiltControls()
    {
        return g_TiltControls;
    }

    void SetTiltControls(bool enabled)
    {
        g_TiltControls = enabled;
    }

    float GetTiltSensitivity()
    {
        return g_TiltSensitivity;
    }

    bool GetDisplayLists()
    {
        return g_DisplayLists;
    }

    void SetDisplayLists(bool enabled)
    {
        g_DisplayLists = enabled;
    }

    bool GetVertexArrays()
    {
        return g_VertexArrays;
    }

    void SetVertexArrays(bool enabled)
    {
        g_VertexArrays = enabled;
    }

    bool GetLighting()
    {
        return g_Lighting;
    }

    void SetLighting(bool enabled)
    {
        g_Lighting = enabled;
    }

    bool GetTextures()
    {
        return g_Textures;
    }

    void SetTextures(bool enabled)
    {
        g_Textures = enabled;
    }

    bool GetFog()
    {
        return g_Fog;
    }

    void SetFog(bool enabled)
    {
        g_Fog = enabled;
    }

    bool GetAlphaTest()
    {
        return g_AlphaTest;
    }

    void SetAlphaTest(bool enabled)
    {
        g_AlphaTest = enabled;
    }

    bool GetCull()
    {
        return g_Cull;
    }

    void SetCull(bool enabled)
    {
        g_Cull = enabled;
    }

    bool GetDepthTest()
    {
        return g_DepthTest;
    }

    void SetDepthTest(bool enabled)
    {
        g_DepthTest = enabled;
    }

    bool GetDiagnosticOverlay()
    {
        return g_DiagnosticOverlay;
    }

    void SetDiagnosticOverlay(bool enabled)
    {
        g_DiagnosticOverlay = enabled;
    }

    int GetDiagnosticMode()
    {
        return g_DiagnosticMode;
    }

    void SetDiagnosticMode(int mode)
    {
        if (mode < 0)
            mode = 0;
        if (mode > 8)
            mode = 8;
        g_DiagnosticMode = mode;

        // 0: all on. 1: vertex arrays off. 2: textures off. 3: lighting off.
        // 4: fog off. 5: alpha test off. 6: culling off. 7: depth test off.
        // 8: all off.
        g_DisplayLists = mode != 8;
        g_VertexArrays = mode != 1 && mode != 8;
        g_Textures = mode != 2 && mode != 8;
        g_Lighting = mode != 3 && mode != 8;
        g_Fog = mode != 4 && mode != 8;
        g_AlphaTest = mode != 5 && mode != 8;
        g_Cull = mode != 6 && mode != 8;
        g_DepthTest = mode != 7 && mode != 8;

        Trace("diagnostic mode %d: arrays %d textures %d lighting %d fog %d alpha %d cull %d depth %d",
              mode, g_VertexArrays ? 1 : 0, g_Textures ? 1 : 0, g_Lighting ? 1 : 0, g_Fog ? 1 : 0,
              g_AlphaTest ? 1 : 0, g_Cull ? 1 : 0, g_DepthTest ? 1 : 0);
    }

    void PollDiagnosticMode()
    {
        const bool wiiDown =
            (WPAD_ButtonsHeld(0) & (WPAD_BUTTON_MINUS | WPAD_CLASSIC_BUTTON_MINUS)) != 0;
        const bool gamecubeDown = (PAD_ButtonsHeld(0) & PAD_TRIGGER_Z) != 0;
        if (!wiiDown && !gamecubeDown)
        {
            g_DiagnosticHold = 0;
            return;
        }
        if (++g_DiagnosticHold >= 60)
        {
            g_DiagnosticHold = -600; // do not repeat while the button stays down
            SetDiagnosticMode((g_DiagnosticMode + 1) % 9);
        }
    }

    void SetTiltSensitivity(float sensitivity)
    {
        if (sensitivity < 0.1f)
            sensitivity = 0.1f;
        else if (sensitivity > 2.0f)
            sensitivity = 2.0f;
        g_TiltSensitivity = sensitivity;
    }

    void SetTraceCallback(TraceCallback callback)
    {
        g_TraceCallback = callback;
    }

    void Trace(const char *format, ...)
    {
        if (!g_TraceCallback || !format)
            return;
        char message[1024];
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(message, sizeof(message), format, arguments);
        va_end(arguments);
        g_TraceCallback(message);
    }

    // ------------------------------------------------------------------
    // HOME menu

    namespace
    {
        enum HomeButton
        {
            HOME_CLOSE,
            HOME_LOADER,
            HOME_WII_MENU,
            HOME_YES,
            HOME_NO,
            HOME_BUTTON_COUNT
        };

        enum HomeState
        {
            HOME_CLOSED,
            HOME_MAIN,
            HOME_CONFIRM,
            HOME_LEAVING // Closed; waits for the buttons to be let go
        };

        struct HomeMenu
        {
            HomeState State;
            int Focus;
            QuitAction Pending;
            int LeavingFrames;
        };

        HomeMenu g_Home = {HOME_CLOSED, HOME_LOADER, QUIT_NONE, 0};

        const u32 kDim = 0x000000A0;
        const u32 kBar = 0x2A2E36F0;
        const u32 kBarText = 0xFFFFFFFF;
        const u32 kButtonFill = 0xF4F6F8FF;
        const u32 kButtonBorder = 0xA8B0BCFF;
        const u32 kButtonText = 0x283038FF;
        const u32 kFocusFill = 0xD6F1FCFF;
        const u32 kFocusBorder = 0x2FB4E8FF;
        const u32 kDialogFill = 0xEEF1F4F8;
        const u32 kBatteryFull = 0x6CC24AFF;
        const u32 kBatteryEmpty = 0x50555EFF;
        const u32 kAbsent = 0x60656EFF;

        struct Box
        {
            float X0, Y0, X1, Y1;
        };

        Box HomeButtonBox(int button)
        {
            static const Box kBoxes[HOME_BUTTON_COUNT] = {
                {520.0f, 12.0f, 628.0f, 52.0f},   // Close
                {36.0f, 196.0f, 308.0f, 268.0f},  // Homebrew Channel
                {332.0f, 196.0f, 604.0f, 268.0f}, // Wii Menu
                {150.0f, 262.0f, 310.0f, 310.0f}, // Yes
                {330.0f, 262.0f, 490.0f, 310.0f}, // No
            };
            return kBoxes[button];
        }

        bool HomeButtonActive(int button)
        {
            if (g_Home.State == HOME_CONFIRM)
                return button == HOME_YES || button == HOME_NO;
            return button == HOME_CLOSE || button == HOME_LOADER || button == HOME_WII_MENU;
        }

        int HomeButtonAt(float x, float y)
        {
            for (int button = 0; button < HOME_BUTTON_COUNT; ++button)
            {
                const Box box = HomeButtonBox(button);
                if (HomeButtonActive(button) && x >= box.X0 && x < box.X1 && y >= box.Y0 && y < box.Y1)
                    return button;
            }
            return -1;
        }

        // D-Pad focus: Close sits above the two exits, Yes and No side by side.
        int HomeMove(int focus, int dx, int dy)
        {
            if (g_Home.State == HOME_CONFIRM)
                return dx < 0 ? HOME_YES : (dx > 0 ? HOME_NO : focus);
            if (dy < 0)
                return HOME_CLOSE;
            if (dy > 0 && focus == HOME_CLOSE)
                return HOME_WII_MENU;
            if (dx < 0 && focus != HOME_CLOSE)
                return HOME_LOADER;
            if (dx > 0 && focus != HOME_CLOSE)
                return HOME_WII_MENU;
            return focus;
        }

        OverlayItem HomeButtonItem(int button, const char *label, float scale)
        {
            const Box box = HomeButtonBox(button);
            const bool focused = g_Home.Focus == button;
            return MakeOverlayItem(box.X0, box.Y0, box.X1, box.Y1, focused ? kFocusFill : kButtonFill,
                                   focused ? kFocusBorder : kButtonBorder, label, kButtonText, scale);
        }

        void PublishHomeMenu()
        {
            OverlayItem items[48];
            int count = 0;
            items[count++] = MakeOverlayItem(0, 0, 640, 480, kDim, 0);
            items[count++] = MakeOverlayItem(0, 0, 640, 64, kBar, 0, "HOME Menu", kBarText, 2.0f);
            items[count++] = HomeButtonItem(HOME_CLOSE, "Close", 1.0f);
            items[count++] = HomeButtonItem(HOME_LOADER, "Homebrew Channel", 2.0f);
            items[count++] = HomeButtonItem(HOME_WII_MENU, "Wii Menu", 2.0f);

            // Wii Remote batteries, four bars each.
            items[count++] = MakeOverlayItem(0, 400, 640, 480, kBar, 0);
            for (int chan = 0; chan < 4; ++chan)
            {
                u32 type;
                const bool connected = WPAD_Probe(chan, &type) == WPAD_ERR_NONE;
                const float x = 64.0f + chan * 144.0f;
                char label[4] = {'P', (char)('1' + chan), '\0', '\0'};
                items[count++] = MakeOverlayItem(x, 424, x + 32, 456, 0, 0, label, connected ? kBarText : kAbsent);
                const int level = connected ? WPAD_BatteryLevel(chan) : 0;
                int bars = (level + 51) / 52;
                if (bars > 4)
                    bars = 4;
                for (int i = 0; i < 4; ++i)
                {
                    const float cx = x + 40.0f + i * 18.0f;
                    items[count++] = MakeOverlayItem(cx, 430, cx + 14, 450,
                                                     !connected ? 0 : (i < bars ? kBatteryFull : kBatteryEmpty),
                                                     connected ? 0 : kAbsent);
                }
            }

            if (g_Home.State == HOME_CONFIRM)
            {
                items[count++] = MakeOverlayItem(110, 150, 530, 330, kDialogFill, kButtonBorder);
                items[count++] = MakeOverlayItem(110, 168, 530, 200, 0, 0,
                                                 g_Home.Pending == QUIT_TO_MENU ? "Return to the Wii Menu?"
                                                                                : "Exit to the Homebrew Channel?",
                                                 kButtonText, 1.0f);
                items[count++] = MakeOverlayItem(110, 204, 530, 236, 0, 0, "Unsaved progress will be lost.",
                                                 kButtonText, 1.0f);
                items[count++] = HomeButtonItem(HOME_YES, "Yes", 2.0f);
                items[count++] = HomeButtonItem(HOME_NO, "No", 2.0f);
            }
            SetOverlay(OVERLAY_HOME_MENU, items, count);
        }
    }

    void OpenHomeMenu()
    {
        g_Home.State = HOME_MAIN;
        g_Home.Focus = HOME_CLOSE;
        g_Home.Pending = QUIT_NONE;
        g_Home.LeavingFrames = 0;
        PublishHomeMenu();
    }

    bool UpdateHomeMenu()
    {
        if (g_Home.State == HOME_CLOSED)
            return false;
        if (g_QuitRequest != QUIT_NONE)
        {
            g_Home.State = HOME_CLOSED;
            SetOverlay(OVERLAY_HOME_MENU, NULL, 0);
            return false;
        }

        ScanControllers();
        u32 down = 0;     // Wii Remote and Classic Controller buttons
        u32 held = 0;
        u32 padDown = 0;  // GameCube buttons
        u32 padHeld = 0;
        bool pointing = false;
        float px = 0.0f, py = 0.0f, angle = 0.0f;
        for (int chan = 0; chan < 4; ++chan)
        {
            down |= WPAD_ButtonsDown(chan);
            held |= WPAD_ButtonsHeld(chan);
            padDown |= PAD_ButtonsDown(chan);
            padHeld |= PAD_ButtonsHeld(chan);
            WPADData *data = WPAD_Data(chan);
            if (!pointing && data && data->ir.valid)
            {
                pointing = true;
                px = data->ir.x;
                py = data->ir.y;
                angle = data->ir.angle;
            }
        }

        if (g_Home.State == HOME_LEAVING)
        {
            // Let go of the button that closed the menu before the game sees the controllers again.
            if ((!held && !padHeld) || ++g_Home.LeavingFrames > 60)
            {
                g_Home.State = HOME_CLOSED;
                return false;
            }
            return true;
        }

        const int hovered = pointing ? HomeButtonAt(px, py) : -1;
        if (hovered >= 0)
            g_Home.Focus = hovered;
        SetPointer(pointing, px, py, angle);

        const int dx = ((down & (WPAD_BUTTON_RIGHT | WPAD_CLASSIC_BUTTON_RIGHT)) || (padDown & PAD_BUTTON_RIGHT)) ? 1
                     : ((down & (WPAD_BUTTON_LEFT | WPAD_CLASSIC_BUTTON_LEFT)) || (padDown & PAD_BUTTON_LEFT)) ? -1
                                                                                                             : 0;
        const int dy = ((down & (WPAD_BUTTON_DOWN | WPAD_CLASSIC_BUTTON_DOWN)) || (padDown & PAD_BUTTON_DOWN)) ? 1
                     : ((down & (WPAD_BUTTON_UP | WPAD_CLASSIC_BUTTON_UP)) || (padDown & PAD_BUTTON_UP)) ? -1
                                                                                                       : 0;
        if (dx || dy)
            g_Home.Focus = HomeMove(g_Home.Focus, dx, dy);

        const bool select = (down & (WPAD_BUTTON_A | WPAD_BUTTON_2 | WPAD_CLASSIC_BUTTON_A)) ||
                            (padDown & PAD_BUTTON_A);
        const bool back = (down & (WPAD_BUTTON_HOME | WPAD_BUTTON_B | WPAD_BUTTON_1 |
                                   WPAD_CLASSIC_BUTTON_HOME | WPAD_CLASSIC_BUTTON_B)) ||
                          (padDown & PAD_BUTTON_B) || ((padDown & PAD_BUTTON_START) && (padHeld & PAD_TRIGGER_Z));

        int chosen = -1;
        if (select && (!pointing || hovered >= 0))
            chosen = pointing ? hovered : g_Home.Focus;
        if (back)
            chosen = g_Home.State == HOME_CONFIRM ? HOME_NO : HOME_CLOSE;

        switch (chosen)
        {
        case HOME_CLOSE:
            g_Home.State = HOME_LEAVING;
            SetOverlay(OVERLAY_HOME_MENU, NULL, 0);
            SetPointer(false, 0.0f, 0.0f, 0.0f);
            return true;
        case HOME_LOADER:
        case HOME_WII_MENU:
            g_Home.State = HOME_CONFIRM;
            g_Home.Pending = chosen == HOME_LOADER ? QUIT_TO_LOADER : QUIT_TO_MENU;
            g_Home.Focus = HOME_NO;
            break;
        case HOME_YES:
            RequestQuit(g_Home.Pending);
            g_Home.State = HOME_CLOSED;
            SetOverlay(OVERLAY_HOME_MENU, NULL, 0);
            return false;
        case HOME_NO:
            g_Home.State = HOME_MAIN;
            g_Home.Focus = g_Home.Pending == QUIT_TO_MENU ? HOME_WII_MENU : HOME_LOADER;
            break;
        default:
            break;
        }
        PublishHomeMenu();
        return true;
    }

    void AddFrameWaits(u64 gpuTicks, u64 vsyncTicks)
    {
        g_GpuWait += gpuTicks;
        g_VsyncWait += vsyncTicks;
    }

    void TakeFrameWaits(u64 *gpuTicks, u64 *vsyncTicks)
    {
        if (gpuTicks)
            *gpuTicks = g_GpuWait;
        if (vsyncTicks)
            *vsyncTicks = g_VsyncWait;
        g_GpuWait = g_VsyncWait = 0;
    }

    void GetMemoryStatus(u32 *used, u32 *available)
    {
        const struct mallinfo info = mallinfo();
        const u32 arena2 = (u32)SYS_GetArena2Hi() - (u32)SYS_GetArena2Lo();
        const bool inMem2 = g_Arena2Start && SYS_GetArena2Lo() != g_Arena2Start;
        const u32 arena1 = inMem2 ? 0 : (u32)SYS_GetArena1Hi() - (u32)SYS_GetArena1Lo();
        // When the heap moves on to MEM2, malloc counts the addresses it
        // jumped over, from the end of the heap in MEM1, as memory in use.
        u32 inUse = (u32)info.uordblks;
        const u32 gap = inMem2 ? (u32)g_Arena2Start - (u32)SYS_GetArena1Lo() : 0;
        if (inUse > gap)
            inUse -= gap;
        if (used)
            *used = inUse;
        if (available)
            *available = (u32)info.fordblks + arena1 + arena2;
    }

    // A console starts with whatever the Homebrew Channel or the previous
    // title left in RAM, while Dolphin starts with zeros. Fill the free heap
    // with a byte pattern so an uninitialised read shows up in the emulator
    // too. Blocks are allocated first, then filled and freed, so the pattern
    // stays in the memory the game is about to receive.
    void PoisonFreeMemory(unsigned char value)
    {
        const u32 kReserve = 4u << 20; // leave room for the allocator itself
        void *blocks[128];
        int count = 0;

        u32 used = 0, available = 0;
        GetMemoryStatus(&used, &available);
        u32 remaining = available > kReserve ? available - kReserve : 0;
        while (remaining >= (256u << 10) && count < (int)(sizeof(blocks) / sizeof(blocks[0])))
        {
            const u32 size = remaining > (8u << 20) ? (8u << 20) : remaining;
            void *block = malloc(size);
            if (!block)
            {
                remaining >>= 1;
                continue;
            }
            memset(block, value, size);
            blocks[count++] = block;
            remaining -= size;
        }

        for (int i = count - 1; i >= 0; --i)
            free(blocks[i]);

        Trace("heap poison: 0x%02x after %u blocks, %u KB free", value, (unsigned)count,
              (unsigned)(available >> 10));
    }

    void SetPointer(bool visible, float x, float y, float angle)
    {
        g_PointerVisible = visible;
        g_PointerX = x;
        g_PointerY = y;
        g_PointerAngle = angle;
    }

    bool GetPointer(float *x, float *y, float *angle)
    {
        if (x)
            *x = g_PointerX;
        if (y)
            *y = g_PointerY;
        if (angle)
            *angle = g_PointerAngle;
        return g_PointerVisible;
    }

    void SetOverlay(OverlayLayer layer, const OverlayItem *items, int count)
    {
        if (layer < 0 || layer >= OVERLAY_LAYER_COUNT)
            return;
        if (count > kMaxOverlayItems)
            count = kMaxOverlayItems;
        if (count > 0 && items)
            memcpy(g_Overlay[layer], items, count * sizeof(OverlayItem));
        g_OverlayCount[layer] = items ? count : 0;
    }

    int GetOverlay(OverlayLayer layer, const OverlayItem **items)
    {
        if (layer < 0 || layer >= OVERLAY_LAYER_COUNT)
            return 0;
        if (items)
            *items = g_Overlay[layer];
        return g_OverlayCount[layer];
    }

    OverlayItem MakeOverlayItem(float x0, float y0, float x1, float y1, u32 fill, u32 border,
                                const char *text, u32 textColor, float textScale)
    {
        OverlayItem item;
        item.X0 = x0;
        item.Y0 = y0;
        item.X1 = x1;
        item.Y1 = y1;
        item.Fill = fill;
        item.Border = border;
        item.TextColor = textColor;
        item.TextScale = textScale;
        item.Text[0] = '\0';
        if (text)
        {
            strncpy(item.Text, text, sizeof(item.Text) - 1);
            item.Text[sizeof(item.Text) - 1] = '\0';
        }
        return item;
    }

    namespace
    {
        // The console wraps at the right edge of the screen, which splits long
        // storage/error lines in the middle of a word.  Break at spaces instead.
        void PrintWrapped(const char *text, int width)
        {
            if (!text)
                return;
            while (*text)
            {
                const char *lineStart = text;
                const char *lineEnd = text;
                const char *breakAt = NULL;
                int columns = 0;
                while (*lineEnd && *lineEnd != '\n' && columns < width)
                {
                    if (*lineEnd == ' ')
                        breakAt = lineEnd;
                    ++lineEnd;
                    ++columns;
                }
                if (*lineEnd && *lineEnd != '\n' && breakAt && breakAt > lineStart)
                    lineEnd = breakAt;
                printf("%.*s\n", (int)(lineEnd - lineStart), lineStart);
                text = lineEnd;
                if (*text == ' ' || *text == '\n')
                    ++text;
            }
        }
    }

    void ShowMessage(const char *title, const char *message)
    {
        GXRModeObj *mode = g_VideoMode ? g_VideoMode : VIDEO_GetPreferredMode(NULL);
        static void *s_ConsoleFrameBuffer = NULL;
        if (!s_ConsoleFrameBuffer)
        {
            s_ConsoleFrameBuffer = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));
            // The buffer arrives holding whatever the Wii menu or the previous
            // app left in it.  Without this clear the error screen shows those
            // pixels through the console text (and only on hardware, not in
            // Dolphin).
            if (s_ConsoleFrameBuffer)
                VIDEO_ClearFrameBuffer(mode, s_ConsoleFrameBuffer, COLOR_BLACK);
        }
        if (!s_ConsoleFrameBuffer)
            return;

        VIDEO_Configure(mode);
        // efbHeight, not xfbHeight: the console must not run past the
        // framebuffer SYS_AllocateFramebuffer gave us.
        console_init(s_ConsoleFrameBuffer, 20, 20, mode->fbWidth, mode->efbHeight,
                     mode->fbWidth * VI_DISPLAY_PIX_SZ);
        VIDEO_SetNextFramebuffer(s_ConsoleFrameBuffer);
        VIDEO_SetBlack(FALSE);
        VIDEO_Flush();
        VIDEO_WaitVSync();

        // Clear the screen and move to the top-left corner.
        printf("\x1b[2J\x1b[2;0H");
        printf("  Ballance\n\n");
        printf("  %s\n\n", title ? title : "");
        PrintWrapped(message ? message : "", 72);
        printf("\n  Press any button to exit.\n");

        // Wait for the press to be released first so an earlier press doesn't count.
        for (int frame = 0; frame < 30; ++frame)
        {
            ScanControllers();
            VIDEO_WaitVSync();
        }
        while (g_QuitRequest == QUIT_NONE)
        {
            ScanControllers();
            if (AnyButtonPressed())
                break;
            VIDEO_WaitVSync();
        }
    }
}
