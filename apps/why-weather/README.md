# Weather station

Temperature, humidity, air pressure and an air quality estimate from the BME680 sensor on the WHY2025 badge,
with graphs.

- **Dashboard**: four tiles with the current value, a short description (dew point, comfort, pressure trend,
  air quality) and a graph of the last hour. Arrow keys choose a tile, Enter opens it.
- **Graph**: the last 10 minutes, hour or 24 hours (symbol keys), with low, high and average.
  Left/right goes to the next sensor.
- **Calibrate** (diamond key): the badge warms the sensor, so it reads too high. Set an offset against a
  thermometer; humidity is corrected with it.
- **Theme** (cloud key): the same themes as the other apps.

One measurement every 5 s; the history (5 s samples for an hour, minute averages for 24 hours) lives in PSRAM
while the app runs. The air quality is the usual hobby estimate: 75% gas resistance against a baseline taken
during the first 5 minutes, 25% humidity against 40%. It shows a change in volatile compounds, not an absolute
measurement.

The launcher shows the same four values in its status bar (`tanmatsu-launcher/main/env_sensor.c`). Both share
NVS namespace `weather`: `theme`, `toffset` (tenths of a degree), `gasbase` (ohm).

Hardware: BME680 at I2C address 0x76 on the BSP's bus (GPIO18/20), driver in `main/bme680.c` (forced mode,
the datasheet's floating point formulas, heater 320 °C for 150 ms).

Build: `./build.sh why2025` → `build/why2025/application.bin`.
