// =====================================================
// Enlace ESP-NOW del lado esclavo.
//  - Busca al maestro solo (probando los canales WiFi 1 a 13), así que
//    NO hace falta saber la MAC del maestro ni el canal del router.
//  - Cuando el maestro le pide datos, responde con los últimos que se
//    guardaron con enlace::setDatos().
//  - Guarda muestras del ECG y del pulso optico en buffers
//    (enlace::agregarMuestraEcg / agregarMuestraPulso) y las manda en bloque
//    cuando el maestro las pide (MSG_PEDIR_ECG).
// Uso:  enlace::iniciar(ID) en setup(), enlace::actualizar() en cada loop().
// =====================================================
#pragma once
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "protocolo.h"

namespace enlace {

static const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const unsigned long PERIODO_BUSQUEDA_MS = 250;  // cambia de canal cada 250 ms
static const unsigned long TIMEOUT_MAESTRO_MS  = 5000; // sin pedidos en 5 s = enlace perdido

static uint8_t idNodo = 0;
static bool conectado = false;
static uint8_t macMaestro[6];
static uint8_t macOrigen[6];
static volatile bool hayAck = false;
static volatile bool hayPedido = false;
static volatile bool hayPedidoEcg = false;
static Paquete ultimosDatos;
static uint32_t seq = 0;
static uint8_t canal = 1;
static unsigned long tBusqueda = 0;
static unsigned long tUltimoPedido = 0;

// Buffers circulares de muestras (si el maestro tarda, se pierden las mas viejas)
struct BufMuestras {
  uint16_t d[ECG_MAX_MUESTRAS];
  uint8_t inicio = 0;
  uint8_t cuenta = 0;
  uint32_t seq = 0;
};
static BufMuestras bufEcg;    // onda del ECG
static BufMuestras bufPulso;  // onda del pulso optico
static bool pulsoPendiente = false; // mandar el bloque de pulso en la siguiente vuelta

static void agregarPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) return;
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0; // 0 = el canal actual
  peer.encrypt = false;
  esp_now_add_peer(&peer);
}

// Se llama desde el callback: solo anota qué llegó (el trabajo se hace en el loop)
static void procesarRecepcion(const uint8_t *mac, const uint8_t *datos, int len) {
  if (len != (int)sizeof(Paquete)) return;
  const Paquete *p = (const Paquete *)datos;
  if (p->tipo == MSG_ACK) {
    memcpy(macOrigen, mac, 6);
    hayAck = true;
  } else if (p->tipo == MSG_PEDIR) {
    memcpy(macOrigen, mac, 6);
    hayPedido = true;
  } else if (p->tipo == MSG_PEDIR_ECG) {
    memcpy(macOrigen, mac, 6);
    hayPedidoEcg = true;
  }
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void alRecibir(const esp_now_recv_info_t *info, const uint8_t *datos, int len) {
  procesarRecepcion(info->src_addr, datos, len);
}
#else
static void alRecibir(const uint8_t *mac, const uint8_t *datos, int len) {
  procesarRecepcion(mac, datos, len);
}
#endif

static inline void iniciar(uint8_t id) {
  idNodo = id;
  memset(&ultimosDatos, 0, sizeof(ultimosDatos));
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  if (esp_now_init() != ESP_OK) {
    Serial.println("ERROR: no se pudo iniciar ESP-NOW");
    return;
  }
  esp_now_register_recv_cb(alRecibir);
  agregarPeer(BROADCAST);
  esp_wifi_set_channel(canal, WIFI_SECOND_CHAN_NONE);
}

// Guarda los datos más recientes (se mandan cuando el maestro los pida)
static inline void setDatos(float v1, float v2, bool sensorOK) {
  ultimosDatos.valor1 = v1;
  ultimosDatos.valor2 = v2;
  ultimosDatos.estado = sensorOK ? 1 : 0;
}

static inline void agregarMuestra(BufMuestras &b, uint16_t m) {
  uint8_t pos = (b.inicio + b.cuenta) % ECG_MAX_MUESTRAS;
  b.d[pos] = m;
  if (b.cuenta < ECG_MAX_MUESTRAS) {
    b.cuenta++;
  } else {
    b.inicio = (b.inicio + 1) % ECG_MAX_MUESTRAS; // buffer lleno: se pierde la mas vieja
  }
}

// Guarda una muestra del ECG / del pulso optico (lectura ADC)
static inline void agregarMuestraEcg(uint16_t m)   { agregarMuestra(bufEcg, m); }
static inline void agregarMuestraPulso(uint16_t m) { agregarMuestra(bufPulso, m); }

static inline bool estaConectado() { return conectado; }

// Manda al maestro todas las muestras acumuladas de un buffer y lo vacia
static void enviarBloque(BufMuestras &b, uint8_t tipo) {
  if (b.cuenta == 0) return;
  PaqueteEcg r;
  r.tipo = tipo;
  r.nodo = idNodo;
  r.seq = b.seq++;
  r.n = b.cuenta;
  r.estado = ultimosDatos.estado; // bit0 = electrodos OK
  for (uint8_t i = 0; i < b.cuenta; i++) {
    r.muestras[i] = b.d[(b.inicio + i) % ECG_MAX_MUESTRAS];
  }
  size_t bytes = ECG_ENCABEZADO + 2 * (size_t)r.n;
  b.inicio = 0;
  b.cuenta = 0;
  esp_now_send(macMaestro, (const uint8_t *)&r, bytes);
}

// Llamar en cada vuelta del loop()
static inline void actualizar() {
  unsigned long ahora = millis();

  if (!conectado) {
    if (hayAck) { // el maestro contestó nuestro HELLO
      hayAck = false;
      memcpy(macMaestro, macOrigen, 6);
      agregarPeer(macMaestro);
      conectado = true;
      tUltimoPedido = ahora;
      Serial.printf("Enlace con el maestro OK (canal %d)\n", canal);
      return;
    }
    if (ahora - tBusqueda >= PERIODO_BUSQUEDA_MS) {
      tBusqueda = ahora;
      canal = (canal % 13) + 1;
      esp_wifi_set_channel(canal, WIFI_SECOND_CHAN_NONE);
      Paquete hello = {};
      hello.tipo = MSG_HELLO;
      hello.nodo = idNodo;
      esp_now_send(BROADCAST, (const uint8_t *)&hello, sizeof(hello));
    }
    return;
  }

  if (hayPedido) {
    hayPedido = false;
    if (memcmp(macOrigen, macMaestro, 6) == 0) { // solo le hacemos caso a nuestro maestro
      tUltimoPedido = ahora;
      Paquete resp = ultimosDatos;
      resp.tipo = MSG_DATOS;
      resp.nodo = idNodo;
      resp.seq = seq++;
      esp_now_send(macMaestro, (const uint8_t *)&resp, sizeof(resp));
    }
  }

  // El bloque de pulso sale una vuelta despues del de ECG (para no mandar dos seguidos)
  if (pulsoPendiente) {
    pulsoPendiente = false;
    enviarBloque(bufPulso, MSG_PULSO);
  }

  if (hayPedidoEcg) {
    hayPedidoEcg = false;
    if (memcmp(macOrigen, macMaestro, 6) == 0) {
      tUltimoPedido = ahora;
      enviarBloque(bufEcg, MSG_ECG);
      pulsoPendiente = true;
    }
  }

  if (ahora - tUltimoPedido > TIMEOUT_MAESTRO_MS) {
    conectado = false;
    Serial.println("Se perdio el enlace, buscando al maestro...");
  }
}

} // namespace enlace
