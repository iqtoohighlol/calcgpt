# calcgpt

An AI chat app for the TI-Nspire CX, plus the firmware for the small Wi-Fi chip that connects it to the internet.

## Files

| File | What it is |
| --- | --- |
| TI_AI.tns | The calculator app. This is the file you send to the calculator. |
| TI_AI_chip.ino | Firmware for the Seeed XIAO ESP32-C3 chip. |

## Put the app on the calculator from a Chromebook

1. Sign in to GitHub on the Chromebook and open this repository.
2. Click **TI_AI.tns**, then click the **Download raw file** icon.
3. Plug the calculator in with its USB cable and send TI_AI.tns with the same upload page you use for other .tns files.
4. Open TI_AI on the calculator. Press **tab** to move between Chat, Wi-Fi, Settings and Help.

The app opens without the chip, so you can try the menus. Chat and Wi-Fi need the chip.

## Set up the chip

1. Open TI_AI_chip.ino in the Arduino IDE.
2. Install the "esp32 by Espressif Systems" boards and the ArduinoJson library (version 7).
3. Pick the **XIAO_ESP32C3** board and upload.
4. On the calculator, join your network on the Wi-Fi page and enter your OpenAI API key on the Settings page. Both are saved on the chip.

The firmware has not been tested on a real chip yet. It also skips the HTTPS certificate check, so only use Wi-Fi you trust.

## Keep your key private

Leave the SEED_ lines in TI_AI_chip.ino blank in this repository. Never commit an API key or a Wi-Fi password.
