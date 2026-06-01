# Aquarium ESP32

ESP-IDF firmware for an aquarium controller running on ESP32 hardware. The project manages water temperature, scheduled lighting and CO2, filter control, a small SSD1306 display, a local web control panel, and periodic remote logging.

## Current version

- Firmware version: `1.1.0`
- Version source: [version.txt](version.txt)

ESP-IDF reads the version from `version.txt` and embeds it into the application metadata. The firmware logs that version at boot and shows it in the web UI.

## Main features

- DS18B20 temperature reading for aquarium water and ambient temperature
- Automatic heater and fan control based on configurable temperature thresholds
- Daily schedules for light and CO2 control
- Peristaltic pump control with manual toggle and optional daily dosing schedule
- Water level monitoring through a digital level sensor input
- 96-hour blackout protocol (forces light and CO2 OFF, then restores schedule state)
- Manual light, heater, CO2, and filter control from the web page
- SSD1306 OLED display with time and temperature
- Wi-Fi startup and local HTTP server
- NTP-based time synchronization for schedule execution
- Periodic HTTP logging with configurable send interval and aquarium ID
- Runtime settings persisted in NVS

## Hardware pins

The board pin mapping is defined in [components/aquarium_board/include/aquarium_board_pins.h](components/aquarium_board/include/aquarium_board_pins.h).

### ESP32 target

- Fan PWM: GPIO 25
- Peristaltic pump control: GPIO 26
- Light control: GPIO 13
- Heater control: GPIO 12
- DS18B20 bus: GPIO 4
- I2C SDA: GPIO 21
- I2C SCL: GPIO 22
- CO2 control: GPIO 27
- Filter control: GPIO 14
- Water level sensor input: GPIO 33
- Button input (legacy alias, now mapped to sw_1): GPIO 16
- sw_1 button: GPIO 16
- sw_2 button: GPIO 17
- sw_3 button: GPIO 18
- sw_4 button: GPIO 19

### ESP32-C3 target

- Fan PWM: GPIO 3
- Light control: GPIO 0
- Heater control: GPIO 1
- DS18B20 bus: GPIO 5
- I2C SDA: GPIO 6
- I2C SCL: GPIO 7

## Web interface

The local web server is started after Wi-Fi gets an IP address. The root page exposes:

- Current water temperature
- Current ambient temperature
- Current water level sensor state (`HIGH` / `LOW`)
- Firmware version
- Manual toggle buttons for light, heater, CO2, and filter
- Manual toggle button for peristaltic pump
- Daily light schedule configuration
- Daily CO2 schedule configuration
- Pump mode (`manual` or `scheduled`) with ON time and dose duration in seconds
- Blackout protocol activation button (96 hours)
- Minimum and maximum temperature thresholds
- Sensor role assignment (which DS18B20 index is aquarium vs ambient)
- Log send interval in seconds
- Aquarium ID

The page is served by [main/web_server.c](main/web_server.c).

## Remote logging

The logging task is implemented in [main/aquarium_log.c](main/aquarium_log.c).

Current behavior:

- Starts after Wi-Fi connects
- Waits for valid NTP time before sending logs
- Sends JSON over HTTP POST
- Stores `log_interval` and `aquarium_id` in NVS
- Uses water temperature, ambient temperature, heater status, fan status, light status, CO2 status, and filter status
- Includes water level status (`water_level`, `water_level_normal`) in each payload

Current endpoint:

- `http://danielmaeda.x10.network/log.php`

If this endpoint changes, update `AQUARIUM_LOG_POST_URL` in [main/aquarium_log.c](main/aquarium_log.c).

## Runtime flow

Application startup is centered in [main/main.c](main/main.c).

At boot the firmware:

- Initializes the OLED display
- Logs the embedded project version
- Initializes aquarium logging state
- Starts Wi-Fi manager
- Registers an IP event handler
- Starts time synchronization with `pool.ntp.org`
- Restores or initializes persisted schedules from NVS
- Registers scheduler callbacks for light and CO2
- Starts DS18B20 management, display refresh, and temperature update tasks
- Initializes IO control and filter pause handling
- Restores and registers daily pump ON/OFF scheduler callbacks
- Starts user button polling with software debounce (10 ms sampling, 30 ms stable window)
- Starts the web server and remote log task after Wi-Fi connects

## Peristaltic pump control

Pump control is implemented on `AQUARIUM_GPIO_PUMP` (GPIO 26 on ESP32).
Current firmware default uses active-high pump output (`AQUARIUM_PUMP_ACTIVE_LEVEL=1`), so OFF is driven as GPIO LOW.

## Water level sensor

Water level monitoring is implemented on `AQUARIUM_GPIO_WATER_LEVEL` (GPIO 33 on ESP32).

### Wiring and logic

- Default firmware configuration enables the internal pull-up on GPIO 33.
- Default logic assumes `GPIO HIGH = low water level` and `GPIO LOW = normal/high water level`.
- If your float switch is wired with opposite polarity, change `AQUARIUM_WATER_LEVEL_LOW_GPIO_LEVEL` in [main/include/io_manager.h](main/include/io_manager.h).

### Runtime behavior

- The input is sampled in software and only accepted after 3 stable samples to filter switch chatter.
- When the level changes to `LOW`, firmware logs a warning and exposes the abnormal state in the web UI and remote log payload.
- When the level returns to `HIGH`, firmware logs that the level is back to normal.

### Wiring

Typical relay module wiring (recommended for 5V/12V pumps):

- ESP32 GPIO 26 -> relay input (`IN`)
- ESP32 GND -> relay GND
- External relay power -> relay VCC (according to relay board requirements)
- Pump power line routed through relay `COM`/`NO`

If your pump is a DC motor directly driven by a transistor or MOSFET instead of a relay, include:

- Flyback diode across the pump terminals
- Shared ground between ESP32 and driver stage
- Driver sized for pump startup current

### Control logic

- Manual mode: use the `Turn Pump ON/OFF` button in the web UI.
- Scheduled mode: set `Pump ON time` and `Pump duration (seconds)`.
- Schedules are persisted in NVS as `pump_on` and `pump_off` tasks.
- Pump schedule can be disabled by selecting `Manual only` mode.

### Safety behavior

- Continuous run protection is enabled in firmware.
- If pump stays ON for more than 300 seconds continuously, firmware forces it OFF.
- Web UI enforces dosing duration between 1 and 300 seconds.

### Example use

Daily fertilizer dosing at 09:00 for 20 seconds:

1. Open the local control page.
2. Set `Pump mode` to `Scheduled daily dose`.
3. Set `Pump ON time` to `09:00`.
4. Set `Pump duration` to `20`.
5. Click `Save Settings`.

## Build requirements

- ESP-IDF 5.5.x
- CMake 3.16 or newer
- An ESP32 toolchain configured through the ESP-IDF extension or `idf.py`

This repository currently builds against ESP-IDF 5.5.3.

## Build and flash

From the project root:

```bash
idf.py build
idf.py flash
idf.py monitor
```

To rebuild from a clean state:

```bash
idf.py fullclean
idf.py build
```

## Project structure

- [CMakeLists.txt](CMakeLists.txt): root ESP-IDF project definition
- [main/main.c](main/main.c): application startup and scheduler wiring
- [main/web_server.c](main/web_server.c): HTTP UI and settings handlers
- [main/aquarium_log.c](main/aquarium_log.c): periodic remote logging
- [main/io_manager.c](main/io_manager.c): actuator and GPIO control
- [components/aquarium_board](components/aquarium_board): board-specific pin definitions
- [components/esp_ds18b20](components/esp_ds18b20): DS18B20 integration
- [components/esp_temperature_control](components/esp_temperature_control): threshold logic
- [components/esp_timesync_scheduler](components/esp_timesync_scheduler): time sync and schedule handling
- [components/esp32_wifi_manager](components/esp32_wifi_manager): Wi-Fi configuration and connection management
- [components/ssd1306](components/ssd1306): OLED display driver

## Notes

- Settings changed through the web UI are persisted in NVS.
- Sensor role changes are applied at runtime and do not require a reboot.
- Light and CO2 schedules are only written with defaults when no stored schedule exists yet.
- Blackout protocol behavior:
  - Activation immediately turns light and CO2 OFF and blocks light/CO2 ON requests while active.
  - Blackout duration is 96 hours and is persisted in NVS (`blackout_end`), so it survives reboot.
  - When the blackout expires, firmware automatically reapplies current light/CO2 schedule state.
  - Triggering blackout again during an active blackout resets the 96-hour window from the new trigger time.
  - Manual toggles and socket commands can still turn light/CO2 OFF during blackout, but cannot turn them ON.
  - Activation requires synchronized wall-clock time; if time is not valid yet, activation is rejected.
- The current app image is close to the default partition limit. If more features are added, review the partition table or reduce image size.
