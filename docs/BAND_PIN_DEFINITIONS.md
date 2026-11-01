# Band Pin Definitions

| Pin | Usage |
| --- | --- |
| 0 | BNO055 INT |
| 1 | GY-MAX30102 INT |
| 2 | LED1 |
| 3 | LED2 |
| 4 | Buzzer |
| 5 | Push button 1 |
| 6 | Push button 2 |
| 7 | Push button 0 |
| 8 | SDA |
| 9 | SCL |
| 10 | BNO055 RST |
| 20 | (RESERVED) RX |
| 21 | (RESERVED) TX |

## Board: ESP32-C3 Super Mini

The pin map above is for the **ESP32-C3 Super Mini** (ESP32-C3FN4, 4 MB flash, native USB).

Board-specific notes:

- **GPIO8 (SDA)** is also the onboard blue LED (active-low) and a strapping pin. The board's I2C pull-up keeps it high at boot, so the bus works, but the LED flickers with I2C traffic. This is accepted for the prototype; no board modification is planned.
- **GPIO9 (SCL)** is also the BOOT button and a strapping pin. The board's I2C pull-up keeps it high at boot. Do not press BOOT during normal operation — it shorts SCL to GND. Use RESET (EN) to reboot.
- **GPIO2 (LED1)** is a strapping pin. The working hardware drives LED1 **active-high** (GPIO → resistor → LED → GND). Keep the pin high at boot if possible; the working Arduino demo boots reliably with this wiring.
- **GPIO1 (MAX30102 INT)** is open-drain/active-low. Add a 10 kΩ pull-up to 3V3; the driver enables the internal pull-up as a fallback. The firmware registers a falling-edge IRQ (`GPIO_INTR_NEGEDGE`); `PPG_RDY` is the wake source at ~25 Hz.
- **GPIO0 (BNO055 INT)** is push-pull/active-high by default. No board pull-up needed. The firmware registers a rising-edge IRQ (`GPIO_INTR_POSEDGE`). On this module (SW 3.8) the source is any-motion; IMU data is still read on a 25 Hz fallback because any-motion is not per-sample.
- **GPIO10 (BNO055 RST)** has a short low glitch at power-up. Add a pull-up.
- **GPIO4 (buzzer)** is a passive piezo on the working hardware; the firmware drives it with a 2.7 kHz LEDC tone (`kBuzzerPassive=true`).
- **GPIO4–7** are the C3 JTAG pins; using them as GPIO disables built-in JTAG. The Super Mini uses native USB Serial/JTAG on GPIO18/19, so this is normally fine.
- **GPIO20/21** are UART0. They are reserved here for logs/programming; the primary console is USB Serial/JTAG.
- **I2C devices:** BNO055 (`0x28`/`0x29`), MAX30102 (`0x57`), and SSD1306 OLED (`0x3C`/`0x3D`).
- **Power:** the prototype runs from a USB power bank (5 V). There is no fuel gauge, so the protocol `battery` field is optional (basic battery abstraction; default = unknown). Test the bank for low-current auto-off.

See `BAND_ISR_ARCHITECTURE.md` for the interrupt/event design and the full pin caveats.
