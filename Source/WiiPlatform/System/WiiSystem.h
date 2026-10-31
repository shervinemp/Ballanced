#ifndef BALLANCE_WII_SYSTEM_H
#define BALLANCE_WII_SYSTEM_H

#include <gccore.h>

// Console services shared by the Wii player, rasterizer and managers.
namespace wiisystem
{
    enum QuitAction
    {
        QUIT_NONE = 0,
        QUIT_TO_LOADER,  // Return to the Homebrew Channel (or whatever launched us)
        QUIT_TO_MENU,    // Return to the Wii Menu
        QUIT_POWER_OFF   // Power or Wii Remote power button
    };

    // Brings up video, controllers and storage, and locates the game files.
    // Call first thing in main().
    bool Init(int argc, char **argv);

    // TV mode chosen from the console settings (progressive scan, PAL60, ...).
    GXRModeObj *GetVideoMode();

    // The picture the game renders, in embedded frame buffer pixels.
    int GetRenderWidth();
    int GetRenderHeight();

    // True when the console is set to 16:9.
    bool IsWidescreen();

    // Folder holding base.cmo and the game data, with a trailing '/'.
    const char *GetGamePath();

    // The NTFS partitions mounted besides FAT ones, for the log; empty when
    // there are none.
    const char *GetStorageReport();

    // The messages libntfs logged while mounting, for the log and error screen;
    // empty when nothing was reported.  The Wii port can fail a mount without
    // setting errno, so this is often the only account of the failure.
    const char *GetNtfsLog();

    // Set by the console buttons or the HOME menu; the main loop polls it.
    QuitAction GetQuitRequest();
    void RequestQuit(QuitAction action);

    // Leaves the game according to the pending request. Does not return.
    void Exit();

    // Shows a full-screen message on the TV and waits for a button press.
    // Used for errors that happen before (or instead of) the game starts.
    void ShowMessage(const char *title, const char *message);

    // HOME button: the input manager raises it, the player opens the HOME menu.
    void RequestHomeMenu();
    bool ConsumeHomeMenuRequest();

    // HOME menu, drawn over the paused game: after OpenHomeMenu, call
    // UpdateHomeMenu and draw a frame until it returns false. Leaving the game
    // from the menu is recorded with RequestQuit.
    void OpenHomeMenu();
    bool UpdateHomeMenu();

    // Tilt controls for a Wii Remote held sideways without a Nunchuk: on
    // unless Player.ini turns them off. The input manager reads it every frame.
    bool GetTiltControls();
    void SetTiltControls(bool enabled);
    // Tilt response multiplier (0.1 to 2.0, default 0.7).
    float GetTiltSensitivity();
    void SetTiltSensitivity(float sensitivity);

    // Pre-recorded index streams.  On when the rasterizer is allowed to use
    // GX display lists; Player.ini can turn them off for diagnosis.
    bool GetDisplayLists();
    void SetDisplayLists(bool enabled);

    // Diagnosis switches from [Wii] in Player.ini.  The defaults leave the
    // renderer alone; turning one off isolates a hardware-only difference.
    bool GetVertexArrays();
    void SetVertexArrays(bool enabled);
    bool GetLighting();
    void SetLighting(bool enabled);
    bool GetTextures();
    void SetTextures(bool enabled);
    bool GetFog();
    void SetFog(bool enabled);
    bool GetAlphaTest();
    void SetAlphaTest(bool enabled);
    bool GetCull();
    void SetCull(bool enabled);
    bool GetDepthTest();
    void SetDepthTest(bool enabled);
    bool GetDiagnosticOverlay();
    void SetDiagnosticOverlay(bool enabled);

    // Cycle the diagnosis switches while the game runs: hold '-' on a Wii
    // Remote or Z on a GameCube controller. Mode 0 leaves everything on; each
    // step turns one hardware path off, and mode 8 turns them all off.
    void PollDiagnosticMode();
    int GetDiagnosticMode();
    void SetDiagnosticMode(int mode);

    // Frame timing: the rasterizer adds how long each frame waited for the GPU
    // to finish and for the TV's vertical blank; the player takes the totals.
    void AddFrameWaits(u64 gpuTicks, u64 vsyncTicks);
    void TakeFrameWaits(u64 *gpuTicks, u64 *vsyncTicks);

    // Heap bytes in use, and bytes the heap can still hand out (free blocks
    // plus the unclaimed part of the memory arenas it grows into).
    void GetMemoryStatus(u32 *used, u32 *available);

    // Fills the free heap with `value`, so a test catches code that reads
    // storage it never wrote. A console starts with whatever the previous
    // program left in memory; Dolphin starts with zeros.
    void PoisonFreeMemory(unsigned char value);

    // Optional one-line diagnostics from the rasterizer and other console
    // services. The player installs a callback that writes them to Player.log.
    typedef void (*TraceCallback)(const char *message);
    void SetTraceCallback(TraceCallback callback);
    void Trace(const char *format, ...);

    // On-screen pointer the rasterizer draws over the game while the game
    // shows its cursor and a Wii Remote points at the screen.
    void SetPointer(bool visible, float x, float y, float angle);
    bool GetPointer(float *x, float *y, float *angle);

    // System screens drawn over the game picture (on-screen keyboard, HOME
    // menu): boxes with optional centered text, in render pixels, drawn in
    // order below the pointer. Colors are 0xRRGGBBAA; alpha 0 skips a part.
    struct OverlayItem
    {
        float X0, Y0, X1, Y1;
        u32 Fill;
        u32 Border;
        u32 TextColor;
        float TextScale; // 1 draws 8x16 pixel characters
        char Text[40];
    };

    enum OverlayLayer
    {
        OVERLAY_KEYBOARD = 0, // Owned by the input manager
        OVERLAY_NOTICE,       // Owned by the input manager
        OVERLAY_HOME_MENU,    // Owned by the HOME menu
        OVERLAY_DIAGNOSTIC,   // Owned by the rasterizer when enabled
        OVERLAY_LAYER_COUNT
    };

    // Replaces a layer's items (count 0 hides it).
    void SetOverlay(OverlayLayer layer, const OverlayItem *items, int count);
    int GetOverlay(OverlayLayer layer, const OverlayItem **items);

    // Fills an item; text may be NULL.
    OverlayItem MakeOverlayItem(float x0, float y0, float x1, float y1, u32 fill, u32 border,
                                const char *text = NULL, u32 textColor = 0xFFFFFFFF, float textScale = 1.0f);
}

#endif // BALLANCE_WII_SYSTEM_H
