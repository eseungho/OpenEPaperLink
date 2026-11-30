# Wolink / Zhsunyco BLE ESL — protocol notes (from manufacturer app RE)

Reverse-engineered from the manufacturer Android app **"WoPda"** (pkg `d29lc2w.new_pda`),
a Flutter app. Static analysis with [blutter](https://github.com/worawit/blutter) against
`lib/arm64-v8a/libapp.so` (Flutter **3.9.2** / Dart **3.9.2**, snapshot `97ff04a7…`, not obfuscated).
This complements the original RE in `NickWaterton/Wolink` (`wolink_ble.py`) that the OEPL
`ble_filter.cpp` / `ble_writer.cpp` Wolink support is based on.

## TL;DR — what the app does and does NOT contain
- The app is a **thin BLE relay**. The label image is **rendered AND packed on the vendor cloud**
  (endpoints `/eslpng/`, `/template/query?type=epd`, `/mobile/ack/ble`). The app fetches it
  (`API::get` / `DioService`), **base64-decodes** it (`Base64Codec.decode`), and streams the bytes
  over BLE. **No pixel packing, dithering, colour mapping, or image compression exists anywhere in
  the decompiled app** (verified: no image-size constants, no `decodeImage`/`getBytes`/`ZLibCodec`
  in the BLE path).
- ⇒ The **pixel-packing / colour matrix ("노브 조합") is NOT extractable from the APK** — it lives on
  the server. The APK *is* authoritative for the **BLE transport** (UUIDs, auth, framing, CRC,
  firmware-version handling).

## Tech stack (from `asm/<pkg>/` dirs)
`flutter_blue_plus` (BLE) · `flutter_nfc_kit`/`ndef` (NFC path) · `encrypt`+`pointycastle` (AES) ·
`dio` (cloud API) · GetX (state). App code under `app/utils/ble.dart`, `app/utils/tools.dart`,
`app/modules/skyline/{ble,nfc,esl,esl_wifi,pad}/…`.

## GATT service & characteristics
Vendor UUIDs are ASCII strings stored little-endian, so the bytes read reversed as
`WOLINKBLEESL2020…2025`:

| UUID | Role (app) | Used by OEPL? |
|---|---|---|
| `30323032-4C53-4545-4C42-4B4E494C4F57` | **Service** (…ESL2020) | yes |
| `31323032-…` (2021) | **Data** (image chunks) | yes (`wolinkDataUUID`) |
| `32323032-…` (2022) | **Config** | **no** |
| `33323032-…` (2023) | **Auth** (challenge/response) | yes (`wolinkAuthUUID`) |
| `34323032-…` (2024) | **Status** (notify) | yes (`wolinkStatusUUID`) |
| `35323032-…` (2025) | **Battery / info** | **no** |
| `3e3d1158-5656-4217-b715-266f37eb5000` | second service (OTA/`UpgradeService`, `OTA_ERROR`) | no |

## Advertisement and panel identification
The vendor's own "BLE Display API" (PDF in `NickWaterton/Wolink`) gives the manufacturer data
(big-endian fields), and the `32323032-…` characteristic returns the same fields from PID on:

| bytes | field | seen |
|---|---|---|
| 0..1 | company id `0xBBAA` (raw `AA BB`) | |
| 2..3 | PID | `0x3000` on every tag |
| 4..5 | AppVer (tag firmware) | `0x000E` |
| 6..7 | HwVer | `0x0330` |
| 8..9 | **DispVer** (display driver) | tells the panels apart |
| 10..11 | battery mV | |

The first OEPL support read bytes 4..5 as a model id and required `0x000E`; that is the firmware
version, so the type now comes from DispVer alone (`wolinkToOEPLtype()`), and the AP shows AppVer as
the tag's fw. Bytes 4..5 stay in the tagDB MAC (bytes 6..7) so existing tags keep their identity.

| hwType | panel | DispVer | example | RAM order (displayed image) | hardware |
|---|---|---|---|---|---|
| D0 | 2.13" 250x128 (122 rows visible) | `0x0103` | WL17117F6A | columns from the left, each from the bottom | confirmed |
| D1 | 3.5" 384x184 | `0x0201` | WL17402773 | columns from the left, each from the bottom | confirmed |
| D2 | 7.5" 800x480 | `0x0203` | WLC79007DA | rows from the top, each from the left | confirmed |
| D3 | 3.7" 416x240 BLE-370BWRY | `0x0403` | WLA75002A0 | columns from the left, each from the **top** | size and order confirmed; top-down from the v2.5.0 test, to re-check |
| D4 | 4.2" 400x300 BLE-420BWRY | `0x0503` | WLA76010B8 | rows from the top, each from the left | **not yet** |

The table lives in `ble_filter.cpp :: wolinkPanels`; `pack_wolink_image()` packs every panel from it,
for either rotatebuffer parity of the tagtype json. D3/D4 were chosen from the glass: the 3.7"
(81.54 x 47.04 mm active area) is the portrait 240x416 glass, like the 2.13"/3.5"; the 4.2" is the
landscape 400x300 glass, like the 7.5". Which DispVer is which size follows the tag IDs (the digit after
`WLA7`/`WL17`/`WLC7` grows with the size: 1 = 2.13", 4 = 3.5", 5 = 3.7", 6 = 4.2", 9 = 7.5").
On hardware (v2.5.0) the 3.7" showed the test image at full size but mirrored top/bottom: the size
and the column order were right, and its columns run from the top, unlike the 2.13"/3.5".

### Bringing up the 3.7" and 4.2"
1. The AP needs `/tagtypes/D3.json` and `D4.json`: they are in the LittleFS image, and the web UI
   downloads a missing one from `resources/tagtypes` on the repo's **master** branch. Before this is on
   master, upload the two files from `ESP32_AP-Flasher/data/tagtypes` with the file editor (`/edit`).
2. Upload `testimages/wolink_test_416x240_D3.jpg` / `wolink_test_400x300_D4.jpg` with `/edit` and give
   the tag the "Static image" content with that file and dithering **off**.
3. Compare the panel with `testimages/wolink_symptoms_*.png` (made by `wolink_harness.py symptoms`):
   each case names the entry of `wolinkPanels` to change. Upside down can also be fixed per tag with
   the rotation setting. The "dispVer swapped" case (the other new panel's image, which may also fail
   to upload) means the two `dispVer` values belong the other way round.
4. Once right, set the panel's "confirmed" in the table comments and in `PANELS` in the harness.

## Authentication — CONFIRMED, key matches OEPL
`tools.dart :: genBleSecret` builds the 16-byte key **inline** (as Dart smi immediates, value =
`imm >> 1`) then `Key()/IV()/AES()` (`encrypt` pkg), AES-128-**CBC**, zero IV:

```
key = 9B 60 9F 28 BC 49 E2 57 29 BD 7B 8D F2 2B 44 20   ← identical to OEPL WOLINK_AES_KEY
```
Flow: read 16-byte challenge from Auth char → AES-CBC encrypt → write 16-byte response.
**OEPL's auth is therefore correct** (this is also why scan/connect/transfer already work).

## Framing
`ble.dart :: transceive` is the single BLE I/O routine:
1. `discoverServices`, `mtuNow`.
2. Auth (above).
3. Read device **firmware-version** string and branch via `String.contains` on:
   `01-00-00-01 / -03 / -06 / -07 / -09 / -0C / -12 / -13` — **per-version handling = the real
   "model↔mode" matrix**. OEPL has **no** version branching.
4. Image bytes (base64-decoded) sent in MTU-sized pieces (`Uint8List.sublist` loop → 11×
   `BluetoothCharacteristic.write`).
5. A commit/refresh frame protected by **`tools.dart :: crc16Cal`** — dual 256-entry tables,
   init `0xFFFF` ⇒ **CRC-16/MODBUS** (poly 0x8005 reflected / 0xA001). **OEPL sends no CRC.**

Other RX helpers: `tools.dart :: decompress` (GZip/ZLib) + `aesDecode` — used for data the app
*receives* (tag/cloud), consistent with the tag's `DECOMPRESS_ERROR` code (tag decompresses what
it is sent).

## Error codes (`BleError.toString`)
`OK, EPD_INIT_ERROR, EPD_WRITE_ERROR, DECOMPRESS_ERROR, OTA_ERROR, UNLOCK ERROR, ACK_ERROR …`

## 7.5" BWRY corruption — diagnosis & fix
The 7.5" panel format was found on hardware by iterating against field photos; each stage is
reproduced offline by `wolink_harness.py` (this dir). The panel reads **2 bpp, ROW-major**
(00=B 01=W 10=Y 11=R). The diagnosis chain:

| pack attempt | how the 2bpp row-major panel renders it | photo |
|---|---|---|
| 2bpp **column**-major (original) | "comb teeth"/90° + white stipple (scan transposed) | yes |
| 1bpp **dual-plane** row-major | image readable but **2×2 tiled, colours wrong** (panel is 2bpp, not 1bpp) | yes |
| **2bpp row-major** | **correct** | — |

Why each symptom: column-major data read row-major transposes → combs; white `01` packed 2bpp = `0x55`
read as the wrong scan = stipple; sending two 1bpp planes to a 2bpp panel halves the horizontal rate
and maps the two planes to the top/bottom screen halves → four tiles with the B/W bits reinterpreted
as 2-bit colour codes.

**Fix (shipped):** `ble_filter.cpp :: pack_wolink_image()` packs the 7.5" as **2 bpp row-major**
(then `WOLINK75_DUAL_PLANE=0, ROW_MAJOR=1, XFLIP=1`; the XFLIP only undid makeimage's rotatebuffer=1
turn). Output stays 96000 B so `wolink_upload()` framing is unchanged. Since the 3.7"/4.2" support the
toggles are the 7.5" row of `wolinkPanels` (row-major, no flips in displayed-image coordinates), and the
output is byte-identical to the toggled code for the 2.13", 3.5" and 7.5".

Secondary (not implicated by the observed symptoms): the cloud may **zlib-compress** large panels
(`DECOMPRESS_ERROR`) and the commit frame carries **CRC-16/MODBUS** — last resort only.

## Definitive verification (no BLE sniffer needed)
Enable **Android Developer Options → "Bluetooth HCI snoop log"** on a phone running WoPda, push a
label to the real 7.5" tag, pull `btsnoop_hci.log`, open in Wireshark. This captures the **exact
packed bytes + framing (CRC, opcodes, compression)** directly — the one source that resolves the
server-side packing.
