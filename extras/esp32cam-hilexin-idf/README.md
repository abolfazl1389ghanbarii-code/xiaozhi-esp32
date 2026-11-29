# ESP32-CAM Hi Lexin node — build stage 1

This is an independent ESP-IDF project for the AI Thinker ESP32-CAM (classic ESP32, OV2640, 4 MB flash, PSRAM).

## Stage 1 scope

- Load Espressif ESP-SR's `wn10s_hilexin` WakeNet model.
- Sample one analog microphone input at 16 kHz using the ESP32 ADC continuous driver.
- Stop ADC before initializing the OV2640 camera because ADC continuous mode and the camera both use I2S0 on classic ESP32.
- Pulse GPIO14 to request conversation start on the WROOM board.
- Wait for GPIO3 to observe the WROOM state line transition from BUSY (LOW) back to IDLE (HIGH), then release the camera and resume WakeNet.

This stage deliberately does not claim the complete camera-network service yet. Wi-Fi credential storage and the existing `/health` and `/capture` HTTP endpoints are the next integration stage. The binary from this stage is a build/test milestone, not yet the final robot firmware.

## Pin allocation under test

| AI Thinker ESP32-CAM | Role |
|---|---|
| GPIO13 / ADC2_CH4 | Analog microphone input (SD card pin; SD unused) |
| GPIO14 | Wake request output to main WROOM GPIO26 |
| GPIO3 / U0RXD | Main-board state input from WROOM GPIO25 (UART RX is reserved) |
| GND | Common ground |

GPIO3 is no longer available for UART receive/log input while the firmware runs; UART TX logging remains on GPIO1. Keep all inter-board signals at 3.3 V logic. Do not connect anything until the matching WROOM firmware is built and pin directions are confirmed.

## Flash layout

4 MB flash is divided between a factory application and a dedicated `model` data partition. No OTA slot or SD-card filesystem is included in this stage. The CI build is the test for whether the selected WakeNet model fits in the configured partition.

## Important

- No microphone module is assumed purchased or wired.
- GPIO13 is a candidate input only; verify the exact board revision and microphone output range before wiring.
- Do not flash this stage as the completed robot firmware. It does not yet bring up Wi-Fi or serve camera frames to the main board.
