# ESP32-CAM Hi Lexin node — Wi-Fi camera integration build

Independent ESP-IDF project for AI Thinker ESP32-CAM (classic ESP32, OV2640, 4 MB flash, PSRAM).

## Implemented in this revision

- Loads Espressif ESP-SR `wn10s_hilexin` WakeNet model.
- Samples the analog microphone on GPIO13 at 16 kHz while Wi-Fi and camera are stopped.
- Stops ADC continuous mode before initializing OV2640 and starting Wi-Fi.
- Sends a 180 ms wake pulse on GPIO14 to WROOM GPIO26.
- Reads WROOM GPIO25 on CAM GPIO3 and waits for an observed BUSY LOW followed by IDLE HIGH; no guessed conversation timeout.
- Connects to the same 2.4 GHz LAN as WROOM and serves:
  - `GET /health` — JSON health response.
  - `GET /capture` — one QVGA JPEG frame from OV2640.
- Stops HTTP/Wi-Fi and camera after the real BUSY-to-IDLE transition, then restarts microphone sampling and WakeNet.
- Stores Wi-Fi credentials in NVS.

## First-time Wi-Fi provisioning

On first boot, when no credentials are stored, the CAM enters setup mode instead of WakeNet listening:

1. Join Wi-Fi AP `XiaoZhiCam-Setup`.
2. Password: `camsetup123`.
3. Open `http://192.168.4.1` on a phone connected to that AP.
4. Enter the 2.4 GHz router SSID/password used by the WROOM board and save.
5. CAM reboots and stores the credentials. It will then use station mode only during a wake/camera session.

Keep the setup AP and credentials private. Do not expose the camera HTTP endpoints to the public internet.

## Camera address and WROOM configuration

During a wake session, CAM logs its DHCP address as `Camera Wi-Fi IP`. The WROOM NetworkCamera implementation expects an HTTP URL ending in `/capture`, for example:

`http://192.168.1.123/capture`

The address shown in CAM's log must be used; the example address above is illustrative only. Both boards must join the same 2.4 GHz LAN. The camera IP may change after router DHCP lease changes, so reserve a DHCP address for CAM in the router if possible.

WROOM's existing `NetworkCamera::SetCameraUrl()` stores this URL in settings. This CAM build does not automatically discover or configure the URL on WROOM; that configuration remains a separate setup step.

## Pin allocation under test

| AI Thinker ESP32-CAM | Role |
|---|---|
| GPIO13 / ADC2_CH4 | Analog microphone input (SD card pin; SD unused) |
| GPIO14 | Wake request output to main WROOM GPIO26 |
| GPIO3 / U0RXD | Main-board state input from WROOM GPIO25 (UART RX reserved) |
| GND | Common ground |

GPIO3 is unavailable for UART receive while running; UART TX logging remains on GPIO1. Keep inter-board signals at 3.3 V logic and share ground.

## Flash layout

4 MB flash uses a factory application and dedicated `model` data partition. No OTA slot or SD-card filesystem is included.

## Important hardware and validation notes

- No microphone module is assumed purchased or wired. GPIO13 is still only a candidate input; verify the exact board revision and microphone output range before wiring.
- ADC2 is used only while Wi-Fi is off. The intended state machine stops ADC before Wi-Fi/camera startup.
- Camera and ADC continuous both contend for I2S0 DMA on classic ESP32; this firmware stops/deinitializes ADC before camera init.
- This is a CI-build target, not a claim of hardware validation. Confirm the CAM microphone, GPIO3 electrical connection, camera PSRAM, router access, and WROOM camera URL before operation.
- The WROOM's camera URL must be configured separately. The complete two-board robot has not been hardware-tested.
