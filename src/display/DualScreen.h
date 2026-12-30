#pragma once

// Dual-screen layout for the common "PC main screen + portrait iPad as a
// side screen" setup.
//
// The virtual head is placed as a real *extension* of the primary screen:
// its own source (never cloned with the panel), flush against the primary's
// left or right edge, primary stays primary. Everything goes through the
// CCD API (QueryDisplayConfig / SetDisplayConfig) because GDI cannot
// un-clone two outputs that share one source, and because a GDI mode apply on
// a cloned head also changes the physical screen.

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace od {

enum class IpadSide { Off, Left, Right };

struct ScreenPath {
    LUID adapterId{};
    UINT32 sourceId = 0;
    UINT32 targetId = 0;
    UINT32 tech = 0;
    bool active = false;
    bool available = false;
    bool isMtt = false;      // the OpenDisplay virtual head (MTT VDD)
    bool isInternal = false; // the laptop panel
    bool isPhysical = false; // any real output (panel or external monitor)
    std::wstring friendly;
    std::wstring devPath;
    std::wstring adapterPath;
    // Source (desktop surface) geometry as currently configured.
    UINT32 srcW = 0, srcH = 0;
    LONG posX = 0, posY = 0;
    // Target (signal) geometry.
    UINT32 tgtW = 0, tgtH = 0;
    UINT32 refreshNum = 60, refreshDen = 1;
};

struct DualScreenState {
    bool ok = false;
    // The iPad head currently shares a desktop source with a physical output.
    // A mode change on it would also change the real screen.
    bool ipadClonedWithPhysical = false;
    bool ipadPresent = false;
    bool ipadExtended = false; // own source, not cloned
    IpadSide side = IpadSide::Off;
    RECT primaryRect{};
    RECT ipadRect{};
    int primaryDpi = 96;
    int ipadDpi = 96;
    std::wstring primaryName;
    std::wstring ipadName;
    std::string detail;
};

// Every path the system could use (QDC_ALL_PATHS), with names resolved.
std::vector<ScreenPath> EnumerateScreenPaths();

// Reads the live topology and fills in what the layout currently looks like.
DualScreenState QueryDualScreenState();

// Places the iPad head as an extension on `side` of the primary screen.
// Refuses (returns false, `detail` explains) when there is no physical
// primary to extend, or when the change would drop an active physical
// output. Never disables a physical output.
//
// `keepCurrentMode` re-uses the mode and rotation the head already has
// instead of its preferred mode: a head that is streaming has been sized and
// rotated by the sender (it follows the iPad's orientation and may have
// stepped down a resolution), and re-arranging it must not undo that.
bool ApplyDualScreenLayout(IpadSide side, std::string* detail, bool keepCurrentMode = false);

// Removes the iPad/MTT virtual head from the active desktop topology (keeping
// every physical screen untouched) and saves the result to the CCD database.
// Used when no secondary display is enabled so Windows never places windows on
// an unreachable virtual monitor. Safe no-op when the head is already absent.
bool RemoveIpadHeadFromTopology(std::string* detail);

// True when the head already sits where `want` asks for it: extended (never
// cloned), flush against the primary's left/right edge and top aligned. Used
// to decide whether a display change needs the layout re-applied, so a user
// who moves the head on purpose is only overridden when it is actually
// somewhere else (or cloned).
bool IsHeadArranged(const DualScreenState& st, IpadSide want, std::string* why);

// Saves the current topology to `path` (JSON-ish text) so a later restore can
// put the desktop back exactly as it was.
bool SaveTopologySnapshot(const std::wstring& path);

// Re-applies a snapshot taken by SaveTopologySnapshot.
bool RestoreTopologySnapshot(const std::wstring& path, std::string* detail);

// Taskbar auto-hide on one monitor (ABM_SETAUTOHIDEBAREX). Returns false when
// the shell refuses; a failure only costs the taskbar strip on the iPad.
bool SetTaskbarAutoHide(HMONITOR monitor, bool hide);

const char* SideName(IpadSide side);
bool ParseSide(const std::string& text, IpadSide& out);

} // namespace od
