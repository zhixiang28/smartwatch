/* "你好小智" wake word: esp-sr WakeNet9 listens on the microphone in the background (when
 * switched on in 设置) and opens 小智 hands-free. Other microphone users (小智 itself, 翻译,
 * 录音) call mic_claim() / mic_release(): the wake listener closes the mic while they record. */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_heap_caps.h"
#include "esp_codec_dev.h"
#include "bsp/esp-bsp.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"
#ifdef CUBOT_BUILD
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#endif
#include "app.h"

/* Cubot: cb_nowake 0 = always listen (default: with the screen off she must still hear "Hey Cubot"),
 * 1 = off, 2 = only while the screen is on (saves battery) */
#define WAKE_ON() (IS_CUBOT ? g_set.cb_nowake != 1 : g_set.wake_on)
#define LISTEN_NOW() (!IS_CUBOT || g_set.cb_nowake != 2 || !power_is_off())

static const char *TAG = "wake";
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_users;            /* others recording right now */
static volatile bool s_open;            /* the wake listener has the mic open */
static TaskHandle_t s_task;
static volatile bool s_heard;
/* Mapping the model partition stops the cache for a moment, so it must run on a task whose stack
 * is in internal RAM (app_main / the UI task), never on the PSRAM-stack wake task (0.9.3 crashed). */
static srmodel_list_t *s_models;

/* The speaker setup (sound_init, 8 s after boot) puts the shared I2S into the voice mode; anything
 * that opened the mic before that left it in the wrong mode and the mic then read only zeros
 * (Cubot 1.0.3: "mic level 0"). Nobody opens the mic until the speaker is up. */
volatile bool g_sound_ready;
static void wait_sound(void) { for (int i = 0; i < 200 && !g_sound_ready; i++) vTaskDelay(pdMS_TO_TICKS(100)); }

/* One microphone stream, opened once and never closed: closing and reopening it on every hand-over
 * (wake word -> 小智 -> wake word) left it reading silence on this board ("Listening…" forever). */
static esp_codec_dev_handle_t s_mic_h;
static SemaphoreHandle_t s_mic_mx;
esp_codec_dev_handle_t mic_get(void)
{
    wait_sound();
    if (s_mic_h) return s_mic_h;
    static portMUX_TYPE mx = portMUX_INITIALIZER_UNLOCKED;
    taskENTER_CRITICAL(&mx);
    if (!s_mic_mx) s_mic_mx = xSemaphoreCreateMutex();
    taskEXIT_CRITICAL(&mx);
    if (!s_mic_mx) return NULL;
    xSemaphoreTake(s_mic_mx, portMAX_DELAY);
    if (!s_mic_h) {
        esp_codec_dev_handle_t m = bsp_audio_codec_microphone_init();
        /* the speaker shares the I2S clock: 24 kHz, 4-channel TDM, mic 1 is channel 0 */
        esp_codec_dev_sample_info_t fs = { .sample_rate = 24000, .channel = 4, .bits_per_sample = 16, .channel_mask = 0x0F };
        if (m && esp_codec_dev_open(m, &fs) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_in_gain(m, 30.0f);
            s_mic_h = m;
            ESP_LOGI(TAG, "microphone open (shared)");
        } else ESP_LOGW(TAG, "microphone open failed");
    }
    xSemaphoreGive(s_mic_mx);
    return s_mic_h;
}

void mic_claim(void)
{
    wait_sound();
    taskENTER_CRITICAL(&s_mux);
    s_users++;
    taskEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < 60 && s_open; i++) vTaskDelay(pdMS_TO_TICKS(10));   /* it lets go within one read */
}

void mic_release(void)
{
    taskENTER_CRITICAL(&s_mux);
    if (s_users > 0) s_users--;
    taskEXIT_CRITICAL(&s_mux);
    if (s_task) xTaskNotifyGive(s_task);
}

bool wake_listening(void) { return s_open; }

static void fire_async(void *arg)
{
    power_wake();
    sound_play(SND_CLICK);
    if (IS_CUBOT) { cubot_ai_wake(); return; }
    xz_from_wake();
    ui_open_app(app_xiaozhi, lv_color_hex(0x14B8A6));
}

static void wake_task(void *arg)
{
    wait_sound();
#ifdef CUBOT_BUILD
    /* "Hey Cubot": no trained wake-word model exists for it, so MultiNet (English commands written
     * as text) listens for the phrase continuously */
    char *name = s_models ? esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_ENGLISH) : NULL;
    const esp_mn_iface_t *mn = name ? esp_mn_handle_from_name(name) : NULL;
    model_iface_data_t *md = mn ? mn->create(name, 30000) : NULL;
    if (!md) { ESP_LOGE(TAG, "multinet model not found"); s_task = NULL; vTaskDelete(NULL); return; }
    esp_mn_commands_alloc(mn, md);
    esp_mn_commands_clear();
    esp_mn_commands_add(1, "hey cubot");
    esp_mn_commands_add(1, "hi cubot");
    esp_mn_commands_add(1, "hello cubot");
    esp_mn_commands_add(1, "okay cubot");
    esp_mn_error_t *merr = esp_mn_commands_update();
    if (merr && merr->num) ESP_LOGW(TAG, "%d phrases not accepted", merr->num);
    int chunk = mn->get_samp_chunksize(md);
#else
    char *name = s_models ? esp_srmodel_filter(s_models, ESP_WN_PREFIX, NULL) : NULL;
    const esp_wn_iface_t *wn = name ? esp_wn_handle_from_name(name) : NULL;
    model_iface_data_t *md = wn ? wn->create(name, DET_MODE_90) : NULL;
    if (!md) { ESP_LOGE(TAG, "wakenet model not found"); s_task = NULL; vTaskDelete(NULL); return; }
    int chunk = wn->get_samp_chunksize(md);                 /* samples at 16 kHz */
#endif
    ESP_LOGI(TAG, "%s ready, chunk %d", name, chunk);
    int16_t *frame = heap_caps_malloc(256 * 4 * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    int16_t *buf = heap_caps_malloc(chunk * 2, MALLOC_CAP_SPIRAM);
    esp_pm_lock_handle_t pm = NULL;
    esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "wake", &pm);
    if (!frame || !buf) { ESP_LOGE(TAG, "no memory"); s_task = NULL; vTaskDelete(NULL); return; }
    for (;;) {
        if (!WAKE_ON() || !LISTEN_NOW() || s_users > 0 || s_heard) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)); continue; }
        esp_codec_dev_handle_t mic = mic_get();             /* 24 kHz, resampled to 16 kHz here */
        if (!mic) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000)); continue; }
        s_open = true;
        if (pm) esp_pm_lock_acquire(pm);
        int n = 0;
        uint32_t phase = 0;
        int16_t prev = 0;
        /* no wn->clean() here: with the Jarvis model it crashes right after create (Cubot 1.0.1) */
        while (WAKE_ON() && LISTEN_NOW() && s_users == 0) {
            if (esp_codec_dev_read(mic, frame, 256 * 4 * 2) != ESP_CODEC_DEV_OK) break;
            for (;;) {
                uint32_t idx = phase >> 16;
                if (idx >= 256) break;
                int16_t a = idx ? frame[(idx - 1) * 4] : prev, b = frame[idx * 4];
                buf[n++] = (int16_t)(a + (((int32_t)(b - a) * (int32_t)(phase & 0xFFFF)) >> 16));
                phase += 0x18000;                            /* 24k -> 16k */
                if (n == chunk) {
                    n = 0;
#ifdef CUBOT_BUILD
                    esp_mn_state_t ms = mn->detect(md, buf);
                    bool hit = false;
                    if (ms == ESP_MN_STATE_DETECTED) {
                        esp_mn_results_t *res = mn->get_results(md);
                        hit = res && res->num > 0 && res->command_id[0] == 1;
                        if (res && res->num > 0) ESP_LOGI(TAG, "heard \"%s\" (%.2f)", res->string, res->prob[0]);
                        mn->clean(md);
                    } else if (ms == ESP_MN_STATE_TIMEOUT) mn->clean(md);
                    if (hit) {
#else
                    if (wn->detect(md, buf) == WAKENET_DETECTED) {
#endif
                        ESP_LOGI(TAG, "wake word heard");
                        s_heard = true;
                        break;
                    }
                }
            }
            phase -= 256u << 16;
            prev = frame[255 * 4];
            if (s_heard) break;
        }
        /* the stream stays open (see mic_get) */
        if (pm) esp_pm_lock_release(pm);
        s_open = false;
        if (s_heard) {
            if (ui_lock(1000)) { lv_async_call(fire_async, NULL); ui_unlock(); }
            vTaskDelay(pdMS_TO_TICKS(1500));                 /* 小智 takes the mic from here */
            s_heard = false;
        }
    }
}

void wake_apply(void)
{
    if (g_safe_mode) return;
    if (WAKE_ON() && !s_models) {
        s_models = esp_srmodel_init("model");             /* called from app_main or the UI task: internal stack */
        if (!s_models) { ESP_LOGE(TAG, "no model partition"); return; }
    }
    if (WAKE_ON() && !s_task)
        xTaskCreateWithCaps(wake_task, "wake", 24576, NULL, 4, &s_task, MALLOC_CAP_SPIRAM);
    if (s_task) xTaskNotifyGive(s_task);
}
