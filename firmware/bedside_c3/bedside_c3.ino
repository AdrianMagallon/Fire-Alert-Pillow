/*
  FIRE ALERT PILLOW — ESP32-C3 BEDSIDE RECEIVER
  --------------------------------------------
  JOB: Listen for the S3 via ESP-NOW and drive the pillow indicators.

  THREE STATES:
    NORMAL  — soft LED pulse every 5 seconds
    ALARM   — motors 4 seconds ON / 1 second OFF; alternating LEDs
              Five touch taps stop the current alarm.
    LOST    — double LED blink when the S3 has not been heard in time

  FIND THINGS QUICKLY:
    1. Shared radio packet format and settings
    2. GPIO pins and timings
    3. LED / motor helpers
    4. Wireless receiving
    5. Touch sensor
    6. NORMAL / LOST / ALARM state functions
    7. setup() and loop()

  IMPORTANT:
    - Motors need driver circuits, not direct GPIO connections.
    - This is an experimental supplementary alert, not a certified alarm.
*/

#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_idf_version.h>

// ----------------------------------------------------------------
// SHARED PROTOCOL - this block must be IDENTICAL in listener_s3 and bedside_c3
// ----------------------------------------------------------------
constexpr uint32_t HEARTBEAT_S = 600;         // seconds between "I'm alive" messages
constexpr uint8_t  WIFI_CHANNEL = 1;          // both radios must sit on the same channel
constexpr uint32_t MSG_MAGIC = 0xA1A2A3A4;    // marks a packet as ours (ignore strangers)

enum MsgType : uint8_t {
  MSG_ALERT = 1,       // smoke alarm heard - start shaking
  MSG_HEARTBEAT = 2    // listener is alive and in range
};

// "packed" stops the compiler from adding padding bytes, so both boards agree
// on the exact layout of the packet.
struct __attribute__((packed)) Msg {
  uint32_t magic;      // always MSG_MAGIC
  uint8_t  type;       // a MsgType
  uint32_t seq;        // message counter (useful when debugging)
};
static_assert(sizeof(Msg) == 9, "Msg layout must match on both boards");
// ----------------------------------------------------------------

// ----------------------------------------------------------------
// PINS
// ----------------------------------------------------------------
constexpr uint8_t MOTOR1_PIN = D10;
constexpr uint8_t MOTOR2_PIN = D4;
constexpr uint8_t LED1_PIN = D1;
constexpr uint8_t LED2_PIN = D3;
constexpr uint8_t TOUCH_PIN = D2;
constexpr int     TOUCH_ACTIVE = HIGH;        // set to LOW if your touch module is inverted

// ----------------------------------------------------------------
// TIMING (all in milliseconds unless the name says otherwise)
// ----------------------------------------------------------------
// NORMAL state heartbeat-style LED pulse
constexpr uint32_t IDLE_PERIOD_MS = 5000;     // one pulse every 5 s
constexpr uint32_t IDLE_PULSE_MS = 600;       // fade up + fade down

// ALARM state
constexpr uint32_t MOTOR_ON_MS = 4000;        // long enough for the boost converter and
                                              //   motors to reach full speed (~1-2 s)
constexpr uint32_t MOTOR_OFF_MS = 1000;       // the pause makes it feel like a pulse
constexpr uint32_t LED_FLASH_MS = 80;         // how fast the LEDs alternate

// Stopping the alarm
constexpr int      TAPS_TO_STOP = 5;
constexpr uint32_t TAP_TIMEOUT_MS = 3000;     // taps further apart than this start over
constexpr uint32_t TOUCH_DEBOUNCE_MS = 50;    // ignore flicker shorter than this

// LOST state
constexpr uint32_t MISSED_HEARTBEATS = 3;     // this many missed in a row = LOST
constexpr uint32_t LOST_AFTER_MS = HEARTBEAT_S * 1000UL * MISSED_HEARTBEATS + 10000UL;
constexpr uint32_t LOST_PERIOD_MS = 2000;     // double-blink repeats this often

// Radio
constexpr int8_t TX_POWER_QUARTER_DBM = 84;   // units of 0.25 dBm -> 84 * 0.25 = 21 dBm (max)
                                              //   we only receive, but the "got it" reply
                                              //   has to make it back to the listener

constexpr int LED_MAX = 255;                  // analogWrite full brightness

// ----------------------------------------------------------------
// STATE
// ----------------------------------------------------------------
enum class State { NORMAL, LOST, ALARM };

// Written by the radio callback (which runs on the Wi-Fi task) and read by
// loop(), so they must be "volatile". Each one is a single 32-bit-or-smaller
// value, so a read or write cannot be caught half-finished.
volatile bool alarmActive = false;
volatile uint32_t lastHeardMs = 0;            // last time ANY valid message arrived

// Tap counting (only touched from loop())
int tapCount = 0;
uint32_t lastTapMs = 0;
bool touchWasActive = false;
bool touchCandidate = false;
uint32_t touchChangedMs = 0;

// ----------------------------------------------------------------
// OUTPUT HELPERS
// ----------------------------------------------------------------

void setLeds(int brightness1, int brightness2) {
  analogWrite(LED1_PIN, brightness1);         // PWM, 0 = off, 255 = full
  analogWrite(LED2_PIN, brightness2);
}

void setMotors(bool on) {
  digitalWrite(MOTOR1_PIN, on ? HIGH : LOW);
  digitalWrite(MOTOR2_PIN, on ? HIGH : LOW);
}

void allOff() {
  setMotors(false);
  setLeds(0, 0);
}

// Check an ESP-IDF return code and print a message if it failed.
bool espOk(esp_err_t err, const char *what) {
  if (err == ESP_OK) return true;
  Serial.printf("ERROR: %s failed (%s)\n", what, esp_err_to_name(err));
  return false;
}

// ----------------------------------------------------------------
// RADIO (ESP-NOW, long-range mode)
// ----------------------------------------------------------------

// Called by the Wi-Fi task whenever a packet arrives. Keep it short and never
// block in here: just check the packet is ours and set flags for loop().
// (The callback's signature changed between ESP32 Arduino core 2.x and 3.x.)
#if ESP_IDF_VERSION_MAJOR >= 5
void onReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
#else
void onReceive(const uint8_t *mac, const uint8_t *data, int len) {
#endif
  if (len != (int)sizeof(Msg)) return;        // wrong size: not ours

  Msg msg;
  memcpy(&msg, data, sizeof(msg));            // copy out; do not cast the raw pointer
  if (msg.magic != MSG_MAGIC) return;         // wrong marker: not ours
  if (msg.type != MSG_ALERT && msg.type != MSG_HEARTBEAT) return;

  lastHeardMs = millis();                     // both message types prove the link works
  if (msg.type == MSG_ALERT) alarmActive = true;
}

bool radioBegin() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();

  // Long-range mode trades speed for range. BOTH boards must use it,
  // otherwise they cannot hear each other at all.
  bool ok = true;
  ok &= espOk(esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_LR), "set long-range mode");
  ok &= espOk(esp_wifi_set_max_tx_power(TX_POWER_QUARTER_DBM), "set TX power");
  ok &= espOk(esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE), "set channel");
  ok &= espOk(esp_now_init(), "ESP-NOW init");
  if (!ok) return false;

  return espOk(esp_now_register_recv_cb(onReceive), "register receive callback");
}

// ----------------------------------------------------------------
// TOUCH SENSOR
// ----------------------------------------------------------------

// Returns true exactly once per tap: at the moment a finger touches down.
// Holding a finger on the pad counts as ONE tap, not many.
bool newTap(uint32_t now) {
  const bool active = (digitalRead(TOUCH_PIN) == TOUCH_ACTIVE);
  if (active != touchCandidate) {
    touchCandidate = active;
    touchChangedMs = now;
  }
  if (touchCandidate != touchWasActive &&
      now - touchChangedMs >= TOUCH_DEBOUNCE_MS) {
    touchWasActive = touchCandidate;
    return touchWasActive;             // one event per stable touch-down
  }
  return false;
}

// Count taps. Returns true when the user has tapped enough times to stop the alarm.
bool stopRequested(uint32_t now) {
  // Too long since the last tap: forget the count.
  if (tapCount > 0 && now - lastTapMs > TAP_TIMEOUT_MS) tapCount = 0;

  if (!newTap(now)) return false;

  tapCount++;
  lastTapMs = now;
  Serial.printf("tap %d/%d\n", tapCount, TAPS_TO_STOP);

  if (tapCount < TAPS_TO_STOP) return false;
  tapCount = 0;
  return true;
}

// ----------------------------------------------------------------
// ONE FUNCTION PER STATE
// ----------------------------------------------------------------
// None of these use delay(). They look at the clock ("now") and decide what the
// outputs should be at this instant. That keeps loop() running hundreds of
// times a second, so a tap or a new alert is never missed.

// NORMAL: a triangle-wave fade (up then down) at the start of every period.
void runNormal(uint32_t now) {
  setMotors(false);

  const uint32_t t = now % IDLE_PERIOD_MS;    // position inside the 5 s period
  const uint32_t half = IDLE_PULSE_MS / 2;
  int brightness = 0;
  if (t < half)               brightness = t * LED_MAX / half;                     // fading up
  else if (t < IDLE_PULSE_MS) brightness = (IDLE_PULSE_MS - t) * LED_MAX / half;   // fading down

  setLeds(brightness, brightness);
}

// LOST: blink-blink, pause.
void runLost(uint32_t now) {
  setMotors(false);

  const uint32_t t = now % LOST_PERIOD_MS;
  const bool on = (t < 100) || (t >= 250 && t < 350);
  setLeds(on ? LED_MAX : 0, on ? LED_MAX : 0);
}

// ALARM: shake and flash until tapped off.
void runAlarm(uint32_t now) {
  if (stopRequested(now)) {
    alarmActive = false;
    allOff();
    Serial.println("alarm stopped by user");
    return;
  }

  const bool motorsOn = (now % (MOTOR_ON_MS + MOTOR_OFF_MS)) < MOTOR_ON_MS;
  setMotors(motorsOn);

  if (motorsOn) {
    const bool flip = (now / LED_FLASH_MS) % 2;         // alternate the two LEDs
    setLeds(flip ? LED_MAX : 0, flip ? 0 : LED_MAX);
  } else {
    setLeds(0, 0);                                      // lights rest with the motors
  }
}

// Decide which state we are in right now. ALARM always wins.
State currentState(uint32_t now) {
  if (alarmActive) return State::ALARM;
  if (now - lastHeardMs > LOST_AFTER_MS) return State::LOST;
  return State::NORMAL;
}

const char *stateName(State s) {
  switch (s) {
    case State::NORMAL: return "NORMAL";
    case State::LOST:   return "LOST (no heartbeat from listener)";
    case State::ALARM:  return "ALARM";
  }
  return "?";
}

// ----------------------------------------------------------------
// SETUP / LOOP
// ----------------------------------------------------------------

void setup() {
  // Outputs first, and OFF, so the motors can never twitch during boot.
  pinMode(MOTOR1_PIN, OUTPUT);
  pinMode(MOTOR2_PIN, OUTPUT);
  pinMode(TOUCH_PIN, INPUT);
  pinMode(LED1_PIN, OUTPUT);
  pinMode(LED2_PIN, OUTPUT);
  allOff();

  Serial.begin(115200);
  delay(1500);                                // time to open the Serial Monitor
  Serial.println("\nBEDSIDE power-on");

  lastHeardMs = millis();              // initialize BEFORE enabling receive callback
  if (!radioBegin()) {
    Serial.println("radio failed to start - unit cannot receive alerts");
    // Fall through anyway: LOST_AFTER_MS later the LEDs will show the LOST
    // pattern, which is the honest thing to display.
  }

  // Printed after Wi-Fi starts so the address is valid.
  Serial.print("C3 MAC (paste into bedsideMac[] in listener_s3): ");
  Serial.println(WiFi.macAddress());

}

void loop() {
  static State previous = State::NORMAL;
  static bool firstPass = true;

  const uint32_t now = millis();
  const State state = currentState(now);

  // Log state changes only, so the Serial Monitor is not flooded.
  if (firstPass || state != previous) {
    Serial.printf("[%lu ms] state -> %s\n", (unsigned long)now, stateName(state));
    if (state != State::ALARM) tapCount = 0;  // leftover taps should not carry over
    previous = state;
    firstPass = false;
  }

  switch (state) {
    case State::NORMAL: runNormal(now); break;
    case State::LOST:   runLost(now);   break;
    case State::ALARM:  runAlarm(now);  break;
  }

  delay(5);                                   // small pause; keeps the Wi-Fi task fed
}
