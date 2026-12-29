#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace od {

// ---------------------------------------------------------------------------
// Bluetooth LE companion channel (B1-B4).
//
// BLE is NEVER the video path: BLE carries ~1-2 Mbps and H.264 needs tens of
// Mbps. It is a discovery / signalling / control supplement for when Wi-Fi
// discovery (mDNS) cannot reach the iPad - AP isolation, guest Wi-Fi, or the
// iPad having a brand-new DHCP address while Bonjour is filtered.
//
// The iPad receiver must run a BLE service to be found; nothing here is
// user-visible unless `bleDiscovery` is enabled in config.json or one of the
// --ble-* one-offs is run by hand.
//
// GATT contract (all UUIDs fixed, shared with the iPad side):
//   Service   a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f01
//   Endpoint  a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f02  READ/NOTIFY, UTF-8 "ip:port"
//   Token     a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f03  READ, UTF-8 one-time token
//                                                    (reserved; currently unused)
//   DeviceId  a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f04  READ, UTF-8 receiver id
//                                                    (same id as the mDNS TXT id=)
//   Command   a34e2c10-7d5b-4f9a-8e21-6b0c9d4e5f05  WRITE / WRITE_WITHOUT_RESPONSE
//             B3 control channel (fallback for reverse control when the TCP
//             control path is unavailable, e.g. iPad asleep or LAN isolated):
//               ASCII text commands (start with a letter):
//                 "wake"      ask the iPad to come out of sleep / start receiver
//                 "reconnect" ask the iPad to reset its receiver listener
//                 "ping"      liveness probe; receiver replies nothing, success
//                             is a completed write
//               Binary frames (first byte is a tag, never an ASCII letter):
//                 [0x01, buttons, xLo, xHi, yLo, yHi]  absolute pointer, x/y in
//                                                     0..65535 normalized
//                 [0x02, modifiers, keycode]           USB HID keyboard usage
//
// Advertising (B1): an iPad that includes `Service` in its Service UUID list
// (AD type 0x07/0x06) is treated as an OpenDisplay candidate even if nothing
// else is known. Endpoint may ALSO be placed directly in the advertisement so
// no GATT round-trip is needed - either Service Data for our service UUID
// (AD type 0x21, 128-bit UUID little-endian followed by UTF-8), or an AD type
// 0xFF section starting with 'O','D' (0x4F, 0x44), version 0x01, then UTF-8
// "ip:port|token|deviceId" (token/id optional).

extern const char* const kBleServiceUuid;
extern const char* const kBleEndpointUuid;
extern const char* const kBleTokenUuid;
extern const char* const kBleDeviceIdUuid;
extern const char* const kBleCommandUuid;

// One observed Bluetooth LE advertisement (or aggregate of several).
struct BleDevice {
    uint64_t address = 0;        // 48-bit Bluetooth address
    std::string name;            // local name from advertising, if any
    int rssi = 0;                // most recent RSSI (dBm)
    int rssiAvg = 0;             // running mean of seen samples
    int samples = 0;             // how many advertisements were counted
    uint64_t lastSeenMs = 0;     // GetTickCount64 timestamp of last sighting
    bool serviceMatch = false;   // advertises kBleServiceUuid
    std::string endpoint;        // "ip:port" decoded from advertisement, if any
    std::string token;           // optional token from advertisement
    std::string id;              // optional receiver id from advertisement

    // B4 link probe: coarse proximity from RSSI (not a precise distance).
    std::string DistanceLabel() const;
};

// --- Pure helpers (no radio needed; covered by --ble-self-test) ---
std::string BleFormatAddress(uint64_t address);           // "AA:BB:CC:DD:EE:FF"
bool BleParseAddress(const std::string& text, uint64_t& out);
// Strict "host:port" parse of the whole string (port 1..65535, non-empty host).
bool BleParseEndpoint(const std::string& text, std::string& host, uint16_t& port);
// Finds a plausible "ipv4:port" token inside arbitrary text (advertisement payload).
bool BleExtractEndpoint(const std::string& text, std::string& host, uint16_t& port);
// AD 0xFF payload: 0x4F 0x44 0x01 "ip:port|token|id". False if not our payload.
bool BleParseManufacturerPayload(const std::vector<uint8_t>& data, std::string& endpoint,
                                 std::string& token, std::string& id);
std::vector<uint8_t> BleBuildPointerFrame(uint8_t buttons, uint16_t xNorm, uint16_t yNorm);
std::vector<uint8_t> BleBuildKeyboardFrame(uint8_t modifiers, uint8_t keycode);
bool BleSelfCheck();

// --- Radio-backed operations (C++/WinRT, run in a COM/MTA context) ---

// True when a Bluetooth adapter with BLE support exists. Cheap, no scan.
bool BleRadioAvailable();

// B1 + B4: listens for durationMs, returns deduplicated devices sorted with
// OpenDisplay service matches first and strongest RSSI first.
std::vector<BleDevice> BleScan(int durationMs);

// Result of reading the GATT characteristics of one device.
struct BleDeviceInfo {
    bool ok = false;          // service found and at least endpoint or id read
    std::string error;        // reason when !ok
    std::string endpoint;     // "ip:port" (may be empty if characteristic absent)
    std::string token;
    std::string id;
};

// B2: connects GATT to `address` and reads Endpoint / Token / DeviceId.
// `timeoutMs` bounds the whole operation (async ops are raced against a timer
// by returning to a worker thread pool, so a hung radio never blocks a sender).
BleDeviceInfo BleReadDeviceInfo(uint64_t address, int timeoutMs = 12000);

// B3: writes raw payload to the Command characteristic. Returns false with
// `error` set on failure (device offline, service absent, write rejected).
bool BleSendCommand(uint64_t address, const std::vector<uint8_t>& payload, std::string& error,
                    int timeoutMs = 12000);

// B1+B2 combined lookup used by the sender as a fallback after mDNS re-resolution
// fails. Scans up to `scanMs` for a device that either (a) advertises an endpoint
// and either advertises `wantedId` too or has no id while `wantedId` is empty, or
// (b) advertises our service UUID and then answers the GATT DeviceId query with
// `wantedId`. Never returns an endpoint belonging to a different known id.
bool BleFindEndpointById(const std::string& wantedId, int scanMs, std::string& endpointOut,
                         std::string& viaOut);

} // namespace od
