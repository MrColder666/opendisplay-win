#include "display/DualScreen.h"

#include <shellscalingapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <fstream>

#pragma comment(lib, "shcore.lib")

namespace od {

namespace {

constexpr UINT32 kInvalidIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;

struct RawConfig {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
};

bool QueryRaw(UINT32 flags, RawConfig& out)
{
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(flags, &np, &nm) != ERROR_SUCCESS)
        return false;
    out.paths.assign(np, {});
    out.modes.assign(nm, {});
    UINT32 npOut = np, nmOut = nm;
    if (QueryDisplayConfig(flags, &npOut, out.paths.data(), &nmOut, out.modes.data(), nullptr) != ERROR_SUCCESS)
        return false;
    out.paths.resize(npOut);
    out.modes.resize(nmOut);
    return true;
}

void ResolveNames(ScreenPath& sp, const DISPLAYCONFIG_PATH_INFO& p)
{
    sp.adapterId = p.sourceInfo.adapterId;
    sp.sourceId = p.sourceInfo.id;
    sp.targetId = p.targetInfo.id;
    sp.tech = p.targetInfo.outputTechnology;
    sp.active = (p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
    sp.available = p.targetInfo.targetAvailable != 0;

    DISPLAYCONFIG_TARGET_DEVICE_NAME tn{};
    tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tn.header.size = sizeof(tn);
    tn.header.adapterId = p.targetInfo.adapterId;
    tn.header.id = p.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&tn.header) == ERROR_SUCCESS) {
        sp.friendly = tn.monitorFriendlyDeviceName;
        sp.devPath = tn.monitorDevicePath;
        if (tn.outputTechnology)
            sp.tech = tn.outputTechnology;
    }

    DISPLAYCONFIG_ADAPTER_NAME an{};
    an.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    an.header.size = sizeof(an);
    an.header.adapterId = p.sourceInfo.adapterId;
    if (DisplayConfigGetDeviceInfo(&an.header) == ERROR_SUCCESS)
        sp.adapterPath = an.adapterDevicePath;

    sp.isMtt = sp.devPath.find(L"MTT1337") != std::wstring::npos ||
               sp.adapterPath.find(L"MttVDD") != std::wstring::npos;
    sp.isInternal = sp.tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL;
    sp.isPhysical = !sp.isMtt && sp.tech != DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER;
}

void FillModes(ScreenPath& sp, const RawConfig& cfg, const DISPLAYCONFIG_PATH_INFO& p)
{
    if (p.sourceInfo.modeInfoIdx != kInvalidIdx && p.sourceInfo.modeInfoIdx < cfg.modes.size()) {
        const DISPLAYCONFIG_MODE_INFO& m = cfg.modes[p.sourceInfo.modeInfoIdx];
        if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            sp.srcW = m.sourceMode.width;
            sp.srcH = m.sourceMode.height;
            sp.posX = m.sourceMode.position.x;
            sp.posY = m.sourceMode.position.y;
        }
    }
    if (p.targetInfo.modeInfoIdx != kInvalidIdx && p.targetInfo.modeInfoIdx < cfg.modes.size()) {
        const DISPLAYCONFIG_MODE_INFO& m = cfg.modes[p.targetInfo.modeInfoIdx];
        if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            sp.tgtW = m.targetMode.targetVideoSignalInfo.activeSize.cx;
            sp.tgtH = m.targetMode.targetVideoSignalInfo.activeSize.cy;
            const auto& vs = m.targetMode.targetVideoSignalInfo;
            sp.refreshNum = vs.vSyncFreq.Numerator ? vs.vSyncFreq.Numerator : 60;
            sp.refreshDen = vs.vSyncFreq.Denominator ? vs.vSyncFreq.Denominator : 1;
        }
    }
}

bool PreferredTargetMode(const ScreenPath& sp, DISPLAYCONFIG_TARGET_MODE& out)
{
    DISPLAYCONFIG_TARGET_PREFERRED_MODE pm{};
    pm.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
    pm.header.size = sizeof(pm);
    pm.header.adapterId = sp.adapterId;
    pm.header.id = sp.targetId;
    if (DisplayConfigGetDeviceInfo(&pm.header) != ERROR_SUCCESS)
        return false;
    out = pm.targetMode;
    return out.targetVideoSignalInfo.activeSize.cx != 0;
}

std::wstring GdiNameFor(const ScreenPath& sp)
{
    DISPLAYCONFIG_SOURCE_DEVICE_NAME sn{};
    sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    sn.header.size = sizeof(sn);
    sn.header.adapterId = sp.adapterId;
    sn.header.id = sp.sourceId;
    if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS)
        return {};
    return sn.viewGdiDeviceName;
}

HMONITOR MonitorForRect(const RECT& r)
{
    POINT pt{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    return MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
}

int DpiForRect(const RECT& r)
{
    HMONITOR mon = MonitorForRect(r);
    if (!mon)
        return 96;
    UINT dpiX = 96, dpiY = 96;
    if (GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY) == S_OK && dpiX)
        return static_cast<int>(dpiX);
    return 96;
}

RECT RectFromSource(const ScreenPath& sp)
{
    RECT r{};
    r.left = sp.posX;
    r.top = sp.posY;
    r.right = sp.posX + static_cast<LONG>(sp.srcW ? sp.srcW : sp.tgtW);
    r.bottom = sp.posY + static_cast<LONG>(sp.srcH ? sp.srcH : sp.tgtH);
    return r;
}

// The iPad head we want to drive. Preferred: the MTT output on its own
// adapter. Fallback: the active clone path - it can still be un-cloned by
// giving it a free source on the adapter it already lives on.
bool PickIpadPath(const std::vector<ScreenPath>& all, ScreenPath& out)
{
    const ScreenPath* fallback = nullptr;
    for (const ScreenPath& sp : all) {
        if (!sp.isMtt)
            continue;
        const bool usable = sp.active || sp.available;
        if (!usable)
            continue;
        const bool ownAdapter = sp.adapterPath.find(L"MttVDD") != std::wstring::npos ||
                                sp.adapterPath.find(L"ROOT#DISPLAY#0000") != std::wstring::npos;
        if (ownAdapter) {
            out = sp;
            return true;
        }
        if (!fallback || sp.active)
            fallback = &sp;
    }
    if (fallback) {
        out = *fallback;
        return true;
    }
    return false;
}

// A source id on `adapter` that no kept path uses. Two paths sharing a source
// is a clone; giving the head its own source is what makes it an extension.
UINT32 FreeSourceId(const LUID& adapter, const std::vector<DISPLAYCONFIG_PATH_INFO>& kept)
{
    for (UINT32 candidate = 0; candidate < 16; ++candidate) {
        bool used = false;
        for (const DISPLAYCONFIG_PATH_INFO& p : kept) {
            if (p.sourceInfo.adapterId.LowPart == adapter.LowPart &&
                p.sourceInfo.adapterId.HighPart == adapter.HighPart && p.sourceInfo.id == candidate) {
                used = true;
                break;
            }
        }
        if (!used)
            return candidate;
    }
    return 0;
}

bool PickPrimary(const std::vector<ScreenPath>& active, ScreenPath& out)
{
    const ScreenPath* best = nullptr;
    for (const ScreenPath& sp : active) {
        if (!sp.isPhysical)
            continue;
        if (!best) {
            best = &sp;
            continue;
        }
        // The desktop's primary output is the one whose source sits at (0,0);
        // that is what the user calls "the main screen" even when it is not the
        // laptop panel. Ties fall back to the panel, then to the first one.
        const bool isOrigin = sp.posX == 0 && sp.posY == 0;
        const bool bestIsOrigin = best->posX == 0 && best->posY == 0;
        if (isOrigin != bestIsOrigin) {
            if (isOrigin)
                best = &sp;
            continue;
        }
        if (sp.isInternal && !best->isInternal)
            best = &sp;
    }
    if (!best)
        return false;
    out = *best;
    return true;
}

bool IsIpadPath(const ScreenPath& sp)
{
    return sp.isMtt;
}

} // namespace

const char* SideName(IpadSide side)
{
    switch (side) {
    case IpadSide::Left:
        return "left";
    case IpadSide::Right:
        return "right";
    default:
        return "off";
    }
}

bool ParseSide(const std::string& text, IpadSide& out)
{
    if (text == "left") {
        out = IpadSide::Left;
        return true;
    }
    if (text == "right") {
        out = IpadSide::Right;
        return true;
    }
    if (text == "off" || text == "none") {
        out = IpadSide::Off;
        return true;
    }
    return false;
}

std::vector<ScreenPath> EnumerateScreenPaths()
{
    std::vector<ScreenPath> out;
    RawConfig cfg;
    if (!QueryRaw(QDC_ALL_PATHS, cfg))
        return out;
    out.reserve(cfg.paths.size());
    for (const DISPLAYCONFIG_PATH_INFO& p : cfg.paths) {
        ScreenPath sp;
        ResolveNames(sp, p);
        FillModes(sp, cfg, p);
        out.push_back(std::move(sp));
    }
    return out;
}

DualScreenState QueryDualScreenState()
{
    DualScreenState st;
    RawConfig active;
    if (!QueryRaw(QDC_ONLY_ACTIVE_PATHS, active)) {
        st.detail = "QueryDisplayConfig failed";
        return st;
    }
    std::vector<ScreenPath> activePaths;
    for (const DISPLAYCONFIG_PATH_INFO& p : active.paths) {
        ScreenPath sp;
        ResolveNames(sp, p);
        FillModes(sp, active, p);
        activePaths.push_back(std::move(sp));
    }

    ScreenPath primary;
    if (!PickPrimary(activePaths, primary)) {
        st.detail = "no physical screen is attached to the desktop";
        return st;
    }
    st.primaryRect = RectFromSource(primary);
    st.primaryDpi = DpiForRect(st.primaryRect);
    st.primaryName = GdiNameFor(primary);

    // Any active MTT path: on its own source (extended) or sharing one.
    for (const ScreenPath& sp : activePaths) {
        if (!IsIpadPath(sp))
            continue;
        st.ipadPresent = true;
        st.ipadRect = RectFromSource(sp);
        st.ipadName = GdiNameFor(sp);
        st.ipadExtended = true;
        for (const ScreenPath& other : activePaths) {
            if (&other == &sp)
                continue;
            // Two paths on one source are a clone: the head shows the same
            // desktop as the other output, and a mode change on it would
            // change that screen too.
            if (other.sourceId != sp.sourceId || other.adapterId.LowPart != sp.adapterId.LowPart ||
                other.adapterId.HighPart != sp.adapterId.HighPart)
                continue;
            st.ipadExtended = false;
            if (other.isPhysical)
                st.ipadClonedWithPhysical = true;
        }
        break;
    }
    if (st.ipadPresent) {
        st.ipadDpi = DpiForRect(st.ipadRect);
        if (st.ipadRect.left >= st.primaryRect.right)
            st.side = IpadSide::Right;
        else if (st.ipadRect.right <= st.primaryRect.left)
            st.side = IpadSide::Left;
    }
    st.ok = true;
    return st;
}

bool ApplyDualScreenLayout(IpadSide side, std::string* detail, bool keepCurrentMode)
{
    auto say = [&](const std::string& text) {
        if (detail)
            *detail = text;
    };
    if (side == IpadSide::Off) {
        say("nothing to do (side=off keeps the current topology)");
        return true;
    }

    RawConfig active;
    if (!QueryRaw(QDC_ONLY_ACTIVE_PATHS, active)) {
        say("QueryDisplayConfig(active) failed");
        return false;
    }
    std::vector<ScreenPath> activePaths;
    for (const DISPLAYCONFIG_PATH_INFO& p : active.paths) {
        ScreenPath sp;
        ResolveNames(sp, p);
        FillModes(sp, active, p);
        activePaths.push_back(std::move(sp));
    }
    ScreenPath primary;
    if (!PickPrimary(activePaths, primary)) {
        say("no physical screen attached - refusing to rearrange the desktop");
        return false;
    }

    // The head as it is on the desktop right now, if it is there at all. Its
    // mode and rotation belong to the sender (it follows the iPad's
    // orientation and may have stepped down to a smaller mode), so a
    // re-arrangement while it streams must not undo them.
    size_t activeHeadIdx = static_cast<size_t>(-1);
    for (size_t i = 0; i < activePaths.size(); ++i)
        if (IsIpadPath(activePaths[i])) {
            activeHeadIdx = i;
            break;
        }
    const bool haveActiveHead = activeHeadIdx < active.paths.size();

    std::vector<ScreenPath> all = EnumerateScreenPaths();
    ScreenPath ipadOwn;
    if (!PickIpadPath(all, ipadOwn)) {
        say("the OpenDisplay virtual head is not attached to its own adapter - "
            "reconnect the iPad (or re-attach the VDD) and try again");
        return false;
    }

    // Every physical path that is active today must survive the change.
    size_t physicalBefore = 0;
    for (const ScreenPath& sp : activePaths)
        if (sp.isPhysical)
            ++physicalBefore;

    // Never inherit mode/rotation from a cloned head: it shares the physical
    // primary's source mode, and copying it would push the main screen's
    // resolution onto the iPad (or resize the clone). Use the iPad's own
    // native/preferred mode and the sender's orientation instead.
    const bool clonedHead = QueryDualScreenState().ipadClonedWithPhysical;
    bool curIsPortrait = false;
    if (haveActiveHead && !clonedHead && activeHeadIdx < active.paths.size()) {
        const DISPLAYCONFIG_PATH_INFO& cur = active.paths[activeHeadIdx];
        if (cur.sourceInfo.modeInfoIdx != kInvalidIdx && cur.sourceInfo.modeInfoIdx < active.modes.size()) {
            const DISPLAYCONFIG_MODE_INFO& m = active.modes[cur.sourceInfo.modeInfoIdx];
            if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                curIsPortrait = m.sourceMode.height > m.sourceMode.width;
        }
    }

    DISPLAYCONFIG_ROTATION headRotation = DISPLAYCONFIG_ROTATION_IDENTITY;
    UINT32 srcW = 0, srcH = 0;
    DISPLAYCONFIG_TARGET_MODE headMode{};
    bool haveMode = false;
    if (haveActiveHead && !clonedHead && (keepCurrentMode || curIsPortrait)) {
        const DISPLAYCONFIG_PATH_INFO& cur = active.paths[activeHeadIdx];
        headRotation = cur.targetInfo.rotation;
        if (cur.targetInfo.modeInfoIdx != kInvalidIdx && cur.targetInfo.modeInfoIdx < active.modes.size()) {
            const DISPLAYCONFIG_MODE_INFO& m = active.modes[cur.targetInfo.modeInfoIdx];
            if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
                headMode = m.targetMode;
                haveMode = headMode.targetVideoSignalInfo.activeSize.cx != 0;
            }
        }
        if (cur.sourceInfo.modeInfoIdx != kInvalidIdx && cur.sourceInfo.modeInfoIdx < active.modes.size()) {
            const DISPLAYCONFIG_MODE_INFO& m = active.modes[cur.sourceInfo.modeInfoIdx];
            if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                srcW = m.sourceMode.width;
                srcH = m.sourceMode.height;
            }
        }
    }
    if (!haveMode) {
        if (!PreferredTargetMode(ipadOwn, headMode)) {
            if (ipadOwn.tgtW && ipadOwn.tgtH) {
                headMode.targetVideoSignalInfo.activeSize.cx = ipadOwn.tgtW;
                headMode.targetVideoSignalInfo.activeSize.cy = ipadOwn.tgtH;
                headMode.targetVideoSignalInfo.totalSize = headMode.targetVideoSignalInfo.activeSize;
                headMode.targetVideoSignalInfo.vSyncFreq.Numerator = ipadOwn.refreshNum;
                headMode.targetVideoSignalInfo.vSyncFreq.Denominator = ipadOwn.refreshDen;
                headMode.targetVideoSignalInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
            } else {
                say("no usable mode for the iPad head");
                return false;
            }
        }
    }
    if (!srcW || !srcH) {
        srcW = headMode.targetVideoSignalInfo.activeSize.cx;
        srcH = headMode.targetVideoSignalInfo.activeSize.cy;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> outPaths;
    std::vector<DISPLAYCONFIG_MODE_INFO> outModes;
    auto pushMode = [&](const DISPLAYCONFIG_MODE_INFO& m) -> UINT32 {
        outModes.push_back(m);
        return static_cast<UINT32>(outModes.size() - 1);
    };

    // 1) Keep every active path that is not the iPad head, exactly as it is.
    size_t physicalAfter = 0;
    for (size_t i = 0; i < active.paths.size(); ++i) {
        const DISPLAYCONFIG_PATH_INFO& p = active.paths[i];
        const ScreenPath& sp = activePaths[i];
        if (IsIpadPath(sp))
            continue; // replaced below by the own-adapter path
        DISPLAYCONFIG_PATH_INFO np = p;
        const UINT32 srcIdx = p.sourceInfo.modeInfoIdx;
        const UINT32 tgtIdx = p.targetInfo.modeInfoIdx;
        np.sourceInfo.modeInfoIdx = kInvalidIdx;
        np.targetInfo.modeInfoIdx = kInvalidIdx;
        if (srcIdx != kInvalidIdx && srcIdx < active.modes.size())
            np.sourceInfo.modeInfoIdx = pushMode(active.modes[srcIdx]);
        if (tgtIdx != kInvalidIdx && tgtIdx < active.modes.size())
            np.targetInfo.modeInfoIdx = pushMode(active.modes[tgtIdx]);
        outPaths.push_back(np);
        if (sp.isPhysical)
            ++physicalAfter;
    }
    if (physicalAfter < physicalBefore) {
        say("refusing: the change would drop an active physical screen");
        return false;
    }

    // 2) Add the iPad head with a source of its own (un-cloning it when it
    //    shared one with a real screen), flush against the primary's left or
    //    right edge, top aligned.
    const LONG primaryRight = primary.posX + static_cast<LONG>(primary.srcW ? primary.srcW : primary.tgtW);
    const LONG primaryTop = primary.posY;
    const LONG headW = static_cast<LONG>(srcW);
    const LONG headX = side == IpadSide::Left ? primary.posX - headW : primaryRight;

    DISPLAYCONFIG_PATH_INFO hp{};
    hp.flags = DISPLAYCONFIG_PATH_ACTIVE;
    hp.sourceInfo.adapterId = ipadOwn.adapterId;
    hp.sourceInfo.id = FreeSourceId(ipadOwn.adapterId, outPaths);
    hp.sourceInfo.statusFlags = DISPLAYCONFIG_SOURCE_IN_USE;
    hp.targetInfo.adapterId = ipadOwn.adapterId;
    hp.targetInfo.id = ipadOwn.targetId;
    hp.targetInfo.outputTechnology = static_cast<DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY>(ipadOwn.tech);
    hp.targetInfo.rotation = headRotation;
    hp.targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
    hp.targetInfo.refreshRate = headMode.targetVideoSignalInfo.vSyncFreq;
    hp.targetInfo.scanLineOrdering = headMode.targetVideoSignalInfo.scanLineOrdering;
    hp.targetInfo.targetAvailable = TRUE;
    hp.targetInfo.statusFlags = DISPLAYCONFIG_TARGET_IN_USE;

    DISPLAYCONFIG_MODE_INFO tm{};
    tm.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
    tm.id = hp.targetInfo.id;
    tm.adapterId = hp.targetInfo.adapterId;
    tm.targetMode = headMode;
    hp.targetInfo.modeInfoIdx = pushMode(tm);

    DISPLAYCONFIG_MODE_INFO sm{};
    sm.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    sm.id = hp.sourceInfo.id;
    sm.adapterId = hp.sourceInfo.adapterId;
    sm.sourceMode.width = srcW;
    sm.sourceMode.height = srcH;
    sm.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
    sm.sourceMode.position.x = headX;
    sm.sourceMode.position.y = primaryTop;
    hp.sourceInfo.modeInfoIdx = pushMode(sm);
    outPaths.push_back(hp);

    // Primary resolution guard: snapshot the primary GDI mode right before
    // applying, and if Windows ever changes it as a side effect of rearranging
    // the virtual head, restore it immediately.
    const std::wstring primaryGdi = GdiNameFor(primary);
    DEVMODEW primaryBefore{};
    primaryBefore.dmSize = sizeof(primaryBefore);
    const bool havePrimaryDm =
        !primaryGdi.empty() && EnumDisplaySettingsExW(primaryGdi.c_str(), ENUM_CURRENT_SETTINGS, &primaryBefore, 0);

    const LONG rc = SetDisplayConfig(static_cast<UINT32>(outPaths.size()), outPaths.data(),
                                     static_cast<UINT32>(outModes.size()), outModes.data(),
                                     SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
    if (rc != ERROR_SUCCESS) {
        char buf[160];
        snprintf(buf, sizeof(buf), "SetDisplayConfig failed (error %ld)", rc);
        say(buf);
        return false;
    }

    std::string extra;
    if (havePrimaryDm) {
        DEVMODEW after{};
        after.dmSize = sizeof(after);
        if (EnumDisplaySettingsExW(primaryGdi.c_str(), ENUM_CURRENT_SETTINGS, &after, 0) &&
            (after.dmPelsWidth != primaryBefore.dmPelsWidth || after.dmPelsHeight != primaryBefore.dmPelsHeight ||
             after.dmDisplayFrequency != primaryBefore.dmDisplayFrequency ||
             after.dmDisplayOrientation != primaryBefore.dmDisplayOrientation)) {
            DEVMODEW restore = primaryBefore;
            restore.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION |
                               DM_BITSPERPEL | DM_POSITION;
            (void)ChangeDisplaySettingsExW(primaryGdi.c_str(), &restore, nullptr, 0, nullptr);
            extra = "; primary resolution was touched and has been restored";
        }
    }
    say("iPad head placed as an extension" + extra);
    return true;
}

bool RemoveIpadHeadFromTopology(std::string* detail)
{
    auto say = [&](const std::string& text) {
        if (detail)
            *detail = text;
    };
    RawConfig active;
    if (!QueryRaw(QDC_ONLY_ACTIVE_PATHS, active)) {
        say("QueryDisplayConfig(active) failed");
        return false;
    }
    std::vector<ScreenPath> activePaths;
    for (const DISPLAYCONFIG_PATH_INFO& p : active.paths) {
        ScreenPath sp;
        ResolveNames(sp, p);
        FillModes(sp, active, p);
        activePaths.push_back(std::move(sp));
    }
    bool haveIpad = false;
    for (const ScreenPath& sp : activePaths)
        if (IsIpadPath(sp))
            haveIpad = true;
    if (!haveIpad) {
        say("iPad/MTT head not in the active topology (nothing to remove)");
        return true;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> outPaths;
    std::vector<DISPLAYCONFIG_MODE_INFO> outModes;
    auto pushMode = [&](const DISPLAYCONFIG_MODE_INFO& m) -> UINT32 {
        outModes.push_back(m);
        return static_cast<UINT32>(outModes.size() - 1);
    };
    for (size_t i = 0; i < active.paths.size(); ++i) {
        const DISPLAYCONFIG_PATH_INFO& p = active.paths[i];
        if (IsIpadPath(activePaths[i]))
            continue;
        DISPLAYCONFIG_PATH_INFO np = p;
        const UINT32 srcIdx = p.sourceInfo.modeInfoIdx;
        const UINT32 tgtIdx = p.targetInfo.modeInfoIdx;
        np.sourceInfo.modeInfoIdx = kInvalidIdx;
        np.targetInfo.modeInfoIdx = kInvalidIdx;
        if (srcIdx != kInvalidIdx && srcIdx < active.modes.size())
            np.sourceInfo.modeInfoIdx = pushMode(active.modes[srcIdx]);
        if (tgtIdx != kInvalidIdx && tgtIdx < active.modes.size())
            np.targetInfo.modeInfoIdx = pushMode(active.modes[tgtIdx]);
        outPaths.push_back(np);
    }
    if (outPaths.empty()) {
        say("refusing to remove every display path");
        return false;
    }

    const LONG rc = SetDisplayConfig(static_cast<UINT32>(outPaths.size()), outPaths.data(),
                                     static_cast<UINT32>(outModes.size()), outModes.data(),
                                     SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
                                         SDC_SAVE_TO_DATABASE);
    if (rc != ERROR_SUCCESS) {
        char buf[160];
        snprintf(buf, sizeof(buf), "SetDisplayConfig(remove iPad head) failed (error %ld)", rc);
        say(buf);
        return false;
    }
    say("iPad/MTT head removed from the active desktop topology and saved");
    return true;
}

bool IsHeadArranged(const DualScreenState& st, IpadSide want, std::string* why)
{
    auto say = [&](const char* text) {
        if (why)
            *why = text;
    };
    if (want == IpadSide::Off) {
        say("the layout is left alone");
        return true;
    }
    if (!st.ok) {
        say("the display topology could not be read");
        return false;
    }
    if (!st.ipadPresent) {
        say("the iPad head is not on the desktop");
        return false;
    }
    if (st.ipadClonedWithPhysical) {
        say("the iPad head is cloned with a real screen");
        return false;
    }
    if (st.side != want) {
        say("the iPad head is on the other side of the main screen");
        return false;
    }
    if (want == IpadSide::Right && st.ipadRect.left != st.primaryRect.right) {
        say("the iPad head is not flush with the main screen's right edge");
        return false;
    }
    if (want == IpadSide::Left && st.ipadRect.right != st.primaryRect.left) {
        say("the iPad head is not flush with the main screen's left edge");
        return false;
    }
    if (st.ipadRect.top != st.primaryRect.top) {
        say("the iPad head is not aligned with the top of the main screen");
        return false;
    }
    say("already arranged");
    return true;
}

bool SaveTopologySnapshot(const std::wstring& path)
{
    RawConfig active;
    if (!QueryRaw(QDC_ONLY_ACTIVE_PATHS, active))
        return false;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    const UINT32 magic = 0x4F445354; // "ODST"
    const UINT32 np = static_cast<UINT32>(active.paths.size());
    const UINT32 nm = static_cast<UINT32>(active.modes.size());
    f.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
    f.write(reinterpret_cast<const char*>(&np), sizeof(np));
    f.write(reinterpret_cast<const char*>(&nm), sizeof(nm));
    f.write(reinterpret_cast<const char*>(active.paths.data()), sizeof(DISPLAYCONFIG_PATH_INFO) * np);
    f.write(reinterpret_cast<const char*>(active.modes.data()), sizeof(DISPLAYCONFIG_MODE_INFO) * nm);
    return f.good();
}

bool RestoreTopologySnapshot(const std::wstring& path, std::string* detail)
{
    auto say = [&](const std::string& text) {
        if (detail)
            *detail = text;
    };
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        say("no snapshot saved");
        return false;
    }
    UINT32 magic = 0, np = 0, nm = 0;
    f.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    f.read(reinterpret_cast<char*>(&np), sizeof(np));
    f.read(reinterpret_cast<char*>(&nm), sizeof(nm));
    if (!f || magic != 0x4F445354 || np == 0 || np > 64 || nm > 128) {
        say("snapshot is not readable");
        return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    f.read(reinterpret_cast<char*>(paths.data()), sizeof(DISPLAYCONFIG_PATH_INFO) * np);
    f.read(reinterpret_cast<char*>(modes.data()), sizeof(DISPLAYCONFIG_MODE_INFO) * nm);
    if (!f) {
        say("snapshot is truncated");
        return false;
    }
    const LONG rc = SetDisplayConfig(np, paths.data(), nm, modes.data(),
                                     SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
    if (rc != ERROR_SUCCESS) {
        char buf[160];
        snprintf(buf, sizeof(buf), "restore failed (error %ld)", rc);
        say(buf);
        return false;
    }
    say("topology restored");
    return true;
}

bool SetTaskbarAutoHide(HMONITOR monitor, bool hide)
{
    if (!monitor)
        return false;
    HWND taskbar = nullptr;
    for (HWND w = FindWindowExW(nullptr, nullptr, L"Shell_SecondaryTrayWnd", nullptr); w;
         w = FindWindowExW(nullptr, w, L"Shell_SecondaryTrayWnd", nullptr)) {
        RECT r{};
        GetWindowRect(w, &r);
        if (MonitorForRect(r) == monitor) {
            taskbar = w;
            break;
        }
    }
    if (!taskbar)
        taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!taskbar)
        return false;
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = taskbar;
    abd.lParam = hide ? TRUE : FALSE;
    return static_cast<UINT_PTR>(SHAppBarMessage(ABM_SETAUTOHIDEBAREX, &abd)) != 0;
}

} // namespace od
