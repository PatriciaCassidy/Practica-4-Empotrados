#include <Arduino_FreeRTOS.h>   
#include <queue.h>              
#include <FastLED.h>           

// Pines
#define TRIG_PIN 13   
#define ECHO_PIN 12   
#define PIN_IR_L A2   // Sensor infrarrojo analógico izquierdo
#define PIN_IR_M A1   // Sensor infrarrojo analógico central
#define PIN_IR_R A0   // Sensor infrarrojo analógico derecho
#define PIN_STBY 3    // HIGH habilita el driver de los motores
#define PIN_AIN1 7    // Sentido del grupo A (lado derecho): HIGH adelante
#define PIN_PWMA 5    // Velocidad PWM (0-255) del lado derecho
#define PIN_BIN1 8    // Sentido del grupo B (lado izquierdo): HIGH adelante
#define PIN_PWMB 6    // Velocidad PWM (0-255) del lado izquierdo
#define PIN_LED  4    

CRGB leds[1];   // Buffer de FastLED

// Parámetros
const bool SIN_ESP32 = false;          // true = arranca solo ; false = espera READY del ESP32

// Velocidades
const int MAX_PWM         = 255;       // Tope de PWM que se permite a una rueda
const int BASE_SPEED      = 175;       // Velocidad en recta
const int MIN_CURVE_SPEED = 95;        // Velocidad base mínima en curva muy cerrada

// Control PD + extra cuadrático para curvas cerradas
const float KP       = 0.060;          // Ganancia proporcional: giro según el error actual
const float KQ       = 0.095;          // Ganancia cuadrática: refuerza el giro cuando el error es grande
const float KD       = 0.45;           // Ganancia derivativa: frena el giro para evitar oscilaciones
const float E_FILT   = 0.30;           // Filtro paso bajo del error (peso del valor anterior)
const float D_FILT   = 0.35;           // Filtro paso bajo de la derivada (peso del valor anterior)
const float DEADBAND = 50.0;           // Zona muerta en el centro: errores pequeños se ignoran
const int   W_MIN    = 180;            // Lectura mínima de un sensor para que cuente en el cálculo de posición
const int   UMBRAL   = 400;            // Lectura normalizada a partir de la cual un sensor "ve" la línea

// Ultrasonido con parada en seco
const uint8_t STOP_CM = 13;            // Distancia (cm) a la que se decide parar por obstáculo
const unsigned long ECHO_TIMEOUT_US = 5500UL;   // Espera máxima del eco ; si no llega, "lejos"

// Búsqueda si se pierde la línea
const int SEARCH_SPEED = 95;           // Velocidad del giro sobre sí mismo al buscar la línea
const int ARC_OUT      = 135;          // Velocidad de la rueda exterior durante la recuperación
const int ARC_IN       = 0;            // Velocidad de la rueda interior durante la recuperación
const unsigned long GRACE_MS        = 180;   // Tiempo inicial hacia el último lado visto
const unsigned long LOST_CONFIRM_MS = 40;    // Tiempo sin línea antes de avisar 
const unsigned long RECOVER_MS      = 100;   // Tras reencontrar la línea, limita la velocidad este tiempo

// Calibración inicial y medida final
const int CAL_MIN[3] = {100, 100, 100};   // Lectura mínima del suelo de cada sensor L, M, R
const int CAL_MAX[3] = {700, 700, 700};   // Lectura máxima de la línea de cada sensor L, M, R
const uint16_t CAL_MS = 200;              // Tiempo quieto leyendo sensores antes de salir
const unsigned long SETTLE_MS       = 350;    // Espera tras frenar para que el coche se asiente
const unsigned long STOP_TIMEOUT_MS = 1200;   // Tiempo máximo para reunir las muestras finales
const uint8_t N_SAMPLES = 5;                  // Número de medidas de distancia para la mediana final

// Periodos de las tareas (ms)
const uint16_t FOLLOW_MS = 10;   // Periodo pedido a la tarea de seguimiento 
const uint16_t ULTRA_MS  = 40;   // Periodo de la tarea del ultrasonido

// Convierte ms a ticks redondeando hacia arriba para que la tarea siempre ceda la CPU
#define MS_TO_TICKS(ms) (((ms) + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS)

// Variables globales
enum State { WAIT_READY, CALIBRATING, RUNNING, STOPPING, STOPPED };   // Estados de la máquina de estados
volatile State state = WAIT_READY;   // Estado actual; lo leen varias tareas

unsigned long stateMs = 0, lapStartMs = 0, lapMs = 0, stopMs = 0;   // Marcas de tiempo del estado, inicio de vuelta, duración y parada
unsigned long lastHelloMs = 0, recoverUntil = 0;   // Último HELLO enviado y fin de la ventana de recuperación

int minIR[3], maxIR[3];           // Rango observado de cada sensor, usado para normalizar a 0-1000
float filtErr = 0, lastErr = 0, dErr = 0;   // Error filtrado, error anterior y derivada filtrada
int lastDir = 1, searchDir = 1;   // Último lado donde se vio la línea y dirección de búsqueda (+1 der, -1 izq)

bool lineLost = false, lostReported = false;   // Si se perdió la línea y si ya se avisó por serie
unsigned long lostMs = 0, flipMs = 0;   // Instante de la pérdida y del último cambio de sentido de búsqueda
unsigned long totalIR = 0, okIR = 0;   // Lecturas totales y lecturas con línea visible (para el % final)

uint8_t distCm = 255, closeCount = 0;   // Última distancia leída y número de lecturas seguidas cerca
uint8_t samples[N_SAMPLES];     // Muestras de distancia con el coche ya parado
uint8_t nSamples = 0;           // Cuántas muestras válidas hay

char rxBuf[16];         // Buffer para armar la línea recibida del ESP32
uint8_t rxIdx = 0;      // Posición actual de escritura en rxBuf

// Cola de longitud 1: guarda siempre la última distancia medida
struct UltraMsg {
  uint8_t dist;    // Distancia en cm 
  uint8_t close;   // Lecturas seguidas por debajo de STOP_CM
};
QueueHandle_t qUltra = NULL;   // Cola TaskUltra -> TaskFollow

// Funciones auxiliares
// Mueve los motores con signo (+ adelante, - atrás) limitando el rango
void setMotors(int l, int r) {
  l = constrain(l, -90, MAX_PWM);     // Limita izquierda: poca marcha atrás, tope hacia delante
  r = constrain(r, -90, MAX_PWM);     // Limita derecha igual
  digitalWrite(PIN_BIN1, l >= 0 ? HIGH : LOW);   // Sentido de la rueda izquierda según el signo
  analogWrite(PIN_PWMB, abs(l));                 // Velocidad de la rueda izquierda
  digitalWrite(PIN_AIN1, r >= 0 ? HIGH : LOW);   // Sentido de la rueda derecha según el signo
  analogWrite(PIN_PWMA, abs(r));                 // Velocidad de la rueda derecha
}

// Pone el LED de un color y solo refresca si el color cambia
void setLed(CRGB c) {
  static CRGB prev = CRGB::Black;   // Último color mostrado
  if (c != prev) {                  // Evita llamar a show() sin necesidad (bloquea interrupciones un instante)
    leds[0] = c;
    FastLED.show();
    prev = c;
  }
}

// Lee y normaliza un sensor IR entre 0 y 1000
int readIR(uint8_t pin, uint8_t i) {
  int v = analogRead(pin);                
  if (v < minIR[i]) minIR[i] = v;         // Amplía el mínimo observado (calibración al vuelo)
  if (v > maxIR[i]) maxIR[i] = v;         // Amplía el máximo observado
  int span = maxIR[i] - minIR[i];         // Contraste disponible entre suelo y línea
  if (span < 100) return 0;               // Sin contraste suficiente no se fía de la lectura
  return constrain((int)(((long)(v - minIR[i]) * 1000L) / span), 0, 1000);   // Escala a 0-1000
}

// Calcula la mediana ordenando el array pequeño
uint8_t medianSamples() {
  for (uint8_t i = 1; i < nSamples; i++) {   // Ordenación por inserción (válida para pocos datos)
    uint8_t key = samples[i];
    int8_t j = i - 1;
    while (j >= 0 && samples[j] > key) {
      samples[j + 1] = samples[j];
      j--;
    }
    samples[j + 1] = key;
  }
  return samples[nSamples / 2];   // El valor central descarta medidas anómalas
}

// Seguimiento (Prioridad 3) 
// Tarea principal: máquina de estados, control de línea y único escritor del puerto serie
void TaskFollow(void* pv) {
  TickType_t lastWake = xTaskGetTickCount();   // Referencia para el periodo exacto de la tarea

  for (;;) {
    unsigned long now = millis();   // Instante de esta iteración

    // 1. Esperando a que el ESP32 conecte a WiFi y MQTT
    if (state == WAIT_READY) {
      setLed(CRGB::Blue);   // Azul = esperando
      setMotors(0, 0);      // Quieto

      if (SIN_ESP32 && (now - stateMs >= 1500)) {   // Modo pruebas: arranca solo tras 1,5 s
        state = CALIBRATING;
        stateMs = now;
      } else {
        if (!SIN_ESP32 && (now - lastHelloMs >= 500)) {   // Pregunta al ESP32 cada 500 ms si está listo
          Serial.println(F("HELLO"));
          lastHelloMs = now;
        }
        while (Serial.available() > 0) {   // Lee lo que responda el ESP32
          char c = Serial.read();
          if (c == '\n' || c == '\r') {    // Fin de línea: se analiza el texto recibido
            rxBuf[rxIdx] = '\0';
            if (strstr(rxBuf, "READY") != NULL) {   // READY = WiFi y MQTT conectados
              state = CALIBRATING;
              stateMs = now;
            }
            rxIdx = 0;
          } else if (rxIdx < sizeof(rxBuf) - 1) {   // Acumula caracteres sin desbordar el buffer
            rxBuf[rxIdx++] = c;
          }
        }
      }
    }

    // 2. Pequeña lectura inicial en parado antes de salir
    else if (state == CALIBRATING) {
      setMotors(0, 0);
      readIR(PIN_IR_L, 0);             // Las lecturas actualizan el rango min/max de cada sensor
      readIR(PIN_IR_M, 1);
      readIR(PIN_IR_R, 2);

      if (now - stateMs >= CAL_MS) {   // Pasado el tiempo de lectura, empieza la vuelta
        lapStartMs = millis();         // Marca el inicio del cronómetro de vuelta
        state = RUNNING;
        Serial.println(F("START"));    // Avisa al ESP32 para publicar START_LAP y empezar los PING
      }
    }

    // 3. Frenada final y envío de resultados al ESP32
    else if (state == STOPPING) {
      setMotors(0, 0);
      UltraMsg m;

      if (now - stopMs < SETTLE_MS) {
        while (xQueueReceive(qUltra, &m, 0) == pdPASS) {}     // Descarta ecos en movimiento
      } else {
        while (nSamples < N_SAMPLES && xQueueReceive(qUltra, &m, 0) == pdPASS) {   // Guarda medidas con el coche ya quieto
          if (m.dist < 255) samples[nSamples++] = m.dist;   // Ignora lecturas sin eco
        }
      }

      if (nSamples >= N_SAMPLES || (now - stopMs >= STOP_TIMEOUT_MS)) {   // Ya hay muestras o se agotó el tiempo
        uint8_t finalDist = (nSamples > 0) ? medianSamples() : distCm;    // Distancia final real (mediana)
        float pct = (totalIR > 0) ? (okIR * 100.0) / totalIR : 100.0;     // % de lecturas con línea visible
        Serial.print(F("OBSTACLE:")); 
        Serial.println(finalDist);   // -> OBSTACLE_DETECTED con la distancia
        Serial.print(F("END_LAP:"));  
        Serial.println(lapMs);       // -> END_LAP con el tiempo de vuelta
        Serial.print(F("END:"));      
        Serial.println(pct, 2);      // -> VISIBLE_LINE con el porcentaje
        state = STOPPED;
      }
    }

    // 4. Vuelta terminada
    else if (state == STOPPED) {
      setMotors(0, 0);   // Se queda parado
    }

    // 5. Siguiendo la línea
    else if (state == RUNNING) {
      UltraMsg m;
      if (xQueueReceive(qUltra, &m, 0) == pdPASS) {   // Toma la última medida del ultrasonido sin bloquear
        distCm = m.dist;
        closeCount = m.close;
      }

      // Si detecta el obstáculo, para en seco
      if (closeCount >= 1) {         // Basta una lectura cerca para parar
        setMotors(0, 0);
        lapMs = now - lapStartMs;    // Tiempo de vuelta en el instante de la detección
        stopMs = now;
        nSamples = 0;                // Reinicia las muestras de la distancia final
        state = STOPPING;
        Serial.println(F("HALT"));   // Avisa al ESP32 para que deje de enviar PING
      } else {
        int vL = readIR(PIN_IR_L, 0);   // Lecturas normalizadas de cada sensor
        int vM = readIR(PIN_IR_M, 1);
        int vR = readIR(PIN_IR_R, 2);
        bool dL = vL > UMBRAL, dM = vM > UMBRAL, dR = vR > UMBRAL;   // Qué sensores ven la línea
        totalIR++;                      // Cuenta una lectura más para el % de línea visible

        // Caso a: línea perdida 
        if (!(dL || dM || dR)) {        // Ningún sensor ve la línea
          setLed(CRGB::Red);            // Rojo = sin línea 
          if (!lineLost) {              // Primera iteración de esta pérdida
            lineLost = true;
            lostReported = false;
            lostMs = flipMs = now;      // Marca el inicio de la pérdida
            searchDir = lastDir;        // Empieza buscando hacia el último lado visto
          }

          unsigned long lostFor = now - lostMs;   // Tiempo que lleva perdida la línea
          if (!lostReported && lostFor >= LOST_CONFIRM_MS) {   // Confirma que no es un parpadeo y avisa una sola vez
            lostReported = true;
            Serial.println(F("LINE_LOST"));    
            Serial.println(F("INIT_SEARCH"));  
          }

          if (lostFor < GRACE_MS) {   // Fase 1: arco hacia el último lado visto
            if (lastDir > 0) setMotors(ARC_OUT, ARC_IN);   // Gira a la derecha
            else             setMotors(ARC_IN, ARC_OUT);   // Gira a la izquierda
            flipMs = now;
          } else if (lostFor <= 5000) {   // Fase 2: barrido de lado a lado hasta 5 s
            if (now - flipMs >= 450) {    // Cambia el sentido del giro cada 450 ms
              searchDir = -searchDir;
              flipMs = now;
            }
            setMotors(searchDir * SEARCH_SPEED, -searchDir * SEARCH_SPEED);   // Gira sobre sí mismo
          } else {
            setMotors(0, 0);   // Pasados 5 s sin encontrarla, se detiene
          }
        }
        // Caso b: línea visible 
        else {
          setLed(CRGB::Green);   // Verde = línea detectada 
          okIR++;                // Cuenta una lectura con línea para el % final

          if (lineLost) {            // Se acaba de recuperar la línea
            if (lostReported) {     // Solo avisa si antes se avisó de la pérdida
              Serial.println(F("STOP_SEARCH"));   
              Serial.println(F("LINE_FOUND"));    
            }
            lineLost = false;
            lostReported = false;
            dErr = 0;                             // Reinicia la derivada para no dar un tirón
            recoverUntil = now + RECOVER_MS;     // Limita la velocidad un instante tras recuperarla
          }

          // Centro ponderado de la línea (-1000 izquierda, +1000 derecha)
          long wL = (vL > W_MIN) ? (vL - W_MIN) : 0;   // Peso continuo de cada sensor (0 bajo W_MIN)
          long wM = (vM > W_MIN) ? (vM - W_MIN) : 0;
          long wR = (vR > W_MIN) ? (vR - W_MIN) : 0;
          long sum = wL + wM + wR;                     // Suma de pesos para normalizar
          float err = (sum > 0) ? (float)(-1000L * wL + 1000L * wR) / sum : 0;   // Posición de la línea

          // Zona muerta suave para evitar oscilaciones en recta
          if (err > DEADBAND)       err -= DEADBAND;   // Resta el ancho de la zona (sin saltos)
          else if (err < -DEADBAND) err += DEADBAND;
          else                      err = 0;           // Dentro de la zona: sin corrección

          filtErr = E_FILT * filtErr + (1.0 - E_FILT) * err;   // Suaviza el error 
          if (filtErr < -120) lastDir = -1;        // Recuerda el lado donde se vio la línea por última vez
          else if (filtErr > 120) lastDir = 1;

          // Derivada filtrada
          dErr = D_FILT * dErr + (1.0 - D_FILT) * (filtErr - lastErr);   // Variación del error suavizada
          lastErr = filtErr;                                             // Guarda el error para la próxima

          // Giro = P + extra cuadrático en curva cerrada + D
          int turn = (int)(KP * filtErr
                         + KQ * filtErr * (abs(filtErr) / 1000.0)
                         + KD * dErr);

          // Reduce velocidad en función de la curva
          float factorCurva = min(abs(filtErr) / 1000.0, 1.0);    // 0 = recta, 1 = curva máxima
          int spd = BASE_SPEED - (int)(factorCurva * (BASE_SPEED - MIN_CURVE_SPEED));   // Velocidad según la curva
          if (now < recoverUntil && spd > MIN_CURVE_SPEED) spd = MIN_CURVE_SPEED;       // Prudencia tras recuperar la línea

          int l = spd + turn;     // Rueda izquierda: más rápida si hay que girar a la derecha
          int r = spd - turn;     // Rueda derecha
          if (l > MAX_PWM) { r -= (l - MAX_PWM); l = MAX_PWM; }   // Si una rueda se satura, traslada el exceso a la otra
          if (r > MAX_PWM) { l -= (r - MAX_PWM); r = MAX_PWM; }   // para conservar la diferencia de giro
          setMotors(l, r);
        }
      }
    }

    xTaskDelayUntil(&lastWake, MS_TO_TICKS(FOLLOW_MS));   // Duerme hasta la siguiente iteración
  }
}

// Ultrasonido (Prioridad 2)
// Mide la distancia periódicamente y la deja en la cola para TaskFollow
void TaskUltra(void* pv) {
  TickType_t lastWake = xTaskGetTickCount();   // Referencia para el periodo de la tarea
  uint8_t close = 0;                           // Contador de lecturas seguidas cerca del obstáculo

  for (;;) {
    if (state != RUNNING && state != STOPPING) {   // Solo mide durante la vuelta y la parada
      close = 0;
    } else {
      vTaskSuspendAll();            // Evita cambios de contexto durante la lectura del pulso
      digitalWrite(TRIG_PIN, LOW);  
      delayMicroseconds(2);    
      digitalWrite(TRIG_PIN, HIGH); 
      delayMicroseconds(10);   
      digitalWrite(TRIG_PIN, LOW);
      unsigned long us = pulseIn(ECHO_PIN, HIGH, ECHO_TIMEOUT_US);    // Duración del eco
      xTaskResumeAll();     // Reactiva el planificador

      UltraMsg m;
      m.dist  = (us == 0) ? 255 : min((int)(us / 58), 255);           // Microsegundos -> cm
      close   = (m.dist >= 2 && m.dist <= STOP_CM) ? close + 1 : 0;   // Cuenta lecturas cercanas válidas
      m.close = close;
      xQueueOverwrite(qUltra, &m);   // Sobrescribe para que siempre quede el dato más reciente
    }

    xTaskDelayUntil(&lastWake, MS_TO_TICKS(ULTRA_MS));   // Espera al siguiente periodo
  }
}

void setup() {
  Serial.begin(9600);   
  pinMode(TRIG_PIN, OUTPUT);   
  pinMode(ECHO_PIN, INPUT);
  pinMode(PIN_STBY, OUTPUT);      // Pines del driver de motores
  pinMode(PIN_AIN1, OUTPUT);
  pinMode(PIN_PWMA, OUTPUT);
  pinMode(PIN_BIN1, OUTPUT);
  pinMode(PIN_PWMB, OUTPUT);
  digitalWrite(PIN_STBY, HIGH);   // Habilita los motores
  setMotors(0, 0);                // Arranca parado

  for (uint8_t i = 0; i < 3; i++) {   // Carga el rango de calibración fijo en lugar de girar
    minIR[i] = CAL_MIN[i];
    maxIR[i] = CAL_MAX[i];
  }

  FastLED.addLeds<NEOPIXEL, PIN_LED>(leds, 1);   // Registra el LED RGB
  setLed(CRGB::Blue);                            // Azul = esperando al ESP32
  stateMs = millis();

  qUltra = xQueueCreate(1, sizeof(UltraMsg));   // Cola de un solo elemento para la distancia

    qUltra = xQueueCreate(1, sizeof(UltraMsg));   // Cola de un solo elemento para la distancia

  xTaskCreate(TaskFollow, "follow", 256, NULL, 3, NULL);   // Seguimiento: prioridad más alta
  xTaskCreate(TaskUltra,  "ultra",  128, NULL, 2, NULL);   // Ultrasonido: prioridad media
}

void loop() {}   // El planificador de FreeRTOS ejecuta las tareas
