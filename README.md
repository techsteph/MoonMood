# MoonMood — LUA Enabled Sky-Accurate Lunar Phase & 4-Axis Wellness Display

A self-contained circular lunar clock and daily wellness tracker built on an **ESP32-C3 Super Mini** and a **1.28" GC9A01 240×240 IPS display**.

It renders a photorealistic lunar surface rotated in real time to match the Moon's exact orientation in your local sky (using parallactic angle and bright-limb geometry), shifts color automatically for **Blue Moons** and **Blood Moons** (total lunar eclipses), and frames the Moon with four segmented wellness arcs (**Mood**, **Energy**, **Sleep**, and **Stress**) controlled from any phone or browser at `http://moonmood.local/`.

---

## Key Features

- **Sky-Accurate Lunar Rendering:** Computes real-time lunar age (`29.53059`-day synodic cycle), illumination percentage, and whole-disc sky rotation (`χ - q`) for your exact latitude, longitude, and timezone.
- **Special Lunar Events:** Automatically shifts the lunar shader palette for **Blue Moons** (second full moon in a calendar month) and **Blood Moons** (total lunar eclipses).
- **4-Axis Daily Wellness Ring:** Tracks **Mood** (top-left), **Energy** (bottom-left), **Sleep** (top-right), and **Stress** (bottom-right) on a 1–5 scale, logging daily check-ins to `/mood_history.csv` on LittleFS.
- **Historical Seasonal & Lunar Recall:** Automatically surfaces check-ins from prior years that occurred within ±14 calendar days and ±1.5 lunar days so you can compare how you felt under similar seasonal and lunar conditions.
- **Zero-Recompile Lua 5.4 Engine (`NodeMCU`-Style):** Hardware drivers, SPI display rendering, mDNS (`moonmood.local`), and Wireless OTA (`ArduinoOTA`) run in C++, while all astronomical math, night dimming, and logging live in `/init.lua` on LittleFS—editable and hot-reloadable directly from the built-in browser IDE (`/ide`) without rebooting.
- **Turnkey Wi-Fi & Location Setup:** Boots into a captive Wi-Fi setup portal (`LunarMoon-Setup` at `192.168.4.1`) if unconfigured, and supports one-click location/timezone auto-detection from the web dashboard.

---

## Hardware & Wiring

| GC9A01 Pin | ESP32-C3 Super Mini Pin | Notes |
| :--- | :--- | :--- |
| **VCC** | `3.3V` | 3.3V power |
| **GND** | `GND` | Common ground |
| **SCL / SCK** | `GPIO 6` | Hardware SPI Clock |
| **SDA / MOSI** | `GPIO 7` | Hardware SPI Data |
| **DC** | `GPIO 3` | Data / Command |
| **CS** | `GPIO 5` | Chip Select (keeps `GPIO 8` free for onboard LED) |
| **RST** | `GPIO 4` | Display Reset |

*(Hold the onboard **BOOT** button on `GPIO 9` for 3 seconds at any time to clear saved Wi-Fi credentials and re-enter `LunarMoon-Setup` AP mode.)*

---

## Project Structure

```text
├── data/
│   ├── index.html       # Main lunar dashboard, 4-axis check-in & location settings
│   ├── ide.html         # Built-in browser code editor & live Lua 5.4 REPL
│   ├── setup.html       # Captive portal Wi-Fi provisioning page
│   └── init.lua         # Astronomical math, sky-tilt, night dimming & CSV logger
├── include/
│   └── moon_texture.h   # 240×240 8-bit grayscale lunar surface map (PROGMEM)
├── lib/
│   └── lua/             # Standard Lua 5.4.7 ANSI C core
├── src/
│   └── main.cpp         # C++ display engine, Lua VM bindings, web server & OTA
└── platformio.ini
```
## Gallery

| Front View | Side / Enclosure View | Live Web Dashboard |
| :---: | :---: | :---: |
| ![MoonMood Display Front](images/MoonMood1.jpg) | ![MoonMood Enclosure](images/MoonMood2.jpg) | ![MoonMood Web UI](images/MoonMoodWebUI.jpg) |
