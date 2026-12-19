#include <WiFi.h>                      
#include "Adafruit_MQTT.h"              
#include "Adafruit_MQTT_Client.h"       

// Credenciales eduroam
#define EAP_IDENTITY "****"   // correo universidad 
#define EAP_USERNAME "****"   // correo universidad 
#define EAP_PASSWORD "****"   // Contraseña correo
const char* ssid = "eduroam"; 

// Datos de nuestro grupo
#define TEAM_NAME "Arduino Alonso"    
#define TEAM_ID   "3"                
#define MQTT_SERVER "193.147.79.117" // Dirección IP 
#define MQTT_PORT   21883            // Puerto del servidor 
#define TOPIC "/SETR/2026/3/"        // Topic donde se publican todos los mensajes

// Pines serial2
#define RXD2 33   // Pin de recepción desde el Arduino UNO
#define TXD2 4    // Pin de envío hacia el Arduino UNO

// Ping
const uint32_t PING_PERIOD_MS = 4000;   // Periodo entre PING, en ms
const bool     PING_SLOT_TIME = true;   // true: time = múltiplos exactos de 4000 ; false: ms reales

// MQTT 
WiFiClient client;            // Conexión TCP de bajo nivel sobre la WiFi
Adafruit_MQTT_Client mqtt(&client, MQTT_SERVER, MQTT_PORT);   // Cliente MQTT hacia el servidor
Adafruit_MQTT_Publish pub(&mqtt, TOPIC);                      // Publicador asociado al topic

// Cola
struct EventMsg {
  char cmd[24];    // Texto del mensaje recibido del Arduino
  uint32_t ts;     // Instante (ms) en que llegó por serie
};
QueueHandle_t eventQueue;   // Cola TaskSerialReader -> TaskMqttPublisher

volatile bool linkReady = false;   // true cuando WiFi y MQTT están listos

// Publica en MQTT el nombre, id y los campos extra recibidos
void sendJSON(const String &extra) {
  if (!mqtt.connected()) {            // Si la conexión se cayó, la recupera antes de publicar
    while (mqtt.connect() != 0) {
      mqtt.disconnect();
      vTaskDelay(pdMS_TO_TICKS(500));
    }
  }
  String msg = String("{\"team_name\":\"") + TEAM_NAME +
               "\",\"id\":\"" + TEAM_ID + "\"," + extra + "}";   // Compone el JSON completo
  pub.publish(msg.c_str());           // Envía el mensaje al servidor
  Serial.println("MQTT -> " + msg);   // Copia por el monitor serie para depurar
}

// Lectura serial2
// Lee líneas del Arduino, responde HELLO y encola el resto con su marca de tiempo
void TaskSerialReader(void *pvParameters) {
  (void) pvParameters;   
  EventMsg ev;           // Mensaje que se va montando
  uint8_t idx = 0;       

  for (;;) {
    while (Serial2.available() > 0) {   // Mientras haya caracteres del Arduino
      char c = Serial2.read();
      if (c == '\n' || c == '\r') {     // Fin de línea: el mensaje está completo
        if (idx > 0) {
          ev.cmd[idx] = '\0';
          idx = 0;
          if (strcmp(ev.cmd, "HELLO") == 0) {
            if (linkReady) Serial2.println("READY");   // Responde READY solo si WiFi y MQTT están listos
          } else {
            ev.ts = millis();   // Marca el instante exacto de llegada
            if (xQueueSend(eventQueue, &ev, pdMS_TO_TICKS(100)) != pdTRUE) {   // Pasa el mensaje a la otra tarea
              Serial.println("AVISO: cola llena, mensaje perdido");
            }
          }
        }
      } else if (idx < sizeof(ev.cmd) - 1) {   // Acumula caracteres sin desbordar el buffer
        ev.cmd[idx++] = c;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5));   // Cede la CPU 5 ms entre lecturas
  }
}

// WIFI + MQTT 
// Conecta, genera los PING y traduce los mensajes del Arduino a JSON MQTT
void TaskMqttPublisher(void *pvParameters) {
  (void) pvParameters;   
  uint32_t t0 = 0, nextPing = 0;   // Inicio de la vuelta y próximo hueco de PING (ms)
  bool lapActive = false;          // true mientras dura la vuelta
  EventMsg ev;                     // Mensaje recibido de la cola

  Serial.println("Conectando a eduroam...");
  WiFi.disconnect(true);      // Limpia cualquier conexión previa
  WiFi.begin(ssid, WPA2_AUTH_PEAP, EAP_IDENTITY, EAP_USERNAME, EAP_PASSWORD);   

  while (WiFi.status() != WL_CONNECTED) {   // Espera a obtener IP
    vTaskDelay(pdMS_TO_TICKS(500));
    Serial.print(".");
  }
  Serial.println("\nWiFi eduroam conectada! IP: " + WiFi.localIP().toString());

  while (mqtt.connect() != 0) {   // Reintenta hasta conectar con el broker
    mqtt.disconnect();
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  Serial.println("Broker MQTT conectado!");

  linkReady = true;   // Desde ahora se responde READY a los HELLO del Arduino

  for (;;) {
    if (!mqtt.connected()) {   // Reconecta si el broker cerró la conexión
      while (mqtt.connect() != 0) {
        mqtt.disconnect();
        vTaskDelay(pdMS_TO_TICKS(500));
      }
    }
    mqtt.processPackets(5);   // Atiende paquetes del broker hasta 5 ms

    // Ping cada 4 s 
    if (lapActive) {
      uint32_t elapsed = millis() - t0;   // Tiempo transcurrido desde START
      while (elapsed >= nextPing) {       // Si toca (o se pasó) el hueco de ping
        sendJSON("\"action\":\"PING\",\"time\":" +
                 String(PING_SLOT_TIME ? nextPing : elapsed));   // Publica el ping con su tiempo
        nextPing += PING_PERIOD_MS;       // Avanza al siguiente hueco de 4 s
      }
    }

    // Eventos del Arduino 
    if (xQueueReceive(eventQueue, &ev, pdMS_TO_TICKS(10)) == pdTRUE) {   // Espera hasta 10 ms un mensaje
      String cmd = String(ev.cmd);
      Serial.println("Arduino -> " + cmd);   // Traza de lo recibido

      if (cmd == "START") {         // Empieza la vuelta
        t0 = ev.ts;                 // El cronómetro parte del instante real de llegada
        lapActive = true;
        nextPing = 0;
        sendJSON("\"action\":\"START_LAP\"");           // Mensaje de inicio de vuelta
        sendJSON("\"action\":\"PING\",\"time\":0");     // Primer ping en t = 0
        nextPing = PING_PERIOD_MS;                      // El siguiente toca a los 4 s
      }
      else if (cmd == "HALT")        lapActive = false;                             // Obstáculo detectado, se deja de enviar ping
      else if (cmd == "LINE_LOST")   sendJSON("\"action\":\"LINE_LOST\"");          // Se perdió la línea
      else if (cmd == "INIT_SEARCH") sendJSON("\"action\":\"INIT_LINE_SEARCH\"");   // Empieza la búsqueda
      else if (cmd == "STOP_SEARCH") sendJSON("\"action\":\"STOP_LINE_SEARCH\"");   // Termina la búsqueda
      else if (cmd == "LINE_FOUND")  sendJSON("\"action\":\"LINE_FOUND\"");         // Línea recuperada
      else if (cmd.startsWith("OBSTACLE:"))   // Formato OBSTACLE:<cm>
        sendJSON("\"action\":\"OBSTACLE_DETECTED\",\"distance\":" + cmd.substring(9));
      else if (cmd.startsWith("END_LAP:")) {  // Formato END_LAP:<ms>
        lapActive = false;                    // La vuelta terminó
        sendJSON("\"action\":\"END_LAP\",\"time\":" + cmd.substring(8));
      }
      else if (cmd.startsWith("END:"))        // Formato END:<porcentaje>
        sendJSON("\"action\":\"VISIBLE_LINE\",\"value\":" + cmd.substring(4));
      else
        Serial.println("Desconocido: " + cmd);   // Mensaje que no encaja con ninguno
    }
  }
}

void setup() {
  Serial.begin(115200);     // Monitor serie del ESP32 
  Serial2.begin(9600, SERIAL_8N1, RXD2, TXD2);   // Enlace con el Arduino, a 9600 

  eventQueue = xQueueCreate(32, sizeof(EventMsg));   // Cola de hasta 32 mensajes pendientes

  xTaskCreatePinnedToCore(TaskSerialReader,  "SerialRx", 2048, NULL, 2, NULL, 1);   // Lector serie en el núcleo 1
  xTaskCreatePinnedToCore(TaskMqttPublisher, "MqttTx",   6144, NULL, 1, NULL, 0);   // WiFi y MQTT en el núcleo 0
}

void loop() {
  vTaskDelete(NULL);   
}
