#include <Arduino_FreeRTOS.h>
#include <queue.h>
#include <FastLED.h>

// ================= PINES =================
#define TRIG_PIN 13
#define ECHO_PIN 12
#define PIN_IR_L A2
#define PIN_IR_M A1
#define PIN_IR_R A0
#define PIN_STBY 3
#define PIN_AIN1 7
#define PIN_PWMA 5
#define PIN_BIN1 8
#define PIN_PWMB 6
#define PIN_LED  4

CRGB leds[1];

// ================= PARÁMETROS =================
const bool SIN_ESP32 = false;          // false = espera READY del ESP32

// Velocidades
const int MAX_PWM         = 255;
const int BASE_SPEED      = 175;  // 175
const int MIN_CURVE_SPEED = 95;

// Control PD + extra cuadrático para curvas cerradas
const float KP       = 0.060;
const float KQ       = 0.095;
const float KD       = 0.45;
const float E_FILT   = 0.30;           // Filtro paso bajo del error
const float D_FILT   = 0.35;           // Filtro paso bajo de la derivada
const float DEADBAND = 50.0;           // Zona muerta en el centro
const int   W_MIN    = 180;
const int   UMBRAL   = 400;

// Ultrasonido (parada en seco)
const uint8_t STOP_CM = 13;            // 14
const unsigned long ECHO_TIMEOUT_US = 5500UL;

// Búsqueda si se pierde la línea
const int SEARCH_SPEED = 95;
const int ARC_OUT      = 135;
const int ARC_IN       = 0;
const unsigned long GRACE_MS        = 180;
const unsigned long LOST_CONFIRM_MS = 40;
const unsigned long RECOVER_MS      = 100;

// Calibración inicial fija (sin girar) y medida final
const int CAL_MIN[3] = {100, 100, 100};
const int CAL_MAX[3] = {700, 700, 700};
const uint16_t CAL_MS = 200;
const unsigned long SETTLE_MS       = 350;
const unsigned long STOP_TIMEOUT_MS = 1200;
const uint8_t N_SAMPLES = 5;

// Periodos de las tareas (ms)
const uint16_t FOLLOW_MS = 10;
const uint16_t ULTRA_MS  = 40;

#define MS_TO_TICKS(ms) (((ms) + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS)

// ================= VARIABLES GLOBALES =================
enum State { WAIT_READY, CALIBRATING, RUNNING, STOPPING, STOPPED };
volatile State state = WAIT_READY;

unsigned long stateMs = 0, lapStartMs = 0, lapMs = 0, stopMs = 0;
unsigned long lastHelloMs = 0, recoverUntil = 0;

int minIR[3], maxIR[3];
float filtErr = 0, lastErr = 0, dErr = 0;
int lastDir = 1, searchDir = 1;

bool lineLost = false, lostReported = false;
unsigned long lostMs = 0, flipMs = 0;
unsigned long totalIR = 0, okIR = 0;

uint8_t distCm = 255, closeCount = 0;
uint8_t samples[N_SAMPLES];
uint8_t nSamples = 0;

char rxBuf[16];
uint8_t rxIdx = 0;

// Cola de longitud 1: guarda siempre la última distancia medida
struct UltraMsg {
  uint8_t dist;
  uint8_t close;
};
QueueHandle_t qUltra = NULL;

// ================= FUNCIONES AUXILIARES =================
void setMotors(int l, int r) {
  l = constrain(l, -90, MAX_PWM);
  r = constrain(r, -90, MAX_PWM);
  digitalWrite(PIN_BIN1, l >= 0 ? HIGH : LOW);
  analogWrite(PIN_PWMB, abs(l));
  digitalWrite(PIN_AIN1, r >= 0 ? HIGH : LOW);
  analogWrite(PIN_PWMA, abs(r));
}

void setLed(CRGB c) {
  static CRGB prev = CRGB::Black;
  if (c != prev) {
    leds[0] = c;
    FastLED.show();
    prev = c;
  }
}

// Lee y normaliza un sensor IR entre 0 y 1000
int readIR(uint8_t pin, uint8_t i) {
  int v = analogRead(pin);
  if (v < minIR[i]) minIR[i] = v;
  if (v > maxIR[i]) maxIR[i] = v;
  int span = maxIR[i] - minIR[i];
  if (span < 100) return 0;
  return constrain((int)(((long)(v - minIR[i]) * 1000L) / span), 0, 1000);
}

// Calcula la mediana ordenando el array pequeño
uint8_t medianSamples() {
  for (uint8_t i = 1; i < nSamples; i++) {
    uint8_t key = samples[i];
    int8_t j = i - 1;
    while (j >= 0 && samples[j] > key) {
      samples[j + 1] = samples[j];
      j--;
    }
    samples[j + 1] = key;
  }
  return samples[nSamples / 2];
}

// ================= TAREA 1: SEGUIMIENTO (PRIORIDAD 3) =================
void TaskFollow(void* pv) {
  TickType_t lastWake = xTaskGetTickCount();

  for (;;) {
    unsigned long now = millis();

    // 1. Esperando a que el ESP32 conecte a WiFi y MQTT
    if (state == WAIT_READY) {
      setLed(CRGB::Blue);
      setMotors(0, 0);

      if (SIN_ESP32 && (now - stateMs >= 1500)) {
        state = CALIBRATING;
        stateMs = now;
      } else {
        if (!SIN_ESP32 && (now - lastHelloMs >= 500)) {
          Serial.println(F("HELLO"));
          lastHelloMs = now;
        }
        while (Serial.available() > 0) {
          char c = Serial.read();
          if (c == '\n' || c == '\r') {
            rxBuf[rxIdx] = '\0';
            if (strstr(rxBuf, "READY") != NULL) {
              state = CALIBRATING;
              stateMs = now;
            }
            rxIdx = 0;
          } else if (rxIdx < sizeof(rxBuf) - 1) {
            rxBuf[rxIdx++] = c;
          }
        }
      }
    }

    // 2. Pequeña lectura inicial en parado antes de salir
    else if (state == CALIBRATING) {
      setMotors(0, 0);
      readIR(PIN_IR_L, 0);
      readIR(PIN_IR_M, 1);
      readIR(PIN_IR_R, 2);

      if (now - stateMs >= CAL_MS) {
        lapStartMs = millis();
        state = RUNNING;
        Serial.println(F("START"));
      }
    }

    // 3. Frenada final y envío de resultados al ESP32
    else if (state == STOPPING) {
      setMotors(0, 0);
      UltraMsg m;

      if (now - stopMs < SETTLE_MS) {
        while (xQueueReceive(qUltra, &m, 0) == pdPASS) {} // Descarta ecos en movimiento
      } else {
        while (nSamples < N_SAMPLES && xQueueReceive(qUltra, &m, 0) == pdPASS) {
          if (m.dist < 255) samples[nSamples++] = m.dist;
        }
      }

      if (nSamples >= N_SAMPLES || (now - stopMs >= STOP_TIMEOUT_MS)) {
        uint8_t finalDist = (nSamples > 0) ? medianSamples() : distCm;
        float pct = (totalIR > 0) ? (okIR * 100.0) / totalIR : 100.0;
        Serial.print(F("OBSTACLE:")); Serial.println(finalDist);
        Serial.print(F("END_LAP:"));  Serial.println(lapMs);
        Serial.print(F("END:"));      Serial.println(pct, 2);
        state = STOPPED;
      }
    }

    // 4. Vuelta terminada
    else if (state == STOPPED) {
      setMotors(0, 0);
    }

    // 5. Siguiendo la línea
    else if (state == RUNNING) {
      UltraMsg m;
      if (xQueueReceive(qUltra, &m, 0) == pdPASS) {
        distCm = m.dist;
        closeCount = m.close;
      }

      // Si detecta el obstáculo, para en seco
      if (closeCount >= 1) {
        setMotors(0, 0);
        lapMs = now - lapStartMs;
        stopMs = now;
        nSamples = 0;
        state = STOPPING;
        Serial.println(F("HALT"));
      } else {
        int vL = readIR(PIN_IR_L, 0);
        int vM = readIR(PIN_IR_M, 1);
        int vR = readIR(PIN_IR_R, 2);
        bool dL = vL > UMBRAL, dM = vM > UMBRAL, dR = vR > UMBRAL;
        totalIR++;

        // --- Caso A: línea perdida ---
        if (!(dL || dM || dR)) {
          setLed(CRGB::Red);
          if (!lineLost) {
            lineLost = true;
            lostReported = false;
            lostMs = flipMs = now;
            searchDir = lastDir;
          }

          unsigned long lostFor = now - lostMs;
          if (!lostReported && lostFor >= LOST_CONFIRM_MS) {
            lostReported = true;
            Serial.println(F("LINE_LOST"));
            Serial.println(F("INIT_SEARCH"));
          }

          if (lostFor < GRACE_MS) {
            if (lastDir > 0) setMotors(ARC_OUT, ARC_IN);
            else             setMotors(ARC_IN, ARC_OUT);
            flipMs = now;
          } else if (lostFor <= 5000) {
            if (now - flipMs >= 450) {
              searchDir = -searchDir;
              flipMs = now;
            }
            setMotors(searchDir * SEARCH_SPEED, -searchDir * SEARCH_SPEED);
          } else {
            setMotors(0, 0);
          }
        }
        // --- Caso B: línea visible ---
        else {
          setLed(CRGB::Green);
          okIR++;

          if (lineLost) {
            if (lostReported) {
              Serial.println(F("STOP_SEARCH"));
              Serial.println(F("LINE_FOUND"));
            }
            lineLost = false;
            lostReported = false;
            dErr = 0;
            recoverUntil = now + RECOVER_MS;
          }

          // Centro ponderado de la línea (-1000 izquierda, +1000 derecha)
          long wL = (vL > W_MIN) ? (vL - W_MIN) : 0;
          long wM = (vM > W_MIN) ? (vM - W_MIN) : 0;
          long wR = (vR > W_MIN) ? (vR - W_MIN) : 0;
          long sum = wL + wM + wR;
          float err = (sum > 0) ? (float)(-1000L * wL + 1000L * wR) / sum : 0;

          // Zona muerta suave para evitar oscilaciones en recta
          if (err > DEADBAND)       err -= DEADBAND;
          else if (err < -DEADBAND) err += DEADBAND;
          else                      err = 0;

          filtErr = E_FILT * filtErr + (1.0 - E_FILT) * err;
          if (filtErr < -120) lastDir = -1;
          else if (filtErr > 120) lastDir = 1;

          // Derivada filtrada
          dErr = D_FILT * dErr + (1.0 - D_FILT) * (filtErr - lastErr);
          lastErr = filtErr;

          // Giro = P + extra cuadrático en curva cerrada + D
          int turn = (int)(KP * filtErr
                         + KQ * filtErr * (abs(filtErr) / 1000.0)
                         + KD * dErr);

          // Reduce velocidad en función de la curva
          float factorCurva = min(abs(filtErr) / 1000.0, 1.0);
          int spd = BASE_SPEED - (int)(factorCurva * (BASE_SPEED - MIN_CURVE_SPEED));
          if (now < recoverUntil && spd > MIN_CURVE_SPEED) spd = MIN_CURVE_SPEED;

          int l = spd + turn;
          int r = spd - turn;
          if (l > MAX_PWM) { r -= (l - MAX_PWM); l = MAX_PWM; }
          if (r > MAX_PWM) { l -= (r - MAX_PWM); r = MAX_PWM; }
          setMotors(l, r);
        }
      }
    }

    xTaskDelayUntil(&lastWake, MS_TO_TICKS(FOLLOW_MS));
  }
}

// ================= TAREA 2: ULTRASONIDO (PRIORIDAD 2) =================
void TaskUltra(void* pv) {
  TickType_t lastWake = xTaskGetTickCount();
  uint8_t close = 0;

  for (;;) {
    if (state != RUNNING && state != STOPPING) {
      close = 0;
    } else {
      vTaskSuspendAll(); // Evita cambios de contexto durante la lectura del pulso
      digitalWrite(TRIG_PIN, LOW);  delayMicroseconds(2);
      digitalWrite(TRIG_PIN, HIGH); delayMicroseconds(10);
      digitalWrite(TRIG_PIN, LOW);
      unsigned long us = pulseIn(ECHO_PIN, HIGH, ECHO_TIMEOUT_US);
      xTaskResumeAll();

      UltraMsg m;
      m.dist  = (us == 0) ? 255 : min((int)(us / 58), 255);
      close   = (m.dist >= 2 && m.dist <= STOP_CM) ? close + 1 : 0;
      m.close = close;
      xQueueOverwrite(qUltra, &m);
    }

    xTaskDelayUntil(&lastWake, MS_TO_TICKS(ULTRA_MS));
  }
}

// ================= SETUP / LOOP =================
void setup() {
  Serial.begin(9600);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(PIN_STBY, OUTPUT);
  pinMode(PIN_AIN1, OUTPUT);
  pinMode(PIN_PWMA, OUTPUT);
  pinMode(PIN_BIN1, OUTPUT);
  pinMode(PIN_PWMB, OUTPUT);
  digitalWrite(PIN_STBY, HIGH);
  setMotors(0, 0);

  for (uint8_t i = 0; i < 3; i++) {
    minIR[i] = CAL_MIN[i];
    maxIR[i] = CAL_MAX[i];
  }

  FastLED.addLeds<NEOPIXEL, PIN_LED>(leds, 1);
  setLed(CRGB::Blue);
  stateMs = millis();

  qUltra = xQueueCreate(1, sizeof(UltraMsg));

  bool ok = (qUltra != NULL);
  ok &= (xTaskCreate(TaskFollow, "follow", 256, NULL, 3, NULL) == pdPASS);
  ok &= (xTaskCreate(TaskUltra,  "ultra",  128, NULL, 2, NULL) == pdPASS);

  if (!ok) {
    setLed(CRGB::Magenta);
    while (true) {}
  }
}

void loop() {}
