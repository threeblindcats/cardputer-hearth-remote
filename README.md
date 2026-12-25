# Hearth Remote Adv

Tilt + keyboard Home Assistant remote for the M5Stack Cardputer ADV, installed as an M5Launcher app from the SD card.

Current release: **v1.3** (dedicated standalone) (`releases/HearthRemoteAdv_v1.3_ota.bin`, app-only image).

v1.2: a firm shake (two strong jolts within about 0.65 s) turns all 9 lights on. It is ignored while SPACE tilt is held, on the setup screen, and on the update screen.

## Setup (phone, no file editing)
If the remote has no saved Wi-Fi/Home Assistant settings, it starts a Wi-Fi hotspot **HearthRemote-Setup**.
Join it from a phone and open **http://192.168.4.1**, enter the Wi-Fi name, Wi-Fi password, Home Assistant URL and a long-lived access token, then Save. Settings are stored in the Cardputer's memory (NVS) and survive updates.
Press **S** on the Status page to open setup again.
Optionally, `/hearth_remote.json` on the SD card is imported once if nothing is saved yet (see `hearth_remote.example.json`).

## Keys
| Page | Key | Does |
|---|---|---|
| any | TAB | Next page: LIGHTS > FAN > ARM > STATUS |
| LIGHTS | 1-9 | Single mode: toggle that light. Multi mode: check/uncheck |
| LIGHTS | Aa | Toggle Multi-Select |
| LIGHTS | OK | Multi: turn checked lights on (off if all already on). Single: toggle target |
| LIGHTS | 0 / = | All 9 lights off / on (never a smart plug) |
| LIGHTS | hold SPACE + tilt | Brightness (forward/back) and color (left/right), zeroed at the angle when SPACE was pressed |
| LIGHTS | ; . , / | Brightness +/-10%, hue +/-15 degrees |
| FAN | OK or SPACE | Toggle Bed Tent Fan |
| ARM | OK or 1 / DEL or 0 | Arm Away / Disarm |
| STATUS | R | Rotate screen (saved) |
| STATUS | U | Check GitHub for an update and download it to SD `/downloads/` |
| STATUS | S | Open phone setup hotspot |

## Updating over Wi-Fi (safe for M5Launcher)
The app never writes flash. **U** on Status downloads the newer `.bin` to `/downloads/` on the SD card, then **OK** restarts into M5Launcher (deep-sleep wake, which M5Launcher's bootloader treats like a power-on). In M5Launcher choose SD > downloads > Install. If it restarts back into the remote instead, switch the Cardputer off and on.

## Build
`pio run` then copy `.pio/build/cardputer-adv/firmware.bin`.
