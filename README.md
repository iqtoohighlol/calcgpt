# calcgpt

An AI chat app for the TI-Nspire CX, plus the firmware for the small Wi-Fi board that connects it to the internet.

## Files

| File | What it is |
| --- | --- |
| TI_AI.tns | The calculator app (works with firmware 2.2.0). This is the file you send to the calculator. |
| TI_AI_ESP32.ino | Firmware for the Freenove ESP32-WROVER kit board (also builds for ESP32-S3). Chat, camera and /draw. |
| TI_AI_chip.ino | Older firmware for the Seeed XIAO ESP32-C3. Chat only, no camera or drawing. |

## Put the app on the calculator from a Chromebook

1. Open this repository on the Chromebook.
2. Click **TI_AI.tns**, then click the **Download raw file** icon.
3. Plug the calculator in with its USB cable and send TI_AI.tns with the same upload page you use for other .tns files.
4. Open TI_AI on the calculator. Press **tab** to move between pages.

## Set up the ESP32 board

1. Open TI_AI_ESP32.ino in the Arduino IDE.
2. Install the "esp32 by Espressif Systems" boards and the ArduinoJson library (version 7).
3. Pick **ESP32 Wrover Module** (or **ESP32S3 Dev Module**) and upload.
4. Wire the board to the CP2102 adapter:

| Adapter | ESP32-WROVER | ESP32-S3 |
| --- | --- | --- |
| TXD | IO13 | IO14 |
| RXD | IO14 | IO21 |
| GND | GND | GND |

5. On the calculator, join your network on the Wi-Fi page and enter your OpenAI API key on the Settings page. Both are saved on the board.

## Camera and pictures

On the Camera page, point the camera and press **enter** to take a photo. It goes with your next question.
To make a picture, type **/draw** and what you want in the chat.

Chat has been tested on the WROVER. The camera and /draw have not been tested on real hardware yet. The firmware skips the HTTPS certificate check, so only use Wi-Fi you trust.

## Keep your key private

Leave the SEED_ lines in the .ino files blank in this repository. Never commit an API key or a Wi-Fi password.
