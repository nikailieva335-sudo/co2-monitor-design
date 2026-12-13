## CO2 Monitor PCB Design
## Author: Nika Ilieva

A wearable transcutaneous CO₂ monitor built around a Sensirion **SCD41** CO₂ sensor and a Nordic **nRF52833**. A small heater (FIT0845) warms the sensing area. An **MCP9808** temperature sensor watches the heater and cuts it off at 45 °C for safety.

---

## Firmware (`src/main.c`)

The firmware runs on Zephyr (nRF Connect SDK v3.3.0) on the **nRF52833 DK**. It runs two independent threads:

| Thread | Priority | Period | Job |
|---|---|---|---|
| `safety_thread` | 1 (higher) | 250 ms | Reads the MCP9808, controls the heater and enforces the safety limits |
| `main` | 5 (lower) | 5 s | Reads the SCD41 and logs CO₂, temperature and humidity |

They run separately, so a slow or failing CO₂ sensor never delays the heater safety checks.

### Heater control and safety (`safety_thread`)

Every 250 ms the thread:

1. **Reads the MCP9808** and checks the value makes sense.
2. **Updates the safety state**:

   | State | Entered when | Heater | Leaves when |
   |---|---|---|---|
   | `NORMAL` | Startup, or recovered | On/off control | A limit or fault is hit |
   | `OVERTEMP` | Temperature ≥ **45 °C** | **OFF** | Temperature < **42 °C** (resumes automatically) |
   | `FAULT` | Read fails, value out of range (−20 to 100 °C), or a jump of more than 2 °C in 250 ms | **OFF** | 4 good readings in a row (resumes automatically) |

3. **Controls the heater** (only in `NORMAL`): ON below 39 °C, OFF above 40 °C. When ON, the PWM duty is capped at **50%** so the 5 W heater never runs at full power. The PWM runs at 100 Hz.
4. **Prints a status line** once a second.
5. **Feeds the watchdog.**

**Failsafes:**
- If the MCP9808 or the heater PWM isn't found at boot, the heater stays **off permanently**.
- A **hardware watchdog** (2 s timeout) resets the chip if the safety thread hangs. It also resets the chip if the PWM output can't be set. After a reset, P0.20 floats and the gate pull-down switches the heater off.
- The watchdog pauses while a debugger has the chip halted, so breakpoints don't cause resets.


### CO₂ measurement (`main`)

Every 5 seconds the main loop:
- reads CO₂ (ppm), temperature (°C) and relative humidity (%) from the SCD41
- converts CO₂ to a partial pressure in mmHg, assuming standard atmospheric pressure (760 mmHg): `pCO₂ = ppm / 10⁶ × 760`
- logs a warning if the SCD41's own temperature goes above 45 °C. This is informational only; the MCP9808 provides the heater cut-off.

`co2_data.py` records the `CO2:` lines to a CSV.

### Configuration files

- **`boards/nrf52833dk_nrf52833.overlay`** sets up:
  - the I2C1 pins (P0.26/P0.27) and both sensor nodes
  - the heater PWM (`pwm1` on P0.20, 100 Hz, high-drive)
  - the watchdog
  - disables the Arduino SPI bus (`spi3`), which uses P0.20 as chip-select by default
- **`prj.conf`** enables I2C, logging and the UART console. It also enables the sensor drivers (SCD4X, JC42), PWM and the watchdog, and sets the main thread priority.

### Building and flashing

From an nRF Connect SDK v3.3.0 environment:

```sh
west build -p always -b nrf52833dk/nrf52833 .
west flash
```

Then open a serial terminal on the DK's USB port at 115200 baud.
