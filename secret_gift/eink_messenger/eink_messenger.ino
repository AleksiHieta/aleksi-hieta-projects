/*
  CrowPanel 4.2" ESP32-S3 E-Ink Messenger — NO microSD
  Libraries: GxEPD2, PubSubClient
  Shared MQTT format: V1|YYYY-MM-DD|text|30000 hex bitmap characters

  Rotary controls (active LOW):
    GPIO6 = previous/older (RAM history)
    GPIO4 = next/newer (RAM history)
    GPIO5 = jump to newest

  Last five messages are held in RAM only and are lost at power-off.
  The sender publishes the latest message as retained MQTT so it can be
  restored after reboot if the broker still holds that retained publication.
*/
#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <SPI.h>
#include <GxEPD2_BW.h>
#include <ctype.h>
#include <string.h>

const char* WIFI_SSID = "AleksiHotSpot";
const char* WIFI_PASSWORD = "coffeeiskey";
const char* MQTT_HOST = "broker.emqx.io";
const uint16_t MQTT_PORT = 1883;
const char* MQTT_TOPIC = "my_secret_eink_topic_12345";
constexpr uint16_t MQTT_BUFFER_SIZE = 32300;

#define EPD_PWR  7
#define EPD_CS   45
#define EPD_DC   46
#define EPD_RST  47
#define EPD_BUSY 48
#define EPD_SCK  12
#define EPD_MOSI 11

#define ROTARY_DOWN  4
#define ROTARY_PRESS 5
#define ROTARY_UP    6

constexpr uint16_t W = 400, H = 300;
constexpr size_t BITMAP_BYTES = W * H / 8;
constexpr size_t HEX_LENGTH = BITMAP_BYTES * 2;
constexpr uint8_t HEADER_HEIGHT = 43;
constexpr uint8_t HISTORY_SIZE = 5;

struct Message {
  char date[11];
  char text[81];
  uint8_t bitmap[BITMAP_BYTES];
};

Message history[HISTORY_SIZE];
uint8_t oldestSlot = 0, messageCount = 0;
int8_t viewing = -1;

GxEPD2_BW<GxEPD2_420_GDEY042T81, GxEPD2_420_GDEY042T81::HEIGHT> display(
  GxEPD2_420_GDEY042T81(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY)
);
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool validDate(const char* s) {
  if (strlen(s) != 10) return false;
  for (int i = 0; i < 10; ++i) {
    if (i == 4 || i == 7) { if (s[i] != '-') return false; }
    else if (!isdigit((unsigned char)s[i])) return false;
  }
  return true;
}

Message* messageAt(uint8_t chronologicalIndex) {
  if (chronologicalIndex >= messageCount) return nullptr;
  return &history[(oldestSlot + chronologicalIndex) % HISTORY_SIZE];
}

void showStatus(const char* a, const char* b = "") {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setTextSize(2);
    display.setCursor(12, 28); display.print(a);
    display.setTextSize(1);
    display.setCursor(12, 52); display.print(b);
  } while (display.nextPage());
}

void renderMessage(const Message& m, uint8_t index, uint8_t total) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.drawBitmap(0, 0, m.bitmap, W, H, GxEPD_BLACK);

    // Header overlays the first 43 pixels of the drawing.
    display.fillRect(0, 0, W, HEADER_HEIGHT, GxEPD_WHITE);
    display.drawFastHLine(0, HEADER_HEIGHT - 1, W, GxEPD_BLACK);
    display.setTextColor(GxEPD_BLACK);
    display.setTextSize(1);

    // Date only, top-left.
    display.setCursor(6, 13);
    display.print(m.date);

    char counter[16];
    snprintf(counter, sizeof(counter), "%u/%u",
             (unsigned)(index + 1), (unsigned)total);
    int16_t x1, y1; uint16_t tw, th;
    display.getTextBounds(counter, 0, 0, &x1, &y1, &tw, &th);
    display.setCursor(W - tw - 6, 13);
    display.print(counter);

    // Sender's text entry.
    display.setCursor(6, 32);
    display.print(m.text);
  } while (display.nextPage());

  Serial.printf("Showing %u/%u: %s — %s\n",
                index + 1, total, m.date, m.text);
}

void showCurrent() {
  if (viewing < 0 || messageCount == 0) {
    showStatus("E-Ink Messenger", "Waiting for a message...");
    return;
  }
  Message* m = messageAt((uint8_t)viewing);
  if (m) renderMessage(*m, (uint8_t)viewing, messageCount);
}

// Decode into a ring-buffer slot; no large bitmap is allocated on callback stack.
bool decodePayload(byte* p, unsigned int len, Message& out) {
  if (len < 3 + 10 + 1 + 1 + HEX_LENGTH) return false;
  if (p[0] != 'V' || p[1] != '1' || p[2] != '|') return false;

  int dateEnd = -1;
  for (unsigned int i = 3; i < len; ++i) {
    if (p[i] == '|') { dateEnd = (int)i; break; }
  }
  if (dateEnd != 13) return false;

  char date[11];
  memcpy(date, p + 3, 10); date[10] = '\0';
  if (!validDate(date)) return false;

  int textEnd = -1;
  for (unsigned int i = dateEnd + 1; i < len; ++i) {
    if (p[i] == '|') { textEnd = (int)i; break; }
  }
  if (textEnd < 0) return false;
  size_t textLen = (size_t)(textEnd - dateEnd - 1);
  if (textLen > 80) return false;

  unsigned int hexStart = (unsigned int)textEnd + 1;
  if (len - hexStart != HEX_LENGTH) return false;

  // Validate hex before decoding.
  for (size_t i = 0; i < HEX_LENGTH; ++i)
    if (hexValue((char)p[hexStart + i]) < 0) return false;

  memcpy(out.date, date, sizeof(date));
  memset(out.text, 0, sizeof(out.text));
  for (size_t i = 0; i < textLen; ++i) {
    char c = (char)p[dateEnd + 1 + i];
    out.text[i] = (c >= 32 && c <= 126 && c != '|') ? c : ' ';
  }

  for (size_t i = 0; i < BITMAP_BYTES; ++i) {
    int hi = hexValue((char)p[hexStart + 2 * i]);
    int lo = hexValue((char)p[hexStart + 2 * i + 1]);
    out.bitmap[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

void onIncoming(char* topic, byte* payload, unsigned int len) {
  if (strcmp(topic, MQTT_TOPIC) != 0) return;

  uint8_t slot;
  if (messageCount < HISTORY_SIZE) {
    slot = (oldestSlot + messageCount) % HISTORY_SIZE;
  } else {
    oldestSlot = (oldestSlot + 1) % HISTORY_SIZE;
    slot = (oldestSlot + messageCount - 1) % HISTORY_SIZE;
  }

  if (!decodePayload(payload, len, history[slot])) {
    Serial.println("Rejected malformed MQTT payload.");
    return;
  }
  if (messageCount < HISTORY_SIZE) ++messageCount;
  viewing = messageCount - 1;
  showCurrent();
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to Wi-Fi %s", WIFI_SSID);
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.printf("\nWi-Fi connected: %s\n", WiFi.localIP().toString().c_str());
}

void connectMQTT() {
  while (!mqtt.connected()) {
    String id = "CrowPanel42-" + String((uint32_t)ESP.getEfuseMac(), HEX);
    Serial.printf("Connecting to MQTT %s:%u...\n", MQTT_HOST, MQTT_PORT);
    if (mqtt.connect(id.c_str())) {
      Serial.println("MQTT connected.");
      mqtt.subscribe(MQTT_TOPIC, 0); // Broker delivers retained latest message.
    } else {
      Serial.printf("MQTT state %d; retrying.\n", mqtt.state());
      delay(3000);
    }
  }
}

void pollRotary() {
  static uint32_t lastAction = 0;
  static int prevUp = HIGH, prevDown = HIGH, prevPress = HIGH;
  int up = digitalRead(ROTARY_UP);
  int down = digitalRead(ROTARY_DOWN);
  int press = digitalRead(ROTARY_PRESS);
  uint32_t now = millis();

  if (now - lastAction >= 180) {
    if (up == LOW && prevUp == HIGH) {
      lastAction = now;
      if (messageCount && viewing > 0) { --viewing; showCurrent(); }
    } else if (down == LOW && prevDown == HIGH) {
      lastAction = now;
      if (messageCount && viewing < (int8_t)messageCount - 1) { ++viewing; showCurrent(); }
    } else if (press == LOW && prevPress == HIGH) {
      lastAction = now;
      if (messageCount) { viewing = messageCount - 1; showCurrent(); }
    }
  }
  prevUp = up; prevDown = down; prevPress = press;
}

void setup() {
  Serial.begin(115200);
  delay(150);

  pinMode(EPD_PWR, OUTPUT);
  digitalWrite(EPD_PWR, HIGH);
  delay(100);

  pinMode(ROTARY_UP, INPUT_PULLUP);
  pinMode(ROTARY_DOWN, INPUT_PULLUP);
  pinMode(ROTARY_PRESS, INPUT_PULLUP);

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  display.setRotation(0);
  showStatus("E-Ink Messenger", "Connecting to Wi-Fi...");

  connectWiFi();
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(MQTT_BUFFER_SIZE);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(15);
  mqtt.setCallback(onIncoming);
  connectMQTT();

  Serial.println("Receiver ready (no SD).");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  if (!mqtt.connected()) connectMQTT();
  mqtt.loop();
  pollRotary();
}
