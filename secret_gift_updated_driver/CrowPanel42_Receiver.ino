/*
  CrowPanel 4.2" E-Paper MQTT Message Receiver + microSD Archive

  Board: Elecrow CrowPanel ESP32 4.2" E-Paper HMI, 400x300
  MCU: ESP32-S3
  Display: Elecrow's updated EPD driver for the newer 4.2-inch panel revision

  Drivers/libraries:
    - Elecrow EPD driver files bundled beside this sketch
    - PubSubClient by Nick O'Leary
    - SD, SPI, WiFi (included with ESP32 Arduino core)

  SD card:
    Format the microSD card as FAT32.
    Built-in TF slot uses its own SPI bus:
      CS=GPIO10, MOSI=GPIO40, MISO=GPIO13, SCLK=GPIO39

  CrowPanel controls (active LOW):
    Rotary UP    = GPIO6 (older message)
    Rotary DOWN  = GPIO4 (newer message)
    Rotary PRESS = GPIO5 (jump to newest)

  MQTT wire format:
    V1|YYYY-MM-DD|message text|30000 HEX characters

  Archive format:
    /000001.dat, /000002.dat, ...
    Each file contains:
      4 bytes  "EINK"
      11 bytes date string (YYYY-MM-DD plus NUL)
      121 bytes message string (NUL padded)
      15000 bytes packed monochrome bitmap
*/

#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <SPI.h>
#include <SD.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "EPD.h"
#include "EPD_GUI.h"

// ---------------- Wi-Fi and MQTT ----------------
const char* MQTT_HOST = "broker.emqx.io";
const uint16_t MQTT_PORT = 1883;

// Payload: "V1|" + 10-byte date + "|" + up to 80 text bytes + "|" + 30000 hex bytes.
constexpr uint16_t MQTT_BUFFER_SIZE = 32200;

// ---------------- E-paper display pinout ----------------
#define EPD_PWR      7
#define EPD_AUX_PWR 41

// ---------------- Built-in microSD slot ----------------
#define SD_CS    10
#define SD_MOSI  40
#define SD_MISO  13
#define SD_SCK   39

// ---------------- Rotary switch ----------------
#define ROTARY_DOWN  4
#define ROTARY_PRESS 5
#define ROTARY_UP    6

// ---------------- Bitmap and archive ----------------
constexpr uint16_t SCREEN_WIDTH = 400;
constexpr uint16_t SCREEN_HEIGHT = 300;
constexpr size_t BITMAP_BYTES = (SCREEN_WIDTH * SCREEN_HEIGHT) / 8;
constexpr size_t HEX_LENGTH = BITMAP_BYTES * 2;
constexpr size_t DATE_FIELD_SIZE = 11;
constexpr size_t TEXT_FIELD_SIZE = 121;
constexpr size_t ARCHIVE_HEADER_SIZE = 4 + DATE_FIELD_SIZE + TEXT_FIELD_SIZE;
constexpr uint8_t HEADER_HEIGHT = 43;

uint8_t bitmap[BITMAP_BYTES];
uint8_t incomingBitmap[BITMAP_BYTES]; // Static storage; do not put 15 KB on the callback stack.
char currentDate[DATE_FIELD_SIZE] = "---- -- --";
char currentMessage[TEXT_FIELD_SIZE] = "";
uint32_t newestMessageId = 0;
uint32_t currentMessageId = 0;
bool sdReady = false;

SPIClass sdSPI(HSPI);

uint8_t displayBuffer[BITMAP_BYTES];

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool validDate(const char* s) {
  if (strlen(s) != 10) return false;
  for (int i = 0; i < 10; ++i) {
    if (i == 4 || i == 7) {
      if (s[i] != '-') return false;
    } else if (!isdigit((unsigned char)s[i])) {
      return false;
    }
  }
  return true;
}

void showStatus(const char* line1, const char* line2 = "") {
  EPD_RESET();
  delay(50);
  EPD_Init();
  delay(50);
  Paint_NewImage(displayBuffer, SCREEN_WIDTH, SCREEN_HEIGHT, ROTATE_0, WHITE);
  EPD_Full(WHITE);
  EPD_ShowString(12, 8, line1, 16, BLACK);
  if (line2 && line2[0]) EPD_ShowString(12, 29, line2, 12, BLACK);
  EPD_Display_Fast(displayBuffer);
  delay(100);
  EPD_Sleep();
}

void drawCurrentMessage() {
  EPD_RESET();
  delay(50);
  EPD_Init();
  delay(50);
  Paint_NewImage(displayBuffer, SCREEN_WIDTH, SCREEN_HEIGHT, ROTATE_0, WHITE);

  // Sender bitmap uses 1=black; Elecrow's framebuffer uses 0=black.
  for (size_t i = 0; i < BITMAP_BYTES; ++i) displayBuffer[i] = (uint8_t)~bitmap[i];

  EPD_ClearWindows(0, 0, SCREEN_WIDTH, HEADER_HEIGHT, WHITE);
  EPD_DrawLine(0, HEADER_HEIGHT - 1, SCREEN_WIDTH - 1, HEADER_HEIGHT - 1, BLACK);
  EPD_ShowString(6, 3, currentDate, 12, BLACK);

  char idLabel[24];
  snprintf(idLabel, sizeof(idLabel), "MESSAGE #%06lu",
           (unsigned long)currentMessageId);
  uint16_t idWidth = (uint16_t)strlen(idLabel) * 6;
  EPD_ShowString(SCREEN_WIDTH - idWidth - 6, 3, idLabel, 12, BLACK);

  char textLine[65];
  const size_t textLength = strlen(currentMessage);
  if (textLength > 64) {
    memcpy(textLine, currentMessage, 61);
    memcpy(textLine + 61, "...", 4);
  } else {
    memcpy(textLine, currentMessage, textLength + 1);
  }
  EPD_ShowString(6, 25, textLine, 12, BLACK);

  EPD_Display_Fast(displayBuffer);
  delay(100);
  EPD_Sleep();

  Serial.printf("Displayed message #%lu (%s)\n",
                (unsigned long)currentMessageId, currentDate);
}

bool parseMessage(byte* payload, unsigned int length,
                  char* dateOut, char* textOut, uint8_t* bitmapOut) {
  // Minimum: V1| + date + | + empty text + | + bitmap hex.
  if (length < 3 + 10 + 1 + 1 + HEX_LENGTH) return false;

  // Header is ASCII: V1|YYYY-MM-DD|text|HEX...
  if (payload[0] != 'V' || payload[1] != '1' || payload[2] != '|') return false;

  int dateEnd = -1;
  for (unsigned int i = 3; i < length; ++i) {
    if (payload[i] == '|') {
      dateEnd = (int)i;
      break;
    }
  }
  if (dateEnd != 13) return false; // Exactly 10 date characters after "V1|".

  char dateTemp[11];
  memcpy(dateTemp, payload + 3, 10);
  dateTemp[10] = '\0';
  if (!validDate(dateTemp)) return false;

  int textEnd = -1;
  for (unsigned int i = dateEnd + 1; i < length; ++i) {
    if (payload[i] == '|') {
      textEnd = (int)i;
      break;
    }
  }
  if (textEnd < 0) return false;

  const size_t textLength = (size_t)(textEnd - dateEnd - 1);
  if (textLength > 80) return false;
  for (size_t i = 0; i < textLength; ++i) {
    const uint8_t c = payload[dateEnd + 1 + i];
    if (c < 32 || c > 126 || c == '|') return false;
  }
  if (length - (unsigned int)textEnd - 1 != HEX_LENGTH) return false;

  // Validate every hex digit before accepting the message.
  const unsigned int hexStart = (unsigned int)textEnd + 1;
  for (size_t i = 0; i < HEX_LENGTH; ++i) {
    if (hexValue((char)payload[hexStart + i]) < 0) return false;
  }

  memcpy(dateOut, dateTemp, sizeof(dateTemp));
  memset(textOut, 0, TEXT_FIELD_SIZE);
  if (textLength) {
    memcpy(textOut, payload + dateEnd + 1, textLength);
  }

  for (size_t i = 0; i < BITMAP_BYTES; ++i) {
    const int hi = hexValue((char)payload[hexStart + i * 2]);
    const int lo = hexValue((char)payload[hexStart + i * 2 + 1]);
    bitmapOut[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

bool getMessagePath(uint32_t id, char* path, size_t pathSize) {
  const int n = snprintf(path, pathSize, "/%06lu.dat", (unsigned long)id);
  return n > 0 && (size_t)n < pathSize;
}

uint32_t findNewestMessageId() {
  if (!sdReady) return 0;

  File root = SD.open("/");
  if (!root) return 0;

  uint32_t maxId = 0;
  File entry = root.openNextFile();

  while (entry) {
    if (!entry.isDirectory()) {
      const char* name = entry.name();
      const char* base = strrchr(name, '/');
      base = base ? base + 1 : name;

      unsigned long parsed = 0;
      char extra = '\0';
      if (sscanf(base, "%6lu.dat%c", &parsed, &extra) == 1 && parsed > maxId) {
        const uint32_t candidate = (uint32_t)parsed;
        char path[20];
        if (getMessagePath(candidate, path, sizeof(path))) {
          File record = SD.open(path, FILE_READ);
          if (record && record.size() == ARCHIVE_HEADER_SIZE + BITMAP_BYTES) {
            char magic[4], dateField[DATE_FIELD_SIZE];
            const bool valid = record.read((uint8_t*)magic, sizeof(magic)) == sizeof(magic) &&
              memcmp(magic, "EINK", sizeof(magic)) == 0 &&
              record.read((uint8_t*)dateField, sizeof(dateField)) == sizeof(dateField);
            record.close();
            if (valid) {
              dateField[DATE_FIELD_SIZE - 1] = '\0';
              if (validDate(dateField)) maxId = candidate;
            }
          } else if (record) {
            record.close();
          }
        }
      }
    }
    entry.close();
    entry = root.openNextFile();
  }

  root.close();
  return maxId;
}

bool saveMessageToSD(uint32_t id, const char* date, const char* message,
                     const uint8_t* imageData) {
  if (!sdReady) return false;

  char path[20];
  if (!getMessagePath(id, path, sizeof(path))) return false;

  // Arduino SD FILE_WRITE appends to an existing file; replace stale/corrupt IDs.
  if (SD.exists(path) && !SD.remove(path)) {
    Serial.printf("Could not replace existing archive file %s\n", path);
    return false;
  }

  File file = SD.open(path, FILE_WRITE);
  if (!file) {
    Serial.printf("Could not create archive file %s\n", path);
    return false;
  }

  const char magic[4] = {'E', 'I', 'N', 'K'};
  char dateField[DATE_FIELD_SIZE] = {0};
  char textField[TEXT_FIELD_SIZE] = {0};
  strncpy(dateField, date, DATE_FIELD_SIZE - 1);
  strncpy(textField, message, TEXT_FIELD_SIZE - 1);

  bool ok = true;
  if (file.write((const uint8_t*)magic, sizeof(magic)) != sizeof(magic)) ok = false;
  if (file.write((const uint8_t*)dateField, sizeof(dateField)) != sizeof(dateField)) ok = false;
  if (file.write((const uint8_t*)textField, sizeof(textField)) != sizeof(textField)) ok = false;
  if (file.write(imageData, BITMAP_BYTES) != BITMAP_BYTES) ok = false;

  file.flush();
  file.close();

  if (!ok) {
    SD.remove(path);
    Serial.println("SD write failed; incomplete archive file removed.");
    return false;
  }

  Serial.printf("Saved message #%lu to %s\n", (unsigned long)id, path);
  return true;
}

bool loadMessageFromSD(uint32_t id) {
  if (!sdReady || id == 0) return false;

  char path[20];
  if (!getMessagePath(id, path, sizeof(path))) return false;

  File file = SD.open(path, FILE_READ);
  if (!file) return false;

  char magic[4];
  char dateField[DATE_FIELD_SIZE];
  char textField[TEXT_FIELD_SIZE];

  bool ok = true;
  if (file.read((uint8_t*)magic, sizeof(magic)) != sizeof(magic)) ok = false;
  if (ok && memcmp(magic, "EINK", 4) != 0) ok = false;
  if (ok && file.read((uint8_t*)dateField, sizeof(dateField)) != sizeof(dateField)) ok = false;
  if (ok && file.read((uint8_t*)textField, sizeof(textField)) != sizeof(textField)) ok = false;
  if (ok && file.read(bitmap, BITMAP_BYTES) != BITMAP_BYTES) ok = false;
  file.close();

  if (!ok) {
    Serial.printf("Archive file %s is invalid or incomplete.\n", path);
    return false;
  }

  dateField[DATE_FIELD_SIZE - 1] = '\0';
  textField[TEXT_FIELD_SIZE - 1] = '\0';
  if (!validDate(dateField)) return false;

  strncpy(currentDate, dateField, sizeof(currentDate));
  strncpy(currentMessage, textField, sizeof(currentMessage));
  currentMessageId = id;
  return true;
}

void displayNewestMessageOrBlank() {
  newestMessageId = findNewestMessageId();

  if (newestMessageId > 0 && loadMessageFromSD(newestMessageId)) {
    drawCurrentMessage();
  } else {
    currentMessageId = 0;
    strcpy(currentDate, "NO MESSAGES");
    currentMessage[0] = '\0';
    memset(bitmap, 0, sizeof(bitmap));
    showStatus("E-Ink Messenger", sdReady ? "Waiting for first message..." : "SD card not available");
  }
}

void handleIncomingMessage(byte* payload, unsigned int length) {
  char receivedDate[DATE_FIELD_SIZE];
  char receivedText[TEXT_FIELD_SIZE];
  if (!parseMessage(payload, length, receivedDate, receivedText, incomingBitmap)) {
    Serial.println("Rejected malformed MQTT message.");
    return;
  }

  if (!sdReady) {
    Serial.println("Message received, but SD is unavailable; not archived.");
    return;
  }

  const uint32_t newId = newestMessageId + 1;
  if (!saveMessageToSD(newId, receivedDate, receivedText, incomingBitmap)) {
    Serial.println("Message was not displayed because archive save failed.");
    return;
  }

  newestMessageId = newId;
  if (loadMessageFromSD(newId)) {
    drawCurrentMessage();
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (strcmp(topic, MQTT_TOPIC) != 0) return;
  handleIncomingMessage(payload, length);
}

void connectToWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to Wi-Fi: %s\n", WIFI_SSID);

  uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 30000) {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("\nWi-Fi connection timed out; will retry.");
    return;
  }

  Serial.println();
  Serial.print("Wi-Fi IP: ");
  Serial.println(WiFi.localIP());
}

void connectToMQTT() {
  while (!mqttClient.connected() && WiFi.status() == WL_CONNECTED) {
    String clientId = "CrowPanel42-";
    clientId += String((uint32_t)(ESP.getEfuseMac() & 0xFFFFFFFF), HEX);

    Serial.printf("Connecting to MQTT %s:%u...\n", MQTT_HOST, MQTT_PORT);
    if (mqttClient.connect(clientId.c_str())) {
      Serial.println("MQTT connected.");
      if (mqttClient.subscribe(MQTT_TOPIC, 0)) {
        Serial.printf("Subscribed to %s\n", MQTT_TOPIC);
      } else {
        Serial.println("MQTT subscribe failed.");
      }
    } else {
      Serial.printf("MQTT failed, state=%d; retrying in 3 seconds.\n", mqttClient.state());
      delay(3000);
    }
  }
}

void initSDCard() {
  sdSPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);

  // Dedicated HSPI bus; the e-paper continues using the default SPI bus.
  if (!SD.begin(SD_CS, sdSPI, 20000000)) {
    sdReady = false;
    Serial.println("microSD initialization failed. Check FAT32 card and slot.");
    return;
  }

  sdReady = true;
  Serial.printf("microSD ready. Card size: %llu MB\n",
                SD.cardSize() / (1024ULL * 1024ULL));
}

void pollRotarySwitch() {
  static uint32_t lastChange = 0;
  static int lastUp = HIGH;
  static int lastDown = HIGH;
  static int lastPress = HIGH;

  const uint32_t now = millis();
  if (now - lastChange < 180) return;

  const int up = digitalRead(ROTARY_UP);
  const int down = digitalRead(ROTARY_DOWN);
  const int press = digitalRead(ROTARY_PRESS);

  if (up == LOW && lastUp == HIGH) {
    lastChange = now;
    if (currentMessageId > 1 && loadMessageFromSD(currentMessageId - 1)) {
      drawCurrentMessage();
    }
  } else if (down == LOW && lastDown == HIGH) {
    lastChange = now;
    if (currentMessageId < newestMessageId &&
        loadMessageFromSD(currentMessageId + 1)) {
      drawCurrentMessage();
    }
  } else if (press == LOW && lastPress == HIGH) {
    lastChange = now;
    if (newestMessageId > 0 && loadMessageFromSD(newestMessageId)) {
      drawCurrentMessage();
    }
  }

  lastUp = up;
  lastDown = down;
  lastPress = press;
}

void setup() {
  Serial.begin(115200);
  delay(150);

  pinMode(EPD_PWR, OUTPUT);
  digitalWrite(EPD_PWR, HIGH);
  pinMode(EPD_AUX_PWR, OUTPUT);
  digitalWrite(EPD_AUX_PWR, HIGH);
  delay(100);

  pinMode(ROTARY_UP, INPUT_PULLUP);
  pinMode(ROTARY_DOWN, INPUT_PULLUP);
  pinMode(ROTARY_PRESS, INPUT_PULLUP);

  EPD_GPIOInit();
  EPD_Clear();
  delay(500);
  showStatus("E-Ink Messenger", "Starting SD card...");

  initSDCard();
  if (sdReady) {
    displayNewestMessageOrBlank();
  } else {
    showStatus("SD card error", "Insert a FAT32 microSD card and restart.");
  }

  connectToWiFi();

  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setBufferSize(MQTT_BUFFER_SIZE);
  mqttClient.setKeepAlive(30);
  mqttClient.setSocketTimeout(15);
  mqttClient.setCallback(mqttCallback);

  Serial.println("Receiver ready.");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectToWiFi();
  if (!mqttClient.connected()) connectToMQTT();

  mqttClient.loop();
  pollRotarySwitch();
}
