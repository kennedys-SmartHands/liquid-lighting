# Liquid Lighting

> **Development status.** Liquid Lighting is under active development and is provided for development and testing purposes only. It is not a certified or finished consumer product, and APIs, config formats and features may change without notice. Use it at your own risk, and don't rely on it for anything safety-critical (for example emergency or egress lighting). It is not affiliated with or endorsed by WLED, Govee or Home Assistant.

Segmented, room-based lighting control for Android. Organize lights into rooms and segments, drive WLED, Govee, E1.31/sACN DMX and MQTT from one app, and plug straight into Home Assistant and other smart-home setups. Started as a personal project for our own home and grew into a general-purpose controller.

One web app, two interchangeable hubs (ESP32 or Raspberry Pi), speaking WLED, Govee (LAN-first with cloud fallback), E1.31/sACN DMX, and MQTT.

## Layout

    ui/liquid-lighting.html   the app (also embedded in the firmware)
    firmware/                 PlatformIO project — ESP32 hub
    pi-hub/                   Node hub — Raspberry Pi or any always-on box

Both hubs expose the identical HTTP API, so the app doesn't care which one it's talking to.

## ESP32 hub

1. Edit `firmware/src/config.h` (WiFi SSID/password, hostname, optional `HUB_TOKEN`). Don't commit your edited copy.
2. `pio run -t upload` from `firmware/` (install PlatformIO if needed: `pip install platformio`).
3. Open `http://liquid.local` — the app is served from flash, gzipped.

If you change the UI, regenerate the embedded copy: `./firmware/tools/build_ui.sh` from the repo root, then re-flash.

Notes: handles 2–4 simultaneous browser clients comfortably (phone + tablet). Govee cloud calls currently skip TLS certificate verification (`setInsecure`); see SECURITY.md. Up to 4 active DMX universes and 16 LAN Govee devices; bump `MAX_UNI` / `MAX_GOVEE` if you outgrow that.

## Pi hub

    cd pi-hub
    npm install
    LL_TOKEN=choose-a-long-random-string sudo -E node server.js   # or PORT=8080 without sudo

For boot persistence, copy `liquid-lighting.service` to `/etc/systemd/system/`, adjust paths, then `sudo systemctl enable --now liquid-lighting`. Config and shared app state live in `pi-hub/data/`.

## What the hub adds over the standalone HTML file

- **Shared config** — devices, rooms, scenes sync through the hub; phone and tablet always match.
- **Govee LAN control** — instant, local, no rate limits, for devices with "LAN Control" enabled in the Govee Home app. Cloud fallback (needs your API key, saved on the hub) covers the rest.
- **E1.31 / sACN DMX out** — add a "DMX" device (universe, start channel, pixel count) and the hub multicasts standard sACN. Works with WLED in E1.31 receive mode, sACN→DMX gateways, and pro fixtures. Universes refresh every 800 ms so receivers never time out.
- **MQTT** — configure the broker in Setup. Then from Home Assistant / Node-RED / cron:

      topic liquid/set, JSON payloads:
        {"scene":"Movie Night"}
        {"all":"off"}
        {"room":"Lanai","on":true,"bri":180}
        {"device":"Desk Strip","rgb":[255,140,60]}

  State on `liquid/state` (retained, every 30 s), availability on `liquid/status`. Because the hub executes commands itself from the stored config, automations work with every phone off.

## Smart plugs, Tuya / Smart Life, and Philips Hue (Pi hub)

- **Home Assistant** (recommended for plugs): in Setup → Home Assistant, enter your HA URL and a long-lived access token, then *Import plugs & lights*. Anything HA exposes as a `switch` or `light` can be added, which covers Smart Life / Tuya outlets (via HA's Tuya integration), Zigbee, and devices behind Bluetooth bridges. On/off-only outlets get a simple on/off sheet; dimmable and color lights get the full controls.
- **Philips Hue**: in Setup → Philips Hue, enter the bridge IP, press the link button on the bridge, tap *Pair bridge*, then *Import Hue lights*.
- Tokens and keys live on the hub only. They are not stored in the app or in the synced config. The hub only talks to hosts on your local network.
- ESP32 firmware does not support these yet; use the Pi hub for plugs and Hue.

## Choosing a hub

ESP32: ~$6, half a watt, boots in a second, zero maintenance, no OS. Pi Zero 2 W: easier to debug, no flashing toolchain, room to grow into Home Assistant later. The API is identical — start with either, switch anytime (export the config from the app, import on the other).

## Standalone (no hub)

The HTML file still works opened directly or served from anything over plain http: WLED direct, Govee via the cloud (Cloudflare Worker proxy in Setup for CORS). DMX and MQTT need a hub.

## Securing the hub

The hub controls your lights, so set a token. On the Pi use `LL_TOKEN` (or `"token"` in `data/config.json`); on the ESP32 set `HUB_TOKEN` in `config.h`. Enter the same value in the app under Setup → Hub token. Only `/api/ping` stays open. Never expose the hub to the internet; keep it on your LAN or behind a VPN. Details in [SECURITY.md](SECURITY.md).

## Android app

See [android/README.md](android/README.md). Build with Android Studio, or `gradle assembleDebug`. Sign your own release builds with your own keystore; keystores are git-ignored and must never be committed.

## Palette

The UI uses the "Low tide" palette: `#C8D5C7` `#86B1AC` `#3E767E` `#173C4A` `#0A1A24`, with a 14px wave-line backdrop. Light and dark follow the system setting.

## License

MIT, see [LICENSE](LICENSE).

## Disclaimer

This software is provided "as is", without warranty of any kind (see the MIT license). It is a work in progress intended for development and testing. Controlling mains-powered or high-current lighting hardware can be dangerous; follow the manufacturer's instructions and local electrical codes. Product names are trademarks of their respective owners.
