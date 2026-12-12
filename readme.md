# Home Thermostat — ESP32 Furnace Controller

ESP32-based smart furnace thermostat built with PlatformIO and the Arduino framework (`pioarduino/platform-espressif32`). Supports both physical hardware (SHT31 I2C sensor + 24V AC furnace relay + dry-contact Honeywell X2P wall thermostat input) and Wokwi simulation (DHT22), with MQTT remote control/telemetry, NVS persistence, and hardware/software failsafes.

## Features

- **Thermostat Control:** `±0.5°F` hysteresis around the target setpoint (`45.0°F–80.0°F` allowed range).
- **3-Mode Honeywell X2P Integration (`GPIO 27`):** Reads the battery-powered Honeywell X2P as a pure dry-contact switch (`INPUT_PULLUP` + `GND`) with `150ms` software debounce, allowing MQTT-selectable modes:
  - `auto` *(Default)* — Regulates using the ESP32 SHT31 target **OR** turns heat ON whenever the Honeywell X2P calls for heat (software backup / manual wall boost).
  - `ignore` — Completely ignores the Honeywell X2P and regulates solely from the ESP32 SHT31 sensor & target.
  - `wall_only` — Ignores the ESP32 SHT31 sensor and strictly mirrors the Honeywell X2P wall thermostat.
- **Anti-Short-Cycle Protection:** Enforces a minimum switching interval (`5 minutes` in hardware mode, `10 seconds` in Wokwi simulation mode).
- **NVS Persistence:** Saves and restores both the target temperature (`"target_f"`, default `60.0°F`) and control mode (`"mode"`, default `"auto"`) across reboots using ESP32 `Preferences` (namespace `"furnace"`), writing to flash only on actual changes.
- **Sensor & Watchdog Failsafes:**
  - If the SHT31/DHT22 disconnects or reads outside `35.0°F–105.0°F` (`NaN` check included):
    - In `ignore` mode: immediately forces heat `OFF`.
    - In `auto` mode: disables ESP32 heat demand (shuts heat `OFF` immediately unless the Honeywell X2P backup is actively calling for heat).
    - In `wall_only` mode: continues operating normally using the Honeywell X2P dry-contact input.
  - 15-second hardware task watchdog (`esp_task_wdt`) with 3-second Wi-Fi/MQTT socket timeouts.
  - Offline boot fallback: continues running local thermostat control if Wi-Fi is unavailable after 10 seconds.

## MQTT Topics

| Topic | Direction | Payload | Notes |
| --- | --- | --- | --- |
| `rhome/furnace/temp_f` | Publish | Float string (e.g. `68.5`) | Published every 10 seconds when sensor reading is valid. |
| `rhome/furnace/heat_state` | Publish (retained) | `"ON"` or `"OFF"` | Published on relay state change and MQTT connect. |
| `rhome/furnace/target_f` | Publish (retained) | Float string (e.g. `60.0`) | Current target temperature; published on change and MQTT connect. |
| `rhome/furnace/set_target` | Subscribe | Float string (`45.0`–`80.0`) | Updates target temperature and persists to NVS. |
| `rhome/furnace/wall_stat` | Publish (retained) | `"ON"` or `"OFF"` | Debounced Honeywell X2P call state; published on change and MQTT connect. |
| `rhome/furnace/mode` | Publish (retained) | `"auto"`, `"ignore"`, `"wall_only"` | Active control mode; published on change and MQTT connect. |
| `rhome/furnace/set_mode` | Subscribe | `"auto"`, `"ignore"`, `"wall_only"` | Case-insensitive; updates mode and persists to NVS. |

## Project Configuration

### Hardware vs. Wokwi Simulation Toggle

In `src/main.cpp`, set `USE_WOKWI_DHT22` before building:

- `#define USE_WOKWI_DHT22 true` — Uses `DHT22` on `GPIO 4`, `RELAY_ACTIVE_LOW = false`, and `10s` `MIN_SWITCH_MS`.
- `#define USE_WOKWI_DHT22 false` — Uses `SHT31` over I2C (`GPIO 21` SDA / `GPIO 22` SCL at `0x44`) and `5m` `MIN_SWITCH_MS` (set `RELAY_ACTIVE_LOW = true` if using a physical relay with the trigger jumper on `LOW`).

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

Wiring diagram and connection reference for the ESP32 furnace controller, integrating the LM2596HV AC/DC buck converter, 5V 1-channel relay, SHT31 sensor, and the Honeywell X2P wired as a **dry-contact ESP32 input** (Series / ESP32-Gated Wiring).

### Wiring Trade-Off: Hardware Failsafe vs. Software Control

- **Parallel Wiring (Earlier Approach):** Honeywell X2P stays physically wired to the furnace `R`/`W` terminals. Even if the ESP32 crashes or loses power, the Honeywell guarantees the house never drops below `55°F`, but the ESP32 cannot ignore or override it.
- **Series / ESP32-Gated Wiring (Current Design):** Because the Honeywell X2P is battery-powered and its internal relay is a pure dry-contact switch, disconnecting hallway `R`/`W` from 24V AC lets the ESP32 read the wall thermostat directly on `GPIO 27` (`INPUT_PULLUP` + `GND`) with zero extra hardware. The ESP32's relay becomes the sole switch controlling the furnace, enabling `auto`, `ignore`, and `wall_only` modes—at the trade-off that if the ESP32 or buck converter loses power, the Honeywell cannot trigger the furnace on its own.

> **WARNING — DISCONNECT 24V AC FIRST:** Turn off power to your Rheem furnace using the side toggle switch or circuit breaker before touching any transformer or control board wires. You **must** completely disconnect both hallway thermostat wires (`R` and `W`) from the furnace's 24V AC terminals before connecting them to the ESP32. Touching 24V AC to an ESP32 GPIO pin will immediately destroy the microcontroller. Also verify with a multimeter on your workbench that the LM2596HV output is dialed down to `5.0V–5.1V DC` before connecting the ESP32.

### How to Wire the Honeywell X2P as a Dry-Contact Input

1. **Disconnect the hallway cable from the furnace:** Remove the red (`R`) and white (`W`) hallway thermostat wires completely from the furnace's `R` and `W` terminals.
2. **Connect the hallway wires to the ESP32:**
   - **Hallway Red Wire (`R`)** → ESP32 **`GND`**
   - **Hallway White Wire (`W`)** → ESP32 **`GPIO 27`** (`INPUT_PULLUP`)
3. **Connect the ESP32 Relay to the Furnace:**
   - **Relay `COM`** → Furnace **`R`**
   - **Relay `NO`** → Furnace **`W`**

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
[ HONEYWELL X2P ]                        [ 5V 1-CH RELAY ]        │   │   │  GND  ───┐│    │
 (Dry-Contact Only —                      (Sole Furnace Switch)   │   │   │  GPIO 21 ┼┼─┐  │
  DISCONNECTED from 24V!)                 ┌────────────────┐      │   │   │  GPIO 22 ┼┼─┼─┐│
  ┌──────────────┐                        │ DC+ (VCC) ◄────┼──────┘   │   │  GPIO 18 ┼┼─┼─┼┼─┐
  │ R (Red)   ───┼──(to ESP32 GND)        │ DC- (GND) ◄────┼──────────┘   │  GPIO 27 ┼┼─┼─┼┼─┼─┐
  │ W (White) ───┼──(to ESP32 GPIO 27)    │ IN        ◄────┼──────────────┼──────────┼┼─┼─┼┘ │
  └──────────────┘                        │                │              └──────────┼┼─┼─┼──┘
                                          │  COM ──────────┼──┐                      ││ │ │
[ FURNACE BOARD ]                         │  NO  ──────────┼──┼─┐                    ││ │ │
 Red Terminal Strip                       │  NC (Unused)   │  │ │                    ││ │ │
  ┌──────────────┐                        └────────────────┘  │ │  [ SHT31 SENSOR ]  ││ │ │
  │ R ◄──────────┼────────────────────────────────────────────┘ │    ┌───────────┐   ││ │ │
  │ W ◄──────────┼──────────────────────────────────────────────┘    │ VIN  ◄────┼───┼┘ │ │
  └──────────────┘                                                   │ GND  ◄────┼───┘  │ │
                                                                     │ SDA  ◄────┼──────┘ │
                                                                     │ SCL  ◄────┼────────┘
                                                                     └───────────┘
  Hallway Dry-Contact Wiring (NO 24V AC!):
    Honeywell R (Red)   ──► ESP32 GND
    Honeywell W (White) ──► ESP32 GPIO 27 (INPUT_PULLUP)
```

### Pin-by-Pin Connection Checklist

| From Component & Pin | To Component & Pin | Notes |
| --- | --- | --- |
| Furnace Transformer `R` (Red screw) | LM2596HV `AC IN` | 24V AC input (non-polarized). |
| Furnace Transformer `C` (Tan screw) | LM2596HV `AC IN` | 24V AC common input. |
| LM2596HV `OUT+` | ESP32 `5V` (or `VIN`) & Relay `DC+` | Must read `5.0V–5.1V DC` before connecting! |
| LM2596HV `OUT-` | ESP32 `GND` & Relay `DC-` | Common DC ground. |
| Hallway Honeywell `R` (Red wire) | ESP32 `GND` | **Disconnected from 24V AC furnace `R`!** |
| Hallway Honeywell `W` (White wire) | ESP32 `GPIO 27` | **Disconnected from furnace `W`!** Uses `INPUT_PULLUP` (`LOW` = calling). |
| ESP32 `GPIO 18` | Relay `IN` | Match `RELAY_ACTIVE_LOW` in `src/main.cpp` to your relay jumper (`HIGH`/`LOW`). |
| Relay `COM` | Furnace Board `R` | Sole switch controlling furnace 24V AC `R`. |
| Relay `NO` (Normally Open) | Furnace Board `W` | Sole switch controlling furnace heat call `W`. |
| ESP32 `3.3V` | SHT31 `VIN` | Keep SHT31 I2C wires under ~2–3 feet. |
| ESP32 `GND` | SHT31 `GND` | Sensor ground. |
| ESP32 `GPIO 21` | SHT31 `SDA` | I2C Data line. |
| ESP32 `GPIO 22` | SHT31 `SCL` | I2C Clock line. |

### Final Assembly & Safety Tips

- **Enclosure:** Place the LM2596HV, ESP32, and relay inside a small plastic project box (or mount them on plastic standoffs) inside the lower blower compartment so no solder joints on the underside of the boards can short against the metal furnace cabinet.
- **Honeywell X2P Modes:** Leave your Honeywell X2P turned ON in Heat mode (e.g., at `55°F` for backup/boost). In `auto` mode, it provides a software `55°F` backup or quick manual boost from the hallway; switch to `ignore` over MQTT if you want to block accidental wall adjustments, or `wall_only` to mirror the wall thermostat directly.
