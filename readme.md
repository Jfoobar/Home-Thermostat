# Home Thermostat — ESP32 Furnace Controller

ESP32-based smart furnace thermostat built with PlatformIO and the Arduino framework (`pioarduino/platform-espressif32`). Supports both physical hardware (SHT31 I2C sensor + 24V AC furnace relay) and Wokwi simulation (DHT22), with MQTT remote control/telemetry, NVS target persistence, and hardware failsafes.

## Features

- **Thermostat Control:** `±0.5°F` hysteresis around the target setpoint (`45.0°F–80.0°F` allowed range).
- **Anti-Short-Cycle Protection:** Enforces a minimum switching interval (`5 minutes` in hardware mode, `10 seconds` in Wokwi simulation mode).
- **NVS Persistence:** Saves and restores the target temperature across reboots using ESP32 `Preferences` (namespace `"furnace"`, key `"target_f"`, defaulting to `60.0°F`), writing to flash only when the setpoint changes by `>= 0.05°F`.
- **Sensor & Watchdog Failsafes:**
  - Forces heat `OFF` if the sensor disconnects or reads outside `35.0°F–105.0°F` (`NaN` check included).
  - 15-second hardware task watchdog (`esp_task_wdt`) with 3-second Wi-Fi/MQTT socket timeouts.
  - Offline boot fallback: continues running local thermostat control if Wi-Fi is unavailable after 10 seconds.

## MQTT Topics

| Topic | Direction | Payload | Notes |
| --- | --- | --- | --- |
| `rhome6612/furnace/temp_f` | Publish | Float string (e.g. `68.5`) | Published every 5 seconds. |
| `rhome6612/furnace/heat_state` | Publish (retained) | `"ON"` or `"OFF"` | Published on relay state change and MQTT connect. |
| `rhome6612/furnace/set_target` | Subscribe | Float string (`45.0`–`80.0`) | Updates target temperature and persists to NVS. |

## Project Configuration

### Hardware vs. Wokwi Simulation Toggle

In `src/main.cpp`, set `USE_WOKWI_DHT22` before building:

- `#define USE_WOKWI_DHT22 true` — Uses `DHT22` on `GPIO 4`, active-HIGH relay (`RELAY_ACTIVE_LOW = false`), and `10s` `MIN_SWITCH_MS`.
- `#define USE_WOKWI_DHT22 false` — Uses `SHT31` over I2C (`GPIO 21` SDA / `GPIO 22` SCL at `0x44`), active-LOW relay (`RELAY_ACTIVE_LOW = true`), and `5m` `MIN_SWITCH_MS`.

### Credentials (`include/secrets.h`)

`src/main.cpp` includes `include/secrets.h`, which should define:

```cpp
#define WIFI_SSID     "your-ssid"
#define WIFI_PASSWORD "your-password"
#define MQTT_SERVER   "your-broker-host-or-ip"
#define MQTT_PORT     1883
#define MQTT_USER     "" // Leave empty if anonymous
#define MQTT_PASSWORD ""
```

> **Note:** Keep `include/secrets.h` out of version control so credentials are not committed.

## Building, Flashing & Simulation

- **Build firmware:**
  ```bash
  pio run
  ```
- **Flash and monitor (`115200` baud):**
  ```bash
  pio run -t upload -t monitor
  ```
- **Wokwi Simulation:** Build with `USE_WOKWI_DHT22 true`, then start the simulator in VS Code (`wokwi.toml` loads `.pio/build/esp32dev/firmware.bin` with `diagram.json`).

## Hardware Wiring & Assembly

Wiring diagram and connection reference for the ESP32 furnace controller, integrating the LM2596HV AC/DC buck converter, 5V optocoupler relay (set to `LOW` trigger), SHT31 sensor, and parallel Honeywell X2P backup.

> **Warning:** Turn off power to your Rheem furnace using the side toggle switch or circuit breaker before touching any transformer or control board wires. Before connecting your ESP32, verify with a multimeter on your workbench that the LM2596HV output is dialed down to `5.0V–5.1V DC`.

### System Wiring Diagram

```text
[ RHEEM FURNACE ]                        [ LM2596HV BUCK ]                [ ESP32 DEVKIT ]
 24V AC Transformer                       (Tuned to 5.05V DC)
  ┌──────────────┐                        ┌────────────────┐              ┌────────────────┐
  │ R (Red)   ───┼──(24V AC)─────────────►│ AC IN          │              │                │
  │ C (Tan)   ───┼──(24V AC)─────────────►│ AC IN          │              │                │
  └──────────────┘                        │                │              │                │
                                          │          OUT+ ─┼──(+5V DC)───►│ 5V / VIN       │
                                          │                │      │       │                │
                                          │          OUT- ─┼──(GND)──────►│ GND            │
                                          └────────────────┘      │   │   │                │
                                                                  │   │   │  3.3V ────┐    │
                                                                  │   │   │  GND  ───┐│    │
[ HONEYWELL X2P ]                        [ 5V 1-CH RELAY ]        │   │   │  GPIO 21 ┼┼─┐  │
 (Wall Backup @ 55°F)                     (Jumper on LOW)         │   │   │  GPIO 22 ┼┼─┼─┐│
  ┌──────────────┐                        ┌────────────────┐      │   │   │  GPIO 26 ┼┼─┼─┼┼─┐
  │ R ───────────┼──┐                     │ DC+ (VCC) ◄────┼──────┘   │   └──────────┼┼─┼─┼┼─┘
  │ W ───────────┼──┼─┐                   │ DC- (GND) ◄────┼──────────┘              ││ │ ││
  └──────────────┘  │ │                   │ IN        ◄────┼─────────────────────────┼┼─┼─┼┘
                    │ │                   │                │                         ││ │ │
[ FURNACE BOARD ]   │ │                   │  COM ──────────┼──┐                      ││ │ │
 Red Terminal Strip │ │                   │  NO  ──────────┼──┼─┐                    ││ │ │
  ┌──────────────┐  │ │                   │  NC (Unused)   │  │ │                    ││ │ │
  │ R ◄──────────┼──┴─┼───────────────────┼────────────────┼──┘ │  [ SHT31 SENSOR ]  ││ │ │
  │ W ◄──────────┼────┴───────────────────┼────────────────┼────┘    ┌───────────┐   ││ │ │
  └──────────────┘                        └────────────────┘         │ VIN  ◄────┼───┼┘ │ │
                                                                     │ GND  ◄────┼───┘  │ │
                                                                     │ SDA  ◄────┼──────┘ │
                                                                     │ SCL  ◄────┼────────┘
                                                                     └───────────┘
```

### Pin-by-Pin Connection Checklist

| From Component & Pin | To Component & Pin | Notes |
| --- | --- | --- |
| Furnace Transformer `R` (Red screw) | LM2596HV `AC IN` | 24V AC input (non-polarized). |
| Furnace Transformer `C` (Tan screw) | LM2596HV `AC IN` | 24V AC common input. |
| LM2596HV `OUT+` | ESP32 `5V` (or `VIN`) & Relay `DC+` | Must read `5.0V–5.1V DC` before connecting! |
| LM2596HV `OUT-` | ESP32 `GND` & Relay `DC-` | Common DC ground. |
| ESP32 `GPIO 26` | Relay `IN` | Ensure relay jumper is set to `LOW`. |
| Relay `COM` | Furnace Board `R` | Wired in parallel with Honeywell `R` wire. |
| Relay `NO` (Normally Open) | Furnace Board `W` | Wired in parallel with Honeywell `W` wire. |
| ESP32 `3.3V` | SHT31 `VIN` | Keep SHT31 I2C wires under ~2–3 feet. |
| ESP32 `GND` | SHT31 `GND` | Sensor ground. |
| ESP32 `GPIO 21` | SHT31 `SDA` | I2C Data line. |
| ESP32 `GPIO 22` | SHT31 `SCL` | I2C Clock line. |

### Final Assembly & Safety Tips

- **Enclosure:** Place the LM2596HV, ESP32, and relay inside a small plastic project box (or mount them on plastic standoffs) inside the lower blower compartment so no solder joints on the underside of the boards can short against the metal furnace cabinet.
- **Honeywell Failsafe:** Leave your Honeywell X2P turned ON in Heat mode with a permanent hold at `55°F`—it won't interfere with your ESP32 running at `60°F`, and will automatically take over if your ESP32 ever loses power or goes offline.
