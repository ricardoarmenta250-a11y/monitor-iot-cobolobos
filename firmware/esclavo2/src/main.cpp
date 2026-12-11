// =====================================================
// ESCLAVO 2: GY-906 (MLX90614) - temperatura infrarroja
// Lee la temperatura, la muestra por Serial y se la manda
// al maestro por ESP-NOW cuando la pide.
// =====================================================
#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_MLX90614.h>
#include "enlace_esclavo.h" // ESP-NOW (busca al maestro y responde sus pedidos)

// ---------- Pines I2C ----------
const int PIN_SDA = 21;
const int PIN_SCL = 22;
const uint8_t DIR_MLX = 0x5A; // dirección I2C de fábrica del GY-906

// ---------- Tiempos (sin delay) ----------
const unsigned long INTERVALO_LECTURA_MS  = 1000; // 1 lectura por segundo
const unsigned long INTERVALO_REINTENTO_MS = 2000; // cada cuánto buscar el sensor si se perdió

Adafruit_MLX90614 mlx;
bool sensorOK = false;
unsigned long tLectura = 0;
unsigned long tReintento = 0;

// Últimos valores válidos (los usará ESP-NOW más adelante)
float tempObjeto = NAN;   // lo que apunta el sensor (ej. la frente)
float tempAmbiente = NAN; // temperatura del propio sensor / ambiente

// ¿Contesta algo en la dirección del sensor? (sirve para detectar cable suelto)
bool sensorResponde() {
  Wire.beginTransmission(DIR_MLX);
  return Wire.endTransmission() == 0;
}

bool iniciarSensor() {
  return sensorResponde() && mlx.begin(DIR_MLX, &Wire);
}

void setup() {
  Serial.begin(115200);
  Wire.begin(PIN_SDA, PIN_SCL);
  enlace::iniciar(ID_NODO_2);

  sensorOK = iniciarSensor();
  Serial.println(sensorOK ? "GY-906 detectado"
                          : "GY-906 no responde (revisa SDA, SCL, 3V3 y GND)");
}

void loop() {
  enlace::actualizar(); // ESP-NOW: buscar maestro / responder pedidos
  enlace::setDatos(tempObjeto, tempAmbiente, sensorOK);

  unsigned long ahora = millis();

  // --- Si el sensor no está, reintentar cada 2 s ---
  if (!sensorOK) {
    if (ahora - tReintento >= INTERVALO_REINTENTO_MS) {
      tReintento = ahora;
      sensorOK = iniciarSensor();
      Serial.println(sensorOK ? "GY-906 detectado de nuevo"
                              : "GY-906 sigue sin responder...");
    }
    return;
  }

  // --- Lectura periódica ---
  if (ahora - tLectura >= INTERVALO_LECTURA_MS) {
    tLectura = ahora;

    if (!sensorResponde()) { // se soltó un cable
      sensorOK = false;
      tempObjeto = NAN;
      tempAmbiente = NAN;
      Serial.println("ERROR: sensor desconectado");
      return;
    }

    float objeto = mlx.readObjectTempC();
    float ambiente = mlx.readAmbientTempC();

    // Descartar lecturas imposibles
    if (isnan(objeto) || isnan(ambiente) || objeto < -40 || objeto > 125) {
      Serial.println("Lectura invalida, se ignora");
      return;
    }

    tempObjeto = objeto;
    tempAmbiente = ambiente;
    Serial.printf("Objeto: %.1f °C | Ambiente: %.1f °C\n", tempObjeto, tempAmbiente);
  }
}
