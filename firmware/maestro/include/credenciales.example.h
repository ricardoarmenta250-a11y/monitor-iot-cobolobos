// =====================================================
// credenciales.h  -  REDES WIFI Y BROKER MQTT
// ¡NO SUBIR A GITHUB! (agregar a .gitignore)
//
// El maestro busca cuál de estas redes está disponible y se conecta
// a la que tenga mejor señal. Cada red tiene su propia IP de broker
// (la IP que tiene tu laptop en ESA red, se ve con "ipconfig").
// =====================================================
#pragma once

struct RedWifi {
  const char *ssid;
  const char *clave;
  const char *broker; // IP de la laptop con Mosquitto en esa red
};

const RedWifi REDES[] = {
  // nombre de la red,   contraseña,                 IP de la laptop
  {"INFINITUM208C",      "PON_AQUI_TU_CONTRASENA",   "192.168.1.78"},   // casa
  {"NOMBRE_RED_UNI",     "CLAVE_UNI",                "IP_LAPTOP_UNI"},  // universidad
  {"NOMBRE_HOTSPOT",     "CLAVE_HOTSPOT",            "IP_LAPTOP_HOTSPOT"}, // hotspot del celular
};
const int N_REDES = sizeof(REDES) / sizeof(REDES[0]);

const int MQTT_PUERTO = 1883;
