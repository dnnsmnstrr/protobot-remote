# ProtoBot Remote for CardputerZero

A 320 × 170 LVGL BLE remote control app for the [Microbots ProtoBot](https://github.com/microbotsio/ProtoBot) on the M5Stack CardputerZero.

## Features

- **BLE discovery, GATT control & auto-reconnect** over Linux BlueZ (GIO/D-Bus) on CardputerZero, with a simulated BLE backend on the macOS desktop simulator.
- **Multi-key keyboard driving** (`WASD`, Arrow keys, or `F/Z/X/C`) with independent press/release tracking, gentler turning with smooth ramp-up, **Shift** full-speed boost, and instant neutral (`[100, 100]`) stop on release, disconnect, or exit.
- **Live Drive HUD & telemetry** showing the virtual joystick position, `[X, Y]` values, battery percentage (`BAT XX%`), compass heading (`HDG`), speed level (`1–5`), obstacle avoidance, face-north mode, and RGB LED color presets.
- **Preset Shapes view (`Tab`)** to run ProtoBot's built-in shapes (`Circle`, `Triangle`, `Square`, `Infinity`, `Spin`) with adjustable size and loop mode.

## Controls

### Scan / Connect screen
- **Up / Down** (`W/S`, `F/X`, `5/6`, Arrow keys): Select a device
- **Enter** or **7**: Connect to the selected ProtoBot
- **R** or **Space**: Start / stop BLE scan
- **Tab**: Toggle filter between ProtoBot-only and All BLE devices
- **T**: Toggle dark / light theme
- **Esc** (hold): Quit

### Drive HUD screen
- **W/A/S/D**, **Arrow keys**, or **F/Z/X/C**: Drive (supports simultaneous diagonals)
- **Shift (hold)**: Boost to 100% full speed while driving
- **Space**: Emergency stop (immediately sends `[100, 100]` and stops any active shape)
- **1–5** (or **Q/-** and **E/+**): Set speed level (`35%` to `100%`)
- **O**: Toggle obstacle avoidance
- **N**: Toggle face-north mode
- **L**: Cycle onboard RGB LED color preset
- **Tab**: Switch to Preset Shapes view
- **T**: Toggle dark / light theme
- **Esc** (short press) or **Backspace**: Stop robot and disconnect back to scan screen
- **Esc** (hold): Stop robot and quit

### Preset Shapes screen (`Tab` while connected)
- **Up / Down** (`W/S`, `F/X`, Arrow keys): Select shape (`Circle`, `Triangle`, `Square`, `Infinity`, `Spin`)
- **Enter** or **1–5**: Start or stop the selected shape
- **Left / Right** (`A/D`, `Z/C`, `Q/E`, `-/+`): Adjust shape size (`10%–100%`)
- **L**: Toggle continuous loop
- **Space**: Stop immediately
- **Tab**: Return to Drive HUD

## BLE Protocol (`microbotsio/ProtoBot`)

- Primary Service UUID: `12345678-1234-1234-1234-123456789012` (fallback `12345678-1234-1234-1234-123456789015`)
- Joystick Characteristic (`abcd1234-abcd-1234-abcd-123456789012`): 2 bytes `[X, Y]` in `0..200` (`100` = neutral)
- Settings Characteristic (`dcba4330-dcba-4321-dcba-432123456789`): 10-byte settings payload sent on connect and on toggle

## Desktop simulator on Apple Silicon macOS

```sh
cmake --preset darwin-arm64
cmake --build --preset darwin-arm64-rel
./build/darwin-arm64/Release/protobot_remote
```

## Build a CardputerZero package

```sh
cmake --preset cp0-cross -DAPP_DISPLAY_NAME=ProtoBot -DAPP_DEBIAN_REVISION=rev1
cmake --workflow --preset cp0-cross-package
```

Install the generated `.deb` on the CardputerZero:

```sh
scp dist/ProtoBot_0.1.0_rev1_arm64.deb <user>@<device-ip>:/tmp/
ssh <user>@<device-ip> "sudo apt install /tmp/ProtoBot_0.1.0_rev1_arm64.deb"
```
