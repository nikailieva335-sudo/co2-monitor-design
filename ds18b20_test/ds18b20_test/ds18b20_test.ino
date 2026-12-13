/*
 * DS18B20 sensor test
 * Board: Arduino Nano 33 BLE Sense Rev2 (3.3 V logic)
 *
 * Wiring:
 *   DS18B20 red    (VDD) -> 3V3
 *   DS18B20 black  (GND) -> GND
 *   DS18B20 yellow (DQ)  -> D2, with 4.7 kOhm pull-up from D2 to 3V3
 *
 * Libraries (Library Manager): OneWire, DallasTemperature
 * Serial Monitor: 115200 baud
 *
 * Expected: "Devices found: 1", then room temperature (~20-25 C) once per
 * second. Pinching the probe tip should raise the reading within seconds.
 *   -127.00 -> sensor not detected (check DQ wire, pull-up, wire colors)
 *     85.00 -> power-on default value (check VDD wire / contact)
 */

#include <OneWire.h>
#include <DallasTemperature.h>

#define ONE_WIRE_PIN   2
#define RESOLUTION_BITS 12      // 0.0625 C steps, ~750 ms per conversion
#define SAMPLE_PERIOD_MS 1000

OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature ds(&oneWire);
DeviceAddress addr;
bool found = false;

void printAddress(const DeviceAddress a) {
  for (uint8_t i = 0; i < 8; i++) {
    if (a[i] < 0x10) Serial.print('0');
    Serial.print(a[i], HEX);
  }
}

void setup() {
  Serial.begin(115200);
  // Wait up to 5 s for the Serial Monitor so the startup messages are visible
  unsigned long start = millis();
  while (!Serial && millis() - start < 5000) {}

  ds.begin();
  uint8_t count = ds.getDeviceCount();
  Serial.print("Devices found: ");
  Serial.println(count);

  if (count > 0 && ds.getAddress(addr, 0)) {
    found = true;
    ds.setResolution(addr, RESOLUTION_BITS);
    Serial.print("Sensor address: ");
    printAddress(addr);
    Serial.println();
    Serial.print("Resolution: ");
    Serial.print(ds.getResolution(addr));
    Serial.println(" bits");
  } else {
    Serial.println("No DS18B20 detected - check wiring and 4.7k pull-up.");
  }

  Serial.println("time_ms,temp_c");
}

void loop() {
  ds.requestTemperatures();
  float t = found ? ds.getTempC(addr) : ds.getTempCByIndex(0);

  Serial.print(millis());
  Serial.print(',');
  if (t == DEVICE_DISCONNECTED_C) {
    Serial.println("DISCONNECTED");
  } else {
    Serial.println(t, 2);
  }

  delay(SAMPLE_PERIOD_MS);
}
