// =====================================================
// ESCLAVO 1: AD8232 (ECG) + sensor óptico de pulso
// Calcula los BPM de los dos sensores, los muestra por Serial
// y se los manda al maestro por ESP-NOW cuando los pide.
// =====================================================
#include <Arduino.h>
#include "enlace_esclavo.h" // ESP-NOW (busca al maestro y responde sus pedidos)

// ---------- Pines (todos ADC1, funcionan con WiFi/ESP-NOW) ----------
const int PIN_ECG   = 34; // OUTPUT del AD8232 (con tu divisor 10k/10k)
const int PIN_PULSO = 35; // Pin "S" del sensor de pulso
const int PIN_LO_P  = 32; // LO+
const int PIN_LO_N  = 33; // LO-

// ---------- Muestreo ----------
const int FS = 250; // Hz
const unsigned long T_MUESTRA_US = 1000000UL / FS;
unsigned long tAnteriorUs = 0;

// Onda del ECG para el dashboard: se manda 1 de cada DECIMACION_ECG muestras
const int DECIMACION_ECG = 2;                       // 250 Hz / 2 = 125 Hz
static_assert(FS / DECIMACION_ECG == ECG_FS, "ECG_FS (protocolo.h) no coincide con FS / DECIMACION_ECG");
int contadorEcg = 0;

// Qué se manda por Serial:
//   0 = resumen de BPM cada segundo (texto, para el monitor serial)
//   1 = señales para Teleplot
//   2 = datos CSV para el script de Python (ecg_monitor.py)
#define MODO_SALIDA 2

// =====================================================
// Buzzer: suena un "bip" corto con cada latido del ECG
// =====================================================
const int PIN_BUZZER = 25;
#define BUZZER_ACTIVO 1                    // 1 = buzzer activo (solo HIGH/LOW), 0 = pasivo (necesita tono)
const unsigned long DURACION_BIP_MS = 40;  // qué tan largo es el bip
const int FREC_BIP_HZ = 2000;              // solo se usa con buzzer pasivo
const int CANAL_BUZZER = 0;                // solo core 2.x con buzzer pasivo

unsigned long tFinBip = 0;
bool bipActivo = false;

void iniciarBuzzer() {
#if BUZZER_ACTIVO
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
#elif ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(PIN_BUZZER, FREC_BIP_HZ, 8);
#else
  ledcSetup(CANAL_BUZZER, FREC_BIP_HZ, 8);
  ledcAttachPin(PIN_BUZZER, CANAL_BUZZER);
#endif
}

void ponerBuzzer(bool encendido) {
#if BUZZER_ACTIVO
  digitalWrite(PIN_BUZZER, encendido ? HIGH : LOW);
#elif ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWriteTone(PIN_BUZZER, encendido ? FREC_BIP_HZ : 0);
#else
  ledcWriteTone(CANAL_BUZZER, encendido ? FREC_BIP_HZ : 0);
#endif
}

// Empieza un bip (no bloquea)
void bip(unsigned long ahoraMs) {
  ponerBuzzer(true);
  bipActivo = true;
  tFinBip = ahoraMs + DURACION_BIP_MS;
}

// Apaga el bip cuando ya pasó su tiempo
void actualizarBuzzer(unsigned long ahoraMs) {
  if (bipActivo && (long)(ahoraMs - tFinBip) >= 0) {
    ponerBuzzer(false);
    bipActivo = false;
  }
}

// =====================================================
// Detector de latidos con umbral adaptable
// =====================================================
struct DetectorLatidos {
  // Parámetros
  float alfa;                    // qué tan rápido se adapta el umbral
  float minAmplitud;             // amplitud mínima para considerar que hay señal
  float fraccion;                // umbral = mínimo + fraccion * (máx - mín)
  unsigned long refractarioMs;   // tiempo mínimo entre latidos

  // Estado
  float envMax = 0, envMin = 0, anterior = 0;
  bool iniciado = false;
  unsigned long tUltimoLatido = 0;
  unsigned long intervalos[5] = {0, 0, 0, 0, 0};
  int nIntervalos = 0;
  int idx = 0;

  DetectorLatidos(float a, float minAmp, float frac, unsigned long refrac)
      : alfa(a), minAmplitud(minAmp), fraccion(frac), refractarioMs(refrac) {}

  void reiniciar() {
    iniciado = false;
    tUltimoLatido = 0;
    nIntervalos = 0;
    idx = 0;
  }

  // Devuelve true cuando detecta un latido nuevo
  bool procesar(float x, unsigned long ahoraMs) {
    if (!iniciado) {
      envMax = envMin = anterior = x;
      iniciado = true;
      return false;
    }

    // El máximo y el mínimo "bajan/suben" lento hacia la señal
    if (x > envMax) envMax = x; else envMax += (x - envMax) * alfa;
    if (x < envMin) envMin = x; else envMin += (x - envMin) * alfa;

    float amp = envMax - envMin;
    float umbral = envMin + fraccion * amp;
    bool latido = false;

    // Latido = la señal cruza el umbral hacia arriba
    if (amp > minAmplitud && anterior < umbral && x >= umbral) {
      unsigned long dt = ahoraMs - tUltimoLatido;
      if (tUltimoLatido == 0 || dt > refractarioMs) {
        if (tUltimoLatido != 0 && dt < 2000) {
          intervalos[idx] = dt;
          idx = (idx + 1) % 5;
          if (nIntervalos < 5) nIntervalos++;
        } else {
          nIntervalos = 0; // pasó mucho tiempo, empezar de nuevo
          idx = 0;
        }
        tUltimoLatido = ahoraMs;
        latido = true;
      }
    }

    anterior = x;
    return latido;
  }

  // BPM promedio de los últimos intervalos (0 si no hay datos)
  int bpm(unsigned long ahoraMs) {
    if (nIntervalos == 0 || ahoraMs - tUltimoLatido > 3000) return 0;
    unsigned long suma = 0;
    for (int i = 0; i < nIntervalos; i++) suma += intervalos[i];
    return (int)(60000UL / (suma / nIntervalos));
  }
};

//                         alfa     minAmp  fracción  refractario(ms)
DetectorLatidos detEcg(    0.0005f, 200.0f, 0.60f,    300);
DetectorLatidos detPulso(  0.0020f,  40.0f, 0.50f,    400);

// =====================================================
// Utilidades
// =====================================================
int leerPromedio(int pin, int n) {
  long suma = 0;
  for (int i = 0; i < n; i++) suma += analogRead(pin);
  return suma / n;
}

// Promedio móvil de 5 muestras para suavizar el pulso
const int N_SUAVE = 5;
int bufferPulso[N_SUAVE] = {0};
int idxPulso = 0;
long sumaPulso = 0;

float suavizarPulso(int x) {
  sumaPulso -= bufferPulso[idxPulso];
  bufferPulso[idxPulso] = x;
  sumaPulso += x;
  idxPulso = (idxPulso + 1) % N_SUAVE;
  return sumaPulso / (float)N_SUAVE;
}

unsigned long tUltimoPrint = 0;

// =====================================================
// Setup y loop
// =====================================================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_LO_P, INPUT);
  pinMode(PIN_LO_N, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_ECG, ADC_11db);
  analogSetPinAttenuation(PIN_PULSO, ADC_11db);
  iniciarBuzzer();
  enlace::iniciar(ID_NODO_1);
  tAnteriorUs = micros();
}

void loop() {
  enlace::actualizar(); // ESP-NOW: buscar maestro / responder pedidos

  unsigned long ahoraUs = micros();
  if (ahoraUs - tAnteriorUs < T_MUESTRA_US) return;
  tAnteriorUs += T_MUESTRA_US;

  unsigned long ahoraMs = millis();

  int ecg = leerPromedio(PIN_ECG, 8);

  // Guardar muestras para las ondas (el maestro las pide en bloque)
  bool tomarMuestra = (++contadorEcg >= DECIMACION_ECG);
  if (tomarMuestra) {
    contadorEcg = 0;
    enlace::agregarMuestraEcg((uint16_t)ecg);
  }
  float pulso = suavizarPulso(leerPromedio(PIN_PULSO, 4));
  if (tomarMuestra) enlace::agregarMuestraPulso((uint16_t)pulso);
  int loP = digitalRead(PIN_LO_P);
  int loN = digitalRead(PIN_LO_N);
  bool electrodosSueltos = (loP == HIGH || loN == HIGH);

  // --- ECG ---
  if (electrodosSueltos) {
    detEcg.reiniciar();           // no tiene sentido detectar con electrodo suelto
  } else {
    if (detEcg.procesar(ecg, ahoraMs)) bip(ahoraMs); // latido -> bip
  }

  // --- Pulso ---
  detPulso.procesar(pulso, ahoraMs);

  actualizarBuzzer(ahoraMs);

  // Datos listos para cuando el maestro los pida
  enlace::setDatos(detEcg.bpm(ahoraMs), detPulso.bpm(ahoraMs), !electrodosSueltos);

#if MODO_SALIDA == 2
  // Formato: ecg,pulso,lo-,lo+,bpm_ecg,bpm_pulso
  Serial.printf("%d,%.0f,%d,%d,%d,%d\n", ecg, pulso, loN, loP,
                detEcg.bpm(ahoraMs), detPulso.bpm(ahoraMs));
#elif MODO_SALIDA == 1
  Serial.printf(">ecg:%d\n>pulso:%.0f\n", ecg, pulso);
#else
  if (ahoraMs - tUltimoPrint >= 1000) {
    tUltimoPrint = ahoraMs;
    Serial.printf("ECG: %3d lpm | Pulso: %3d lpm | Electrodos: %s\n",
                  detEcg.bpm(ahoraMs),
                  detPulso.bpm(ahoraMs),
                  electrodosSueltos ? "SUELTOS" : "OK");
  }
#endif
}
