#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "esp_camera.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "cJSON.h"
#include "freertos/event_groups.h"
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
httpd_handle_t s_http_server = nullptr;
EventGroupHandle_t s_wifi_events = nullptr;
esp_netif_t* s_sta_netif = nullptr;
bool s_wifi_handlers_registered = false;
constexpr EventBits_t kWifiConnectedBit = BIT0;
constexpr char kNvsNamespace[] = "camwifi";
constexpr char kSetupSsid[] = "XiaoZhiCam-Setup";
constexpr char kSetupPassword[] = "camsetup123";
char s_wifi_ssid[33] = {};
char s_wifi_password[65] = {};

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


esp_err_t RootHandler(httpd_req_t* req) {
    static const char page[] =
        "<!doctype html><html><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>XiaoZhi CAM setup</title><body style='font-family:sans-serif;max-width:440px;margin:32px auto;padding:16px'>"
        "<h2>تنظیم Wi-Fi دوربین</h2><p>نام و رمز شبکه ۲٫۴ گیگاهرتز مشترک با برد اصلی را وارد کنید.</p>"
        "<form id='f'><input id='s' placeholder='Wi-Fi SSID' maxlength='32' required style='width:100%;padding:12px'>"
        "<br><br><input id='p' type='password' placeholder='Wi-Fi password' maxlength='64' style='width:100%;padding:12px'>"
        "<br><br><button style='padding:12px'>ذخیره و اتصال</button></form><pre id='r'></pre>"
        "<script>f.onsubmit=async e=>{e.preventDefault();let r=await fetch('/save',{method:'POST',headers:{'Content-Type':'application/json'},"
        "body:JSON.stringify({ssid:s.value,password:p.value})});document.getElementById('r').textContent=await r.text();}</script></body></html>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}
esp_err_t SaveWifiHandler(httpd_req_t* req) {
    if (req->content_len <= 0 || req->content_len > 512) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
        return ESP_FAIL;
    }
    std::vector<char> body(static_cast<size_t>(req->content_len) + 1, 0);
    int received = httpd_req_recv(req, body.data(), req->content_len);
    if (received <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Request body missing");
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(body.data());
    const cJSON* ssid = root ? cJSON_GetObjectItemCaseSensitive(root, "ssid") : nullptr;
    const cJSON* password = root ? cJSON_GetObjectItemCaseSensitive(root, "password") : nullptr;
    if (!cJSON_IsString(ssid) || !cJSON_IsString(password) ||
        strlen(ssid->valuestring) == 0 || strlen(ssid->valuestring) > 32 ||
        strlen(password->valuestring) > 64) {
        if (root) cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID/password length invalid");
        return ESP_FAIL;
    }
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "ssid", ssid->valuestring);
        if (err == ESP_OK) err = nvs_set_str(nvs, "password", password->valuestring);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    cJSON_Delete(root);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not save credentials");
        return ESP_FAIL;
    }
    httpd_resp_sendstr(req, "Wi-Fi saved. Camera is restarting...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}
esp_err_t HealthHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true,\"camera\":\"ov2640\",\"format\":\"jpeg\",\"resolution\":\"320x240\"}");
}
esp_err_t CaptureHandler(httpd_req_t* req) {
    camera_fb_t* frame = esp_camera_fb_get();
    if (frame == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera capture failed");
        return ESP_FAIL;
    }
    if (frame->format != PIXFORMAT_JPEG || frame->len < 4 ||
        frame->buf[0] != 0xFF || frame->buf[1] != 0xD8 ||
        frame->buf[frame->len - 2] != 0xFF || frame->buf[frame->len - 1] != 0xD9) {
        esp_camera_fb_return(frame);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid JPEG");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, reinterpret_cast<const char*>(frame->buf), frame->len);
    esp_camera_fb_return(frame);
    return err;
}
bool ReadWifiCredentials() {
    nvs_handle_t nvs;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t ssid_len = sizeof(s_wifi_ssid), pass_len = sizeof(s_wifi_password);
    esp_err_t a = nvs_get_str(nvs, "ssid", s_wifi_ssid, &ssid_len);
    esp_err_t b = nvs_get_str(nvs, "password", s_wifi_password, &pass_len);
    nvs_close(nvs);
    return a == ESP_OK && b == ESP_OK && s_wifi_ssid[0] != '\0';
}
bool StartProvisioningPortal() {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    wifi_config_t ap = {};
    strlcpy(reinterpret_cast<char*>(ap.ap.ssid), kSetupSsid, sizeof(ap.ap.ssid));
    strlcpy(reinterpret_cast<char*>(ap.ap.password), kSetupPassword, sizeof(ap.ap.password));
    ap.ap.ssid_len = strlen(kSetupSsid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(httpd_start(&s_http_server, &config));
    httpd_uri_t root = {.uri="/", .method=HTTP_GET, .handler=RootHandler, .user_ctx=nullptr};
    httpd_uri_t save = {.uri="/save", .method=HTTP_POST, .handler=SaveWifiHandler, .user_ctx=nullptr};
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &root));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &save));
    ESP_LOGW(kTag, "Wi-Fi setup AP active: SSID=%s password=%s; open http://192.168.4.1", kSetupSsid, kSetupPassword);
    return true;
}
bool StartCameraNetwork() {
    if (!ReadWifiCredentials()) {
        ESP_LOGE(kTag, "Wi-Fi credentials missing; provisioning portal must be configured before wake listening");
        return false;
    }
    if (s_wifi_events == nullptr) s_wifi_events = xEventGroupCreate();
    esp_err_t netif_err = esp_netif_init();
    if (netif_err != ESP_OK && netif_err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(netif_err);
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(loop_err);
    if (s_sta_netif == nullptr) s_sta_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t init_err = esp_wifi_init(&cfg);
    if (init_err != ESP_OK && init_err != ESP_ERR_WIFI_INIT_STATE) ESP_ERROR_CHECK(init_err);
    if (!s_wifi_handlers_registered) {
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
            [](void*, esp_event_base_t base, int32_t id, void*) {
                if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
                    xEventGroupClearBits(s_wifi_events, kWifiConnectedBit);
                }
            }, nullptr));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
            [](void*, esp_event_base_t, int32_t, void*) {
                xEventGroupSetBits(s_wifi_events, kWifiConnectedBit);
            }, nullptr));
        s_wifi_handlers_registered = true;
    }
    wifi_config_t sta = {};
    strlcpy(reinterpret_cast<char*>(sta.sta.ssid), s_wifi_ssid, sizeof(sta.sta.ssid));
    strlcpy(reinterpret_cast<char*>(sta.sta.password), s_wifi_password, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    esp_err_t start_err = esp_wifi_start();
    if (start_err != ESP_OK && start_err != ESP_ERR_WIFI_NOT_STOPPED) ESP_ERROR_CHECK(start_err);
    ESP_ERROR_CHECK(esp_wifi_connect());
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, kWifiConnectedBit, pdFALSE, pdTRUE, pdMS_TO_TICKS(20000));
    if ((bits & kWifiConnectedBit) == 0) {
        ESP_LOGE(kTag, "Could not join configured Wi-Fi network");
        return false;
    }
    esp_netif_ip_info_t ip = {};
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
        ESP_LOGI(kTag, "Camera Wi-Fi IP: " IPSTR, IP2STR(&ip.ip));
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(httpd_start(&s_http_server, &config));
    httpd_uri_t health = {.uri="/health", .method=HTTP_GET, .handler=HealthHandler, .user_ctx=nullptr};
    httpd_uri_t capture = {.uri="/capture", .method=HTTP_GET, .handler=CaptureHandler, .user_ctx=nullptr};
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &health));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &capture));
    ESP_LOGI(kTag, "Camera HTTP ready: /health and /capture");
    return true;
}
void StopCameraNetwork() {
    if (s_http_server != nullptr) {
        httpd_stop(s_http_server);
        s_http_server = nullptr;
    }
    esp_wifi_disconnect();
    esp_wifi_stop();
    ESP_LOGI(kTag, "Camera Wi-Fi/HTTP stopped");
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
                    if (StartCamera() && StartCameraNetwork()) {
                        NotifyMainWake();
                        WaitForConversationEnd();
                        StopCameraNetwork();
                        StopCamera();
                    } else {
                        StopCameraNetwork();
                        StopCamera();
                        NotifyMainWake();
                        WaitForConversationEnd();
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
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);
    if (!ReadWifiCredentials()) {
        StartProvisioningPortal();
        while (true) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!InitWakeNet()) return;
    if (!StartMicrophone()) return;

    xTaskCreatePinnedToCore(WakeListenTask, "wake_listen", 8192, nullptr, 5, nullptr, 1);
}
