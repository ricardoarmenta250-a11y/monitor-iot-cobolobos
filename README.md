# Monitor IoT de signos vitales (maestro-esclavo con MQTT)

Sistema que mide signos vitales con dos ESP32 (esclavos), los concentra en una tercera ESP32 (maestro), los manda por WiFi a un broker MQTT y los muestra en vivo en un dashboard tipo monitor de hospital. Todo se guarda en SQLite para consultar el histórico.

## Flujo de datos

**Esclavo → (ESP-NOW) → Maestro → (WiFi/MQTT) → Broker Mosquitto → Node-RED → SQLite + Dashboard**

- Los esclavos **no publican nada por su cuenta**: solo responden cuando el maestro les pide datos.
- El maestro pregunta por ESP-NOW y concentra las respuestas.
- Node-RED escucha el broker, guarda cada lectura en la base de datos y alimenta el dashboard.

## Hardware

| Nodo | Placa | Sensores |
|---|---|---|
| Maestro | ESP32 | Recibe por ESP-NOW y publica por WiFi/MQTT |
| Esclavo 1 | ESP32 | AD8232 (ECG) + sensor óptico de pulso |
| Esclavo 2 | ESP32 | GY-906 / MLX90614 (temperatura por I2C) |

Pines del esclavo 1: ECG GPIO34 (con divisor 10k/10k), pulso GPIO35, LO+ GPIO32, LO- GPIO33. Pines del esclavo 2: SDA GPIO21, SCL GPIO22.

## Estructura del repositorio

```
firmware/
  maestro/    ESP-NOW + WiFi multi-red + MQTT (reconexión y Last Will)
  esclavo1/   ECG + pulso óptico: BPM y ondas
  esclavo2/   Temperatura (GY-906)
nodered/
  flujo_bioing.json       Clasifica mensajes, guarda en SQLite, gauges, histórico y alertas
  monitor_cobolobos.json  Monitor tipo hospital (ondas ECG y pulso en vivo)
docs/                     Documentación
```

Cada carpeta de `firmware/` es un proyecto de PlatformIO (framework Arduino). `protocolo.h` debe ser **idéntico** en los tres.

## Tópicos MQTT

| Tópico | Contenido | QoS |
|---|---|---|
| `bioing/nodo1/bpm` | BPM calculado con el ECG | 1 |
| `bioing/nodo1/pulso` | BPM del sensor óptico | 1 |
| `bioing/nodo2/temperatura` | Temperatura del objeto (°C) | 1 |
| `bioing/nodo2/ambiente` | Temperatura ambiente (°C) | 1 |
| `bioing/nodo1/ecg` | Bloque de muestras de la onda del ECG | 0 |
| `bioing/nodo1/ppg` | Bloque de muestras de la onda del pulso | 0 |
| `bioing/nodoX/estado` | online / offline (retenido) | 1 |
| `bioing/maestro/estado` | online / offline (Last Will) | 1 |

Payload de los datos: `{"nodo":2,"var":"temperatura","valor":19.7,"unidad":"°C","ts":1796942993}` (`ts` = UTC por NTP).
Las ondas se mandan en QoS 0 porque llegan 5 veces por segundo y perder un bloque solo se nota como un saltito; no se guardan en la BD.

## Base de datos

SQLite, tabla `lecturas`: `id`, `timestamp`, `nodo`, `variable`, `valor`, `unidad`.

## Cómo correrlo

1. **Broker:** instalar Mosquitto y usar un listener en el puerto 1883.
2. **Maestro:** copiar `firmware/maestro/include/credenciales.example.h` a `credenciales.h` y poner las redes WiFi reales y la IP de la laptop con el broker en cada red. Ese archivo **no se sube** a GitHub.
3. **Firmware:** abrir cada carpeta de `firmware/` por separado en VS Code con PlatformIO y subirla a su ESP32.
4. **Node-RED:** instalar los paquetes `@flowfuse/node-red-dashboard` y `node-red-node-sqlite`, importar los dos `.json` de `nodered/` y desplegar. Ajustar la ruta de la base de datos en el nodo de SQLite.
5. Abrir `http://localhost:1880/dashboard/monitor`.

## Robustez

Probado con sensor desconectado, esclavo apagado y reinicios: los esclavos se registran solos, el maestro reconecta WiFi y MQTT sin bloquearse y no se usa `delay()`.
