# LuminAqua for ESP32

The same LuminAqua — same page, same features — running on a **$5–15 ESP32 board** instead of a Raspberry Pi.

> [!NOTE]
> **Status: new and not yet tested on real lights.** It compiles for ESP32-S3 and classic ESP32 and is a direct
> port of the Pi version, but nobody has run it against a light yet. If you try it, please
> [open an issue](../../../issues) with how it went (good or bad) and the serial monitor output.

## How it differs from the Pi version

| | Raspberry Pi | ESP32 |
|---|---|---|
| Cost | $35–55 + SD card | $5–15 |
| The web page | ✔ | ✔ the same page, built into the firmware |
| Smooth curves, daily timer, 8-step, Right now, presets, profiles, all-lights-at-once | ✔ | ✔ |
| Several lights | ✔ in parallel | ✔ one after another (a save to 3 lights takes a little longer) |
| Clock | internet time | internet time, plus an optional **DS3231 clock module** for power cuts / no internet |
| Works with no internet at all | — | ✔ with a DS3231 (set the clock once from the setup page) |
| Remote access away from home | Tailscale extra | home Wi-Fi only |
| Starts after a power cut | ~30 s | ~2 s |

## What you need

- An **ESP32 board with Bluetooth LE**. Any of these work:
  - **ESP32-S3** dev board, e.g. "ESP32-S3-WROOM-1 DevKitC-1" (the kind with two USB-C ports) → build target `esp32-s3`
  - Classic **ESP32** dev board ("ESP32-WROOM-32 DevKit V1") → build target `esp32`. The **-32U** version takes
    an external antenna, which helps if your lights are far away or behind a tank.
  - Not ESP32-S2 (no Bluetooth).
- A USB cable and a 5 V USB power supply.
- *Optional:* a **DS3231 clock module** ("DS3231 AT24C32", with a coin-cell holder) and 4 jumper wires.

## Install

1. Install [VS Code](https://code.visualstudio.com/) and its **PlatformIO IDE** extension.
2. Download this repository (green **Code** button → *Download ZIP*, or `git clone`), and in VS Code choose
   *File → Open Folder…* → the **`esp32`** folder.
3. Plug the board in. On boards with two USB-C ports, use the one labelled **COM** or **UART**.
4. In the PlatformIO toolbar pick the environment for your board (`env:esp32-s3` or `env:esp32`) and click
   **Upload** (→). The first build downloads the ESP32 tools and takes a few minutes.
   *Upload won't start?* Hold the **BOOT** button, tap **RST**, then release BOOT and try again.
   *No port shows up on Windows?* Many boards use a Silicon Labs CP210x USB chip, which Windows doesn't
   set up by itself: install the **CP210x Universal Windows Driver** from silabs.com, then plug the board in again.
   (Boards with a CH340 chip need the CH340 driver instead.)
5. Optional: click **Serial Monitor** (🔌) to watch what it's doing.

Command line instead: `pio run -e esp32-s3 -t upload` then `pio device monitor`.

## First start

1. On your phone, join the Wi-Fi network **`LuminAqua-Setup`** (password **`luminaqua`**). The setup page opens by
   itself; if not, go to **<http://192.168.4.1/setup>**.
2. Pick your Wi-Fi network, enter its password, choose your **time zone**, and tap **Save and restart**.
3. Rejoin your normal Wi-Fi and open **<http://luminaqua.local>** (or the IP address shown on the serial monitor or
   in your router). Tap **+ Add light**, the same as on the Pi.

You can change Wi-Fi or time zone any time at **http://luminaqua.local/setup**. If your Wi-Fi is gone for 3 minutes,
the `LuminAqua-Setup` network comes back so you can always reach it.

**No Wi-Fi at the tank?** Skip step 2: stay on `LuminAqua-Setup`, tap **Set clock from this device** on the setup
page, then open <http://192.168.4.1>. Fit a DS3231 so the clock survives power cuts.

## The DS3231 clock module (optional)

With Wi-Fi and internet, LuminAqua sets its clock from the internet on every start, so you don't need one. A DS3231
helps when the power comes back but the internet doesn't (routers often take a few minutes): with it, the
schedules run right away instead of waiting for internet time. LuminAqua copies internet time into it whenever it
gets it, so it stays accurate.

| DS3231 pin | ESP32-S3 board | Classic ESP32 board |
|---|---|---|
| VCC | 3V3 | 3V3 |
| GND | GND | GND |
| SDA | GPIO 8 | GPIO 21 |
| SCL | GPIO 9 | GPIO 22 |

Different pins? Change `RTC_SDA` / `RTC_SCL` in `platformio.ini`. The serial monitor says whether it found the module.

> [!WARNING]
> The common blue "DS3231 AT24C32" module (ZS-042) has a little circuit that tries to **charge** the coin cell.
> That's meant for rechargeable LIR2032 cells; it's unsafe for an ordinary CR2032 when the module is powered from
> 5 V. Power it from **3V3 as above** (then no real charging current flows), or use a LIR2032, or remove the
> charging resistor/diode.

## After a power cut

On start, LuminAqua sets its clock (DS3231 → internet), reconnects to each light by itself, sends lights on a smooth
curve today's current level and their off-time again, and sends the others the correct time (their daily timer or
8-step schedule runs on the light's own clock). Nothing to do by hand.

## Good to know

- **Range:** put the ESP32 near the tanks with a clear path to the lights; water, metal stands and walls block
  Bluetooth. The page shows each light's signal strength.
- **One phone at a time:** like the Pi version, a light connected to the official app is invisible to LuminAqua
  until the app lets go. LuminAqua lets go of a light 45 s after using it, so the app works too.
- **No password on the page**, the same as the Pi version — anyone on your Wi-Fi can open it.
- The page is the one in `../luminaqua/static`; the build embeds it, so both versions always show the same page.
