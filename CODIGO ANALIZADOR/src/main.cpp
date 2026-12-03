#include <Arduino.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include "esp_system.h"

// ── WiFi / MQTT ────────────────────────────────────────────────────────
// Completar con los datos de TU red antes de subir el programa al ESP32
const char* WIFI_SSID  = "NOMBRE_DE_TU_WIFI";   // solo redes de 2.4 GHz
const char* WIFI_PASS  = "CLAVE_DE_TU_WIFI";
const char* MQTT_HOST  = "IP_DE_TU_PC";         // IP de la PC con Mosquitto (ver "ipconfig")
const int   MQTT_PORT  = 1883;
const char* MQTT_TOPIC = "analizador/mediciones";
// El dashboard marca "sin datos" si pasan más de 3 s sin mensajes (STALE_S),
// por eso se publica cada 1 s y no cada 3 s.
const unsigned long PUBLICAR_CADA_MS = 1000;

// ── Pines ──────────────────────────────────────────────────────────────
#define PIN_ZMPT    35   // ADC1 (solo entrada)
#define PIN_ACS     32   // ADC1
#define PIN_BTN1    26   // pantalla eléctrica
#define PIN_BTN2    25   // pantalla de estado de red

// ── Calibración (sin cambios) ──────────────────────────────────────────
// Recalibrado (ZMPT en GPIO 35): mostraba 237 V con 227 V medidos con
// multímetro -> 1421.8 x 227 / 237 = 1361.8
float FACTOR_ZMPT    = 1361.8;
float FACTOR_ACS     = 1.40;
const float SENS_ACS = 0.100; 
// Por debajo de este valor la corriente se muestra como 0. Con el ACS712-20A
// cada paso del ADC equivale a ~8 mA, así que el ruido normal da 0.03-0.1 A
// aunque no circule nada. Con 220 V conectados y sin carga se midió ruido de
// hasta 0.11 A, así que el umbral queda en 0.20 A (unos 44 VA a 220 V).
const float UMBRAL_I = 0.20;
const float UMBRAL_V = 30.0;

// Ventana de medición: 100 ms = exactamente 5 ciclos de red de 50 Hz.
// Medir ciclos completos evita que el RMS "baile" según dónde cae el corte.
const uint32_t VENTANA_US = 100000;

// ── Variables globales ─────────────────────────────────────────────────
float vFiltrado = 0.0;
float iFiltrado = 0.0;
int pantallaActiva = 1; // 1 = eléctrica, 2 = estado de red
uint32_t mensajesEnviados = 0;   // publicaciones MQTT exitosas desde que arrancó

// Botones: los lee una tarea aparte cada 5 ms (ver tareaBotones) y avisa
// al loop con estas banderas. Así no se pierde ninguna pulsación mientras se mide.
volatile bool btn1Pulsado = false;
volatile bool btn2Pulsado = false;

unsigned long ultimoPublicar = 0;
unsigned long ultimoIntentoWifi = 0;
unsigned long ultimoIntentoMqtt = 0;

// Texto que hay en pantalla, para redibujar solo cuando cambia (evita parpadeo)
char cacheV[20], cacheI[20], cacheP[20];
// Pantalla de red: una caché por renglón (WiFi, señal, IP, MQTT, enviados, encendido)
const int RENGLONES_RED = 6;
char cacheRed[RENGLONES_RED][20];

TFT_eSPI tft = TFT_eSPI();
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

// ── Utilidades ─────────────────────────────────────────────────────────
const char* motivoReinicio() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "encendido normal";
    case ESP_RST_SW:       return "reinicio por software";
    case ESP_RST_PANIC:    return "error del programa (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "watchdog (programa colgado)";
    case ESP_RST_BROWNOUT: return "BAJA TENSION (brownout): revisar alimentacion";
    default:               return "otro";
  }
}

const char* textoEstadoWifi(wl_status_t s) {
  switch (s) {
    case WL_IDLE_STATUS:     return "inactivo";
    case WL_NO_SSID_AVAIL:   return "no encuentra la red";
    case WL_CONNECT_FAILED:  return "fallo al conectar (clave?)";
    case WL_CONNECTION_LOST: return "conexion perdida";
    case WL_DISCONNECTED:    return "desconectado";
    case WL_CONNECTED:       return "conectado";
    default:                 return "otro";
  }
}

void limpiarCaches() {
  cacheV[0] = cacheI[0] = cacheP[0] = '\0';
  for (int i = 0; i < RENGLONES_RED; i++) cacheRed[i][0] = '\0';
}

// Calidad de la señal WiFi según el RSSI (en dBm, más cerca de 0 = mejor)
const char* calidadSenal(int rssi) {
  if (rssi >= -60) return "buena";
  if (rssi >= -75) return "regular";
  return "debil";
}

// ── Medición RMS de una señal AC (ZMPT / ACS) ──────────────────────────
// Una sola pasada: el offset (punto medio) sale de la misma ventana.
// Para diagnóstico se guarda la media (continua) y el RMS (alterna) de cada
// pin en cuentas del ADC (0-4095), sin umbrales ni filtros.
// También el mínimo y el máximo, para ver si la onda llega "recortada".
struct DiagADC { float media; float rms; int minimo; int maximo; };
DiagADC diagZmpt = {0, 0, 0, 0}, diagAcs = {0, 0, 0, 0};

float medirRMS(uint8_t pin, DiagADC* diag) {
  double suma = 0.0, sumaCuad = 0.0;
  uint32_t n = 0;
  int vMin = 4095, vMax = 0;
  uint32_t t0 = micros();
  while ((uint32_t)(micros() - t0) < VENTANA_US) {
    int v = analogRead(pin);
    if (v < vMin) vMin = v;
    if (v > vMax) vMax = v;
    suma += v;
    sumaCuad += (double)v * (double)v;
    n++;
    delayMicroseconds(50);
  }
  if (n < 2) return 0.0;
  double media = suma / n;
  double varianza = sumaCuad / n - media * media;
  if (varianza < 0.0) varianza = 0.0;
  diag->media = (float)media;
  diag->rms = (float)sqrt(varianza);
  diag->minimo = vMin;
  diag->maximo = vMax;
  return diag->rms;
}

// Imprime cada 2 s qué "ve" el ADC en cada pin. Sirve para saber si cada
// sensor está en el pin que el código cree:
//  - ZMPT/ACS alimentados a 3.3 V: media cerca de 1.65 V
//  - pin al aire: media cualquiera y RMS chico o irregular
//  - con 220 V conectados, el pin del ZMPT tiene que mostrar RMS grande
void diagnosticoADC() {
  static unsigned long ultimo = 0;
  if (millis() - ultimo < 2000) return;
  ultimo = millis();
  const float k = 3.3 / 4095.0;   // cuentas -> volts
  Serial.printf("ZMPT(GPIO %d): media %.2f V, min %.2f V, max %.2f V, rms %.0f -> %.1f V"
                "  |  ACS(GPIO %d): media %.2f V, rms %.0f\n",
                PIN_ZMPT, diagZmpt.media * k, diagZmpt.minimo * k,
                diagZmpt.maximo * k, diagZmpt.rms, vFiltrado,
                PIN_ACS, diagAcs.media * k, diagAcs.rms);
  // Si la onda toca los extremos del ADC (o del amplificador del módulo),
  // se aplana la punta y el RMS da cualquier cosa.
  if (diagZmpt.minimo < 80 || diagZmpt.maximo > 3700) {
    Serial.println("   !! ZMPT: la onda llega al limite del ADC (recorte). "
                   "Bajar la ganancia con el preset del modulo.");
  }
}

float obtenerVoltajeRMS() {
  float rmsADC = medirRMS(PIN_ZMPT, &diagZmpt);
  float voltaje = (rmsADC / 2048.0) * FACTOR_ZMPT;
  return (voltaje < UMBRAL_V) ? 0.0 : voltaje;
}

float obtenerCorrienteRMS() {
  float rmsADC = medirRMS(PIN_ACS, &diagAcs);
  float voltRMS = rmsADC * (3.3 / 4095.0);
  float corriente = (voltRMS / SENS_ACS) * FACTOR_ACS;
  return (corriente < UMBRAL_I) ? 0.0 : corriente;
}

// ── Pantalla: indicadores de red (arriba a la derecha) ─────────────────
void dibujarEstadoRed(bool forzar) {
  static int8_t wAnt = -1, mAnt = -1;
  int8_t w = (WiFi.status() == WL_CONNECTED) ? 1 : 0;
  int8_t m = mqtt.connected() ? 1 : 0;
  if (forzar) { wAnt = -1; mAnt = -1; }
  if (w == wAnt && m == mAnt) return;
  wAnt = w;
  mAnt = m;

  tft.setTextSize(1);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("WiFi", 240, 6);
  tft.fillCircle(280, 10, 4, w ? TFT_GREEN : TFT_RED);
  tft.drawString("MQTT", 240, 20);
  tft.fillCircle(280, 24, 4, m ? TFT_GREEN : TFT_RED);
}

// ── Layouts ────────────────────────────────────────────────────────────
void dibujarLayoutElectrico() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextSize(2);
  tft.drawString("ANALIZADOR DE RED", 10, 8);
  tft.drawFastHLine(0, 33, 320, TFT_CYAN);

  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("Tension:", 10, 45);

  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.drawString("Corriente:", 10, 100);

  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.drawString("Potencia:", 10, 155);

  limpiarCaches();
  dibujarEstadoRed(true);
}

// Pantalla 2: etiquetas fijas a la izquierda, valores a partir de X_VALOR_RED
const int Y_RED[RENGLONES_RED] = {50, 80, 110, 140, 170, 200};
const int X_VALOR_RED = 130;

void dibujarLayoutRed() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextSize(2);
  tft.drawString("ESTADO DE RED", 10, 8);
  tft.drawFastHLine(0, 33, 320, TFT_CYAN);

  const char* etiquetas[RENGLONES_RED] =
      {"WiFi:", "Senal:", "IP:", "MQTT:", "Enviados:", "Encendido:"};
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  for (int i = 0; i < RENGLONES_RED; i++) {
    tft.drawString(etiquetas[i], 10, Y_RED[i]);
  }

  limpiarCaches();
  dibujarEstadoRed(true);
}

// ── Botones ────────────────────────────────────────────────────────────
// Antes los botones iban por interrupción (FALLING). Con 220 V conectados,
// los cables de los botones captan ruido de la red (50 Hz): cada pico hacía
// saltar la interrupción como si se hubiera apretado el botón, y la pantalla
// cambiaba sola. Ahora un botón cuenta como apretado solo si se lee en LOW
// de forma CONTINUA durante 60 ms. El ruido de 50 Hz cambia cada 10 ms,
// así que nunca llega a cumplir esa condición; un dedo sí.
const uint8_t MUESTRAS_PULSADO = 12;   // 12 lecturas x 5 ms = 60 ms seguidos

struct Boton {
  uint8_t pin;
  volatile bool* bandera;
  uint8_t cuenta;     // lecturas seguidas en LOW
  bool listo;         // true si se soltó desde la última pulsación
};

Boton botones[2] = {
  {PIN_BTN1, &btn1Pulsado, 0, false},
  {PIN_BTN2, &btn2Pulsado, 0, false},
};

void tareaBotones(void*) {
  for (;;) {
    for (Boton& b : botones) {
      if (digitalRead(b.pin) == LOW) {
        if (b.cuenta < 255) b.cuenta++;
        if (b.cuenta == MUESTRAS_PULSADO && b.listo) {
          *b.bandera = true;
          b.listo = false;   // no repite mientras se mantenga apretado
        }
      } else {
        b.cuenta = 0;
        b.listo = true;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void leerBotones() {
  if (btn1Pulsado) {
    btn1Pulsado = false;
    if (pantallaActiva != 1) {
      pantallaActiva = 1;
      dibujarLayoutElectrico();
    }
  }
  if (btn2Pulsado) {
    btn2Pulsado = false;
    if (pantallaActiva != 2) {
      pantallaActiva = 2;
      dibujarLayoutRed();
    }
  }
}

// ── Sensores (se miden siempre, se vean o no en pantalla) ──────────────
void actualizarElectricas() {
  float vNuevo = obtenerVoltajeRMS();
  float iNuevo = obtenerCorrienteRMS();

  if (vNuevo <= 0.0)          vFiltrado = 0.0;
  else if (vFiltrado == 0.0)  vFiltrado = vNuevo;
  else                        vFiltrado = vFiltrado * 0.75 + vNuevo * 0.25;

  if (iNuevo <= 0.0)          iFiltrado = 0.0;
  else if (iFiltrado == 0.0)  iFiltrado = iNuevo;
  else                        iFiltrado = iFiltrado * 0.70 + iNuevo * 0.30;
}

// ── Pantallas ──────────────────────────────────────────────────────────
// Dibuja el texto solo si cambió. setTextPadding rellena el fondo sin fillRect
// (borra hasta x = 310, así no quedan restos de un texto anterior más largo).
void mostrarValor(const char* texto, char* anterior, size_t tam,
                  int y, uint16_t color, uint8_t tamTexto, int x = 10) {
  if (strcmp(texto, anterior) == 0) return;
  strlcpy(anterior, texto, tam);
  tft.setTextSize(tamTexto);
  tft.setTextColor(color, TFT_BLACK);
  tft.setTextPadding(310 - x);
  tft.drawString(texto, x, y);
  tft.setTextPadding(0);
}

void mostrarPantallaElectrica() {
  float potencia = vFiltrado * iFiltrado;
  char buf[20];

  snprintf(buf, sizeof(buf), "%.1f V", vFiltrado);
  mostrarValor(buf, cacheV, sizeof(cacheV), 65, TFT_WHITE, 3);

  snprintf(buf, sizeof(buf), "%.2f A", iFiltrado);
  mostrarValor(buf, cacheI, sizeof(cacheI), 120, TFT_GREEN, 3);

  // V x I = potencia aparente, por eso se muestra en VA y no en W
  snprintf(buf, sizeof(buf), "%.1f VA", potencia);
  mostrarValor(buf, cacheP, sizeof(cacheP), 175, TFT_ORANGE, 3);
}

// Escribe un renglón de la pantalla de red (solo si cambió el texto)
void renglonRed(int i, const char* texto, uint16_t color) {
  mostrarValor(texto, cacheRed[i], sizeof(cacheRed[i]),
               Y_RED[i], color, 2, X_VALOR_RED);
}

void mostrarPantallaRed() {
  char buf[20];
  bool wifiOk = (WiFi.status() == WL_CONNECTED);
  bool mqttOk = mqtt.connected();

  // 0) WiFi (textos cortos: entran como mucho 15 letras en el renglón)
  const char* txtWifi;
  switch (WiFi.status()) {
    case WL_CONNECTED:      txtWifi = "conectado";    break;
    case WL_NO_SSID_AVAIL:  txtWifi = "no ve la red"; break;
    case WL_CONNECT_FAILED: txtWifi = "clave?";       break;
    default:                txtWifi = "desconectado"; break;
  }
  renglonRed(0, txtWifi, wifiOk ? TFT_GREEN : TFT_RED);

  // 1) Señal y 2) IP: solo tienen sentido con el WiFi conectado
  if (wifiOk) {
    int rssi = WiFi.RSSI();
    snprintf(buf, sizeof(buf), "%d dBm %s", rssi, calidadSenal(rssi));
    renglonRed(1, buf, rssi >= -75 ? TFT_WHITE : TFT_ORANGE);
    renglonRed(2, WiFi.localIP().toString().c_str(), TFT_WHITE);
  } else {
    renglonRed(1, "---", TFT_DARKGREY);
    renglonRed(2, "---", TFT_DARKGREY);
  }

  // 3) MQTT: si falla, muestra el código de error (rc) de PubSubClient
  if (mqttOk) {
    renglonRed(3, "conectado", TFT_GREEN);
  } else {
    snprintf(buf, sizeof(buf), "error rc=%d", mqtt.state());
    renglonRed(3, buf, TFT_RED);
  }

  // 4) Mensajes publicados con éxito
  snprintf(buf, sizeof(buf), "%lu", (unsigned long)mensajesEnviados);
  renglonRed(4, buf, TFT_WHITE);

  // 5) Tiempo encendido (HH:MM:SS), calculado con millis()
  unsigned long s = millis() / 1000;
  snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu", s / 3600, (s / 60) % 60, s % 60);
  renglonRed(5, buf, TFT_WHITE);
}

// ── WiFi / MQTT (sin bloquear el loop) ─────────────────────────────────
void mantenerConexiones() {
  // Diagnóstico: muestra una sola vez los datos de red al conectar
  static bool wifiAvisado = false;
  if (WiFi.status() == WL_CONNECTED && !wifiAvisado) {
    wifiAvisado = true;
    Serial.println("──────── WiFi conectado ────────");
    Serial.print("Red:      "); Serial.println(WIFI_SSID);
    Serial.print("IP ESP32: "); Serial.println(WiFi.localIP());
    Serial.print("Gateway:  "); Serial.println(WiFi.gatewayIP());
    Serial.print("Señal:    "); Serial.print(WiFi.RSSI()); Serial.println(" dBm");
    Serial.print("Broker:   "); Serial.print(MQTT_HOST);
    Serial.print(":"); Serial.println(MQTT_PORT);
    Serial.println("────────────────────────────────");
  }
  if (WiFi.status() != WL_CONNECTED) wifiAvisado = false;

  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - ultimoIntentoWifi > 10000) {
      ultimoIntentoWifi = millis();
      Serial.printf("Conectando WiFi a '%s'... (estado: %s)\n",
                    WIFI_SSID, textoEstadoWifi(WiFi.status()));
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
    return;
  }

  if (!mqtt.connected()) {
    if (millis() - ultimoIntentoMqtt > 5000) {
      ultimoIntentoMqtt = millis();
      // ID único por placa: si dos ESP32 usan el mismo, el broker los desconecta entre sí
      char clientId[32];
      snprintf(clientId, sizeof(clientId), "esp32-analizador-%04X",
               (unsigned int)((ESP.getEfuseMac() >> 32) & 0xFFFF));
      Serial.printf("Conectando MQTT a %s... ", MQTT_HOST);
      if (mqtt.connect(clientId)) {
        Serial.println("OK");
      } else {
        Serial.printf("fallo, rc=%d\n", mqtt.state());
      }
    }
    return;
  }

  mqtt.loop();
}

void publicarMediciones() {
  if (!mqtt.connected()) return;
  if (millis() - ultimoPublicar < PUBLICAR_CADA_MS) return;
  ultimoPublicar = millis();

  StaticJsonDocument<256> doc;
  doc["voltaje"]   = roundf(vFiltrado * 10) / 10.0;
  doc["corriente"] = roundf(iFiltrado * 100) / 100.0;
  doc["potencia"]  = roundf(vFiltrado * iFiltrado * 10) / 10.0;

  char buffer[256];
  size_t n = serializeJson(doc, buffer);
  bool ok = mqtt.publish(MQTT_TOPIC, (const uint8_t*)buffer, n);
  if (ok) mensajesEnviados++;

  Serial.print(buffer);
  Serial.println(ok ? "" : "   <-- ERROR al publicar");
}

// ── Vigilancia de la pantalla ──────────────────────────────────────────
// Si la pantalla sufre un bajón de tensión o un pico de ruido, su controlador
// (ILI9341) se reinicia solo y queda "dormido": se ve todo BLANCO aunque el
// ESP32 siga funcionando. Para detectarlo se le pregunta a la pantalla su
// estado con el comando 0x0A (Read Display Power Mode, se lee por MISO).
// Bits que tienen que estar en 1 si está funcionando bien:
//   bit 4 = salió del modo sleep, bit 3 = modo normal, bit 2 = display encendido
const uint8_t ILI_ESTADO_OK = 0x1C;
bool pantallaVerificable = false;    // false si MISO no responde (no se puede leer)
uint16_t reiniciosPantalla = 0;
unsigned long ultimaVerificacion = 0;

bool pantallaFuncionando() {
  uint8_t estado = tft.readcommand8(0x0A);
  return (estado & ILI_ESTADO_OK) == ILI_ESTADO_OK;
}

void iniciarPantalla() {
  tft.init();
  tft.setRotation(1);
  if (pantallaActiva == 1) dibujarLayoutElectrico();
  else                     dibujarLayoutRed();
}

void vigilarPantalla() {
  if (!pantallaVerificable) return;
  if (millis() - ultimaVerificacion < 3000) return;
  ultimaVerificacion = millis();

  if (pantallaFuncionando()) return;

  // Se confirma con una segunda lectura para no reiniciar por un error aislado
  delay(5);
  if (pantallaFuncionando()) return;

  reiniciosPantalla++;
  Serial.printf("!! La pantalla se reinicio sola (vez %u, a los %lu s). "
                "Revisar alimentacion y cables de la pantalla.\n",
                reiniciosPantalla, millis() / 1000);
  iniciarPantalla();
}

// ── Setup ──────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("=== Analizador de red ===");
  Serial.printf("Ultimo reinicio: %s\n", motivoReinicio());

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  pinMode(PIN_BTN1, INPUT_PULLUP);
  pinMode(PIN_BTN2, INPUT_PULLUP);
  // Tarea que lee los botones cada 5 ms, en paralelo con el loop
  xTaskCreatePinnedToCore(tareaBotones, "botones", 2048, nullptr, 2, nullptr, 1);

  // Reset de la pantalla (tft.init() también lo hace; se deja por compatibilidad)
  pinMode(4, OUTPUT);
  digitalWrite(4, LOW);
  delay(150);
  digitalWrite(4, HIGH);
  delay(150);

  iniciarPantalla();

  // ¿Se puede leer el estado de la pantalla? Si MISO (GPIO 19) no está
  // conectado, la lectura da cualquier cosa y la vigilancia se desactiva.
  pantallaVerificable = pantallaFuncionando();
  Serial.printf("Vigilancia de pantalla: %s (estado 0x%02X)\n",
                pantallaVerificable ? "activa" : "DESACTIVADA, revisar MISO",
                tft.readcommand8(0x0A));

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);   // no escribe las credenciales en la flash en cada begin()
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(2);  // si el broker no responde, no bloquea más de 2 s
}

// ── Loop ───────────────────────────────────────────────────────────────
void loop() {
  leerBotones();
  mantenerConexiones();

  actualizarElectricas();   // ~200 ms (2 ventanas de 100 ms)

  dibujarEstadoRed(false);
  if (pantallaActiva == 1) mostrarPantallaElectrica();
  else                     mostrarPantallaRed();

  publicarMediciones();
  diagnosticoADC();
  vigilarPantalla();
  delay(10);
}
