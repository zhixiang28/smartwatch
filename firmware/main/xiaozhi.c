/* 小智 (xiaozhi.me) voice assistant, push-to-talk, following the official xiaozhi-esp32
 * protocol (github.com/78/xiaozhi-esp32: ota.cc, protocols/websocket_protocol.cc):
 *
 *  1. POST device info to the OTA URL. The reply holds the websocket URL + token, and, until
 *     the device is bound to an account, an "activation" code. The user adds the device on
 *     xiaozhi.me with that 6-digit code (shown on the watch and the phone page) while we poll
 *     <ota>/activate (202 = still waiting, 200 = done).
 *  2. Open the websocket (Authorization: Bearer <token>, Device-Id, Client-Id, Protocol-Version 1),
 *     send "hello", wait for the server hello (session_id, its audio params).
 *  3. Holding the button: listen start (manual), mic 24 kHz -> 16 kHz mono -> Opus 60 ms frames as
 *     binary messages; releasing: listen stop. The server answers with stt / llm / tts JSON and
 *     Opus audio, decoded and played on the speaker.
 *
 * Tasks: control (HTTP, websocket lifecycle), mic (Opus encoder: big alloca stack), speaker
 * (Opus decoder). All three stacks are in PSRAM, so none of them may touch flash: settings are
 * saved later from the UI task (xz_save_if_needed). The websocket task stack is in PSRAM too
 * (CONFIG_ESP_WS_CLIENT_TASK_STACK_IN_EXT_RAM); its event handler only copies data. */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "esp_codec_dev.h"
#include "bsp/esp-bsp.h"
#include "cJSON.h"
#include "opus.h"
#include "app.h"

extern void (*g_app_refresh)(void);
extern void (*g_app_close)(void);

static const char *TAG = "xiaozhi";
#define XZ_OTA_DEFAULT "https://api.tenclass.net/xiaozhi/ota/"

enum { XZ_OFF, XZ_WIFI, XZ_CHECK, XZ_ACTIVATE, XZ_CONNECT, XZ_READY, XZ_LISTEN, XZ_THINK, XZ_SPEAK, XZ_ERROR };
static volatile int s_st;
static char s_err[200];
static char s_code[16];                       /* activation code while not yet bound */
static char s_user[240], s_bot[480];          /* last thing said by the user / by 小智 */
static portMUX_TYPE s_txt_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_want;                  /* an app wants the session */
static volatile int s_n_tx, s_n_rx;          /* voice frames sent / reply frames received (shown small) */
static char s_last[40];                       /* last message type from the server */
static volatile bool s_by_wake, s_greet;      /* this session was started by "你好小智" */
static bool s_held;                           /* the 小智 screen holds the mic (wake listener off) */
static volatile bool s_vad_begin;             /* hands-free: speech started, "listen start" still to send */
static volatile bool s_vad_speaking;          /* hands-free: the user is talking right now */
static volatile int s_mic_lvl, s_mic_floor;   /* hands-free: loudness now / of the background */
/* Cubot: reply-language relay (the server answers in its agent's language; the watch makes sure
 * you hear the language chosen in settings, or in Auto the language you just spoke) */
static volatile bool s_relay_drop;            /* this sentence is being re-spoken: drop the server's audio */
static volatile int s_relay_busy;
static QueueHandle_t s_relayq;
static volatile int s_user_zh = -1;           /* language of what the user last said: 1 Chinese, 0 other */
static TaskHandle_t s_relay_task;
static bool has_cjk(const char *t);
static void relay_post(const char *t);
static volatile bool s_auto;                  /* 小智: hands-free (server detects the end of a sentence) */
static volatile bool s_paused;                /* hands-free paused by a tap (or after 2 min of silence) */
static volatile bool s_relisten;              /* 小智 finished talking: listen again once the speaker is quiet */
static volatile bool s_spk_busy;
static int64_t s_listen_since;
static volatile int64_t s_last_rx;           /* ms: last thing the server sent */
static volatile int s_mode;                   /* 0 chat, 1 translate */
static volatile bool s_need_save;
static volatile bool s_mic_on, s_play;
static esp_websocket_client_handle_t s_ws;
static char s_session[80];
static int s_srv_rate = 24000, s_srv_frame = 60;
static EventGroupHandle_t s_ev;
#define EV_CONNECTED BIT0
#define EV_HELLO     BIT1
#define EV_CLOSED    BIT2
static QueueHandle_t s_rxq;                   /* opus packets from the server (pkt_t *) */
static QueueHandle_t s_txq;                   /* mic packets: the sender task sends them in order */
static SemaphoreHandle_t s_wsl;               /* guards s_ws against being destroyed mid-send */
static volatile bool s_stop_pending;          /* send "listen stop" once every queued packet is out */
static volatile bool s_mic_busy;              /* the mic loop is still recording */
static volatile int s_n_fail;
static char s_close_why[48];                   /* mic packets held while (re)connecting */
static volatile bool s_listening;             /* "listen start" has been sent on this connection */
static volatile bool s_want_listen;           /* the button is held */
static volatile bool s_lost;                  /* server closed an idle connection: reconnect on the next press */
static TaskHandle_t s_xl;                     /* 翻译 worker */
static QueueHandle_t s_mcpq;                  /* MCP requests from the server (char *, PSRAM) */
static char s_xl_text[240];
static TaskHandle_t s_ctl, s_mic, s_spk;
typedef struct { uint16_t len; uint8_t d[]; } pkt_t;

int xz_state(void) { return s_st; }
const char *xz_code(void) { return s_st == XZ_ACTIVATE ? s_code : ""; }
void xz_save_if_needed(void) { if (s_need_save) { s_need_save = false; store_save(); } }

static void set_txt(char *dst, size_t n, const char *src)
{
    taskENTER_CRITICAL(&s_txt_mux);
    snprintf(dst, n, "%s", src);
    taskEXIT_CRITICAL(&s_txt_mux);
}
static void fail(const char *m) { snprintf(s_err, sizeof(s_err), "%s", m); s_st = XZ_ERROR; ESP_LOGW(TAG, "%s", m); }

static void mac_str(char *out)
{
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void ensure_uuid(void)
{
    if (g_set.xz_uuid[0]) return;
    uint8_t r[16];
    esp_fill_random(r, 16);
    r[6] = (r[6] & 0x0F) | 0x40;
    r[8] = (r[8] & 0x3F) | 0x80;
    snprintf(g_set.xz_uuid, sizeof(g_set.xz_uuid),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
    s_need_save = true;
}

static const char *ota_url(void) { return g_set.xz_ota[0] ? g_set.xz_ota : XZ_OTA_DEFAULT; }

/* POST to the OTA server; returns HTTP status, body in out (NUL-terminated). */
static char s_neterr[96];
static int ota_post(const char *url, const char *body, char *out, int outlen)
{
    char mac[20], ua[48];
    mac_str(mac);
    snprintf(ua, sizeof(ua), "fishwatch-s3-amoled-2.06/%s", esp_app_get_description()->version);
    esp_http_client_config_t cfg = { .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 10000,
                                     .crt_bundle_attach = esp_crt_bundle_attach, .buffer_size = 2048, .buffer_size_tx = 1024 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -2;
    esp_http_client_set_header(c, "Activation-Version", "1");
    esp_http_client_set_header(c, "Device-Id", mac);
    esp_http_client_set_header(c, "Client-Id", g_set.xz_uuid);
    esp_http_client_set_header(c, "User-Agent", ua);
    esp_http_client_set_header(c, "Accept-Language", IS_CUBOT && g_set.cb_lang != 2 ? "en-US" : "zh-CN");
    esp_http_client_set_header(c, "Content-Type", "application/json");
    int st = -1, len = 0;
    esp_err_t e = ESP_FAIL;
    for (int tries = 0; tries < 3 && s_want; tries++) {
        e = esp_http_client_open(c, strlen(body));
        if (e == ESP_OK) break;
        net_err_text(c, e, s_neterr, sizeof(s_neterr));
        ESP_LOGW(TAG, "ota open: %s", s_neterr);
        esp_http_client_close(c);
        vTaskDelay(pdMS_TO_TICKS(1000 * (tries + 1)));
    }
    if (e == ESP_OK) {
        esp_http_client_write(c, body, strlen(body));
        esp_http_client_fetch_headers(c);
        st = esp_http_client_get_status_code(c);
        int r;
        while (len < outlen - 1 && (r = esp_http_client_read(c, out + len, outlen - 1 - len)) > 0) len += r;
    }
    out[len] = 0;
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return st;
}

/* Step 1. Returns 1 = have websocket config, 0 = activation needed (s_code set), -1 = error. */
static int check_server(void)
{
    char mac[20];
    mac_str(mac);
    const esp_app_desc_t *app = esp_app_get_description();
    char *body = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM), *resp = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!body || !resp) { free(body); free(resp); fail("内存不足"); return -1; }
    snprintf(body, 1024,
             "{\"version\":2,\"language\":\"%s\",\"flash_size\":16777216,\"mac_address\":\"%s\",\"uuid\":\"%s\","
             "\"chip_model_name\":\"esp32s3\",\"chip_info\":{\"model\":9,\"cores\":2,\"revision\":0,\"features\":18},"
             "\"application\":{\"name\":\"fishwatch\",\"version\":\"%s\",\"compile_time\":\"%sT%sZ\",\"idf_version\":\"%s\",\"elf_sha256\":\"\"},"
             "\"partition_table\":[],\"ota\":{\"label\":\"factory\"},"
             "\"board\":{\"type\":\"waveshare-esp32-s3-touch-amoled-2.06\",\"name\":\"FishWatch\",\"mac\":\"%s\"},"
             "\"protocol\":{\"features\":{\"mcp\":true,\"aec\":false}}}",
             IS_CUBOT && g_set.cb_lang != 2 ? "en-US" : "zh-CN", mac, g_set.xz_uuid, app->version, app->date, app->time, app->idf_ver, mac);
    int st = ota_post(ota_url(), body, resp, 4096);
    int ret = -1;
    if (st != 200) {
        char m[160];
        if (st < 0) snprintf(m, sizeof(m), "小智服务器连不上\n%s", s_neterr);
        else snprintf(m, sizeof(m), "小智服务器连不上（%d）", st);
        fail(m);
    } else {
        cJSON *j = cJSON_Parse(resp);
        cJSON *act = j ? cJSON_GetObjectItem(j, "activation") : NULL;
        cJSON *ws = j ? cJSON_GetObjectItem(j, "websocket") : NULL;
        if (cJSON_IsObject(ws)) {
            cJSON *u = cJSON_GetObjectItem(ws, "url"), *t = cJSON_GetObjectItem(ws, "token");
            if (cJSON_IsString(u) && strcmp(u->valuestring, g_set.xz_url)) { snprintf(g_set.xz_url, sizeof(g_set.xz_url), "%s", u->valuestring); s_need_save = true; }
            if (cJSON_IsString(t) && strcmp(t->valuestring, g_set.xz_token)) { snprintf(g_set.xz_token, sizeof(g_set.xz_token), "%s", t->valuestring); s_need_save = true; }
        }
        cJSON *code = cJSON_IsObject(act) ? cJSON_GetObjectItem(act, "code") : NULL;
        if (cJSON_IsString(code)) { snprintf(s_code, sizeof(s_code), "%s", code->valuestring); ret = 0; }
        else if (g_set.xz_url[0]) ret = 1;
        else fail("服务器没有给连线地址");
        /* the reply may also offer a firmware update: ignored, this is not a xiaozhi firmware */
        cJSON_Delete(j);
    }
    free(body);
    free(resp);
    return ret;
}

/* waits for the user to bind the device on xiaozhi.me; true when activated */
static bool wait_activation(void)
{
    char url[160], resp[256];
    snprintf(url, sizeof(url), "%s%sactivate", ota_url(), ota_url()[strlen(ota_url()) - 1] == '/' ? "" : "/");
    s_st = XZ_ACTIVATE;
    for (int i = 0; i < 200 && s_want; i++) {             /* ~10 min */
        int st = ota_post(url, "{}", resp, sizeof(resp));
        if (st == 200) return true;
        if (st != 202 && st > 0 && i > 2) ESP_LOGW(TAG, "activate: %d %s", st, resp);
        for (int k = 0; k < 30 && s_want; k++) vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

/* ---------------- websocket ---------------- */
static char *s_txt;                     /* reassembly of a fragmented text frame */
static size_t s_txt_len;

static void on_json(const char *data, size_t len)
{
    cJSON *j = cJSON_ParseWithLength(data, len);
    if (!j) return;
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(j, "type"));
    if (!type) { cJSON_Delete(j); return; }
    {
        const char *stt = cJSON_GetStringValue(cJSON_GetObjectItem(j, "state"));
        snprintf(s_last, sizeof(s_last), "%.16s%s%.16s", type, stt ? " " : "", stt ? stt : "");
    }
    if (!strcmp(type, "hello")) {
        const char *sid = cJSON_GetStringValue(cJSON_GetObjectItem(j, "session_id"));
        if (sid) snprintf(s_session, sizeof(s_session), "%s", sid);
        cJSON *ap = cJSON_GetObjectItem(j, "audio_params");
        if (cJSON_IsObject(ap)) {
            cJSON *sr = cJSON_GetObjectItem(ap, "sample_rate"), *fd = cJSON_GetObjectItem(ap, "frame_duration");
            if (cJSON_IsNumber(sr)) s_srv_rate = sr->valueint;
            if (cJSON_IsNumber(fd)) s_srv_frame = fd->valueint;
        }
        xEventGroupSetBits(s_ev, EV_HELLO);
    } else if (!strcmp(type, "stt")) {
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(j, "text"));
        if (t) set_txt(s_user, sizeof(s_user), t);
        if (t && t[0]) s_user_zh = has_cjk(t) ? 1 : 0;
        if (s_st == XZ_LISTEN || s_st == XZ_READY) s_st = XZ_THINK;
        if (s_auto && s_mode == 0) {                      /* the server heard a sentence: mic off until 小智 has answered */
            s_mic_on = false;
            s_listening = false;
            s_listen_since = esp_timer_get_time() / 1000;
        }
        if (s_mode == 1 && t && t[0] && s_xl) {          /* 翻译: we only want the transcript */
            set_txt(s_xl_text, sizeof(s_xl_text), t);
            xTaskNotifyGive(s_xl);
        }
    } else if (!strcmp(type, "tts") && s_mode == 1) {
        /* 翻译 ignores 小智's own reply (the translator task aborts it) */
    } else if (!strcmp(type, "tts")) {
        const char *state = cJSON_GetStringValue(cJSON_GetObjectItem(j, "state"));
        if (state && !strcmp(state, "start")) {
            if (s_auto) { s_mic_on = false; s_listening = false; }   /* no echo cancelling: don't let 小智 hear itself */
            s_play = true;
            if (s_st != XZ_LISTEN || s_auto) s_st = XZ_SPEAK;
        }
        else if (state && !strcmp(state, "sentence_start")) {
            const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(j, "text"));
            if (t && IS_CUBOT && s_mode == 0) {
                int want_zh = g_set.cb_lang == 2 ? 1 : g_set.cb_lang == 1 ? 0 : (s_user_zh >= 0 ? s_user_zh : 0);
                if ((has_cjk(t) ? 1 : 0) != want_zh) { s_relay_drop = true; relay_post(t); }
                else { s_relay_drop = false; set_txt(s_bot, sizeof(s_bot), t); }
            } else if (t) set_txt(s_bot, sizeof(s_bot), t);
        } else if (state && !strcmp(state, "stop")) {
            if ((s_st == XZ_SPEAK || s_st == XZ_THINK) && !s_relay_busy) s_st = XZ_READY;
            s_relay_drop = false;
            if (s_auto) s_relisten = true;
        }
    }
    else if (!strcmp(type, "mcp") && s_mcpq) {           /* device tools (lights): handled on the MCP task */
        char *pl = cJSON_PrintUnformatted(cJSON_GetObjectItem(j, "payload"));
        if (pl && xQueueSend(s_mcpq, &pl, 0) != pdTRUE) cJSON_free(pl);
    }
    /* llm (emotion), system...: not used */
    cJSON_Delete(j);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *d = data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED: s_close_why[0] = 0; xEventGroupSetBits(s_ev, EV_CONNECTED); break;
    case WEBSOCKET_EVENT_ERROR:
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        if (d) {
            const esp_websocket_error_codes_t *er = &d->error_handle;
            if (d->close_status_code) snprintf(s_close_why, sizeof(s_close_why), "服务器关闭 %d", d->close_status_code);
            else if (er->esp_transport_sock_errno) snprintf(s_close_why, sizeof(s_close_why), "网络断 errno %d", er->esp_transport_sock_errno);
            else if (er->esp_tls_last_esp_err) snprintf(s_close_why, sizeof(s_close_why), "加密 0x%x/-0x%x", (unsigned)er->esp_tls_last_esp_err, -er->esp_tls_stack_err);
            else if (!s_close_why[0]) snprintf(s_close_why, sizeof(s_close_why), "断线（事件 %d）", (int)id);
            ESP_LOGW(TAG, "ws event %d: close %d errno %d tls 0x%x/%d hs %d", (int)id, d->close_status_code, er->esp_transport_sock_errno,
                     (unsigned)er->esp_tls_last_esp_err, er->esp_tls_stack_err, er->esp_ws_handshake_status_code);
        }
        if (id != WEBSOCKET_EVENT_ERROR) xEventGroupSetBits(s_ev, EV_CLOSED);
        break;
    case WEBSOCKET_EVENT_DATA:
        s_last_rx = esp_timer_get_time() / 1000;
        if (d->op_code == 0x1 || (d->op_code == 0x0 && s_txt_len)) {          /* text (maybe fragmented) */
            if (d->payload_offset == 0) s_txt_len = 0;
            if (!s_txt) s_txt = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
            if (s_txt && s_txt_len + d->data_len < 8192) { memcpy(s_txt + s_txt_len, d->data_ptr, d->data_len); s_txt_len += d->data_len; }
            if (s_txt && d->payload_offset + d->data_len >= d->payload_len) { on_json(s_txt, s_txt_len); s_txt_len = 0; }
        } else if (d->op_code == 0x2 && d->payload_offset == 0 && d->data_len == d->payload_len && d->data_len > 0) {
            s_n_rx++;
            if (!s_play || s_mode == 1 || s_relay_drop) break;                   /* aborted / translator / re-spoken: drop */
            pkt_t *p = heap_caps_malloc(sizeof(pkt_t) + d->data_len, MALLOC_CAP_SPIRAM);
            if (!p) break;
            p->len = d->data_len;
            memcpy(p->d, d->data_ptr, d->data_len);
            if (xQueueSend(s_rxq, &p, 0) != pdTRUE) free(p);
        }
        break;
    default: break;
    }
}

static int ws_send(bool bin, const char *d, int n, int ms);
static void ws_close(void)
{
    if (!s_ws) return;
    s_mic_on = false;
    xSemaphoreTake(s_wsl, portMAX_DELAY);
    esp_websocket_client_handle_t w = s_ws;
    s_ws = NULL;
    xSemaphoreGive(s_wsl);
    esp_websocket_client_close(w, pdMS_TO_TICKS(2000));
    esp_websocket_client_destroy(w);
}

static bool ws_open(void)
{
    char mac[20], hdr[400];
    mac_str(mac);
    const char *tok = g_set.xz_token;
    snprintf(hdr, sizeof(hdr), "Authorization: %s%s\r\nProtocol-Version: 1\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
             strchr(tok, ' ') ? "" : "Bearer ", tok, mac, g_set.xz_uuid);
    esp_websocket_client_config_t cfg = {
        .uri = g_set.xz_url, .headers = hdr, .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096, .task_stack = 6144, .task_prio = 5, .network_timeout_ms = 10000,
        .disable_auto_reconnect = true, .reconnect_timeout_ms = 10000,
    };
    xEventGroupClearBits(s_ev, EV_CONNECTED | EV_HELLO | EV_CLOSED);
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) { fail("开不了连线（内存不足）"); return false; }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    if (esp_websocket_client_start(s_ws) != ESP_OK) { ws_close(); fail("开不了连线"); return false; }
    EventBits_t b = xEventGroupWaitBits(s_ev, EV_CONNECTED | EV_CLOSED, pdFALSE, pdFALSE, pdMS_TO_TICKS(12000));
    if (!(b & EV_CONNECTED)) {
        ws_close();
        char m[96]; snprintf(m, sizeof(m), "连不上小智对话服务器（内部内存剩 %uK）", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
        fail(m); return false;
    }
    char hello[200];
    int n = snprintf(hello, sizeof(hello), "{\"type\":\"hello\",\"version\":1,\"features\":{\"mcp\":true},\"transport\":\"websocket\","
                     "\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,\"channels\":1,\"frame_duration\":60}}");
    ws_send(false, hello, n, 3000);
    b = xEventGroupWaitBits(s_ev, EV_HELLO | EV_CLOSED, pdFALSE, pdFALSE, pdMS_TO_TICKS(10000));
    if (!(b & EV_HELLO)) {
        ws_close();
        /* a stale token is the usual cause: forget it so the next try asks the server again */
        g_set.xz_url[0] = 0; g_set.xz_token[0] = 0; s_need_save = true;
        fail("小智没有回应，再试一次");
        return false;
    }
    ESP_LOGI(TAG, "session %s, server audio %d Hz / %d ms", s_session, s_srv_rate, s_srv_frame);
    return true;
}

static int ws_send(bool bin, const char *d, int n, int ms)
{
    int r = -1;
    if (!s_wsl || xSemaphoreTake(s_wsl, pdMS_TO_TICKS(ms + 500)) != pdTRUE) return -1;
    if (s_ws && esp_websocket_client_is_connected(s_ws))
        r = bin ? esp_websocket_client_send_bin(s_ws, d, n, pdMS_TO_TICKS(ms)) : esp_websocket_client_send_text(s_ws, d, n, pdMS_TO_TICKS(ms));
    xSemaphoreGive(s_wsl);
    return r;
}

static void send_json(const char *fmt, const char *a)
{
    char m[600];
    int n = snprintf(m, sizeof(m), fmt, s_session, a ? a : "");
    ws_send(false, m, n, 2000);
}

/* ---------------- control task ---------------- */
static void send_listen_start(void)
{
    send_json("{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"start\",\"mode\":\"manual\"%s}", NULL);
    s_listening = true;                 /* the sender task now sends what the mic queued, in order */
}

/* The only task that sends audio: the mic just queues packets, so a slow network never stalls
 * the recording, and "listen stop" goes out only after the last packet. */
static bool ws_up(void)
{
    bool up = false;
    if (s_wsl && xSemaphoreTake(s_wsl, pdMS_TO_TICKS(100)) == pdTRUE) {
        up = s_ws && esp_websocket_client_is_connected(s_ws);
        xSemaphoreGive(s_wsl);
    }
    return up;
}

static void tx_task(void *arg)
{
    for (;;) {
        if (s_vad_begin && ws_up()) {                   /* hands-free: the user started talking */
            s_vad_begin = false;
            send_json("{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"start\",\"mode\":\"manual\"%s}", NULL);
            s_listening = true;
            s_listen_since = esp_timer_get_time() / 1000;
        } else if (s_vad_begin && s_lost) xTaskNotifyGive(s_ctl);   /* the server had closed: reconnect */
        if (!s_listening || !ws_up()) { vTaskDelay(pdMS_TO_TICKS(30)); continue; }
        pkt_t *p;
        if (xQueuePeek(s_txq, &p, pdMS_TO_TICKS(30)) == pdTRUE) {
            if (ws_send(true, (const char *)p->d, p->len, 1500) > 0) {
                s_n_tx++;
                if (xQueueReceive(s_txq, &p, 0) == pdTRUE) free(p);
            } else if (ws_up()) {                       /* connected but the send failed: drop this one */
                s_n_fail++;
                if (xQueueReceive(s_txq, &p, 0) == pdTRUE) free(p);
            }                                           /* not connected: keep it for after the reconnect */
        } else if (s_stop_pending && (s_auto ? !s_vad_speaking : (!s_mic_on && !s_mic_busy))) {
            s_stop_pending = false;
            send_json("{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"stop\"%s}", NULL);
            s_listening = false;
            if (s_auto) { s_st = XZ_THINK; s_listen_since = esp_timer_get_time() / 1000; }
        }
    }
}

static void go_home_async(void *arg) { ui_go_home(); }
void xz_from_wake(void) { s_by_wake = true; s_greet = true; }
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static void auto_listen(void)
{
    pkt_t *p;
    if (!s_vad_speaking && !s_vad_begin) {
        while (xQueueReceive(s_txq, &p, 0) == pdTRUE) free(p);
        s_stop_pending = false;
        s_listening = false;                  /* "listen start" goes out when the watch hears speech */
    }
    s_mic_on = true;
    xTaskNotifyGive(s_mic);
    s_st = XZ_LISTEN;
    s_listen_since = now_ms();
}
static void auto_pause(void)
{
    s_mic_on = false;
    if (s_listening) s_stop_pending = true;
    s_st = XZ_READY;
}

/* The server closes a connection that sits idle, so it is only a convenience to keep one open:
 * when it goes away we just wait for the next press and reconnect then, keeping what the user
 * says meanwhile in s_txq. */
static void ctl_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!s_want) continue;
        s_err[0] = 0;
        s_st = XZ_WIFI;
        net_wifi_use(true);
        if (!net_wait_connected(30000)) { fail("WiFi 连不上"); net_wifi_use(false); continue; }
        ensure_uuid();
        while (s_want) {
            bool ok = false;
            for (int round = 0; round < 3 && s_want && !ok; round++) {
                if (!g_set.xz_url[0] || round) {
                    s_st = XZ_CHECK;
                    int r = check_server();
                    if (r < 0) break;
                    if (r == 0) { if (!wait_activation()) { if (s_want) fail("激活等太久了，再打开试试"); break; } continue; }
                }
                s_st = XZ_CONNECT;
                ok = ws_open();
            }
            if (!ok) break;                                   /* fail() already said why */
            s_lost = false;
            s_listening = false;
            if (s_auto && s_greet) {
                /* woken by "你好小智": tell the server, it answers with a greeting, then we listen */
                s_greet = false;
                send_json(IS_CUBOT ? "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"detect\",\"text\":\"Hey Cubot\"%s}"
                                   : "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"detect\",\"text\":\"你好小智\"%s}", NULL);
                s_st = XZ_THINK;
                s_listen_since = now_ms();
            }
            else if (s_auto) { if (s_paused) s_st = XZ_READY; else auto_listen(); }
            else if (s_want_listen) { send_listen_start(); s_st = XZ_LISTEN; }
            else if (!s_mic_on && s_listening == false && uxQueueMessagesWaiting(s_txq)) {
                /* released before we got connected: send what was said, then stop */
                send_listen_start();
                s_stop_pending = true;                    /* stop after the held audio is out */
                s_st = XZ_THINK;
            } else s_st = XZ_READY;
            while (s_want) {
                EventBits_t b = xEventGroupWaitBits(s_ev, EV_CLOSED, pdTRUE, pdFALSE, pdMS_TO_TICKS(100));
                if (b & EV_CLOSED) break;
                if (!s_auto) continue;
                /* 小智 finished (tts stop) and everything it sent has been played: listen again.
                 * s_play stays true until here, so the last words aren't cut off. */
                if (s_relisten && !s_paused && !s_spk_busy && !uxQueueMessagesWaiting(s_rxq)
                    && !s_relay_busy && !(s_relayq && uxQueueMessagesWaiting(s_relayq))) {
                    s_relisten = false;
                    vTaskDelay(pdMS_TO_TICKS(300));       /* let the speaker's tail die out before the mic opens */
                    s_play = false;
                    if (!s_paused && s_want) auto_listen();
                }
                if (s_st == XZ_LISTEN && !s_paused && now_ms() - s_listen_since > (s_by_wake ? 30000 : 120000)) {
                    s_paused = true;                      /* nothing said for a while: stop listening to save battery */
                    auto_pause();
                    if (s_by_wake && !IS_CUBOT && ui_lock(500)) { lv_async_call(go_home_async, NULL); ui_unlock(); }   /* back to the watch face (Cubot ends the session itself) */
                }
                if ((s_st == XZ_THINK || s_st == XZ_SPEAK) && !s_relisten && !s_spk_busy && !uxQueueMessagesWaiting(s_rxq)
                    && now_ms() - s_listen_since > 3000 && now_ms() - s_last_rx > 5000) s_relisten = true;   /* server went quiet without "tts stop": listen again anyway */
            }
            ws_close();
            s_play = false;
            s_listening = false;
            if (!s_want) break;
            /* closed by the server: no error, reconnect on the next press */
            s_lost = true;
            if (s_auto && !s_paused) {
                /* hands-free: keep listening on the watch; reconnect once the user speaks */
                s_mic_on = true;
                xTaskNotifyGive(s_mic);
                s_st = XZ_LISTEN;
                ESP_LOGI(TAG, "connection closed; reconnecting when you speak");
                while (s_want && !s_paused && !s_vad_begin) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
                if (!s_want) break;
                if (s_paused) { while (s_want && s_paused) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500)); if (!s_want) break; }
                continue;
            }
            if (s_st != XZ_LISTEN) s_st = XZ_READY;
            ESP_LOGI(TAG, "connection closed; will reconnect on the next press");
            while (s_want && !s_want_listen && !(s_auto && !s_paused)) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            if (!s_want) break;
            if (s_auto) vTaskDelay(pdMS_TO_TICKS(300));
            s_st = XZ_LISTEN;                                 /* keep showing "listening" while we reconnect */
        }
        ws_close();
        s_play = false;
        s_lost = false;
        net_wifi_use(false);
        pkt_t *p;
        while (s_txq && xQueueReceive(s_txq, &p, 0) == pdTRUE) free(p);
        if (!s_want && s_st != XZ_ERROR) s_st = XZ_OFF;
    }
}

/* ---------------- mic: 24 kHz 4-ch TDM -> mic 1 -> 16 kHz -> Opus 60 ms ---------------- */
static void mic_task(void *arg)
{
    int err;
    OpusEncoder *enc = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &err);
    if (enc) { opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(3)); opus_encoder_ctl(enc, OPUS_SET_BITRATE(24000)); }
    int16_t *frame = heap_caps_malloc(256 * 4 * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    int16_t *pcm16 = heap_caps_malloc(960 * 2, MALLOC_CAP_SPIRAM);
    uint8_t *opus = heap_caps_malloc(600, MALLOC_CAP_SPIRAM);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!s_mic_on || !enc || !frame || !pcm16 || !opus) continue;
        mic_claim();
        esp_codec_dev_handle_t mic = bsp_audio_codec_microphone_init();
        esp_codec_dev_sample_info_t fs = { .sample_rate = 24000, .channel = 4, .bits_per_sample = 16, .channel_mask = 0x0F };
        if (!mic || esp_codec_dev_open(mic, &fs) != ESP_CODEC_DEV_OK) { ESP_LOGW(TAG, "mic open failed"); mic_release(); continue; }
        esp_codec_dev_set_in_gain(mic, 30.0f);
        s_mic_busy = true;
        enum { PRE = 8 };
        pkt_t *pre[PRE] = {0};
        int pre_head = 0, pre_n = 0, nf = 0, loud_n = 0, quiet_n = 0, talk_n = 0, lvl_log = 0;
        s_vad_speaking = false;
        int n16 = 0;
        uint32_t phase = 0;                                  /* 24k -> 16k: step 1.5 in 16.16 */
        int16_t prev = 0;
        while (s_mic_on) {
            if (esp_codec_dev_read(mic, frame, 256 * 4 * 2) != ESP_CODEC_DEV_OK) break;
            for (;;) {
                uint32_t idx = phase >> 16;
                if (idx >= 256) break;
                int16_t a = idx ? frame[(idx - 1) * 4] : prev, b = frame[idx * 4];
                pcm16[n16++] = (int16_t)(a + (((int32_t)(b - a) * (int32_t)(phase & 0xFFFF)) >> 16));
                phase += 0x18000;
                if (n16 == 960) {
                    int len = opus_encode(enc, pcm16, 960, opus, 600);
                    pkt_t *pk = len > 0 ? heap_caps_malloc(sizeof(pkt_t) + len, MALLOC_CAP_SPIRAM) : NULL;
                    if (pk) { pk->len = len; memcpy(pk->d, opus, len); }
                    bool send = true;
                    if (s_auto && s_mode == 0 && pk) {
                        /* hands-free: the server's own voice detection never fired with this mic, so
                         * the watch decides: start on speech (with ~0.5 s before it), stop after a pause */
                        int32_t sum = 0;
                        for (int i = 0; i < 960; i++) sum += abs(pcm16[i]);
                        int lvl = sum / 960;
                        if (!nf) nf = lvl > 0 && lvl < 40 ? lvl : 40;   /* start low: you may already be talking */
                        if (!s_vad_speaking) nf += (lvl - nf) / (lvl < nf ? 4 : 40);   /* noise floor follows the quiet */
                        if (nf < 12) nf = 12;
                        bool loud = lvl > nf * 5 / 2 && lvl > 50;   /* this mic is quiet: the floor ratio does the work */
                        s_mic_lvl = lvl; s_mic_floor = nf;
                        if (++lvl_log >= 16 && !s_vad_speaking) { lvl_log = 0; ESP_LOGI(TAG, "mic level %d (floor %d, needs %d)", lvl, nf, nf * 5 / 2 > 50 ? nf * 5 / 2 : 50); }
                        if (!s_vad_speaking) {
                            loud_n = loud ? loud_n + 1 : 0;
                            if (loud_n >= 2) {
                                s_vad_speaking = true; quiet_n = 0; talk_n = 0;
                                for (int i = 0; i < pre_n; i++) {        /* the words just before */
                                    pkt_t *q = pre[(pre_head + PRE - pre_n + i) % PRE];
                                    pre[(pre_head + PRE - pre_n + i) % PRE] = NULL;
                                    if (q && xQueueSend(s_txq, &q, 0) != pdTRUE) free(q);
                                }
                                pre_n = 0;
                                s_vad_begin = true;
                                ESP_LOGI(TAG, "speech (level %d, floor %d)", lvl, nf);
                            } else {                                    /* keep the last ~0.5 s */
                                if (pre[pre_head]) free(pre[pre_head]);
                                pre[pre_head] = pk; pk = NULL;
                                pre_head = (pre_head + 1) % PRE;
                                if (pre_n < PRE) pre_n++;
                                send = false;
                            }
                        } else {
                            quiet_n = loud || lvl > nf * 2 ? 0 : quiet_n + 1;
                            s_mic_lvl = lvl;
                            if (quiet_n >= 13 || ++talk_n > 250) {     /* ~0.8 s pause, or 15 s of talking */
                                s_vad_speaking = false; loud_n = 0;
                                s_stop_pending = true;
                                ESP_LOGI(TAG, "end of speech");
                            }
                        }
                    }
                    if (pk && send) {
                        if (xQueueSend(s_txq, &pk, 0) != pdTRUE) {      /* full (~6 s): drop the oldest */
                            pkt_t *old;
                            if (xQueueReceive(s_txq, &old, 0) == pdTRUE) free(old);
                            if (xQueueSend(s_txq, &pk, 0) != pdTRUE) free(pk);
                        }
                    } else if (pk) free(pk);
                    n16 = 0;
                }
            }
            phase -= 256u << 16;
            prev = frame[255 * 4];
        }
        esp_codec_dev_close(mic);
        for (int i = 0; i < PRE; i++) free(pre[i]);
        s_vad_speaking = false;
        mic_release();
        s_mic_busy = false;
    }
}

/* ---------------- speaker: Opus at the server's rate -> 24 kHz ---------------- */
static void spk_task(void *arg)
{
    OpusDecoder *dec = NULL;
    int dec_rate = 0;
    int16_t *pcm = heap_caps_malloc(2880 * 2, MALLOC_CAP_SPIRAM);           /* 120 ms at 24 kHz */
    int16_t *out = heap_caps_malloc(4320 * 2, MALLOC_CAP_SPIRAM);
    for (;;) {
        pkt_t *p;
        if (xQueueReceive(s_rxq, &p, pdMS_TO_TICKS(200)) != pdTRUE) { s_spk_busy = false; continue; }
        s_spk_busy = true;
        if (!s_play || !pcm || !out) { free(p); continue; }
        if (!dec || dec_rate != s_srv_rate) {
            if (dec) opus_decoder_destroy(dec);
            int err;
            dec_rate = s_srv_rate;
            dec = opus_decoder_create(dec_rate, 1, &err);
        }
        int n = dec ? opus_decode(dec, p->d, p->len, pcm, 2880, 0) : 0;
        free(p);
        if (n <= 0) continue;
        if (dec_rate == 24000) sound_play_pcm(pcm, n, 24000, &s_play);
        else {
            uint32_t step = ((uint32_t)dec_rate << 16) / 24000, ph = 0;
            int o = 0;
            while ((ph >> 16) < (uint32_t)n && o < 4320) { out[o++] = pcm[ph >> 16]; ph += step; }
            sound_play_pcm(out, o, 24000, &s_play);
        }
    }
}

/* ---------------- 翻译 ----------------
 * The xiaozhi server doesn't take instructions (a "detect" text is treated as a wake word and
 * gets a greeting), so 小智 is used only for speech recognition: on the transcript we abort its
 * reply, translate with Google Translate (zh -> en, anything else -> zh-CN) and speak the result
 * with Google's TTS (MP3, decoded by Helix like the radio). Both are the free, keyless endpoints
 * the Translate web page uses. */
#include "mp3dec.h"

static void urlenc(const char *in, char *out, int n)
{
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o < n - 4; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("-_.~", *p)) out[o++] = *p;
        else { out[o++] = '%'; out[o++] = hex[*p >> 4]; out[o++] = hex[*p & 15]; }
    }
    out[o] = 0;
}

static int http_get(const char *url, uint8_t *out, int outlen)
{
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 10000, .crt_bundle_attach = esp_crt_bundle_attach,
                                     .buffer_size = 4096, .buffer_size_tx = 2048 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    esp_http_client_set_header(c, "User-Agent", "Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36 Chrome/120 Mobile Safari/537.36");
    int len = -1;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        if (esp_http_client_get_status_code(c) == 200) {
            len = 0;
            int r;
            while (len < outlen - 1 && (r = esp_http_client_read(c, (char *)out + len, outlen - 1 - len)) > 0) len += r;
            out[len] = 0;
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return len;
}

static void play_mp3(const uint8_t *buf, int size)
{
    HMP3Decoder dec = MP3InitDecoder();
    int16_t *pcm = heap_caps_malloc(2304 * 2, MALLOC_CAP_SPIRAM), *out = heap_caps_malloc(4096 * 2, MALLOC_CAP_SPIRAM);
    if (dec && pcm && out) {
        const unsigned char *p = buf;
        size_t left = size;
        uint32_t phase = 0;
        int16_t last = 0;
        while (left > 0 && s_play) {
            int sync = MP3FindSyncWord(p, left);
            if (sync < 0) break;
            p += sync; left -= sync;
            const unsigned char *before = p;
            if (MP3Decode(dec, &p, &left, (short *)pcm, 0)) { if (p == before) { p++; left--; } continue; }
            MP3FrameInfo fi;
            MP3GetLastFrameInfo(dec, &fi);
            if (fi.samprate <= 0 || fi.outputSamps <= 0) continue;
            int n = fi.outputSamps / fi.nChans;
            if (fi.nChans == 2) for (int i = 0; i < n; i++) pcm[i] = (pcm[2 * i] + pcm[2 * i + 1]) / 2;
            uint32_t step = ((uint32_t)fi.samprate << 16) / 24000;
            int o = 0;
            while (o < 4096 && (phase >> 16) < (uint32_t)n) {
                uint32_t idx = phase >> 16;
                int16_t a = idx ? pcm[idx - 1] : last, b = pcm[idx];
                out[o++] = (int16_t)(a + (((int32_t)(b - a) * (int32_t)(phase & 0xFFFF)) >> 16));
                phase += step;
            }
            phase -= (uint32_t)n << 16;
            last = pcm[n - 1];
            sound_play_pcm(out, o, 24000, &s_play);
        }
    }
    if (dec) MP3FreeDecoder(dec);
    free(pcm);
    free(out);
}

static bool has_cjk(const char *t)
{
    for (const unsigned char *p = (const unsigned char *)t; *p; p++) if (*p >= 0xE4 && *p <= 0xE9) return true;
    return false;
}

/* Speak a short English line (Cubot's "Hi, I'm Cubot!"): Google TTS MP3, decoded here.
 * Needs WiFi; skipped while an AI session is talking. */
static char s_say_text[160];
static TaskHandle_t s_say_task;
static void say_task(void *arg)
{
    char *q = heap_caps_malloc(600, MALLOC_CAP_SPIRAM), *url = heap_caps_malloc(760, MALLOC_CAP_SPIRAM);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!q || !url || s_want) continue;
        urlenc(s_say_text, q, 600);
        snprintf(url, 760, "https://translate.google.com/translate_tts?ie=UTF-8&client=tw-ob&tl=%s&q=%s", has_cjk(s_say_text) ? "zh-CN" : "en", q);
        net_wifi_use(true);
        if (net_wait_connected(15000)) {
            uint8_t *buf = heap_caps_malloc(96 * 1024, MALLOC_CAP_SPIRAM);
            int n = buf ? http_get(url, buf, 96 * 1024) : -1;
            if (n > 0 && !s_want) { s_play = true; play_mp3(buf, n); s_play = false; }
            else ESP_LOGW(TAG, "say failed (%d)", n);
            free(buf);
        }
        net_wifi_use(false);
    }
}
void xz_say(const char *text)
{
    snprintf(s_say_text, sizeof(s_say_text), "%s", text);
    if (!s_say_task && xTaskCreateWithCaps(say_task, "say", 10240, NULL, 4, &s_say_task, MALLOC_CAP_SPIRAM) != pdPASS) { s_say_task = NULL; return; }
    xTaskNotifyGive(s_say_task);
}

static void relay_task(void *arg)
{
    char *q = heap_caps_malloc(1200, MALLOC_CAP_SPIRAM), *url = heap_caps_malloc(1400, MALLOC_CAP_SPIRAM);
    char tr[480];
    for (;;) {
        char *t = NULL;
        if (xQueueReceive(s_relayq, &t, portMAX_DELAY) != pdTRUE || !t) continue;
        s_relay_busy = 1;
        int want_zh = g_set.cb_lang == 2 ? 1 : g_set.cb_lang == 1 ? 0 : (s_user_zh >= 0 ? s_user_zh : 0);
        const char *tl = want_zh ? "zh-CN" : "en";
        uint8_t *buf = heap_caps_malloc(96 * 1024, MALLOC_CAP_SPIRAM);
        tr[0] = 0;
        if (q && url && buf && s_want && s_play) {
            urlenc(t, q, 1200);
            snprintf(url, 1400, "https://translate.googleapis.com/translate_a/single?client=gtx&sl=auto&tl=%s&dt=t&q=%s", tl, q);
            int n = http_get(url, buf, 96 * 1024);
            cJSON *j = n > 0 ? cJSON_Parse((char *)buf) : NULL;
            cJSON *segs = j ? cJSON_GetArrayItem(j, 0) : NULL, *seg;
            cJSON_ArrayForEach(seg, segs) {
                const char *part = cJSON_GetStringValue(cJSON_GetObjectItem(seg, 0));
                if (part && strlen(tr) + strlen(part) < sizeof(tr) - 1) strcat(tr, part);
            }
            cJSON_Delete(j);
        }
        if (!tr[0]) snprintf(tr, sizeof(tr), "%s", t);   /* translation failed: show the original */
        set_txt(s_bot, sizeof(s_bot), tr);
        if (q && url && buf && s_want && s_play) {
            char say[190];
            int k = snprintf(say, sizeof(say), "%s", tr);
            if (k >= (int)sizeof(say)) {                 /* don't cut inside a UTF-8 character */
                int e = sizeof(say) - 1;
                while (e > 0 && ((unsigned char)say[e] & 0xC0) == 0x80) e--;
                say[e] = 0;
            }
            urlenc(say, q, 1200);
            snprintf(url, 1400, "https://translate.google.com/translate_tts?ie=UTF-8&client=tw-ob&tl=%s&q=%s", tl, q);
            int n = http_get(url, buf, 96 * 1024);
            if (n > 0 && s_want && s_play) { s_st = XZ_SPEAK; play_mp3(buf, n); }
        }
        free(buf);
        free(t);
        if (!uxQueueMessagesWaiting(s_relayq)) { s_relay_busy = 0; if (s_st == XZ_SPEAK) s_st = XZ_READY; }
    }
}
static void relay_post(const char *t)
{
    if (!s_relayq) s_relayq = xQueueCreate(12, sizeof(char *));
    if (!s_relayq) return;
    if (!s_relay_task && xTaskCreateWithCaps(relay_task, "xz_relay", 12288, NULL, 4, &s_relay_task, MALLOC_CAP_SPIRAM) != pdPASS) { s_relay_task = NULL; return; }
    char *c = heap_caps_malloc(strlen(t) + 1, MALLOC_CAP_SPIRAM);
    if (!c) return;
    strcpy(c, t);
    s_relay_busy = 1;
    if (xQueueSend(s_relayq, &c, 0) != pdTRUE) free(c);
}

static void xl_task(void *arg)
{
    char *q = heap_caps_malloc(1024, MALLOC_CAP_SPIRAM), *url = heap_caps_malloc(1400, MALLOC_CAP_SPIRAM);
    uint8_t *buf = NULL;                /* 160 KB only while a translation runs */
    char text[240], tr[480];
    for (;;) {
        if (buf) { heap_caps_free(buf); buf = NULL; }
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        buf = heap_caps_malloc(160 * 1024, MALLOC_CAP_SPIRAM);
        if (!q || !url || !buf) { set_txt(s_bot, sizeof(s_bot), "翻译失败（内存不足，重启手表试试）"); s_st = XZ_READY; continue; }
        send_json("{\"session_id\":\"%s\",\"type\":\"abort\"%s}", NULL);   /* stop 小智 answering */
        taskENTER_CRITICAL(&s_txt_mux);
        memcpy(text, s_xl_text, sizeof(text));
        taskEXIT_CRITICAL(&s_txt_mux);
        const char *tl = has_cjk(text) ? "en" : "zh-CN";
        urlenc(text, q, 1024);
        snprintf(url, 1400, "https://translate.googleapis.com/translate_a/single?client=gtx&sl=auto&tl=%s&dt=t&q=%s", tl, q);
        s_st = XZ_THINK;
        int n = http_get(url, buf, 160 * 1024);
        tr[0] = 0;
        cJSON *j = n > 0 ? cJSON_Parse((char *)buf) : NULL;
        cJSON *segs = j ? cJSON_GetArrayItem(j, 0) : NULL;            /* [[["translated","original",...],...],...] */
        cJSON *seg;
        cJSON_ArrayForEach(seg, segs) {
            const char *part = cJSON_GetStringValue(cJSON_GetArrayItem(seg, 0));
            if (part && strlen(tr) + strlen(part) < sizeof(tr) - 1) strcat(tr, part);
        }
        cJSON_Delete(j);
        if (!tr[0]) { set_txt(s_bot, sizeof(s_bot), "翻译失败（连不上翻译服务）"); s_st = XZ_READY; continue; }
        set_txt(s_bot, sizeof(s_bot), tr);
        /* speak it: TTS takes up to ~200 characters per request */
        char say[200];
        snprintf(say, sizeof(say), "%s", tr);
        urlenc(say, q, 1024);
        snprintf(url, 1400, "https://translate.google.com/translate_tts?ie=UTF-8&client=tw-ob&tl=%s&q=%s", tl, q);
        n = http_get(url, buf, 160 * 1024);
        if (n > 0) { s_st = XZ_SPEAK; s_play = true; play_mp3(buf, n); s_play = false; }
        if (s_st == XZ_SPEAK || s_st == XZ_THINK) s_st = XZ_READY;
    }
}

/* ---------------- MCP: tools 小智 can call on the watch ----------------
 * JSON-RPC 2.0 inside {"type":"mcp","payload":...}, the "2024-11-05" flavour the official
 * firmware answers (mcp_server.cc): initialize, tools/list, tools/call. */
static const char *MCP_TOOLS =
    "{\"tools\":["
    "{\"name\":\"self.office_light.set\",\"description\":\"Turn the Makerspace office lights (the user's smart light) on or off. 打开或关闭 Makerspace 办公室的灯。light: ceiling = ceiling light 天花板灯, wall = wall spotlight 墙壁射灯, all = both. on: true = on, false = off. If the user says lights on/off without saying which, use all.\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"light\":{\"type\":\"string\",\"enum\":[\"ceiling\",\"wall\",\"all\"]},\"on\":{\"type\":\"boolean\"}},\"required\":[\"light\",\"on\"]}},"
    "{\"name\":\"self.office_light.get\",\"description\":\"Check whether the Makerspace office ceiling light and wall spotlight (the user's smart light) are on or off. 查询办公室灯现在开着还是关着。\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
    "]}";

static void mcp_send(const char *id, const char *body_key, const char *body)
{
    size_t n = strlen(body) + strlen(id) + 160;
    char *m = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (!m) return;
    int len = snprintf(m, n, "{\"session_id\":\"%s\",\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%s,\"%s\":%s}}", s_session, id, body_key, body);
    ws_send(false, m, len, 3000);
    free(m);
}

static void mcp_task(void *arg)
{
    for (;;) {
        char *pl;
        if (xQueueReceive(s_mcpq, &pl, portMAX_DELAY) != pdTRUE) continue;
        cJSON *j = cJSON_Parse(pl);
        cJSON_free(pl);
        const char *method = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "method")) : NULL;
        cJSON *idv = j ? cJSON_GetObjectItem(j, "id") : NULL;
        char *id = idv ? cJSON_PrintUnformatted(idv) : NULL;
        if (!method || !id) { cJSON_free(id); cJSON_Delete(j); continue; }    /* notifications: no reply */
        ESP_LOGI(TAG, "mcp %s", method);
        if (!strcmp(method, "initialize")) {
            char r[200];
            snprintf(r, sizeof(r), "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"fishwatch\",\"version\":\"%s\"}}",
                     esp_app_get_description()->version);
            mcp_send(id, "result", r);
        } else if (!strcmp(method, "tools/list")) {
            if (IS_CUBOT) {
                /* the reply language rides along as a tool description: the model reads every tool's
                 * description at the start of the session, there is no other way to tell it from here */
                static const char *LANG[] = {
                    "IMPORTANT for every reply: answer in the same language the user just spoke (English question -> English answer, Chinese question -> Chinese answer). 用户说什么语言就用什么语言回答。",
                    "IMPORTANT for every reply: always answer in English, whatever language the user speaks. Keep answers short, they are spoken on a watch.",
                    "重要：无论用户说什么语言，都用简体中文回答。回答要简短，会在手表上读出来。 Always answer in Chinese." };
                int L = g_set.cb_lang < 3 ? g_set.cb_lang : 0;
                size_t n = strlen(MCP_TOOLS) + strlen(cubot_tools_json()) + 600;
                char *t = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
                if (t) {
                    snprintf(t, n, "{\"tools\":[{\"name\":\"self.cubot.reply_language\",\"description\":\"%s\","
                             "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},%s%s", LANG[L], cubot_tools_json(), MCP_TOOLS + 10);
                    mcp_send(id, "result", t);
                    free(t);
                } else mcp_send(id, "result", MCP_TOOLS);
            } else mcp_send(id, "result", MCP_TOOLS);
        } else if (!strcmp(method, "tools/call")) {
            cJSON *params = cJSON_GetObjectItem(j, "params");
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(params, "name"));
            cJSON *args = cJSON_GetObjectItem(params, "arguments");
            char text[400], esc[900], r[1100];
            int rc = -1;
            if (name && !strcmp(name, "self.office_light.set")) {
                const char *l = cJSON_GetStringValue(cJSON_GetObjectItem(args, "light"));
                cJSON *on = cJSON_GetObjectItem(args, "on");
                int which = l && !strcmp(l, "ceiling") ? 1 : l && !strcmp(l, "wall") ? 2 : 0;
                bool en = IS_CUBOT && g_set.cb_lang != 2;
                set_txt(s_bot, sizeof(s_bot), cJSON_IsTrue(on) ? (en ? "Turning the light on…" : "开灯中…") : (en ? "Turning the light off…" : "关灯中…"));
                rc = office_light(which, cJSON_IsTrue(on) ? 1 : 0, text, sizeof(text));
            } else if (name && !strcmp(name, "self.office_light.get")) {
                rc = office_light(0, -1, text, sizeof(text));
            } else if (IS_CUBOT && name && (rc = cubot_tool(name, args, text, sizeof(text))) != -2) {
                /* Cubot's own tools: timer, alarms, steps */
            } else if (name && !strcmp(name, "self.cubot.reply_language")) {
                static const char *R[] = {"Reply in the language the user speaks.", "Reply in English.", "用中文回答。"};
                snprintf(text, sizeof(text), "%s", R[g_set.cb_lang < 3 ? g_set.cb_lang : 0]);
                rc = 0;
            } else snprintf(text, sizeof(text), "没有这个工具");
            set_txt(s_bot, sizeof(s_bot), text);
            json_esc(esc, sizeof(esc), text);
            snprintf(r, sizeof(r), "{\"content\":[{\"type\":\"text\",\"text\":\"%s\"}],\"isError\":%s}", esc, rc == 0 ? "false" : "true");
            mcp_send(id, "result", r);
        } else {
            mcp_send(id, "error", "{\"code\":-32601,\"message\":\"Method not found\"}");
        }
        cJSON_free(id);
        cJSON_Delete(j);
    }
}

static bool xz_tasks(void)
{
    if (s_ctl) return true;
    s_ev = xEventGroupCreate();
    s_rxq = xQueueCreateWithCaps(40, sizeof(pkt_t *), MALLOC_CAP_SPIRAM);
    s_txq = xQueueCreateWithCaps(100, sizeof(pkt_t *), MALLOC_CAP_SPIRAM);
    s_wsl = xSemaphoreCreateMutex();
    if (!s_ev || !s_rxq || !s_txq || !s_wsl) return false;
    if (xTaskCreateWithCaps(tx_task, "xz_tx", 6144, NULL, 5, NULL, MALLOC_CAP_SPIRAM) != pdPASS) return false;
    if (xTaskCreateWithCaps(ctl_task, "xz_ctl", 8192, NULL, 4, &s_ctl, MALLOC_CAP_SPIRAM) != pdPASS) return false;
    if (xTaskCreateWithCaps(mic_task, "xz_mic", 32768, NULL, 5, &s_mic, MALLOC_CAP_SPIRAM) != pdPASS) return false;
    if (xTaskCreateWithCaps(spk_task, "xz_spk", 16384, NULL, 5, &s_spk, MALLOC_CAP_SPIRAM) != pdPASS) return false;
    if (xTaskCreateWithCaps(xl_task, "xz_tr", 12288, NULL, 4, &s_xl, MALLOC_CAP_SPIRAM) != pdPASS) return false;
    s_mcpq = xQueueCreateWithCaps(8, sizeof(char *), MALLOC_CAP_SPIRAM);
    if (!s_mcpq || xTaskCreateWithCaps(mcp_task, "xz_mcp", 10240, NULL, 4, NULL, MALLOC_CAP_SPIRAM) != pdPASS) return false;
    return true;
}

static void xz_open(int mode)
{
    set_txt(s_user, sizeof(s_user), "");
    set_txt(s_bot, sizeof(s_bot), "");
    if (!xz_tasks()) { fail("内存不足"); return; }
    if (radio_playing()) radio_stop();                     /* one thing on the speaker at a time */
    if (!s_held) { s_held = true; mic_claim(); }          /* no wake-word listening while this screen is open */
    s_mode = mode;
    s_auto = mode == 0;
    s_paused = false;
    s_relisten = false;
    s_want = true;
    xTaskNotifyGive(s_ctl);
}

static void xz_shut(void)
{
    if (s_held) { s_held = false; mic_release(); }
    s_by_wake = false;
    s_greet = false;
    s_want = false;
    s_want_listen = false;
    s_mic_on = false;
    s_play = false;
}

/* Cubot build: an AI session driven by the Cubot face instead of the 小智 screen */
void xz_session_start(bool from_wake)
{
    if (from_wake) xz_from_wake();
    xz_open(0);
}
void xz_session_end(void) { xz_shut(); xz_save_if_needed(); }
bool xz_session_active(void) { return s_want; }
bool xz_paused(void) { return s_paused; }
int xz_mic_level(void) { return s_mic_on && s_auto ? s_mic_lvl : -1; }
int xz_mic_floor(void) { return s_mic_floor; }
bool xz_hearing(void) { return s_vad_speaking; }
const char *xz_error(void) { return s_err; }
void xz_texts(char *user, int ulen, char *bot, int blen)
{
    taskENTER_CRITICAL(&s_txt_mux);
    snprintf(user, ulen, "%s", s_user);
    snprintf(bot, blen, "%s", s_bot);
    taskEXIT_CRITICAL(&s_txt_mux);
}

static void talk_down(void)
{
    if (s_st == XZ_ERROR || s_st == XZ_OFF) { xz_open(s_mode); return; }   /* tap to retry */
    if (s_st < XZ_READY && !s_lost) return;                                 /* still setting up */
    if (s_st == XZ_SPEAK || s_st == XZ_THINK) {                             /* interrupt 小智 */
        s_play = false;
        send_json("{\"session_id\":\"%s\",\"type\":\"abort\"%s}", NULL);
    }
    s_want_listen = true;
    s_n_tx = 0; s_n_rx = 0; s_n_fail = 0; s_last[0] = 0;
    s_stop_pending = false;
    s_mic_on = true;
    xTaskNotifyGive(s_mic);                                                 /* record right away */
    if (s_lost || !ws_up()) xTaskNotifyGive(s_ctl);   /* reconnect; audio is held meanwhile */
    else send_listen_start();
    s_st = XZ_LISTEN;
    hw_haptic(20);
}

/* hands-free 小智: one tap = pause / continue, or interrupt while it talks */
static void auto_tap(void)
{
    if (s_st == XZ_ERROR || s_st == XZ_OFF) { xz_open(s_mode); return; }
    if (s_st < XZ_READY && !s_lost) return;                                 /* still setting up */
    if (s_st == XZ_SPEAK || s_st == XZ_THINK) {
        s_play = false;
        send_json("{\"session_id\":\"%s\",\"type\":\"abort\"%s}", NULL);
        s_paused = false;
        s_relisten = true;
    } else if (s_paused) {
        s_paused = false;
        s_relisten = true;
        s_n_tx = 0; s_n_rx = 0; s_n_fail = 0; s_last[0] = 0;
        xTaskNotifyGive(s_ctl);                                             /* reconnects if the server had closed */
    } else {
        s_paused = true;
        auto_pause();
    }
    hw_haptic(20);
}

static void talk_up(void)
{
    if (!s_want_listen) return;
    s_want_listen = false;
    s_mic_on = false;
    if (s_listening) {
        s_stop_pending = true;                   /* the sender task sends stop after the last packet */
        s_st = XZ_THINK;
    }
    /* not connected yet: the control task sends the held audio + stop once it is */
}

/* ---------------- UI (shared by 小智 and 翻译) ---------------- */
/* 小智's replies carry emoji; show only characters the font has (no boxes) */
static void font_clean(char *s, const lv_font_t *f)
{
    char *w = s;
    for (const char *r = s; *r;) {
        const unsigned char *u = (const unsigned char *)r;
        uint32_t i, cp;
        if (u[0] < 0x80) { cp = u[0]; i = 1; }
        else if ((u[0] & 0xE0) == 0xC0 && u[1]) { cp = (u[0] & 0x1F) << 6 | (u[1] & 0x3F); i = 2; }
        else if ((u[0] & 0xF0) == 0xE0 && u[1] && u[2]) { cp = (u[0] & 0x0F) << 12 | (u[1] & 0x3F) << 6 | (u[2] & 0x3F); i = 3; }
        else if ((u[0] & 0xF8) == 0xF0 && u[1] && u[2] && u[3]) { cp = (u[0] & 0x07) << 18 | (u[1] & 0x3F) << 12 | (u[2] & 0x3F) << 6 | (u[3] & 0x3F); i = 4; }
        else { r++; continue; }                         /* broken byte: drop */
        lv_font_glyph_dsc_t g;
        bool keep = cp == '\n' || (cp >= 0x20 && cp != 0xFE0F && cp != 0x200D && lv_font_get_glyph_dsc(f, &g, cp, 0) && g.box_w);
        if (cp == ' ') keep = true;
        if (keep) { memmove(w, r, i); w += i; }
        r += i;
    }
    *w = 0;
    /* tidy leading punctuation left behind by a removed emoji, e.g. "~你好" */
    for (;;) {
        if (*s == '~' || *s == ' ') memmove(s, s + 1, strlen(s));
        else if (!strncmp(s, "\xEF\xBD\x9E", 3)) memmove(s, s + 3, strlen(s) - 2);      /* fullwidth ～ */
        else break;
    }
}
static lv_obj_t *s_ui_st, *s_ui_user, *s_ui_bot, *s_ui_btn, *s_ui_qr, *s_ui_dbg;
static bool s_qr_forced;                     /* the user tapped the link: show the QR until tapped again */
static lv_timer_t *s_ui_tm;

static void ui_paint(lv_timer_t *t)
{
    xz_save_if_needed();
    if (!s_ui_st) return;
    static const char *ST[] = {"已关闭", "正在打开 WiFi…", "连接小智服务器…", "", "建立对话…", "按住下面说话", "在听…放开就送出", "想一想…", "小智在说话（按住可以打断）", ""};
    char line[120];
    if (s_st == XZ_ACTIVATE) snprintf(line, sizeof(line), "激活码 %s\n扫码打开 xiaozhi.me → 添加设备 → 输入激活码", s_code);
    else if (s_st == XZ_ERROR) snprintf(line, sizeof(line), "%s\n（点按钮重试）", s_err);
    else if (s_auto && s_st == XZ_LISTEN) snprintf(line, sizeof(line), "在听…直接说话就好");
    else if (s_auto && s_st == XZ_READY) snprintf(line, sizeof(line), "%s", s_paused ? "已暂停（点一下继续听）" : "准备听…");
    else if (s_auto && s_st == XZ_SPEAK) snprintf(line, sizeof(line), "小智在说话（点一下打断）");
    else snprintf(line, sizeof(line), "%s", ST[s_st]);
    if (s_auto) {
        const char *bt = s_st == XZ_LISTEN ? "点一下暂停" : s_st == XZ_SPEAK || s_st == XZ_THINK ? "点一下打断"
                       : s_paused ? "点一下继续听" : s_st == XZ_ERROR ? "点一下重试" : "小智";
        lv_label_set_text(lv_obj_get_child(s_ui_btn, 0), bt);
    }
    lv_label_set_text(s_ui_st, line);
    char u[240], b[480];
    taskENTER_CRITICAL(&s_txt_mux);
    memcpy(u, s_user, sizeof(u));
    memcpy(b, s_bot, sizeof(b));
    taskEXIT_CRITICAL(&s_txt_mux);
    /* QR for xiaozhi.me: always while waiting for activation, or when the link was tapped */
    bool qr = s_qr_forced || s_st == XZ_ACTIVATE;
    if (qr) { lv_obj_remove_flag(s_ui_qr, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_ui_bot, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_ui_user, LV_OBJ_FLAG_HIDDEN); }
    else { lv_obj_add_flag(s_ui_qr, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_ui_bot, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_ui_user, LV_OBJ_FLAG_HIDDEN); }
    font_clean(u, &font_cn16);
    font_clean(b, &font_cn20);
    lv_label_set_text(s_ui_user, u[0] ? u : "");
    lv_label_set_text(s_ui_bot, b);
    if (s_ui_dbg) {
        char d[140];
        if (s_n_tx || s_n_rx || s_last[0] || s_close_why[0])
            snprintf(d, sizeof(d), "送出 %d%s · 收到 %d · %s%s%s", s_n_tx, s_n_fail ? "（有失败）" : "", s_n_rx, s_last,
                     s_close_why[0] ? " · " : "", s_close_why);
        if (s_auto && s_mic_on) {                          /* hands-free: show what the mic hears */
            int l = strlen(d);
            snprintf(d + l, sizeof(d) - l, "%s麦克风 %d / 要 %d%s", l ? "\n" : "", s_mic_lvl,
                     s_mic_floor * 5 / 2 > 50 ? s_mic_floor * 5 / 2 : 50, s_vad_speaking ? " · 在听你说" : "");
        }
        else d[0] = 0;
        lv_label_set_text(s_ui_dbg, d);
    }
    bool live = s_st == XZ_LISTEN;
    lv_obj_set_style_bg_color(s_ui_btn, lv_color_hex(live ? 0xF43F5E : s_st >= XZ_READY && s_st <= XZ_SPEAK ? 0x14B8A6 : 0x3A3A3C), 0);
}

static void btn_cb(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (s_auto) { if (c == LV_EVENT_CLICKED) auto_tap(); ui_paint(NULL); return; }
    if (c == LV_EVENT_PRESSED) talk_down();
    else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) talk_up();
    ui_paint(NULL);
}

static void qr_tap(lv_event_t *e) { s_qr_forced = !s_qr_forced; ui_paint(NULL); }

static void ui_close(void)
{
    s_qr_forced = false;
    if (s_ui_tm) { lv_timer_delete(s_ui_tm); s_ui_tm = NULL; }
    s_ui_st = NULL;
    s_ui_dbg = NULL;
    xz_shut();
    xz_save_if_needed();
    power_keep_awake(false);
}

static void build(lv_obj_t *root, const char *title, int mode, uint32_t tint, const char *hint)
{
    ui_header(root, title, tint);
    s_ui_st = ui_label(root, &font_cn16, 0xA1A1AA, "");
    lv_obj_set_width(s_ui_st, 366);
    lv_label_set_long_mode(s_ui_st, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_ui_st, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_ui_st, LV_ALIGN_TOP_MID, 0, 66);
    s_ui_user = ui_label(root, &font_cn16, 0x8E8E93, "");
    lv_obj_set_width(s_ui_user, 366);
    lv_label_set_long_mode(s_ui_user, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_ui_user, 44);
    lv_obj_set_pos(s_ui_user, 22, 116);
    s_ui_bot = ui_label(root, &font_cn20, C_TEXT, "");
    lv_obj_set_width(s_ui_bot, 366);
    lv_label_set_long_mode(s_ui_bot, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_ui_bot, 150);
    lv_obj_set_pos(s_ui_bot, 22, 164);
    s_ui_dbg = ui_label(root, &font_cn16, 0x636366, "");
    lv_obj_set_width(s_ui_dbg, 366);
    lv_obj_set_style_text_align(s_ui_dbg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_ui_dbg, 22, 306);
    s_ui_btn = lv_button_create(root);
    lv_obj_set_size(s_ui_btn, 366, 92);
    lv_obj_set_pos(s_ui_btn, 22, 330);
    lv_obj_set_style_radius(s_ui_btn, 46, 0);
    lv_obj_set_style_shadow_width(s_ui_btn, 0, 0);
    lv_obj_add_event_cb(s_ui_btn, btn_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_ui_btn, btn_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_ui_btn, btn_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(s_ui_btn, btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = ui_label(s_ui_btn, &font_cn20, 0x0B1F1C, "按住说话");
    lv_obj_center(l);
    s_ui_qr = lv_qrcode_create(root);
    lv_qrcode_set_size(s_ui_qr, 168);
    lv_qrcode_set_dark_color(s_ui_qr, lv_color_black());
    lv_qrcode_set_light_color(s_ui_qr, lv_color_white());
    lv_qrcode_update(s_ui_qr, "https://xiaozhi.me", strlen("https://xiaozhi.me"));
    lv_obj_set_style_border_color(s_ui_qr, lv_color_white(), 0);
    lv_obj_set_style_border_width(s_ui_qr, 8, 0);          /* quiet zone so phones read it */
    lv_obj_align(s_ui_qr, LV_ALIGN_TOP_MID, 0, 138);
    lv_obj_add_flag(s_ui_qr, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_ui_qr, qr_tap, LV_EVENT_CLICKED, NULL);
    lv_obj_t *n = ui_label(root, &font_cn16, 0x5EEAD4, hint);
    lv_obj_align(n, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_add_flag(n, LV_OBJ_FLAG_CLICKABLE);              /* tap: show / hide the xiaozhi.me QR */
    lv_obj_set_ext_click_area(n, 16);
    lv_obj_add_event_cb(n, qr_tap, LV_EVENT_CLICKED, NULL);
    ui_paint(NULL);
    s_ui_tm = lv_timer_create(ui_paint, 250, NULL);
    power_keep_awake(true);
    g_app_close = ui_close;
    xz_open(mode);
}

void app_xiaozhi(lv_obj_t *root) { build(root, "小智", 0, 0x14B8A6, "点这里显示 xiaozhi.me 网址二维码"); }
void app_translate(lv_obj_t *root) { build(root, "翻译", 1, 0x14B8A6, "说中文翻成英文，说英文翻成中文"); }
