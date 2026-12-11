// =====================================================
// protocolo.h  -  Paquetes ESP-NOW (debe ser IDENTICO en maestro y esclavos)
// =====================================================
#pragma once
#include <Arduino.h>
#include <stddef.h>

// Numero de cada nodo (si ya lo defines en platformio.ini con -DID_NODO_1=1, se respeta)
#ifndef ID_NODO_1
#define ID_NODO_1 1
#endif
#ifndef ID_NODO_2
#define ID_NODO_2 2
#endif

// Tipos de mensaje
constexpr uint8_t MSG_HELLO     = 1; // esclavo -> maestro (broadcast): "aqui estoy"
constexpr uint8_t MSG_ACK       = 2; // maestro -> esclavo: "te registre"
constexpr uint8_t MSG_PEDIR     = 3; // maestro -> esclavo: "mandame tus datos"
constexpr uint8_t MSG_DATOS     = 4; // esclavo -> maestro: los datos
constexpr uint8_t MSG_PEDIR_ECG = 5; // maestro -> esclavo 1: "mandame las muestras del ECG"
constexpr uint8_t MSG_ECG       = 6; // esclavo 1 -> maestro: bloque de muestras del ECG
constexpr uint8_t MSG_PULSO     = 7; // esclavo 1 -> maestro: bloque de muestras del pulso optico (PPG)

// ---------- Paquete normal (15 bytes, igual que siempre) ----------
// Nodo 1: valor1 = BPM ECG,        valor2 = BPM pulso,       estado bit0 = electrodos OK
// Nodo 2: valor1 = temp. objeto C, valor2 = temp. ambiente C, estado bit0 = sensor OK
// nodo = 0 es el maestro
struct __attribute__((packed)) Paquete {
  uint8_t  tipo;
  uint8_t  nodo;
  uint32_t seq;
  float    valor1;
  float    valor2;
  uint8_t  estado;
};

static_assert(sizeof(Paquete) == 15, "Paquete debe medir 15 bytes");

// ---------- Paquete de bloque de muestras (sirve para ECG y para pulso optico) ----------
constexpr int ECG_FS = 125;              // muestras por segundo que se mandan (250 Hz / 2)
constexpr int ECG_MAX_MUESTRAS = 100;    // max. muestras por paquete (0.8 s de ECG)

struct __attribute__((packed)) PaqueteEcg {
  uint8_t  tipo;     // MSG_ECG
  uint8_t  nodo;
  uint32_t seq;
  uint8_t  n;        // cuantas muestras trae este bloque
  uint8_t  estado;   // bit0 = electrodos OK
  uint16_t muestras[ECG_MAX_MUESTRAS]; // lecturas ADC 0-4095
};

constexpr size_t ECG_ENCABEZADO = 8; // bytes antes de las muestras
static_assert(offsetof(PaqueteEcg, muestras) == ECG_ENCABEZADO, "encabezado de PaqueteEcg");
static_assert(sizeof(PaqueteEcg) <= 250, "PaqueteEcg no cabe en un paquete ESP-NOW (max 250 bytes)");
