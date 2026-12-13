// ESP32 Basketball Game + Bluetooth reporting: 3 rounds, 30 seconds each, made-shot target to advance
//
// Rules:
//   Normal: make at least 6 shots in 30 s to pass a round.
//   Hard:   make at least 10 shots in 30 s to pass a round.
//   End of every round the buzzer sounds. Pass = green LED, fail = red LED.
//   Pass all 3 rounds to win. Fail a round and the game ends.
//
// 5641AS 4-digit display, left to right:
//   digit 1 (pin 12) = ROUND number      -> GPIO18 NPN driver
//   digit 2 (pin 9)  = unused (blank)
//   digit 3 (pin 8)  = timer tens        -> GPIO26 NPN driver
//   digit 4 (pin 6)  = timer ones        -> GPIO27 NPN driver
// 2-digit display: made shots, tens = GPIO15, ones = GPIO12
// Break beam receiver signal: GPIO34 (LOW = beam broken, needs 10k pull-up to 3V3)
// Buzzer is switched by an NPN transistor controlled by GPIO2.
//
// BLUETOOTH: the game is 100% controlled by the hoop (buttons, beam, displays).
// The phone app only displays the STATE characteristic (read + notify), text, comma separated:
//   state,diff,round,rounds,target,made,msLeft,passed,won,totalShots,roundsCleared,gameId,limitSec
//   state: I idle, D difficulty selected, S starting, P playing, R round result,
//          N waiting for START (next round), E game end
//   diff:  N normal, H hard

#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#if ESP_ARDUINO_VERSION_MAJOR < 3
#include <BLE2902.h>
#endif

#define SERVICE_UUID "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define STATE_UUID   "c0de0001-0000-4a5b-9c8d-123456789abc"

const int startButton = 32;
const int difficultyButton = 33;
const int buzzerPin = 2;
const int beamPin = 34;
const int testShotButton = 0;   /\
// LED indexes in the leds[] array
const int leds[] = {23, 22, 21, 19};   // yellow, red, green, white
const int NUM_LEDS = 4;
const int LED_YELLOW = 0;
const int LED_RED = 1;
const int LED_GREEN = 2;
const int LED_WHITE = 3;

// Display segments A, B, C, D, E, F, G (shared by all displays)
const int segmentPins[] = {4, 16, 17, 5, 13, 14, 25};

// NPN digit-driver GPIOs:
// 0 = timer tens, 1 = timer ones, 2 = shots tens, 3 = shots ones, 4 = round
const int NUM_DIGITS = 5;
const int digitPins[NUM_DIGITS] = {26, 27, 15, 12, 18};

// ---------- Game rules (change these to adjust the game) ----------
const int TOTAL_ROUNDS = 3;
const unsigned long ROUND_TIME = 30000;   // 30 seconds per round
const int NORMAL_TARGET = 6;              // shots needed to pass (Normal)
const int HARD_TARGET = 10;               // shots needed to pass (Hard)

const unsigned long START_FLASH_TIME = 600;
const unsigned long BUZZ_TIME = 800;      // buzzer length at end of each round
const unsigned long RESULT_TIME = 3000;   // green/red LED time after each round
const unsigned long GAME_END_TIME = 3000; // win/lose flashing before reset
const unsigned long BEAM_LOCKOUT_MS = 300;

enum State {
  IDLE_FLICKER,
  DIFFICULTY_SELECTED,
  STARTING,
  PLAYING,
  ROUND_RESULT,
  WAIT_NEXT_ROUND,
  GAME_END
};

State state = IDLE_FLICKER;

bool hardMode = false;
int currentRound = 1;
bool roundPassed = false;
bool gameWon = false;

int shownSeconds = -1;   // -1 = timer blank
int shownShots = -1;     // -1 = shots display blank
int shownRound = -1;     // -1 = round display blank

unsigned long lastStep = 0;
unsigned long stateStart = 0;
unsigned long gameStart = 0;

// ---- BLE reporting ----
int totalShots = 0;            // made shots across the whole game
int roundsCleared = 0;         // rounds passed in the current game
unsigned long gameCount = 0;   // increments each time a new game starts
unsigned long bootId = 0;      // random per boot so game IDs never repeat across reboots
BLEServer* bleServer = nullptr;
BLECharacteristic* stateChar = nullptr;
char lastKey[24] = "";
unsigned long lastPublish = 0;

// Common-cathode digit patterns: bit 0=A through bit 6=G
const byte digitMap[10] = {
  0b00111111, // 0
  0b00000110, // 1
  0b01011011, // 2
  0b01001111, // 3
  0b01100110, // 4
  0b01101101, // 5
  0b01111101, // 6
  0b00000111, // 7
  0b01111111, // 8
  0b01101111  // 9
};

// Button debounce state
int rawStart = HIGH;
int stableStart = HIGH;
unsigned long startChangedAt = 0;

int rawDifficulty = HIGH;
int stableDifficulty = HIGH;
unsigned long difficultyChangedAt = 0;

int rawTestShot = HIGH;
int stableTestShot = HIGH;
unsigned long testShotChangedAt = 0;

bool buttonPressed(int pin,
                   int &rawState,
                   int &stableState,
                   unsigned long &changedAt,
                   unsigned long now) {
  int reading = digitalRead(pin);

  if (reading != rawState) {
    rawState = reading;
    changedAt = now;
  }

  if ((now - changedAt >= 30) && (reading != stableState)) {
    stableState = reading;
    return stableState == LOW;
  }

  return false;
}

// Returns true ONCE each time the beam becomes broken (HIGH -> LOW).
bool beamBroken() {
  static int lastReading = HIGH;
  static unsigned long lastShotTime = 0;

  int reading = digitalRead(beamPin);
  bool shot = false;

  if (lastReading == HIGH && reading == LOW &&
      millis() - lastShotTime >= BEAM_LOCKOUT_MS) {
    shot = true;
    lastShotTime = millis();
  }

  lastReading = reading;
  return shot;
}

int targetShots() {
  return hardMode ? HARD_TARGET : NORMAL_TARGET;
}

// Adds one made shot, but only while a round is being played.
void registerMadeShot() {
  if (state == PLAYING && shownShots < 99) {
    shownShots++;
    totalShots++;
    Serial.print("Made shots: ");
    Serial.print(shownShots);
    Serial.print(" / ");
    Serial.println(targetShots());
  }
}

void allOff() {
  for (int i = 0; i < NUM_LEDS; i++) {
    digitalWrite(leds[i], LOW);
  }
}

void allOn() {
  for (int i = 0; i < NUM_LEDS; i++) {
    digitalWrite(leds[i], HIGH);
  }
}

void randomFlicker() {
  allOff();
  digitalWrite(leds[random(NUM_LEDS)], HIGH);
}

// Normal: yellow.  Hard: yellow + white.
// (Red and green are kept free for the pass/fail result.)
void showDifficulty() {
  allOff();
  digitalWrite(leds[LED_YELLOW], HIGH);

  if (hardMode) {
    digitalWrite(leds[LED_WHITE], HIGH);
  }
}

// Value shown on a digit, or -1 for blank
int valueForDigit(int d) {
  switch (d) {
    case 0: return (shownSeconds < 0) ? -1 : shownSeconds / 10;
    case 1: return (shownSeconds < 0) ? -1 : shownSeconds % 10;
    case 2: return (shownShots < 10) ? -1 : shownShots / 10;  // blank leading zero
    case 3: return (shownShots < 0) ? -1 : shownShots % 10;
    case 4: return shownRound;                                // -1 = blank
  }
  return -1;
}

void refreshDisplay() {
  static unsigned long lastRefresh = 0;
  static int activeDigit = 0;

  unsigned long nowMicros = micros();
  if (nowMicros - lastRefresh < 2000) return;
  lastRefresh = nowMicros;

  // NPN digit drivers are off when GPIO is LOW.
  for (int i = 0; i < NUM_DIGITS; i++) {
    digitalWrite(digitPins[i], LOW);
  }
  delayMicroseconds(100);

  int value = valueForDigit(activeDigit);

  if (value < 0) {
    for (int i = 0; i < 7; i++) {
      digitalWrite(segmentPins[i], LOW);
    }
  } else {
    byte pattern = digitMap[value];

    // Common-cathode segments turn on HIGH.
    for (int i = 0; i < 7; i++) {
      digitalWrite(segmentPins[i],
                   (pattern & (1 << i)) ? HIGH : LOW);
    }

    // Enable selected digit through its NPN driver.
    digitalWrite(digitPins[activeDigit], HIGH);
  }

  activeDigit = (activeDigit + 1) % NUM_DIGITS;
}

// ---------------- Bluetooth: report the game state to the phone ----------------
char stateLetter() {
  switch (state) {
    case IDLE_FLICKER:        return 'I';
    case DIFFICULTY_SELECTED: return 'D';
    case STARTING:            return 'S';
    case PLAYING:             return 'P';
    case ROUND_RESULT:        return 'R';
    case WAIT_NEXT_ROUND:     return 'N';
    case GAME_END:            return 'E';
  }
  return 'I';
}

class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer*) override { Serial.println("Phone connected"); }
  void onDisconnect(BLEServer*) override {
    Serial.println("Phone disconnected");
    BLEDevice::startAdvertising();
  }
};

void bleBegin() {
  bootId = esp_random() % 1000000UL;
  BLEDevice::init("ESP32-Demo");
  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new ServerCallbacks());
  BLEService* service = bleServer->createService(SERVICE_UUID);
  stateChar = service->createCharacteristic(
      STATE_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
#if ESP_ARDUINO_VERSION_MAJOR < 3
  stateChar->addDescriptor(new BLE2902());
#endif
  service->start();
  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
  Serial.println("Bluetooth advertising as 'ESP32-Demo'");
}

void blePublish(unsigned long now) {
  long msLeft = ROUND_TIME;
  if (state == PLAYING) {
    msLeft = (long)ROUND_TIME - (long)(now - gameStart);
    if (msLeft < 0) msLeft = 0;
  } else if (state == ROUND_RESULT || state == GAME_END) {
    msLeft = 0;
  }
  int need = (state == IDLE_FLICKER) ? 0 : targetShots();
  int round = (state == IDLE_FLICKER) ? 0 : currentRound;
  int made = (shownShots < 0) ? 0 : shownShots;

  char buf[96];
  snprintf(buf, sizeof(buf), "%c,%c,%d,%d,%d,%d,%ld,%d,%d,%d,%d,%lu,%lu",
           stateLetter(), hardMode ? 'H' : 'N', round, TOTAL_ROUNDS, need, made, msLeft,
           roundPassed ? 1 : 0, gameWon ? 1 : 0, totalShots, roundsCleared,
           bootId * 1000UL + gameCount, ROUND_TIME / 1000UL);
  stateChar->setValue((uint8_t*)buf, strlen(buf));   // phone can always read this

  // Notify only on meaningful changes, not on every clock tick
  char key[24];
  snprintf(key, sizeof(key), "%c%d%d%d%d%d", stateLetter(), round, made, hardMode, roundPassed, gameWon);
  if (strcmp(key, lastKey) != 0 && bleServer->getConnectedCount() > 0) stateChar->notify();
  strcpy(lastKey, key);
}

void setup() {
  Serial.begin(115200);

  pinMode(startButton, INPUT_PULLUP);
  pinMode(difficultyButton, INPUT_PULLUP);
  pinMode(testShotButton, INPUT_PULLUP);
  pinMode(beamPin, INPUT);   // external 10k pull-up to 3V3 required

  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, LOW);

  for (int i = 0; i < NUM_LEDS; i++) {
    pinMode(leds[i], OUTPUT);
  }
  allOff();

  for (int i = 0; i < 7; i++) {
    pinMode(segmentPins[i], OUTPUT);
    digitalWrite(segmentPins[i], LOW);
  }

  for (int i = 0; i < NUM_DIGITS; i++) {
    pinMode(digitPins[i], OUTPUT);
    digitalWrite(digitPins[i], LOW);
  }

  randomSeed(analogRead(36));

  bleBegin();

  Serial.println("Tip: BOOT button or 's' in the Serial Monitor simulates a made shot.");
}

void loop() {
  unsigned long now = millis();

  // Keep the multiplexed displays refreshing continuously.
  refreshDisplay();

  bool startPressed = buttonPressed(
    startButton, rawStart, stableStart, startChangedAt, now
  );

  bool difficultyPressed = buttonPressed(
    difficultyButton,
    rawDifficulty,
    stableDifficulty,
    difficultyChangedAt,
    now
  );

  bool testShotPressed = buttonPressed(
    testShotButton, rawTestShot, stableTestShot, testShotChangedAt, now
  );

  // Made shot: break beam, BOOT button, or 's' in the Serial Monitor
  if (beamBroken() || testShotPressed) {
    registerMadeShot();
  }
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 's' || c == 'S') registerMadeShot();
  }

  switch (state) {

    case IDLE_FLICKER:
      shownSeconds = -1;
      shownShots = -1;
      shownRound = -1;

      if (now - lastStep >= 150) {
        lastStep = now;
        randomFlicker();
      }

      if (difficultyPressed) {
        hardMode = false;
        currentRound = 1;
        shownRound = 1;
        shownSeconds = ROUND_TIME / 1000;
        shownShots = 0;
        showDifficulty();
        Serial.println("Difficulty: NORMAL (need 6 shots per round)");
        state = DIFFICULTY_SELECTED;
      }
      break;

    case DIFFICULTY_SELECTED:
      shownRound = currentRound;
      shownSeconds = ROUND_TIME / 1000;

      if (difficultyPressed) {
        hardMode = !hardMode;
        showDifficulty();
        Serial.println(hardMode ? "Difficulty: HARD (need 10 shots per round)"
                                : "Difficulty: NORMAL (need 6 shots per round)");
      }

      if (startPressed) {
        gameCount++;          // a new game begins
        totalShots = 0;
        roundsCleared = 0;
        shownShots = 0;
        stateStart = now;
        state = STARTING;
      }
      break;

    case STARTING: {
      unsigned long elapsed = now - stateStart;

      if (elapsed < START_FLASH_TIME) {
        if ((elapsed / 100) % 2 == 0) allOn();
        else allOff();
      } else {
        showDifficulty();
        shownRound = currentRound;
        shownSeconds = ROUND_TIME / 1000;
        shownShots = 0;
        gameStart = now;
        state = PLAYING;
        Serial.print("Round ");
        Serial.print(currentRound);
        Serial.print(" starting. Target: ");
        Serial.println(targetShots());
      }
      break;
    }

    case PLAYING: {
      unsigned long elapsed = now - gameStart;

      if (elapsed >= ROUND_TIME) {
        shownSeconds = 0;
        roundPassed = (shownShots >= targetShots());
        if (roundPassed) roundsCleared++;

        allOff();
        digitalWrite(leds[roundPassed ? LED_GREEN : LED_RED], HIGH);
        digitalWrite(buzzerPin, HIGH);   // end-of-round buzzer

        stateStart = now;
        state = ROUND_RESULT;

        Serial.print("Round ");
        Serial.print(currentRound);
        Serial.print(": ");
        Serial.print(shownShots);
        Serial.print(" shots -> ");
        Serial.println(roundPassed ? "PASSED" : "FAILED");
        break;
      }

      shownSeconds = (ROUND_TIME - elapsed + 999) / 1000;
      // Difficulty LEDs stay steady during the countdown.
      break;
    }

    case ROUND_RESULT: {
      shownSeconds = 0;
      unsigned long elapsed = now - stateStart;

      if (elapsed >= BUZZ_TIME) {
        digitalWrite(buzzerPin, LOW);
      }

      if (elapsed >= RESULT_TIME) {
        digitalWrite(buzzerPin, LOW);

        if (roundPassed && currentRound < TOTAL_ROUNDS) {
          // Passed: get ready for the next round
          currentRound++;
          shownRound = currentRound;
          shownSeconds = ROUND_TIME / 1000;
          shownShots = 0;
          showDifficulty();
          Serial.print("Press START for round ");
          Serial.println(currentRound);
          state = WAIT_NEXT_ROUND;
        } else {
          // Failed, or passed the last round: game over
          gameWon = roundPassed;
          stateStart = now;
          Serial.println(gameWon ? "YOU WIN!" : "GAME OVER");
          state = GAME_END;
        }
      }
      break;
    }

    case WAIT_NEXT_ROUND:
      shownRound = currentRound;
      shownSeconds = ROUND_TIME / 1000;

      // Difficulty is locked once the game has started.
      if (startPressed) {
        shownShots = 0;
        stateStart = now;
        state = STARTING;
      }
      break;

    case GAME_END: {
      shownSeconds = 0;
      unsigned long elapsed = now - stateStart;

      if (elapsed < GAME_END_TIME) {
        // Flash green for a win, red for a loss
        allOff();
        if ((elapsed / 250) % 2 == 0) {
          digitalWrite(leds[gameWon ? LED_GREEN : LED_RED], HIGH);
        }
      } else {
        currentRound = 1;
        shownRound = 1;
        shownSeconds = ROUND_TIME / 1000;
        shownShots = 0;
        showDifficulty();
        state = DIFFICULTY_SELECTED;
      }
      break;
    }
  }

  // Report state to the phone (cheap: one short string every 100 ms)
  if (now - lastPublish >= 100) {
    lastPublish = now;
    blePublish(now);
  }

  delay(1);
}
