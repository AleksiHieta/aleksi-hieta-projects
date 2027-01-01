# CrowPanel 4.2-inch E-Paper Messenger

This project sends a drawing and a short sender line from a browser to the
Elecrow CrowPanel 4.2-inch ESP32-S3 E-Paper HMI. It includes two receiver
sketches, both using Elecrow's driver for the newer 4.2-inch panel revision:

- `CrowPanel42_Receiver.ino` — SD-card message archive and rotary navigation.
- `eink_messenger/eink_messenger.ino` — no-SD receiver with a five-message
  RAM history. Messages are lost on power-off.

The display driver sources beside each sketch (`EPD.*`, `EPD_GUI.*`,
`EPD_SPI.*`, and `EPD_font.h`) are from Elecrow's official
[4.2_WIFI_refresh demo](https://github.com/Elecrow-RD/CrowPanel-ESP32-4.2-E-paper-HMI-Display-with-400-300/tree/master/example/arduino_A_green_circular_sticker_on_the_back/Demos/4.2_WIFI_refresh).
The driver uses software SPI for the display and handles its refresh sequence.

## Configure

1. Choose a long, unique random string for the MQTT topic. The public broker is
   shared, so the topic is a practical obscurity measure, not authentication.
   Do not send sensitive messages.
2. Put your 2.4 GHz Wi-Fi SSID, password, and chosen topic in `config.h`.
   For the RAM-only sketch, edit `eink_messenger/config.h` too.
3. Put the same topic in `config.js`.
4. Format a microSD card as FAT32 and insert it in the built-in TF slot if using
   the SD archive sketch.

## Build and upload

In Arduino IDE, install **PubSubClient** by Nick O'Leary. The Elecrow display
source files are already included beside each sketch. Select **ESP32S3 Dev
Module**, set **PSRAM: OPI PSRAM**, and use Espressif's ESP32 board package
version **2.0.14**, as required by Elecrow's demo. Open the `.ino` file for the
receiver you want to upload. Keep the board option **USB CDC On Boot** at the
setting that currently gives you serial output.

The newer 4.2-inch panel revision is identified in Elecrow's instructions by a
green circular sticker on the back. Its driver pin mapping is SCK 12, MOSI 11,
RES 47, DC 46, CS 45, BUSY 48. The sketch also enables the panel power rails on
GPIO 7 and GPIO 41 before initializing the display.

The SD archive sketch uses a separate TF-card SPI bus (CS 10, MOSI 40, MISO 13,
SCK 39) and the rotary switch on GPIO 6, 4, and 5.

## Send a message

Serve this directory from localhost or HTTPS so the browser can use the secure
MQTT WebSocket connection. Keep `config.js` and `mqtt.min.js` beside
`index.html`, then open the page and wait for “Connected. Ready to send.” Draw
on the canvas, optionally enter up to 80 basic ASCII characters, and select
**Send to screen**. The sender adds the computer's local date. The receiver
shows that date and sender line in a 43-pixel header over the drawing.

Publishes are non-retained. The SD card is the durable archive for the SD
receiver, and the RAM-only receiver starts empty after power-off. The browser
subscribes to the same topic for its live preview.

## Archive and controls

Each archived message is stored as `/000001.dat`, `/000002.dat`, and so on.
Files contain an `EINK` marker, date, sender line, and 15,000-byte monochrome
bitmap. On boot, the newest message is loaded. Rotary up (GPIO 6) views the
previous message, down (GPIO 4) views the next, and pressing the dial (GPIO 5)
returns to newest.

The SD archive receiver intentionally does not display incoming messages when
the SD card is unavailable or cannot save them. Use the RAM-only sketch if you
want to run without a card.

## Troubleshooting

- **Sender says topic is not configured:** replace the placeholder topic in
  both `config.js` and the selected sketch's `config.h` with the same long
  random value.
- **Sender does not connect:** check that the page is served from localhost or
  HTTPS and that `mqtt.min.js` is present. Corporate networks may block MQTT
  over secure WebSockets.
- **Receiver will not join Wi-Fi:** verify the credentials and use a 2.4 GHz
  network. The receiver retries after a 30-second connection timeout.
- **Messages arrive but the display does not refresh:** use the Elecrow EPD
  files included beside the sketch, select the newer panel revision, and check
  that both display power rails are enabled. The SD archive sketch also needs
  a working FAT32 card before it will show received messages.



