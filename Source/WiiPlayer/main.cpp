#include <stdio.h>
#include <string.h>

#include "GameConfig.h"
#include "Logger.h"
#include "Utils.h"
#include "VxWiiPlatform.h"
#include "WiiGamePlayer.h"
#include "WiiPhysicsShapes.h"
#include "WiiSystem.h"

namespace
{
    void LogPhysicsShapes(const char *text)
    {
        CLogger::Get().Info("%s", text);
    }

    unsigned int FreeMemory()
    {
        u32 available = 0;
        wiisystem::GetMemoryStatus(NULL, &available);
        return available;
    }

    // Collision surfaces built while loading stay in memory, and in Wii/Cache/
    // for the next start, so loading a level again does not build them again.
    // An NTFS game volume is read-only, so its cache lives next to boot.dol.
    // [Wii] PhysicsCache = 0 (off), 1 (memory) or 2 (memory and cache files);
    // PhysicsCacheMemory = megabytes of unused surfaces kept (the level before)
    // while more than 16 MB are free; PhysicsCacheVerify and PhysicsCacheLog
    // check and list the surfaces.
    void ConfigurePhysicsShapes(bool haveIni, const char *iniPath, const char *gamePath)
    {
        int mode = wiiphysicsshapes::STORAGE;
        int megabytes = 8;
        bool verify = false, log = false;
        if (haveIni)
        {
            utils::IniGetInteger("Wii", "PhysicsCache", mode, iniPath);
            utils::IniGetInteger("Wii", "PhysicsCacheMemory", megabytes, iniPath);
            utils::IniGetBoolean("Wii", "PhysicsCacheVerify", verify, iniPath);
            utils::IniGetBoolean("Wii", "PhysicsCacheLog", log, iniPath);
        }
        static char folder[256];
        if (strncmp(gamePath, "ntfs", 4) == 0)
            snprintf(folder, sizeof(folder), "sd:/apps/ballance/Wii/Cache/");
        else
            snprintf(folder, sizeof(folder), "%sWii/Cache/", gamePath);
        wiiphysicsshapes::Settings settings;
        settings.CacheMode = mode <= 0 ? wiiphysicsshapes::OFF
                             : mode == 1 ? wiiphysicsshapes::MEMORY
                                         : wiiphysicsshapes::STORAGE;
        settings.MemoryBudget = (unsigned int)(megabytes > 0 ? megabytes : 0) << 20;
        settings.MemoryReserve = 16u << 20;
        settings.FreeMemory = FreeMemory;
        settings.Folder = folder;
        settings.Verify = verify;
        settings.LogShapes = log;
        settings.Log = LogPhysicsShapes;
        wiiphysicsshapes::Configure(settings);
    }

    // Ballance's language for the console's: 0 German, 1 English, 2 Spanish,
    // 3 Italian, 4 French. Other languages get English.
    int ConsoleLanguage()
    {
        switch (CONF_GetLanguage())
        {
        case CONF_LANG_GERMAN: return 0;
        case CONF_LANG_SPANISH: return 2;
        case CONF_LANG_ITALIAN: return 3;
        case CONF_LANG_FRENCH: return 4;
        default: return 1;
        }
    }
}

int main(int argc, char **argv)
{
    const bool storage = wiisystem::Init(argc, argv);
    const char *gamePath = wiisystem::GetGamePath();
    VxWiiSetApplicationPath(gamePath);
    VxWiiSetDisplaySize(wiisystem::GetRenderWidth(), wiisystem::GetRenderHeight());
    VxWiiSetPixelAspect(wiisystem::IsWidescreen() ? 4.0f / 3.0f : 1.0f);

    if (!storage)
    {
        char message[512];
        snprintf(message, sizeof(message),
                 "  Insert the SD card or USB drive that holds Ballance and try again.\n\n"
                 "  %s", wiisystem::GetStorageReport());
        wiisystem::ShowMessage("No SD card or USB storage device was found.", message);
        wiisystem::Exit();
    }

    CGameConfig config;
    config.SetRuntimeBasePath(gamePath);
    // Player.ini can still choose another language.
    config.langId = ConsoleLanguage();

    const bool ntfsGame = strncmp(gamePath, "ntfs", 4) == 0;
    const char *sdIni = "sd:/apps/ballance/Player.ini";
    bool useSdIni = false;
    if (ntfsGame)
    {
        // Prefer the writable copy on SD; the copy beside the game data is
        // read-only.  If there is no SD copy yet, read the original once.
        FILE *probe = fopen(sdIni, "rb");
        if (probe)
        {
            fclose(probe);
            useSdIni = true;
            config.SetPath(eConfigPath, sdIni);
        }
    }
    config.LoadFromIni();
    XString iniPath;
    const bool haveIni = config.ResolvePath(eConfigPath, iniPath);
    // The [Wii] section can also sit next to the game data. On an NTFS install
    // the SD copy wins the config load above, but the game folder is the one
    // the person at the PC can edit, and the drive is mounted read-only, so it
    // cannot shadow a diagnostic set there.
    XString gameIni = gamePath;
    gameIni << "Player.ini";
    const bool haveGameIni = utils::FileOrDirectoryExists(gameIni.CStr());
    const char *optionIni = haveGameIni ? gameIni.CStr() : iniPath.CStr();
    const bool haveOptions = haveGameIni || haveIni;
    // Tilt controls are on unless Player.ini turns them off.
    bool tilt = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "TiltControls", tilt, optionIni))
        wiisystem::SetTiltControls(tilt);
    // Percentage of the tuned tilt response: lower needs more tilt, higher
    // reacts sooner.  70 keeps the ball comfortable without strained wrists.
    int tiltSensitivity = 70;
    if (haveOptions && utils::IniGetInteger("Wii", "TiltSensitivity", tiltSensitivity, optionIni))
        wiisystem::SetTiltSensitivity(tiltSensitivity / 100.0f);
    // Pre-recorded index streams are on by default; this lets a console test
    // compare the direct array path without a rebuild.
    bool displayLists = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "DisplayLists", displayLists, optionIni))
        wiisystem::SetDisplayLists(displayLists);
    // Diagnosis switches: each one replaces one hardware path with a simpler
    // one, so a console run can say which path is at fault. The defaults leave
    // the renderer alone.
    bool vertexArrays = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "VertexArrays", vertexArrays, optionIni))
        wiisystem::SetVertexArrays(vertexArrays);
    bool lighting = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "Lighting", lighting, optionIni))
        wiisystem::SetLighting(lighting);
    bool textures = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "Textures", textures, optionIni))
        wiisystem::SetTextures(textures);
    bool fog = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "Fog", fog, optionIni))
        wiisystem::SetFog(fog);
    bool alphaTest = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "AlphaTest", alphaTest, optionIni))
        wiisystem::SetAlphaTest(alphaTest);
    bool cull = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "Cull", cull, optionIni))
        wiisystem::SetCull(cull);
    bool depthTest = true;
    if (haveOptions && utils::IniGetBoolean("Wii", "DepthTest", depthTest, optionIni))
        wiisystem::SetDepthTest(depthTest);
    // The game starts with the panel on so a console without a writable SD
    // card still shows the diagnosis; Player.ini can turn it off.
    bool diagnosticOverlay = true;
    if (haveOptions)
        utils::IniGetBoolean("Wii", "DiagnosticOverlay", diagnosticOverlay, optionIni);
    wiisystem::SetDiagnosticOverlay(diagnosticOverlay);
    // The diagnosis panel starts from the normal renderer and cycles with the
    // button, so a stale Player.ini cannot change which mode is under test.
    if (wiisystem::GetDiagnosticOverlay())
        wiisystem::SetDiagnosticMode(0);
    // Test hook: a console's memory is not zeroed like Dolphin's. Filling the
    // free heap makes reads of storage nobody wrote show up in the emulator.
    bool poisonMemory = false;
    if (haveOptions && utils::IniGetBoolean("Wii", "PoisonMemory", poisonMemory, optionIni) &&
        poisonMemory)
        wiisystem::PoisonFreeMemory(0xFF);
    // The TV picture has one mode; desktop window settings do not apply.
    config.driver = 0;
    config.width = wiisystem::GetRenderWidth();
    config.height = wiisystem::GetRenderHeight();
    config.bpp = 32;
    config.fullscreen = false;
    config.manualSetup = false;

    // The NTFS game volume is read-only, so settings have to be written next
    // to boot.dol instead.  If we read the original above, switch the save
    // target now; the next boot will read the SD copy.
    if (ntfsGame && !useSdIni)
        config.SetPath(eConfigPath, sdIni);

    XString logPath;
    bool haveLogPath = config.ResolvePath(eLogPath, logPath);
    // The NTFS driver is mounted read-only, so Player.log cannot live beside
    // the game data. Keep it on the SD card next to boot.dol instead; that is
    // also where the launcher finds it after a failed mount.
    if (ntfsGame)
    {
        const char *sdLog = "sd:/apps/ballance/Player.log";
        FILE *probe = fopen(sdLog, "a");
        if (probe)
        {
            fclose(probe);
            logPath = sdLog;
            haveLogPath = true;
        }
    }
    if (haveLogPath)
        CLogger::Get().Open(logPath.CStr(), config.logMode == eLogOverwrite,
                            config.verbose ? CLogger::LEVEL_DEBUG : CLogger::LEVEL_INFO);
    CLogger::Get().Info("Ballance for Wii starting from %s", gamePath);
    if (*wiisystem::GetStorageReport())
        CLogger::Get().Info("Storage: %s", wiisystem::GetStorageReport());
    if (*wiisystem::GetNtfsLog())
        CLogger::Get().Info("NTFS: %s", wiisystem::GetNtfsLog());
    CLogger::Get().Info("Wii options from %s: display lists %d, vertex arrays %d, lighting %d, "
                        "textures %d, fog %d, alpha test %d, cull %d, depth %d, overlay %d",
                        optionIni, wiisystem::GetDisplayLists() ? 1 : 0,
                        wiisystem::GetVertexArrays() ? 1 : 0, wiisystem::GetLighting() ? 1 : 0,
                        wiisystem::GetTextures() ? 1 : 0, wiisystem::GetFog() ? 1 : 0,
                        wiisystem::GetAlphaTest() ? 1 : 0, wiisystem::GetCull() ? 1 : 0,
                        wiisystem::GetDepthTest() ? 1 : 0, wiisystem::GetDiagnosticOverlay() ? 1 : 0);
    ConfigurePhysicsShapes(haveOptions, optionIni, gamePath);

    XString cmoPath;
    if (!config.ResolvePath(eCmoPath, cmoPath) || !utils::FileOrDirectoryExists(cmoPath.CStr()))
    {
        char message[1024];
        snprintf(message, sizeof(message),
                 "  Copy the contents of your Ballance installation (base.cmo,\n"
                 "  Database.tdb and the 3D Entities, Sounds, Sounds_low,\n"
                 "  Textures and Text folders) to %s.\n\n"
                 "  Storage: %s\n  NTFS: %s",
                 gamePath, wiisystem::GetStorageReport(),
                 *wiisystem::GetNtfsLog() ? wiisystem::GetNtfsLog() : "(none captured)");
        wiisystem::ShowMessage("The Ballance game files were not found.", message);
        // Close the log while the storage device is still mounted.
        CLogger::Get().Close();
        wiisystem::Exit();
    }

    {
        WiiGamePlayer player;
        if (!player.Init(config))
        {
            CLogger::Get().Error("Failed to start the engine.");
            wiisystem::ShowMessage("Ballance could not start.", "  Details were written to Player.log.");
        }
        else if (!player.Load())
        {
            CLogger::Get().Error("Failed to load the game.");
            wiisystem::ShowMessage("The game files could not be loaded.", "  Details were written to Player.log.");
        }
        else
        {
            // A script can play the game for benchmarks (AutoplayScript.h).
            char autoplay[256];
            if (haveOptions && utils::IniGetString("Wii", "Autoplay", autoplay, sizeof(autoplay), optionIni) &&
                autoplay[0])
                player.LoadAutoplay(utils::JoinPath(gamePath, autoplay).CStr());
            player.Run();
        }
        player.Shutdown();
    }
    // Finish writing the shape cache while the storage device is mounted.
    wiiphysicsshapes::Shutdown();

    XString saveIniPath;
    const bool haveSaveIni = config.ResolvePath(eConfigPath, saveIniPath);
    if (!config.SaveToIni() ||
        (haveSaveIni &&
         (!utils::IniSetBoolean("Wii", "TiltControls", wiisystem::GetTiltControls(), saveIniPath.CStr()) ||
          !utils::IniSetInteger("Wii", "TiltSensitivity",
                                (int)(wiisystem::GetTiltSensitivity() * 100.0f + 0.5f), saveIniPath.CStr()))))
        CLogger::Get().Warn("Could not save Player.ini.");
    CLogger::Get().Close();

    wiisystem::Exit();
    return 0;
}
