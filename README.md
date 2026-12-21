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
No usamos un PID completo, sino un controlador **PD no lineal**: proporcional + derivativo + un término cuadrático. Prescindimos de la parte integral porque en un seguidor rápido acumula error en las curvas largas (*windup*) y provoca sobreoscilación y salidas de pista al volver a la recta.
 
### 6.1 Medida de la posición
 
Los tres IR se leen como sensores **analógicos**, como pide el enunciado, y no como digitales. Cada lectura se normaliza entre 0 y 1000 usando el mínimo y el máximo observados (arrancan con `CAL_MIN`/`CAL_MAX` y se amplían al vuelo, así no hace falta girar al empezar). Si el contraste `max - min` es menor que 100 no se fía de la lectura y devuelve 0.
 
Después se calcula el centroide de la línea con pesos continuos. Un sensor solo cuenta si supera `W_MIN` = 180 y su peso es lo que excede de ese valor:
 
```
err = (-1000*wL + 1000*wR) / (wL + wM + wR)      rango [-1000 (izq), +1000 (der)]
```
 
### 6.2 Zona muerta y filtros
 
- **Zona muerta suave** (`DEADBAND` = 50): se resta su ancho al error en vez de cortarlo, así no hay escalón al salir del centro.
- **Filtro paso bajo del error**: `filtErr = 0.30*filtErr + 0.70*err`.
- **Derivada filtrada**: `dErr = 0.35*dErr + 0.65*(filtErr - lastErr)`.
 
Cuanto menor es el peso del valor anterior, menos retardo introduce el filtro. Con valores altos la derivada llegaba tarde y se producía zig-zag.
 
### 6.3 Ley de control
 
```
turn = KP*e + KQ*e*(|e|/1000) + KD*de
```
 
| Constante | Valor | Papel |
| --- | --- | --- |
| `KP` | 0,060 | Corrige según el error actual |
| `KQ` | 0,095 | Casi no actúa con error pequeño (recta estable) y añade mucho giro con error grande (curvas cerradas) |
| `KD` | 0,45 | Frena el giro cuando el error cambia rápido, para amortiguar las oscilaciones |
 
La derivada se calcula **por iteración** del bucle (no por segundo), así que `KD` depende del periodo del bucle. Si se cambia el tick de FreeRTOS hay que reajustarlo.
 
### 6.4 Ejemplo resuelto (primera iteración tras ver la línea)
 
Lecturas normalizadas: `vL = 0`, `vM = 800`, `vR = 500`, y el estado anterior en 0.
 
1. Pesos: `wL = 0`, `wM = 800 - 180 = 620`, `wR = 500 - 180 = 320`, suma = 940.
2. Error: `1000*320/940 ≈ 340`, y tras la zona muerta `340 - 50 = 290`.
3. Filtro: `filtErr = 0,7*290 ≈ 203`; derivada: `dErr = 0,65*(203 - 0) ≈ 132`.
4. Giro: `0,060*203 ≈ 12,2` + `0,095*203*0,203 ≈ 3,9` + `0,45*132 ≈ 59,5` = **≈ 75**.
5. Velocidad: `factorCurva = 203/1000 = 0,203`, `spd = 175 - int(0,203*80) = 159`.
6. Ruedas: `l = 159 + 75 = 234`, `r = 159 - 75 = 84`. Gira a la derecha.
 
En este primer paso domina la derivada, porque `lastErr` era 0. En régimen estable, con `dErr ≈ 0`, el giro sería solo ≈ 16.
 
### 6.5 Velocidad adaptativa y saturación
 
La velocidad base baja linealmente de `BASE_SPEED` = 175 (recta) a `MIN_CURVE_SPEED` = 95 (curva máxima) según `|filtErr|/1000`. Si una rueda supera `MAX_PWM` = 255, el exceso se resta a la otra para conservar la diferencia entre ruedas y, con ella, el radio de giro. Tras recuperar la línea se limita la velocidad a `MIN_CURVE_SPEED` durante `RECOVER_MS` = 100 ms.

## 7. Pérdida de línea y búsqueda  
La línea se considera perdida cuando ningún sensor supera `UMBRAL` = 400. El LED se pone en **rojo** en ese instante, y en **verde** en cuanto cualquiera la ve (obligatorio según el enunciado).
 
Secuencia de recuperación:
 
| Instante desde la pérdida | Qué hace el coche | Mensajes |
| --- | --- | --- |
| 0 a 40 ms | Arco hacia el último lado visto | Ninguno (se filtran los parpadeos) |
| 40 ms | Sigue en el arco | `LINE_LOST` + `INIT_SEARCH` (una sola vez, `lostReported`) |
| hasta 180 ms (`GRACE_MS`) | Arco: rueda exterior a 135 y la interior a 0 | |
| 180 ms a 5 s | Gira sobre sí mismo a 95 y cambia de sentido cada 450 ms | |
| más de 5 s | Motores a 0 | |
| Al recuperar la línea | Reinicia `dErr` y limita la velocidad 100 ms | `STOP_SEARCH` + `LINE_FOUND` (solo si se avisó la pérdida) |
 
Ejemplo: el coche se sale en una curva a la derecha y la recupera 700 ms después. Hace el arco los primeros 180 ms, luego barre: derecha hasta ≈ 630 ms (180 + 450) y después izquierda hasta encontrarla. Envía `LINE_LOST` e `INIT_SEARCH` a los 40 ms, y al encontrarla `STOP_SEARCH` y `LINE_FOUND`. Como la recupera antes de 5 s y manda los mensajes, obtiene la bonificación del 2 % del enunciado.
 
Los cuatro mensajes salen siempre en este orden: `LINE_LOST` → `INIT_LINE_SEARCH` → `STOP_LINE_SEARCH` → `LINE_FOUND`. `LINE_FOUND` solo se envía si antes se envió `LINE_LOST`, como exige el enunciado. Una pérdida de menos de 40 ms no genera mensajes.

## 8. Detección del obstáculo y distancia final  
El coche debe parar entre 5 y 8 cm del obstáculo, y cada cm fuera de rango penaliza un 1 % sobre el tiempo final.
 
- **Lectura acotada:** `ECHO_TIMEOUT_US` = 5500 µs (≈ 95 cm). Sin eco, `dist = 255`. Distancia = `us / 58` (cm). Solo cuentan como cercanas las lecturas entre 2 cm y `STOP_CM`; así se ignoran ecos fantasma.
- **Parada en seco compensando la inercia:** `STOP_CM` = 13 cm con `closeCount >= 1`. Al cortar los motores a 13 cm, la inercia lo desplaza unos 6-7 cm y queda dentro de 5-8 cm. Se guarda `lapMs` en ese instante y se envía `HALT` al ESP32 para que deje de mandar PING.
- **Medida final fiable:** el coche espera `SETTLE_MS` = 350 ms para que se asiente, recoge hasta `N_SAMPLES` = 5 lecturas válidas (límite `STOP_TIMEOUT_MS` = 1200 ms), las ordena por inserción y envía la **mediana**, que descarta valores atípicos.
 
El tiempo de vuelta se toma en el instante de la detección y no al enviar el mensaje, para que la espera de 350 ms y las lecturas no cuenten en el cronómetro.

## 9. Máquina de estados y LED  
| Estado | Qué hace | LED |
| --- | --- | --- |
| `WAIT_READY` | Motores parados; envía `HELLO` cada 500 ms hasta recibir `READY` (WiFi y MQTT listos) | Azul |
| `CALIBRATING` | Parado 200 ms leyendo los IR con los rangos fijos; luego envía `START` | Azul |
| `RUNNING` | Sigue la línea, busca si la pierde y vigila el obstáculo | Verde (con línea) / Rojo (sin línea) |
| `STOPPING` | Motores a 0; espera, calcula la mediana y envía `OBSTACLE:`, `END_LAP:` y `END:` | Último color |
| `STOPPED` | Reposo con los motores parados | Último color |
 
Transiciones: `WAIT_READY` → `CALIBRATING` (al recibir `READY`) → `RUNNING` (tras 200 ms, enviando `START`) → `STOPPING` (obstáculo, enviando `HALT`) → `STOPPED` (tras enviar los tres mensajes finales). El coche nunca sale de `WAIT_READY` sin WiFi y MQTT, como pide el enunciado. El LED solo se refresca al cambiar de color, porque `FastLED.show()` bloquea las interrupciones un instante.

## 10. Problemas encontrados y cómo los resolvimos  
| Problema | Síntoma | Causa | Solución |
| --- | --- | --- | --- |
| PING mal espaciados | En las pruebas salían el de tiempo 0, otro a ≈ 50 ms y el siguiente a ≈ 4145 ms, en lugar de cada 4 s | El PING lo generaba el Arduino con un tick poco preciso (watchdog) y la latencia serie/WiFi se sumaba | Los PING los genera el ESP32 con su cronómetro desde `START`. Con `PING_SLOT_TIME = true` el `time` es múltiplo exacto de 4000 ms, y se cortan con `HALT` o `END_LAP` |
| `END_LAP` no se publicaba | Faltaba el mensaje de fin de vuelta | Los nombres del comando serie no coincidían entre placas | Se unificó el protocolo: `END_LAP:<ms>` |
| Mensajes de pérdida incompletos | A veces no salía la secuencia de 4 mensajes | En pérdidas breves no se llegaba a avisar | `LOST_CONFIRM_MS` = 40 ms, bandera `lostReported` y `STOP_SEARCH` + `LINE_FOUND` solo si se avisó antes. Orden fijo de los 4 mensajes |
| Oscilaciones en recta y salidas en curva | Zig-zag a velocidad alta | Filtros lentos que retrasaban la derivada y velocidad excesiva (`BASE_SPEED` = 225) | `BASE_SPEED` = 175 y `MIN_CURVE_SPEED` = 95, `E_FILT` = 0,30 y `D_FILT` = 0,35, término `KQ`, y no borrar `filtErr` al recuperar la línea para mantener el sentido de la curva |
| Giro inicial innecesario | El coche giraba para autocalibrarse | Calibración girando al arrancar | Rangos precargados (`CAL_MIN`/`CAL_MAX`) y calibración al vuelo |
| Parada fuera de rango | Chocaba o paraba a ≈ 3 cm | Timeout del eco de 2500 µs y exigir 2 lecturas seguidas | Timeout 5500 µs, `closeCount >= 1`, filtrar ecos < 2 cm y `STOP_CM` = 13 |
 
### Observaciones y mejoras
 
- **Tick de 15 ms:** los periodos pedidos (10 y 40 ms) se redondean a 15 y 45 ms. Si se quisiera un control más fino habría que configurar un tick menor, y reajustar `KD`, que depende del periodo.
- **Sin control de deadlines:** FreeRTOS no avisa si una tarea se pasa de su periodo. Se podría medir el tiempo de cada iteración de Follow.
- **Credenciales:** el código que se entrega lleva `****` en lugar de las credenciales de eduroam, como indica el enunciado.

## 11. Vídeo de demostración
 
### Prueba real en clase
 
Vídeo del coche recorriendo el circuito, con el LED en verde siguiendo la línea y la parada final ante el obstáculo.
 

https://github.com/user-attachments/assets/343d202c-e8cf-499b-9b8c-d5a7c3e37895


## 12. Conclusiones  
Lo que más nos ha enseñado esta práctica es que repartir bien el trabajo entre las placas simplifica mucho el diseño, y que los detalles de tiempo, el tick de FreeRTOS, el reloj de cada placa y el orden de los mensajes, importan tanto como el algoritmo de control.

Hemos cumplido los objetivos del enunciado: el coche sigue la línea usando los infrarrojos como sensores analógicos, avisa por MQTT de todo lo que ocurre en la vuelta (incluidos los mensajes opcionales), recupera la línea si la pierde y se detiene ante el obstáculo dentro del rango de 5 a 8 cm. Además, el uso de FreeRTOS en las dos placas nos ha permitido que el seguimiento de línea tenga siempre prioridad sobre el ultrasonido, el WiFi y los mensajes, algo que con un sketch simple de Arduino habría sido mucho más difícil de garantizar.

Como mejoras, nos habría gustado medir si el seguimiento cumple su periodo (FreeRTOS no avisa de los deadlines incumplidos) y afinar el tick para controlar con más resolución que los 15 ms actuales. También probaríamos a reajustar las constantes del control con más pruebas sobre el circuito real, ya que cada cambio de velocidad o de tick obliga a recalcular parte de ellas. 





