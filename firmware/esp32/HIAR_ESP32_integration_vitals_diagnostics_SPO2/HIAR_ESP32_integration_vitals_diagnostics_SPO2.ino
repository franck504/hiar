// ============================================
// HIAR - ESP32 INTEGRATION NAVIGATION COULOIRS + VITAUX + DIAGNOSTICS + SpO2
// Fichier : HIAR_ESP32_integration_vitals_diagnostics_SPO2.ino
// Carte   : ESP32 Dev Module / ESP32-WROOM-32
// Core    : Arduino ESP32 3.x
// Baud    : 115200
//
// Navigation  : L298N + 3x HC-SR04 (Avant GPIO13/34, Gauche GPIO2/4, Droite GPIO5/16)
//               Navigation autonome par couloirs + recentrage dynamique (derive de
//               HIAR_ESP32_3US_vitals / HIAR_simulateur.html)
// Lieux       : RECEPTION (0, fond du couloir principal)
//               PHARMACY  (1, 1er couloir a gauche)
//               LABORATORY(2, 2e  couloir a gauche)
//               RADIOLOGY (3, 3e  couloir a gauche)
// Vitaux      : DS18B20 + MAX30102
// Diagnostics : Detection dynamique a chaud 1-Wire (DS18B20) + I2C ACK 0x57 (MAX30102)
//               + Etat 3x HC-SR04 + Moteurs + Position couloir via STATUS et HEALTH
// SpO2        : ESTIMATION par ratio R = (AC/DC rouge) / (AC/DC IR),
//               formule empirique, NON calibree cliniquement.
//               Lecture FIFO rouge+IR, LED 0x24, 100 Hz.
// ============================================

#include <Arduino.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "driver/gpio.h"
#include <Wire.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include "MAX30105.h"
#include "heartRate.h"
#include "mbedtls/md.h"

// Clé secrète partagée pour authentification UART (Item 16)
const char* HIAR_AUTH_KEY = "hiar_esp32_secret_key_2026";

// ============================================
// ENUMS
// ============================================

enum UsState {
  US_IDLE,
  US_WAITING_ECHO
};

enum UsIndex {
  US_FRONT = 0,
  US_LEFT  = 1,
  US_RIGHT = 2,
  US_COUNT = 3
};

enum MotionMode {
  MODE_IDLE,
  MODE_FORWARD,
  MODE_BACKWARD,
  MODE_LEFT,
  MODE_RIGHT
};

enum VitalsState {
  VITALS_IDLE,
  VITALS_ACQUIRING,
  VITALS_TEMP_WAIT,
  VITALS_DONE
};

enum Place {
  PLACE_RECEPTION = 0,
  PLACE_PHARMACY,
  PLACE_LABORATORY,
  PLACE_RADIOLOGY,
  PLACE_COUNT
};

const char* PLACE_NAMES[PLACE_COUNT] = {
  "RECEPTION", "PHARMACY", "LABORATORY", "RADIOLOGY"
};

enum NavState {
  NAV_IDLE,
  NAV_TURNING,
  NAV_DRIVING,
  NAV_ALIGN,
  NAV_ENTER_DRIVE,
  NAV_EXIT_DRIVE
};

enum OpenState {
  OS_WALL,
  OS_MAYBE_OPEN,
  OS_OPEN,
  OS_MAYBE_WALL
};

enum TurnNext {
  TN_MAIN_180,
  TN_ENTER,
  TN_EXIT_180,
  TN_EXIT_90
};

// ============================================
// BROCHAGE MOTEURS - L298N
// ============================================

const int MOTOR_A_EN  = 25;
const int MOTOR_A_IN1 = 26;
const int MOTOR_A_IN2 = 27;

const int MOTOR_B_EN  = 19;
const int MOTOR_B_IN1 = 14;
const int MOTOR_B_IN2 = 18;

// ============================================
// CAPTEURS ULTRASONS HC-SR04 (3x OBSTACLES)
// Avant  : TRIG = GPIO13, ECHO = GPIO34
// Gauche : TRIG = GPIO2,  ECHO = GPIO4
// Droite : TRIG = GPIO5,  ECHO = GPIO16
// ============================================

const int US_FRONT_TRIG = 13;
const int US_FRONT_ECHO = 34;

const int US_LEFT_TRIG  = 2;
const int US_LEFT_ECHO  = 4;

const int US_RIGHT_TRIG = 5;
const int US_RIGHT_ECHO = 16;

const unsigned long ULTRASONIC_TIMEOUT_US    = 25000;
// Un seul capteur tire a la fois (sinon les echos se melangent).
// Ordre : AVANT, GAUCHE, AVANT, DROITE. Un tir toutes les 30 ms ->
// avant mesure toutes les 60 ms, chaque cote toutes les 120 ms.
const unsigned long ULTRASONIC_INTER_PING_US = 30000;
const unsigned long GUARD_INTERVAL           = 30;
const int US_SLOT_COUNT = 4;
const int US_SLOTS[US_SLOT_COUNT] = {
  US_FRONT, US_LEFT, US_FRONT, US_RIGHT
};

// Ouverture de couloir = distance laterale superieure a SIDE_OPEN_CM.
// A regler : > (largeur couloir principal - largeur robot) et
// < (ecart mur -> fond d'un couloir lateral).
const float SIDE_OPEN_CM = 40.0f;

// Mesure laterale plus vieille que SIDE_MAX_AGE_MS = inconnue
// (ignoree, jamais prise pour une ouverture).
const unsigned long SIDE_MAX_AGE_MS = 450;

// Affiche DIST_L / DIST_R a chaque mesure laterale valide
const bool PRINT_SIDE_DIST = true;

float sideDist[2] = { -1.0f, -1.0f };       // 0 = gauche, 1 = droite
unsigned long sideMs[2] = { 0, 0 };

// ============================================
// PWM ET VITESSE
// ============================================

const int PWM_FREQ = 20000;
const int PWM_RESOLUTION = 8;

// Vitesse supposee ~20 cm/s a 50 %. ALIGN_MS depend de la vitesse :
// si vous changez ce pourcentage, recalibrez ALIGN_MS et les TURN_*.
const int MOTOR_SPEED_PERCENT = 50;
const int MOTOR_SPEED =
  (255 * MOTOR_SPEED_PERCENT) / 100;

// Mettre a true uniquement si la rotation physique du chassis est inversee
// par rapport aux commandes internes (roue A = droite au lieu de gauche).
const bool NAV_INVERT_STEERING = false;

// ============================================
// SECURITE NAVIGATION
// ============================================

const unsigned long MAX_MOVE_DURATION = 2000;

const float OBSTACLE_STOP_CM = 25.0f;
const float SIDE_OBSTACLE_CM = 25.0f;

const unsigned long MAX_DISTANCE_AGE_MS = 200;

const int MAX_INVALID_READS = 3;

const unsigned long REVERSE_PAUSE_MS = 150;

// ============================================
// MODE AUTONOME
// ============================================

bool autoMode = false;

// ============================================
// NAVIGATION ENTRE LIEUX - CONSTANTES
// ============================================

const unsigned long OPENING_CONFIRM_MS = 120;   // 2 mesures laterales consecutives 'ouvert' = couloir
const unsigned long WALL_CONFIRM_MS    = 120;   // 2 mesures 'mur' consecutives = fin d'ouverture
const unsigned long TURN_180_MS        = 1800;  // A CALIBRER
const unsigned long TURN_90_MS         = 900;   // A CALIBRER (= TURN_180_MS / 2)
// ALIGN_MS : duree d'avance (moteurs en marche) comptee depuis la
// PREMIERE mesure 'ouvert', pour centrer le robot devant le couloir.
const unsigned long ALIGN_MS           = 610;   // A CALIBRER
const unsigned long NAV_MAX_MS         = 90000;
const unsigned long NAV_RETRY_MS       = 200;
const unsigned long EXIT_MAX_MS        = 15000; // sortie de couloir : abandon apres 15 s

// Pendant la sortie d'un couloir, l'ultrason regarde le mur d'en face :
// la garde est reduite.
const float EXIT_STOP_CM = 12.0f;
const float EXIT_DONE_CM = 15.0f;

// ============================================
// RECENTRAGE (ultrasons gauche + droite)
// ============================================

const bool  CENTER_ON                 = true;
const float CENTER_DEADBAND_CM        = 5.0f;
const float CENTER_DEADBAND_MAIN_CM   = 5.0f;
const float CENTER_LOOKAHEAD_S        = 0.6f;
const unsigned long CENTER_PULSE_MS   = 200;
const unsigned long CENTER_SETTLE_MS  = 100;

// Somme gauche + droite max pour corriger (~ largeur libre du couloir
// principal = largeur couloir - largeur robot, + marge)
const float CENTER_SUM_MAX_CM = 40.0f;

// Roue lente pendant une correction, en % de MOTOR_SPEED.
const int STEER_SLOW_PERCENT = 40;

const int CENTER_HIST = 6;

int steerBias = 0;                 // -1 = vers la gauche, +1 = vers la droite
unsigned long steerUntil = 0;

unsigned long centerT = 0;
float centerErrHist[CENTER_HIST];
unsigned long centerTimeHist[CENTER_HIST];
int centerN = 0;

// ============================================
// NAVIGATION ENTRE LIEUX - ETAT
// ============================================

NavState  navState  = NAV_IDLE;
OpenState openState = OS_WALL;
TurnNext  turnNext  = TN_MAIN_180;

int currentPlace = PLACE_RECEPTION;
int targetPlace  = PLACE_RECEPTION;

int  facing = 1;              // +1 = vers le fond (Radiologie), -1 = vers la Reception
int  exitDir = 1;
bool insideCorridor = false;
bool atDestination  = true;

unsigned long openT0 = 0;
unsigned long navStartMs = 0;
unsigned long navTurnStart = 0;
unsigned long navLastTry = 0;
unsigned long turnDuration = 0;
unsigned long alignAccum = 0;   // temps d'avance cumule pendant NAV_ALIGN
unsigned long alignLast = 0;
unsigned long exitStartMs = 0;

// ============================================
// RECEPTION SERIE
// ============================================

const size_t RX_MAX = 32;

char rxBuffer[RX_MAX + 1];

size_t rxLen = 0;

bool rxDiscard = false;

// ============================================
// ULTRASON - VARIABLES ISR (MULTIPLEXAGE 3x HC-SR04)
// ============================================

volatile UsState usState = US_IDLE;
volatile int usActiveIdx = US_FRONT;
volatile int usResultIdx = US_FRONT;

volatile unsigned long usEchoStartUs = 0;
volatile unsigned long usEchoDurationUs = 0;

volatile bool usResultReady = false;
volatile bool usResultValid = false;
volatile bool usEchoStarted = false;

unsigned long usTriggerTimeUs = 0;
unsigned long lastUsTriggerUs = 0;
unsigned long lastGuardTrigger = 0;
int usSlot = 0;

// ============================================
// ETAT MOTEURS
// ============================================

MotionMode motionMode = MODE_IDLE;

unsigned long movementStartTime = 0;

bool motionPending = false;

MotionMode pendingMotion = MODE_IDLE;

unsigned long pendingSince = 0;

// ============================================
// GARDE 3x HC-SR04 (AVANT, GAUCHE, DROITE)
// ============================================

struct UltrasonicSensor {
  const char* serialPrefix;
  const char* safetyTag;
  int trigPin;
  int echoPin;
  float buffer[3];
  int bufIdx;
  int invalidCount;
  float lastRawCm;
  float lastFilteredCm;
  unsigned long lastValidMs;
  bool hasValid;
};

UltrasonicSensor usSensors[US_COUNT] = {
  {"DIST",   "FRONT", US_FRONT_TRIG, US_FRONT_ECHO, {-1.0f, -1.0f, -1.0f}, 0, 0, -1.0f, -1.0f, 0, false},
  {"DIST_L", "LEFT",  US_LEFT_TRIG,  US_LEFT_ECHO,  {-1.0f, -1.0f, -1.0f}, 0, 0, -1.0f, -1.0f, 0, false},
  {"DIST_R", "RIGHT", US_RIGHT_TRIG, US_RIGHT_ECHO, {-1.0f, -1.0f, -1.0f}, 0, 0, -1.0f, -1.0f, 0, false}
};

// ============================================
// SIGNES VITAUX - CONSTANTES
// ============================================

const int ONE_WIRE_PIN = 23;

const unsigned long SESSION_MAX_MS = 20000;

const long FINGER_MIN_IR = 15000;   // valeur mesuree : doigt pose ~28000 (a confirmer doigt retire)

const int BEATS_TARGET = 8;
const int BEATS_MIN = 5;

const float BPM_MIN = 40.0f;
const float BPM_MAX = 200.0f;

const float TEMP_MIN_C = 25.0f;
const float TEMP_MAX_C = 45.0f;

const int RECENT_SIZE = 4;

const unsigned long TEMP_CONVERSION_MS = 750;

// ============================================
// SpO2 - CONSTANTES ET ETAT
// ============================================

#define SPO2_DEBUG 1   // 1 = ligne DEBUG,spo2_R=... ; 0 = silence

const uint8_t  PPG_LED_AMPLITUDE   = 0x24;    // rouge + IR (baisser a 0x1F si saturation)
const uint32_t PPG_SATURATION      = 260000;  // ADC 18 bits ~262143
const float    SPO2_DC_ALPHA       = 0.02f;   // filtre passe-bas IIR (estimation DC)
const int      SPO2_SETTLE_SAMPLES = 100;     // ~1 s a 100 Hz, stabilisation du DC
const uint32_t SPO2_MIN_SAMPLES    = 300;     // ~3 s d'echantillons utiles
const float    SPO2_R_MIN          = 0.3f;
const float    SPO2_R_MAX          = 1.6f;
const float    SPO2_MIN_VALID      = 80.0f;

float    spo2DcRed = 0.0f;
float    spo2DcIr  = 0.0f;
bool     spo2DcInit = false;
int      spo2Settle = 0;
uint32_t spo2N = 0;
uint32_t spo2Saturated = 0;
double   spo2SumAcRed2 = 0.0;
double   spo2SumAcIr2  = 0.0;
double   spo2SumDcRed  = 0.0;
double   spo2SumDcIr   = 0.0;

// ============================================
// SIGNES VITAUX - OBJETS ET ETAT
// ============================================

OneWire oneWire(ONE_WIRE_PIN);

DallasTemperature tempSensor(&oneWire);

MAX30105 pulseSensor;

bool vitalsTempReady = false;
bool vitalsPulseReady = false;
bool pwmAReady = false;
bool pwmBReady = false;
const uint8_t MAX30102_I2C_ADDR = 0x57;

VitalsState vitalsState = VITALS_IDLE;

unsigned long vitalsSessionStart = 0;

unsigned long vitalsTempRequestMs = 0;

unsigned long vitalsLastBeatMs = 0;

bool vitalsHaveLastBeat = false;

int vitalsBeatCount = 0;

float vitalsRecent[RECENT_SIZE];

int vitalsRecentIdx = 0;
int vitalsRecentCount = 0;

// ============================================
// DECLARATIONS
// ============================================

void requestMotion(MotionMode mode);
void applyMotion(MotionMode mode);
void setMotion(MotionMode mode);
void applyForwardPwm();

void vitalsPrintReady();
void vitalsProbeSensors();
void printHealthStatus(bool probe = true);
void vitalsResetBeatData();
void vitalsStart();
void vitalsFinishAcquisition();
void vitalsPublishResult();
void vitalsCancel();
void vitalsUpdate();

bool vitalsIsBusy();

void navStop(const char* reason);
void navArrived();
void goTo(int target);
void handleNavCommand(const char* cmd);
const char* navStateLabel(NavState s);

// Seuil d'arret avant : reduit pendant la sortie d'un couloir
float currentStopCm() {
  return (navState == NAV_EXIT_DRIVE) ? EXIT_STOP_CM : OBSTACLE_STOP_CM;
}

MotionMode navTurnMode(bool turnLeft) {
  bool effectiveLeft = NAV_INVERT_STEERING ? !turnLeft : turnLeft;
  return effectiveLeft ? MODE_LEFT : MODE_RIGHT;
}

// ============================================
// ISR ULTRASONS (3x HC-SR04)
// ============================================

void IRAM_ATTR handleUltrasonicEchoISR(int idx, int echoPin) {

  unsigned long now = micros();

  if (usState != US_WAITING_ECHO || usActiveIdx != idx) {
    return;
  }

  if (gpio_get_level((gpio_num_t)echoPin) == 1) {

    usEchoStartUs = now;
    usEchoStarted = true;

  } else if (usEchoStarted) {

    usEchoDurationUs = now - usEchoStartUs;

    usResultIdx = idx;
    usResultValid = true;
    usResultReady = true;

    usEchoStarted = false;

    usState = US_IDLE;
  }
}

void IRAM_ATTR ultrasonicFrontISR() {
  handleUltrasonicEchoISR(US_FRONT, US_FRONT_ECHO);
}

void IRAM_ATTR ultrasonicLeftISR() {
  handleUltrasonicEchoISR(US_LEFT, US_LEFT_ECHO);
}

void IRAM_ATTR ultrasonicRightISR() {
  handleUltrasonicEchoISR(US_RIGHT, US_RIGHT_ECHO);
}

// ============================================
// DEMANDE ULTRASON (UN CAPTEUR A LA FOIS)
// ============================================

bool requestUltrasonic(int idx) {

  if (idx < 0 || idx >= US_COUNT) {
    return false;
  }

  if (usState != US_IDLE || usResultReady) {
    return false;
  }

  unsigned long now = micros();

  if (now - lastUsTriggerUs < ULTRASONIC_INTER_PING_US) {
    return false;
  }

  lastUsTriggerUs = now;

  noInterrupts();

  usActiveIdx = idx;
  usResultIdx = idx;
  usResultReady = false;
  usResultValid = false;
  usEchoStarted = false;

  usTriggerTimeUs = micros();

  usState = US_WAITING_ECHO;

  interrupts();

  int trigPin = usSensors[idx].trigPin;
  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(trigPin, LOW);

  return true;
}

// ============================================
// MISE A JOUR ULTRASON (TIMEOUT)
// ============================================

void updateUltrasonic() {

  if (usState == US_WAITING_ECHO &&
      micros() - usTriggerTimeUs > ULTRASONIC_TIMEOUT_US) {

    noInterrupts();

    if (usState == US_WAITING_ECHO) {

      usState = US_IDLE;

      usEchoStarted = false;

      usResultIdx = usActiveIdx;
      usResultValid = false;
      usResultReady = true;
    }

    interrupts();
  }
}

// ============================================
// RECUPERATION DISTANCE
// ============================================

bool getUltrasonicDistance(int &idx, float &dist) {

  if (!usResultReady) {
    return false;
  }

  noInterrupts();

  usResultReady = false;

  idx = usResultIdx;
  bool valid = usResultValid;
  unsigned long dur = usEchoDurationUs;

  interrupts();

  if (!valid || dur == 0) {

    dist = -1.0f;

  } else {

    dist = (dur * 0.0343f) / 2.0f;
  }

  return true;
}

// ============================================
// COMMANDE MOTEURS
// CORRECTION : TIMEOUT NON REINITIALISE
// PAR UNE COMMANDE REPETEE IDENTIQUE
// ============================================

// PWM en marche avant, avec le biais de recentrage :
// roue A = gauche, roue B = droite (inversable via NAV_INVERT_STEERING).
void applyForwardPwm() {
  int slow = (MOTOR_SPEED * STEER_SLOW_PERCENT) / 100;
  int effBias = NAV_INVERT_STEERING ? -steerBias : steerBias;

  ledcWrite(MOTOR_A_EN, effBias < 0 ? slow : MOTOR_SPEED);
  ledcWrite(MOTOR_B_EN, effBias > 0 ? slow : MOTOR_SPEED);
}

void resetUltrasonicSensor(int idx);

void setMotion(MotionMode mode) {

  // Memoriser le mode precedent avant modification.
  MotionMode previousMode = motionMode;

  // Apres/avant une rotation, les mesures laterales ne sont plus fiables
  if (mode != previousMode &&
      (mode == MODE_LEFT || mode == MODE_RIGHT ||
       previousMode == MODE_LEFT || previousMode == MODE_RIGHT)) {
    sideDist[0] = -1.0f;
    sideDist[1] = -1.0f;
    resetUltrasonicSensor(US_LEFT);
    resetUltrasonicSensor(US_RIGHT);
  }

  if (mode != MODE_FORWARD) {
    steerBias = 0;
  }

  motionPending = false;

  motionMode = mode;

  switch (mode) {

    case MODE_IDLE:

      ledcWrite(MOTOR_A_EN, 0);
      ledcWrite(MOTOR_B_EN, 0);

      digitalWrite(MOTOR_A_IN1, LOW);
      digitalWrite(MOTOR_A_IN2, LOW);

      digitalWrite(MOTOR_B_IN1, LOW);
      digitalWrite(MOTOR_B_IN2, LOW);

      break;

    case MODE_FORWARD:

      digitalWrite(MOTOR_A_IN1, HIGH);
      digitalWrite(MOTOR_A_IN2, LOW);

      digitalWrite(MOTOR_B_IN1, HIGH);
      digitalWrite(MOTOR_B_IN2, LOW);

      applyForwardPwm();

      break;

    case MODE_BACKWARD:

      digitalWrite(MOTOR_A_IN1, LOW);
      digitalWrite(MOTOR_A_IN2, HIGH);

      digitalWrite(MOTOR_B_IN1, LOW);
      digitalWrite(MOTOR_B_IN2, HIGH);

      ledcWrite(MOTOR_A_EN, MOTOR_SPEED);
      ledcWrite(MOTOR_B_EN, MOTOR_SPEED);

      break;

    case MODE_LEFT:

      digitalWrite(MOTOR_A_IN1, LOW);
      digitalWrite(MOTOR_A_IN2, HIGH);

      digitalWrite(MOTOR_B_IN1, HIGH);
      digitalWrite(MOTOR_B_IN2, LOW);

      ledcWrite(MOTOR_A_EN, MOTOR_SPEED);
      ledcWrite(MOTOR_B_EN, MOTOR_SPEED);

      break;

    case MODE_RIGHT:

      digitalWrite(MOTOR_A_IN1, HIGH);
      digitalWrite(MOTOR_A_IN2, LOW);

      digitalWrite(MOTOR_B_IN1, LOW);
      digitalWrite(MOTOR_B_IN2, HIGH);

      ledcWrite(MOTOR_A_EN, MOTOR_SPEED);
      ledcWrite(MOTOR_B_EN, MOTOR_SPEED);

      break;
  }

  // Reinitialiser le chronometre uniquement au demarrage
  // d'un mouvement ou lors d'un changement de direction.
  // Une commande repetee du meme mouvement ne le reinitialise pas.
  if (mode != MODE_IDLE && mode != previousMode) {
    movementStartTime = millis();
  }
}

// ============================================
// DISTANCE FILTREE (MEDIANE SUR 3 MESURES)
// ============================================

float computeMedian3(const float buf[3]) {

  float tmp[3];

  int n = 0;

  for (int i = 0; i < 3; i++) {

    if (buf[i] >= 0.0f) {
      tmp[n++] = buf[i];
    }
  }

  if (n == 0) return -1.0f;

  if (n == 1) return tmp[0];

  if (n == 2) {
    return (tmp[0] + tmp[1]) * 0.5f;
  }

  float a = tmp[0];
  float b = tmp[1];
  float c = tmp[2];

  if (a > b) {
    float t = a;
    a = b;
    b = t;
  }

  if (b > c) {
    float t = b;
    b = c;
    c = t;
  }

  if (a > b) {
    float t = a;
    a = b;
    b = t;
  }

  return b;
}

void resetUltrasonicSensor(int idx) {
  UltrasonicSensor &s = usSensors[idx];
  s.hasValid = false;
  s.lastRawCm = -1.0f;
  s.lastFilteredCm = -1.0f;
  s.buffer[0] = -1.0f;
  s.buffer[1] = -1.0f;
  s.buffer[2] = -1.0f;
  s.bufIdx = 0;
}

bool isSensorFresh(int idx, unsigned long maxAgeMs) {
  const UltrasonicSensor &s = usSensors[idx];
  return s.hasValid && (millis() - s.lastValidMs <= maxAgeMs);
}

bool isSensorClear(int idx, float minClearCm, unsigned long maxAgeMs = MAX_DISTANCE_AGE_MS) {
  const UltrasonicSensor &s = usSensors[idx];
  return isSensorFresh(idx, maxAgeMs) &&
         s.lastRawCm >= minClearCm &&
         s.lastFilteredCm >= minClearCm;
}

// Etat d'un cote : 1 = ouverture, 0 = mur, -1 = inconnu
// (pas de mesure, mesure perdue ou trop vieille)
int sideState(int side) {
  if (side < 0 || side > 1) return -1;
  if (sideDist[side] < 0.0f) return -1;
  if (millis() - sideMs[side] > SIDE_MAX_AGE_MS) return -1;
  return sideDist[side] > SIDE_OPEN_CM ? 1 : 0;
}

// ============================================
// GARDE OBSTACLES 3x HC-SR04 (SEQUENTIEL 4 SLOTS)
// ============================================

void updateObstacleGuards() {

  int idx = US_FRONT;
  float d = -1.0f;

  unsigned long now = millis();

  if (getUltrasonicDistance(idx, d) && idx >= 0 && idx < US_COUNT) {

    UltrasonicSensor &s = usSensors[idx];

    if (idx != US_FRONT) {

      // --- mesure laterale (GAUCHE = 0, DROITE = 1) ---
      int side = (idx == US_LEFT) ? 0 : 1;

      if (d < 0.0f) {

        s.invalidCount++;
        sideDist[side] = -1.0f;
        resetUltrasonicSensor(idx);

      } else {

        sideDist[side] = d;
        sideMs[side] = now;

        s.invalidCount = 0;
        s.lastRawCm = d;
        s.lastValidMs = now;
        s.hasValid = true;
        s.buffer[s.bufIdx] = d;
        s.bufIdx = (s.bufIdx + 1) % 3;
        s.lastFilteredCm = computeMedian3(s.buffer);

        if (PRINT_SIDE_DIST) {
          Serial.printf("%s,%.1f\n", s.serialPrefix, d);
        }
      }

    } else if (d < 0.0f) {

      s.invalidCount++;

      resetUltrasonicSensor(idx);

      if (motionMode == MODE_FORWARD) {

        setMotion(MODE_IDLE);

        Serial.println("SAFETY,SENSOR_INVALID");

      } else if (s.invalidCount == MAX_INVALID_READS) {

        Serial.println("SAFETY,SENSOR_INVALID");
      }

    } else {

      s.invalidCount = 0;

      s.lastRawCm = d;

      s.lastValidMs = now;

      s.hasValid = true;

      s.buffer[s.bufIdx] = d;

      s.bufIdx = (s.bufIdx + 1) % 3;

      s.lastFilteredCm = computeMedian3(s.buffer);

      Serial.printf(
        "%s,%.1f\n",
        s.serialPrefix,
        s.lastFilteredCm
      );

      float stopCm = currentStopCm();

      if (motionMode == MODE_FORWARD &&
          (d < stopCm ||
           s.lastFilteredCm < stopCm)) {

        setMotion(MODE_IDLE);

        Serial.printf(
          "SAFETY,OBSTACLE,%.1f\n",
          d
        );
      }
    }
  }

  now = millis();

  for (int i = 0; i < US_COUNT; i++) {

    UltrasonicSensor &s = usSensors[i];
    unsigned long maxAge = (i == US_FRONT) ? MAX_DISTANCE_AGE_MS : SIDE_MAX_AGE_MS;

    if (s.hasValid && now - s.lastValidMs > maxAge) {

      resetUltrasonicSensor(i);

      if (i != US_FRONT) {
        int side = (i == US_LEFT) ? 0 : 1;
        sideDist[side] = -1.0f;
      } else if (motionMode == MODE_FORWARD) {

        setMotion(MODE_IDLE);

        Serial.println("SAFETY,SENSOR_STALE");
      }
    }
  }

  if (now - lastGuardTrigger < GUARD_INTERVAL) {
    return;
  }

  // Tir suivant de la tournee AVANT, GAUCHE, AVANT, DROITE
  if (requestUltrasonic(US_SLOTS[usSlot])) {
    lastGuardTrigger = now;
    usSlot = (usSlot + 1) % US_SLOT_COUNT;
  }
}

// ============================================
// ETAT ACQUISITION VITAUX
// ============================================

bool vitalsIsBusy() {

  return (
    vitalsState == VITALS_ACQUIRING ||
    vitalsState == VITALS_TEMP_WAIT
  );
}

// ============================================
// SECURITE AVANT
// ============================================

bool forwardSafetyClear() {

  return isSensorClear(US_FRONT, currentStopCm(), MAX_DISTANCE_AGE_MS);
}

// ============================================
// APPLICATION MOUVEMENT
// ============================================

void applyMotion(MotionMode mode) {

  if (vitalsIsBusy()) {

    setMotion(MODE_IDLE);

    Serial.println("REJECTED,MEASURING");

    return;
  }

  if (mode == MODE_FORWARD &&
      !forwardSafetyClear()) {

    setMotion(MODE_IDLE);

    Serial.println("REJECTED,FORWARD_UNSAFE");

    return;
  }

  setMotion(mode);
}

// ============================================
// DEMANDE MOUVEMENT
// ============================================

void requestMotion(MotionMode mode) {

  if (vitalsIsBusy()) {

    Serial.println("REJECTED,MEASURING");

    return;
  }

  bool reversing =
    mode != MODE_IDLE &&
    motionMode != MODE_IDLE &&
    mode != motionMode;

  if (reversing) {

    setMotion(MODE_IDLE);

    pendingMotion = mode;

    pendingSince = millis();

    motionPending = true;

  } else {

    applyMotion(mode);
  }
}

// ============================================
// MOUVEMENT EN ATTENTE
// ============================================

void updatePendingMotion() {

  if (vitalsIsBusy()) {

    if (motionPending) {
      motionPending = false;
    }

    return;
  }

  if (motionPending &&
      millis() - pendingSince >=
      REVERSE_PAUSE_MS) {

    MotionMode m = pendingMotion;

    motionPending = false;

    applyMotion(m);
  }
}

// ============================================
// DECISION AUTONOME (3x HC-SR04, hors GOTO)
// ============================================

void decideAutonomousMotion() {

  if (!autoMode) return;

  if (navState != NAV_IDLE) return;

  if (vitalsIsBusy()) return;

  if (!isSensorFresh(US_FRONT, MAX_DISTANCE_AGE_MS)) {

    if (motionMode == MODE_FORWARD) {

      setMotion(MODE_IDLE);

      Serial.println("SAFETY,SENSOR_STALE");
    }

    return;
  }

  bool frontClear = isSensorClear(US_FRONT, OBSTACLE_STOP_CM, MAX_DISTANCE_AGE_MS);
  bool leftClear  = isSensorClear(US_LEFT, SIDE_OBSTACLE_CM, SIDE_MAX_AGE_MS);
  bool rightClear = isSensorClear(US_RIGHT, SIDE_OBSTACLE_CM, SIDE_MAX_AGE_MS);

  if (frontClear) {

    if (motionMode != MODE_FORWARD) {

      requestMotion(MODE_FORWARD);

      Serial.println("AUTO,FORWARD");
    }

  } else {

    if (leftClear && !rightClear) {

      if (motionMode != MODE_LEFT) {

        requestMotion(MODE_LEFT);

        Serial.println("AUTO,LEFT");
      }

    } else if (rightClear && !leftClear) {

      if (motionMode != MODE_RIGHT) {

        requestMotion(MODE_RIGHT);

        Serial.println("AUTO,RIGHT");
      }

    } else if (leftClear && rightClear) {

      if (usSensors[US_RIGHT].lastFilteredCm >
          usSensors[US_LEFT].lastFilteredCm + 5.0f) {

        if (motionMode != MODE_RIGHT) {

          requestMotion(MODE_RIGHT);

          Serial.println("AUTO,RIGHT_WIDER");
        }

      } else {

        if (motionMode != MODE_LEFT) {

          requestMotion(MODE_LEFT);

          Serial.println("AUTO,LEFT_PREF");
        }
      }

    } else {

      if (motionMode != MODE_IDLE) {

        setMotion(MODE_IDLE);

        Serial.println("AUTO,STOP_BOTH_BLOCKED");
      }
    }
  }
}

// ============================================
// NAVIGATION - DETECTION D'OUVERTURE
// Un vide continu de OPENING_CONFIRM_MS = couloir.
// ============================================

bool openingEvent(bool clear) {

  unsigned long now = millis();

  switch (openState) {

    case OS_WALL:
      if (clear) {
        openState = OS_MAYBE_OPEN;
        openT0 = now;
      }
      break;

    case OS_MAYBE_OPEN:
      if (!clear) {
        openState = OS_WALL;
      } else if (now - openT0 >= OPENING_CONFIRM_MS) {
        openState = OS_OPEN;
        return true;
      }
      break;

    case OS_OPEN:
      if (!clear) {
        openState = OS_MAYBE_WALL;
        openT0 = now;
      }
      break;

    case OS_MAYBE_WALL:
      if (clear) {
        openState = OS_OPEN;
      } else if (now - openT0 >= WALL_CONFIRM_MS) {
        openState = OS_WALL;
      }
      break;
  }

  return false;
}

// ============================================
// NAVIGATION - ARRET / ARRIVEE / VIRAGE
// ============================================

const char* navStateLabel(NavState s) {
  switch (s) {
    case NAV_TURNING:     return "NAV_TURNING";
    case NAV_DRIVING:     return "NAV_DRIVING";
    case NAV_ALIGN:       return "NAV_ALIGN";
    case NAV_ENTER_DRIVE: return "NAV_ENTER_DRIVE";
    case NAV_EXIT_DRIVE:  return "NAV_EXIT_DRIVE";
    default:              return "NAV_IDLE";
  }
}

void navStop(const char* reason) {

  setMotion(MODE_IDLE);

  navState = NAV_IDLE;

  Serial.printf("NAV,%s\n", reason);
}

void navArrived() {

  setMotion(MODE_IDLE);

  navState = NAV_IDLE;

  atDestination = true;

  Serial.printf("ARRIVED,%s\n", PLACE_NAMES[currentPlace]);
}

void startTurn(MotionMode m, unsigned long ms, TurnNext next) {

  setMotion(m);

  turnDuration = ms;

  turnNext = next;

  navTurnStart = millis();

  navState = NAV_TURNING;
}

// ============================================
// NAVIGATION - DEMANDE DE DESTINATION
// ============================================

void goTo(int target) {

  if (target < 0 || target >= PLACE_COUNT) return;

  if (vitalsIsBusy()) {
    Serial.println("REJECTED,MEASURING");
    return;
  }

  if (navState == NAV_TURNING) {
    Serial.println("REJECTED,TURNING");
    return;
  }

  if (target == currentPlace && atDestination) {
    navArrived();
    return;
  }

  autoMode = false;

  targetPlace = target;

  atDestination = false;

  navStartMs = millis();

  if (target == currentPlace && insideCorridor) {
    // Arret repris a l'interieur du couloir cible : finir d'entrer jusqu'au mur du fond
    navState = NAV_ENTER_DRIVE;
    Serial.printf("NAV,GO,%s\n", PLACE_NAMES[target]);
    return;
  }

  int needed = (target > currentPlace) ? 1 : -1;

  if (insideCorridor) {

    // Dans un couloir : demi-tour, sortie, puis virage vers la cible
    exitDir = needed;

    startTurn(navTurnMode(true), TURN_180_MS, TN_EXIT_180);

  } else if (needed != facing) {

    startTurn(navTurnMode(true), TURN_180_MS, TN_MAIN_180);

  } else {

    navState = NAV_DRIVING;
  }

  Serial.printf("NAV,GO,%s\n", PLACE_NAMES[target]);
}

// ============================================
// NAVIGATION - MACHINE A ETATS
// ============================================

void updateNavigation() {

  if (navState == NAV_IDLE) return;

  unsigned long now = millis();

  if (vitalsIsBusy())                { navStop("ABORT_MEASURING"); return; }
  if (now - navStartMs > NAV_MAX_MS) { navStop("TIMEOUT");         return; }

  const UltrasonicSensor &frontUs = usSensors[US_FRONT];

  // --- VIRAGE EN COURS ---
  if (navState == NAV_TURNING) {

    if (now - navTurnStart < turnDuration) return;

    setMotion(MODE_IDLE);

    switch (turnNext) {

      case TN_MAIN_180:
        facing = -facing;
        openState = (currentPlace == PLACE_RECEPTION) ? OS_WALL : OS_OPEN;
        navState = NAV_DRIVING;
        break;

      case TN_ENTER:
        insideCorridor = true;
        navState = NAV_ENTER_DRIVE;
        break;

      case TN_EXIT_180:
        exitStartMs = 0;
        navState = NAV_EXIT_DRIVE;
        break;

      case TN_EXIT_90:
        insideCorridor = false;
        facing = exitDir;
        openState = OS_OPEN;
        navState = NAV_DRIVING;
        break;
    }

    return;
  }

  // --- CENTRAGE DEVANT LE COULOIR PUIS VIRAGE A 90 ---
  if (navState == NAV_ALIGN) {

    // Compter seulement le temps ou le robot avance vraiment : une
    // mesure avant perdue coupe le moteur, ca ne doit pas decaler
    // le point de virage.
    unsigned long dtAlign = now - alignLast;
    alignLast = now;

    if (motionMode == MODE_FORWARD) alignAccum += dtAlign;

    if (alignAccum >= ALIGN_MS) {

      setMotion(MODE_IDLE);

      // couloirs a gauche a l'aller, a droite au retour
      startTurn(navTurnMode(facing == 1),
                TURN_90_MS, TN_ENTER);

      return;
    }

    if (motionMode != MODE_FORWARD && !motionPending &&
        now - navLastTry >= NAV_RETRY_MS) {

      navLastTry = now;
      requestMotion(MODE_FORWARD);
    }

    return;
  }

  // --- ENTREE DANS LE COULOIR : jusqu'au fond ---
  if (navState == NAV_ENTER_DRIVE) {

    bool endWall = frontUs.hasValid &&
                   frontUs.lastFilteredCm >= 0 &&
                   frontUs.lastFilteredCm < OBSTACLE_STOP_CM;

    if (endWall) {
      navArrived();
      return;
    }

    if (motionMode != MODE_FORWARD && !motionPending &&
        now - navLastTry >= NAV_RETRY_MS) {

      navLastTry = now;
      requestMotion(MODE_FORWARD);
    }

    return;
  }

  // --- SORTIE DU COULOIR : jusqu'au mur d'en face ---
  if (navState == NAV_EXIT_DRIVE) {

    if (exitStartMs && frontUs.hasValid &&
        frontUs.lastFilteredCm >= 0 &&
        frontUs.lastFilteredCm < EXIT_DONE_CM) {

      setMotion(MODE_IDLE);

      startTurn(navTurnMode(exitDir == 1),
                TURN_90_MS, TN_EXIT_90);

      return;
    }

    if (!exitStartMs) {

      if (motionMode != MODE_FORWARD && !motionPending &&
          now - navLastTry >= NAV_RETRY_MS) {

        navLastTry = now;
        requestMotion(MODE_FORWARD);
      }

      if (motionMode == MODE_FORWARD) exitStartMs = now;

    } else if (motionMode != MODE_FORWARD) {

      // Une mesure avant perdue a coupe le moteur : on relance.
      // On abandonne seulement apres EXIT_MAX_MS.
      if (now - exitStartMs > EXIT_MAX_MS) {

        navStop("EXIT_BLOCKED");

      } else if (!motionPending &&
                 now - navLastTry >= NAV_RETRY_MS) {

        navLastTry = now;
        requestMotion(MODE_FORWARD);
      }
    }

    return;
  }

  // --- NAV_DRIVING : couloir principal ---

  // Retour a la reception = mur du bout vu par l'ultrason
  bool endWall = frontUs.hasValid &&
                 frontUs.lastFilteredCm >= 0 &&
                 frontUs.lastFilteredCm < OBSTACLE_STOP_CM;

  if (targetPlace == PLACE_RECEPTION && facing == -1 && endWall) {
    currentPlace = PLACE_RECEPTION;
    navArrived();
    return;
  }

  // Avancer (relance si la garde ultrason a coupe)
  if (motionMode != MODE_FORWARD && !motionPending &&
      now - navLastTry >= NAV_RETRY_MS) {

    navLastTry = now;
    requestMotion(MODE_FORWARD);
  }

  // Compter les couloirs : ultrason gauche a l'aller, droit au retour.
  // Mesure inconnue (-1) : on n'en tire aucune conclusion.
  int side = sideState(facing == 1 ? 0 : 1);

  if (motionMode == MODE_FORWARD && side >= 0 &&
      openingEvent(side == 1)) {

    int np = currentPlace + facing;

    if (np >= PLACE_PHARMACY && np < PLACE_COUNT) {

      currentPlace = np;

      Serial.printf("PLACE,%s\n", PLACE_NAMES[currentPlace]);

      if (currentPlace == targetPlace) {
        // openT0 = premiere mesure 'ouvert' (debut de la detection)
        alignAccum = now - openT0;
        alignLast = now;
        navState = NAV_ALIGN;
      }
    }
  }
}

// ============================================
// RECENTRAGE DYNAMIQUE EN COULOIR
// ============================================

void centerReset() {
  centerT = 0;
  centerN = 0;
}

void updateCentering() {

  unsigned long now = millis();

  // fin d'une impulsion
  if (steerBias != 0 &&
      (now >= steerUntil || motionMode != MODE_FORWARD)) {

    steerBias = 0;

    if (motionMode == MODE_FORWARD) applyForwardPwm();
  }

  if (!CENTER_ON || motionMode != MODE_FORWARD ||
      (navState != NAV_DRIVING && navState != NAV_ENTER_DRIVE)) {

    centerReset();
    return;
  }

  // les deux cotes doivent voir un mur
  if (sideState(0) != 0 || sideState(1) != 0) {

    centerReset();
    return;
  }

  // attendre une paire de mesures fraiches
  if (sideMs[0] <= centerT || sideMs[1] <= centerT) return;

  unsigned long t = (sideMs[0] > sideMs[1]) ? sideMs[0] : sideMs[1];

  centerT = t;

  // gauche + droite = largeur libre du couloir ; plus grand =
  // bord d'ouverture, mesure faussee
  if (sideDist[0] + sideDist[1] > CENTER_SUM_MAX_CM) {

    centerN = 0;
    return;
  }

  float err = sideDist[0] - sideDist[1];   // > 0 : plus de place a gauche

  if (centerN == CENTER_HIST) {

    for (int i = 1; i < CENTER_HIST; i++) {
      centerErrHist[i - 1] = centerErrHist[i];
      centerTimeHist[i - 1] = centerTimeHist[i];
    }

    centerN--;
  }

  centerErrHist[centerN] = err;
  centerTimeHist[centerN] = t;
  centerN++;

  // tendance : variation de l'ecart sur l'historique (cm/s)
  float derr = 0.0f;

  if (centerN >= 3) {

    float dt = (centerTimeHist[centerN - 1] - centerTimeHist[0]) / 1000.0f;

    if (dt >= 0.25f) {
      derr = (centerErrHist[centerN - 1] - centerErrHist[0]) / dt;
    }
  }

  float deadband = (navState == NAV_ENTER_DRIVE) ? CENTER_DEADBAND_CM : CENTER_DEADBAND_MAIN_CM;

  if (centerN < 3 && fabsf(err) <= 2.0f * deadband) return;

  float predicted = err + derr * CENTER_LOOKAHEAD_S;

  if (fabsf(predicted) > deadband &&
      now >= steerUntil + CENTER_SETTLE_MS) {

    steerBias = (predicted > 0) ? -1 : 1;   // plus de place a gauche -> aller a gauche
    steerUntil = now + CENTER_PULSE_MS;

    applyForwardPwm();

    centerN = 0;
  }
}

// ============================================
// NAVIGATION - COMMANDES SERIE
// ============================================

int parsePlaceArg(const char* arg) {
  if (strcmp(arg, "RECEPTION") == 0 || strcmp(arg, "ACCUEIL") == 0)     return PLACE_RECEPTION;
  if (strcmp(arg, "PHARMACY")  == 0 || strcmp(arg, "PHARMACIE") == 0)   return PLACE_PHARMACY;
  if (strcmp(arg, "LABORATORY") == 0 || strcmp(arg, "LABORATOIRE") == 0) return PLACE_LABORATORY;
  if (strcmp(arg, "RADIOLOGY") == 0 || strcmp(arg, "RADIOLOGIE") == 0)  return PLACE_RADIOLOGY;
  return -1;
}

void handleNavCommand(const char* cmd) {

  if (strncmp(cmd, "GOTO,", 5) == 0) {
    int target = parsePlaceArg(cmd + 5);
    if (target >= 0) {
      goTo(target);
    } else {
      Serial.println("ERROR,UNKNOWN_GOTO");
    }
  } else if (strncmp(cmd, "SETPOS,", 7) == 0) {
    int pos = parsePlaceArg(cmd + 7);
    if (pos >= 0) {
      setMotion(MODE_IDLE);
      navState = NAV_IDLE;
      currentPlace = pos;
      targetPlace = pos;
      facing = 1;
      insideCorridor = (pos != PLACE_RECEPTION);
      atDestination = true;
      Serial.printf("PLACE,%s\n", PLACE_NAMES[currentPlace]);
    } else {
      Serial.println("ERROR,UNKNOWN_PLACE");
    }
  } else if (strcmp(cmd, "WHERE") == 0) {
    Serial.printf("PLACE,%s\n", PLACE_NAMES[currentPlace]);
  } else if (strcmp(cmd, "NAVSTOP") == 0) {
    navStop("CANCELLED");
  } else {
    Serial.println("ERROR,UNKNOWN_GOTO");
  }
}

// ============================================
// SpO2 - INIT CAPTEUR + CALCUL
// ============================================

// Initialisation MAX30102 : mode rouge + IR, 100 Hz effectifs
// (400 sps / moyenne 4), LED a PPG_LED_AMPLITUDE.
bool vitalsBeginPulse() {

  if (!pulseSensor.begin(Wire, I2C_SPEED_FAST)) {
    return false;
  }

  // powerLevel, sampleAverage, ledMode (2 = rouge+IR),
  // sampleRate, pulseWidth, adcRange
  pulseSensor.setup(PPG_LED_AMPLITUDE, 4, 2, 400, 411, 16384);

  pulseSensor.setPulseAmplitudeRed(PPG_LED_AMPLITUDE);
  pulseSensor.setPulseAmplitudeIR(PPG_LED_AMPLITUDE);
  pulseSensor.setPulseAmplitudeGreen(0);

  return true;
}

void spo2Reset() {

  spo2DcInit = false;
  spo2Settle = 0;
  spo2N = 0;
  spo2Saturated = 0;

  spo2SumAcRed2 = 0.0;
  spo2SumAcIr2  = 0.0;
  spo2SumDcRed  = 0.0;
  spo2SumDcIr   = 0.0;
}

void spo2AddSample(uint32_t red, uint32_t ir) {

  if (red >= PPG_SATURATION || ir >= PPG_SATURATION) {
    spo2Saturated++;
  }

  // Premier echantillon : initialiser le DC
  if (!spo2DcInit) {

    spo2DcRed = (float)red;
    spo2DcIr  = (float)ir;
    spo2DcInit = true;

    return;
  }

  // DC = moyenne lissee ; AC = echantillon - DC
  spo2DcRed += SPO2_DC_ALPHA * ((float)red - spo2DcRed);
  spo2DcIr  += SPO2_DC_ALPHA * ((float)ir  - spo2DcIr);

  // Laisser le DC se stabiliser avant d'accumuler
  if (spo2Settle < SPO2_SETTLE_SAMPLES) {

    spo2Settle++;

    return;
  }

  float acRed = (float)red - spo2DcRed;
  float acIr  = (float)ir  - spo2DcIr;

  spo2SumAcRed2 += (double)acRed * (double)acRed;
  spo2SumAcIr2  += (double)acIr  * (double)acIr;

  spo2SumDcRed += spo2DcRed;
  spo2SumDcIr  += spo2DcIr;

  spo2N++;
}

bool spo2Compute(float &spo2) {

  if (spo2N < SPO2_MIN_SAMPLES) return false;

  // Signal sature : mesure rejetee
  if (spo2Saturated > 0) return false;

  float acRed = (float)sqrt(spo2SumAcRed2 / (double)spo2N);
  float acIr  = (float)sqrt(spo2SumAcIr2  / (double)spo2N);

  float dcRed = (float)(spo2SumDcRed / (double)spo2N);
  float dcIr  = (float)(spo2SumDcIr  / (double)spo2N);

  if (dcRed <= 0.0f || dcIr <= 0.0f || acIr <= 0.0f) return false;

  float R = (acRed / dcRed) / (acIr / dcIr);

#if SPO2_DEBUG
  Serial.printf(
    "DEBUG,spo2_R=%.3f,n=%lu,acR=%.1f,acIR=%.1f,dcR=%.0f,dcIR=%.0f\n",
    R, (unsigned long)spo2N, acRed, acIr, dcRed, dcIr
  );
#endif

  if (R < SPO2_R_MIN || R > SPO2_R_MAX) return false;

  // Formule empirique (type Maxim) - NON calibree cliniquement
  float s = -45.060f * R * R + 30.354f * R + 94.845f;

  if (s > 100.0f) s = 100.0f;

  if (s < SPO2_MIN_VALID) return false;

  spo2 = s;

  return true;
}

// ============================================
// VITAUX - ETAT CAPTEURS
// ============================================

void vitalsPrintReady() {

  Serial.print("READY,temp=");

  Serial.print(vitalsTempReady ? 1 : 0);

  Serial.print(",pulse=");

  Serial.println(vitalsPulseReady ? 1 : 0);
}

// ============================================
// DIAGNOSTICS - SONDE DYNAMIQUE A CHAUD (OPTION B)
// ============================================

void vitalsProbeSensors() {
  // Ne jamais interrompre une acquisition de constantes en cours
  if (vitalsIsBusy()) {
    return;
  }

  // 1. Sonde 1-Wire DS18B20
  tempSensor.begin();
  tempSensor.setWaitForConversion(false);
  vitalsTempReady = (tempSensor.getDeviceCount() > 0);

  // 2. Sonde ACK I2C MAX30102 (adresse 0x57)
  Wire.beginTransmission(MAX30102_I2C_ADDR);
  bool pulseAck = (Wire.endTransmission() == 0);

  if (pulseAck) {
    if (!vitalsPulseReady) {
      vitalsPulseReady = vitalsBeginPulse();
    }
  } else {
    vitalsPulseReady = false;
  }
}

const char* motionModeLabel(MotionMode mode) {
  switch (mode) {
    case MODE_FORWARD:  return "FWD";
    case MODE_BACKWARD: return "BWD";
    case MODE_LEFT:     return "LEFT";
    case MODE_RIGHT:    return "RIGHT";
    default:            return "IDLE";
  }
}

void printHealthStatus(bool probe) {
  if (probe) {
    vitalsProbeSensors();
  }

  bool usFrontHealthy = isSensorFresh(US_FRONT, 2000) &&
                        (usSensors[US_FRONT].invalidCount < MAX_INVALID_READS);
  bool usLeftHealthy  = isSensorFresh(US_LEFT, 2000) &&
                        (usSensors[US_LEFT].invalidCount < MAX_INVALID_READS);
  bool usRightHealthy = isSensorFresh(US_RIGHT, 2000) &&
                        (usSensors[US_RIGHT].invalidCount < MAX_INVALID_READS);

  Serial.printf(
    "HEALTH,temp=%d,pulse=%d,us=%d,dist=%.1f,us_l=%d,dist_l=%.1f,us_r=%d,dist_r=%.1f,motors=%d,mode=%s,place=%s,nav=%s\n",
    vitalsTempReady ? 1 : 0,
    vitalsPulseReady ? 1 : 0,
    usFrontHealthy ? 1 : 0,
    usFrontHealthy ? usSensors[US_FRONT].lastFilteredCm : -1.0f,
    usLeftHealthy ? 1 : 0,
    usLeftHealthy ? usSensors[US_LEFT].lastFilteredCm : -1.0f,
    usRightHealthy ? 1 : 0,
    usRightHealthy ? usSensors[US_RIGHT].lastFilteredCm : -1.0f,
    (pwmAReady && pwmBReady) ? 1 : 0,
    motionModeLabel(motionMode),
    PLACE_NAMES[currentPlace],
    navStateLabel(navState)
  );
}

// ============================================
// VITAUX - RESET BATTEMENTS (+ SpO2)
// ============================================

void vitalsResetBeatData() {

  vitalsHaveLastBeat = false;

  vitalsLastBeatMs = 0;

  vitalsBeatCount = 0;

  vitalsRecentIdx = 0;

  vitalsRecentCount = 0;

  // La SpO2 repart de zero avec les battements
  spo2Reset();
}

// ============================================
// VITAUX - DEMARRAGE
// ============================================

void vitalsStart() {

  if (!vitalsTempReady && !vitalsPulseReady) {

    Serial.println("ERROR,NO_SENSOR");

    return;
  }

  // Vider le FIFO pour ne pas traiter d'echantillons perimes
  if (vitalsPulseReady) {
    pulseSensor.clearFIFO();
  }

  vitalsResetBeatData();

  vitalsState = VITALS_ACQUIRING;

  vitalsSessionStart = millis();

  Serial.println("STATE,RUNNING");
}

// ============================================
// VITAUX - PUBLICATION RESULTAT
// ============================================

void vitalsPublishResult() {

  bool tempOk = false;

  float t = 0.0f;

  if (vitalsTempReady) {

    t = tempSensor.getTempCByIndex(0);

    tempOk =
      (t != DEVICE_DISCONNECTED_C) &&
      t >= TEMP_MIN_C &&
      t <= TEMP_MAX_C;
  }

  bool bpmOk = false;

  float bpm = 0.0f;

  if (vitalsPulseReady &&
      vitalsBeatCount >= BEATS_MIN &&
      vitalsRecentCount > 0) {

    float sum = 0.0f;

    for (int i = 0; i < vitalsRecentCount; i++) {
      sum += vitalsRecent[i];
    }

    bpm = sum / vitalsRecentCount;

    bpmOk =
      bpm >= BPM_MIN &&
      bpm <= BPM_MAX;
  }

  float spo2 = 0.0f;

  bool spo2Ok = vitalsPulseReady && spo2Compute(spo2);

  Serial.print("RESULT,temperature_c=");

  if (tempOk) {
    Serial.print(t, 1);
  } else {
    Serial.print("NA");
  }

  Serial.print(",heart_rate_bpm=");

  if (bpmOk) {
    Serial.print((int)(bpm + 0.5f));
  } else {
    Serial.print("NA");
  }

  Serial.print(",spo2_percent=");

  if (spo2Ok) {
    Serial.println((int)(spo2 + 0.5f));
  } else {
    Serial.println("NA");
  }

  Serial.println("STATE,DONE");

  // L'état DONE sera remis à IDLE
  // au prochain cycle de vitalsUpdate().
  vitalsState = VITALS_DONE;
}

// ============================================
// VITAUX - FIN ACQUISITION CARDIAQUE
// ============================================

void vitalsFinishAcquisition() {

  if (vitalsState != VITALS_ACQUIRING) {
    return;
  }

  if (vitalsTempReady) {

    // Conversion DS18B20 non bloquante
    tempSensor.setWaitForConversion(false);

    tempSensor.requestTemperatures();

    vitalsTempRequestMs = millis();

    vitalsState = VITALS_TEMP_WAIT;

  } else {

    // Pas de température disponible.
    // Publier BPM/SpO2 si exploitables, sinon NA.
    vitalsPublishResult();
  }
}

// ============================================
// VITAUX - ANNULATION
// ============================================

void vitalsCancel() {

  if (vitalsIsBusy()) {

    vitalsState = VITALS_IDLE;

    Serial.println("STATE,IDLE");

  } else {

    vitalsState = VITALS_IDLE;
  }
}

// ============================================
// VITAUX - MISE A JOUR NON BLOQUANTE
// ============================================

void vitalsUpdate() {

  // Fin de cycle : DONE -> IDLE
  if (vitalsState == VITALS_DONE) {

    vitalsState = VITALS_IDLE;

    return;
  }

  if (vitalsState == VITALS_IDLE) {
    return;
  }

  unsigned long now = millis();

  // ----------------------------------------
  // PHASE 1 : ACQUISITION CARDIAQUE + SpO2
  // ----------------------------------------

  if (vitalsState == VITALS_ACQUIRING) {

    // Timeout de la phase cardiaque uniquement
    if (now - vitalsSessionStart >=
        SESSION_MAX_MS) {

      vitalsFinishAcquisition();

      return;
    }

    if (vitalsPulseReady) {

      // Lecture FIFO : rouge + IR synchronises
      pulseSensor.check();

      while (pulseSensor.available()) {

        uint32_t red = pulseSensor.getFIFORed();
        uint32_t ir  = pulseSensor.getFIFOIR();

        pulseSensor.nextSample();

        if ((long)ir < FINGER_MIN_IR) {

          // Aucun doigt : éliminer battements et SpO2
          // sans remettre à zéro le chronomètre.
          vitalsResetBeatData();

          continue;
        }

        spo2AddSample(red, ir);

        if (checkForBeat((int32_t)ir)) {

          if (vitalsHaveLastBeat) {

            float bpm =
              60000.0f /
              (float)(now - vitalsLastBeatMs);

            if (bpm >= BPM_MIN && bpm <= BPM_MAX) {

              vitalsRecent[vitalsRecentIdx] = bpm;

              vitalsRecentIdx =
                (vitalsRecentIdx + 1) % RECENT_SIZE;

              if (vitalsRecentCount < RECENT_SIZE) {
                vitalsRecentCount++;
              }

              vitalsBeatCount++;
            }
          }

          vitalsLastBeatMs = now;

          vitalsHaveLastBeat = true;

          if (vitalsBeatCount >= BEATS_TARGET) {

            vitalsFinishAcquisition();

            return;
          }
        }
      }
    }

    // Si MAX30102 absent :
    // attente jusqu'au timeout global.
    return;
  }

  // ----------------------------------------
  // PHASE 2 : ATTENTE CONVERSION TEMPERATURE
  // ----------------------------------------

  if (vitalsState == VITALS_TEMP_WAIT) {

    // Le timeout global de 20 secondes ne doit
    // plus interrompre cette conversion.
    if (now - vitalsTempRequestMs >=
        TEMP_CONVERSION_MS) {

      vitalsPublishResult();

      return;
    }
  }
}

// ============================================
// COMMANDES SERIE
// ============================================

void handleAuthChallenge(const char* nonce) {
  char cleanNonce[16];
  size_t len = 0;
  while (nonce[len] && nonce[len] != '\r' && nonce[len] != '\n' && nonce[len] != ' ' && len < 15) {
    cleanNonce[len] = nonce[len];
    len++;
  }
  cleanNonce[len] = '\0';

  byte hmacResult[32];
  mbedtls_md_context_t ctx;
  mbedtls_md_type_t md_type = MBEDTLS_MD_SHA256;

  mbedtls_md_init(&ctx);
  mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(md_type), 1);
  mbedtls_md_hmac_starts(&ctx, (const unsigned char*)HIAR_AUTH_KEY, strlen(HIAR_AUTH_KEY));
  mbedtls_md_hmac_update(&ctx, (const unsigned char*)cleanNonce, strlen(cleanNonce));
  mbedtls_md_hmac_finish(&ctx, hmacResult);
  mbedtls_md_free(&ctx);

  Serial.print("AUTH,");
  for (int i = 0; i < 32; i++) {
    if (hmacResult[i] < 0x10) Serial.print("0");
    Serial.print(hmacResult[i], HEX);
  }
  Serial.println();
}

// ============================================
// SECURITE : DUREE MAX D'UN MOUVEMENT MANUEL
// (desactivee pendant une navigation couloirs)
// ============================================

void checkMoveTimeout() {

  if (motionMode == MODE_IDLE) return;

  if (navState != NAV_IDLE) return;

  if (millis() - movementStartTime >= MAX_MOVE_DURATION) {

    setMotion(MODE_IDLE);

    autoMode = false;

    Serial.println("SAFETY,MOVE_TIMEOUT");
  }
}

void manualMotion(MotionMode m) {

  autoMode = false;

  if (navState != NAV_IDLE) {
    navStop("MANUAL_OVERRIDE");
  }

  requestMotion(m);
}

void processCommand(const char* raw) {

  char buf[RX_MAX + 1];

  size_t n = strlen(raw);

  if (n > RX_MAX) {
    n = RX_MAX;
  }

  size_t j = 0;

  for (size_t i = 0; i < n; i++) {

    char c = raw[i];

    if (c >= 'a' && c <= 'z') {
      c -= 32;
    }

    buf[j++] = c;
  }

  buf[j] = '\0';

  size_t start = 0;

  size_t end = j;

  while (start < end &&
         (buf[start] == ' ' ||
          buf[start] == '\t')) {
    start++;
  }

  while (end > start &&
         (buf[end - 1] == ' ' ||
          buf[end - 1] == '\t')) {
    end--;
  }

  buf[end] = '\0';

  const char* cmd = buf + start;

  // ----------------------------------------
  // AUTH (Authentification UART HMAC-SHA256 - Item 16)
  // ----------------------------------------

  if (strncmp(cmd, "AUTH,", 5) == 0) {
    handleAuthChallenge(cmd + 5);
    return;
  }

  // ----------------------------------------
  // STOP / S
  // ----------------------------------------

  if (strcmp(cmd, "STOP") == 0 || strcmp(cmd, "S") == 0) {

    autoMode = false;

    if (navState != NAV_IDLE) {
      navStop("STOPPED");
    }

    setMotion(MODE_IDLE);

    motionPending = false;

    vitalsCancel();

    Serial.println("ACK,STOP");

    return;
  }

  // ----------------------------------------
  // MEASURE / VITALS,START / VITALS,CANCEL
  // ----------------------------------------

  if (strcmp(cmd, "MEASURE") == 0) {

    if (navState != NAV_IDLE ||
        motionMode != MODE_IDLE ||
        motionPending ||
        autoMode) {

      Serial.println("ERROR,ROBOT_BUSY");

      return;
    }

    if (vitalsIsBusy() ||
        vitalsState == VITALS_DONE) {

      Serial.println("ERROR,BUSY");

      return;
    }

    vitalsStart();

    return;
  }

  if (strcmp(cmd, "VITALS,START") == 0) {

    if (navState != NAV_IDLE) {
      navStop("ABORT_MEASURING");
    }

    autoMode = false;

    setMotion(MODE_IDLE);

    motionPending = false;

    if (vitalsIsBusy() ||
        vitalsState == VITALS_DONE) {

      Serial.println("ERROR,BUSY");

      return;
    }

    vitalsStart();

    return;
  }

  if (strcmp(cmd, "VITALS,CANCEL") == 0) {

    vitalsCancel();

    return;
  }

  // ----------------------------------------
  // STATUS (re-sonde a chaud + PLACE + READY + HEALTH)
  // ----------------------------------------

  if (strcmp(cmd, "STATUS") == 0) {

    vitalsProbeSensors();

    Serial.printf("PLACE,%s\n", PLACE_NAMES[currentPlace]);

    vitalsPrintReady();

    printHealthStatus(false);

    return;
  }

  // ----------------------------------------
  // HEALTH (diagnostic capteurs complet)
  // ----------------------------------------

  if (strcmp(cmd, "HEALTH") == 0) {

    printHealthStatus();

    return;
  }

  // ----------------------------------------
  // PING
  // ----------------------------------------

  if (strcmp(cmd, "PING") == 0) {

    Serial.println("PONG");

    return;
  }

  // ----------------------------------------
  // NAVIGATION COULOIRS (GOTO, SETPOS, WHERE, NAVSTOP)
  // ----------------------------------------

  if (strncmp(cmd, "GOTO,", 5) == 0 ||
      strncmp(cmd, "SETPOS,", 7) == 0 ||
      strcmp(cmd, "WHERE") == 0 ||
      strcmp(cmd, "NAVSTOP") == 0) {

    handleNavCommand(cmd);

    return;
  }

  // ----------------------------------------
  // COMMANDES INTERDITES PENDANT MESURE
  // ----------------------------------------

  if (vitalsIsBusy()) {

    if (strcmp(cmd, "FORWARD") == 0 || strcmp(cmd, "F") == 0 ||
        strcmp(cmd, "BACKWARD") == 0 || strcmp(cmd, "B") == 0 ||
        strcmp(cmd, "LEFT") == 0 || strcmp(cmd, "L") == 0 ||
        strcmp(cmd, "RIGHT") == 0 || strcmp(cmd, "R") == 0 ||
        strcmp(cmd, "AUTO_ON") == 0 || strcmp(cmd, "AUTO,ON") == 0) {

      Serial.println("REJECTED,MEASURING");

      return;
    }
  }

  // ----------------------------------------
  // FORWARD / F
  // ----------------------------------------

  if (strcmp(cmd, "FORWARD") == 0 || strcmp(cmd, "F") == 0) {

    if (navState != NAV_IDLE) {
      navStop("MANUAL_OVERRIDE");
    }

    if (!forwardSafetyClear()) {

      autoMode = false;
      setMotion(MODE_IDLE);

      Serial.println("REJECTED,FORWARD_UNSAFE");

      return;
    }

    manualMotion(MODE_FORWARD);

    Serial.printf(
      "ACK,FORWARD,%d\n",
      MOTOR_SPEED_PERCENT
    );
  }

  // ----------------------------------------
  // BACKWARD / B
  // ----------------------------------------

  else if (strcmp(cmd, "BACKWARD") == 0 || strcmp(cmd, "B") == 0) {

    manualMotion(MODE_BACKWARD);

    Serial.printf(
      "ACK,BACKWARD,%d\n",
      MOTOR_SPEED_PERCENT
    );
  }

  // ----------------------------------------
  // LEFT / L
  // ----------------------------------------

  else if (strcmp(cmd, "LEFT") == 0 || strcmp(cmd, "L") == 0) {

    manualMotion(MODE_LEFT);

    Serial.printf(
      "ACK,LEFT,%d\n",
      MOTOR_SPEED_PERCENT
    );
  }

  // ----------------------------------------
  // RIGHT / R
  // ----------------------------------------

  else if (strcmp(cmd, "RIGHT") == 0 || strcmp(cmd, "R") == 0) {

    manualMotion(MODE_RIGHT);

    Serial.printf(
      "ACK,RIGHT,%d\n",
      MOTOR_SPEED_PERCENT
    );
  }

  // ----------------------------------------
  // AUTO ON
  // ----------------------------------------

  else if (strcmp(cmd, "AUTO_ON") == 0 || strcmp(cmd, "AUTO,ON") == 0) {

    if (navState != NAV_IDLE) {
      navStop("MANUAL_OVERRIDE");
    }

    autoMode = true;

    Serial.println("ACK,AUTO_ON");
  }

  // ----------------------------------------
  // AUTO OFF
  // ----------------------------------------

  else if (strcmp(cmd, "AUTO_OFF") == 0 || strcmp(cmd, "AUTO,OFF") == 0) {

    autoMode = false;

    setMotion(MODE_IDLE);

    Serial.println("ACK,AUTO_OFF");
  }

  // ----------------------------------------
  // COMMANDE INCONNUE
  // ----------------------------------------

  else {

    setMotion(MODE_IDLE);

    Serial.printf("REJECTED,%s\n", cmd);
  }
}

// ============================================
// RECEPTION SERIE - PARSER UNIQUE
// ============================================

void handleSerial() {

  while (Serial.available() > 0) {

    char c = (char)Serial.read();

    if (c == '\n' || c == '\r') {

      if (rxDiscard) {

        rxDiscard = false;

        rxLen = 0;

      } else if (rxLen > 0) {

        rxBuffer[rxLen] = '\0';

        processCommand(rxBuffer);

        rxLen = 0;
      }

    } else if (!rxDiscard) {

      if (rxLen < RX_MAX) {

        rxBuffer[rxLen++] = c;

      } else {

        rxLen = 0;

        rxDiscard = true;

        setMotion(MODE_IDLE);

        Serial.println("REJECTED,OVERFLOW");
      }
    }
  }
}

// ============================================
// SETUP
// ============================================

void setup() {

  Serial.begin(115200);

  delay(300);

  // ----------------------------------------
  // MOTEURS
  // ----------------------------------------

  pinMode(MOTOR_A_IN1, OUTPUT);
  pinMode(MOTOR_A_IN2, OUTPUT);

  pinMode(MOTOR_B_IN1, OUTPUT);
  pinMode(MOTOR_B_IN2, OUTPUT);

  pwmAReady =
    ledcAttach(
      MOTOR_A_EN,
      PWM_FREQ,
      PWM_RESOLUTION
    );

  pwmBReady =
    ledcAttach(
      MOTOR_B_EN,
      PWM_FREQ,
      PWM_RESOLUTION
    );

  // ----------------------------------------
  // 3x HC-SR04 (AVANT, GAUCHE, DROITE)
  // ----------------------------------------

  for (int i = 0; i < US_COUNT; i++) {
    pinMode(usSensors[i].trigPin, OUTPUT);
    pinMode(usSensors[i].echoPin, INPUT);
    digitalWrite(usSensors[i].trigPin, LOW);
  }

  attachInterrupt(
    digitalPinToInterrupt(US_FRONT_ECHO),
    ultrasonicFrontISR,
    CHANGE
  );

  attachInterrupt(
    digitalPinToInterrupt(US_LEFT_ECHO),
    ultrasonicLeftISR,
    CHANGE
  );

  attachInterrupt(
    digitalPinToInterrupt(US_RIGHT_ECHO),
    ultrasonicRightISR,
    CHANGE
  );

  // ----------------------------------------
  // DS18B20
  // ----------------------------------------

  tempSensor.begin();

  tempSensor.setWaitForConversion(false);

  vitalsTempReady =
    tempSensor.getDeviceCount() > 0;

  // ----------------------------------------
  // MAX30102 (+ SpO2 : mode rouge + IR)
  // ----------------------------------------

  Wire.begin();

  vitalsPulseReady = vitalsBeginPulse();

  // ----------------------------------------
  // INITIALISATION ETAT
  // ----------------------------------------

  setMotion(MODE_IDLE);

  vitalsState = VITALS_IDLE;

  // ----------------------------------------
  // INFORMATIONS DEMARRAGE
  // ----------------------------------------

  Serial.println();

  Serial.println("================================");

  Serial.println("HIAR INTEGRATION NAV + VITAUX + SpO2");

  Serial.println("================================");

  Serial.printf(
    "PWM A ready: %d | PWM B ready: %d\n",
    pwmAReady,
    pwmBReady
  );

  Serial.printf(
    "Motor speed: %d%% (PWM %d/255 @ %d Hz)\n",
    MOTOR_SPEED_PERCENT,
    MOTOR_SPEED,
    PWM_FREQ
  );

  Serial.printf(
    "Max move duration: %lu ms\n",
    MAX_MOVE_DURATION
  );

  Serial.printf(
    "Obstacle stop: Avant %.0f cm | Cotes %.0f cm\n",
    OBSTACLE_STOP_CM,
    SIDE_OBSTACLE_CM
  );

  Serial.printf(
    "HC-SR04 AVANT  TRIG: GPIO%d, ECHO: GPIO%d\n",
    US_FRONT_TRIG,
    US_FRONT_ECHO
  );

  Serial.printf(
    "HC-SR04 GAUCHE TRIG: GPIO%d, ECHO: GPIO%d\n",
    US_LEFT_TRIG,
    US_LEFT_ECHO
  );

  Serial.printf(
    "HC-SR04 DROITE TRIG: GPIO%d, ECHO: GPIO%d\n",
    US_RIGHT_TRIG,
    US_RIGHT_ECHO
  );

  Serial.printf(
    "DS18B20: GPIO%d ready=%d | MAX30102 ready=%d\n",
    ONE_WIRE_PIN,
    vitalsTempReady,
    vitalsPulseReady
  );

  Serial.printf(
    "SpO2: estimation R/IR, LED=0x%02X, debug=%d\n",
    PPG_LED_AMPLITUDE,
    SPO2_DEBUG
  );

  Serial.println("Mode: MANUEL (GOTO,<LIEU> pour navigation couloirs, AUTO_ON pour eviter obstacles)");

  Serial.println(
    "Commandes: GOTO,RECEPTION|PHARMACY|LABORATORY|RADIOLOGY WHERE NAVSTOP SETPOS,<LIEU> F B L R S AUTO_ON AUTO_OFF MEASURE STATUS HEALTH PING"
  );

  Serial.printf("PLACE,%s\n", PLACE_NAMES[currentPlace]);
  vitalsPrintReady();
  printHealthStatus(false);
  Serial.println("BOOT,OK");
}

// ============================================
// LOOP
// ============================================

void loop() {

  handleSerial();

  updateUltrasonic();

  updateObstacleGuards();

  updatePendingMotion();

  checkMoveTimeout();

  updateNavigation();

  updateCentering();

  decideAutonomousMotion();

  // ----------------------------------------
  // ACQUISITION VITAUX
  // ----------------------------------------

  vitalsUpdate();
}
