/*
  FIRE ALERT PILLOW — ESP32-S3 LISTENER
  -----------------------------------
  JOB: Wake on a loud sound, check the onboard microphone for three
       alarm-like beeps, send an ESP-NOW alert, then sleep.

  FIND THINGS QUICKLY:
    1. Settings and radio packet format
    2. Pins and detection thresholds
    3. Microphone sampling and beep detection
    4. Wireless sending
    5. Deep sleep and wake-up handling
    6. setup() and loop()

  IMPORTANT:
    - Enter the real ESP32-C3 MAC address in bedsideMac[].
    - TEST_MODE is a loud-sound demo, NOT the wireless 'p' test.
    - TUNE_MODE prints microphone measurements and disables deep sleep.
    - This is an experimental supplementary alert, not a certified alarm.
*/

#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <math.h>
#include <esp_idf_version.h>
#include <esp_arduino_version.h>

// The I2S (microphone) library changed between ESP32 Arduino core 2.x and 3.x,
// so pick the right one for whichever core is installed.
#if ESP_ARDUINO_VERSION_MAJOR >= 3
#include <ESP_I2S.h>
I2SClass I2S;
#else
#include <I2S.h>
#endif

// ----------------------------------------------------------------
// MODES - change these, then re-upload
// ----------------------------------------------------------------
constexpr bool TEST_MODE = false;  // true  = ANY loud sound sends an alert (desk-bang demo)
                                   // false = must sound like a real smoke alarm
constexpr bool TUNE_MODE = false;  // true  = never sleep, just print mic numbers so you
                                   //         can set MIN_LEVEL and TONE_SCORE below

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

// MAC address of the bedside C3. The bedside sketch prints it at boot.
// Sending to one specific address (instead of broadcasting) is what gives us
// a Wi-Fi MAC-layer delivery status (not an application-level reply).
uint8_t bedsideMac[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// ----------------------------------------------------------------
// PINS
// ----------------------------------------------------------------
constexpr uint8_t    KY037_PIN = D1;               // KY-037 digital output
constexpr gpio_num_t KY037_WAKE_GPIO = GPIO_NUM_2; // same pin, by GPIO number, for wake-up
constexpr int        KY037_ACTIVE = LOW;           // this module idles HIGH, goes LOW on sound
constexpr uint8_t    STATUS_LED_PIN = 21;          // onboard orange LED
constexpr int        LED_ON = LOW;                 // onboard LED is active-LOW
constexpr int        LED_OFF = HIGH;
constexpr int8_t     PDM_CLK_PIN = 42;             // onboard mic clock
constexpr int8_t     PDM_DATA_PIN = 41;            // onboard mic data

// ----------------------------------------------------------------
// SMOKE ALARM DETECTION SETTINGS
// ----------------------------------------------------------------
// Audio is processed in small chunks called frames.
//   frame length = FRAME_SAMPLES / SAMPLE_RATE = 256 / 16000 = 16 ms
// Each frame is split into blocks for the Goertzel filter (see analyzeFrame).
//   frequency of bin k = k * SAMPLE_RATE / BLOCK_SAMPLES = k * 250 Hz
constexpr uint32_t SAMPLE_RATE = 16000;   // samples per second
constexpr int      FRAME_SAMPLES = 256;
constexpr int      BLOCK_SAMPLES = 64;
constexpr int      BIN_LOW = 12;          // 12 * 250 = 3000 Hz
constexpr int      BIN_HIGH = 14;         // 14 * 250 = 3500 Hz  (covers ~2.9 to 3.6 kHz)
constexpr uint32_t FRAME_MS = 1000UL * FRAME_SAMPLES / SAMPLE_RATE;   // 16 ms

// These two are the ones to tune with TUNE_MODE and your real alarm:
constexpr float MIN_LEVEL = 300.0f;       // frame must be at least this loud (RMS)
constexpr float TONE_SCORE = 0.40f;       // share of the sound's energy that must be ~3 kHz
                                          //   pure alarm tone ~ 1.0, speech/noise ~ 0.1

constexpr uint32_t BEEP_MIN_MS = 150;     // tone must last this long to count as a beep
constexpr uint32_t GAP_MIN_MS = 150;      // silence must last this long to end a beep
constexpr int      BEEPS_NEEDED = 3;      // beep-beep-beep
constexpr uint32_t LISTEN_MS = 5000;      // one full alarm cycle is 4 s, so 5 s always fits 3 beeps
constexpr uint32_t MIC_SETTLE_MS = 200;   // the mic outputs junk right after power-up

// ----------------------------------------------------------------
// RADIO SETTINGS
// ----------------------------------------------------------------
constexpr int8_t   TX_POWER_QUARTER_DBM = 84;  // units of 0.25 dBm -> 84 * 0.25 = 21 dBm (max)
constexpr uint32_t ACK_TIMEOUT_MS = 100;       // how long to wait for the "got it" reply
constexpr int      ALERT_TRIES = 15;           // an alert matters, so try hard
constexpr int      HEARTBEAT_TRIES = 3;        // a heartbeat does not, so save battery

// ----------------------------------------------------------------
// GLOBAL STATE
// ----------------------------------------------------------------
// RTC_DATA_ATTR keeps this variable alive through deep sleep (normal RAM is wiped).
RTC_DATA_ATTR uint32_t messageCounter = 0;

// Set by the radio callback, read by sendMessage(). "volatile" tells the compiler
// they can change at any moment, because the callback runs on the Wi-Fi task.
volatile bool sendFinished = false;
volatile bool sendAcked = false;

static int16_t frame[FRAME_SAMPLES];     // one frame of microphone samples

// ----------------------------------------------------------------
// SMALL HELPERS
// ----------------------------------------------------------------

// Blink the onboard LED so you can see what happened without a Serial Monitor.
void blink(int times, uint32_t ms) {
  for (int i = 0; i < times; i++) {
    digitalWrite(STATUS_LED_PIN, LED_ON);
    delay(ms);
    digitalWrite(STATUS_LED_PIN, LED_OFF);
    delay(ms);
  }
}

// Check an ESP-IDF return code and print a message if it failed.
bool espOk(esp_err_t err, const char *what) {
  if (err == ESP_OK) return true;
  Serial.printf("ERROR: %s failed (%s)\n", what, esp_err_to_name(err));
  return false;
}

bool bedsideMacIsSet() {
  for (uint8_t b : bedsideMac) {
    if (b != 0) return true;
  }
  return false;
}

// ----------------------------------------------------------------
// ONBOARD MICROPHONE
// ----------------------------------------------------------------

bool micBegin() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  I2S.setPinsPdmRx(PDM_CLK_PIN, PDM_DATA_PIN);
  return I2S.begin(I2S_MODE_PDM_RX, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
#else
  I2S.setAllPins(-1, PDM_CLK_PIN, PDM_DATA_PIN, -1, -1);
  return I2S.begin(PDM_MONO_MODE, SAMPLE_RATE, 16);
#endif
}

void micEnd() {
  I2S.end();           // powers the mic interface back down
}

// Fill frame[] with FRAME_SAMPLES samples. Returns false if the mic gave too few.
bool readFrame() {
  const size_t wanted = sizeof(frame);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  return I2S.readBytes((char *)frame, wanted) == wanted;
#else
  size_t got = 0;
  const uint32_t start = millis();
  while (got < wanted && millis() - start < 200) {
    int n = I2S.read((uint8_t *)frame + got, wanted - got);
    if (n > 0) got += n;
    else delay(1);
  }
  return got == wanted;
#endif
}

// Measure one frame of audio.
//   level = how loud it is (RMS)
//   score = how much of that loudness is in the smoke-alarm band, 0 to ~1
//
// The Goertzel algorithm measures the strength of ONE frequency, which is far
// cheaper than a full FFT. We run it for the bins from BIN_LOW to BIN_HIGH and
// compare that to the total energy:
//
//   score = 2 * (Goertzel power in band) / (BLOCK_SAMPLES * total energy)
//
// The factor of 2 / BLOCK_SAMPLES makes a pure tone inside the band score ~1.0.
// Dividing by total energy means the score does not depend on volume, only on
// how "pure" the tone is.
void analyzeFrame(float &level, float &score) {
  // Remove the DC offset (the mic's resting value is not exactly zero).
  float mean = 0;
  for (int i = 0; i < FRAME_SAMPLES; i++) mean += frame[i];
  mean /= FRAME_SAMPLES;

  float totalEnergy = 0;
  for (int i = 0; i < FRAME_SAMPLES; i++) {
    const float x = frame[i] - mean;
    totalEnergy += x * x;
  }

  float bandPower = 0;
  for (int bin = BIN_LOW; bin <= BIN_HIGH; bin++) {
    const float coeff = 2.0f * cosf(2.0f * PI * bin / BLOCK_SAMPLES);
    for (int block = 0; block < FRAME_SAMPLES / BLOCK_SAMPLES; block++) {
      float s1 = 0, s2 = 0;
      for (int i = 0; i < BLOCK_SAMPLES; i++) {
        const float s0 = (frame[block * BLOCK_SAMPLES + i] - mean) + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
      }
      bandPower += s1 * s1 + s2 * s2 - coeff * s1 * s2;
    }
  }

  level = sqrtf(totalEnergy / FRAME_SAMPLES);
  score = (totalEnergy > 0) ? (2.0f * bandPower / (BLOCK_SAMPLES * totalEnergy)) : 0;
}

bool frameIsAlarmTone(float level, float score) {
  return level > MIN_LEVEL && score > TONE_SCORE;
}

// Listen for LISTEN_MS and count separate beeps of the alarm tone.
// A steady tone only counts once, so a kettle whistle or one long beep
// will not trigger it. It has to be beep - gap - beep - gap - beep.
bool heardSmokeAlarm() {
  if (!micBegin()) {
    Serial.println("ERROR: onboard mic failed to start (is the Sense board attached?)");
    micEnd();
    return false;
  }

  // Throw away the first few frames while the mic settles.
  for (uint32_t i = 0; i < MIC_SETTLE_MS / FRAME_MS; i++) readFrame();

  int beeps = 0;
  bool inBeep = false;
  uint32_t toneMs = 0;     // how long the tone has been present
  uint32_t quietMs = 0;    // how long it has been absent
  const uint32_t start = millis();

  while (millis() - start < LISTEN_MS) {
    if (!readFrame()) continue;

    float level, score;
    analyzeFrame(level, score);

    if (frameIsAlarmTone(level, score)) {
      toneMs += FRAME_MS;
      quietMs = 0;
      if (!inBeep && toneMs >= BEEP_MIN_MS) {      // long enough: count a new beep
        inBeep = true;
        beeps++;
        Serial.printf("beep %d (level %.0f, score %.2f)\n", beeps, level, score);
      }
    } else {
      quietMs += FRAME_MS;
      if (quietMs >= GAP_MIN_MS) {                 // long enough gap: beep is over
        inBeep = false;
        toneMs = 0;
      }
    }

    if (beeps >= BEEPS_NEEDED) {
      micEnd();
      return true;
    }
  }

  micEnd();
  Serial.printf("only %d beep(s) in %lu ms -> not a smoke alarm\n",
                beeps, (unsigned long)LISTEN_MS);
  return false;
}

// ----------------------------------------------------------------
// RADIO (ESP-NOW, long-range mode)
// ----------------------------------------------------------------

// Called by the Wi-Fi task when a send finishes. Keep it short: just record
// the result. (The callback's signature changed in newer ESP-IDF versions.)
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
void onSent(const wifi_tx_info_t *info, esp_now_send_status_t status) {
#else
void onSent(const uint8_t *mac, esp_now_send_status_t status) {
#endif
  sendAcked = (status == ESP_NOW_SEND_SUCCESS);
  sendFinished = true;
}

// Turn the radio on. Only called when we actually have something to send,
// because the radio is the biggest battery drain on the board.
bool radioBegin() {
  if (!bedsideMacIsSet()) {
    Serial.println("ERROR: bedsideMac[] is still all zeros - paste the C3's MAC in");
    return false;
  }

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

  if (!espOk(esp_now_register_send_cb(onSent), "register send callback")) return false;

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, bedsideMac, sizeof(bedsideMac));
  peer.channel = WIFI_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  return espOk(esp_now_add_peer(&peer), "add bedside peer");
}

// Send one message and wait for Wi-Fi MAC-layer delivery confirmation.
// This does NOT prove that the C3 activated its motor/LEDs.
// Retries with a slightly longer pause each time. Returns true once confirmed.
bool sendMessage(MsgType type, int tries) {
  const Msg msg = {MSG_MAGIC, (uint8_t)type, ++messageCounter};

  for (int attempt = 0; attempt < tries; attempt++) {
    sendFinished = false;
    sendAcked = false;

    if (esp_now_send(bedsideMac, (const uint8_t *)&msg, sizeof(msg)) == ESP_OK) {
      const uint32_t start = millis();
      while (!sendFinished && millis() - start < ACK_TIMEOUT_MS) delay(1);
      if (sendAcked) return true;
    }
    delay(50 + attempt * 20);
  }
  return false;
}

// Radio on + send, in one step.
bool transmit(MsgType type, int tries) {
  if (!radioBegin()) return false;
  const bool delivered = sendMessage(type, tries);
  esp_now_deinit();                // release radio resources before deep sleep
  WiFi.mode(WIFI_OFF);
  return delivered;
}

// ----------------------------------------------------------------
// DEEP SLEEP
// ----------------------------------------------------------------

// Arm both wake-up sources and power down. This function never returns:
// waking from deep sleep restarts the sketch from setup().
void goToSleep() {
  // If the KY-037 is still triggered we would wake again instantly, so give it
  // a moment to go quiet first. If it stays active, ext0 may immediately wake again.
  const uint32_t start = millis();
  while (digitalRead(KY037_PIN) == KY037_ACTIVE && millis() - start < 2000) delay(10);

  espOk(esp_sleep_enable_ext0_wakeup(KY037_WAKE_GPIO, KY037_ACTIVE == HIGH ? 1 : 0), "sound wake setup");
  espOk(esp_sleep_enable_timer_wakeup((uint64_t)HEARTBEAT_S * 1000000ULL), "timer wake setup");
  Serial.flush();
  esp_deep_sleep_start();
}

// ----------------------------------------------------------------
// WHAT TO DO FOR EACH KIND OF WAKE-UP
// ----------------------------------------------------------------

void handleSoundWake() {
  blink(1, 100);

  if (!TEST_MODE && !heardSmokeAlarm()) {
    blink(2, 400);                       // not an alarm - ignore it
    return;
  }

  const bool delivered = transmit(MSG_ALERT, ALERT_TRIES);
  Serial.println(delivered ? "ALERT MAC delivery confirmed" : "ALERT delivery not confirmed");
  if (delivered) blink(3, 100);
  else           blink(1, 1500);
}

void handleHeartbeatWake() {
  // No LED here on purpose: this runs all day and the LED costs battery.
  const bool delivered = transmit(MSG_HEARTBEAT, HEARTBEAT_TRIES);
  Serial.println(delivered ? "heartbeat MAC delivery confirmed" : "heartbeat delivery not confirmed");
}

void handlePowerOn() {
  delay(1500);                           // time to open the Serial Monitor
  Serial.println("\nLISTENER power-on");
  Serial.printf("TEST_MODE = %s\n", TEST_MODE ? "ON (any loud sound alerts)" : "off");

  // Say hello right away so the bedside unit knows we exist, and so you get
  // instant feedback that the link works.
  const bool linked = transmit(MSG_HEARTBEAT, 5);
  Serial.println(linked ? "bedside MAC delivery confirmed" : "bedside NOT confirmed (check MAC / power)");
  if (linked) blink(3, 100);
  else        blink(1, 1500);
}

// ----------------------------------------------------------------
// TUNE MODE (only used when TUNE_MODE = true)
// ----------------------------------------------------------------

void tuneBegin() {
  delay(2000);
  Serial.println("\nTUNE MODE - play the smoke alarm and watch the numbers");
  Serial.printf("a frame counts as alarm tone when level > %.0f AND score > %.2f\n",
                MIN_LEVEL, TONE_SCORE);
  if (!micBegin()) {
    Serial.println("ERROR: onboard mic failed to start");
    return;
  }
}

// Average 16 frames (~0.25 s) and print one line.
void tunePrint() {
  constexpr int FRAMES = 16;
  float levelSum = 0, scoreSum = 0;
  int toneFrames = 0;
  int validFrames = 0;

  for (int i = 0; i < FRAMES; i++) {
    if (!readFrame()) continue;
    float level, score;
    analyzeFrame(level, score);
    validFrames++;
    levelSum += level;
    scoreSum += score;
    if (frameIsAlarmTone(level, score)) toneFrames++;
  }

  Serial.printf("level = %6.0f   score = %.2f   tone frames = %2d/%d   KY-037 = %s\n",
                validFrames ? levelSum / validFrames : 0.0f,
                validFrames ? scoreSum / validFrames : 0.0f, toneFrames, validFrames,
                digitalRead(KY037_PIN) == KY037_ACTIVE ? "TRIGGERED" : "quiet");
}

// ----------------------------------------------------------------
// SETUP / LOOP
// ----------------------------------------------------------------
// With deep sleep, setup() is the whole program: wake, do one job, sleep again.

void setup() {
  pinMode(KY037_PIN, INPUT);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LED_OFF);
  Serial.begin(115200);

  if (TUNE_MODE) {
    tuneBegin();
    return;                              // stay awake; loop() does the printing
  }

  // Ask the chip WHY it woke up and do the matching job.
  switch (esp_sleep_get_wakeup_cause()) {
    case ESP_SLEEP_WAKEUP_EXT0:  handleSoundWake();     break;   // KY-037
    case ESP_SLEEP_WAKEUP_TIMER: handleHeartbeatWake(); break;   // heartbeat timer
    default:                     handlePowerOn();       break;   // plugged in / reset
  }

  goToSleep();
}

void loop() {
  if (TUNE_MODE) tunePrint();            // otherwise never reached
}
