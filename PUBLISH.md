# Application Store Publish Record

Portal: <https://dev.cardputer.cc/#/upload>

## Package

- Debian package path: `dist/ProtoBot_0.1.0_rev15_arm64.deb`
- Package: `protobot-remote`
- Version: `0.1.0-rev15`
- Architecture: `arm64`
- Maintainer: `Dennis Muensterer <dennismuensterer@gmail.com>`
- APPLaunch desktop path: `/usr/share/APPLaunch/applications/protobot_remote.desktop`
- Executable path: `/usr/bin/protobot_remote`

## Source and Ownership

- Public source repository: `https://github.com/dnnsmnstrr/protobot-remote`
- GitHub owner: `dnnsmnstrr`
- License: `MIT`
- Share code: `PBOT`

## Listing

- Application name: `ProtoBot`
- One-line summary (max 80 chars): `BLE remote control for Microbots ProtoBot on CardputerZero.`
- Description: `Drive and control a Microbots ProtoBot robot directly from your CardputerZero over Bluetooth Low Energy. Supports multi-key keyboard steering (WASD, F/Z/X/C, and Arrow keys) with smooth ramp-up and Shift full-speed boost, automatic BLE reconnect, live battery and compass heading telemetry, obstacle avoidance, face-north mode, RGB LED presets, and a Tab-toggled Preset Shapes view (Circle, Triangle, Square, Infinity, Spin).`
- Categories: `utility`, `hardware`
- Permissions: `network` (`true`), all other permission flags `false`

## Assets

- 256 × 256 source icon: `assets/images/protobot-remote.png`
- Icon packaged in `.deb`: `/usr/share/APPLaunch/share/images/protobot-remote.png`
- Screenshot 1 (`320 × 170`): `screenshot/01-scan.png`
- Screenshot 2 (`320 × 170`): `screenshot/02-drive-dark.png`
- Screenshot 3 (`320 × 170`): `screenshot/03-shapes-dark.png`
- Screenshot 4 (`320 × 170`): `screenshot/04-drive-light.png`

## Preflight

- [x] `.deb` exists and can be parsed (`dpkg-deb -f` / `dpkg-deb -c`).
- [x] Control fields contain Package, Version, Architecture (`arm64`), and real Maintainer.
- [x] APPLaunch `.desktop`, executable, and `256 × 256` PNG icon exist inside the package.
- [x] `app-builder.json` has complete `store` metadata with no `TODO:` placeholders.
- [x] Four clean `320 × 170` screenshots exist and match the current UI.
- [x] No credentials, tokens, or private endpoints are embedded.
- [ ] Submitted on <https://dev.cardputer.cc/#/upload>.
