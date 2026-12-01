#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "esp_camera.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_psram.h"
#include "soc/soc_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_adc/adc_continuous.h"
#include "model_path.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"

namespace {
constexpr char kTag[] = "CamHiLexin";
constexpr gpio_num_t kMicGpio = GPIO_NUM_13;       // AI Thinker header, ADC2_CH4
constexpr gpio_num_t kWakeToMainGpio = GPIO_NUM_14; // CAM -> WROOM GPIO26
constexpr gpio_num_t kMainStateGpio = GPIO_NUM_3;  // WROOM GPIO25 -> CAM
constexpr uint32_t kSampleRate = 16000;
constexpr size_t kAdcFrameBytes = 256;

srmodel_list_t* s_models = nullptr;
const esp_wn_iface_t* s_wakenet = nullptr;
model_iface_data_t* s_wakenet_data = nullptr;
adc_continuous_handle_t s_adc = nullptr;
bool s_camera_ready = false;

camera_config_t CameraConfig() {
    camera_config_t config = {};
    config.pin_pwdn = 32;
    config.pin_reset = -1;
    config.pin_xclk = 0;
    config.pin_sccb_sda = 26;
    config.pin_sccb_scl = 27;
    config.pin_d7 = 35;
    config.pin_d6 = 34;
    config.pin_d5 = 39;
    config.pin_d4 = 36;
    config.pin_d3 = 21;
    config.pin_d2 = 19;
    config.pin_d1 = 18;
    config.pin_d0 = 5;
    config.pin_vsync = 25;
    config.pin_href = 23;
    config.pin_pclk = 22;
    config.xclk_freq_hz = 20000000;
    config.ledc_timer = LEDC_TIMER_0;
    config.ledc_channel = LEDC_CHANNEL_0;
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 16;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;
    return config;
}

bool InitWakeNet() {
    s_models = esp_srmodel_init("model");
    if (s_models == nullptr || s_models->num <= 0) {
        ESP_LOGE(kTag, "No ESP-SR model partition/data found");
        return false;
    }

    char* model_name = esp_srmodel_filter(s_models, ESP_WN_PREFIX, "hilexin");
    if (model_name == nullptr) {
        ESP_LOGE(kTag, "WakeNet hilexin model is missing; check CONFIG_SR_WN_WN10S_HILEXIN");
        return false;
    }

    s_wakenet = static_cast<const esp_wn_iface_t*>(esp_wn_handle_from_name(model_name));
    if (s_wakenet == nullptr) {
        ESP_LOGE(kTag, "No WakeNet interface for model %s", model_name);
        return false;
    }

    s_wakenet_data = s_wakenet->create(model_name, DET_MODE_95);
    if (s_wakenet_data == nullptr) {
        ESP_LOGE(kTag, "WakeNet model creation failed: %s", model_name);
        return false;
    }

    const int rate = s_wakenet->get_samp_rate(s_wakenet_data);
    const int chunk = s_wakenet->get_samp_chunksize(s_wakenet_data);
    ESP_LOGI(kTag, "WakeNet ready: %s, sample rate=%d, chunk=%d", model_name, rate, chunk);
    return rate == static_cast<int>(kSampleRate) && chunk > 0;
}

bool StartMicrophone() {
    adc_continuous_handle_cfg_t handle_config = {};
    handle_config.max_store_buf_size = 2048;
    handle_config.conv_frame_size = kAdcFrameBytes;
    esp_err_t err = adc_continuous_new_handle(&handle_config, &s_adc);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "ADC continuous allocation failed: %s (camera/I2S0 must be off)",
                 esp_err_to_name(err));
        return false;
    }

    adc_digi_pattern_config_t pattern = {};
    pattern.atten = ADC_ATTEN_DB_12;
    pattern.channel = ADC_CHANNEL_4; // GPIO13 = ADC2_CH4 on classic ESP32
    pattern.unit = ADC_UNIT_2;
    pattern.bit_width = SOC_ADC_DIGI_MAX_BITWIDTH;

    adc_continuous_config_t adc_config = {};
    adc_config.sample_freq_hz = kSampleRate;
    adc_config.conv_mode = ADC_CONV_SINGLE_UNIT_2;
    adc_config.format = ADC_DIGI_OUTPUT_FORMAT_TYPE1;
    adc_config.pattern_num = 1;
    adc_config.adc_pattern = &pattern;

    err = adc_continuous_config(s_adc, &adc_config);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "ADC configuration failed: %s", esp_err_to_name(err));
        adc_continuous_deinit(s_adc);
        s_adc = nullptr;
        return false;
    }

    err = adc_continuous_start(s_adc);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "ADC start failed: %s", esp_err_to_name(err));
        adc_continuous_deinit(s_adc);
        s_adc = nullptr;
        return false;
    }
    ESP_LOGI(kTag, "Microphone ADC active on GPIO%d at %u Hz", kMicGpio, kSampleRate);
    return true;
}

void StopMicrophone() {
    if (s_adc != nullptr) {
        adc_continuous_stop(s_adc);
        adc_continuous_deinit(s_adc);
        s_adc = nullptr;
    }
}

bool StartCamera() {
    if (s_camera_ready) return true;
    camera_config_t config = CameraConfig();
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "OV2640 init failed: %s", esp_err_to_name(err));
        return false;
    }
    s_camera_ready = true;
    ESP_LOGI(kTag, "OV2640 camera initialized (Wi-Fi/HTTP integration is next build stage)");
    return true;
}

void StopCamera() {
    if (s_camera_ready) {
        esp_camera_deinit();
        s_camera_ready = false;
        ESP_LOGI(kTag, "Camera deinitialized");
    }
}

void NotifyMainWake() {
    gpio_set_level(kWakeToMainGpio, 1);
    vTaskDelay(pdMS_TO_TICKS(180));
    gpio_set_level(kWakeToMainGpio, 0);
    ESP_LOGI(kTag, "Wake request pulse sent to main board");
}

void WaitForConversationEnd() {
    // Main GPIO25 is HIGH while idle and LOW while the conversation is active.
    // Require observing LOW first, then HIGH; no guessed timeout is used.
    bool saw_busy = false;
    while (true) {
        const int main_state = gpio_get_level(kMainStateGpio);
        if (main_state == 0) saw_busy = true;
        if (saw_busy && main_state == 1) {
            ESP_LOGI(kTag, "Main board returned to idle; camera can be released");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

void WakeListenTask(void*) {
    const size_t chunk_samples = s_wakenet->get_samp_chunksize(s_wakenet_data);
    std::vector<int16_t> pcm;
    pcm.reserve(chunk_samples);
    uint8_t raw[kAdcFrameBytes];
    uint32_t bytes_read = 0;
    int32_t dc_estimate = 2048;

    while (true) {
        esp_err_t err = adc_continuous_read(s_adc, raw, sizeof(raw), &bytes_read, 1000);
        if (err == ESP_ERR_TIMEOUT) continue;
        if (err != ESP_OK) {
            ESP_LOGE(kTag, "ADC read error: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        adc_continuous_data_t parsed[kAdcFrameBytes / SOC_ADC_DIGI_RESULT_BYTES];
        uint32_t count = 0;
        err = adc_continuous_parse_data(s_adc, raw, bytes_read, parsed, &count);
        if (err != ESP_OK) continue;

        for (uint32_t i = 0; i < count; ++i) {
            if (!parsed[i].valid || parsed[i].unit != ADC_UNIT_2 ||
                parsed[i].channel != ADC_CHANNEL_4) continue;

            const int32_t sample = static_cast<int32_t>(parsed[i].raw_data);
            dc_estimate += (sample - dc_estimate) / 512;
            int32_t centered = (sample - dc_estimate) * 16;
            centered = std::clamp<int32_t>(centered, -32768, 32767);
            pcm.push_back(static_cast<int16_t>(centered));

            if (pcm.size() >= chunk_samples) {
                const int detected = s_wakenet->detect(s_wakenet_data, pcm.data());
                pcm.erase(pcm.begin(), pcm.begin() + chunk_samples);
                if (detected > 0) {
                    const char* word = s_wakenet->get_word_name(s_wakenet_data, detected);
                    ESP_LOGI(kTag, "Wake word detected: %s", word ? word : "Hi Lexin");
                    StopMicrophone();
                    NotifyMainWake();
                    if (StartCamera()) {
                        WaitForConversationEnd();
                        StopCamera();
                    }
                    if (!StartMicrophone()) {
                        ESP_LOGE(kTag, "Could not restart microphone; restarting device");
                        vTaskDelay(pdMS_TO_TICKS(1000));
                        esp_restart();
                    }
                    pcm.clear();
                    dc_estimate = 2048;
                }
            }
        }
    }
}

} // namespace

extern "C" void app_main(void) {
    ESP_LOGI(kTag, "AI Thinker ESP32-CAM wake-word node booting");
    ESP_LOGI(kTag, "Expected board: ESP32 classic, 4 MB flash, OV2640, PSRAM");

    gpio_config_t outputs = {};
    outputs.pin_bit_mask = 1ULL << kWakeToMainGpio;
    outputs.mode = GPIO_MODE_OUTPUT;
    outputs.pull_up_en = GPIO_PULLUP_DISABLE;
    outputs.pull_down_en = GPIO_PULLDOWN_ENABLE;
    outputs.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&outputs));
    gpio_set_level(kWakeToMainGpio, 0);

    gpio_config_t inputs = {};
    inputs.pin_bit_mask = 1ULL << kMainStateGpio;
    inputs.mode = GPIO_MODE_INPUT;
    inputs.pull_up_en = GPIO_PULLUP_DISABLE;
    inputs.pull_down_en = GPIO_PULLDOWN_ENABLE;
    inputs.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&inputs));

    if (!esp_psram_is_initialized()) {
        ESP_LOGE(kTag, "PSRAM not detected; check the AI Thinker board variant");
        return;
    }
    if (!InitWakeNet()) return;
    if (!StartMicrophone()) return;

    xTaskCreatePinnedToCore(WakeListenTask, "wake_listen", 8192, nullptr, 5, nullptr, 1);
}
