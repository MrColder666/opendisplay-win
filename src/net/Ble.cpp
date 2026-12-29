#include "net/Ble.h"

#include <windows.h>

#include <objbase.h>

// C++/WinRT projection headers come from the SDK's cppwinrt include dir.
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace od {
namespace {

namespace wb = winrt::Windows::Devices::Bluetooth;
namespace wba = winrt::Windows::Devices::Bluetooth::Advertisement;
namespace wbg = winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
namespace wss = winrt::Windows::Storage::Streams;

// ---------------------------------------------------------------------------
// Small WinRT helpers
// ---------------------------------------------------------------------------

// winrt::guid has the in-memory layout of a Windows GUID, and BLE puts 128-bit
// UUIDs on the air little-endian, so raw AD bytes can be memcpy'd into a guid.
winrt::guid GuidFromWide(const wchar_t* text)
{
    GUID g{};
    if (FAILED(CLSIDFromString(text, &g)))
        throw std::runtime_error("bad uuid literal");
    winrt::guid out{};
    static_assert(sizeof(out) == sizeof(g), "winrt::guid must match GUID");
    std::memcpy(&out, &g, sizeof(g));
    return out;
}

bool SameGuid(const winrt::guid& a, const winrt::guid& b)
{
    return std::memcmp(&a, &b, sizeof(winrt::guid)) == 0;
}

winrt::guid ServiceGuid() { return GuidFromWide(L"a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f01"); }
winrt::guid EndpointGuid() { return GuidFromWide(L"a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f02"); }
winrt::guid TokenGuid() { return GuidFromWide(L"a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f03"); }
winrt::guid DeviceIdGuid() { return GuidFromWide(L"a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f04"); }
winrt::guid CommandGuid() { return GuidFromWide(L"a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f05"); }

std::string Narrow(const winrt::hstring& h)
{
    if (h.empty())
        return {};
    const std::wstring w(h.c_str(), h.size());
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr,
                        nullptr);
    return out;
}

std::vector<uint8_t> BufferBytes(const wss::IBuffer& buffer)
{
    std::vector<uint8_t> out;
    if (!buffer || buffer.Length() == 0)
        return out;
    out.resize(buffer.Length());
    auto reader = wss::DataReader::FromBuffer(buffer);
    reader.ReadBytes(winrt::array_view<uint8_t>(out.data(), out.size()));
    return out;
}

wss::IBuffer BytesToBuffer(const std::vector<uint8_t>& bytes)
{
    auto writer = wss::DataWriter();
    if (!bytes.empty())
        writer.WriteBytes(winrt::array_view<const uint8_t>(bytes.data(), bytes.size()));
    return writer.DetachBuffer();
}

void EnsureMta()
{
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
        // Already initialized (main calls CoInitializeEx with COINIT_MULTITHREADED).
    }
}

std::string ExceptionMessage(const std::exception& e)
{
    if (auto hr = dynamic_cast<const winrt::hresult_error*>(&e)) {
        std::ostringstream os;
        os << "winrt error 0x" << std::hex << static_cast<uint32_t>(hr->code().value);
        return os.str();
    }
    return e.what();
}

// Runs `fn` on a fresh MTA worker thread and waits up to timeoutMs. A hung
// Bluetooth operation never wedges the sender: on timeout we return `fallback`
// and let the worker finish on its own (its state lives in a heap `Slot`).
struct SlotBase {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
};
template <typename T>
struct Slot : SlotBase {
    T value;
};

template <typename T, typename F>
T RunOnWorkerWithTimeout(F fn, int timeoutMs, T fallback)
{
    auto slot = std::make_shared<Slot<T>>();
    slot->value = fallback;
    std::thread([slot, fn = std::move(fn), fallback]() mutable {
        T result = fallback;
        try {
            EnsureMta();
            result = fn();
        } catch (const std::exception& e) {
            result = fallback;
        } catch (...) {
            result = fallback;
        }
        {
            std::lock_guard<std::mutex> lock(slot->mutex);
            slot->value = std::move(result);
            slot->done = true;
        }
        slot->cv.notify_all();
    }).detach();

    std::unique_lock<std::mutex> lock(slot->mutex);
    if (timeoutMs < 0)
        slot->cv.wait(lock, [&] { return slot->done; });
    else
        slot->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return slot->done; });
    return slot->value;
}

// ---------------------------------------------------------------------------
// Passive scan: aggregate advertisements into a deduplicated map
// ---------------------------------------------------------------------------

struct ScanCollector {
    std::mutex mutex;
    std::map<uint64_t, BleDevice> devices;
    std::map<uint64_t, std::vector<int>> rssiHistory;
    int advertisements = 0;

    void Add(const wba::BluetoothLEAdvertisementReceivedEventArgs& args)
    {
        try {
            const uint64_t addr = args.BluetoothAddress();
            if (addr == 0)
                return;
            const auto adv = args.Advertisement();
            if (!adv)
                return;
            const int rssi = args.RawSignalStrengthInDBm();
            const uint64_t now = GetTickCount64();

            const std::string name = Narrow(adv.LocalName());
            bool serviceMatch = false;
            std::string endpoint, token, id;

            for (const auto& u : adv.ServiceUuids()) {
                if (SameGuid(u, ServiceGuid()))
                    serviceMatch = true;
            }

            // Manufacturer data: 'OD' 0x01 "ip:port|token|id".
            for (const auto& md : adv.ManufacturerData()) {
                if (!md)
                    continue;
                const std::vector<uint8_t> bytes = BufferBytes(md.Data());
                std::string ep, tok, mid;
                if (BleParseManufacturerPayload(bytes, ep, tok, mid)) {
                    if (endpoint.empty()) {
                        endpoint = ep;
                        token = tok;
                        id = mid;
                    }
                }
            }

            // Service Data 128-bit (AD 0x21): <16-byte LE uuid><UTF-8 text>.
            for (const auto& section : adv.DataSections()) {
                if (!section || section.DataType() != 0x21)
                    continue;
                const std::vector<uint8_t> bytes = BufferBytes(section.Data());
                if (bytes.size() <= 16)
                    continue;
                winrt::guid uuid{};
                std::memcpy(&uuid, bytes.data(), 16);
                if (!SameGuid(uuid, ServiceGuid()))
                    continue;
                std::string text(bytes.begin() + 16, bytes.end());
                while (!text.empty() && (text.back() == '\0' || text.back() == ' '))
                    text.pop_back();
                if (endpoint.empty()) {
                    std::string h;
                    uint16_t p = 0;
                    if (BleExtractEndpoint(text, h, p))
                        endpoint = h + ":" + std::to_string(p);
                }
            }

            std::lock_guard<std::mutex> lock(mutex);
            ++advertisements;
            auto it = devices.find(addr);
            if (it == devices.end()) {
                BleDevice d;
                d.address = addr;
                it = devices.emplace(addr, std::move(d)).first;
            }
            BleDevice& d = it->second;
            if (!name.empty())
                d.name = name;
            d.rssi = rssi;
            auto& hist = rssiHistory[addr];
            hist.push_back(rssi);
            if (hist.size() > 16)
                hist.erase(hist.begin());
            int sum = 0;
            for (int v : hist)
                sum += v;
            d.rssiAvg = hist.empty() ? rssi : static_cast<int>(std::lround(double(sum) / hist.size()));
            ++d.samples;
            d.lastSeenMs = now;
            d.serviceMatch = d.serviceMatch || serviceMatch;
            if (!endpoint.empty()) {
                d.endpoint = endpoint;
                d.token = token;
                d.id = id;
            }
        } catch (...) {
            // Never throw across a WinRT event boundary.
        }
    }
};

bool IsAsciiLetter(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

std::string TrimCopy(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

bool IsValidIpv4(const std::string& h)
{
    int parts = 0;
    size_t pos = 0;
    while (pos <= h.size()) {
        size_t dot = h.find('.', pos);
        if (dot == std::string::npos)
            dot = h.size();
        const std::string seg = h.substr(pos, dot - pos);
        if (seg.empty() || seg.size() > 3)
            return false;
        int value = 0;
        for (char c : seg) {
            if (c < '0' || c > '9')
                return false;
            value = value * 10 + (c - '0');
        }
        if (value > 255 || (seg.size() > 1 && seg[0] == '0'))
            return false;
        ++parts;
        if (dot == h.size())
            break;
        pos = dot + 1;
    }
    return parts == 4;
}

// ---------------------------------------------------------------------------
// GATT helpers
// ---------------------------------------------------------------------------

// Opens a GATT session and keeps `device` alive for the whole callback.
template <typename F>
auto WithGattService(uint64_t address, F fn, std::string& error) -> decltype(fn(std::declval<wbg::GattDeviceService>()))
{
    using Result = decltype(fn(std::declval<wbg::GattDeviceService>()));
    try {
        EnsureMta();
        auto device = wb::BluetoothLEDevice::FromBluetoothAddressAsync(address).get();
        if (!device) {
            error = "Bluetooth LE device not found (out of range, or address is a random/private one)";
            return Result{};
        }
        auto services = device.GetGattServicesAsync(wb::BluetoothCacheMode::Uncached).get();
        if (services.Status() != wbg::GattCommunicationStatus::Success) {
            error = "GATT service discovery failed (status " +
                    std::to_string(static_cast<int>(services.Status())) +
                    ") - allow Windows Bluetooth access if prompted";
            return Result{};
        }
        wbg::GattDeviceService ourService{nullptr};
        for (const auto& s : services.Services()) {
            if (s && SameGuid(s.Uuid(), ServiceGuid())) {
                ourService = s;
                break;
            }
        }
        if (!ourService) {
            error = "device does not expose the OpenDisplay GATT service (iPad-side BLE service not running)";
            return Result{};
        }
        return fn(ourService);
    } catch (const std::exception& e) {
        error = ExceptionMessage(e);
        return Result{};
    }
}

wbg::GattCharacteristic FindChar(const wbg::GattDeviceService& service, const winrt::guid& uuid)
{
    try {
        for (const auto& ch : service.GetCharacteristics(uuid)) {
            if (ch)
                return ch;
        }
    } catch (...) {
    }
    return wbg::GattCharacteristic{nullptr};
}

std::string ReadUtf8(const wbg::GattCharacteristic& ch)
{
    try {
        auto result = ch.ReadValueAsync(wb::BluetoothCacheMode::Uncached).get();
        if (result.Status() != wbg::GattCommunicationStatus::Success)
            return {};
        const auto bytes = BufferBytes(result.Value());
        return TrimCopy(std::string(bytes.begin(), bytes.end()));
    } catch (...) {
        return {};
    }
}

} // namespace

const char* const kBleServiceUuid = "a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f01";
const char* const kBleEndpointUuid = "a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f02";
const char* const kBleTokenUuid = "a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f03";
const char* const kBleDeviceIdUuid = "a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f04";
const char* const kBleCommandUuid = "a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f05";

std::string BleDevice::DistanceLabel() const
{
    const int r = rssiAvg != 0 ? rssiAvg : rssi;
    if (r >= -55)
        return "near";
    if (r >= -70)
        return "room";
    if (r >= -85)
        return "far";
    return "edge";
}

std::string BleFormatAddress(uint64_t address)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  static_cast<unsigned>((address >> 40) & 0xFF),
                  static_cast<unsigned>((address >> 32) & 0xFF),
                  static_cast<unsigned>((address >> 24) & 0xFF),
                  static_cast<unsigned>((address >> 16) & 0xFF),
                  static_cast<unsigned>((address >> 8) & 0xFF),
                  static_cast<unsigned>(address & 0xFF));
    return buf;
}

bool BleParseAddress(const std::string& text, uint64_t& out)
{
    std::string hex;
    for (char c : text) {
        if (c == ':' || c == '-' || c == ' ' || c == '\t')
            continue;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))
            hex.push_back(c);
        else
            return false;
    }
    if (hex.size() != 12)
        return false;
    uint64_t value = 0;
    for (char c : hex) {
        int digit = 0;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else
            digit = c - 'A' + 10;
        value = (value << 4) | static_cast<uint64_t>(digit);
    }
    out = value;
    return true;
}

bool BleParseEndpoint(const std::string& text, std::string& host, uint16_t& port)
{
    const std::string s = TrimCopy(text);
    const size_t colon = s.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size())
        return false;
    const std::string h = s.substr(0, colon);
    const std::string p = s.substr(colon + 1);
    if (!IsValidIpv4(h))
        return false;
    long value = 0;
    for (char c : p) {
        if (c < '0' || c > '9')
            return false;
        value = value * 10 + (c - '0');
        if (value > 65535)
            return false;
    }
    if (value < 1)
        return false;
    host = h;
    port = static_cast<uint16_t>(value);
    return true;
}

bool BleExtractEndpoint(const std::string& text, std::string& host, uint16_t& port)
{
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c < '0' || c > '9')
            continue;
        size_t end = i;
        while (end < text.size()) {
            const char ec = text[end];
            if ((ec >= '0' && ec <= '9') || ec == '.' || ec == ':')
                ++end;
            else
                break;
        }
        const std::string candidate = text.substr(i, end - i);
        if (BleParseEndpoint(candidate, host, port)) {
            // Reject a fragment of a longer run (e.g. part of "123.45.6.7:9000").
            return true;
        }
        i = end - 1;
    }
    return false;
}

bool BleParseManufacturerPayload(const std::vector<uint8_t>& data, std::string& endpoint,
                                 std::string& token, std::string& id)
{
    if (data.size() < 4 || data[0] != 0x4F || data[1] != 0x44 || data[2] != 0x01)
        return false;
    std::string text(data.begin() + 3, data.end());
    while (!text.empty() && text.back() == '\0')
        text.pop_back();
    std::vector<std::string> fields;
    size_t pos = 0;
    while (true) {
        const size_t bar = text.find('|', pos);
        if (bar == std::string::npos) {
            fields.push_back(text.substr(pos));
            break;
        }
        fields.push_back(text.substr(pos, bar - pos));
        pos = bar + 1;
    }
    std::string h;
    uint16_t p = 0;
    if (fields.empty() || !BleParseEndpoint(fields[0], h, p))
        return false;
    endpoint = h + ":" + std::to_string(p);
    token = fields.size() > 1 ? fields[1] : std::string{};
    id = fields.size() > 2 ? fields[2] : std::string{};
    return true;
}

std::vector<uint8_t> BleBuildPointerFrame(uint8_t buttons, uint16_t xNorm, uint16_t yNorm)
{
    return {0x01, buttons, static_cast<uint8_t>(xNorm & 0xFF),
            static_cast<uint8_t>((xNorm >> 8) & 0xFF), static_cast<uint8_t>(yNorm & 0xFF),
            static_cast<uint8_t>((yNorm >> 8) & 0xFF)};
}

std::vector<uint8_t> BleBuildKeyboardFrame(uint8_t modifiers, uint8_t keycode)
{
    return {0x02, modifiers, keycode};
}

bool BleSelfCheck()
{
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) {
            ++failures;
            printf("ble self-test FAIL: %s\n", name);
        }
    };

    uint64_t a = 0;
    check(BleParseAddress("aa:bb:cc:dd:ee:ff", a) && a == 0xAABBCCDDEEFFULL,
          "parse colon lower-case address");
    check(BleParseAddress("AABBCCDDEEFF", a) && a == 0xAABBCCDDEEFFULL, "parse bare hex address");
    check(!BleParseAddress("AABB", a), "reject short address");
    check(BleFormatAddress(0xAABBCCDDEEFFULL) == "AA:BB:CC:DD:EE:FF", "format address uppercase");

    std::string h;
    uint16_t p = 0;
    check(BleParseEndpoint("192.168.1.23:9000", h, p) && h == "192.168.1.23" && p == 9000,
          "parse endpoint");
    check(!BleParseEndpoint("192.168.1.999:9000", h, p), "reject octet > 255");
    check(!BleParseEndpoint("192.168.1.5:0", h, p), "reject port 0");
    check(!BleParseEndpoint("192.168.1.5:70000", h, p), "reject port > 65535");
    check(BleExtractEndpoint("hello from iPad 192.168.50.7:9000!", h, p) && h == "192.168.50.7" && p == 9000,
          "extract endpoint from text");

    // "192.168.1.5:9000|tok|id7" -> bytes
    const std::string plain = "192.168.1.5:9000|tok|id7";
    std::vector<uint8_t> mdata = {0x4F, 0x44, 0x01};
    mdata.insert(mdata.end(), plain.begin(), plain.end());
    std::string ep, tok, mid;
    check(BleParseManufacturerPayload(mdata, ep, tok, mid) && ep == "192.168.1.5:9000" &&
              tok == "tok" && mid == "id7",
          "manufacturer payload round-trip");
    check(!BleParseManufacturerPayload({0x4F, 0x44, 0x02, 'x'}, ep, tok, mid),
          "reject unknown payload version");

    const auto pf = BleBuildPointerFrame(1, 0x1234, 0xFFFF);
    check(pf.size() == 6 && pf[0] == 0x01 && pf[1] == 1 && pf[2] == 0x34 && pf[3] == 0x12 &&
              pf[4] == 0xFF && pf[5] == 0xFF,
          "pointer frame layout");
    const auto kf = BleBuildKeyboardFrame(0x02, 0x28);
    check(kf.size() == 3 && kf[0] == 0x02 && kf[1] == 0x02 && kf[2] == 0x28, "keyboard frame layout");

    BleDevice d;
    d.rssi = -50;
    d.rssiAvg = -50;
    check(d.DistanceLabel() == "near", "rssi near");
    d.rssiAvg = -62;
    check(d.DistanceLabel() == "room", "rssi room");
    d.rssiAvg = -78;
    check(d.DistanceLabel() == "far", "rssi far");
    d.rssiAvg = -92;
    check(d.DistanceLabel() == "edge", "rssi edge");

    printf("ble self-test: %s (%d failures)\n", failures == 0 ? "ok" : "FAILED", failures);
    return failures == 0;
}

bool BleRadioAvailable()
{
    struct Result {
        bool ok = false;
    };
    auto fn = []() {
        try {
            EnsureMta();
            auto adapter = wb::BluetoothAdapter::GetDefaultAsync().get();
            if (!adapter)
                return false;
            return adapter.IsLowEnergySupported();
        } catch (...) {
            return false;
        }
    };
    return RunOnWorkerWithTimeout<bool>(fn, 8000, false);
}

std::vector<BleDevice> BleScan(int durationMs)
{
    const int duration = durationMs < 200 ? 200 : durationMs;
    return RunOnWorkerWithTimeout<std::vector<BleDevice>>(
        [duration]() {
            auto collector = std::make_shared<ScanCollector>();
            wba::BluetoothLEAdvertisementWatcher watcher;
            watcher.ScanningMode(wba::BluetoothLEScanningMode::Active);
            auto token = watcher.Received(
                [collector](const wba::BluetoothLEAdvertisementWatcher&,
                            const wba::BluetoothLEAdvertisementReceivedEventArgs& args) {
                    collector->Add(args);
                });
            watcher.Start();
            const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(duration);
            while (GetTickCount64() < deadline) {
                Sleep(100);
                // If the watcher aborted (e.g. Bluetooth turned off), stop early.
                const auto st = watcher.Status();
                if (st == wba::BluetoothLEAdvertisementWatcherStatus::Aborted)
                    break;
            }
            try {
                watcher.Stop();
            } catch (...) {
            }
            watcher.Received(token);
            {
                std::lock_guard<std::mutex> lock(collector->mutex);
                std::vector<BleDevice> out;
                out.reserve(collector->devices.size());
                for (auto& kv : collector->devices)
                    out.push_back(std::move(kv.second));
                std::sort(out.begin(), out.end(), [](const BleDevice& a, const BleDevice& b) {
                    if (a.serviceMatch != b.serviceMatch)
                        return a.serviceMatch > b.serviceMatch;
                    return a.rssiAvg > b.rssiAvg;
                });
                return out;
            }
        },
        duration + 15000, {});
}

BleDeviceInfo BleReadDeviceInfo(uint64_t address, int timeoutMs)
{
    return RunOnWorkerWithTimeout<BleDeviceInfo>(
        [address, timeoutMs]() {
            BleDeviceInfo info;
            std::string err;
            info.ok = WithGattService(
                          address,
                          [&info](const wbg::GattDeviceService& service) {
                              auto epCh = FindChar(service, EndpointGuid());
                              auto idCh = FindChar(service, DeviceIdGuid());
                              auto tokCh = FindChar(service, TokenGuid());
                              info.endpoint = ReadUtf8(epCh);
                              info.id = ReadUtf8(idCh);
                              info.token = ReadUtf8(tokCh);
                              if (info.endpoint.empty() && info.id.empty()) {
                                  info.error = "service present, but Endpoint and DeviceId characteristics "
                                               "could not be read (missing, unreadable, or timed out)";
                                  return false;
                              }
                              info.ok = true;
                              return true;
                          },
                          err);
            if (!info.ok && info.error.empty())
                info.error = err;
            (void)timeoutMs;
            return info;
        },
        timeoutMs, BleDeviceInfo{});
}

bool BleSendCommand(uint64_t address, const std::vector<uint8_t>& payload, std::string& error,
                    int timeoutMs)
{
    struct WriteResult {
        bool ok = false;
        std::string error;
    };
    const auto result = RunOnWorkerWithTimeout<WriteResult>(
        [address, payload]() {
            WriteResult wr;
            std::string err;
            const bool ok = WithGattService(
                address,
                [&wr, &payload](const wbg::GattDeviceService& service) {
                    auto ch = FindChar(service, CommandGuid());
                    if (!ch) {
                        wr.error = "Command characteristic not present";
                        return false;
                    }
                    try {
                        auto ch3 = ch.as<wbg::IGattCharacteristic3>();
                        // Prefer WriteWithoutResponse when supported; fall back to Write.
                        const auto props = ch.CharacteristicProperties();
                        using P = wbg::GattCharacteristicProperties;
                        wbg::GattWriteOption option = wbg::GattWriteOption::WriteWithResponse;
                        if ((static_cast<uint32_t>(props) & static_cast<uint32_t>(P::WriteWithoutResponse)) != 0)
                            option = wbg::GattWriteOption::WriteWithoutResponse;
                        auto res = ch3.WriteValueWithResultAsync(BytesToBuffer(payload), option).get();
                        if (res.Status() != wbg::GattCommunicationStatus::Success) {
                            wr.error = "GATT write failed (status " +
                                       std::to_string(static_cast<int>(res.Status())) + ")";
                            return false;
                        }
                        wr.ok = true;
                        return true;
                    } catch (const std::exception& e) {
                        wr.error = std::string("GATT write error: ") + e.what();
                        return false;
                    }
                },
                err);
            if (!ok && wr.error.empty())
                wr.error = err;
            return wr;
        },
        timeoutMs, WriteResult{false, "write timed out"});

    if (!result.ok)
        error = result.error;
    return result.ok;
}

bool BleFindEndpointById(const std::string& wantedId, int scanMs, std::string& endpointOut,
                         std::string& viaOut)
{
    endpointOut.clear();
    viaOut.clear();
    if (wantedId.empty())
        return false;

    const auto devices = BleScan(scanMs);
    // Pass 1: the advertisement itself carried endpoint + matching id.
    for (const auto& d : devices) {
        if (d.id == wantedId && !d.endpoint.empty()) {
            endpointOut = d.endpoint;
            viaOut = "ble-advertisement";
            return true;
        }
    }
    // Pass 2: service UUID match, then ask GATT for DeviceId and Endpoint.
    for (const auto& d : devices) {
        if (!d.serviceMatch)
            continue;
        const auto info = BleReadDeviceInfo(d.address, 6000);
        if (info.ok && !info.endpoint.empty() && info.id == wantedId) {
            endpointOut = info.endpoint;
            viaOut = "ble-gatt(" + BleFormatAddress(d.address) + ")";
            return true;
        }
    }
    return false;
}

} // namespace od
