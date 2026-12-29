#include "app/TrayApp.h"

#include "app/Config.h"
#include "app/Log.h"
#include "app/PauseSignals.h"
#include "app/SenderApp.h"
#include "app/WindowLayout.h"
#include "app/resources.h"
#include "display/DualScreen.h"
#include "display/DisplayBackend.h"
#include "display/MttVddSettings.h"
#include "net/Mdns.h"

#include <commctrl.h>
#include <uxtheme.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "uxtheme.lib")

namespace od {

namespace {

constexpr UINT WM_APP_TRAY = WM_APP + 1;
// Sender thread -> tray: show a balloon. lParam = heap std::wstring (deleted here).
constexpr UINT WM_APP_NOTIFY = WM_APP + 2;
// A sender's state / transport / wait reason / pause changed (or discovery
// renamed an iPad): refresh icon, tooltip and balloons. No periodic timer.
constexpr UINT WM_APP_STATUS = WM_APP + 3;
// WM_DISPLAYCHANGE debounce: a Display Settings Apply fires several changes.
constexpr UINT kDisplayChangeTimerId = 2;
constexpr UINT kDisplayChangeDebounceMs = 1500;
// MTT head already on the desktop at tray start (previous run / reboot): keep
// it this long for the iPad to reconnect, then remove it.
constexpr int kStaleMttHeadGraceMs = 30000;

enum : UINT {
    IDM_CONNECT = 40001,
    IDM_DISCONNECT,
    IDM_SETTINGS,
    IDM_SETUP,   // S1: the four-step first-run wizard
    IDM_REPAIR,  // S3: one-click display-driver repair
    IDM_IPAD_RIGHT,   // dual-screen: iPad head as an extension on the right
    IDM_IPAD_LEFT,    // ... on the left
    IDM_IPAD_OFF,     // leave the topology alone
    IDM_HIDE_TASKBAR_IPAD, // taskbar strip on the iPad head on/off
    IDM_SEND_TO_IPAD, // move the foreground window to the iPad head
    IDM_SEND_TO_MAIN, // ... and back to the main screen
    IDM_TILE_IPAD,    // arrange the windows that are on the iPad head
    IDM_RECALL_IPAD,  // bring every window back to the main screen
    IDM_RESTORE_WINDOWS,
    IDM_EXIT,

    // One command per configured iPad, IDM_DEVICE_FIRST + index. Toggles that
    // device's sender on its own, so the others keep streaming.
    IDM_DEVICE_FIRST = 41000,
};

const wchar_t* const kWndClass = L"opendisplay-win-tray";

// GUID_CONSOLE_DISPLAY_STATE, spelled out so no INITGUID / extra lib is needed.
constexpr GUID kConsoleDisplayState = {0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

struct TrayContext {
    HINSTANCE hInstance = nullptr;
    HPOWERNOTIFY displayStateNotify = nullptr; // GUID_CONSOLE_DISPLAY_STATE
    HWINEVENTHOOK desktopSwitchHook = nullptr; // EVENT_SYSTEM_DESKTOPSWITCH
    // One sender per configured iPad, index-aligned with cfg.devices: each
    // drives its own virtual monitor, capture, encoder and input injection.
    // unique_ptr because SenderApp owns a thread and can't be moved.
    std::vector<std::unique_ptr<SenderApp>> apps;
    Config cfg;
    NOTIFYICONDATAW nid{};
    HICON iconGreen = nullptr; // at least one iPad streaming
    HICON iconRed = nullptr;   // configured but nothing streaming
    HICON iconGrey = nullptr;  // no iPad configured
    // Last display-driver problem shown as a balloon, so it is said once per
    // distinct problem rather than on every status refresh.
    std::string shownDriverProblem;
    // Per sender: already told the user its MTT screen is in use (once per wait).
    std::vector<bool> shownInUse;

    // Names/addresses the iPads advertise over Bonjour. Filled by a background
    // browse so the menu and Settings never wait on the network.
    mutable std::mutex discoveredMutex;
    std::map<std::string, std::string> discovered;       // address -> label
    std::map<std::string, std::string> discoveredById;   // TXT id -> address
    std::map<std::string, std::string> discoveredIdLabel; // TXT id -> label
    std::thread discovery;
    std::atomic<bool> discoveryRunning{false};
    HANDLE discoveryStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);  // manual: quit
    HANDLE discoveryWake = CreateEventW(nullptr, FALSE, FALSE, nullptr); // browse now
    HWND hwnd = nullptr;
    // Dual-screen bookkeeping: what the last pass saw, so a head that has just
    // come back gets its windows put back and a head that has just gone away
    // has its windows remembered.
    bool wasIpadPresent = false;
};

// One Nearby row = one Wi-Fi (mDNS) iPad candidate.
struct NearbyEntry {
    std::string address;   // Wi-Fi IPv4 from mDNS Nearby
    std::string label;
    std::string id;        // TXT / hello id when known
    std::string usbSerial; // Apple serial when USB is part of this row
    bool viaUsb = false;
    bool viaWifi = false;
};

struct SettingsDlgState {
    TrayContext* tray = nullptr;
    Config* cfg = nullptr;
    std::map<std::string, std::string> pendingIds; // address -> id from Nearby Add
    std::vector<NearbyEntry> nearby;
    std::vector<std::string> devices; // working copy; listbox + advanced edit stay in sync
    int settingsTab = 0; // 0 = General, 1 = Advanced
    bool restartAdminRequested = false;
};

void RebuildSenders(TrayContext* ctx)
{
    for (auto& app : ctx->apps)
        app->Stop();
    ctx->apps.clear();
    for (size_t i = 0; i < ctx->cfg.devices.size(); ++i)
        ctx->apps.push_back(std::make_unique<SenderApp>());
}

// The label an iPad publishes for itself. Its Bonjour instance name is what the
// app's settings call the name - but that field falls back to the system name,
// and iOS hands out a plain "iPad" there, so a generic instance name is passed
// over for the host name (the iOS device name, e.g. "iPad-Pro.local").
std::string ReceiverLabel(const MdnsReceiver& receiver)
{
    bool generic = receiver.instance.empty() || receiver.instance == "iPad" || receiver.instance == "iPhone" ||
                   receiver.instance == "OpenDisplay";
    if (!generic)
        return receiver.instance;

    std::string host = receiver.host;
    const std::string suffix = ".local";
    if (host.size() > suffix.size() && host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0)
        host.resize(host.size() - suffix.size());
    return host.empty() ? receiver.instance : host;
}

void MergeDiscovered(TrayContext* ctx, const std::vector<MdnsReceiver>& receivers)
{
    if (receivers.empty())
        return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(ctx->discoveredMutex);
        // Merged, not replaced: an iPad that is asleep doesn't answer, and
        // dropping its name would make the menu flip back to a raw address.
        for (const MdnsReceiver& receiver : receivers) {
            const std::string label = ReceiverLabel(receiver);
            std::string& name = ctx->discovered[receiver.address];
            changed |= name != label;
            name = label;
            if (!receiver.id.empty()) {
                std::string& addr = ctx->discoveredById[receiver.id];
                changed |= addr != receiver.address;
                addr = receiver.address;
                ctx->discoveredIdLabel[receiver.id] = label;
            }
        }
    }
    if (changed && ctx->hwnd)
        PostMessageW(ctx->hwnd, WM_APP_STATUS, 0, 0); // names show in the tooltip
}

// No query timer: one browse at start, then whatever the receivers announce
// (they do on launch and on joining a network), a fresh browse when the
// network changes, and one when the user opens the menu or Settings.
void RunDiscovery(TrayContext* ctx)
{
    constexpr int kBrowseMs = 800;
    MergeDiscovered(ctx, BrowseReceivers(kBrowseMs));

    MdnsListener listener;
    std::vector<MdnsReceiver> heard;
    while (ctx->discoveryRunning) {
        switch (listener.Wait(ctx->discoveryStop, ctx->discoveryWake, heard)) {
            case MdnsListener::Event::Stop:
                return;
            case MdnsListener::Event::Heard:
                MergeDiscovered(ctx, heard);
                break;
            case MdnsListener::Event::Wake:
            case MdnsListener::Event::NetworkChanged:
                MergeDiscovered(ctx, BrowseReceivers(kBrowseMs));
                break;
        }
    }
}

bool AnyStreaming(const TrayContext* ctx)
{
    for (const auto& app : ctx->apps)
        if (app->GetState() == SenderApp::State::Streaming)
            return true;
    return false;
}

bool AnyRunning(const TrayContext* ctx)
{
    for (const auto& app : ctx->apps)
        if (app->IsRunning())
            return true;
    return false;
}

HICON MakeStatusIcon(COLORREF dotColor)
{
    constexpr int S = 32;
    HDC screen = GetDC(nullptr);
    HDC colorDC = CreateCompatibleDC(screen);
    HDC maskDC = CreateCompatibleDC(screen);
    HBITMAP colorBmp = CreateCompatibleBitmap(screen, S, S);
    HBITMAP maskBmp = CreateBitmap(S, S, 1, 1, nullptr);
    ReleaseDC(nullptr, screen);

    HBITMAP oldColor = static_cast<HBITMAP>(SelectObject(colorDC, colorBmp));
    HBITMAP oldMask = static_cast<HBITMAP>(SelectObject(maskDC, maskBmp));

    RECT rc{0, 0, S, S};
    FillRect(colorDC, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    FillRect(maskDC, &rc, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));

    auto opaqueMask = [&] {
        SelectObject(maskDC, GetStockObject(BLACK_BRUSH));
        SelectObject(maskDC, GetStockObject(BLACK_PEN));
    };

    HBRUSH bodyBrush = CreateSolidBrush(RGB(55, 65, 90));
    HPEN edgePen = CreatePen(PS_SOLID, 1, RGB(20, 24, 34));
    SelectObject(colorDC, bodyBrush);
    SelectObject(colorDC, edgePen);
    RoundRect(colorDC, 2, 5, 30, 23, 5, 5);
    Rectangle(colorDC, 13, 22, 19, 27);
    Rectangle(colorDC, 8, 27, 24, 30);
    opaqueMask();
    RoundRect(maskDC, 2, 5, 30, 23, 5, 5);
    Rectangle(maskDC, 13, 22, 19, 27);
    Rectangle(maskDC, 8, 27, 24, 30);

    HBRUSH innerBrush = CreateSolidBrush(RGB(120, 150, 195));
    SelectObject(colorDC, innerBrush);
    SelectObject(colorDC, static_cast<HPEN>(GetStockObject(NULL_PEN)));
    RoundRect(colorDC, 5, 8, 27, 20, 3, 3);

    HBRUSH dotBrush = CreateSolidBrush(dotColor);
    HPEN dotPen = CreatePen(PS_SOLID, 1, RGB(245, 245, 245));
    SelectObject(colorDC, dotBrush);
    SelectObject(colorDC, dotPen);
    Ellipse(colorDC, 0, 0, 14, 14);
    opaqueMask();
    Ellipse(maskDC, 0, 0, 14, 14);

    SelectObject(colorDC, oldColor);
    SelectObject(maskDC, oldMask);
    DeleteDC(colorDC);
    DeleteDC(maskDC);
    DeleteObject(bodyBrush);
    DeleteObject(edgePen);
    DeleteObject(innerBrush);
    DeleteObject(dotBrush);
    DeleteObject(dotPen);

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = colorBmp;
    ii.hbmMask = maskBmp;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(colorBmp);
    DeleteObject(maskBmp);
    return icon;
}

HICON PickIcon(TrayContext* ctx)
{
    if (ctx->cfg.devices.empty())
        return ctx->iconGrey;
    if (AnyStreaming(ctx))
        return ctx->iconGreen;
    return ctx->iconRed;
}

// %APPDATA%\opendisplay-win, where the layout and window snapshots live.
std::wstring AppDataDirW()
{
    wchar_t* appdata = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&appdata, &len, L"APPDATA") != 0 || appdata == nullptr)
        return L".";
    std::wstring dir = std::wstring(appdata) + L"\\opendisplay-win";
    free(appdata);
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring TopologySnapshotPath()
{
    return AppDataDirW() + L"\\topology.snapshot";
}

std::wstring WindowSnapshotPath()
{
    return AppDataDirW() + L"\\windows.snapshot";
}

std::wstring Widen(const std::string& s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w)
{
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// A configured device is "<address>[ <name>]": everything up to the first space
// is the address, the rest is the label; without one the address is the label.
struct DeviceEntry {
    std::string address;
    std::string label;
};

DeviceEntry SplitDevice(const std::string& entry)
{
    size_t space = entry.find_first_of(" \t");
    if (space == std::string::npos)
        return {entry, entry};

    std::string address = entry.substr(0, space);
    size_t nameStart = entry.find_first_not_of(" \t", space);
    if (nameStart == std::string::npos)
        return {address, address};

    size_t nameEnd = entry.find_last_not_of(" \t");
    return {address, entry.substr(nameStart, nameEnd - nameStart + 1)};
}

bool IsLoopbackHost(const std::string& host)
{
    return host == "127.0.0.1" || host == "::1" || host == "localhost";
}

// USB-discovery leftovers used 127.0.0.1 + serial as the Your iPads row.
// Nearby (Wi-Fi) adds always store a LAN IP; USB is only a later transport.
bool IsUsbOnlyPlaceholder(const std::string& device)
{
    return IsLoopbackHost(SplitDevice(device).address);
}

void PruneUsbOnlyPlaceholders(std::vector<std::string>& devices,
                              std::map<std::string, std::string>* pendingIds)
{
    std::vector<std::string> kept;
    kept.reserve(devices.size());
    for (const std::string& device : devices) {
        if (IsUsbOnlyPlaceholder(device)) {
            if (pendingIds)
                pendingIds->erase(SplitDevice(device).address);
            continue;
        }
        kept.push_back(device);
    }
    devices = std::move(kept);
}

bool IsElevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION el{};
    DWORD size = sizeof(el);
    bool ok = GetTokenInformation(token, TokenElevation, &el, sizeof(el), &size) != 0;
    CloseHandle(token);
    return ok && el.TokenIsElevated;
}

const wchar_t* const kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* const kRunValue = L"opendisplay-win";

bool IsAutostartEnabled()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;
    bool exists = RegQueryValueExW(key, kRunValue, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(key);
    return exists;
}

void SetAutostart(bool enable)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS)
        return;
    if (enable) {
        wchar_t exe[MAX_PATH];
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) {
            std::wstring val = L"\"" + std::wstring(exe) + L"\"";
            RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()),
                           static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(key, kRunValue);
    }
    RegCloseKey(key);
}

// Prefer the live address from mDNS when we have a stored TXT id.
std::string ResolveDeviceAddress(const TrayContext* ctx, size_t index)
{
    DeviceEntry entry = SplitDevice(ctx->cfg.devices[index]);
    if (index < ctx->cfg.deviceIds.size() && !ctx->cfg.deviceIds[index].empty()) {
        std::lock_guard<std::mutex> lock(ctx->discoveredMutex);
        auto it = ctx->discoveredById.find(ctx->cfg.deviceIds[index]);
        if (it != ctx->discoveredById.end() && !it->second.empty())
            return it->second;
    }
    return entry.address;
}

// The iPad's Bonjour TXT id saved with this entry (empty if none).
std::string EntryId(const TrayContext* ctx, size_t index)
{
    return index < ctx->cfg.deviceIds.size() ? ctx->cfg.deviceIds[index] : std::string{};
}

// Ids the senders learned from a Wi-Fi hello at a typed-in address: saved
// once per change, so USB and the next start match on them.
void SaveLearnedIds(TrayContext* ctx)
{
    Config& cfg = ctx->cfg;
    cfg.deviceIds.resize(cfg.devices.size());
    cfg.deviceIdFromHello.resize(cfg.devices.size());
    bool changed = false;
    for (size_t i = 0; i < ctx->apps.size() && i < cfg.devices.size(); ++i) {
        if (!cfg.IdFollowsHello(i))
            continue;
        const std::string id = ctx->apps[i]->EntryId();
        if (id.empty() || id == cfg.deviceIds[i])
            continue;
        cfg.deviceIds[i] = id;
        cfg.deviceIdFromHello[i] = "1";
        changed = true;
    }
    if (!changed)
        return;
    // Senders write USB bindings to the file: keep those, not the tray's copy.
    const Config onDisk = Config::Load();
    cfg.usbLinkSerials = onDisk.usbLinkSerials;
    cfg.usbLinkIds = onDisk.usbLinkIds;
    cfg.panelIds = onDisk.panelIds;
    cfg.panelSizes = onDisk.panelSizes;
    cfg.ignoreDecodeBudget = onDisk.ignoreDecodeBudget; // file-only key, may be hand-edited
    cfg.Save();
}

std::wstring DeviceLabel(const TrayContext* ctx, size_t index)
{
    DeviceEntry entry = SplitDevice(ctx->cfg.devices[index]);
    if (entry.label != entry.address)
        return Widen(entry.label);

    if (index < ctx->cfg.deviceIds.size() && !ctx->cfg.deviceIds[index].empty()) {
        std::lock_guard<std::mutex> lock(ctx->discoveredMutex);
        auto byId = ctx->discoveredIdLabel.find(ctx->cfg.deviceIds[index]);
        if (byId != ctx->discoveredIdLabel.end())
            return Widen(byId->second);
    }

    std::lock_guard<std::mutex> lock(ctx->discoveredMutex);
    auto discovered = ctx->discovered.find(entry.address);
    return Widen(discovered != ctx->discovered.end() ? discovered->second : entry.address);
}

// Label of the iPad whose sender holds the display this one waits for.
std::wstring HolderLabel(const TrayContext* ctx, const SenderApp& app)
{
    const void* holder = app.BlockedByApp();
    for (size_t i = 0; holder && i < ctx->apps.size() && i < ctx->cfg.devices.size(); ++i)
        if (ctx->apps[i].get() == holder)
            return DeviceLabel(ctx, i);
    return {};
}

std::wstring DeviceStatusText(const TrayContext* ctx, size_t index)
{
    std::wstring text = DeviceLabel(ctx, index);
    const SenderApp& app = *ctx->apps[index];
    switch (app.GetState()) {
        case SenderApp::State::Streaming: {
            const wchar_t* link = L"";
            switch (app.GetTransport()) {
                case SenderApp::Transport::Usb:
                    link = L" (USB)";
                    break;
                case SenderApp::Transport::Wifi:
                    link = L" (Wi-Fi)";
                    break;
                default:
                    break;
            }
            return text + L"  Connected" + link;
        }
        case SenderApp::State::Connecting:
            return text + L"  Connecting...";
        case SenderApp::State::Blocked: {
            const std::wstring holder = HolderLabel(ctx, app);
            if (app.BlockedExclusive() && !holder.empty())
                return text + L"  Waiting - screen in use by " + holder;
            const uint32_t bw = app.BlockedByWidth(), bh = app.BlockedByHeight();
            if (bw && bh)
                return text + L"  Waiting for " + std::to_wstring(bw) + L"x" + std::to_wstring(bh);
            if (!holder.empty())
                return text + L"  Waiting for " + holder;
            return text + L"  Waiting for the display";
        }
        case SenderApp::State::DriverMissing:
            return text + L"  Display driver missing";
        default:
            return text + L"  Not connected";
    }
}

// Keeps the "main screen + portrait iPad" arrangement honest across display
// changes. A reconnect, a user switching which screen is primary, or Windows
// pulling the head back into a clone all leave the head somewhere else, and
// Windows never puts the windows back by itself.
//
// `reason` only goes into the log. Safe to call often: it changes the desktop
// only when the head is not where the configured layout says it should be.
void ReconcileDualScreen(TrayContext* ctx, const char* reason)
{
    const od::DualScreenState st = od::QueryDualScreenState();
    const bool streaming = AnyStreaming(ctx);
    const bool wantLayout = ctx->cfg.ipadSide == "left" || ctx->cfg.ipadSide == "right";
    od::IpadSide want = od::IpadSide::Off;
    od::ParseSide(ctx->cfg.ipadSide, want);

    // Refresh the window snapshot while the head is still there: an unexpected
    // head loss pushes its windows onto the main screen and nothing would
    // remember where they were.
    if (ctx->cfg.restoreWindows && st.ipadPresent)
        od::SaveSnapshot(WindowSnapshotPath(), od::TakeSnapshot(st.ipadRect));

    const bool headCameBack = st.ipadPresent && !ctx->wasIpadPresent;
    ctx->wasIpadPresent = st.ipadPresent;

    // Nothing to arrange while nothing streams, or while the head is away -
    // the sender re-attaches it and the next display change runs again.
    if (!streaming || !st.ipadPresent)
        return;

    if (wantLayout) {
        std::string why;
        if (!od::IsHeadArranged(st, want, &why)) {
            Logf("mtt", "re-applying the iPad layout (%s): %s\n", reason, why.c_str());
            std::string detail;
            // keepCurrentMode: the head is streaming, so its size and rotation
            // belong to the sender and must survive the re-arrangement.
            if (!od::ApplyDualScreenLayout(want, &detail, /*keepCurrentMode=*/true)) {
                Logf("mtt", "iPad layout not applied: %s\n", detail.c_str());
                return;
            }
        }
    }

    const od::DualScreenState now = od::QueryDualScreenState();
    if (!now.ipadPresent)
        return;
    if (ctx->cfg.hideTaskbarOnIpad)
        od::SetTaskbarAutoHide(MonitorFromRect(&now.ipadRect, MONITOR_DEFAULTTONEAREST), true);
    // Only when the head has just come back: putting windows back on every
    // display change would fight a user who moved them on purpose.
    if (ctx->cfg.restoreWindows && headCameBack) {
        od::WindowSnapshot snap;
        if (od::LoadSnapshot(WindowSnapshotPath(), snap))
            od::RestoreSnapshot(snap, now.ipadRect, now.primaryRect);
    }
}

void SyncDualScreen(TrayContext* ctx)
{
    ReconcileDualScreen(ctx, "connection");
}

void UpdateStatus(TrayContext* ctx)
{
    SyncDualScreen(ctx);
    std::wstring tip = L"OpenDisplay";
    if (ctx->cfg.devices.empty()) {
        tip += L" - no iPad configured";
    } else {
        for (size_t i = 0; i < ctx->cfg.devices.size(); ++i)
            tip += (i == 0 ? L" - " : L" | ") + DeviceStatusText(ctx, i);
    }

    ctx->nid.hIcon = PickIcon(ctx);
    wcsncpy_s(ctx->nid.szTip, tip.c_str(), _TRUNCATE);
    ctx->nid.uFlags = NIF_ICON | NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &ctx->nid);

    // The chosen display driver is missing: say so instead of silently using
    // the other one (Settings > Advanced > Display driver).
    std::string problem;
    for (const auto& app : ctx->apps) {
        if (app->GetState() == SenderApp::State::DriverMissing) {
            problem = app->StatusDetail();
            break;
        }
    }
    if (!problem.empty() && problem != ctx->shownDriverProblem) {
        NOTIFYICONDATAW info = ctx->nid;
        info.uFlags = NIF_INFO;
        info.dwInfoFlags = NIIF_WARNING;
        wcsncpy_s(info.szInfoTitle, L"OpenDisplay", _TRUNCATE);
        const std::wstring msg = Widen(problem) + L" Change it in Settings > Advanced > Display driver.";
        wcsncpy_s(info.szInfo, msg.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &info);
    }
    ctx->shownDriverProblem = problem;

    // MTT drives one iPad: a second one that connects waits, and says so once.
    ctx->shownInUse.resize(ctx->apps.size(), false);
    for (size_t i = 0; i < ctx->apps.size() && i < ctx->cfg.devices.size(); ++i) {
        const SenderApp& app = *ctx->apps[i];
        const bool waiting = app.GetState() == SenderApp::State::Blocked && app.BlockedExclusive();
        if (!waiting) {
            ctx->shownInUse[i] = false;
            continue;
        }
        if (ctx->shownInUse[i])
            continue;
        const std::wstring holder = HolderLabel(ctx, app);
        if (holder.empty())
            continue;
        ctx->shownInUse[i] = true;
        NOTIFYICONDATAW info = ctx->nid;
        info.uFlags = NIF_INFO;
        info.dwInfoFlags = NIIF_INFO;
        wcsncpy_s(info.szInfoTitle, L"OpenDisplay", _TRUNCATE);
        const std::wstring msg = DeviceLabel(ctx, i) + L" is waiting: the screen is in use by " + holder +
                                 L". It connects when that iPad disconnects. (Parsec in Settings > Advanced "
                                 L"drives several iPads.)";
        wcsncpy_s(info.szInfo, msg.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &info);
    }
}

// Settings > Advanced "Display driver" combo; index order matches kBackendValues.
const char* const kBackendValues[] = {"auto", "mtt", "parsec"};

void FillBackendCombo(HWND dlg, const std::string& value)
{
    HWND cb = GetDlgItem(dlg, IDC_DISPLAY_BACKEND);
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Auto"));
    SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"MTT (1 iPad)"));
    SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Parsec (multiple iPads)"));
    int sel = 0;
    for (int i = 0; i < 3; ++i)
        if (value == kBackendValues[i])
            sel = i;
    SendMessageW(cb, CB_SETCURSEL, sel, 0);
}

std::string ReadBackendCombo(HWND dlg)
{
    const LRESULT sel = SendDlgItemMessageW(dlg, IDC_DISPLAY_BACKEND, CB_GETCURSEL, 0, 0);
    return (sel >= 0 && sel < 3) ? kBackendValues[sel] : "auto";
}

void ApplyAndRestart(TrayContext* ctx)
{
    RebuildSenders(ctx);
    for (size_t i = 0; i < ctx->apps.size(); ++i)
        ctx->apps[i]->Start(ResolveDeviceAddress(ctx, i), ctx->cfg.port, EntryId(ctx, i), ctx->cfg.IdFollowsHello(i));
    UpdateStatus(ctx);
}

void FillPictureCombo(HWND dlg)
{
    HWND cb = GetDlgItem(dlg, IDC_PICTURE_PRESET);
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);
    SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Faster response"));
    SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Balanced"));
    SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Sharper"));
}

void SelectPictureCombo(HWND dlg, const std::string& preset)
{
    int idx = 0;
    if (preset == "balanced")
        idx = 1;
    else if (preset == "quality")
        idx = 2;
    SendDlgItemMessageW(dlg, IDC_PICTURE_PRESET, CB_SETCURSEL, idx, 0);
}

std::string ReadPictureCombo(HWND dlg)
{
    LRESULT i = SendDlgItemMessageW(dlg, IDC_PICTURE_PRESET, CB_GETCURSEL, 0, 0);
    if (i == 1)
        return "balanced";
    if (i == 2)
        return "quality";
    return "speed";
}

void FillEncodeCombos(HWND dlg)
{
    auto fillMode = [&](int id) {
        HWND cb = GetDlgItem(dlg, id);
        SendMessageW(cb, CB_RESETCONTENT, 0, 0);
        SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Dynamic"));
        SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Fixed"));
    };
    auto fillPreset = [&](int id) {
        HWND cb = GetDlgItem(dlg, id);
        SendMessageW(cb, CB_RESETCONTENT, 0, 0);
        SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Speed"));
        SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Balanced"));
        SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Quality"));
    };
    fillMode(IDC_USB_ENCODE_MODE);
    fillMode(IDC_WIFI_ENCODE_MODE);
    fillPreset(IDC_USB_ENCODE_PRESET);
    fillPreset(IDC_WIFI_ENCODE_PRESET);
}

void SelectEncodeCombos(HWND dlg, const Config& cfg)
{
    auto selMode = [&](int id, const std::string& mode) {
        SendDlgItemMessageW(dlg, id, CB_SETCURSEL, mode == "fixed" ? 1 : 0, 0);
    };
    auto selPreset = [&](int id, const std::string& preset) {
        int idx = 0;
        if (preset == "balanced")
            idx = 1;
        else if (preset == "quality")
            idx = 2;
        SendDlgItemMessageW(dlg, id, CB_SETCURSEL, idx, 0);
    };
    selMode(IDC_USB_ENCODE_MODE, cfg.usbEncodeMode);
    selMode(IDC_WIFI_ENCODE_MODE, cfg.wifiEncodeMode);
    selPreset(IDC_USB_ENCODE_PRESET, cfg.usbEncodePreset);
    selPreset(IDC_WIFI_ENCODE_PRESET, cfg.wifiEncodePreset);
}

void ReadEncodeCombos(HWND dlg, Config& cfg)
{
    auto modeOf = [&](int id) -> std::string {
        return SendDlgItemMessageW(dlg, id, CB_GETCURSEL, 0, 0) == 1 ? "fixed" : "dynamic";
    };
    auto presetOf = [&](int id) -> std::string {
        LRESULT i = SendDlgItemMessageW(dlg, id, CB_GETCURSEL, 0, 0);
        if (i == 1)
            return "balanced";
        if (i == 2)
            return "quality";
        return "speed";
    };
    cfg.usbEncodeMode = modeOf(IDC_USB_ENCODE_MODE);
    cfg.wifiEncodeMode = modeOf(IDC_WIFI_ENCODE_MODE);
    cfg.usbEncodePreset = presetOf(IDC_USB_ENCODE_PRESET);
    cfg.wifiEncodePreset = presetOf(IDC_WIFI_ENCODE_PRESET);
}

void SyncDevicesEdit(HWND dlg, const SettingsDlgState* state);
void RefreshSavedList(HWND dlg, SettingsDlgState* state);
void ReadDevicesEdit(HWND dlg, SettingsDlgState* state);

const int kGeneralControlIds[] = {
    IDC_LEAD_HINT, IDC_NEARBY_GROUP, IDC_NEARBY, IDC_REFRESH_NEARBY, IDC_NEARBY_HINT, IDC_ADD_NEARBY,
    IDC_REMOVE_SAVED, IDC_SAVED_GROUP, IDC_SAVED, IDC_CONNECTION_GROUP, IDC_AUTORECONNECT,
    IDC_USB_WIFI_FAILOVER, IDC_AUTOSTART, IDC_QUALITY_GROUP, IDC_QUALITY_LABEL, IDC_PICTURE_PRESET,
};

const int kAdvancedControlIds[] = {
    IDC_ADV_MANUAL_GROUP, IDC_ADV_MANUAL_HINT, IDC_DEVICES, IDC_ADV_MANUAL_EXAMPLE,
    IDC_ADV_PORT_LABEL, IDC_PORT, IDC_ADV_BACKEND_LABEL, IDC_DISPLAY_BACKEND, IDC_SEPARATE_USB_WIFI,
    IDC_ADV_USB_LABEL, IDC_ADV_USB_MODE_LABEL, IDC_USB_ENCODE_MODE,
    IDC_ADV_USB_PRESET_LABEL, IDC_USB_ENCODE_PRESET,
    IDC_ADV_WIFI_LABEL, IDC_ADV_WIFI_MODE_LABEL, IDC_WIFI_ENCODE_MODE,
    IDC_ADV_WIFI_PRESET_LABEL, IDC_WIFI_ENCODE_PRESET,
    IDC_RESTART_ADMIN, IDC_ADMIN_NOTE,
};

void UpdateSeparateEncodeEnable(HWND dlg, bool advancedVisible)
{
    // Separate USB/Wi-Fi combos only useful when Advanced is showing and that checkbox is on.
    const bool separate = IsDlgButtonChecked(dlg, IDC_SEPARATE_USB_WIFI) == BST_CHECKED;
    const BOOL enableSeparate = (advancedVisible && separate) ? TRUE : FALSE;
    for (int id : {IDC_USB_ENCODE_MODE, IDC_USB_ENCODE_PRESET, IDC_WIFI_ENCODE_MODE, IDC_WIFI_ENCODE_PRESET,
                   IDC_ADV_USB_LABEL, IDC_ADV_USB_MODE_LABEL, IDC_ADV_USB_PRESET_LABEL, IDC_ADV_WIFI_LABEL,
                   IDC_ADV_WIFI_MODE_LABEL, IDC_ADV_WIFI_PRESET_LABEL})
        EnableWindow(GetDlgItem(dlg, id), enableSeparate);
}

void ShowSettingsTab(HWND dlg, SettingsDlgState* state, int tab)
{
    // Sync devices list <-> advanced multiline when leaving/entering Advanced.
    if (state->settingsTab == 1 && tab != 1) {
        ReadDevicesEdit(dlg, state);
        RefreshSavedList(dlg, state);
    } else if (tab == 1 && state->settingsTab != 1) {
        SyncDevicesEdit(dlg, state);
    }

    state->settingsTab = tab;
    const bool general = (tab == 0);
    for (int id : kGeneralControlIds)
        ShowWindow(GetDlgItem(dlg, id), general ? SW_SHOW : SW_HIDE);
    for (int id : kAdvancedControlIds)
        ShowWindow(GetDlgItem(dlg, id), general ? SW_HIDE : SW_SHOW);
    UpdateSeparateEncodeEnable(dlg, !general);
}

void InitSettingsTabs(HWND dlg)
{
    HWND tabs = GetDlgItem(dlg, IDC_SETTINGS_TABS);
    TCITEMW item{};
    item.mask = TCIF_TEXT;
    item.pszText = const_cast<wchar_t*>(L"General");
    TabCtrl_InsertItem(tabs, 0, &item);
    item.pszText = const_cast<wchar_t*>(L"Advanced");
    TabCtrl_InsertItem(tabs, 1, &item);
    TabCtrl_SetCurSel(tabs, 0);
}

// Enlarge the tab control to the band above OK/Cancel, then place General /
// Advanced siblings inside TCM_ADJUSTRECT's display rect so content sits in
// the tab page frame (not below a short strip).
void LayoutSettingsTabPages(HWND dlg)
{
    HWND tabs = GetDlgItem(dlg, IDC_SETTINGS_TABS);
    HWND ok = GetDlgItem(dlg, IDOK);
    if (!tabs || !ok)
        return;

    RECT dlgClient{};
    GetClientRect(dlg, &dlgClient);

    RECT okRect{};
    GetWindowRect(ok, &okRect);
    MapWindowPoints(HWND_DESKTOP, dlg, reinterpret_cast<POINT*>(&okRect), 2);

    // Match resources.rc margins: 8 DU inset; small gap above OK/Cancel.
    RECT margin{8, 6, 8, 8};
    MapDialogRect(dlg, &margin);
    const int gap = margin.bottom; // 8 DU -> px
    const int left = margin.left;
    const int top = margin.top;
    const int right = dlgClient.right - margin.right;
    const int bottom = okRect.top - gap;
    if (right <= left || bottom <= top)
        return;

    SetWindowPos(tabs, HWND_BOTTOM, left, top, right - left, bottom - top,
                 SWP_NOACTIVATE);

    RECT display{};
    GetClientRect(tabs, &display);
    TabCtrl_AdjustRect(tabs, FALSE, &display);
    MapWindowPoints(tabs, dlg, reinterpret_cast<POINT*>(&display), 2);

    // Center the page content (extent from resources.rc, dialog units) in the tab.
    RECT design{16, 34, 324, 264};
    MapDialogRect(dlg, &design);

    const int dx = (display.left + display.right - design.left - design.right) / 2;
    const int dy = (display.top + display.bottom - design.top - design.bottom) / 2;

    auto moveId = [&](int id) {
        HWND ctl = GetDlgItem(dlg, id);
        if (!ctl)
            return;
        RECT rc{};
        GetWindowRect(ctl, &rc);
        MapWindowPoints(HWND_DESKTOP, dlg, reinterpret_cast<POINT*>(&rc), 2);
        OffsetRect(&rc, dx, dy);
        SetWindowPos(ctl, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    };

    for (int id : kGeneralControlIds)
        moveId(id);
    for (int id : kAdvancedControlIds)
        moveId(id);
}


void SetNearbyHint(HWND dlg, bool empty)
{
    // Short one-liner next to Refresh; Add > is enough when the list has rows.
    const wchar_t* text = empty ? L"None found on this Wi-Fi." : L"";
    SetDlgItemTextW(dlg, IDC_NEARBY_HINT, text);
}

void SyncDevicesEdit(HWND dlg, const SettingsDlgState* state)
{
    std::wstring list;
    for (const std::string& device : state->devices)
        list += Widen(device) + L"\r\n";
    SetDlgItemTextW(dlg, IDC_DEVICES, list.c_str());
}

void RefreshSavedList(HWND dlg, SettingsDlgState* state)
{
    PruneUsbOnlyPlaceholders(state->devices, &state->pendingIds);

    HWND list = GetDlgItem(dlg, IDC_SAVED);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (const std::string& device : state->devices) {
        DeviceEntry entry = SplitDevice(device);
        std::string label = entry.label;

        // Prefer live Wi-Fi / mDNS host name when we know the device id.
        auto idIt = state->pendingIds.find(entry.address);
        if (idIt != state->pendingIds.end() && !idIt->second.empty() && state->tray) {
            std::lock_guard<std::mutex> lock(state->tray->discoveredMutex);
            auto byId = state->tray->discoveredIdLabel.find(idIt->second);
            if (byId != state->tray->discoveredIdLabel.end() && !byId->second.empty())
                label = byId->second;
        } else if (state->tray) {
            std::lock_guard<std::mutex> lock(state->tray->discoveredMutex);
            auto byAddr = state->tray->discovered.find(entry.address);
            if (byAddr != state->tray->discovered.end() && !byAddr->second.empty())
                label = byAddr->second;
        }

        std::wstring line = Widen(label);
        if (label != entry.address) {
            line += L"  (";
            line += Widen(entry.address);
            line += L")";
        }
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line.c_str()));
    }
}

// Pull the advanced multiline edit back into state->devices (manual add / rename).
void ReadDevicesEdit(HWND dlg, SettingsDlgState* state)
{
    wchar_t buf[4096] = {};
    GetDlgItemTextW(dlg, IDC_DEVICES, buf, static_cast<int>(std::size(buf)));
    state->devices.clear();
    std::wstring text(buf);
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find_first_of(L"\r\n", pos);
        if (end == std::wstring::npos)
            end = text.size();
        std::wstring line = text.substr(pos, end - pos);
        size_t first = line.find_first_not_of(L" \t");
        size_t last = line.find_last_not_of(L" \t");
        if (first != std::wstring::npos) {
            std::string device = Narrow(line.substr(first, last - first + 1));
            if (IsUsbOnlyPlaceholder(device))
                continue; // never re-admit USB-only leftover rows
            std::string address = SplitDevice(device).address;
            bool known = false;
            for (const std::string& existing : state->devices)
                known = known || SplitDevice(existing).address == address;
            if (!known)
                state->devices.push_back(device);
        }
        pos = end + 1;
    }
}

NearbyEntry WifiOnlyEntry(const MdnsReceiver& receiver)
{
    NearbyEntry e;
    e.address = receiver.address;
    e.label = ReceiverLabel(receiver);
    e.id = receiver.id;
    e.viaWifi = true;
    return e;
}

// Nearby = Wi-Fi (mDNS) only. USB devices still connect via Your iPads / usbmux;
// they are not listed here for discovery.
std::vector<NearbyEntry> BuildNearbyEntries(const std::vector<MdnsReceiver>& wifi)
{
    std::vector<NearbyEntry> out;
    out.reserve(wifi.size());
    for (const MdnsReceiver& r : wifi)
        out.push_back(WifiOnlyEntry(r));
    return out;
}

void RefreshNearbyList(HWND dlg, SettingsDlgState* state)
{
    const std::vector<MdnsReceiver> wifi = BrowseReceivers(800);
    state->nearby = BuildNearbyEntries(wifi);

    HWND list = GetDlgItem(dlg, IDC_NEARBY);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (const NearbyEntry& entry : state->nearby) {
        std::wstring line = Widen(entry.label);
        line += L"  (";
        line += Widen(entry.address);
        line += L")";
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line.c_str()));
    }
    SetNearbyHint(dlg, state->nearby.empty());
}

void OnRefreshNearby(HWND dlg, SettingsDlgState* state)
{
    SetDlgItemTextW(dlg, IDC_NEARBY_HINT, L"Looking...");
    UpdateWindow(GetDlgItem(dlg, IDC_NEARBY_HINT));
    RefreshNearbyList(dlg, state);
}

void AddSelectedNearby(HWND dlg, SettingsDlgState* state)
{
    HWND list = GetDlgItem(dlg, IDC_NEARBY);
    LRESULT sel = SendMessageW(list, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR || sel < 0 || static_cast<size_t>(sel) >= state->nearby.size())
        return;

    const NearbyEntry& receiver = state->nearby[static_cast<size_t>(sel)];
    if (IsLoopbackHost(receiver.address) || !receiver.viaWifi)
        return; // Your iPads only accepts Wi-Fi Nearby discoveries
    for (size_t i = 0; i < state->devices.size(); ++i) {
        if (SplitDevice(state->devices[i]).address == receiver.address) {
            // Already listed, typed in without an id: take the one Nearby
            // reports, so USB can match this iPad. Saved with the dialog.
            std::string& id = state->pendingIds[receiver.address];
            if (id.empty() && !receiver.id.empty()) {
                id = receiver.id;
                RefreshSavedList(dlg, state);
                SyncDevicesEdit(dlg, state);
            }
            return; // no duplicate
        }
        if (!receiver.id.empty()) {
            auto it = state->pendingIds.find(SplitDevice(state->devices[i]).address);
            if (it != state->pendingIds.end() && it->second == receiver.id)
                return;
        }
    }

    std::string entry = receiver.address;
    if (!receiver.label.empty() && receiver.label != receiver.address)
        entry += " " + receiver.label;

    state->devices.push_back(entry);
    if (!receiver.id.empty())
        state->pendingIds[receiver.address] = receiver.id;
    // USB-only Add: remember serial so a later hello can bind without re-guessing.
    if (receiver.viaUsb && !receiver.usbSerial.empty() && !receiver.id.empty() && state->cfg)
        state->cfg->RememberUsbSerialId(receiver.usbSerial, receiver.id);
    RefreshSavedList(dlg, state);
    SyncDevicesEdit(dlg, state);
}

void RemoveSelectedSaved(HWND dlg, SettingsDlgState* state)
{
    HWND list = GetDlgItem(dlg, IDC_SAVED);
    LRESULT sel = SendMessageW(list, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR || sel < 0 || static_cast<size_t>(sel) >= state->devices.size())
        return;
    state->devices.erase(state->devices.begin() + static_cast<size_t>(sel));
    RefreshSavedList(dlg, state);
    SyncDevicesEdit(dlg, state);
}

bool RelaunchElevated(HWND hwnd, TrayContext* ctx)
{
    for (auto& app : ctx->apps)
        app->Stop();
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.nShow = SW_NORMAL;
    if (ShellExecuteExW(&sei)) {
        DestroyWindow(hwnd);
        return true;
    }
    ApplyAndRestart(ctx);
    return false;
}

INT_PTR CALLBACK SettingsDlgProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_INITDIALOG: {
            auto* state = reinterpret_cast<SettingsDlgState*>(lParam);
            SetWindowLongPtrW(dlg, GWLP_USERDATA, static_cast<LONG_PTR>(lParam));
            Config* cfg = state->cfg;

            state->devices = cfg->devices;
            PruneUsbOnlyPlaceholders(state->devices, &state->pendingIds);

            // Seed pending ids from the saved config so hand-edited nicknames keep ids.
            cfg->deviceIds.resize(cfg->devices.size());
            for (size_t i = 0; i < cfg->devices.size(); ++i) {
                if (IsUsbOnlyPlaceholder(cfg->devices[i]))
                    continue;
                if (!cfg->deviceIds[i].empty())
                    state->pendingIds[SplitDevice(cfg->devices[i]).address] = cfg->deviceIds[i];
            }

            SyncDevicesEdit(dlg, state);
            RefreshSavedList(dlg, state);
            SetDlgItemInt(dlg, IDC_PORT, cfg->port, FALSE);
            CheckDlgButton(dlg, IDC_AUTORECONNECT, cfg->autoReconnect ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(dlg, IDC_USB_WIFI_FAILOVER, cfg->usbWifiFailover ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(dlg, IDC_AUTOSTART, IsAutostartEnabled() ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(dlg, IDC_SEPARATE_USB_WIFI, cfg->separateUsbWifiPicture ? BST_CHECKED : BST_UNCHECKED);

            FillPictureCombo(dlg);
            SelectPictureCombo(dlg, cfg->picturePreset);
            FillEncodeCombos(dlg);
            FillBackendCombo(dlg, cfg->displayBackend);
            SelectEncodeCombos(dlg, *cfg);

            // The controls are the tab's siblings: give the dialog the tab body's
            // background, or they paint a different shade over it.
            EnableThemeDialogTexture(dlg, ETDT_ENABLETAB);
            InitSettingsTabs(dlg);
            LayoutSettingsTabPages(dlg);
            state->settingsTab = -1; // force first ShowSettingsTab to treat as switch-in
            ShowSettingsTab(dlg, state, 0);
            RefreshNearbyList(dlg, state);

            if (IsElevated())
                EnableWindow(GetDlgItem(dlg, IDC_RESTART_ADMIN), FALSE);
            return TRUE;
        }
        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<LPNMHDR>(lParam);
            if (hdr && hdr->idFrom == IDC_SETTINGS_TABS && hdr->code == TCN_SELCHANGE) {
                auto* state = reinterpret_cast<SettingsDlgState*>(GetWindowLongPtrW(dlg, GWLP_USERDATA));
                const int tab = TabCtrl_GetCurSel(hdr->hwndFrom);
                ShowSettingsTab(dlg, state, tab);
                return TRUE;
            }
            break;
        }
        case WM_COMMAND: {
            auto* state = reinterpret_cast<SettingsDlgState*>(GetWindowLongPtrW(dlg, GWLP_USERDATA));
            const int id = LOWORD(wParam);
            if (id == IDC_SEPARATE_USB_WIFI) {
                UpdateSeparateEncodeEnable(dlg, state->settingsTab == 1);
                return TRUE;
            }
            if (id == IDC_REFRESH_NEARBY) {
                OnRefreshNearby(dlg, state);
                return TRUE;
            }
            if (id == IDC_ADD_NEARBY) {
                AddSelectedNearby(dlg, state);
                return TRUE;
            }
            if (id == IDC_NEARBY && HIWORD(wParam) == LBN_DBLCLK) {
                AddSelectedNearby(dlg, state);
                return TRUE;
            }
            if (id == IDC_REMOVE_SAVED) {
                RemoveSelectedSaved(dlg, state);
                return TRUE;
            }
            if (id == IDC_RESTART_ADMIN)
                state->restartAdminRequested = true;
            if (id == IDOK || id == IDC_RESTART_ADMIN) {
                Config* cfg = state->cfg;

                // Multiline may be hidden on General; GetDlgItemText still works.
                ReadDevicesEdit(dlg, state);
                PruneUsbOnlyPlaceholders(state->devices, &state->pendingIds);

                // Hello-learned ids stay hello-learned while the address and
                // id are unchanged (also ones learned while this was open).
                std::map<std::string, std::string> learned; // address -> id
                cfg->deviceIds.resize(cfg->devices.size());
                cfg->deviceIdFromHello.resize(cfg->devices.size());
                for (size_t i = 0; i < cfg->devices.size(); ++i)
                    if (cfg->deviceIdFromHello[i] == "1" && !cfg->deviceIds[i].empty())
                        learned[SplitDevice(cfg->devices[i]).address] = cfg->deviceIds[i];

                cfg->devices = state->devices;
                std::vector<std::string> ids;
                std::vector<std::string> fromHello;
                ids.reserve(cfg->devices.size());
                fromHello.reserve(cfg->devices.size());
                for (const std::string& device : cfg->devices) {
                    const std::string address = SplitDevice(device).address;
                    auto it = state->pendingIds.find(address);
                    std::string id = it != state->pendingIds.end() ? it->second : std::string{};
                    auto was = learned.find(address);
                    if (id.empty() && was != learned.end())
                        id = was->second;
                    fromHello.push_back(was != learned.end() && was->second == id ? "1" : "");
                    ids.push_back(std::move(id));
                }
                cfg->deviceIds = std::move(ids);
                cfg->deviceIdFromHello = std::move(fromHello);

                BOOL ok = FALSE;
                UINT port = GetDlgItemInt(dlg, IDC_PORT, &ok, FALSE);
                if (ok && port > 0 && port <= 65535)
                    cfg->port = static_cast<uint16_t>(port);
                cfg->autoReconnect = IsDlgButtonChecked(dlg, IDC_AUTORECONNECT) == BST_CHECKED;
                cfg->usbWifiFailover = IsDlgButtonChecked(dlg, IDC_USB_WIFI_FAILOVER) == BST_CHECKED;
                cfg->displayBackend = ReadBackendCombo(dlg);
                SetAutostart(IsDlgButtonChecked(dlg, IDC_AUTOSTART) == BST_CHECKED);
                cfg->picturePreset = ReadPictureCombo(dlg);
                cfg->separateUsbWifiPicture = IsDlgButtonChecked(dlg, IDC_SEPARATE_USB_WIFI) == BST_CHECKED;
                ReadEncodeCombos(dlg, *cfg);
                if (!cfg->separateUsbWifiPicture)
                    cfg->SyncTransportsFromPicturePreset();
                EndDialog(dlg, IDOK);
                return TRUE;
            }
            if (id == IDCANCEL) {
                EndDialog(dlg, IDCANCEL);
                return TRUE;
            }
            break;
        }
    }
    return FALSE;
}

// S3: run one of our own one-off commands elevated (UAC) and wait for it.
bool RunElevatedSelfCommand(const std::wstring& args, DWORD* exitCode = nullptr)
{
    wchar_t exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0)
        return false;
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    if (!ShellExecuteExW(&sei) || sei.hProcess == nullptr)
        return false;
    WaitForSingleObject(sei.hProcess, 180000);
    DWORD code = 0;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (exitCode)
        *exitCode = code;
    return true;
}

// S3: one click puts the display driver back into a working state: drop
// leftover virtual monitors, re-attach the MTT head and regenerate the EDID
// for the largest panel we have ever seen (both orientations, R1).
void RunRepair(TrayContext* ctx)
{
    const int answer =
        MessageBoxW(ctx->hwnd,
                    L"Repair the virtual display?\n\n"
                    L"This removes leftover virtual monitors, re-attaches the MTT head and regenerates the "
                    L"EDID for the last iPad seen.\n\nWindows will ask for administrator rights.",
                    L"OpenDisplay - repair", MB_YESNO | MB_ICONQUESTION);
    if (answer != IDYES)
        return;

    DWORD code = 0;
    (void)RunElevatedSelfCommand(L"--cleanup-monitors", &code);
    bool ok = RunElevatedSelfCommand(L"--ensure-mtt-vdd", &code) && code == 0;

    uint32_t pl = 0, ps = 0;
    const Config onDisk = Config::Load();
    for (const std::string& id : onDisk.panelIds) {
        if (onDisk.PanelForId(id, pl, ps) && pl > 0 && ps > 0)
            break;
        pl = ps = 0;
    }
    const std::wstring edidArgs =
        pl > 0 && ps > 0 ? L"--ensure-mtt-edid " + std::to_wstring(pl) + L"x" + std::to_wstring(ps)
                         : std::wstring(L"--ensure-mtt-edid");
    // 2 = the files were written but the adapter did not restart; that is still
    // a usable state (the next connect re-verifies the offered modes).
    ok = RunElevatedSelfCommand(edidArgs, &code) && (code == 0 || code == 2) && ok;

    MessageBoxW(ctx->hwnd,
                ok ? L"Repair finished. Reconnect the iPad (tray menu -> Connect)."
                   : L"Repair did not complete. Details are in %APPDATA%\\opendisplay-win\\log.txt.",
                L"OpenDisplay - repair", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    ApplyAndRestart(ctx);
}

// S1: the four-step first-run path - driver, discovery, add, connect. Every
// step that can fail offers the fix instead of leaving the user in the log.
void RunSetupWizard(TrayContext* ctx)
{
    // Step 1 - is a virtual display driver usable?
    DisplayBackendSelection sel = SelectDisplayBackend(ctx->cfg.displayBackend);
    if (!sel.driverInstalled) {
        const std::wstring problem =
            L"Step 1 of 4 - display driver\n\nThe virtual display is not ready:\n\n" + Widen(sel.problem) +
            L"\n\nRun the repair now? (Windows will ask for administrator rights.)";
        if (MessageBoxW(ctx->hwnd, problem.c_str(), L"OpenDisplay setup", MB_YESNO | MB_ICONWARNING) != IDYES)
            return;
        DWORD code = 0;
        (void)RunElevatedSelfCommand(L"--ensure-mtt-vdd", &code);
        (void)RunElevatedSelfCommand(L"--ensure-mtt-edid", &code);
        sel = SelectDisplayBackend(ctx->cfg.displayBackend);
        if (!sel.driverInstalled) {
            MessageBoxW(ctx->hwnd,
                        (L"Step 1 of 4 - display driver\n\nStill not ready:\n\n" + Widen(sel.problem) +
                         L"\n\nInstall the MTT Virtual Display Driver (or Parsec VDD) and run setup again.")
                            .c_str(),
                        L"OpenDisplay setup", MB_OK | MB_ICONERROR);
            return;
        }
    }

    // Step 2 - find the iPad on the network.
    std::vector<MdnsReceiver> found;
    for (int attempt = 0; attempt < 2 && found.empty(); ++attempt) {
        found = BrowseReceivers(1500);
        if (!found.empty())
            break;
        const int again = MessageBoxW(ctx->hwnd,
                                      L"Step 2 of 4 - find your iPad\n\nNo iPad answered yet.\n\n"
                                      L"Open the OpenDisplay app on the iPad and keep it on the same Wi-Fi, "
                                      L"then retry.",
                                      L"OpenDisplay setup", MB_RETRYCANCEL | MB_ICONQUESTION);
        if (again != IDRETRY)
            return;
    }
    if (found.empty())
        return;

    // Step 3 - add it (the first one; Settings adds the rest).
    const MdnsReceiver& pick = found.front();
    Config cfg = Config::Load();
    bool already = false;
    for (size_t i = 0; i < cfg.devices.size(); ++i)
        if (SplitDevice(cfg.devices[i]).address == pick.address)
            already = true;
    if (!already) {
        std::string entry = pick.address;
        const std::string label = ReceiverLabel(pick);
        if (!label.empty() && label != pick.address)
            entry += " " + label;
        cfg.devices.push_back(entry);
        cfg.deviceIds.resize(cfg.devices.size());
        cfg.deviceIdFromHello.resize(cfg.devices.size());
        cfg.deviceIds.back() = pick.id;
        cfg.deviceIdFromHello.back() = ""; // an mDNS id is never replaced by a hello
        cfg.Save();
    }
    ctx->cfg = cfg;
    RebuildSenders(ctx);

    std::wstring more;
    if (found.size() > 1)
        more = L"\n\n" + std::to_wstring(found.size() - 1) +
               L" more iPad(s) were found - add them in Settings.";

    // Step 4 - connect.
    for (size_t i = 0; i < ctx->apps.size(); ++i)
        ctx->apps[i]->Start(ResolveDeviceAddress(ctx, i), ctx->cfg.port, EntryId(ctx, i),
                            ctx->cfg.IdFollowsHello(i));
    UpdateStatus(ctx);
    MessageBoxW(ctx->hwnd,
                (L"Step 4 of 4 - connect\n\nConnecting to " + Widen(pick.address) + L".\n\n"
                 L"The tray icon turns green when the picture is up. Turn the iPad to check that rotation "
                 L"follows." + more)
                    .c_str(),
                L"OpenDisplay setup", MB_OK | MB_ICONINFORMATION);
}

void ShowContextMenu(HWND hwnd, TrayContext* ctx)
{
    SetEvent(ctx->discoveryWake); // refresh names in the background for next time
    HMENU menu = CreatePopupMenu();

    bool several = ctx->cfg.devices.size() > 1;
    for (size_t i = 0; i < ctx->cfg.devices.size(); ++i) {
        // One toggle per iPad (connect / disconnect just that one); the check
        // mark means it is streaming right now.
        UINT flags = MF_STRING | (ctx->apps[i]->GetState() == SenderApp::State::Streaming ? MF_CHECKED : 0);
        AppendMenuW(menu, flags, IDM_DEVICE_FIRST + static_cast<UINT>(i), DeviceStatusText(ctx, i).c_str());
    }
    if (!ctx->cfg.devices.empty())
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (AnyRunning(ctx)) {
        AppendMenuW(menu, MF_STRING, IDM_DISCONNECT, several ? L"Disconnect all" : L"Disconnect");
    } else {
        AppendMenuW(menu, MF_STRING | (ctx->cfg.devices.empty() ? MF_GRAYED : 0), IDM_CONNECT,
                    several ? L"Connect all" : L"Connect");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // Dual screen: the iPad head as a real extension next to the main screen.
    {
        const od::DualScreenState st = od::QueryDualScreenState();
        const bool hasHead = st.ipadPresent;
        HMENU dual = CreatePopupMenu();
        AppendMenuW(dual, MF_STRING | (st.side == od::IpadSide::Right ? MF_CHECKED : 0), IDM_IPAD_RIGHT,
                    L"iPad on the right");
        AppendMenuW(dual, MF_STRING | (st.side == od::IpadSide::Left ? MF_CHECKED : 0), IDM_IPAD_LEFT,
                    L"iPad on the left");
        AppendMenuW(dual, MF_STRING, IDM_IPAD_OFF, L"Leave the desktop as it is");
        if (st.ipadClonedWithPhysical)
            AppendMenuW(dual, MF_STRING | MF_GRAYED, 0,
                        L"(the iPad screen is currently cloned with your real screen)");
        AppendMenuW(dual, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(dual, MF_STRING | (hasHead ? 0 : MF_GRAYED) | (ctx->cfg.hideTaskbarOnIpad ? MF_CHECKED : 0),
                    IDM_HIDE_TASKBAR_IPAD, L"Hide the taskbar on the iPad screen");
        AppendMenuW(dual, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(dual, MF_STRING | (hasHead ? 0 : MF_GRAYED), IDM_SEND_TO_IPAD,
                    L"Send the active window to the iPad");
        AppendMenuW(dual, MF_STRING | (hasHead ? 0 : MF_GRAYED), IDM_SEND_TO_MAIN,
                    L"Send the active window to the main screen");
        AppendMenuW(dual, MF_STRING | (hasHead ? 0 : MF_GRAYED), IDM_TILE_IPAD,
                    L"Arrange the windows on the iPad (portrait)");
        AppendMenuW(dual, MF_STRING | (hasHead ? 0 : MF_GRAYED), IDM_RECALL_IPAD,
                    L"Bring every window back to the main screen");
        AppendMenuW(dual, MF_STRING | (hasHead ? 0 : MF_GRAYED), IDM_RESTORE_WINDOWS,
                    L"Put windows back where they were");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(dual), L"iPad screen");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"Settings");
    AppendMenuW(menu, MF_STRING, IDM_SETUP, L"Setup wizard...");
    AppendMenuW(menu, MF_STRING, IDM_REPAIR, L"Repair display driver...");
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Quit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void OpenSettingsAndApply(HWND hwnd, TrayContext* ctx)
{
    // Senders write to the config at runtime (USB serial->id bindings); start
    // from the file, not the tray's copy from launch.
    ctx->cfg = Config::Load();
    SetEvent(ctx->discoveryWake);
    std::vector<std::string> oldDevices = ctx->cfg.devices;
    std::vector<std::string> oldIds = ctx->cfg.deviceIds;
    uint16_t oldPort = ctx->cfg.port;
    const std::string oldUsbMode = ctx->cfg.usbEncodeMode;
    const std::string oldUsbPreset = ctx->cfg.usbEncodePreset;
    const std::string oldWifiMode = ctx->cfg.wifiEncodeMode;
    const std::string oldWifiPreset = ctx->cfg.wifiEncodePreset;
    const std::string oldPicture = ctx->cfg.picturePreset;
    const bool oldSeparate = ctx->cfg.separateUsbWifiPicture;
    const bool oldFailover = ctx->cfg.usbWifiFailover;
    const std::string oldBackend = ctx->cfg.displayBackend;

    SettingsDlgState state;
    state.tray = ctx;
    state.cfg = &ctx->cfg;

    if (DialogBoxParamW(ctx->hInstance, MAKEINTRESOURCEW(IDD_SETTINGS), hwnd, SettingsDlgProc,
                        reinterpret_cast<LPARAM>(&state)) != IDOK)
        return;

    // Bindings learned while the dialog was open: keep the file's, the dialog
    // never edits them.
    {
        const Config onDisk = Config::Load();
        ctx->cfg.usbLinkSerials = onDisk.usbLinkSerials;
        ctx->cfg.usbLinkIds = onDisk.usbLinkIds;
        ctx->cfg.panelIds = onDisk.panelIds;
        ctx->cfg.panelSizes = onDisk.panelSizes;
        ctx->cfg.ignoreDecodeBudget = onDisk.ignoreDecodeBudget; // file-only key, may be hand-edited
    }

    if (state.restartAdminRequested) {
        ctx->cfg.Save();
        RelaunchElevated(hwnd, ctx);
        return;
    }

    ctx->cfg.Save();
    const bool targetsChanged =
        ctx->cfg.devices != oldDevices || ctx->cfg.deviceIds != oldIds || ctx->cfg.port != oldPort;
    const bool encodeChanged =
        ctx->cfg.usbEncodeMode != oldUsbMode || ctx->cfg.usbEncodePreset != oldUsbPreset ||
        ctx->cfg.wifiEncodeMode != oldWifiMode || ctx->cfg.wifiEncodePreset != oldWifiPreset ||
        ctx->cfg.picturePreset != oldPicture || ctx->cfg.separateUsbWifiPicture != oldSeparate;
    // Failover is read each connect; no restart required. Targets/encode still are.
    (void)oldFailover;
    // A different display driver means new heads: reconnect everything.
    const bool backendChanged = ctx->cfg.displayBackend != oldBackend;
    if (targetsChanged || encodeChanged || backendChanged)
        ApplyAndRestart(ctx);
}

// Input desktop switched (lock screen, UAC secure desktop, back to Default):
// wake paused senders so they re-check at once.
void CALLBACK OnDesktopSwitch(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
{
    PauseSignals::Notify();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* ctx = reinterpret_cast<TrayContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_APP_NOTIFY: {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
            if (text && ctx) {
                NOTIFYICONDATAW info = ctx->nid;
                info.uFlags = NIF_INFO;
                info.dwInfoFlags = NIIF_INFO;
                wcsncpy_s(info.szInfoTitle, L"OpenDisplay", _TRUNCATE);
                wcsncpy_s(info.szInfo, text->c_str(), _TRUNCATE);
                Shell_NotifyIconW(NIM_MODIFY, &info);
            }
            return 0;
        }

        case WM_APP_TRAY:
            if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU)
                ShowContextMenu(hwnd, ctx);
            else if (LOWORD(lParam) == WM_LBUTTONDBLCLK)
                OpenSettingsAndApply(hwnd, ctx);
            return 0;

        case WM_COMMAND:
            if (LOWORD(wParam) >= IDM_DEVICE_FIRST && LOWORD(wParam) < IDM_DEVICE_FIRST + ctx->apps.size()) {
                size_t index = LOWORD(wParam) - IDM_DEVICE_FIRST;
                SenderApp& app = *ctx->apps[index];
                if (app.IsRunning())
                    app.Stop();
                else
                    app.Start(ResolveDeviceAddress(ctx, index), ctx->cfg.port, EntryId(ctx, index), ctx->cfg.IdFollowsHello(index));
                UpdateStatus(ctx);
                return 0;
            }

            switch (LOWORD(wParam)) {
                case IDM_CONNECT:
                    for (size_t i = 0; i < ctx->apps.size(); ++i)
                        ctx->apps[i]->Start(ResolveDeviceAddress(ctx, i), ctx->cfg.port, EntryId(ctx, i), ctx->cfg.IdFollowsHello(i));
                    UpdateStatus(ctx);
                    return 0;
                case IDM_DISCONNECT:
                    for (auto& app : ctx->apps)
                        app->Stop();
                    UpdateStatus(ctx);
                    return 0;
                case IDM_SETTINGS:
                    OpenSettingsAndApply(hwnd, ctx);
                    return 0;
                case IDM_SETUP:
                    RunSetupWizard(ctx);
                    return 0;
                case IDM_REPAIR:
                    RunRepair(ctx);
                    return 0;
                case IDM_IPAD_RIGHT:
                case IDM_IPAD_LEFT:
                case IDM_IPAD_OFF: {
                    const od::IpadSide side = LOWORD(wParam) == IDM_IPAD_RIGHT   ? od::IpadSide::Right
                                              : LOWORD(wParam) == IDM_IPAD_LEFT ? od::IpadSide::Left
                                                                                 : od::IpadSide::Off;
                    if (side == od::IpadSide::Off) {
                        ctx->cfg.ipadSide = "off";
                        ctx->cfg.Save();
                        MessageBoxW(hwnd, L"The desktop layout is left exactly as it is now.\n\n"
                                         L"Windows that were on the iPad stay where Windows put them.",
                                    L"iPad screen", MB_OK | MB_ICONINFORMATION);
                        return 0;
                    }
                    // Keep a copy of today's topology so the user can always
                    // get back to it from the same menu.
                    od::SaveTopologySnapshot(TopologySnapshotPath());
                    std::string detail;
                    // A head that is streaming keeps the size and rotation the
                    // sender gave it; an idle one goes back to its preferred mode.
                    if (od::ApplyDualScreenLayout(side, &detail, AnyStreaming(ctx))) {
                        ctx->cfg.ipadSide = side == od::IpadSide::Left ? "left" : "right";
                        ctx->cfg.Save();
                        ReconcileDualScreen(ctx, "menu"); // taskbar strip, window snapshot
                    } else {
                        MessageBoxW(hwnd, Widen("Could not change the layout: " + detail).c_str(), L"iPad screen",
                                    MB_OK | MB_ICONWARNING);
                    }
                    return 0;
                }
                case IDM_HIDE_TASKBAR_IPAD: {
                    ctx->cfg.hideTaskbarOnIpad = !ctx->cfg.hideTaskbarOnIpad;
                    ctx->cfg.Save();
                    const od::DualScreenState st = od::QueryDualScreenState();
                    if (st.ipadPresent)
                        od::SetTaskbarAutoHide(MonitorFromRect(&st.ipadRect, MONITOR_DEFAULTTONEAREST),
                                               ctx->cfg.hideTaskbarOnIpad);
                    return 0;
                }
                case IDM_SEND_TO_IPAD:
                case IDM_SEND_TO_MAIN:
                case IDM_TILE_IPAD:
                case IDM_RECALL_IPAD:
                case IDM_RESTORE_WINDOWS: {
                    const od::DualScreenState st = od::QueryDualScreenState();
                    if (!st.ipadPresent) {
                        MessageBoxW(hwnd, L"The iPad screen is not on the desktop right now.", L"iPad screen",
                                    MB_OK | MB_ICONINFORMATION);
                        return 0;
                    }
                    if (LOWORD(wParam) == IDM_RESTORE_WINDOWS) {
                        od::WindowSnapshot snap;
                        if (!od::LoadSnapshot(WindowSnapshotPath(), snap)) {
                            MessageBoxW(hwnd, L"No saved window layout yet - it is saved while the iPad "
                                             L"screen is on the desktop.",
                                        L"iPad screen", MB_OK | MB_ICONINFORMATION);
                            return 0;
                        }
                        od::RestoreSnapshot(snap, st.ipadRect, st.primaryRect);
                    } else if (LOWORD(wParam) == IDM_TILE_IPAD) {
                        if (od::TileWindowsOnIpad(st.ipadRect) == 0)
                            MessageBoxW(hwnd, L"No window is on the iPad screen.", L"iPad screen",
                                        MB_OK | MB_ICONINFORMATION);
                    } else if (LOWORD(wParam) == IDM_RECALL_IPAD) {
                        if (od::RecallWindowsFromIpad(st.ipadRect, st.primaryRect) == 0)
                            MessageBoxW(hwnd, L"No window is on the iPad screen.", L"iPad screen",
                                        MB_OK | MB_ICONINFORMATION);
                    } else {
                        od::SendWindowToIpad(nullptr, st.ipadRect, st.primaryRect,
                                             LOWORD(wParam) == IDM_SEND_TO_IPAD);
                    }
                    return 0;
                }
                case IDM_EXIT:
                    DestroyWindow(hwnd);
                    return 0;
            }
            return 0;

        case WM_APP_STATUS:
            SenderApp::StatusMessageHandled(); // before reading: a change during UpdateStatus posts again
            if (ctx) {
                SaveLearnedIds(ctx);
                UpdateStatus(ctx);
            }
            return 0;

        case WM_TIMER:
            if (wParam == kDisplayChangeTimerId) {
                KillTimer(hwnd, kDisplayChangeTimerId);
                // User layout change while the MTT head is attached: persist it
                // instead of reverting. No-op if MTT is inactive/absent or the
                // change was one of our own applies. Inside the settle window
                // after one of our applies, try once more when it has passed.
                if (const uint32_t deferMs = MttTopologySaveDeferMs()) {
                    SetTimer(hwnd, kDisplayChangeTimerId, deferMs, nullptr);
                } else {
                    (void)SaveMttDisplayTopologyIfUserChange("display");
                    // A display change also means the iPad head came back, went
                    // away, or that the user switched which screen is primary.
                    if (ctx)
                        ReconcileDualScreen(ctx, "display change");
                }
            }
            return 0;

        case WM_WTSSESSION_CHANGE:
            if (wParam == WTS_SESSION_LOCK || wParam == WTS_SESSION_UNLOCK) {
                PauseSignals::locked = wParam == WTS_SESSION_LOCK;
                Logf("pause", "session %s\n", wParam == WTS_SESSION_LOCK ? "locked" : "unlocked");
                PauseSignals::Notify();
            }
            return 0;

        case WM_POWERBROADCAST:
            if (wParam == PBT_POWERSETTINGCHANGE && lParam) {
                const auto* ps = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
                if (IsEqualGUID(ps->PowerSetting, kConsoleDisplayState) && ps->DataLength >= sizeof(DWORD)) {
                    // 0 off, 1 on, 2 dimmed (still visible: not a pause).
                    const DWORD state = *reinterpret_cast<const DWORD*>(ps->Data);
                    const bool off = state == 0;
                    if (PauseSignals::displayOff.exchange(off) != off) {
                        Logf("pause", "console display %s\n", off ? "off" : "on");
                        PauseSignals::Notify();
                    }
                }
            }
            return TRUE;

        case WM_DISPLAYCHANGE:
            ++PauseSignals::displayChangeGen; // senders re-read the refresh rate
            SetTimer(hwnd, kDisplayChangeTimerId, kDisplayChangeDebounceMs, nullptr);
            return 0;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wParam) {
                // Logoff / shutdown / restart: same teardown as Quit, so the
                // MTT head does not survive into the next session.
                Logf("mtt", "session ending - tearing down\n");
                BeginMttShutdown();
                KillTimer(hwnd, kDisplayChangeTimerId);
                for (auto& app : ctx->apps)
                    app->Stop();
                (void)ShutdownMttVddForExit("exit");
            }
            return 0;

        case WM_DESTROY:
            SenderApp::SetStatusWindow(nullptr, 0);
            WTSUnRegisterSessionNotification(hwnd);
            if (ctx->desktopSwitchHook) {
                UnhookWinEvent(ctx->desktopSwitchHook);
                ctx->desktopSwitchHook = nullptr;
            }
            if (ctx->displayStateNotify) {
                UnregisterPowerSettingNotification(ctx->displayStateNotify);
                ctx->displayStateNotify = nullptr;
            }
            SetMttUserNotifier(nullptr);
            KillTimer(hwnd, kDisplayChangeTimerId);
            Shell_NotifyIconW(NIM_DELETE, &ctx->nid);
            // Quit: block re-attach from any racing pipeline rebuild, stop the
            // senders (a streaming one tears down as user-initiated), then tear
            // down unconditionally - covers idle/connecting senders and a
            // pending link-loss grace, which previously left the head behind.
            BeginMttShutdown();
            for (auto& app : ctx->apps)
                app->Stop();
            (void)ShutdownMttVddForExit("exit");
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int RunTray(HINSTANCE hInstance)
{
    // One tray per session. A second tray would adopt / tear down the MTT head
    // the first one is streaming to. Wait briefly so a self-relaunch
    // (RelaunchElevated) can take over once the old instance has exited.
    HANDLE trayMutex = CreateMutexW(nullptr, FALSE, L"Local\\opendisplay-win-tray");
    if (trayMutex == nullptr) {
        Logf("tray", "another opendisplay-win tray is running (mutex unavailable) - exiting\n");
        return 0;
    }
    const DWORD w = WaitForSingleObject(trayMutex, 10000);
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
        Logf("tray", "another opendisplay-win tray is running - exiting\n");
        CloseHandle(trayMutex);
        return 0;
    }

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_TAB_CLASSES};
    InitCommonControlsEx(&icc);

    TrayContext ctx;
    ctx.hInstance = hInstance;
    ctx.cfg = Config::Load();
    RebuildSenders(&ctx);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    // Hidden top-level window (not HWND_MESSAGE): message-only windows never
    // receive broadcasts, and we need WM_ENDSESSION (teardown on logoff /
    // shutdown) and WM_DISPLAYCHANGE (save user layout changes).
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kWndClass, L"opendisplay-win", WS_POPUP, 0, 0, 0, 0, nullptr,
                                nullptr, hInstance, nullptr);
    if (hwnd == nullptr)
        return 1;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));
    // Pause mode inputs: lock/unlock and console display on/off.
    if (!WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION))
        Logf("pause", "WTSRegisterSessionNotification failed (%lu)\n", GetLastError());
    ctx.displayStateNotify =
        RegisterPowerSettingNotification(hwnd, &kConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (!ctx.displayStateNotify)
        Logf("pause", "RegisterPowerSettingNotification failed (%lu)\n", GetLastError());
    // Out-of-context: delivered through this thread's message loop.
    ctx.desktopSwitchHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH, nullptr,
                                            OnDesktopSwitch, 0, 0, WINEVENT_OUTOFCONTEXT);
    if (!ctx.desktopSwitchHook)
        Logf("pause", "SetWinEventHook(DESKTOPSWITCH) failed (%lu)\n", GetLastError());

    ctx.iconGreen = MakeStatusIcon(RGB(40, 200, 80));
    ctx.iconRed = MakeStatusIcon(RGB(225, 65, 55));
    ctx.iconGrey = MakeStatusIcon(RGB(150, 150, 150));

    ctx.nid.cbSize = sizeof(ctx.nid);
    ctx.nid.hWnd = hwnd;
    ctx.nid.uID = 1;
    ctx.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    ctx.nid.uCallbackMessage = WM_APP_TRAY;
    ctx.nid.hIcon = PickIcon(&ctx);
    wcsncpy_s(ctx.nid.szTip, L"OpenDisplay", _TRUNCATE);
    Shell_NotifyIconW(NIM_ADD, &ctx.nid);

    SenderApp::SetStatusWindow(hwnd, WM_APP_STATUS);
    PostMessageW(hwnd, WM_APP_STATUS, 0, 0); // first paint

    ctx.hwnd = hwnd;
    ctx.discoveryRunning = true;
    ctx.discovery = std::thread([&ctx] { RunDiscovery(&ctx); });

    // One-time notice right before an EDID-change UAC prompt (sender thread ->
    // tray thread via PostMessage).
    SetMttUserNotifier([hwnd](const std::wstring& text) {
        auto* copy = new std::wstring(text);
        if (!PostMessageW(hwnd, WM_APP_NOTIFY, 0, reinterpret_cast<LPARAM>(copy)))
            delete copy;
    });

    AdoptStaleMttHeadAtStartup("mtt", kStaleMttHeadGraceMs);

    // S1: nothing configured yet - walk the user through driver, discovery, add
    // and connect instead of leaving an empty tray menu behind.
    if (ctx.cfg.devices.empty())
        RunSetupWizard(&ctx);

    if (ctx.cfg.autoReconnect)
        for (size_t i = 0; i < ctx.apps.size(); ++i)
            ctx.apps[i]->Start(ResolveDeviceAddress(&ctx, i), ctx.cfg.port, EntryId(&ctx, i), ctx.cfg.IdFollowsHello(i));
    UpdateStatus(&ctx);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ctx.discoveryRunning = false;
    SetEvent(ctx.discoveryStop);
    if (ctx.discovery.joinable())
        ctx.discovery.join();

    // Normal process exit safety net (idempotent after WM_DESTROY).
    for (auto& app : ctx.apps)
        app->Stop();
    (void)ShutdownMttVddForExit("exit");

    DestroyIcon(ctx.iconGreen);
    DestroyIcon(ctx.iconRed);
    DestroyIcon(ctx.iconGrey);
    return 0;
}

} // namespace od
