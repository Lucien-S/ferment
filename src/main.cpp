// Controleur de chambre de fermentation temperee
// Nano V3 (ATmega328P, ancien bootloader) + DS18B20 + relais + MOSFET/ventilateur + encodeur + LCD I2C
//
// Cablage (veroboard) :
//   D3  - DS18B20 (DQ), pull-up 4.7k obligatoire entre DQ et VDD
//   D8  - Relais chauffage (module actif bas), contact NO vers le cable chauffant
//   D4  - Encodeur SW (bouton poussoir)
//   D5  - Encodeur CLK
//   D6  - Encodeur DT
//   D7  - MOSFET IRL8113 (Gate), via resistance serie + pull-down Gate/Source
//   A4  - I2C SDA (ecran LCD)
//   A5  - I2C SCL (ecran LCD)
//
// Parcours utilisateur :
//   1. Ecran d'accueil, appui court pour commencer
//   2. Saisie de la duree de fermentation (jours, 2 chiffres : dizaine puis unite)
//   3. Saisie de la temperature de chauffe (2 chiffres)
//   4. Mode fonctionnement : thermostat a hysteresis, chauffage + ventilateur
//      synchronises, decompte des jours ecoules
//   5. Appui long 5s  -> reinitialise le programme (retour a l'accueil)
//      Appui long 10s -> arret d'urgence immediat (coupe le chauffage)
//
// La progression (jours ecoules, consigne, run en cours) est sauvee en EEPROM
// une fois par jour, pour survivre a une coupure de courant pendant une
// fermentation qui dure plusieurs jours.

#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <EEPROM.h>

// ---------------------------------------------------------------------------
// Broches
// ---------------------------------------------------------------------------
constexpr uint8_t PIN_DS18B20 = 3;
constexpr uint8_t PIN_RELAY = 8;
constexpr uint8_t PIN_ENC_SW = 4;
constexpr uint8_t PIN_ENC_CLK = 5;
constexpr uint8_t PIN_ENC_DT = 6;
constexpr uint8_t PIN_FAN = 7;

constexpr bool RELAY_ACTIVE_LOW = true;  // vrai pour la plupart des modules relais bon marche
constexpr bool FAN_ACTIVE_LOW = false;   // MOSFET logic-level : HIGH sur la gate = ventilateur allume

// ---------------------------------------------------------------------------
// Reglages du thermostat
// ---------------------------------------------------------------------------
constexpr float SETPOINT_MIN = 15.0f;
constexpr float SETPOINT_MAX = 40.0f;
constexpr float DEFAULT_HYSTERESIS = 1.0f;

// ---------------------------------------------------------------------------
// Temporisations
// ---------------------------------------------------------------------------
constexpr unsigned long SENSOR_READ_INTERVAL_MS = 2000;
constexpr unsigned long DEBOUNCE_MS = 40;
constexpr unsigned long RESET_HOLD_MS = 5000;
constexpr unsigned long EMERGENCY_HOLD_MS = 10000;
constexpr unsigned long WELCOME_SPLASH_MS = 2000;
constexpr unsigned long MS_PER_DAY = 86400000UL;

// ---------------------------------------------------------------------------
// Persistance EEPROM (run de fermentation en cours)
// ---------------------------------------------------------------------------
struct PersistedState {
  uint16_t magic;
  float setpoint;
  uint8_t totalDays;
  uint8_t elapsedDays;
  uint8_t runActive;
};
constexpr int EEPROM_ADDR = 0;
constexpr uint16_t EEPROM_MAGIC_VALUE = 0xFE21;
PersistedState persisted;

void loadPersistedState() {
  EEPROM.get(EEPROM_ADDR, persisted);
  if (persisted.magic != EEPROM_MAGIC_VALUE) {
    persisted.magic = EEPROM_MAGIC_VALUE;
    persisted.setpoint = 24.0f;
    persisted.totalDays = 0;
    persisted.elapsedDays = 0;
    persisted.runActive = 0;
  }
}

void savePersistedState() {
  EEPROM.put(EEPROM_ADDR, persisted);
}

// ---------------------------------------------------------------------------
// Peripheriques
// ---------------------------------------------------------------------------
OneWire oneWire(PIN_DS18B20);
DallasTemperature tempSensor(&oneWire);
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ---------------------------------------------------------------------------
// Etat de l'application
// ---------------------------------------------------------------------------
enum AppState {
  STATE_WELCOME,
  STATE_SET_DAYS_TENS,
  STATE_SET_DAYS_UNITS,
  STATE_SET_TEMP_TENS,
  STATE_SET_TEMP_UNITS,
  STATE_RUNNING,
  STATE_DONE,
  STATE_EMERGENCY_STOPPED
};
AppState appState = STATE_WELCOME;
unsigned long welcomeStart = 0;

uint8_t inputDaysTens = 0;
uint8_t inputDaysUnits = 1;
uint8_t inputTempTens = 2;
uint8_t inputTempUnits = 4;

uint8_t totalDays = 0;
uint8_t elapsedDays = 0;
float setpoint = 24.0f;
unsigned long dayTickStart = 0;

float currentTemp = NAN;
bool heaterOn = false;
bool tempSensorOk = false;
unsigned long lastSensorRead = 0;

// ---------------------------------------------------------------------------
// Encodeur rotatif : rotation (quadrature) + bouton avec anti-rebond et
// detection d'appui long (reset 5s, arret d'urgence 10s)
// ---------------------------------------------------------------------------
enum ButtonEvent { BTN_NONE, BTN_SHORT_PRESS, BTN_RESET_HOLD, BTN_EMERGENCY_HOLD };

int swRawReading = HIGH;
int swStableState = HIGH;
unsigned long lastSwChange = 0;
unsigned long pressStartMillis = 0;
bool emergencyFiredThisPress = false;

ButtonEvent pollEncoderSwitch() {
  int reading = digitalRead(PIN_ENC_SW);
  if (reading != swRawReading) {
    swRawReading = reading;
    lastSwChange = millis();
  }

  ButtonEvent event = BTN_NONE;

  if (millis() - lastSwChange > DEBOUNCE_MS && swRawReading != swStableState) {
    bool wasHigh = (swStableState == HIGH);
    swStableState = swRawReading;

    if (wasHigh && swStableState == LOW) {
      pressStartMillis = millis();
      emergencyFiredThisPress = false;
    } else if (!wasHigh && swStableState == HIGH) {
      unsigned long heldFor = millis() - pressStartMillis;
      if (!emergencyFiredThisPress) {
        event = (heldFor >= RESET_HOLD_MS) ? BTN_RESET_HOLD : BTN_SHORT_PRESS;
      }
    }
  }

  // L'arret d'urgence doit se declencher immediatement, sans attendre le relachement.
  if (swStableState == LOW && !emergencyFiredThisPress &&
      millis() - pressStartMillis >= EMERGENCY_HOLD_MS) {
    emergencyFiredThisPress = true;
    event = BTN_EMERGENCY_HOLD;
  }

  return event;
}

int lastEncClkState = HIGH;

int encoderRotationStep() {
  int clkState = digitalRead(PIN_ENC_CLK);
  int step = 0;
  if (clkState != lastEncClkState && clkState == LOW) {
    step = (digitalRead(PIN_ENC_DT) != clkState) ? 1 : -1;
  }
  lastEncClkState = clkState;
  return step;
}

void adjustDigit(uint8_t &digit, int step) {
  int v = ((int)digit + step) % 10;
  if (v < 0) {
    v += 10;
  }
  digit = (uint8_t)v;
}

// ---------------------------------------------------------------------------
// Actionneurs
// ---------------------------------------------------------------------------
void setFan(bool on) {
  bool pinHigh = FAN_ACTIVE_LOW ? !on : on;
  digitalWrite(PIN_FAN, pinHigh ? HIGH : LOW);
}

void setHeater(bool on) {
  heaterOn = on;
  bool pinHigh = RELAY_ACTIVE_LOW ? !on : on;
  digitalWrite(PIN_RELAY, pinHigh ? HIGH : LOW);
  setFan(on);
}

// ---------------------------------------------------------------------------
// Thermostat a hysteresis (actif uniquement en STATE_RUNNING)
// ---------------------------------------------------------------------------
void updateControl() {
  if (!tempSensorOk) {
    setHeater(false); // securite : pas de lecture fiable, on coupe
    return;
  }
  if (heaterOn && currentTemp >= setpoint + DEFAULT_HYSTERESIS / 2.0f) {
    setHeater(false);
  } else if (!heaterOn && currentTemp <= setpoint - DEFAULT_HYSTERESIS / 2.0f) {
    setHeater(true);
  }
}

void readTemperature() {
  tempSensor.requestTemperatures();
  float t = tempSensor.getTempCByIndex(0);
  tempSensorOk = (t != DEVICE_DISCONNECTED_C);
  if (tempSensorOk) {
    currentTemp = t;
  }

  Serial.print("etat=");
  Serial.print(appState);
  Serial.print(" temp=");
  Serial.print(tempSensorOk ? String(currentTemp, 2) : "ERR");
  Serial.print(" jour=");
  Serial.print(elapsedDays);
  Serial.print("/");
  Serial.print(totalDays);
  Serial.print(" chauffage=");
  Serial.println(heaterOn ? "ON" : "OFF");
}

// Compte les jours ecoules pendant un run. Chaque verification ne porte que
// sur un intervalle d'un jour au maximum, donc le calcul reste correct meme
// apres un retournement de millis() (~49 jours).
void updateDayCounter() {
  if (millis() - dayTickStart >= MS_PER_DAY) {
    dayTickStart += MS_PER_DAY;
    elapsedDays++;
    persisted.elapsedDays = elapsedDays;
    savePersistedState();

    if (elapsedDays >= totalDays) {
      setHeater(false);
      persisted.runActive = 0;
      savePersistedState();
      appState = STATE_DONE;
    }
  }
}

// ---------------------------------------------------------------------------
// Transitions d'etat
// ---------------------------------------------------------------------------
void startRun() {
  totalDays = max((uint8_t)(inputDaysTens * 10 + inputDaysUnits), (uint8_t)1);
  setpoint = constrain((float)(inputTempTens * 10 + inputTempUnits), SETPOINT_MIN, SETPOINT_MAX);
  elapsedDays = 0;
  dayTickStart = millis();

  persisted.totalDays = totalDays;
  persisted.setpoint = setpoint;
  persisted.elapsedDays = 0;
  persisted.runActive = 1;
  savePersistedState();

  lcd.noBlink();
  appState = STATE_RUNNING;
}

void resetToWelcome() {
  setHeater(false);
  totalDays = 0;
  elapsedDays = 0;
  inputDaysTens = 0;
  inputDaysUnits = 1;
  inputTempTens = 2;
  inputTempUnits = 4;

  persisted.runActive = 0;
  savePersistedState();

  lcd.noBlink();
  welcomeStart = millis();
  appState = STATE_WELCOME;
}

void triggerEmergencyStop() {
  setHeater(false);
  persisted.runActive = 0;
  savePersistedState();
  lcd.noBlink();
  appState = STATE_EMERGENCY_STOPPED;
}

void handleShortPress() {
  switch (appState) {
    case STATE_WELCOME:
      appState = STATE_SET_DAYS_TENS;
      break;
    case STATE_SET_DAYS_TENS:
      appState = STATE_SET_DAYS_UNITS;
      break;
    case STATE_SET_DAYS_UNITS:
      appState = STATE_SET_TEMP_TENS;
      break;
    case STATE_SET_TEMP_TENS:
      appState = STATE_SET_TEMP_UNITS;
      break;
    case STATE_SET_TEMP_UNITS:
      startRun();
      break;
    case STATE_DONE:
      resetToWelcome();
      break;
    default:
      break; // STATE_RUNNING / STATE_EMERGENCY_STOPPED : appui court ignore
  }
}

// ---------------------------------------------------------------------------
// Ecran
// ---------------------------------------------------------------------------
void updateDisplay() {
  switch (appState) {
    case STATE_WELCOME:
      lcd.noBlink();
      lcd.setCursor(0, 0);
      lcd.setCursor(0, 1);
      if (millis() - welcomeStart < WELCOME_SPLASH_MS) {
        lcd.setCursor(0, 0);
        lcd.print("Bienvenue dans  ");
        lcd.setCursor(0, 1);
        lcd.print("la fermenteuse  ");
      } else {
        lcd.setCursor(0, 0);
        lcd.print("la fermenteuse  ");
        lcd.setCursor(0, 1);
        lcd.print("Press to start  ");
      }
      break;

    case STATE_SET_DAYS_TENS:
    case STATE_SET_DAYS_UNITS:
      lcd.setCursor(0, 0);
      lcd.print("Jours ferment.  ");
      lcd.setCursor(0, 1);
      lcd.print(inputDaysTens);
      lcd.print(inputDaysUnits);
      lcd.print(" jours        ");
      lcd.setCursor(appState == STATE_SET_DAYS_TENS ? 0 : 1, 1);
      lcd.blink();
      break;

    case STATE_SET_TEMP_TENS:
    case STATE_SET_TEMP_UNITS:
      lcd.setCursor(0, 0);
      lcd.print("Temp. de chauffe");
      lcd.setCursor(0, 1);
      lcd.print(inputTempTens);
      lcd.print(inputTempUnits);
      lcd.print("C             ");
      lcd.setCursor(appState == STATE_SET_TEMP_TENS ? 0 : 1, 1);
      lcd.blink();
      break;

    case STATE_RUNNING: {
      lcd.noBlink();
      lcd.setCursor(0, 0);
      lcd.print("Temp: ");
      if (tempSensorOk) {
        lcd.print(currentTemp, 1);
      } else {
        lcd.print("ERR ");
      }
      lcd.print("C ");
      lcd.print(heaterOn ? "HEAT" : "    ");
      lcd.print(" ");

      uint8_t remainingDays = totalDays - elapsedDays;
      lcd.setCursor(0, 1);
      lcd.print("Reste: ");
      if (remainingDays < 10) {
        lcd.print(" ");
      }
      lcd.print(remainingDays);
      lcd.print(" jours");
      break;
    }

    case STATE_DONE:
      lcd.noBlink();
      lcd.setCursor(0, 0);
      lcd.print("Fermentation    ");
      lcd.setCursor(0, 1);
      lcd.print("terminee !      ");
      break;

    case STATE_EMERGENCY_STOPPED:
      lcd.noBlink();
      lcd.setCursor(0, 0);
      lcd.print("ARRET URGENCE   ");
      lcd.setCursor(0, 1);
      lcd.print("Reset: 5s appui ");
      break;
  }
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(9600);

  pinMode(PIN_RELAY, OUTPUT);
  pinMode(PIN_FAN, OUTPUT);
  pinMode(PIN_ENC_SW, INPUT_PULLUP);
  pinMode(PIN_ENC_CLK, INPUT_PULLUP);
  pinMode(PIN_ENC_DT, INPUT_PULLUP);
  setHeater(false);

  tempSensor.begin();
  Serial.print("DS18B20 detectes: ");
  Serial.println(tempSensor.getDeviceCount());

  Wire.begin();
  lcd.init();
  lcd.backlight();

  loadPersistedState();
  if (persisted.runActive) {
    // Reprise apres coupure de courant : on ne perd que la progression de la
    // journee en cours, pas les jours deja completes.
    totalDays = persisted.totalDays;
    elapsedDays = persisted.elapsedDays;
    setpoint = persisted.setpoint;
    dayTickStart = millis();
    appState = (elapsedDays >= totalDays) ? STATE_DONE : STATE_RUNNING;
  } else {
    welcomeStart = millis();
    appState = STATE_WELCOME;
  }
}

void loop() {
  int step = encoderRotationStep();
  ButtonEvent event = pollEncoderSwitch();

  if (step != 0) {
    switch (appState) {
      case STATE_SET_DAYS_TENS:
        adjustDigit(inputDaysTens, step);
        break;
      case STATE_SET_DAYS_UNITS:
        adjustDigit(inputDaysUnits, step);
        break;
      case STATE_SET_TEMP_TENS:
        adjustDigit(inputTempTens, step);
        break;
      case STATE_SET_TEMP_UNITS:
        adjustDigit(inputTempUnits, step);
        break;
      default:
        break;
    }
  }

  if (event == BTN_EMERGENCY_HOLD) {
    triggerEmergencyStop();
  } else if (event == BTN_RESET_HOLD) {
    resetToWelcome();
  } else if (event == BTN_SHORT_PRESS) {
    handleShortPress();
  }

  if (millis() - lastSensorRead >= SENSOR_READ_INTERVAL_MS) {
    lastSensorRead = millis();
    readTemperature();
  }

  if (appState == STATE_RUNNING) {
    updateControl();
    updateDayCounter();
  }

  updateDisplay();
}
