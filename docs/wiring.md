# Hardware and wiring

## Bill of materials

| # | Part | Notes | Approx. cost (PKR) |
|---|---|---|---|
| 1 | Arduino Nano / Uno (ATmega328P, 5 V, 16 MHz) | edge-processing node | 1,800 |
| 2 | ESP32 DevKit (ESP32-WROOM-32) | Wi-Fi gateway | 1,600 |
| 3 | Analog pulse sensor (PulseSensor-compatible) | finger / ear clip, output centred on Vcc/2 | 700 |
| 4 | u-blox NEO-6M GPS module (GY-NEO6MV2) with patch antenna | 9600 baud NMEA, has 3.3 V regulator | 1,500 |
| 5 | Resistors 1 kΩ and 2 kΩ | 5 V → 3.3 V divider for the UART link | 10 |
| 6 | 5 V USB power bank (≥ 5000 mAh) + USB cables | powers both boards | 1,500 |
| 7 | Breadboard / perfboard, jumper wires, enclosure | | 600 |

## Connections

| From | Pin | To | Pin | Notes |
|---|---|---|---|---|
| Pulse sensor | S (signal) | ATmega328P | A0 | analog input, sampled at 500 Hz |
| Pulse sensor | + | ATmega328P | 5V | |
| Pulse sensor | − | ATmega328P | GND | |
| NEO-6M | TX | ATmega328P | D0 (RX) | 9600 baud; **unplug while uploading a sketch** |
| NEO-6M | VCC | ATmega328P | 5V | module regulator → 3.3 V |
| NEO-6M | GND | ATmega328P | GND | |
| ATmega328P | D1 (TX) | 1 kΩ → node → 2 kΩ → GND | | divider output ≈ 3.3 V |
| divider node | | ESP32 | GPIO16 (RX2) | ESP32 inputs are **not** 5 V tolerant |
| ATmega328P | GND | ESP32 | GND | common ground is mandatory |
| Power bank | USB | Arduino USB / ESP32 USB | | or 5 V → Arduino 5V and ESP32 VIN |

```
                 +5V ────────────────┬──────────────┬───────────────
                                     │              │
                              ┌──────┴─────┐  ┌─────┴──────┐
                              │ Pulse  +   │  │ NEO-6M VCC │
                              │ sensor  S ─┼─▶A0          TX ─┼──▶ D0 (RX)
                              │        −   │  │       GND  │
                              └──────┬─────┘  └─────┬──────┘
                                     │              │
                 GND ────────────────┴──────────────┴──────────┬────────────┐
                                                                │            │
        ATmega328P D1 (TX) ──[1 kΩ]──┬──▶ ESP32 GPIO16 (RX2)    │            │
                                     │                          │            │
                                   [2 kΩ]                       │            │
                                     │                          │            │
                                    GND ────────────────────────┘     ESP32 GND
```

## Why the UART is shared this way

The ATmega328P has a single hardware UART. Its **RX** line listens to the GPS and its **TX** line
talks to the ESP32; both run at 9600 baud (the NEO-6M default), so no `SoftwareSerial` is needed.
`SoftwareSerial` disables interrupts while it shifts bits, which would delay the 2 ms sampling
interrupt and add jitter to the inter-beat interval – exactly what the dual-processor design avoids.

## Indicators

* ATmega328P D13 LED – blinks on every detected heartbeat (useful to tune the sensor placement).
* ESP32 GPIO2 LED – on while Wi-Fi is connected, blinks off briefly after every upload.

## Placement tips

* Keep the pulse sensor still and shielded from ambient light (the green LED is sensitive to it).
  If beats are missed, adjust `THRESHOLD_RISE` / `THRESHOLD_FALL` in `atmega328p_node.ino` – the
  defaults (550 / 530 ADC counts) suit a signal centred on 512 with ≥ 100 counts amplitude.
* The GPS needs a clear view of the sky; the first fix can take 30 s – several minutes (cold start).
