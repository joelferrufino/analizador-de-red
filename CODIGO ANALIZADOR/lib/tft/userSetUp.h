// ============================================================
// User_Setup.h configurado para el Analizador de Red (ESP32)
// Pantalla ILI9341 240x320 SPI en el bus VSPI
// Se usa cuando se compila con Arduino IDE. En PlatformIO la
// misma configuracion llega por build_flags (platformio.ini).
// ============================================================

#define ILI9341_DRIVER

#define TFT_WIDTH  240
#define TFT_HEIGHT 320

// Pines (ESP32 DevKit / NodeMCU-32S)
#define TFT_MISO 19
#define TFT_MOSI 23
#define TFT_SCLK 18
#define TFT_CS    5
#define TFT_DC   27
#define TFT_RST   4
// #define TFT_BL  -1   // backlight por GPIO (opcional)

// Fuentes usadas por el programa (2, 4 y 6) + extras
#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define LOAD_FONT7
#define LOAD_FONT8
#define LOAD_GFXFF
#define SMOOTH_FONT

#define SPI_FREQUENCY       27000000
#define SPI_READ_FREQUENCY  20000000
