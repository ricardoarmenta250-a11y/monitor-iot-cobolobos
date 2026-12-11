// =====================================================
// MAESTRO - Paso 2: ESP-NOW + WiFi (varias redes) + MQTT
//
// 1) Cada segundo le PIDE datos a cada esclavo por ESP-NOW (polling por MAC).
// 2) Se conecta solo a la mejor red WiFi conocida (credenciales.h).
// 3) Publica los datos en MQTT (JSON) con reconexion automatica y Last Will.
//
// Nada de delay(): todo funciona con millis() y maquinas de estados.
//
// Topicos (broker Mosquitto):
//   bioing/nodo1/bpm          BPM calculado con el ECG          QoS 1
//   bioing/nodo1/pulso        BPM del sensor optico de pulso    QoS 1
//   bioing/nodo2/temperatura  Temperatura del objeto (GY-906)   QoS 1
//   bioing/nodo2/ambiente     Temperatura ambiente (GY-906)     QoS 1
//   bioing/nodo1/ecg          Bloque de muestras de la onda ECG QoS 0 (NO va a la BD)
//   bioing/nodo1/ppg          Bloque de muestras del pulso optico QoS 0 (NO va a la BD)
//   bioing/nodoX/estado       "online" / "offline" (retenido)   QoS 1
//   bioing/maestro/estado     "online" / "offline" (Last Will)  QoS 1
// Payload: {"nodo":1,"var":"bpm","valor":67.0,"unidad":"lpm","ts":1765400000}
// =====================================================
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <MQTT.h>   // libreria "MQTT" de Joel Gaehwiler (256dpi)
#include <time.h>
#include "protocolo.h"
#include "credenciales.h"

// ---------- Configuracion ----------
const int N_NODOS = 2;
const unsigned long PERIODO_PEDIR_MS     = 1000;   // polling ESP-NOW + publicacion MQTT
const unsigned long PERIODO_ECG_MS       = 200;    // cada cuanto pide el bloque de ECG al nodo 1
const unsigned long TIMEOUT_NODO_MS      = 5000;   // sin datos en 5 s = nodo sin respuesta
const unsigned long REINTENTO_WIFI_MS    = 10000;  // cada cuanto busca redes si no hay WiFi
const unsigned long TIMEOUT_CONEXION_MS  = 15000;  // max. para conectarse a una red
const unsigned long REINTENTO_MQTT_MS    = 5000;   // cada cuanto reintenta MQTT
const uint8_t CANAL_INICIAL = 1;                   // luego se usa el canal del router

const char *ID_CLIENTE_MQTT = "maestro-bioing";
const char *TOPICO_MAESTRO  = "bioing/maestro/estado";

struct Evento {
  uint8_t mac[6];
  uint8_t len;
  uint8_t datos[250]; // 250 = maximo de un paquete ESP-NOW
};

struct Nodo {
  bool registrado;
  uint8_t mac[6];
  Paquete ultimo;
  bool tieneDatos;
  unsigned long tUltimoDato;
};

QueueHandle_t colaRx;
Nodo nodos[N_NODOS + 1]; // indice = id del nodo (1 y 2)
uint32_t seqPedir = 0;
unsigned long tPedir = 0;
unsigned long tPedirEcg = 0;

// ---------- WiFi / MQTT ----------
enum EstadoWifi { W_REPOSO, W_ESCANEANDO, W_CONECTANDO, W_ONLINE };
EstadoWifi estadoWifi = W_REPOSO;
unsigned long tWifi = 0;
int redActual = -1;

WiFiClient clienteRed;
MQTTClient mqtt(1024); // grande para que quepa el JSON de la onda ECG
unsigned long tMqtt = 0;
bool mqttEstabaConectado = false;
int8_t estadoPublicado[N_NODOS + 1] = {-1, -1, -1}; // -1 = aun no se publica

// =====================================================
//  ESP-NOW
// =====================================================
void agregarPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) return;
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0; // 0 = canal actual (sigue al canal del router)
  peer.encrypt = false;
  esp_now_add_peer(&peer);
}

void enviar(const uint8_t *mac, uint8_t tipo) {
  Paquete p = {};
  p.tipo = tipo;
  p.nodo = 0; // 0 = maestro
  p.seq = seqPedir++;
  esp_now_send(mac, (const uint8_t *)&p, sizeof(p));
}

// El callback solo mete el paquete a una cola (nada pesado aqui)
void encolar(const uint8_t *mac, const uint8_t *datos, int len) {
  if (len < (int)sizeof(Paquete) || len > 250) return;
  Evento ev;
  memcpy(ev.mac, mac, 6);
  ev.len = len;
  memcpy(ev.datos, datos, len);
  xQueueSend(colaRx, &ev, 0);
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void alRecibir(const esp_now_recv_info_t *info, const uint8_t *datos, int len) {
  encolar(info->src_addr, datos, len);
}
#else
void alRecibir(const uint8_t *mac, const uint8_t *datos, int len) {
  encolar(mac, datos, len);
}
#endif

uint32_t timestamp(); // se define mas abajo

// Convierte un bloque de muestras (ECG o pulso optico) a JSON y lo publica
// QoS 0: es una onda, si se pierde un bloque solo se ve un saltito y el siguiente
// llega 200 ms despues
void publicarOnda(const PaqueteEcg &e, const char *var, bool ok) {
  if (!mqtt.connected()) return;

  char payload[900];
  int largo = snprintf(payload, sizeof(payload),
                       "{\"nodo\":%d,\"var\":\"%s\",\"fs\":%d,\"ok\":%d,\"ts\":%lu,\"m\":[",
                       e.nodo, var, ECG_FS, ok ? 1 : 0, (unsigned long)timestamp());
  for (int i = 0; i < e.n; i++) {
    if (largo >= (int)sizeof(payload) - 10) break; // por si acaso, nunca se pasa del buffer
    largo += snprintf(payload + largo, sizeof(payload) - largo, i ? ",%u" : "%u", e.muestras[i]);
  }
  snprintf(payload + largo, sizeof(payload) - largo, "]}");

  char topico[40];
  snprintf(topico, sizeof(topico), "bioing/nodo%d/%s", e.nodo, var);
  mqtt.publish(topico, payload, false, 0); // QoS 0
}

void procesarEventos() {
  Evento ev;
  while (xQueueReceive(colaRx, &ev, 0) == pdTRUE) {
    uint8_t tipo = ev.datos[0];
    uint8_t id = ev.datos[1];
    if (id < 1 || id > N_NODOS) continue;

    // --- Bloque de muestras de ECG o de pulso optico ---
    if (tipo == MSG_ECG || tipo == MSG_PULSO) {
      if (!nodos[id].registrado) continue;
      if (ev.len < (int)ECG_ENCABEZADO || ev.len > (int)sizeof(PaqueteEcg)) continue;
      PaqueteEcg e;
      memcpy(&e, ev.datos, ev.len);
      if (e.n > ECG_MAX_MUESTRAS || ev.len != (int)(ECG_ENCABEZADO + 2 * e.n)) continue; // paquete raro
      if (tipo == MSG_ECG) publicarOnda(e, "ecg", e.estado & 1); // ok = electrodos puestos
      else                 publicarOnda(e, "ppg", true);
      continue;
    }

    // --- Paquetes normales (15 bytes) ---
    if (ev.len != (int)sizeof(Paquete)) continue;
    Paquete p;
    memcpy(&p, ev.datos, sizeof(Paquete));

    if (p.tipo == MSG_HELLO) { // un esclavo nos busca: lo registramos
      nodos[id].registrado = true;
      memcpy(nodos[id].mac, ev.mac, 6);
      agregarPeer(ev.mac);
      enviar(ev.mac, MSG_ACK);
      Serial.printf("Nodo %d registrado (MAC %02X:%02X:%02X:%02X:%02X:%02X)\n", id,
                    ev.mac[0], ev.mac[1], ev.mac[2], ev.mac[3], ev.mac[4], ev.mac[5]);
    } else if (p.tipo == MSG_DATOS && nodos[id].registrado) {
      nodos[id].ultimo = p;
      nodos[id].tieneDatos = true;
      nodos[id].tUltimoDato = millis();
    }
  }
}

void pedirDatos() {
  for (int id = 1; id <= N_NODOS; id++) {
    if (nodos[id].registrado) enviar(nodos[id].mac, MSG_PEDIR);
  }
}

bool nodoVivo(int id) {
  return nodos[id].tieneDatos && (millis() - nodos[id].tUltimoDato) < TIMEOUT_NODO_MS;
}

void imprimirResumen() {
  Serial.println("------------------------------------------------");

  if (!nodos[1].registrado)      Serial.println("Nodo 1 (ECG + pulso): sin conexion");
  else if (!nodoVivo(1))         Serial.println("Nodo 1 (ECG + pulso): sin respuesta");
  else Serial.printf("Nodo 1 | ECG: %.0f lpm | Pulso: %.0f lpm | Electrodos: %s\n",
                     nodos[1].ultimo.valor1, nodos[1].ultimo.valor2,
                     (nodos[1].ultimo.estado & 1) ? "OK" : "SUELTOS");

  if (!nodos[2].registrado)      Serial.println("Nodo 2 (temperatura): sin conexion");
  else if (!nodoVivo(2))         Serial.println("Nodo 2 (temperatura): sin respuesta");
  else if (!(nodos[2].ultimo.estado & 1)) Serial.println("Nodo 2 | Sensor GY-906 DESCONECTADO");
  else Serial.printf("Nodo 2 | Temp objeto: %.1f C | Ambiente: %.1f C\n",
                     nodos[2].ultimo.valor1, nodos[2].ultimo.valor2);

  // Estado de la conexion a internet
  if (estadoWifi != W_ONLINE) Serial.println("WiFi: sin conexion (buscando red)");
  else if (!mqtt.connected()) Serial.println("WiFi: OK | MQTT: desconectado (reintentando)");
  else Serial.println("WiFi: OK | MQTT: conectado");
}

// =====================================================
//  WiFi con varias redes (sin bloquear)
//  REPOSO -> ESCANEANDO -> CONECTANDO -> ONLINE
// =====================================================
void actualizarWifi() {
  unsigned long ahora = millis();

  switch (estadoWifi) {
    case W_REPOSO:
      if (ahora - tWifi >= REINTENTO_WIFI_MS) {
        tWifi = ahora;
        WiFi.scanNetworks(true); // true = asincrono, no bloquea
        estadoWifi = W_ESCANEANDO;
        Serial.println("WiFi: buscando redes conocidas...");
      }
      break;

    case W_ESCANEANDO: {
      int n = WiFi.scanComplete();
      if (n == WIFI_SCAN_RUNNING) return; // todavia escaneando

      // Elegimos la red conocida con mejor señal
      int mejor = -1;
      int mejorRssi = -1000;
      for (int i = 0; i < n; i++) {
        for (int r = 0; r < N_REDES; r++) {
          if (WiFi.SSID(i) == REDES[r].ssid && WiFi.RSSI(i) > mejorRssi) {
            mejor = r;
            mejorRssi = WiFi.RSSI(i);
          }
        }
      }
      WiFi.scanDelete();

      tWifi = ahora;
      if (mejor < 0) {
        Serial.println("WiFi: no hay ninguna red conocida cerca");
        estadoWifi = W_REPOSO;
        return;
      }
      redActual = mejor;
      Serial.printf("WiFi: conectando a %s ...\n", REDES[redActual].ssid);
      WiFi.begin(REDES[redActual].ssid, REDES[redActual].clave);
      estadoWifi = W_CONECTANDO;
      break;
    }

    case W_CONECTANDO:
      if (WiFi.status() == WL_CONNECTED) {
        estadoWifi = W_ONLINE;
        mqtt.setHost(REDES[redActual].broker, MQTT_PUERTO); // broker de ESTA red
        configTime(0, 0, "pool.ntp.org", "time.google.com"); // hora (UTC) para el timestamp
        tMqtt = ahora - REINTENTO_MQTT_MS; // intenta MQTT enseguida
        Serial.printf("WiFi: conectado a %s | IP %s | canal %d | broker %s\n",
                      REDES[redActual].ssid, WiFi.localIP().toString().c_str(),
                      WiFi.channel(), REDES[redActual].broker);
        Serial.println("(los esclavos se vuelven a registrar solos en unos segundos)");
      } else if (ahora - tWifi >= TIMEOUT_CONEXION_MS) {
        Serial.println("WiFi: no se pudo conectar, reintentando mas tarde");
        WiFi.disconnect();
        estadoWifi = W_REPOSO;
        tWifi = ahora;
      }
      break;

    case W_ONLINE:
      if (WiFi.status() != WL_CONNECTED) {
        Serial.println("WiFi: se perdio la conexion");
        estadoWifi = W_REPOSO;
        tWifi = ahora - (REINTENTO_WIFI_MS - 2000); // vuelve a buscar en ~2 s
      }
      break;
  }
}

// =====================================================
//  MQTT (reconexion automatica, Last Will)
// =====================================================
void actualizarMqtt() {
  if (estadoWifi != W_ONLINE) return;

  mqtt.loop();

  if (mqtt.connected()) {
    mqttEstabaConectado = true;
    return;
  }

  if (mqttEstabaConectado) {
    Serial.println("MQTT: se perdio la conexion con el broker");
    mqttEstabaConectado = false;
  }

  unsigned long ahora = millis();
  if (ahora - tMqtt < REINTENTO_MQTT_MS) return;
  tMqtt = ahora;

  Serial.printf("MQTT: conectando a %s ...\n", REDES[redActual].broker);
  if (mqtt.connect(ID_CLIENTE_MQTT)) {
    Serial.println("MQTT: conectado");
    mqtt.publish(TOPICO_MAESTRO, "online", true, 1); // retenido
    for (int i = 0; i <= N_NODOS; i++) estadoPublicado[i] = -1; // republicar estados
    mqttEstabaConectado = true;
  } else {
    Serial.println("MQTT: no se pudo conectar (reintento en 5 s)");
  }
}

// Hora UTC en segundos; 0 si todavia no hay hora de internet
uint32_t timestamp() {
  time_t t = time(nullptr);
  return (t > 1700000000) ? (uint32_t)t : 0;
}

void publicarDato(int nodo, const char *var, float valor, const char *unidad) {
  if (isnan(valor)) return;
  char topico[40];
  char payload[128];
  snprintf(topico, sizeof(topico), "bioing/nodo%d/%s", nodo, var);
  snprintf(payload, sizeof(payload),
           "{\"nodo\":%d,\"var\":\"%s\",\"valor\":%.1f,\"unidad\":\"%s\",\"ts\":%lu}",
           nodo, var, valor, unidad, (unsigned long)timestamp());
  mqtt.publish(topico, payload, false, 1); // QoS 1
}

void publicarEstadoNodo(int nodo, bool vivo) {
  int8_t nuevo = vivo ? 1 : 0;
  if (estadoPublicado[nodo] == nuevo) return; // solo cuando cambia
  char topico[40];
  snprintf(topico, sizeof(topico), "bioing/nodo%d/estado", nodo);
  mqtt.publish(topico, vivo ? "online" : "offline", true, 1); // retenido, QoS 1
  estadoPublicado[nodo] = nuevo;
}

void publicarDatos() {
  if (!mqtt.connected()) return;

  for (int id = 1; id <= N_NODOS; id++) publicarEstadoNodo(id, nodoVivo(id));

  // Nodo 1: solo publica el BPM del ECG si los electrodos estan puestos
  if (nodoVivo(1)) {
    if (nodos[1].ultimo.estado & 1) publicarDato(1, "bpm", nodos[1].ultimo.valor1, "lpm");
    if (nodos[1].ultimo.valor2 > 0) publicarDato(1, "pulso", nodos[1].ultimo.valor2, "lpm");
  }
  // Nodo 2: solo publica si el GY-906 esta conectado
  if (nodoVivo(2) && (nodos[2].ultimo.estado & 1)) {
    publicarDato(2, "temperatura", nodos[2].ultimo.valor1, "°C");
    publicarDato(2, "ambiente", nodos[2].ultimo.valor2, "°C");
  }
}

// =====================================================
//  Setup y loop
// =====================================================
void setup() {
  Serial.begin(115200);

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false); // la reconexion la maneja actualizarWifi()
  WiFi.disconnect();
  esp_wifi_set_channel(CANAL_INICIAL, WIFI_SECOND_CHAN_NONE);

  colaRx = xQueueCreate(16, sizeof(Evento));

  if (esp_now_init() != ESP_OK) {
    Serial.println("ERROR: no se pudo iniciar ESP-NOW");
    return;
  }
  esp_now_register_recv_cb(alRecibir);

  // MQTT: el host real se pone al conectarse a una red (cada red tiene su broker)
  mqtt.begin(REDES[0].broker, MQTT_PUERTO, clienteRed);
  mqtt.setKeepAlive(15);
  mqtt.setTimeout(2000);
  mqtt.setWill(TOPICO_MAESTRO, "offline", true, 1); // Last Will (retenido, QoS 1)

  tWifi = millis() - REINTENTO_WIFI_MS; // busca WiFi desde el arranque

  Serial.printf("Maestro listo. MAC: %s | Canal: %d\n", WiFi.macAddress().c_str(), CANAL_INICIAL);
  Serial.println("Esperando a los esclavos...");
}

void loop() {
  procesarEventos();
  actualizarWifi();
  actualizarMqtt();

  unsigned long ahora = millis();
  if (ahora - tPedir >= PERIODO_PEDIR_MS) {
    tPedir = ahora;
    pedirDatos();
    imprimirResumen();
    publicarDatos();
  }

  // Pedir el bloque de ECG al nodo 1 (solo si hay MQTT; si no, no tiene caso)
  if (ahora - tPedirEcg >= PERIODO_ECG_MS) {
    tPedirEcg = ahora;
    if (nodos[1].registrado && mqtt.connected()) enviar(nodos[1].mac, MSG_PEDIR_ECG);
  }
}
