/*
  WT32-ETH01 sACN (E1.31) -> 3x DMX (MAX485)
  - 3x Hardware-UART (Serial1, Serial2, Serial/UART0)
  - 128x32 I2C OLED fuer Statusanzeige
  - ESP32 Arduino Core 3.x
 
  Benoetigte Libraries:
    - ESPAsyncE131
    - Adafruit_GFX
    - Adafruit_SSD1306
 
  Pinbelegung (WT32-ETH01):
    Port 1: TX = IO4,  DE/RE = IO2   (Serial1)
    Port 2: TX = IO14, DE/RE = IO15  (Serial2)
    Port 3: TX = IO1,  DE/RE = IO12  (Serial / UART0)
    OLED:   SDA = IO32, SCL = IO33
    IO0 ist der RMII-Takt vom LAN8720 -> NICHT verwenden!
    DE/RE-Pins mit 10k gegen GND ziehen (IO2/IO12/IO15 sind Strapping-Pins).
*/
 
#include <Arduino.h>
#include <WiFi.h>
#include <ETH.h>
#include <ESPAsyncE131.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
 
// ---------------------------------------------------------------------------
// Ethernet (WT32-ETH01 / LAN8720)
// ---------------------------------------------------------------------------
#define ETH_PHY_ADDR    1
#define ETH_POWER_PIN   16
#define ETH_MDC_PIN     23
#define ETH_MDIO_PIN    18
#define ETH_PHY_TYPE    ETH_PHY_LAN8720
#define ETH_CLK_MODE    ETH_CLOCK_GPIO0_IN
 
// Feste IP-Adresse (USE_STATIC_IP auf false setzen fuer DHCP)
#define USE_STATIC_IP   true
const IPAddress staticIP(192, 168, 1, 50);
const IPAddress staticGateway(192, 168, 1, 1);
const IPAddress staticSubnet(255, 255, 255, 0);
const IPAddress staticDNS(192, 168, 1, 1);
 
// ---------------------------------------------------------------------------
// DMX-Ports
// ---------------------------------------------------------------------------
#define NUM_PORTS 3
 
HardwareSerial *const dmxUart[NUM_PORTS] = { &Serial1, &Serial2, &Serial };
const int dmxTxPin[NUM_PORTS] = { 4, 14, 1 };
const int dmxDePin[NUM_PORTS] = { 2, 15, 12 };
 
uint16_t universeForPort[NUM_PORTS] = { 1, 2, 3 };
 
// 0 = Startcode, 1..512 = Kanaele
uint8_t dmxData[NUM_PORTS][513];
 
const uint32_t DMX_SEND_INTERVAL_MS = 30;  // ~33 Hz, ein Frame dauert ~23 ms
uint32_t lastSendMillis[NUM_PORTS] = {0};
 
// ---------------------------------------------------------------------------
// OLED
// ---------------------------------------------------------------------------
#define OLED_SDA_PIN  32
#define OLED_SCL_PIN  33
#define OLED_ADDR     0x3C
#define OLED_WIDTH    128
#define OLED_HEIGHT   32
 
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);
bool oledOk = false;
 
// ---------------------------------------------------------------------------
// sACN
// ---------------------------------------------------------------------------
ESPAsyncE131 e131(NUM_PORTS);
 
uint32_t lastPacketMillis = 0;
bool packetReceived = false;
 
bool ethConnected = false;
IPAddress ethIP;
 
void onEthEvent(arduino_event_id_t event) {
  switch (event) {
    case ARDUINO_EVENT_ETH_START:
      ETH.setHostname("sACN-DMX-Node");
#if USE_STATIC_IP
      ETH.config(staticIP, staticGateway, staticSubnet, staticDNS);
#endif
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      ethConnected = true;
      ethIP = ETH.localIP();
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
    case ARDUINO_EVENT_ETH_STOP:
      ethConnected = false;
      break;
    default:
      break;
  }
}
 
// ---------------------------------------------------------------------------
// DMX senden (mit Break + Mark-After-Break)
// ---------------------------------------------------------------------------
void sendDmx(uint8_t port) {
  HardwareSerial &u = *dmxUart[port];
 
  u.flush();                  // vorheriges Frame fertig senden
  u.updateBaudRate(90000);    // 0x00 bei 90k Baud 8N2 = ~100 us Break + ~22 us MAB
  u.write((uint8_t)0x00);
  u.flush();
  u.updateBaudRate(250000);
  u.write(dmxData[port], 513);  // Startcode + 512 Kanaele (puffert im TX-Buffer)
}
 
// ---------------------------------------------------------------------------
// OLED
// ---------------------------------------------------------------------------
void oledPrintStatus() {
  if (!oledOk) return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
 
  display.setCursor(0, 0);
  display.print("sACN -> 3x DMX");
 
  display.setCursor(0, 10);
  if (ethConnected) {
    display.print("IP: ");
    display.print(ethIP);
  } else {
    display.print("ETH: not connected");
  }
 
  display.setCursor(0, 20);
  display.print("U:");
  for (int i = 0; i < NUM_PORTS; i++) {
    display.print(universeForPort[i]);
    if (i < NUM_PORTS - 1) display.print(",");
  }
  // Zeit seit letztem Paket (MM:SS), oben rechts
  display.setCursor(90, 0);
  if (packetReceived) {
    uint32_t s = (millis() - lastPacketMillis) / 1000;
    display.printf("%02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
  } else {
    display.print("--:--");
  }
 
  display.display();
}
 
// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------
void setup() {
  // DE/RE dauerhaft auf Senden (Node sendet nur)
  for (int i = 0; i < NUM_PORTS; i++) {
    pinMode(dmxDePin[i], OUTPUT);
    digitalWrite(dmxDePin[i], HIGH);
  }
 
  // UARTs: grosser TX-Puffer, damit write() nicht 23 ms blockiert
  for (int i = 0; i < NUM_PORTS; i++) {
    if (dmxUart[i] == &Serial) Serial.end();
    dmxUart[i]->setTxBufferSize(1024);
    dmxUart[i]->begin(250000, SERIAL_8N2, -1, dmxTxPin[i]);
  }
 
  for (int p = 0; p < NUM_PORTS; p++) {
    memset(dmxData[p], 0, sizeof(dmxData[p]));
  }
 
  // OLED
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN);
  oledOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  oledPrintStatus();
 
  // Ethernet
  WiFi.onEvent(onEthEvent);
  ETH.begin(ETH_PHY_TYPE, ETH_PHY_ADDR, ETH_MDC_PIN, ETH_MDIO_PIN, ETH_POWER_PIN, ETH_CLK_MODE);
 
  // sACN (Unicast, Filterung nach Universe im Loop)
  e131.begin(E131_UNICAST);
}
 
// ---------------------------------------------------------------------------
// Loop
// ---------------------------------------------------------------------------
void loop() {
  e131_packet_t packet;
  while (!e131.isEmpty()) {
    e131.pull(&packet);
    lastPacketMillis = millis();
    packetReceived = true;
 
    uint16_t universe = htons(packet.universe);
    uint16_t count = htons(packet.property_value_count);  // inkl. Startcode
    if (count < 1) continue;
    count -= 1;
    if (count > 512) count = 512;
 
    for (int port = 0; port < NUM_PORTS; port++) {
      if (universeForPort[port] == universe) {
        dmxData[port][0] = 0;  // DMX-Startcode immer 0
        memcpy(&dmxData[port][1], &packet.property_values[1], count);
        if (count < 512) memset(&dmxData[port][count + 1], 0, 512 - count);
      }
    }
  }
 
  uint32_t now = millis();
  for (int port = 0; port < NUM_PORTS; port++) {
    if (now - lastSendMillis[port] >= DMX_SEND_INTERVAL_MS) {
      lastSendMillis[port] = now;
      sendDmx(port);
    }
  }
 
  static uint32_t lastOled = 0;
  if (now - lastOled >= 1000) {
    lastOled = now;
    oledPrintStatus();
  }
}
 
