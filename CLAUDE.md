# Project notes for Claude

Liquid Lighting is a public, professional open-source project. Keep everything committed here suitable for a public audience.

## Public-repo rules
- Never commit personal data: home addresses, real names beyond the maintainer's GitHub identity, private emails, phone numbers, photos of people or homes, Wi-Fi credentials, API keys, tokens, or signing keystores. Demo data stays fictional (use 192.168.4.x example addresses and generic room names).
- Before every commit, scan the tree for secrets and personal strings, and confirm `*.keystore`, `pi-hub/data/`, and real `config.h` values are not tracked.
- Use the maintainer's configured git identity. Do not rewrite published history unless asked.
- Tone in docs, UI text, commit messages and release notes: professional, neutral, no hype. Release notes and README speak about "the app" and "users", never "you".
- Keep the development-status disclaimer in the README and in every release description: development/testing use, as-is, not for safety-critical lighting, no affiliation with WLED, Govee, Philips Hue, Home Assistant or Tuya.

## Engineering rules
- The app is one file: `ui/liquid-lighting.html`. After changing it, copy it to `android/app/src/main/assets/` and run `./firmware/tools/build_ui.sh` so the Android app and ESP32 firmware embed the same version.
- The Pi hub (`pi-hub/server.js`) and ESP32 firmware share one HTTP API. Say so plainly when a feature exists on only one (Home Assistant and Hue are Pi-only).
- `node --check` is not enough. Start the hub and call the endpoints (a mock Home Assistant is easy to stand up) before committing hub changes.
- Hub secrets (Govee key, HA token, Hue key) stay on the hub. Never sync them into the app config.
- State what was tested and what was not. Hardware-dependent code (Hue, ESP32, WLED audio sync) stays flagged as untested until run on real devices.

## Releases
- Version in `android/app/build.gradle.kts` (versionCode and versionName), tag `vMAJOR.MINOR.PATCH`, mark as pre-release while in development.
- Sign APKs with the maintainer's existing release key, kept outside the repo, so updates install over earlier builds.
- Ship the APK inside a `.zip` (GitHub and some browsers reject bare APKs). Copy each build to `D:\WLED\releases` on the maintainer's PC as well as the chat outputs.
- Release description: what changed, requirements, installation, known limitations, disclaimer.

## Feedback loop
Tester feedback (from Nick) arrives as screenshots and notes. Triage into bugs, UX, and feature requests; fix bugs first.
