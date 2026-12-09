# Security

Liquid Lighting is meant for trusted home networks. Report issues privately via GitHub's "Report a vulnerability" on this repo.

## Model
- Hubs (Pi and ESP32) are LAN devices. **Set a token** (`LL_TOKEN` / `HUB_TOKEN`); without one, anyone on your network can change lights and read/write the synced app config. Never port-forward a hub.
- The hub only answers cross-origin requests from the app (file/null origin) and private-network origins.
- The Govee API key is stored on the hub (`/api/config`) and in the app's local storage. It is no longer included in the config synced to the hub. Hub reads of the key return `(set)`.
- Imported or hub-synced config is sanitized before use, and the page has a Content-Security-Policy.
- Android: WebView loads only the bundled page, file access is disabled, the native bridge is exposed only to that page, backups are off, and the share server (port 8765, only while sharing) caps concurrent connections and times out slow clients.

## Home Assistant and Hue
- The HA token and Hue key are stored in plain text in `pi-hub/data/config.json` on the hub (git-ignored). Protect the hub with `LL_TOKEN` and keep it off the internet. Use a dedicated HA token you can revoke.
- The hub only calls private-network hosts for HA and Hue. Hue bridges use a self-signed certificate, so that connection is not verified.

## Known limitations
- ESP32 firmware calls the Govee cloud with `setInsecure()` (no certificate verification). Anyone able to intercept your traffic could capture the Govee key. Prefer Govee LAN control, or pin a CA in `firmware/src/main.cpp`.
- Traffic to WLED, the hubs and MQTT is plain HTTP/unencrypted, normal for WLED on a LAN.
- The home-screen widget's "all off" broadcast can be triggered by other apps on the same phone.
- Never commit `config.h` with real WiFi credentials, `data/` from the Pi hub, or any keystore.
