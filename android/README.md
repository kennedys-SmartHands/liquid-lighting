# Liquid Lighting — Android app

A zero-dependency WebView wrapper around `assets/liquid-lighting.html`. Being a real app
sidesteps every browser restriction that broke things at your friend's place:

- http:// calls to WLED work (no mixed-content blocking)
- subnet scanning works from anywhere
- Govee cloud works **directly** — no CORS proxy / Cloudflare Worker needed in the app
- localStorage persists, so profiles/devices/scenes survive restarts
- proper launcher icon, fullscreen, back button navigates WLED settings pages

## Build (Android Studio — easiest)
1. Open Android Studio → Open → select this `android/` folder. Let it sync
   (it will fetch Gradle 8.9 / AGP automatically).
2. Plug in your phone (USB debugging on) → Run ▶. Done — it installs and launches.
3. For a shareable APK: Build → Generate App Bundles or APKs → APK. The debug APK at
   `app/build/outputs/apk/debug/app-debug.apk` installs on any phone with
   "install unknown apps" allowed — fine for personal use.

## Command line (if you have the SDK)
    cd android && gradle assembleDebug

## Updating the UI
The app is just the HTML file. When the UI changes, copy the new
`ui/liquid-lighting.html` over `app/src/main/assets/liquid-lighting.html`
and rebuild. (The repo zip ships with the current UI already in place.)

## Notes
- The WebView only ever loads the bundled page; any other http(s) link opens in the browser.
  File access and universal file-URL access are off. The page talks to WLED/hub devices
  over CORS (WLED and the hubs here allow it).
- `allowBackup` is off and cleartext HTTP is on (LAN devices such as WLED are plain http).
- Release signing: create your own keystore (`keytool -genkeypair ...`) and keep it out of git.
- iPhone: no equivalent trick. On iOS use the hub-served page (http://liquid.local) + Add to Home Screen.
