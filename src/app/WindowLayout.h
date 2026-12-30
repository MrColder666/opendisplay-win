#pragma once

// Window bookkeeping for the "main screen + portrait iPad" setup.
//
// Windows that were on the iPad head are pushed back onto the main screen
// when the head disappears, and Windows does not put them back when it
// returns. This module snapshots where the windows were (relative to the
// screen they were on) and restores them after a reconnect, and can move a
// window between the two screens on demand.
//
// Sizes are deliberately left alone when a window crosses screens: the two
// screens rarely share a scale factor (a 2384x1664 virtual head is recommended
// at 200% while the laptop panel runs at 100%), and Windows rescales a window
// that crosses that boundary by itself - per-monitor aware apps get a
// WM_DPICHANGED with the scaled rect, the others are bitmap-stretched. Only
// the position is ours to choose.

#include <windows.h>

#include <string>
#include <vector>

namespace od {

struct WindowEntry {
    HWND hwnd = nullptr;
    std::wstring title;
    std::wstring className;
    // Rect relative to the monitor it was on (0,0 = that monitor's top-left),
    // so a monitor that comes back at a different size still lands sensibly.
    RECT rel{};
    bool onIpad = false;
    bool maximized = false;
};

struct WindowSnapshot {
    std::vector<WindowEntry> entries;
    // Size of the iPad head when the snapshot was taken, used to rescale the
    // positions when the head comes back rotated.
    int ipadW = 0, ipadH = 0;
};

// Every ordinary top-level window that is visible, has a real size and is not
// a tool window or a cloaked UWP shell window.
std::vector<WindowEntry> EnumerateWindows(const RECT& ipadRect);

// Moves a window to an exact rect (used when a window has to occupy a slot).
// A maximized window is restored first and stays restored.
bool PlaceWindowInRect(HWND hwnd, const RECT& dest);

// Moves a window without changing its size: Windows rescales it if it lands
// on a screen with another scale factor.
bool MoveWindowToPoint(HWND hwnd, LONG x, LONG y);

// Moves the foreground window (or `hwnd` when given) to the iPad head or back
// to the main screen. Sending a window back puts it where it was before it was
// sent out. Returns true when a window was moved.
bool SendWindowToIpad(HWND hwnd, const RECT& ipadRect, const RECT& primaryRect, bool toIpad);

// Moves every window that is on the iPad head back to the main screen, each to
// the place it came from when it is known. Returns how many were moved.
int RecallWindowsFromIpad(const RECT& ipadRect, const RECT& primaryRect);

// Pulls application windows whose centre (or usable area) is outside every
// currently active display back onto `primaryWork` (e.g. a virtual monitor
// that disappeared or an unreachable virtual desktop coordinate). Minimised
// windows keep their state, but their restore position is corrected. Returns
// how many windows were rescued.
int RescueOffscreenWindowsToPrimary(const RECT& primaryWork);

// Arranges the windows that are on the iPad head: one fills it, two split it,
// more share it. A portrait head stacks them top to bottom, a landscape one
// side by side. Returns how many were placed.
int TileWindowsOnIpad(const RECT& ipadRect);

// Puts every window that was on the iPad head back where it was, relative to
// the head's current rect. Windows that are gone or changed identity are
// skipped. Returns how many were restored.
int RestoreSnapshot(const WindowSnapshot& snap, const RECT& ipadRect, const RECT& primaryRect);

WindowSnapshot TakeSnapshot(const RECT& ipadRect);

bool SaveSnapshot(const std::wstring& path, const WindowSnapshot& snap);
bool LoadSnapshot(const std::wstring& path, WindowSnapshot& snap);

} // namespace od
