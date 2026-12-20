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

## 6. Control del seguimiento de línea: ¿usamos un PID?  

## 7. Pérdida de línea y búsqueda  

## 8. Detección del obstáculo y distancia final  

## 9. Máquina de estados y LED  

## 10. Problemas encontrados y cómo los resolvimos  

## 11. Conclusiones  
Lo que más nos ha enseñado esta práctica es que repartir bien el trabajo entre las placas simplifica mucho el diseño, y que los detalles de tiempo, el tick de FreeRTOS, el reloj de cada placa y el orden de los mensajes, importan tanto como el algoritmo de control.  





