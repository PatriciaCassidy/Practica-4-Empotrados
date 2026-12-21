# Práctica 4: Follow Line  
**Asignatura:** Sistemas Empotrados y de Tiempo Real  
**Equipo:** Arduino Alonso (grupo 3)  
**Hecho por:** Patricia Cassidy Ancillo y Jade Sánchez Iglesias  

## 1. Introducción y objetivos de la práctica  
Para esta práctica hemos tenido que programar un coche robot, el cual debe recorrer un circuito siguiendo una línea lo más rápido posible, sin salirse, y para que informe de todo lo que ocurre durante la vuelta a través de mensajes MQTT.  

Los objetivos de esta práctica son:  
+ Seguir la línea con la mayor velocidad posible sin salirse del circuito.  
+ Comunicar el estado de la vuelta por MQTT a un servidor del laboratorio.  
+ Comunicar el Arduino UNO con el ESP32 por puerto serie.   
+ Si el coche llega a perder la línea, debe buscarla de nuevo y avisar de ello.
+ Detectar un obstáculo al final del circuito y pararse entre los 5 y 8 centímetros del obstáculo.
+ Mostrar el LED de color verde cuando algún sensor vea la línea y en color rojo cuando no la vea.

En este blog tratamos de cómo hemos resuelto la arquitectura, el protocolo serie, el control de seguimiento, el uso de FreeRTOS y las funcionalidades implementables.
Antes de comenzar con el desarrollo de la práctica, cabe mencionar que una decisión de diseño importante fue usar los sensores infrarrojos como sensores analógicos, para poder aprovechar todo su rango y no solo un umbral. Esto nos permite calcular la posición de la línea de forma continua y corregir de forma suave.

## 2. Arquitectura general  
Hemos dividido el trabajo entre las dos placas de la siguiente forma:  
**Arduino UNO:**  
+   Sensores IR
+   Ultrasonido
+   Motores y LED
+   Control y máquina de estados
+   FreeRTOS (2 tareas)

**ESP32-CAM:**    
+   Wifi  
+   Cliente MQTT  
+   Cronómetro de la vuelta
+   Mensajes PING
+   FreeRTOS (2 tareas)
     
La razón por la cual hemos elegido este reparto de arquitectura es que el seguimiento de línea debe tener prioridad sobre el envío de mensajes. Si el Arduino solo manda mensajes cortos de texto por serie, nunca pierde tiempo construyendo JSON ni esperando a la red. Por eso, todo lo relacionado con el Wifi, MQTT y los PING lo hace el ESP32, el cual es otro procesador y no llega a interferir con el control.

## 3. Protocolo de comunicación por el puerto serie  
Entre las dos placas usamos un protocolo basado en texto.  
### Mensajes del Arduino al ESP32  
| Mensaje serie  | Cuándo se envía | Mensaje MQTT que publica el ESP32 |
| ------------- | ------------- | ------------------------------------ |
| `HELLO`  | Cada 500 ms mientras el coche espera  |   El ESP32 responde `READY`    |
| `START`  | Al empezar la vuelta  |  `START_LAP` y un primer `PING`con `time` 0   |
| `LINE_LOST`  | Se pierde la línea  |   `LINE_LOST`    |
| `INIT_SEARCH`  | Empieza la búsqueda de la línea  |  `INIT_LINE_SEARCH`    |
| `STOP_SEARCH`  | Se recupera la línea  |   `STOP_LINE_SEARCH`    |
| `LINE_FOUND`  | Se recupera la línea  |   `LINE_FOUND`    |
| `HALT`  | Se detecta el obstáculo  |   El ESP32 deja de enviar PING    |
| `OBSTACLE:<cm>`  | Coche ya parado  |   `OBSTACLE_DETECTED` con `distance`    |
| `END_LAP:<ms>`  | Fin de la vuelta  |   `END_LAP` con `time`    |
| `END:<porcentaje>`  | Fin de la vuelta  |   `VISIBLE_LINE` con `value`    |   
  
### Mensaje del ESP32 al Arduino   
| Mensaje serie  | Significado |
| ------------- | ------------- |
| `READY`  | Wifi y MQTT están conectados. El coche puede empezar a moverse  | 

Se nos pide que el coche nunca debe empezar la vuelta si no hay Wifi y una conexión con el servidor MQTT. Para que esto se cumpla, la placa Arduino debe preguntar `HELLO` cada 500 ms mientras está en espera (a este periodo de tiempo le hemos asignado a la LED que se ponga de color azul, para así poder distinguir si el coche había hecho la conexión o si había algún problema de conexión), y el ESP32 solo responde `READY`cuando ya tiene Wifi y MQTT. De este modo, el orden en que arranque cada placa da igual.  

## 4. Mensajes MQTT  
Todos los mensajes se publican en el topic `/SETR/2026/3/` con este formato JSON:
```python  
{"team_name": "Arduino Alonso", "id": "3", "action": "START_LAP"}  
```  
Los mensajes que llevan datos añaden un campo (`time`, `distance` o `value`).  

Hemos implementado todos los mensajes, tanto los obligatorios como los opcionales: `START_LAP`, `END_LAP`, `OBSTACLE_DETECTED`, `LINE_LOST`, `PING`, `INIT_LINE_SEARCH`, `STOP_LINE_SEARCH`, `LINE_FOUND` y `VISIBLE_LINE`.   
### Los PING cada 4 segundos exactos  
Los PING los genera el ESP32. La razón por la que lo genera ESP32 y no ARduino es debido a la precisión del reloj. La librería de FreeRTOS para el Arduino UNO usa el watchdog como fuente del tick, y este es un oscilador interno menos preciso que el del ESP32. Por eso el ESP32 lleva el cronómetro de la vuelta:  
+ Al recibir `START`, anota el instante como origen de tiempos y envía un primer PING con `time` igual a 0.  
+ A partir de ahí, publica un `PING` cada 4000 ms, con time igual a 4000, 8000, 12000...  
+ Cuando llega `HALT` o `END_LAP`, deja de enviar PING.  
Así no hay PING intermedios ni derivas acumuladas, y el envío de PING no compite con el seguimiento de la línea. 

### Tiempo de vuelta y porcentaje de línea visible  
+ El tiempo de vuelta (`END_LAP`) lo mide el Arduino con `millis()`: desde que envía START hasta el instante exacto en que detecta el obstáculo, no hasta que publica el mensaje.
+ El porcentaje de línea visible (`VISIBLE_LINE`) es la proporción de lecturas de los sensores en las que al menos uno de ellos veía la línea, con dos decimales.


## 5. FreeRTOS: tareas, prioridades y periodos  
Hemos usado FreeRTOS en las dos placas. Los motivos son los que vimos en clase: abstraer el tiempo, tener un diseño modular y aprovechar el tiempo ocioso de la CPU. Además, FreeRTOS es *preemptive* y reparte la CPU por prioridades, así que el control de la línea (crítico) nunca espera a tareas lentas o bloqueantes como el ultrasonido, el WiFi o MQTT. Cada hilo de ejecución es una **tarea**, y las creamos con `xTaskCreate(función, nombre, pila, parámetros, prioridad, handle)`.
 
### 5.1 Arduino UNO: 2 tareas y 1 cola
 
| Tarea | Prioridad | Periodo pedido | Periodo real | Pila | Qué hace |
| --- | --- | --- | --- | --- | --- |
| `TaskFollow` | 3 (alta) | 10 ms | 15 ms (1 tick) | 256 | Máquina de estados, lectura de IR, control, LED, y es la única que escribe en `Serial` |
| `TaskUltra` | 2 (media) | 40 ms | 45 ms (3 ticks) | 128 | Dispara el HC-SR04, mide el eco y deja la distancia en la cola |
 
**El periodo real no es el pedido.** En la librería de FreeRTOS para AVR el tick sale del watchdog y se configura en saltos (15 ms, 30 ms, 60 ms...). Con el tick de 15 ms, la macro `MS_TO_TICKS` redondea hacia arriba: 10 ms pasan a 1 tick (15 ms) y 40 ms a 3 ticks (45 ms). Redondear hacia arriba garantiza que la tarea siempre se bloquea y cede la CPU. Se puede comprobar imprimiendo `portTICK_PERIOD_MS` por el monitor serie.
 
**Estados de las tareas.** Con `xTaskDelayUntil` cada tarea pasa a *Blocked* hasta que se cumple su periodo; entonces vuelve a *Ready* y el planificador la ejecuta si es la de mayor prioridad. Cuando las dos están bloqueadas corre la tarea *idle* de FreeRTOS. Se usa `xTaskDelayUntil` y no `delay`, porque mantiene la fase del periodo aunque la ejecución dure un tiempo variable.
 
Ejemplo de un periodo de 45 ms (3 ticks):
 
```
tick 0  (0 ms)   : Follow y Ultra listas -> corre Follow (prio 3) -> se bloquea
                   corre Ultra (prio 2): mide (<= 5,5 ms) -> escribe en la cola -> se bloquea
                   idle
tick 1  (15 ms)  : Follow
tick 2  (30 ms)  : Follow
tick 3  (45 ms)  : Follow, luego Ultra
```
 
**Por qué `vTaskSuspendAll()` durante `pulseIn`.** Medir el eco es medir microsegundos. Si Follow (prioridad mayor) interrumpiera en mitad de la medida, el tiempo que pasa ejecutándose se sumaría al eco y la distancia saldría falsa. Por eso se suspende el planificador mientras dura la medida. El coste es que Follow puede retrasarse como máximo lo que tarda `pulseIn` (tope `ECHO_TIMEOUT_US` = 5,5 ms), menos que su periodo de 15 ms. Las interrupciones siguen activas, así que el tick no se pierde.
 
**Comunicación entre tareas.** Usamos una cola de longitud 1 (`qUltra`) con `xQueueOverwrite` en el productor y `xQueueReceive` con timeout 0 en el consumidor. Follow nunca espera al ultrasonido: si no hay dato nuevo conserva el último, y si hay, siempre es el más reciente.
 
**Sin mutex.** Solo `TaskFollow` escribe en `Serial`, así que no hay acceso concurrente y no hace falta proteger el puerto. La variable `state` es `volatile` porque la leen las dos tareas, y la escribe solo Follow.
 
**Limitación asumida.** FreeRTOS no tiene concepto de *deadline* incumplido; habría que implementarlo. Nosotros no medimos si Follow se pasa de su periodo, y lo dejamos como mejora.
 
### 5.2 ESP32-CAM: 2 tareas fijadas a núcleos distintos y 1 cola
 
| Tarea | Núcleo | Prioridad | Pila | Qué hace |
| --- | --- | --- | --- | --- |
| `TaskSerialReader` | 1 | 2 | 2048 | Lee `Serial2`, monta líneas, responde `READY` a `HELLO` y encola el resto con su marca de tiempo |
| `TaskMqttPublisher` | 0 | 1 | 6144 | Conecta a eduroam y al broker, genera los PING y traduce cada evento a JSON MQTT |
 
En el ESP32 usamos `xTaskCreatePinnedToCore`, que es `xTaskCreate` más un parámetro para elegir el núcleo. Separamos las tareas porque la parte de red puede bloquearse (reconexiones con esperas de 500 ms, `processPackets`, `publish`). Si lo hiciera todo la misma tarea, dejaría de leer el puerto serie mientras tanto y podría perder bytes del Arduino. La parte de WiFi/MQTT va en el núcleo 0, donde corre el stack WiFi del ESP32.
 
La cola (`eventQueue`, 32 elementos) guarda el texto y `millis()` del instante en que llegó cada mensaje. Con esa marca, `START` fija el origen de tiempos en el momento real de llegada y no cuando termina el publish, que depende de la red.
 
### 5.3 Enlace serie entre las placas (UART)
 
Según lo visto en clase, UART usa solo dos líneas (TX y RX) conectadas en cruz (TX de una placa con RX de la otra), es **asíncrona** (sin reloj común) y por eso la velocidad se acuerda al inicio: si no coincide se corrompen los datos. Ambas placas usan **9600 baudios** (`Serial.begin(9600)` en el Arduino y `Serial2.begin(9600, SERIAL_8N1, RXD2, TXD2)` en el ESP32). En serie 1 símbolo = 1 bit, así que 9600 baudios son 9600 bit/s.
 
Con 8N1 cada byte ocupa 10 bits (inicio + 8 datos + parada), es decir, unos 1,04 ms por byte:
 
| Mensaje | Bytes (con `\n`) | Tiempo en el cable (aprox.) |
| --- | --- | --- |
| `LINE_LOST` + `INIT_SEARCH` | 10 + 12 = 22 | 23 ms |
| `STOP_SEARCH` + `LINE_FOUND` | 12 + 11 = 23 | 24 ms |
| `OBSTACLE:7` + `END_LAP:12345` + `END:92.50` | 11 + 14 + 10 = 35 | 36 ms |
 
El buffer de transmisión de `Serial` en el Arduino es de 64 bytes y se vacía por interrupciones, así que estas ráfagas caben enteras y `Serial.println` vuelve casi al instante. Por eso Follow puede enviar los mensajes sin frenar el control.
 
El switch S1 de la placa de expansión debe estar en `CAM` para que funcione el enlace serie con el ESP32 y en `UPLOAD` para cargar el programa en el Arduino.
 
### 5.4 MQTT
 
MQTT es un protocolo publicador/suscriptor sobre TCP/IP, ligero y pensado para hardware con pocos recursos. Todo pasa por un **broker** (`193.147.79.117:21883`). Nuestro ESP32 actúa solo como **publisher** y todos los mensajes van al topic `/SETR/2026/3/`. Para comprobar lo publicado usamos desde el laboratorio un suscriptor:
 
```bash
mosquitto_sub -v -h 193.147.79.117 -p 21883 -t /SETR/2026/3/
```
 
En cuanto a calidad de servicio, la librería Adafruit publica por defecto con QoS 0 (*at most one*, sin garantía de entrega). Si se pierde un mensaje no se reenvía, y por eso comprobamos siempre con el suscriptor que llegan todos.

## 6. Control del seguimiento de línea: ¿usamos un PID?  

## 7. Pérdida de línea y búsqueda  

## 8. Detección del obstáculo y distancia final  

## 9. Máquina de estados y LED  

## 10. Problemas encontrados y cómo los resolvimos  

## 11. Conclusiones  
Lo que más nos ha enseñado esta práctica es que repartir bien el trabajo entre las placas simplifica mucho el diseño, y que los detalles de tiempo, el tick de FreeRTOS, el reloj de cada placa y el orden de los mensajes, importan tanto como el algoritmo de control.  





