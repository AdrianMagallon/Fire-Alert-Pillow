# Fire Alert Pillow

A two-part alert system that wakes Deaf and hard-of-hearing people when a smoke alarm goes off. A battery-powered **listener** near the smoke alarm hears the alarm's beep pattern. It then sends an ESP-NOW message to a **bedside** unit, which shakes the bed and flashes LEDs until the user taps it 5 times.

Built for ENGR 11 at Chabot College.

> ⚠️ This is an experimental student project meant as an *extra* alert. It is **not** a certified safety device and does not replace a real smoke alarm or a listed bed-shaker system.

---

## Why

Regular smoke alarms depend on sound. If you can't hear the alarm, especially while you're asleep, it doesn't do its job. This project works with the alarm you already have: it listens for it and turns it into something you can feel and see.

## How it works

```
 Smoke alarm: beep-beep-beep
        │
        ▼
 ┌───────────────────────────────┐   ESP-NOW (long-range)   ┌────────────────────────────┐
 │  LISTENER  (battery)          │ ───────────────────────▶ │  BEDSIDE  (USB-C power)    │
 │  XIAO ESP32S3 Sense           │   ALERT / HEARTBEAT      │  XIAO ESP32C3              │
 │  deep sleep until KY-037 trips│                          │  2 vibration motors        │
 │  onboard mic checks for 3 kHz │                          │  2 LEDs + touch sensor     │
 │  beeps before sending         │                          │                            │
 └───────────────────────────────┘                          └────────────────────────────┘
```

### Listener (ESP32-S3)

The listener spends almost all of its time in **deep sleep**. Each time it wakes, it does one job and goes back to sleep. Two things can wake it:

- **KY-037 sound sensor** (ext0 wake on D1): any loud sound wakes the board.
- **Timer** every **10 minutes**: the board sends a heartbeat so the bedside unit knows the listener is still alive and in range.

After a sound wake, the S3 turns on its onboard PDM mic and listens for up to **5 seconds** to decide whether the sound is really a smoke alarm:

1. The audio is sampled at 16 kHz and processed in 16 ms frames.
2. For each frame, a **Goertzel filter** measures how much of the energy is in the **~2.9–3.6 kHz** band, where smoke alarms usually beep. Goertzel is a much cheaper way than a full FFT to check a few specific frequencies.
3. A frame counts as an "alarm tone" when it's loud enough (`MIN_LEVEL`) **and** enough of its energy is in that band (`TONE_SCORE`). A pure alarm tone scores close to 1.0; speech or noise scores around 0.1.
4. A beep only counts if the tone lasts at least 150 ms. It has to be followed by at least 150 ms of quiet before the next beep can count.
5. It needs **3 separate beeps** to trigger. A single long tone, like a kettle whistle, only counts once, so it won't set off an alert.

If the listener hears the alarm, it turns on the radio and sends an `ALERT`, retrying up to 15 times. Each send waits for the ESP-NOW delivery acknowledgment. The radio stays off the rest of the time to save battery.

### Bedside (ESP32-C3)

The bedside unit is always on, listening for messages, and is in one of three states:

| State | What it looks like |
|---|---|
| **NORMAL** | Soft LED fades every 5 seconds |
| **ALARM** | Motors 4 s on / 1 s off; the two LEDs alternate quickly while the motors run |
| **LOST** | Double LED blinks every 2 s. This means no message from the listener for 3 missed heartbeats (~30 min). |

**ALARM** always takes priority. To stop it, **tap the touch sensor 5 times**. If more than 3 seconds pass between taps, the count starts over, and holding a finger on the pad counts as one tap, so it's hard to turn off by accident. The main loop never uses long `delay()` calls, so it can't miss a tap or a new alert.

### Radio link

- **ESP-NOW** in **Long Range (LR) mode** on channel 1, at max TX power (21 dBm). Both boards must use LR mode or they can't hear each other.
- The listener sends directly to the bedside unit's MAC address (unicast), so it gets a delivery acknowledgment back. That acknowledgment shows the radio received the packet. It doesn't prove the motors actually turned on.
- Packets are 9 bytes: a magic number (so the bedside ignores other ESP-NOW devices), the message type (`ALERT` or `HEARTBEAT`), and a sequence counter. The counter is stored in RTC memory so it survives deep sleep.

---

## Hardware

### Listener unit
| Part | Notes |
|---|---|
| Seeed XIAO ESP32S3 **Sense** | The Sense expansion board has to be attached, since that's where the mic is |
| KY-037 sound sensor module | Digital output wakes the S3 from deep sleep |
| Battery | <!-- TODO: battery type/capacity + how it's connected --> |
| 3D-printed enclosure | Compact; can be mounted on the ceiling |

### Bedside unit
| Part | Notes |
|---|---|
| Seeed XIAO ESP32C3 | Powered by USB-C |
| 2× vibration motors (3–6 V) | Bed shaker |
| MT3608 boost converter | Raises 5 V from USB to 6 V for the motors |
| IRLZ44N logic-level MOSFET ×2 | One low-side switch per motor |
| 1N5819 Schottky diode ×2 | Flyback diode across each motor |
| 100 Ω resistor ×2 | Gate resistors |
| 10 kΩ resistor ×2 | Gate pulldowns |
| 470 µF electrolytic capacitor | Bulk cap on the 6 V motor rail |
| 0.1 µF ceramic capacitor ×2 | Optional, across each motor for noise |
| 2× LED modules | Run at 3.3 V; brightness set with PWM |
| Touch sensor module | Runs at 3.3 V; active HIGH |
| 3D-printed enclosure | |

---

## Wiring

### Listener (XIAO ESP32S3 Sense)
| Pin | Connected to |
|---|---|
| D1 | KY-037 digital out (idles HIGH, goes LOW on sound) |
| 3V3 | KY-037 VCC |
| GND | KY-037 GND |

That's the only external signal wire. The code also uses a few pins that are wired **inside** the board, so you don't connect anything to them:

- **GPIO41 / GPIO42**: Sense board's PDM mic (data/clock)
- **GPIO21**: onboard orange status LED (active LOW)
- D1 is GPIO2 on the XIAO S3. The code uses that number for the deep-sleep wake setup, which needs an RTC-capable pin.

### Bedside (XIAO ESP32C3)
| Pin | Connected to |
|---|---|
| D10 | Motor 1 driver |
| D4 | Motor 2 driver |
| D1 | LED 1 |
| D2 | Touch sensor |
| D3 | LED 2 |
| 3V3 | LED modules + touch sensor power |
| 5V | MT3608 input → 6 V motor supply |

The LEDs sit on the edge of the board facing out, with the touch sensor between them.

### Motor drivers

The ESP32 pins can't drive the motors directly. They only put out a few milliamps at 3.3 V, and the motors run at 6 V and pull a lot more current, especially at startup or if they get jammed against a mattress. So each motor gets its own low-side MOSFET switch:

```
 6V (MT3608 out) ──┬──────────────┐
                   │              │
                (Motor)     1N5819 (stripe → 6V)
                   │              │
                   ├──────────────┘
                   │
                 Drain
 D10 ──100Ω── Gate   IRLZ44N
         │       Source
       10kΩ        │
         │         │
 GND ────┴─────────┴──── GND
```

- **Motor +** → 6 V rail, **Motor −** → MOSFET drain (middle leg)
- **Source** (right leg) → GND
- **D10** (motor 1) or **D4** (motor 2) → 100 Ω → **gate** (left leg). IRLZ44N pinout is G-D-S, facing the label.
- **10 kΩ** from gate to GND keeps the motor off while the ESP32 is booting
- **1N5819** across the motor, stripe toward 6 V, absorbs the voltage spike when the motor turns off
- **470 µF** on the 6 V rail handles motor startup current, so the C3 doesn't brown out and reset mid-alarm

The IRLZ44N is a *logic-level* MOSFET, so 3.3 V on the gate is enough to turn it fully on. A regular IRFZ44N wouldn't switch on properly at 3.3 V.

D4 was picked for motor 2 because D0, D8 and D9 are boot-strapping pins, and D6 outputs serial data during boot. Either of those could make a motor twitch on power-up.

Full schematics are in [`hardware/schematics/`](hardware/schematics/).

---

## Repo layout

```
Smoke-Alarm-Bed-Shaker/
├── README.md
├── firmware/
│   ├── listener_s3/listener_s3.ino
│   └── bedside_c3/bedside_c3.ino
├── hardware/
│   └── schematics/
│       ├── Bed_Shaker.kicad_sch          # bedside unit (KiCad)
│       ├── smoke_alarm_shaker.kicad_sym  # custom symbol library
│       └── bedside_schematic.png
└── enclosures/
    ├── listener/   # listener_base_v10, listener_lid_v11, listener_plate_v12 (.stl)
    └── bedside/    # shaker_top_v7, shaker_bottom_v7, shaker_pins_v7 (.stl)
```

---

## Setup

### 1. Install the tools
1. Install the [Arduino IDE](https://www.arduino.cc/en/software).
2. In **Boards Manager**, install **esp32 by Espressif Systems**. Both sketches work with core 2.x and 3.x, since the code picks the right I2S and ESP-NOW APIs automatically.
3. You don't need any extra libraries. ESP-NOW, Wi-Fi, I2S and deep sleep are all part of the ESP32 core.

### 2. Flash the bedside unit first
1. Open `firmware/bedside_c3/bedside_c3.ino`, select **XIAO_ESP32C3**, and upload.
2. Open the Serial Monitor at **115200 baud**. On boot it prints:
   ```
   C3 MAC (paste into bedsideMac[] in listener_s3): XX:XX:XX:XX:XX:XX
   ```
3. If tapping doesn't register, your touch module may be inverted. Change `TOUCH_ACTIVE` to `LOW`.

### 3. Flash the listener
1. Open `firmware/listener_s3/listener_s3.ino`.
2. Paste the C3's MAC into `bedsideMac[]`, e.g. `{0x34, 0x85, 0x18, 0x00, 0x00, 0x00}`. If you leave it as all zeros, the listener prints an error and won't send.
3. Select **XIAO_ESP32S3** and upload.
4. On power-on, the listener sends a test heartbeat right away. **3 quick blinks** on the onboard LED means the bedside unit got it. **1 long blink** means it didn't, so check the MAC address and whether the bedside unit has power.

### Listener LED codes
| Blinks | Meaning |
|---|---|
| 1 short | Woke up from a sound |
| 2 slow | Heard something, but it wasn't a smoke alarm |
| 3 quick | Message delivered |
| 1 long | Delivery not confirmed |

Heartbeat wakes don't blink, to save battery.

---

## Tuning to your smoke alarm

Alarms differ a bit, so it's worth checking the detection against your own alarm.

1. In `listener_s3.ino`, set `TUNE_MODE = true` and upload. The board stays awake and prints mic readings about 4 times a second:
   ```
   level =    850   score = 0.72   tone frames = 14/16   KY-037 = TRIGGERED
   ```
2. Press your smoke alarm's test button and watch the numbers. Then make normal room noise (talking, music) for comparison.
3. Set `MIN_LEVEL` and `TONE_SCORE` between the alarm readings and the background readings. The defaults are `300` and `0.40`.
4. Also adjust the KY-037's potentiometer so it triggers from the alarm through the enclosure, but not from normal room noise.
5. Set `TUNE_MODE = false` and re-upload.

**`TEST_MODE = true`** skips the beep check, so **any** loud sound sends an alert. It's useful for a quick demo by clapping or banging on the desk. Turn it off for real use.

---

## Enclosures

Both enclosures were printed on a Bambu Lab X2D using Bambu Studio. The files are in [`enclosures/`](enclosures/):

- `.stl` for printing

**Listener case.** It's compact and meant to go on the ceiling near the alarm. Both the KY-037 and the onboard mic need to hear the alarm clearly, so the case has sound openings instead of being sealed. You can take it off its mount without opening the case.

---

## What I tried that didn't work

At first I wanted much stronger shaking, so I tried **R370 12–24 V motors** powered from a **USB-C PD trigger set to 20 V**, with an **MP1584 buck converter** stepping it down for the logic. I couldn't get the 20 V system working reliably, so I went back to the original 3–6 V motors with the MT3608 boost to 6 V. That ended up being simpler and runs off a regular USB-C supply.

## Next steps

- [ ] Move the bedside unit from breadboard to perfboard
- [ ] Final 3D-printed case for the perfboarded bedside unit
- [ ] Design custom PCBs for both units
- [ ] Test detection with more smoke alarm brands and in noisier rooms
- [ ] Measure listener battery life in deep sleep

---

## Author

**Adrian M** · Electrical Engineering, Chabot College
[adrianmagallon.com](https://adrianmagallon.com)
