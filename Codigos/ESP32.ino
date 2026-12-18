#include <WiFi.h>
#include "Adafruit_MQTT.h"
#include "Adafruit_MQTT_Client.h"

// ================= CREDENCIALES EDUROAM =================
// !!! BORRA ESTOS DATOS ANTES DE ENTREGAR !!!
#define EAP_IDENTITY "****"
#define EAP_USERNAME "****"
#define EAP_PASSWORD "****"
const char* ssid = "eduroam";

// ================= DATOS DEL EQUIPO =================
#define TEAM_NAME "Arduino Alonso"
#define TEAM_ID   "3"
#define MQTT_SERVER "193.147.79.117"
#define MQTT_PORT   21883
#define TOPIC "/SETR/2026/3/"

// ================= PINES SERIAL2 =================
#define RXD2 33
#define TXD2 4

// ================= PING =================
const uint32_t PING_PERIOD_MS = 4000;
const bool     PING_SLOT_TIME = true;

// ================= MQTT =================
WiFiClient client;
Adafruit_MQTT_Client mqtt(&client, MQTT_SERVER, MQTT_PORT);
Adafruit_MQTT_Publish pub(&mqtt, TOPIC);

// ================= COLA =================
struct EventMsg {
  char cmd[24];
  uint32_t ts;
};
QueueHandle_t eventQueue;

volatile bool linkReady = false;

void sendJSON(const String &extra) {
  if (!mqtt.connected()) {
    while (mqtt.connect() != 0) {
      mqtt.disconnect();
      vTaskDelay(pdMS_TO_TICKS(500));
    }
  }
  // CORREGIDO: comillas bien escapadas
  String msg = String("{\"team_name\":\"") + TEAM_NAME +
               "\",\"id\":\"" + TEAM_ID + "\"," + extra + "}";
  pub.publish(msg.c_str());
  Serial.println("MQTT -> " + msg);
}

// ================= TAREA 1: LECTURA SERIAL2 =================
void TaskSerialReader(void *pvParameters) {
  (void) pvParameters;
  EventMsg ev;
  uint8_t idx = 0;

  for (;;) {
    while (Serial2.available() > 0) {
      char c = Serial2.read();
      if (c == '\n' || c == '\r') {
        if (idx > 0) {
          ev.cmd[idx] = '\0';
          idx = 0;
          if (strcmp(ev.cmd, "HELLO") == 0) {
            if (linkReady) Serial2.println("READY");
          } else {
            ev.ts = millis();
            if (xQueueSend(eventQueue, &ev, pdMS_TO_TICKS(100)) != pdTRUE) {
              Serial.println("AVISO: cola llena, mensaje perdido");
            }
          }
        }
      } else if (idx < sizeof(ev.cmd) - 1) {
        ev.cmd[idx++] = c;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ================= TAREA 2: WIFI + MQTT =================
void TaskMqttPublisher(void *pvParameters) {
  (void) pvParameters;
  uint32_t t0 = 0, nextPing = 0;
  bool lapActive = false;
  EventMsg ev;

  Serial.println("Conectando a eduroam...");
  WiFi.disconnect(true);
  WiFi.begin(ssid, WPA2_AUTH_PEAP, EAP_IDENTITY, EAP_USERNAME, EAP_PASSWORD);

  while (WiFi.status() != WL_CONNECTED) {
    vTaskDelay(pdMS_TO_TICKS(500));
    Serial.print(".");
  }
  Serial.println("\nWiFi eduroam conectada! IP: " + WiFi.localIP().toString());

  while (mqtt.connect() != 0) {
    mqtt.disconnect();
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  Serial.println("Broker MQTT conectado!");

  linkReady = true;

  for (;;) {
    if (!mqtt.connected()) {
      while (mqtt.connect() != 0) {
        mqtt.disconnect();
        vTaskDelay(pdMS_TO_TICKS(500));
      }
    }
    mqtt.processPackets(5);

    // ---- PING cada 4 s ----
    if (lapActive) {
      uint32_t elapsed = millis() - t0;
      while (elapsed >= nextPing) {
        sendJSON("\"action\":\"PING\",\"time\":" +
                 String(PING_SLOT_TIME ? nextPing : elapsed));
        nextPing += PING_PERIOD_MS;
      }
    }

    // ---- Eventos del Arduino ----
    if (xQueueReceive(eventQueue, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {
      String cmd = String(ev.cmd);
      Serial.println("Arduino -> " + cmd);

      if (cmd == "START") {
        t0 = ev.ts;
        lapActive = true;
        nextPing = 0;
        sendJSON("\"action\":\"START_LAP\"");
        sendJSON("\"action\":\"PING\",\"time\":0");
        nextPing = PING_PERIOD_MS;
      }
      else if (cmd == "HALT")        lapActive = false;
      else if (cmd == "LINE_LOST")   sendJSON("\"action\":\"LINE_LOST\"");
      else if (cmd == "INIT_SEARCH") sendJSON("\"action\":\"INIT_LINE_SEARCH\"");
      else if (cmd == "STOP_SEARCH") sendJSON("\"action\":\"STOP_LINE_SEARCH\"");
      else if (cmd == "LINE_FOUND")  sendJSON("\"action\":\"LINE_FOUND\"");
      else if (cmd.startsWith("OBSTACLE:"))
        sendJSON("\"action\":\"OBSTACLE_DETECTED\",\"distance\":" + cmd.substring(9));
      else if (cmd.startsWith("END_LAP:")) {
        lapActive = false;
        sendJSON("\"action\":\"END_LAP\",\"time\":" + cmd.substring(8));
      }
      else if (cmd.startsWith("END:"))
        sendJSON("\"action\":\"VISIBLE_LINE\",\"value\":" + cmd.substring(4));
      else
        Serial.println("Desconocido: " + cmd);
    }
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(9600, SERIAL_8N1, RXD2, TXD2);

  eventQueue = xQueueCreate(32, sizeof(EventMsg));

  xTaskCreatePinnedToCore(TaskSerialReader,  "SerialRx", 2048, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(TaskMqttPublisher, "MqttTx",   6144, NULL, 1, NULL, 0);
}

void loop() {
  vTaskDelete(NULL);
}
