#include "display/ExistingMonitor.h"

#include "app/Log.h"

#include <atomic>
#include <cwchar>
#include <cwctype>

namespace od {

namespace {

bool DeviceLooksLikeMtt(const DISPLAY_DEVICEW& dev)
{
    // Hardware ID looks like DISPLAY\MTT1337\... ; string is "Generic Monitor (VDD by MTT)"
    if (wcsstr(dev.DeviceID, L"MTT1337") != nullptr)
        return true;
    if (wcsstr(dev.DeviceString, L"VDD by MTT") != nullptr)
        return true;
    return false;
}


// HARD SAFETY GUARD: never apply a mode / rotation / position / refresh change
// to anything other than the MTT virtual adapter itself. After a driver
// disable/enable reload Windows renumbers \\.\DISPLAYn; a stale "DISPLAY1"
// that used to mean MTT can now be the physical primary panel (that exact race
// once rotated the laptop screen into 1632x2352).
bool ContainsCi(const std::wstring& haystack, const wchar_t* needle)
{
    if (!needle || !*needle)
        return false;
    std::wstring h = haystack, n = needle;
    for (auto& c : h) c = static_cast<wchar_t>(towlower(c));
    for (auto& c : n) c = static_cast<wchar_t>(towlower(c));
    return h.find(n) != std::wstring::npos;
}

bool IsSafeMttModeTarget(const std::wstring& deviceName, bool requireAttached)
{
    if (deviceName.empty())
        return false;
    for (DWORD i = 0; ; ++i) {
        DISPLAY_DEVICEW adapter{};
        adapter.cb = sizeof(adapter);
        if (!EnumDisplayDevicesW(nullptr, i, &adapter, 0))
            break;
        if (deviceName != adapter.DeviceName)
            continue;

        const DWORD flags = adapter.StateFlags;
        if (flags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
            Logf("guard", "REFUSED display change on %ls: it is the PRIMARY display (%ls)\n",
                 deviceName.c_str(), adapter.DeviceString);
            return false;
        }
        const bool isMttString = ContainsCi(adapter.DeviceString, L"Virtual Display Driver") ||
                                 ContainsCi(adapter.DeviceString, L"MttVDD") ||
                                 ContainsCi(adapter.DeviceString, L"MTT") ||
                                 ContainsCi(adapter.DeviceID, L"MTT1337") ||
                                 ContainsCi(adapter.DeviceID, L"MttVDD");
        if (!isMttString) {
            Logf("guard", "REFUSED display change on %ls: adapter '%ls' is not MTT\n",
                 deviceName.c_str(), adapter.DeviceString);
            return false;
        }
        if (requireAttached && !(flags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
            Logf("guard", "REFUSED display change on %ls: MTT not attached to desktop\n",
                 deviceName.c_str());
            return false;
        }
        return true;
    }
    Logf("guard", "REFUSED display change on %ls: device not found\n", deviceName.c_str());
    return false;
}

std::atomic<uint64_t> g_selfChangeTick{0};
std::atomic<uint64_t> g_selfChangeGen{0};

} // namespace

void NoteSelfDisplayChange()
{
    g_selfChangeTick.store(GetTickCount64());
    g_selfChangeGen.fetch_add(1);
}

bool RecentSelfDisplayChange(uint32_t withinMs)
{
    const uint64_t t = g_selfChangeTick.load();
    return t != 0 && GetTickCount64() - t < withinMs;
}

uint64_t MsSinceSelfDisplayChange()
{
    const uint64_t t = g_selfChangeTick.load();
    return t == 0 ? UINT64_MAX : GetTickCount64() - t;
}

uint64_t SelfDisplayChangeGeneration()
{
    return g_selfChangeGen.load();
}

bool GetMonitorRectByDeviceName(const std::wstring& deviceName, RECT& out)
{
    struct Ctx {
        const std::wstring* name;
        RECT rect{};
        bool found = false;
    } ctx{&deviceName};

    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(mon, &mi))
                return TRUE;
            if (c->name->compare(mi.szDevice) == 0) {
                c->rect = mi.rcMonitor;
                c->found = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (!ctx.found)
        return false;
    out = ctx.rect;
    return true;
}

bool FindMttVirtualMonitorDevice(ExistingMonitor& out, bool requireAttached)
{
    for (DWORD i = 0;; ++i) {
        DISPLAY_DEVICEW adapter{};
        adapter.cb = sizeof(adapter);
        if (!EnumDisplayDevicesW(nullptr, i, &adapter, 0))
            break;
        const bool adapterAttached = (adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
        if (requireAttached && !adapterAttached)
            continue;

        for (DWORD m = 0;; ++m) {
            DISPLAY_DEVICEW mon{};
            mon.cb = sizeof(mon);
            if (!EnumDisplayDevicesW(adapter.DeviceName, m, &mon, 0))
                break;
            const bool monAttached = (mon.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            if (requireAttached && !monAttached)
                continue;
            if (!DeviceLooksLikeMtt(mon) && !DeviceLooksLikeMtt(adapter))
                continue;

            // DXGI / Desktop Duplication want the adapter GDI name (\\.\DISPLAYn),
            // not EnumDisplayDevices' \\.\DISPLAYn\Monitor0 form.
            ExistingMonitor found;
            found.deviceName = adapter.DeviceName;
            found.deviceString = mon.DeviceString[0] ? mon.DeviceString : adapter.DeviceString;
            found.deviceId = mon.DeviceID[0] ? mon.DeviceID : adapter.DeviceID;
            if (monAttached)
                (void)GetMonitorRectByDeviceName(found.deviceName, found.rect);
            out = std::move(found);
            return true;
        }
    }
    return false;
}

bool FindMttVirtualMonitor(ExistingMonitor& out)
{
    return FindMttVirtualMonitorDevice(out, /*requireAttached=*/true);
}

bool AttachMonitorToDesktop(const std::wstring& deviceName, uint32_t width, uint32_t height, uint32_t hz,
                            bool hasPosition, int posX, int posY)
{
    if (deviceName.empty() || width == 0 || height == 0)
        return false;
    if (!IsSafeMttModeTarget(deviceName, /*requireAttached=*/false))
        return false;

    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    // Prefer current/registry mode as a template (works for detached heads).
    if (!EnumDisplaySettingsExW(deviceName.c_str(), ENUM_REGISTRY_SETTINGS, &dm, 0) &&
        !EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
        dm = {};
        dm.dmSize = sizeof(dm);
        dm.dmBitsPerPel = 32;
    }

    // First-time default: to the right of the virtual desktop so it does not
    // cover existing displays. Callers with a saved arrangement pass hasPosition.
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    dm.dmPelsWidth = width;
    dm.dmPelsHeight = height;
    dm.dmDisplayOrientation = DMDO_DEFAULT;
    dm.dmPosition.x = hasPosition ? posX : (vx + vw);
    dm.dmPosition.y = hasPosition ? posY : 0;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION | DM_DISPLAYORIENTATION;
    if (hz != 0) {
        dm.dmDisplayFrequency = static_cast<DWORD>(hz);
        dm.dmFields |= DM_DISPLAYFREQUENCY;
    }
    if (dm.dmBitsPerPel == 0) {
        dm.dmBitsPerPel = 32;
        dm.dmFields |= DM_BITSPERPEL;
    }

    NoteSelfDisplayChange();
    const LONG staged =
        ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr,
                                 CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (staged != DISP_CHANGE_SUCCESSFUL && staged != DISP_CHANGE_RESTART)
        return false;
    const LONG applied = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    NoteSelfDisplayChange();
    return applied == DISP_CHANGE_SUCCESSFUL || applied == DISP_CHANGE_RESTART;
}

bool SetMonitorDesktopPosition(const std::wstring& deviceName, int posX, int posY)
{
    if (deviceName.empty())
        return false;
    if (!IsSafeMttModeTarget(deviceName, /*requireAttached=*/true))
        return false;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        return false;
    if (dm.dmPosition.x == posX && dm.dmPosition.y == posY)
        return true;
    dm.dmPosition.x = posX;
    dm.dmPosition.y = posY;
    dm.dmFields = DM_POSITION;
    NoteSelfDisplayChange();
    const LONG staged =
        ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr,
                                 CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (staged != DISP_CHANGE_SUCCESSFUL && staged != DISP_CHANGE_RESTART)
        return false;
    const LONG applied = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    NoteSelfDisplayChange();
    return applied == DISP_CHANGE_SUCCESSFUL || applied == DISP_CHANGE_RESTART;
}


bool EnsureMonitorRefresh(const std::wstring& deviceName, uint32_t fps)
{
    if (fps == 0)
        return false;
    if (!IsSafeMttModeTarget(deviceName, /*requireAttached=*/true))
        return false;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        return false;
    if (dm.dmDisplayFrequency == static_cast<DWORD>(fps))
        return true;
    dm.dmDisplayFrequency = static_cast<DWORD>(fps);
    dm.dmFields = DM_DISPLAYFREQUENCY;
    NoteSelfDisplayChange();
    const LONG r = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    NoteSelfDisplayChange();
    return r == DISP_CHANGE_SUCCESSFUL;
}

bool EnsureMonitorMode(const std::wstring& deviceName, uint32_t width, uint32_t height, uint32_t fps)
{
    // R2: orientation is a flag on top of the mode, not a separate mode. A
    // portrait surface is applied with DMDO_90 instead of being forced back
    // to landscape (that was what made portrait impossible).
    return EnsureMonitorModeOriented(deviceName, width, height, fps,
                                     height > width ? DMDO_90 : DMDO_DEFAULT);
}

bool EnsureMonitorLandscapeOrientation(const std::wstring& deviceName)
{
    if (!IsSafeMttModeTarget(deviceName, /*requireAttached=*/true))
        return false;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        return false;
    if (dm.dmDisplayOrientation == DMDO_DEFAULT)
        return true;
    dm.dmDisplayOrientation = DMDO_DEFAULT;
    dm.dmFields = DM_DISPLAYORIENTATION;
    NoteSelfDisplayChange();
    const LONG r = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    NoteSelfDisplayChange();
    return r == DISP_CHANGE_SUCCESSFUL;
}

bool QueryMonitorSurface(const std::wstring& deviceName, uint32_t& surfaceW, uint32_t& surfaceH,
                         DWORD& orientation)
{
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        return false;
    surfaceW = dm.dmPelsWidth;
    surfaceH = dm.dmPelsHeight;
    orientation = dm.dmDisplayOrientation;
    return true;
}

bool MonitorOffersSurface(const std::wstring& deviceName, uint32_t w, uint32_t h)
{
    if (deviceName.empty() || w == 0 || h == 0)
        return false;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(deviceName.c_str(), i, &dm); ++i) {
        if ((dm.dmPelsWidth == w && dm.dmPelsHeight == h) ||
            (dm.dmPelsWidth == h && dm.dmPelsHeight == w))
            return true;
        dm = {};
        dm.dmSize = sizeof(dm);
    }
    return false;
}

bool EnsureMonitorModeOriented(const std::wstring& deviceName, uint32_t width, uint32_t height, uint32_t fps,
                               DWORD orientation)
{
    if (deviceName.empty() || width == 0 || height == 0)
        return false;
    if (!IsSafeMttModeTarget(deviceName, /*requireAttached=*/true))
        return false;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        return false;

    const bool sizeOk = dm.dmPelsWidth == width && dm.dmPelsHeight == height;
    const bool orientOk = dm.dmDisplayOrientation == orientation;
    const bool fpsOk = fps == 0 || dm.dmDisplayFrequency == static_cast<DWORD>(fps);
    if (sizeOk && orientOk && fpsOk)
        return true; // already the target state: no display change at all

    dm.dmPelsWidth = width;
    dm.dmPelsHeight = height;
    dm.dmDisplayOrientation = orientation;
    // Position is deliberately not in dmFields: a rotation must never move the
    // monitor on the virtual desktop.
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYORIENTATION;
    if (fps != 0) {
        dm.dmDisplayFrequency = static_cast<DWORD>(fps);
        dm.dmFields |= DM_DISPLAYFREQUENCY;
    }

    NoteSelfDisplayChange();
    LONG r = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, 0, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL)
        r = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    NoteSelfDisplayChange();
    return r == DISP_CHANGE_SUCCESSFUL;
}

// Drivers like MTT register portrait sizes as native modes whose DEVMODE
// orientation field is DMDO_DEFAULT (not DMDO_90). Switching to them must copy
// the enumerated DEVMODE as-is instead of forcing a rotation flag, and a
// dynamic apply (flags=0) is accepted where CDS_UPDATEREGISTRY is refused.
bool EnsureMonitorNativeMode(const std::wstring& deviceName, uint32_t width, uint32_t height, uint32_t fps)
{
    if (deviceName.empty() || width == 0 || height == 0)
        return false;
    if (!IsSafeMttModeTarget(deviceName, /*requireAttached=*/true))
        return false;

    DEVMODEW exact{};
    bool haveExact = false;
    DEVMODEW anyHz{};
    bool haveAnyHz = false;
    for (DWORD i = 0; ; ++i) {
        DEVMODEW cand{};
        cand.dmSize = sizeof(cand);
        if (!EnumDisplaySettingsExW(deviceName.c_str(), i, &cand, 0))
            break;
        if (cand.dmPelsWidth != width || cand.dmPelsHeight != height)
            continue;
        if (!haveAnyHz) {
            anyHz = cand;
            haveAnyHz = true;
        }
        if (fps == 0 || cand.dmDisplayFrequency == fps) {
            exact = cand;
            haveExact = true;
            break;
        }
    }

    DEVMODEW dm = haveExact ? exact : anyHz;
    if (haveExact || haveAnyHz) {
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
        NoteSelfDisplayChange();
        LONG r = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, 0, nullptr);
        if (r != DISP_CHANGE_SUCCESSFUL)
            r = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        NoteSelfDisplayChange();
        if (r == DISP_CHANGE_SUCCESSFUL) {
            uint32_t vW = 0, vH = 0;
            DWORD vOrient = DMDO_DEFAULT;
            if (QueryMonitorSurface(deviceName, vW, vH, vOrient) && vW == width && vH == height)
                return true;
        }
    }

    // Last resort without orientation flag: some drivers accept the raster
    // pair but reject any dmDisplayOrientation value.
    dm = DEVMODEW{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        return false;
    dm.dmPelsWidth = width;
    dm.dmPelsHeight = height;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    if (fps != 0) {
        dm.dmDisplayFrequency = fps;
        dm.dmFields |= DM_DISPLAYFREQUENCY;
    }
    NoteSelfDisplayChange();
    const LONG r = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, 0, nullptr);
    NoteSelfDisplayChange();
    if (r != DISP_CHANGE_SUCCESSFUL)
        return false;
    uint32_t vW = 0, vH = 0;
    DWORD vOrient = DMDO_DEFAULT;
    return QueryMonitorSurface(deviceName, vW, vH, vOrient) && vW == width && vH == height;
}

bool EnsureMonitorSurface(const std::wstring& deviceName, uint32_t surfaceW, uint32_t surfaceH, uint32_t fps,
                          bool allowModeSwitch, std::string* how)
{
    auto say = [&](const char* text) {
        if (how)
            *how = text;
    };
    if (deviceName.empty() || surfaceW == 0 || surfaceH == 0) {
        say("invalid request");
        return false;
    }
    if (!IsSafeMttModeTarget(deviceName, /*requireAttached=*/true)) {
        say("refused: device is not an attached non-primary MTT virtual monitor");
        return false;
    }

    uint32_t curW = 0, curH = 0;
    DWORD curOrient = DMDO_DEFAULT;
    const bool haveCurrent = QueryMonitorSurface(deviceName, curW, curH, curOrient);

    // 1) Already presenting exactly this surface: only the refresh may be off.
    if (haveCurrent && curW == surfaceW && curH == surfaceH) {
        if (fps != 0)
            (void)EnsureMonitorRefresh(deviceName, fps);
        say("already current");
        return true;
    }

    // 1.5) Native enumerated mode for the exact raster (e.g. MTT 1632x2352
    //      whose DEVMODE orientation is DMDO_DEFAULT). Preferred over rotation
    //      flags on drivers that register portrait natively.
    if (EnsureMonitorNativeMode(deviceName, surfaceW, surfaceH, fps)) {
        say("native mode");
        return true;
    }

    const DWORD wantOrient = surfaceH > surfaceW ? DMDO_90 : DMDO_DEFAULT;

    // 2) R2 fast path: same pixels, other orientation. Rotation only - no mode
    //    lookup, no driver reload, no UAC.
    if (haveCurrent && ((curW == surfaceH && curH == surfaceW) || (curW == surfaceW && curH == surfaceH))) {
        if (EnsureMonitorModeOriented(deviceName, surfaceW, surfaceH, fps, wantOrient)) {
            uint32_t vW = 0, vH = 0;
            DWORD vOrient = DMDO_DEFAULT;
            if (QueryMonitorSurface(deviceName, vW, vH, vOrient) && vW == surfaceW && vH == surfaceH) {
                say("rotated in place");
                return true;
            }
        }
    }

    if (!allowModeSwitch) {
        say("head refuses the rotation and mode switching is not allowed here");
        return false;
    }

    // 3) R1 fallback: a mode that presents this surface (registered in both
    //    orientations), for drivers that do not implement the rotation flag.
    if (MonitorOffersSurface(deviceName, surfaceW, surfaceH)) {
        if (EnsureMonitorModeOriented(deviceName, surfaceW, surfaceH, fps, wantOrient) ||
            EnsureMonitorModeOriented(deviceName, surfaceW, surfaceH, fps, DMDO_DEFAULT)) {
            uint32_t vW = 0, vH = 0;
            DWORD vOrient = DMDO_DEFAULT;
            if (QueryMonitorSurface(deviceName, vW, vH, vOrient) && vW == surfaceW && vH == surfaceH) {
                say("mode switch");
                return true;
            }
        }
    }

    // 4) Last resort: a plain mode apply (pre-R1 behaviour).
    if (EnsureMonitorModeOriented(deviceName, surfaceW, surfaceH, fps, DMDO_DEFAULT)) {
        uint32_t vW = 0, vH = 0;
        DWORD vOrient = DMDO_DEFAULT;
        if (QueryMonitorSurface(deviceName, vW, vH, vOrient) && vW == surfaceW && vH == surfaceH) {
            say("mode apply");
            return true;
        }
    }

    say("driver has no mode for this surface");
    return false;
}


bool DetachMonitorFromDesktop(const std::wstring& deviceName)
{
    if (deviceName.empty())
        return false;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    // Zeroed geometry + CDS_UPDATEREGISTRY|CDS_NORESET, then a global apply,
    // is the documented way to detach a display from the desktop.
    dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
    dm.dmPelsWidth = 0;
    dm.dmPelsHeight = 0;
    dm.dmPosition.x = 0;
    dm.dmPosition.y = 0;
    NoteSelfDisplayChange();
    const LONG staged =
        ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr,
                                 CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    if (staged != DISP_CHANGE_SUCCESSFUL && staged != DISP_CHANGE_RESTART)
        return false;
    const LONG applied = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    NoteSelfDisplayChange();
    return applied == DISP_CHANGE_SUCCESSFUL || applied == DISP_CHANGE_RESTART;
}
} // namespace od
