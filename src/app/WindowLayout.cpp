#include "app/WindowLayout.h"

#include <dwmapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")

namespace od {

namespace {

bool IsCloaked(HWND hwnd)
{
    DWORD cloaked = 0;
    if (DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)) != S_OK)
        return false;
    return cloaked != 0;
}

bool IsCandidate(HWND hwnd)
{
    if (!IsWindowVisible(hwnd))
        return false;
    const LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW)
        return false;
    if (ex & WS_EX_NOREDIRECTIONBITMAP)
        return false;
    if (IsCloaked(hwnd))
        return false;
    RECT r{};
    if (!GetWindowRect(hwnd, &r))
        return false;
    if (r.right - r.left < 40 || r.bottom - r.top < 40)
        return false;
    // Shell windows (taskbars, tray) must stay where the shell put them.
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    const std::wstring c(cls);
    if (c == L"Shell_TrayWnd" || c == L"Shell_SecondaryTrayWnd" || c == L"Progman" || c == L"WorkerW" ||
        c == L"Windows.UI.Core.CoreWindow")
        return false;
    return true;
}

HMONITOR MonitorOf(const RECT& r)
{
    POINT pt{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    return MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
}

RECT WorkAreaOf(HMONITOR mon)
{
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi))
        return mi.rcWork;
    RECT r{};
    GetWindowRect(GetDesktopWindow(), &r);
    return r;
}

int DpiOf(const RECT& r)
{
    const HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    UINT dpiX = 96, dpiY = 96;
    if (mon && GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY) == S_OK && dpiX)
        return static_cast<int>(dpiX);
    return 96;
}

LONG ScaleLong(LONG value, double factor)
{
    const double scaled = static_cast<double>(value) * factor;
    return static_cast<LONG>(scaled + (scaled >= 0 ? 0.5 : -0.5));
}

// A snapshot taken in an earlier process only knows title + class.
HWND FindByIdentity(const std::wstring& title, const std::wstring& className)
{
    struct Ctx {
        const std::wstring* title;
        const std::wstring* cls;
        HWND found = nullptr;
    } ctx{&title, &className, nullptr};
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(param);
            if (!IsCandidate(hwnd))
                return TRUE;
            wchar_t t[256] = {};
            GetWindowTextW(hwnd, t, 256);
            if (*c->title != t)
                return TRUE;
            wchar_t k[64] = {};
            GetClassNameW(hwnd, k, 64);
            if (*c->cls != k)
                return TRUE;
            c->found = hwnd;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

bool RectOnMonitor(const RECT& r, const RECT& monitorRect)
{
    const POINT center{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    return center.x >= monitorRect.left && center.x < monitorRect.right && center.y >= monitorRect.top &&
           center.y < monitorRect.bottom;
}

// Where a window lived before it was sent to the iPad, so "send it back"
// undoes the move instead of dropping it in the middle of the main screen.
struct HomeSpot {
    POINT rel{}; // relative to the work area it was taken from
    std::wstring title;
    std::wstring className;
};

std::mutex& HomeMutex()
{
    static std::mutex m;
    return m;
}

std::map<HWND, HomeSpot>& HomeMap()
{
    static std::map<HWND, HomeSpot> homes;
    return homes;
}

void RememberHome(HWND hwnd, const RECT& abs)
{
    std::lock_guard<std::mutex> lock(HomeMutex());
    std::map<HWND, HomeSpot>& homes = HomeMap();
    // Windows come and go; drop the entries of the ones that are gone rather
    // than letting the map grow for the lifetime of the tray.
    if (homes.size() > 64) {
        for (auto it = homes.begin(); it != homes.end();) {
            if (!IsWindow(it->first))
                it = homes.erase(it);
            else
                ++it;
        }
    }
    if (homes.count(hwnd))
        return; // keep the first home: a second trip must not overwrite it
    const RECT work = WorkAreaOf(MonitorOf(abs));
    HomeSpot home;
    home.rel.x = abs.left - work.left;
    home.rel.y = abs.top - work.top;
    wchar_t t[256] = {};
    GetWindowTextW(hwnd, t, 256);
    home.title = t;
    wchar_t c[64] = {};
    GetClassNameW(hwnd, c, 64);
    home.className = c;
    homes[hwnd] = std::move(home);
}

bool TakeHome(HWND hwnd, HomeSpot& out)
{
    std::lock_guard<std::mutex> lock(HomeMutex());
    std::map<HWND, HomeSpot>& homes = HomeMap();
    auto it = homes.find(hwnd);
    if (it == homes.end())
        return false;
    // The handle may have been recycled for another window in the meantime.
    wchar_t t[256] = {};
    GetWindowTextW(hwnd, t, 256);
    wchar_t c[64] = {};
    GetClassNameW(hwnd, c, 64);
    if (it->second.title != t || it->second.className != c) {
        homes.erase(it);
        return false;
    }
    out = std::move(it->second);
    homes.erase(it);
    return true;
}

// The rect the window is going to occupy once Windows has rescaled it for the
// destination screen - used to place it, never to resize it.
RECT ExpectedRect(const RECT& current, const RECT& dest)
{
    const int srcDpi = DpiOf(current);
    const int dstDpi = DpiOf(dest);
    const double f = (srcDpi > 0 && dstDpi > 0) ? static_cast<double>(dstDpi) / srcDpi : 1.0;
    RECT out{};
    out.left = current.left;
    out.top = current.top;
    out.right = current.left + ScaleLong(current.right - current.left, f);
    out.bottom = current.top + ScaleLong(current.bottom - current.top, f);
    return out;
}

// Keeps `pos` (the window's top-left) such that `expected` stays on the
// destination work area.
POINT ClampPosition(POINT pos, const RECT& expected, const RECT& work)
{
    const LONG w = expected.right - expected.left;
    const LONG h = expected.bottom - expected.top;
    const LONG maxX = (std::max)(work.left, work.right - w);
    const LONG maxY = (std::max)(work.top, work.bottom - h);
    pos.x = (std::max)(work.left, (std::min)(pos.x, maxX));
    pos.y = (std::max)(work.top, (std::min)(pos.y, maxY));
    return pos;
}

} // namespace

std::vector<WindowEntry> EnumerateWindows(const RECT& ipadRect)
{
    std::vector<WindowEntry> out;
    for (HWND hwnd = GetTopWindow(nullptr); hwnd; hwnd = GetNextWindow(hwnd, GW_HWNDNEXT)) {
        if (!IsCandidate(hwnd))
            continue;
        RECT r{};
        if (!GetWindowRect(hwnd, &r))
            continue;
        WindowEntry e;
        e.hwnd = hwnd;
        wchar_t title[256] = {};
        GetWindowTextW(hwnd, title, 256);
        e.title = title;
        wchar_t cls[64] = {};
        GetClassNameW(hwnd, cls, 64);
        e.className = cls;
        e.onIpad = RectOnMonitor(r, ipadRect);
        const HMONITOR mon = MonitorOf(r);
        const RECT work = WorkAreaOf(mon);
        e.rel.left = r.left - work.left;
        e.rel.top = r.top - work.top;
        e.rel.right = r.right - work.left;
        e.rel.bottom = r.bottom - work.top;
        e.maximized = IsZoomed(hwnd) != 0;
        out.push_back(std::move(e));
    }
    return out;
}

bool PlaceWindowInRect(HWND hwnd, const RECT& dest)
{
    if (!IsWindow(hwnd))
        return false;
    if (IsZoomed(hwnd))
        ShowWindow(hwnd, SW_RESTORE);
    const int w = dest.right - dest.left;
    const int h = dest.bottom - dest.top;
    return SetWindowPos(hwnd, nullptr, dest.left, dest.top, w, h, SWP_NOZORDER | SWP_NOACTIVATE) != 0;
}

bool MoveWindowToPoint(HWND hwnd, LONG x, LONG y)
{
    if (!IsWindow(hwnd))
        return false;
    return SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE) != 0;
}

bool SendWindowToIpad(HWND hwnd, const RECT& ipadRect, const RECT& primaryRect, bool toIpad)
{
    HWND target = hwnd;
    if (!target || !IsWindow(target))
        target = GetForegroundWindow();
    if (!target || !IsWindow(target))
        return false;
    RECT r{};
    if (!GetWindowRect(target, &r))
        return false;

    const RECT dest = toIpad ? ipadRect : primaryRect;
    const HMONITOR destMon = MonitorFromRect(&dest, MONITOR_DEFAULTTONEAREST);
    const RECT work = WorkAreaOf(destMon);
    const RECT expected = ExpectedRect(r, dest);

    HomeSpot home;
    const bool haveHome = !toIpad && TakeHome(target, home);

    POINT pos{};
    if (haveHome) {
        pos.x = work.left + home.rel.x;
        pos.y = work.top + home.rel.y;
    } else if (RectOnMonitor(r, dest)) {
        pos.x = r.left;
        pos.y = r.top;
    } else {
        pos.x = work.left + (work.right - work.left - (expected.right - expected.left)) / 2;
        pos.y = work.top + (work.bottom - work.top - (expected.bottom - expected.top)) / 2;
    }
    pos = ClampPosition(pos, expected, work);

    if (toIpad && !RectOnMonitor(r, ipadRect))
        RememberHome(target, r);

    // Size untouched: Windows rescales the window for the new screen.
    return MoveWindowToPoint(target, pos.x, pos.y);
}

int RecallWindowsFromIpad(const RECT& ipadRect, const RECT& primaryRect)
{
    int moved = 0;
    for (const WindowEntry& e : EnumerateWindows(ipadRect)) {
        if (!e.onIpad)
            continue;
        if (SendWindowToIpad(e.hwnd, ipadRect, primaryRect, false))
            ++moved;
    }
    return moved;
}

namespace {

std::vector<RECT> ActiveMonitorRects()
{
    std::vector<RECT> rects;
    struct Ctx {
        std::vector<RECT>* rects;
    } ctx{&rects};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi) && mi.rcMonitor.right > mi.rcMonitor.left &&
                mi.rcMonitor.bottom > mi.rcMonitor.top)
                c->rects->push_back(mi.rcMonitor);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return rects;
}

bool PointInRects(POINT pt, const std::vector<RECT>& rects)
{
    for (const RECT& r : rects)
        if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom)
            return true;
    return false;
}

bool RectMostlyVisible(const RECT& r, const std::vector<RECT>& rects)
{
    const long long area = static_cast<long long>(r.right - r.left) *
                           static_cast<long long>(r.bottom - r.top);
    if (area <= 0)
        return true;
    long long best = 0;
    for (const RECT& m : rects) {
        RECT inter{};
        if (IntersectRect(&inter, &r, &m)) {
            const long long a = static_cast<long long>(inter.right - inter.left) *
                                static_cast<long long>(inter.bottom - inter.top);
            if (a > best)
                best = a;
        }
    }
    return best * 4 >= area;
}

} // namespace

int RescueOffscreenWindowsToPrimary(const RECT& primaryWork)
{
    const std::vector<RECT> monitors = ActiveMonitorRects();
    if (monitors.empty())
        return 0;
    const LONG pw = primaryWork.right - primaryWork.left;
    const LONG ph = primaryWork.bottom - primaryWork.top;
    if (pw <= 0 || ph <= 0)
        return 0;

    int moved = 0;
    for (HWND hwnd = GetTopWindow(nullptr); hwnd; hwnd = GetNextWindow(hwnd, GW_HWNDNEXT)) {
        if (!IsCandidate(hwnd) || !IsWindow(hwnd))
            continue;

        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        const bool haveWp = GetWindowPlacement(hwnd, &wp) != 0;

        if (IsIconic(hwnd)) {
            // Minimised windows report (-32000,-32000) as their window rect; only
            // fix the normal restore rectangle so restoring later lands on the
            // primary screen instead of a phantom virtual display.
            if (haveWp) {
                const RECT& nr = wp.rcNormalPosition;
                const LONG nw = nr.right - nr.left;
                const LONG nh = nr.bottom - nr.top;
                POINT c{(nr.left + nr.right) / 2, (nr.top + nr.bottom) / 2};
                if (!PointInRects(c, monitors)) {
                    RECT dest{};
                    dest.left = primaryWork.left + (pw - std::min(nw, pw)) / 2;
                    dest.top = primaryWork.top + (ph - std::min(nh, ph)) / 2;
                    dest.right = dest.left + std::min(nw, pw);
                    dest.bottom = dest.top + std::min(nh, ph);
                    wp.rcNormalPosition = dest;
                    (void)SetWindowPlacement(hwnd, &wp);
                    ++moved;
                }
            }
            continue;
        }

        RECT r{};
        if (!GetWindowRect(hwnd, &r))
            continue;
        POINT center{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        const bool offDesktop = !PointInRects(center, monitors);
        if (!offDesktop && RectMostlyVisible(r, monitors))
            continue;

        // Window is on an unreachable virtual monitor or dead desktop area.
        LONG w = std::min<LONG>(r.right - r.left, pw);
        LONG h = std::min<LONG>(r.bottom - r.top, ph);
        if (w < 120)
            w = std::min<LONG>(pw, 800);
        if (h < 100)
            h = std::min<LONG>(ph, 600);
        const LONG step = (moved % 8) * 28;
        LONG x = primaryWork.left + (pw - w) / 2 + step;
        LONG y = primaryWork.top + (ph - h) / 2 + step / 2;
        if (x + w > primaryWork.right)
            x = primaryWork.right - w;
        if (y + h > primaryWork.bottom)
            y = primaryWork.bottom - h;

        if (IsZoomed(hwnd))
            ShowWindow(hwnd, SW_RESTORE);
        if (SetWindowPos(hwnd, HWND_TOP, x, y, w, h, SWP_NOACTIVATE) != 0) {
            ++moved;
            if (haveWp) {
                wp.showCmd = SW_SHOWNORMAL;
                wp.rcNormalPosition.left = x;
                wp.rcNormalPosition.top = y;
                wp.rcNormalPosition.right = x + w;
                wp.rcNormalPosition.bottom = y + h;
                (void)SetWindowPlacement(hwnd, &wp);
            }
        }
    }
    return moved;
}

int TileWindowsOnIpad(const RECT& ipadRect)
{
    std::vector<WindowEntry> on;
    for (WindowEntry& e : EnumerateWindows(ipadRect))
        if (e.onIpad)
            on.push_back(std::move(e));
    if (on.empty())
        return 0;

    const HMONITOR mon = MonitorFromRect(&ipadRect, MONITOR_DEFAULTTONEAREST);
    const RECT work = WorkAreaOf(mon);
    const bool portrait = (work.bottom - work.top) >= (work.right - work.left);
    const size_t n = on.size();
    int placed = 0;
    for (size_t i = 0; i < n; ++i) {
        RECT slot = work;
        if (n > 1) {
            const LONG span = static_cast<LONG>(i);
            if (portrait) {
                const LONG h = (work.bottom - work.top) / static_cast<LONG>(n);
                slot.top = work.top + h * span;
                slot.bottom = (i + 1 == n) ? work.bottom : slot.top + h;
            } else {
                const LONG w = (work.right - work.left) / static_cast<LONG>(n);
                slot.left = work.left + w * span;
                slot.right = (i + 1 == n) ? work.right : slot.left + w;
            }
        }
        if (PlaceWindowInRect(on[i].hwnd, slot))
            ++placed;
    }
    return placed;
}

WindowSnapshot TakeSnapshot(const RECT& ipadRect)
{
    WindowSnapshot snap;
    snap.entries = EnumerateWindows(ipadRect);
    snap.ipadW = ipadRect.right - ipadRect.left;
    snap.ipadH = ipadRect.bottom - ipadRect.top;
    return snap;
}

int RestoreSnapshot(const WindowSnapshot& snap, const RECT& ipadRect, const RECT& primaryRect)
{
    // Only the windows that were on the iPad head are put back. Restoring the
    // main-screen entries too would undo whatever the user did there while the
    // head was away.
    (void)primaryRect;
    int restored = 0;
    const HMONITOR mon = MonitorFromRect(&ipadRect, MONITOR_DEFAULTTONEAREST);
    const RECT work = WorkAreaOf(mon);
    for (const WindowEntry& e : snap.entries) {
        if (!e.onIpad)
            continue;
        HWND hwnd = e.hwnd;
        if (!hwnd || !IsWindow(hwnd))
            hwnd = FindByIdentity(e.title, e.className);
        if (!hwnd || !IsWindow(hwnd))
            continue;
        // The window may have been reused for something else in the meantime.
        wchar_t title[256] = {};
        GetWindowTextW(hwnd, title, 256);
        if (e.title != title)
            continue;
        RECT r{};
        if (!GetWindowRect(hwnd, &r))
            continue;
        // The head may have come back rotated: the recorded place is a fraction
        // of the head, so rescale it against the size it has now.
        double fx = 1.0, fy = 1.0;
        if (snap.ipadW > 0 && snap.ipadH > 0) {
            fx = static_cast<double>(ipadRect.right - ipadRect.left) / snap.ipadW;
            fy = static_cast<double>(ipadRect.bottom - ipadRect.top) / snap.ipadH;
        }
        POINT pos{};
        pos.x = work.left + ScaleLong(e.rel.left, fx);
        pos.y = work.top + ScaleLong(e.rel.top, fy);
        const RECT expected = ExpectedRect(r, ipadRect);
        pos = ClampPosition(pos, expected, work);
        // Size untouched: Windows rescales the window for the new screen.
        if (MoveWindowToPoint(hwnd, pos.x, pos.y))
            ++restored;
    }
    return restored;
}

bool SaveSnapshot(const std::wstring& path, const WindowSnapshot& snap)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    const UINT32 magic = 0x4F445753; // "ODWS"
    const UINT32 count = static_cast<UINT32>(snap.entries.size());
    f.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
    f.write(reinterpret_cast<const char*>(&count), sizeof(count));
    f.write(reinterpret_cast<const char*>(&snap.ipadW), sizeof(snap.ipadW));
    f.write(reinterpret_cast<const char*>(&snap.ipadH), sizeof(snap.ipadH));
    for (const WindowEntry& e : snap.entries) {
        const UINT32 tl = static_cast<UINT32>(e.title.size());
        const UINT32 cl = static_cast<UINT32>(e.className.size());
        f.write(reinterpret_cast<const char*>(&tl), sizeof(tl));
        f.write(reinterpret_cast<const char*>(e.title.data()), sizeof(wchar_t) * tl);
        f.write(reinterpret_cast<const char*>(&cl), sizeof(cl));
        f.write(reinterpret_cast<const char*>(e.className.data()), sizeof(wchar_t) * cl);
        f.write(reinterpret_cast<const char*>(&e.rel), sizeof(e.rel));
        const UINT32 flags = (e.onIpad ? 1u : 0u) | (e.maximized ? 2u : 0u);
        f.write(reinterpret_cast<const char*>(&flags), sizeof(flags));
    }
    return f.good();
}

bool LoadSnapshot(const std::wstring& path, WindowSnapshot& snap)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    UINT32 magic = 0, count = 0;
    f.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    f.read(reinterpret_cast<char*>(&count), sizeof(count));
    f.read(reinterpret_cast<char*>(&snap.ipadW), sizeof(snap.ipadW));
    f.read(reinterpret_cast<char*>(&snap.ipadH), sizeof(snap.ipadH));
    if (!f || magic != 0x4F445753 || count > 512)
        return false;
    snap.entries.clear();
    for (UINT32 i = 0; i < count; ++i) {
        WindowEntry e;
        UINT32 tl = 0, cl = 0, flags = 0;
        f.read(reinterpret_cast<char*>(&tl), sizeof(tl));
        if (!f || tl > 512)
            return false;
        e.title.resize(tl);
        f.read(reinterpret_cast<char*>(e.title.data()), sizeof(wchar_t) * tl);
        f.read(reinterpret_cast<char*>(&cl), sizeof(cl));
        if (!f || cl > 128)
            return false;
        e.className.resize(cl);
        f.read(reinterpret_cast<char*>(e.className.data()), sizeof(wchar_t) * cl);
        f.read(reinterpret_cast<char*>(&e.rel), sizeof(e.rel));
        f.read(reinterpret_cast<char*>(&flags), sizeof(flags));
        if (!f)
            return false;
        e.onIpad = (flags & 1u) != 0;
        e.maximized = (flags & 2u) != 0;
        snap.entries.push_back(std::move(e));
    }
    // HWNDs are not stable across sessions: match by title + class at restore
    // time, so the snapshot stores identity only.
    for (WindowEntry& e : snap.entries)
        e.hwnd = nullptr;
    return true;
}

} // namespace od
