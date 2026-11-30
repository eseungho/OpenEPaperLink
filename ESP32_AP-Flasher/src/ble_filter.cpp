#ifdef HAS_BLE_WRITER
#include <Arduino.h>
#include <FS.h>

#include <map>
#include <set>

#include "ble_filter.h"
#include "ble_writer.h"
#include "newproto.h"
#include "serialap.h"
#include "settings.h"
#include "storage.h"
#include "system.h"
#include "tag_db.h"
#include "tagdata.h"
#include "udp.h"
#include "util.h"
#include "web.h"

uint8_t* Mirrorbuffer;

uint8_t gicToOEPLtype(uint8_t gicType) {
    switch (gicType) {
        case 0xA0:
            return GICI_BLE_TFT_21_BW;
            break;
        case 0x08:
            return GICI_BLE_EPD_21_BW;
            break;
        case 0x0B:
            return GICI_BLE_EPD_21_BWR;
            break;
        case 0x28:
        case 0x30:
            return GICI_BLE_EPD_29_BW;
            break;
        case 0x2B:
            return GICI_BLE_EPD_29_BWR;
            break;
        case 0x33:
            return GICI_BLE_EPD_29_BWR1;
            break;
        case 0x2E:
            return GICI_BLE_EPD_29_BWRY;
            break;
        case 0x48:
            return GICI_BLE_EPD_BW_42;
            break;
        case 0x4B:
            return GICI_BLE_EPD_BWR_42;
            break;
        case 0x40:
            return GICI_BLE_TFT_BW_42;
            break;
        case 0x42:
            return GICI_BLE_TFT_BWR_42;
            break;
        case 0x68:
            return GICI_BLE_EPD_BW_74;
            break;
        case 0x6A:
            return GICI_BLE_EPD_BWR_74;
            break;
        case 0xEB:
            return GICI_BLE_EPD_BWR_29_SILABS;
            break;
        default:
            return GICI_BLE_UNKNOWN;
            break;
    }
}

// Wolink/Zhsunyco BWRY panels. The tag writes what it receives straight into the panel RAM: 2 bits per pixel, 4 pixels
// per byte, first pixel in the top bits, 00 = black, 01 = white, 10 = yellow, 11 = red. What differs between panels is
// the order of the pixels, given here in displayed-image coordinates (x to the right, y down, as the content is drawn
// at rotation 0, before the tagtype's rotatebuffer):
//   columnMajor  the RAM goes column by column (portrait glass mounted sideways: one RAM line per displayed column);
//                otherwise row by row (landscape glass)
//   xFlip        columns, or the pixels of a row, go from the right edge to the left
//   yFlip        rows, or the pixels of a column, go from the bottom edge up
// What a wrong entry looks like on the panel:
//   upside down ............................ toggle xFlip and yFlip (or set the tag's rotation to 180 degrees)
//   mirrored left/right .................... toggle xFlip
//   mirrored top/bottom .................... toggle yFlip
//   comb teeth, sheared, repeated in tiles . columnMajor is wrong, or dispVer is matched to a panel of another size
//                                            (which can also make the upload fail)
// miscellaneous/wolink_ble_protocol/wolink_harness.py symptoms draws each case for every panel: compare a photo.
struct WolinkPanel {
    uint8_t hwType;
    uint16_t dispVer;  // display driver version: manufacturer data bytes 8..9, and bytes 6..7 of the 32323032 characteristic
    uint16_t width;    // as drawn, the same as the tagtype json
    uint16_t height;
    bool columnMajor;
    bool xFlip;
    bool yFlip;
    const char* name;
};

static constexpr WolinkPanel wolinkPanels[] = {
    // confirmed on hardware: 2.13" (122 of the 128 rows visible) e.g. WL17117F6A, 3.5" e.g. WL17402773,
    // 7.5" e.g. WLC79007DA (miscellaneous/wolink_ble_protocol)
    {WOLINK_BLE_EPD_213_BWRY, 0x0103, 250, 128, true, false, true, "2.13\""},
    {WOLINK_BLE_EPD_350_BWRY, 0x0201, 384, 184, true, false, true, "3.5\""},
    {WOLINK_BLE_EPD_750_BWRY, 0x0203, 800, 480, false, false, false, "7.5\""},
    // BLE-370BWRY 3.7" e.g. WLA75002A0: size and column order confirmed on hardware (v2.5.0). Unlike the 2.13" and
    // 3.5" its columns run from the top: with yFlip the test image came out mirrored top/bottom.
    {WOLINK_BLE_EPD_370_BWRY, 0x0403, 416, 240, true, false, false, "3.7\""},
    // BLE-420BWRY 4.2" e.g. WLA76010B8, not yet confirmed on hardware: the landscape 400x300 glass, like the 7.5"
    {WOLINK_BLE_EPD_420_BWRY, 0x0503, 400, 300, false, false, false, "4.2\""},
};

static constexpr bool wolinkPanelLinesAreWholeBytes() {
    for (const WolinkPanel& panel : wolinkPanels) {
        if ((panel.columnMajor ? panel.height : panel.width) % 4 != 0) return false;
    }
    return true;
}
static_assert(wolinkPanelLinesAreWholeBytes(), "a Wolink RAM line must be a multiple of 4 pixels");

static const WolinkPanel* wolinkPanelByHwType(uint8_t hwType) {
    for (const WolinkPanel& panel : wolinkPanels) {
        if (panel.hwType == hwType) return &panel;
    }
    return nullptr;
}

uint8_t wolinkToOEPLtype(uint16_t dispVer) {
    // An unknown panel is reported as WOLINK_BLE_UNKNOWN: the dashboard shows the tag, and nothing is sent to it.
    for (const WolinkPanel& panel : wolinkPanels) {
        if (panel.dispVer == dispVer) return panel.hwType;
    }
    return WOLINK_BLE_UNKNOWN;
}

struct BleAdvDataStructV1 {
    uint16_t manu_id;  // 0x1337 for us
    uint8_t version;
    uint16_t hw_type;
    uint16_t fw_version;
    uint16_t capabilities;
    uint16_t battery_mv;
    uint8_t counter;
} __packed;
struct BleAdvDataStructV2 {
    uint16_t manu_id;  // 0x1337 for us
    uint8_t version;
    uint16_t hw_type;
    uint16_t fw_version;
    uint16_t capabilities;
    uint16_t battery_mv;
    int8_t temperature;
    uint8_t counter;
} __packed;

// Bluedroid's BLEAddress::getNative() gave the address most significant byte first, and the MACs of all BLE tags in
// tagDB were derived from that order. NimBLE keeps addresses least significant byte first, so the old order is
// rebuilt here; otherwise every existing BLE tag would show up again under a different MAC.
static void BLE_addressMsbFirst(const BLE_ScanRecord& device, uint8_t out[6]) {
    for (int i = 0; i < 6; i++) out[i] = device.addr[5 - i];
}

// Manufacturer-specific data (AD type 0xFF, company id included) as the Bluedroid library reported it: the last such
// field across advertisement and scan response. Returns its length, or -1 if there is none.
static int BLE_findManufacturerData(const BLE_ScanRecord& device, const uint8_t** data) {
    int found = -1;
    *data = nullptr;
    for (int i = 0; i < device.payloadLen;) {
        const uint8_t len = device.payload[i];
        if (len == 0) {  // padding
            i++;
            continue;
        }
        if (i + 1 + len > device.payloadLen) break;  // truncated field
        if (device.payload[i + 1] == 0xFF) {
            *data = &device.payload[i + 2];
            found = len - 1;
        }
        i += 1 + len;
    }
    return found;
}

// Called from BLETask for every device found by the last scan (once per device and scan).
bool BLE_filter_add_device(const BLE_ScanRecord& device) {
    Serial.printf("BLE Advertised Device found: %02x:%02x:%02x:%02x:%02x:%02x, rssi %d\r\n", device.addr[5], device.addr[4],
                  device.addr[3], device.addr[2], device.addr[1], device.addr[0], device.rssi);

    uint8_t payloadData[100];
    const int payloadDatalen = device.payloadLen < sizeof(payloadData) ? device.payloadLen : sizeof(payloadData);
    memcpy(&payloadData, device.payload, payloadDatalen);
    Serial.printf(" Payload data: ");
    for (int i = 0; i < payloadDatalen; i++)
        Serial.printf("%02X", payloadData[i]);
    Serial.printf("\r\n");

    const uint8_t* manufacturerData = nullptr;
    const int manuDatalen = BLE_findManufacturerData(device, &manufacturerData);
    if (manufacturerData != nullptr) {
        uint8_t manuData[100];
        if (manuDatalen > sizeof(manuData))
            return false;  // Manu data too big, could never happen but better make sure here
        memcpy(&manuData, manufacturerData, manuDatalen);
        Serial.printf(" Address type: %02X Manu data: ", device.addrType);
        for (int i = 0; i < manuDatalen; i++)
            Serial.printf("%02X", manuData[i]);
        Serial.printf("\r\n");
        if (manuDatalen == 7 && manuData[0] == 0x53 && manuData[1] == 0x50) {  // Lets check for a Gicisky E-Paper display

            struct espAvailDataReq theAdvData;
            memset((uint8_t*)&theAdvData, 0x00, sizeof(espAvailDataReq));

            uint8_t macReversed[6];
            BLE_addressMsbFirst(device, macReversed);
            theAdvData.src[0] = macReversed[5];
            theAdvData.src[1] = macReversed[4];
            theAdvData.src[2] = macReversed[3];
            theAdvData.src[3] = macReversed[2];
            theAdvData.src[4] = macReversed[1];
            theAdvData.src[5] = macReversed[0];
            theAdvData.src[6] = manuData[2];  // We use this do find out what type of display we got for compression^^
            theAdvData.src[7] = manuData[6];
            theAdvData.adr.batteryMv = manuData[3] * 100;
            theAdvData.adr.lastPacketRSSI = device.rssi;
            theAdvData.adr.lastPacketLQI = device.rssi;
            theAdvData.adr.hwType = gicToOEPLtype(manuData[2]);
            theAdvData.adr.tagSoftwareVersion = manuData[4] << 8 | manuData[5];
            theAdvData.adr.capabilities = 0x00;

            BLE_rememberAddressType(theAdvData.src, device.addrType);
            processDataReq(&theAdvData, true);
            return true;
        } else if (manuDatalen >= 3 && manuData[0] == 0x37 && manuData[1] == 0x13) {  // Lets check for a Gicisky E-Paper display
            Serial.printf("ATC BLE OEPL Detected\r\n");
            struct espAvailDataReq theAdvData;
            memset((uint8_t*)&theAdvData, 0x00, sizeof(espAvailDataReq));
            uint8_t versionAdvData = manuData[2];

            switch (versionAdvData) {
                case 1: {
                    if (manuDatalen >= sizeof(BleAdvDataStructV1)) {
                        struct BleAdvDataStructV1 inAdvData;
                        memcpy(&inAdvData, manuData, sizeof(BleAdvDataStructV1));
                        printf("Version 1 ATC_BLE_OEPL Received\r\n");
                        /*Serial.printf("manu_id %04X\r\n", inAdvData.manu_id);
                        Serial.printf("version %02X\r\n", inAdvData.version);
                        Serial.printf("hw_type %04X\r\n", inAdvData.hw_type);
                        Serial.printf("fw_version %04X\r\n", inAdvData.fw_version);
                        Serial.printf("capabilities %04X\r\n", inAdvData.capabilities);
                        Serial.printf("battery_mv %u\r\n", inAdvData.battery_mv);
                        Serial.printf("counter %u\r\n", inAdvData.counter);*/
                        theAdvData.adr.batteryMv = inAdvData.battery_mv;
                        theAdvData.adr.lastPacketRSSI = device.rssi;
                        theAdvData.adr.hwType = inAdvData.hw_type & 0xff;
                        theAdvData.adr.tagSoftwareVersion = inAdvData.fw_version;
                        theAdvData.adr.capabilities = inAdvData.capabilities & 0xff;
                    } else {
                        printf("Version 1 data length incorrect!\r\n");
                        return false;
                    }
                } break;
                case 2: {
                    if (manuDatalen >= sizeof(BleAdvDataStructV2)) {
                        struct BleAdvDataStructV2 inAdvData;
                        memcpy(&inAdvData, manuData, sizeof(BleAdvDataStructV2));
                        printf("Version 2 ATC_BLE_OEPL Received\r\n");
                        /*Serial.printf("manu_id %04X\r\n", inAdvData.manu_id);
                        Serial.printf("version %02X\r\n", inAdvData.version);
                        Serial.printf("hw_type %04X\r\n", inAdvData.hw_type);
                        Serial.printf("fw_version %04X\r\n", inAdvData.fw_version);
                        Serial.printf("capabilities %04X\r\n", inAdvData.capabilities);
                        Serial.printf("battery_mv %u\r\n", inAdvData.battery_mv);
                        Serial.printf("temperature %i\r\n", inAdvData.temperature);
                        Serial.printf("counter %u\r\n", inAdvData.counter);*/
                        theAdvData.adr.batteryMv = inAdvData.battery_mv;
                        theAdvData.adr.temperature = inAdvData.temperature;
                        theAdvData.adr.lastPacketRSSI = device.rssi;
                        theAdvData.adr.hwType = inAdvData.hw_type & 0xff;
                        theAdvData.adr.tagSoftwareVersion = inAdvData.fw_version;
                        theAdvData.adr.capabilities = inAdvData.capabilities & 0xff;
                    } else {
                        printf("Version 2 data length incorrect!\r\n");
                        return false;
                    }
                } break;
                default:
                    printf("Version %02X currently not supported!\r\n", versionAdvData);
                    return false;
                    break;
            }
            uint8_t macReversed[6];
            BLE_addressMsbFirst(device, macReversed);
            theAdvData.src[0] = macReversed[5];
            theAdvData.src[1] = macReversed[4];
            theAdvData.src[2] = macReversed[3];
            theAdvData.src[3] = macReversed[2];
            theAdvData.src[4] = macReversed[1];
            theAdvData.src[5] = macReversed[0];
            theAdvData.src[6] = manuData[0];  // We use this do find out what type of display we got for compression^^
            theAdvData.src[7] = manuData[1];
            BLE_rememberAddressType(theAdvData.src, device.addrType);
            processDataReq(&theAdvData, true);
            return true;
        }
        Serial.printf(" Wolink check: len=%d head=%02X%02X (need len>=12 head=AABB)\r\n",
                      manuDatalen, manuData[0], manuData[1]);
        if (manuDatalen >= 12 && manuData[0] == 0xAA && manuData[1] == 0xBB) {
            // Wolink/Zhsunyco BLE ESL. Manufacturer data as in the vendor's "BLE Display API" (in NickWaterton/Wolink),
            // big-endian fields:
            //   [0..1]   company id 0xBBAA (raw bytes AA BB; some scanners show it byte-swapped as 0xAABB)
            //   [2..3]   PID (0x3000 on every tag so far)
            //   [4..5]   AppVer, the tag firmware (0x000E so far)
            //   [6..7]   HwVer (0x0330 so far)
            //   [8..9]   DispVer, the display driver: this tells the panels apart (wolinkPanels)
            //   [10..11] battery mV
            // The 32323032-... characteristic reads the same fields from PID on.
            const uint16_t pid = (manuData[2] << 8) | manuData[3];
            const uint16_t appVer = (manuData[4] << 8) | manuData[5];
            const uint16_t hwVer = (manuData[6] << 8) | manuData[7];
            const uint16_t dispVer = (manuData[8] << 8) | manuData[9];
            const uint16_t battMv = (manuData[10] << 8) | manuData[11];
            const uint8_t hwType = wolinkToOEPLtype(dispVer);
            Serial.printf("Wolink/Zhsunyco BLE ESL: pid 0x%04X app 0x%04X hw 0x%04X disp 0x%04X battery %u mV hwType 0x%02X%s\r\n",
                          pid, appVer, hwVer, dispVer, battMv, hwType, hwType == WOLINK_BLE_UNKNOWN ? " (unknown panel)" : "");

            struct espAvailDataReq theAdvData;
            memset((uint8_t*)&theAdvData, 0x00, sizeof(espAvailDataReq));
            uint8_t macReversed[6];
            BLE_addressMsbFirst(device, macReversed);
            theAdvData.src[0] = macReversed[5];
            theAdvData.src[1] = macReversed[4];
            theAdvData.src[2] = macReversed[3];
            theAdvData.src[3] = macReversed[2];
            theAdvData.src[4] = macReversed[1];
            theAdvData.src[5] = macReversed[0];
            // The AppVer bytes, read as a model id when this was written. They stay: they are part of the tagDB MAC of
            // every Wolink tag, so changing them would make each one show up as a new tag.
            theAdvData.src[6] = manuData[4];
            theAdvData.src[7] = manuData[5];
            theAdvData.adr.batteryMv = battMv;
            theAdvData.adr.lastPacketRSSI = device.rssi;
            theAdvData.adr.lastPacketLQI = device.rssi;
            theAdvData.adr.hwType = hwType;
            theAdvData.adr.tagSoftwareVersion = appVer;
            theAdvData.adr.capabilities = 0x00;
            BLE_rememberAddressType(theAdvData.src, device.addrType);
            processDataReq(&theAdvData, true);
            return true;
        }
#ifdef HAS_NEMONIC_PRINTER
        if (manuDatalen >= 2 && manuData[0] == 0x74 && manuData[1] == 0xF0) {
            // Nemonic MIP-201 BLE thermal label printer.
            // Company id 0xF074 (raw LE bytes 74 F0). Sample mfr data:
            //   74 F0 7D 57 D0 DC 30 31    (per nRF Scanner trace)
            //          \________________/
            //           model / serial — not parsed in v1
            // Device name observed: "nemonic_W" (SDK also lists "MIP-201").
            Serial.printf("Nemonic BLE printer detected (mfr data %d bytes)\r\n", manuDatalen);

            struct espAvailDataReq theAdvData;
            memset((uint8_t*)&theAdvData, 0x00, sizeof(espAvailDataReq));
            uint8_t macReversed[6];
            BLE_addressMsbFirst(device, macReversed);
            theAdvData.src[0] = macReversed[5];
            theAdvData.src[1] = macReversed[4];
            theAdvData.src[2] = macReversed[3];
            theAdvData.src[3] = macReversed[2];
            theAdvData.src[4] = macReversed[1];
            theAdvData.src[5] = macReversed[0];
            theAdvData.src[6] = 0x00;  // dispatch is via hwType, not last-MAC bytes
            theAdvData.src[7] = 0x00;
            theAdvData.adr.lastPacketRSSI = device.rssi;
            theAdvData.adr.lastPacketLQI  = device.rssi;
            theAdvData.adr.hwType = NEMONIC_BLE_MIP201;  // 0xE6
            theAdvData.adr.tagSoftwareVersion = 0;
            theAdvData.adr.capabilities = 0x00;  // matches Wolink/Gicisky convention (8-bit field)
            theAdvData.adr.batteryMv = 0;  // not in advertisement; query via 1C 76 31 later if needed
            BLE_rememberAddressType(theAdvData.src, device.addrType);
            processDataReq(&theAdvData, true);
            return true;
        }
#endif
    }
    if (payloadDatalen >= 17) {  // Lets check for an ATC Mi Thermometer
        uint8_t macReversed[6];
        BLE_addressMsbFirst(device, macReversed);
        if (payloadData[9] == macReversed[5] && payloadData[8] == macReversed[4] && payloadData[7] == macReversed[3]) {  // Here we found an ATC Mi Thermometer
            struct espAvailDataReq theAdvData;
            memset((uint8_t*)&theAdvData, 0x00, sizeof(espAvailDataReq));

            theAdvData.src[0] = macReversed[5];
            theAdvData.src[1] = macReversed[4];
            theAdvData.src[2] = macReversed[3];
            theAdvData.src[3] = macReversed[2];
            theAdvData.src[4] = macReversed[1];
            theAdvData.src[5] = macReversed[0];
            theAdvData.src[6] = 0x00;
            theAdvData.src[7] = 0x00;
            theAdvData.adr.batteryMv = payloadData[14] << 8 | payloadData[15];
            theAdvData.adr.temperature = (payloadData[10] << 8 | payloadData[11]) / 10;
            theAdvData.adr.lastPacketLQI = payloadData[12];
            theAdvData.adr.lastPacketRSSI = device.rssi;
            theAdvData.adr.hwType = ATC_MI_THERMOMETER;
            theAdvData.adr.tagSoftwareVersion = 0x00;
            theAdvData.adr.capabilities = 0x00;
            processDataReq(&theAdvData, true);
            Serial.printf("We got an ATC_MiThermometer via BLE\r\n");
            return true;
        }
    }
    return false;
}

// Tries per BLE device in the current round of uploads to it, so an unreachable device no longer blocks the others
// (the idea of upstream 81861e6, 3fb25e6 and 5632ac3, for this fork's device families). BLETask only.
static std::map<uint64_t, uint32_t> BLE_attemptCounts;
static std::map<uint64_t, uint32_t> BLE_attemptLast;  // millis() of the last try
#define BLE_RETRY_WAIT_MS 30000

static uint64_t BLE_macToKey(const uint8_t mac[8]) {
    uint64_t key = 0;
    for (int i = 0; i < 8; i++) key = (key << 8) | mac[i];
    return key;
}

// A device BLETask can upload to
static bool BLE_isUploadFamily(const tagRecord* taginfo) {
    if (taginfo->mac[7] == 0x13 && taginfo->mac[6] == 0x37) return true;  // ATC BLE OEPL
    const uint8_t hwType = taginfo->hwType;
    if ((hwType & 0xF0) == 0xB0) return true;  // Gicisky
    if (wolinkPanelByHwType(hwType) != nullptr) return true;  // a Wolink panel we can pack for
#ifdef HAS_NEMONIC_PRINTER
    if (hwType == NEMONIC_BLE_MIP201) return true;
#endif
    return false;
}

void BLE_clear_attempts(const uint8_t address[8]) {
    BLE_attemptCounts.erase(BLE_macToKey(address));
    BLE_attemptLast.erase(BLE_macToKey(address));
}

uint32_t BLE_get_attempts(const uint8_t address[8]) {
    auto it = BLE_attemptCounts.find(BLE_macToKey(address));
    return it == BLE_attemptCounts.end() ? 0 : it->second;
}

bool BLE_is_image_pending(uint8_t address[8]) {
    // Pick the device with something queued that was tried the fewest times, and wait BLE_RETRY_WAIT_MS after a
    // failed try: every reachable device gets its turn while an unreachable one is retried in between.
    tagRecord* best = nullptr;
    uint32_t bestAttempts = 0;
    std::set<uint64_t> pending;
    for (tagRecord* taginfo : tagDBSnapshot()) {
        if (taginfo->pendingCount == 0 || taginfo->version != 0 || !BLE_isUploadFamily(taginfo)) continue;
        // pendingCount goes up just before the item is queued; the image is ready once it is there
        if (getQueueItem(taginfo->mac) == nullptr) continue;
        const uint64_t key = BLE_macToKey(taginfo->mac);
        pending.insert(key);
        auto last = BLE_attemptLast.find(key);
        if (last != BLE_attemptLast.end() && millis() - last->second < BLE_RETRY_WAIT_MS) continue;
        auto count = BLE_attemptCounts.find(key);
        const uint32_t attempts = count == BLE_attemptCounts.end() ? 0 : count->second;
        if (best == nullptr || attempts < bestAttempts) {
            best = taginfo;
            bestAttempts = attempts;
        }
    }
    // forget devices that have nothing queued anymore (delivered, cleared or given up meanwhile)
    for (auto it = BLE_attemptCounts.begin(); it != BLE_attemptCounts.end();) {
        if (pending.count(it->first) == 0) {
            BLE_attemptLast.erase(it->first);
            it = BLE_attemptCounts.erase(it);
        } else {
            ++it;
        }
    }
    if (best == nullptr) return false;

    memcpy(address, best->mac, 8);
    const uint64_t key = BLE_macToKey(best->mac);
    BLE_attemptCounts[key]++;  // count this try, so the next round prefers the others
    BLE_attemptLast[key] = millis();
    if (best->mac[7] == 0x13 && best->mac[6] == 0x37) Serial.printf("ATC BLE OEPL data Waiting\r\n");
    return true;
}

uint8_t swapBits(uint8_t num) {
    uint8_t result = 0;
    for (int i = 0; i < 8; ++i) {
        result |= ((num >> i) & 0x01) << (7 - i);
    }
    return result;
}

uint32_t compress_image(uint8_t address[8], uint8_t* buffer, uint32_t max_len) {
    uint32_t t = millis();
    PendingItem* queueItem = getQueueItem(address, BLE_curr_dataVer);
    if (queueItem == nullptr) {
        // replaced or cleared since BLETask picked it: the next round takes what is queued now
        Serial.printf("BLE: queued item for %02X%02X%02X%02X%02X%02X%02X%02X is gone\r\n", address[7], address[6], address[5], address[4], address[3], address[2], address[1], address[0]);
        return 0;
    }
    if (!loadQueueItemData(queueItem)) {
        // missing file or no memory: counts as a failed try, so a lasting problem ends with the give-up
        Serial.print("No data for " + String(queueItem->filename) + "\r\n");
        return 0;
    }

    uint16_t giciType = (address[7] << 8) | address[6];  // here we "extract" the display info again

    uint8_t screenResolution = (giciType >> 5) & 63;
    uint8_t dispPtype = (giciType >> 3) & 3;
    uint8_t availColors = ((giciType >> 1) & 3);
    uint8_t special_color = ((giciType >> 10) & 12);
    uint8_t singleDoubleMirror = giciType & 1;
    uint8_t canDoCompression = (giciType & 0x4000) ? 0 : 1;

    bool extra_color = false;
    bool extra_tft_bitshifting = false;
    bool mirror_width = false;
    uint16_t width_display = 104;
    uint16_t height_display = 212;

    switch (screenResolution) {
        case 0:
            width_display = 216;
            height_display = 104;
            break;
        case 1:
            width_display = 296;
            height_display = 128;
            break;
        case 2:
            width_display = 300;
            height_display = 400;
            break;
        case 3:
            width_display = 640;
            height_display = 384;
            break;
        case 4:
            width_display = 960;
            height_display = 640;
            break;
        case 5:
            width_display = 250;
            height_display = 136;
            break;
        case 6:
            width_display = 196;
            height_display = 96;
            break;
        case 7:
            width_display = 640;
            height_display = 480;
            break;
        case 8:
            width_display = 250;
            height_display = 128;
            break;
        case 9:
            width_display = 800;
            height_display = 480;
            break;
        case 10:
            width_display = 280;
            height_display = 480;
            break;
    }

    switch (dispPtype) {
        case 0:  // TFT
            mirror_width = false;
            extra_tft_bitshifting = true;  // Special case for the TFT Type
            break;
        case 1:  // EPA
            mirror_width = false;
            break;
        case 2:  // EPA1
            mirror_width = false;
            break;
        case 3:  // EPA2
            mirror_width = false;
            break;
    }

    if (giciType & 0x100)  // Some special case, needs to be tested if always correct
        mirror_width = true;

    bool fourcolor_packed = false;
    switch (availColors) {
        case 0:  // BW
            extra_color = false;
            break;
        case 1:  // BWR
            extra_color = true;
            break;
        case 2:  // BWY
            extra_color = true;
            break;
        case 3:  // BWRY — single bitplane, 2 bpp packed (GICisky four-color)
            extra_color = false;
            fourcolor_packed = true;
            break;
        case 4:  // BWRGBYO
            extra_color = true;
            break;
    }
    switch (singleDoubleMirror) {
        case 0:  // Single image
            break;
        case 1:  // 2 Images
            break;
    }

    uint32_t len_compressed = 0;
    if (canDoCompression)
        len_compressed = 4;
    uint32_t curr_input_posi = 0;
    uint32_t byte_per_line = (height_display / 8);
    if (height_display % 8 != 0)
        byte_per_line++;
    Mirrorbuffer = (uint8_t*)malloc(byte_per_line + 1);
    if (Mirrorbuffer == nullptr) {
        Serial.println("BLE Could not create Mirrorbuffer!");
        return 0;
    }
    Serial.printf("BLE Filter options:\r\n");
    Serial.printf("screenResolution %d\r\n", screenResolution);
    Serial.printf("dispPtype %d\r\n", dispPtype);
    Serial.printf("availColors %d\r\n", availColors);
    Serial.printf("special_color %d\r\n", special_color);
    Serial.printf("singleDoubleMirror %d\r\n", singleDoubleMirror);
    Serial.printf("canDoCompression %d\r\n", canDoCompression);
    Serial.printf("byte_per_line %d\r\n", byte_per_line);
    Serial.printf("width_display %d\r\n", width_display);
    Serial.printf("height_display %d\r\n", height_display);
    Serial.printf("mirror_width %d\r\n", mirror_width);
    Serial.printf("fourcolor_packed %d\r\n", (int)fourcolor_packed);
    if (fourcolor_packed) {
        // GICisky BWRY: single bitplane, 2 bpp packed MSB-first.
        // Source from makeimage.cpp is dual-plane: plane1 (B/W) in [0..plane_size),
        // plane2 (color) in [plane_size..2*plane_size). Mapping per pixel:
        //   white (p1=0,p2=0) -> 01, black (1,0) -> 00,
        //   red   (0,1)       -> 11, yellow (1,1) -> 10.
        // i.e. high_bit = plane2, low_bit = ~plane1.
        if (mirror_width) {
            Serial.println("BLE BWRY mirror_width path is untested for this model");
        }
        uint32_t plane_size = (uint32_t)width_display * byte_per_line;
        uint32_t bpl_packed = byte_per_line * 2;
        for (int col = 0; col < width_display; col++) {
            if (canDoCompression) {
                buffer[len_compressed++] = 0x75;
                buffer[len_compressed++] = bpl_packed + 7;
                buffer[len_compressed++] = bpl_packed;
                buffer[len_compressed++] = 0x00;
                buffer[len_compressed++] = 0x00;
                buffer[len_compressed++] = 0x00;
                buffer[len_compressed++] = 0x00;
            }
            for (int b = 0; b < byte_per_line; b++) {
                uint32_t off = (uint32_t)col * byte_per_line + b;
                uint8_t bw = (off < queueItem->len) ? queueItem->data[off] : 0;
                uint8_t clr = (off + plane_size < queueItem->len) ? queueItem->data[off + plane_size] : 0;
                for (int half = 0; half < 2; half++) {
                    uint8_t out = 0;
                    for (int bit = 0; bit < 4; bit++) {
                        int srcbit = 7 - (half * 4 + bit);
                        uint8_t p1 = (bw >> srcbit) & 1;
                        uint8_t p2 = (clr >> srcbit) & 1;
                        uint8_t hi = p2;
                        uint8_t lo = p1 ? 0 : 1;
                        out |= (hi << (7 - bit * 2)) | (lo << (6 - bit * 2));
                    }
                    buffer[len_compressed++] = out;
                }
            }
        }
    } else {
        for (int i = 0; i < width_display; i++) {
            if (canDoCompression) {
                buffer[len_compressed++] = 0x75;
                buffer[len_compressed++] = byte_per_line + 7;
                buffer[len_compressed++] = byte_per_line;
                buffer[len_compressed++] = 0x00;
                buffer[len_compressed++] = 0x00;
                buffer[len_compressed++] = 0x00;
                buffer[len_compressed++] = 0x00;
            }
            if (mirror_width) {
                for (int b = 0; b < byte_per_line; b++) {
                    Mirrorbuffer[b] = ~queueItem->data[curr_input_posi++];
                }
                for (int b = byte_per_line - 1; b >= 0; b--) {
                    buffer[len_compressed++] = swapBits(Mirrorbuffer[b]);
                }
            } else {
                for (int b = 0; b < byte_per_line; b++) {
                    buffer[len_compressed++] = ~queueItem->data[curr_input_posi++];
                }
            }
        }
        if (extra_color) {
            for (int i = 0; i < width_display; i++) {
                if (canDoCompression) {
                    buffer[len_compressed++] = 0x75;
                    buffer[len_compressed++] = byte_per_line + 7;
                    buffer[len_compressed++] = byte_per_line;
                    buffer[len_compressed++] = 0x00;
                    buffer[len_compressed++] = 0x00;
                    buffer[len_compressed++] = 0x00;
                    buffer[len_compressed++] = 0x00;
                }
                if (mirror_width) {
                    for (int b = 0; b < byte_per_line; b++) {
                        if (queueItem->len <= curr_input_posi)
                            Mirrorbuffer[b] = 0x00;  // Do not anything outside of the buffer!
                        else
                            Mirrorbuffer[b] = queueItem->data[curr_input_posi++];
                    }
                    for (int b = byte_per_line - 1; b >= 0; b--) {
                        buffer[len_compressed++] = swapBits(Mirrorbuffer[b]);
                    }
                } else {
                    for (int b = 0; b < byte_per_line; b++) {
                        if (queueItem->len <= curr_input_posi) {
                            buffer[len_compressed++] = 0x00;  // Do not anything outside of the buffer!
                        } else {
                            buffer[len_compressed++] = queueItem->data[curr_input_posi++];
                        }
                    }
                }
            }
        }
    }
    if (canDoCompression) {
        buffer[0] = len_compressed & 0xff;
        buffer[1] = (len_compressed >> 8) & 0xff;
        buffer[2] = (len_compressed >> 16) & 0xff;
        buffer[3] = (len_compressed >> 24) & 0xff;
    }
    free(Mirrorbuffer);
    return len_compressed;
}

// Pack the image makeimage drew for a Wolink/Zhsunyco tag into the panel RAM layout (see wolinkPanels). The source is
// one bit plane (black and white image) or two, each width*height/8 bytes: plane 1 has black and yellow set, plane 2
// red and yellow. makeimage turned the drawn image by the tagtype's rotatebuffer before packing each plane line by
// line, MSB first. Output: width*height/4 bytes. Returns the produced length, or 0 on failure.
uint32_t pack_wolink_image(uint8_t address[8], uint8_t* buffer, uint32_t max_len) {
    PendingItem* queueItem = getQueueItem(address, BLE_curr_dataVer);
    if (queueItem == nullptr) {
        // replaced or cleared since BLETask picked it: the next round takes what is queued now
        Serial.printf("Wolink pack: queued item for %02X%02X%02X%02X%02X%02X is gone\r\n",
                      address[5], address[4], address[3], address[2], address[1], address[0]);
        return 0;
    }
    if (!loadQueueItemData(queueItem)) {
        Serial.print("Wolink pack: can't load " + String(queueItem->filename) + "\r\n");
        return 0;
    }

    tagRecord* taginfo = tagRecord::findByMAC(address);
    const uint8_t hwType = (taginfo != nullptr) ? taginfo->hwType : 0;
    const WolinkPanel* panel = wolinkPanelByHwType(hwType);
    if (panel == nullptr) {
        Serial.printf("Wolink pack: unsupported hwType 0x%02X, dropping the item\r\n", hwType);
        dropQueueItem(address, BLE_curr_dataVer);
        return 0;
    }
    const uint32_t width = panel->width;
    const uint32_t height = panel->height;
    const uint32_t out_len = width * height / 4;
    if (out_len > max_len) {
        Serial.printf("Wolink pack: buffer too small (%u < %u)\r\n", (unsigned)max_len, (unsigned)out_len);
        return 0;
    }
    const uint8_t dataType = queueItem->pendingdata.availdatainfo.dataType;
    if (dataType != DATATYPE_IMG_RAW_1BPP && dataType != DATATYPE_IMG_RAW_2BPP) {
        // a command (reboot, LED, ...) or a compressed image: nothing a Wolink tag can show
        Serial.printf("Wolink pack: unsupported data type 0x%02X, dropping the item\r\n", dataType);
        dropQueueItem(address, BLE_curr_dataVer);
        return 0;
    }
    // The image was drawn from the tagtype json. One that doesn't describe this panel (an old or foreign file under
    // the same id) would end up as noise on the panel.
    const HwType tagtype = getHwType(hwType);
    if (tagtype.width != width || tagtype.height != height || tagtype.bpp != 2) {
        Serial.printf("Wolink pack: /tagtypes/%02X.json is %ux%u %u bpp, the %s panel is %ux%u 2 bpp: update that file. Dropping the item\r\n",
                      hwType, (unsigned)tagtype.width, (unsigned)tagtype.height, (unsigned)tagtype.bpp, panel->name, (unsigned)width, (unsigned)height);
        dropQueueItem(address, BLE_curr_dataVer);
        return 0;
    }
    const uint8_t rotatebuffer = tagtype.rotatebuffer % 4;
    const uint32_t lineBits = (rotatebuffer % 2) ? height : width;  // makeimage line length
    if (lineBits % 8 != 0) {
        // makeimage starts a byte per pixel line, not per 8 pixels: lines that aren't whole bytes overlap
        Serial.printf("Wolink pack: rotatebuffer %u in /tagtypes/%02X.json makes %u-pixel lines, not whole bytes. Dropping the item\r\n",
                      rotatebuffer, hwType, (unsigned)lineBits);
        dropQueueItem(address, BLE_curr_dataVer);
        return 0;
    }
    // makeimage writes the colour plane only when the image has red or yellow pixels: a black and white image is a
    // single plane and has colour bit 0 everywhere.
    const uint32_t plane_size = width * height / 8;
    if (queueItem->len < plane_size) {
        Serial.printf("Wolink pack: source too small (%u < %u), dropping the item\r\n",
                      (unsigned)queueItem->len, (unsigned)plane_size);
        dropQueueItem(address, BLE_curr_dataVer);
        return 0;
    }
    const bool hasColor = queueItem->len >= 2 * plane_size;
    const uint8_t* bwPlane = queueItem->data;
    const uint8_t* colorPlane = queueItem->data + plane_size;
    Serial.printf("Wolink pack: %s %ux%u, %s-major xflip %d yflip %d, rotatebuffer %u, %s\r\n", panel->name,
                  (unsigned)width, (unsigned)height, panel->columnMajor ? "column" : "row", panel->xFlip, panel->yFlip,
                  rotatebuffer, hasColor ? "colour" : "black and white");

    // Walk the RAM in order: 4 pixels make a byte, and every line is whole bytes (static_assert above).
    const uint32_t lines = panel->columnMajor ? width : height;
    const uint32_t lineLength = panel->columnMajor ? height : width;
    uint8_t* out = buffer;
    uint8_t packed = 0;
    uint32_t pixelsInByte = 0;
    for (uint32_t line = 0; line < lines; line++) {
        for (uint32_t i = 0; i < lineLength; i++) {
            // the displayed pixel that goes here
            uint32_t x, y;
            if (panel->columnMajor) {
                x = panel->xFlip ? width - 1 - line : line;
                y = panel->yFlip ? height - 1 - i : i;
            } else {
                y = panel->yFlip ? height - 1 - line : line;
                x = panel->xFlip ? width - 1 - i : i;
            }
            // where makeimage put it: the inverse of the turn in spr2color() at rotation 0
            uint32_t bufX, bufY;
            switch (rotatebuffer) {
                case 0:
                    bufX = x;
                    bufY = y;
                    break;
                case 1:
                    bufX = y;
                    bufY = width - 1 - x;
                    break;
                case 2:
                    bufX = width - 1 - x;
                    bufY = height - 1 - y;
                    break;
                default:
                    bufX = height - 1 - y;
                    bufY = x;
                    break;
            }
            const uint32_t bitIndex = bufY * lineBits + bufX;
            const uint8_t mask = 0x80 >> (bitIndex % 8);
            const bool blackOrYellow = bwPlane[bitIndex / 8] & mask;
            const bool redOrYellow = hasColor && (colorPlane[bitIndex / 8] & mask);
            // black 00, white 01, yellow 10, red 11
            packed = (packed << 2) | (redOrYellow ? 0x02 : 0x00) | (blackOrYellow ? 0x00 : 0x01);
            if (++pixelsInByte == 4) {
                *out++ = packed;
                packed = 0;
                pixelsInByte = 0;
            }
        }
    }
    return out_len;
}

uint32_t get_ATC_BLE_OEPL_image(uint8_t address[8], uint8_t* buffer, uint32_t max_len, uint8_t* dataType, uint8_t* dataTypeArgument, uint16_t* nextCheckIn) {
    uint32_t t = millis();
    PendingItem* queueItem = getQueueItem(address, BLE_curr_dataVer);
    if (queueItem == nullptr) {
        // replaced or cleared since BLETask picked it: the next round takes what is queued now
        Serial.printf("BLE: queued item for %02X%02X%02X%02X%02X%02X%02X%02X is gone\r\n", address[7], address[6], address[5], address[4], address[3], address[2], address[1], address[0]);
        return 0;
    }
    if (!loadQueueItemData(queueItem)) {
        // missing file or no memory: counts as a failed try, so a lasting problem ends with the give-up
        Serial.print("No data for " + String(queueItem->filename) + "\r\n");
        return 0;
    }
    if (queueItem->len > max_len) {
        Serial.print("The upload is too big, dropping it\r\n");
        dropQueueItem(address, BLE_curr_dataVer);
        return 0;
    }
    *dataType = queueItem->pendingdata.availdatainfo.dataType;
    *dataTypeArgument = queueItem->pendingdata.availdatainfo.dataTypeArgument;
    *nextCheckIn = queueItem->pendingdata.availdatainfo.nextCheckIn;
    uint32_t len_compressed = queueItem->len;
    memcpy(buffer, queueItem->data, queueItem->len);
    Serial.print("Data is prepared Len: " + String(queueItem->len) + "\r\n");
    return queueItem->len;
}

#endif
