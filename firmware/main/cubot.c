/* Cubot on the watch: the Cubot desk robot's face and behaviour, controlled by the same phone page
 * (github.com/zhixiang28/cubot) over the same Bluetooth service, plus an English voice assistant
 * ("Hey Cubot", or the PWR button) that can switch the smart light.
 *
 * The eye engine is a port of the page's face preview ("same eye engine as the robot"): a 128x64
 * logical screen, drawn here 3x (384x192) into an LVGL canvas.
 *
 * Built only with CUBOT_BUILD (idf.py -DCUBOT=1); the FishWatch build gets the stubs at the end. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "app.h"
#include "cJSON.h"

#ifdef CUBOT_BUILD
static const char *TAG = "cubot";

/* ---------------- state ---------------- */
typedef enum { ST_ACTIVE, ST_PETTING, ST_REACTING, ST_SLEEPING, ST_WAKING, ST_SETTINGS, ST_ALARM, ST_NOTE, ST_OFF } st_t;
static const char *ST_NAME[] = {"ACTIVE", "PETTING", "REACTING", "SLEEPING", "WAKING", "SETTINGS", "ALARM", "NOTE", "OFF"};
static st_t s_st = ST_ACTIVE;
static int s_em, s_mv;                    /* expression / movement, as on the robot */
static int64_t s_until;                   /* REACTING / WAKING end (ms) */
static int64_t s_last_touch;              /* last interaction (ms) */
static int64_t s_sleep_since;
static char s_note[44];
static char s_say[64];                    /* short line under the face ("Hi, I'm Cubot!") */
static int64_t s_say_until;
static int64_t s_tmr_end, s_tmr_total;    /* timer: end (ms) and length (s) */
static char s_alarm_text[44];
static int64_t s_alarm_started, s_snooze_at;
static int s_last_fired = -1;             /* minute of day an alarm last fired */
static float s_x, s_y, s_z;               /* tilt, g */
static const char *s_dr = "UPRIGHT";
static bool s_ai;                         /* an AI session is running */
static int64_t s_ai_err_since;
static bool s_was_off;
static QueueHandle_t s_cmdq;
static int s_status_tick;

/* ---------------- UI objects ---------------- */
#define LW 128
#define LH 64
#define SC 3
#define PW (LW * SC)
#define PH (LH * SC)
static lv_obj_t *s_scr, *s_canvas, *s_top, *s_big, *s_sub, *s_hint, *s_set, *s_meter;
static lv_timer_t *s_tm;
static uint16_t *s_fb;
static uint16_t C_ON, C_OFF;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static float frand(void) { return (float)esp_random() / (float)UINT32_MAX; }
static float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }

/* ---------------- drawing (logical coordinates, scaled by SC) ---------------- */
static void px_fill(int x0, int y0, int x1, int y1, uint16_t c)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > PW) x1 = PW;
    if (y1 > PH) y1 = PH;
    for (int y = y0; y < y1; y++) {
        uint16_t *row = s_fb + y * PW;
        for (int x = x0; x < x1; x++) row[x] = c;
    }
}
static void fill_rect(float x, float y, float w, float h, uint16_t c)
{
    px_fill(lroundf(x * SC), lroundf(y * SC), lroundf((x + w) * SC), lroundf((y + h) * SC), c);
}
static void rr(float x, float y, float w, float h, float r, uint16_t c)
{
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    int X0 = lroundf(x * SC), Y0 = lroundf(y * SC), X1 = lroundf((x + w) * SC), Y1 = lroundf((y + h) * SC);
    float R = r * SC;
    for (int py = Y0; py < Y1; py++) {
        float cy = py + 0.5f, dy = 0;
        if (cy < Y0 + R) dy = Y0 + R - cy;
        else if (cy > Y1 - R) dy = cy - (Y1 - R);
        float in = 0;
        if (dy > 0) { float t = R * R - dy * dy; in = t > 0 ? R - sqrtf(t) : R; }
        px_fill(lroundf(X0 + in), py, lroundf(X1 - in), py + 1, c);
    }
}
static void circle(float cx, float cy, float r, uint16_t c) { rr(cx - r, cy - r, 2 * r, 2 * r, r, c); }
static void thick_line(float x0, float y0, float x1, float y1, float w, uint16_t c)
{
    float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
    int n = (int)(len * 2) + 1;
    for (int i = 0; i <= n; i++) {
        float t = (float)i / n;
        fill_rect(x0 + dx * t - w / 2, y0 + dy * t - w / 2, w, w, c);
    }
}
/* 5x7 glyphs for the few characters the face draws */
static void glyph(char ch, float x, float y, float px)
{
    static const uint8_t Z[7] = {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, z[7] = {0, 0, 0x1F, 0x02, 0x04, 0x08, 0x1F},
                         EX[7] = {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04};
    const uint8_t *g = ch == 'Z' ? Z : ch == 'z' ? z : EX;
    for (int r = 0; r < 7; r++)
        for (int k = 0; k < 5; k++)
            if (g[r] & (0x10 >> k)) fill_rect(x + k * px, y + r * px, px, px, C_ON);
}

/* ---------------- the eye engine (port of the page's preview) ---------------- */
/*                         w   h   r   lid  slant happy */
static const float SHAPES[13][2][6] = {
    {{30, 34, 9, 0, 0, 0}, {30, 34, 9, 0, 0, 0}},          /* 0 neutral */
    {{32, 32, 10, 0, 0, 1}, {32, 32, 10, 0, 0, 1}},        /* 1 happy */
    {{30, 30, 9, 0, 1, 0}, {30, 30, 9, 0, 1, 0}},          /* 2 sad */
    {{36, 40, 14, 0, 0, 0}, {36, 40, 14, 0, 0, 0}},        /* 3 surprised */
    {{28, 26, 8, 0.15f, 0, 0}, {32, 40, 11, 0, 0, 0}},     /* 4 curious */
    {{30, 34, 9, 0.6f, 0, 0}, {30, 34, 9, 0.6f, 0, 0}},    /* 5 sleepy */
    {{32, 4, 2, 0, 0, 0}, {32, 4, 2, 0, 0, 0}},            /* 6 closed */
    {{34, 38, 12, 0, 0, 0.55f}, {34, 38, 12, 0, 0, 0.55f}},/* 7 excited */
    {{32, 34, 11, 0, 0, 0}, {32, 34, 11, 0, 0, 0}},        /* 8 dizzy */
    {{32, 12, 5, 0, 0.9f, 0}, {32, 12, 5, 0, 0.9f, 0}},    /* 9 ouch */
    {{26, 44, 12, 0, 0, 0}, {26, 44, 12, 0, 0, 0}},        /* 10 stretch */
    {{42, 10, 5, 0, 0, 0}, {42, 10, 5, 0, 0, 0}},          /* 11 squash */
    {{34, 36, 12, 0, 0.55f, 0}, {34, 36, 12, 0, 0.55f, 0}},/* 12 worried */
};
static float s_cur[2][6] = {{32, 4, 2, 0, 0, 0}, {32, 4, 2, 0, 0, 0}};
static int64_t s_last_frame, s_move_start, s_blink_start, s_next_blink, s_look_until, s_next_look;
static int s_last_em = -1, s_last_mv = -1;
static float s_look[2], s_gaze[2];
/* wrist + finger (see read_motion / face_touch) */
static float s_bx, s_by;                 /* baseline: how the wrist is held right now */
static bool s_base_ok, s_base_ok_z;
static int64_t s_away_since, s_walk_until, s_raise_cool;
static float s_zmin;                     /* lowest z in the last second (wrist raise) */
static int64_t s_zmin_at;
static bool s_finger;                    /* a finger is dragging: eyes follow it */
static float s_fx, s_fy;
static float s_zup = 1;                  /* sign of z when the screen faces you: learnt from touches */

static void draw_eye(const float *e, int side, float cx, float cy, float blink)
{
    float w = roundf(e[0]);
    float h = fmaxf(2, roundf(e[1] * (1 - blink)));
    float x0 = roundf(cx - w / 2), y0 = roundf(cy - h / 2);
    rr(x0, y0, w, h, e[2], C_ON);
    if (e[3] > 0.02f) fill_rect(x0 - 1, y0 - 1, w + 2, roundf(h * e[3]) + 1, C_OFF);
    if (fabsf(e[4]) > 0.02f) {                           /* slanted brow: a triangle cut from the top */
        float drop = h * 0.45f * fabsf(e[4]);
        bool left = (side < 0) == (e[4] > 0);
        int top = lroundf((y0 - 1) * SC), bot = lroundf((y0 + drop) * SC);
        float xl = (x0 - 1) * SC, xr = (x0 + w + 1) * SC, W = xr - xl;
        for (int py = top; py < bot; py++) {
            float f = bot > top ? (float)(py - top) / (bot - top) : 1;
            float span = W * (1 - f);
            if (left) px_fill(lroundf(xl), py, lroundf(xl + span), py + 1, C_OFF);
            else px_fill(lroundf(xr - span), py, lroundf(xr), py + 1, C_OFF);
        }
    }
    if (e[5] > 0.02f) {                                  /* happy: round cut from below */
        float cut = roundf(h * 0.6f * e[5]);
        rr(x0 - 2, y0 + h - cut, w + 4, h + 4, (w + 4) / 2, C_OFF);
    }
}
static void star(float x, float y, bool big)
{
    x = roundf(x); y = roundf(y);
    if (big) {
        fill_rect(x - 3, y, 7, 1, C_ON); fill_rect(x, y - 3, 1, 7, C_ON);
        fill_rect(x - 1, y - 1, 1, 1, C_ON); fill_rect(x + 1, y - 1, 1, 1, C_ON);
        fill_rect(x - 1, y + 1, 1, 1, C_ON); fill_rect(x + 1, y + 1, 1, 1, C_ON);
    } else { fill_rect(x - 1, y, 3, 1, C_ON); fill_rect(x, y - 1, 1, 3, C_ON); }
}
static void stars(float t, float sway, bool front)
{
    for (int k = 0; k < 3; k++) {
        float a = t * 0.005f + k * 2.094f;
        bool in_front = sinf(a) >= 0;
        if (in_front == front) star(64 + sway + cosf(a) * 46, 8 + sinf(a) * 5, in_front);
    }
}
static void swirl(float cx, float cy, float rot, int dir)
{
    float px = cx, py = cy;
    for (int i = 1; i <= 32; i++) {
        float a = dir * (rot + i * 0.42f), r = i * 0.4f;
        float nx = cx + cosf(a) * r, ny = cy + sinf(a) * r;
        thick_line(px, py, nx, ny, 2, C_OFF);
        px = nx; py = ny;
    }
}

static void draw_eyes(int64_t now)
{
    int em = s_em, mv = s_mv;
    float dt = fminf(100, (float)(now - s_last_frame));
    s_last_frame = now;
    float k = 1 - powf(0.65f, dt / 25);
    if (em != s_last_em) { s_last_em = em; if (em == 0 || em == 3) s_blink_start = now; }
    if (mv != s_last_mv) { s_last_mv = mv; s_move_start = now; }
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 6; j++) s_cur[i][j] += (SHAPES[em][i][j] - s_cur[i][j]) * k;

    bool idle = s_st == ST_ACTIVE && !s_ai;
    if (idle && (em == 0 || em == 3 || em == 4 || em == 12) && now > s_next_blink) {
        s_blink_start = now;
        s_next_blink = now + (frand() < 0.2f ? 220 : 2500 + (int64_t)(frand() * 3500));
    }
    bool still = fabsf(s_x) < 0.15f && fabsf(s_y) < 0.15f && !s_finger;
    if (idle && em == 0 && still && now > s_walk_until) {
        if (s_look_until && now > s_look_until) { s_look[0] = s_look[1] = 0; s_look_until = 0; s_next_look = now + 2000 + (int64_t)(frand() * 3000); }
        else if (!s_look_until && now > s_next_look) {
            s_look[0] = roundf(frand() * 18 - 9); s_look[1] = roundf(frand() * 8 - 4);
            s_look_until = now + 600 + (int64_t)(frand() * 900);
        }
    } else { s_look[0] = s_look[1] = 0; s_look_until = 0; }

    bool follow = idle || s_st == ST_PETTING;
    float sx = g_set.cb_gx == 0 ? -1 : 1, sy = g_set.cb_gy == 1 ? 1 : -1;
    float tx, ty;
    if (s_finger) { tx = s_fx; ty = s_fy; }               /* she watches your finger */
    else {
        tx = follow ? clampf(sx * s_x * 16, -12, 12) + s_look[0] : 0;
        ty = follow ? clampf(sy * s_y * 10, -7, 7) + s_look[1] : 0;
    }
    s_gaze[0] += (tx - s_gaze[0]) * k;
    s_gaze[1] += (ty - s_gaze[1]) * k;

    float ox = 0, oy = 0, t = (float)(now - s_move_start);
    if (mv == 1) oy = -fabsf(sinf(t * 0.007f)) * 2;
    if (mv == 2) oy = -fabsf(sinf(t * 0.012f)) * 4;
    if (mv == 3) oy = -fabsf(sinf(t * 0.016f)) * 3;
    if (mv == 4) { ox = roundf(frand() * 4 - 2); oy = roundf(frand() * 4 - 2); }
    if (mv == 5) { float calm = fmaxf(0.35f, 1 - t / 2400); ox = 6 * calm * sinf(t * 0.009f); oy = 3 + 2 * calm * sinf(t * 0.018f); }
    if (mv == 6) { ox = roundf(frand() * 2 - 1); oy = roundf(frand() * 2 - 1); }
    if (mv == 7) { ox = 5 * sinf(t * 0.006f); oy = 1 + fabsf(cosf(t * 0.006f)); }

    float blink = 0, b = (float)(now - s_blink_start);
    if (s_blink_start && b < 70) blink = b / 70;
    else if (s_blink_start && b < 150) blink = 1 - (b - 70) / 80;

    float lx = 38 + s_gaze[0] + ox, rx = 90 + s_gaze[0] + ox, ey = 32 + s_gaze[1] + oy;
    if (mv == 5) stars(t, ox, false);
    if (mv == 6) for (int i = 0; i < 4; i++) fill_rect(14 + i * 33, 64 - (((int)(t / 3) + i * 23) % 80), 1, 10, C_ON);
    draw_eye(s_cur[0], -1, lx, ey, blink);
    draw_eye(s_cur[1], 1, rx, ey, blink);
    if (mv == 5 && em == 8 && s_cur[0][1] > 24) { swirl(lx, ey, t * 0.014f, 1); swirl(rx, ey, t * 0.014f, -1); }
    if (mv == 5) stars(t, ox, true);
    if (mv == 7) {
        if (t < 700) glyph('!', 62, 1, 2);
        int c = (int)t % 1600;
        if (c < 1300) {
            float x = roundf(rx + s_cur[1][0] / 2 + 6), y = roundf(ey - 12 + c * 0.018f);
            circle(x, y, 2, C_ON);
            for (int i = 0; i < 5; i++) fill_rect(x - 2 + i * 0.4f, y - i, 4 - i * 0.8f, 1, C_ON);
        }
    }
    if (s_st == ST_SLEEPING) {
        int z = (int)(now / 1200) % 3;
        if (z == 1) glyph('z', 108, 10, 1);
        if (z == 2) glyph('Z', 112, 3, 1);
    }
    if (s_tmr_end) {                                     /* timer bar along the bottom */
        float left = (float)(s_tmr_end - now) / 1000;
        if (left > 0 && s_tmr_total) fill_rect(0, 62, roundf(128 * left / s_tmr_total), 2, C_ON);
    }
}

/* ---------------- behaviour ---------------- */
static void status_changed(void) { s_status_tick = 0; }
static void react(int em, int mv, int ms) { s_st = ST_REACTING; s_em = em; s_mv = mv; s_until = now_ms() + ms; status_changed(); }
static void say(const char *t, int ms) { snprintf(s_say, sizeof(s_say), "%s", t); s_say_until = now_ms() + ms; }
static void buzz(int ms, bool always) { if (always || g_set.cb_vib) hw_haptic(ms); }
static void to_active(void) { s_st = ST_ACTIVE; s_em = 0; s_mv = 0; status_changed(); }
static void touch_alive(void) { s_last_touch = now_ms(); }

static void wake_up(void)
{
    if (power_is_off()) power_wake();
    bsp_display_brightness_set(power_brightness());
    s_st = ST_WAKING; s_em = 5; s_mv = 0; s_until = now_ms() + 900;
    touch_alive();
    status_changed();
}
static void go_sleep(void)
{
    s_st = ST_SLEEPING; s_em = 6; s_mv = 0;
    s_sleep_since = now_ms();
    int b = power_brightness();
    bsp_display_brightness_set(b > 25 ? 25 : b);
    status_changed();
}
static void ring(const char *text)
{
    snprintf(s_alarm_text, sizeof(s_alarm_text), "%s", text && text[0] ? text : "Alarm");
    if (power_is_off()) power_wake();
    bsp_display_brightness_set(power_brightness());
    s_st = ST_ALARM; s_em = 7; s_mv = 3;
    s_alarm_started = now_ms();
    s_snooze_at = 0;
    status_changed();
}
static void stop_alarm(bool snooze)
{
    if (snooze) { s_snooze_at = now_ms() + 5 * 60 * 1000; say("Snoozing 5 min", 2500); }
    to_active();
    touch_alive();
}

static void hello(void)
{
    char t[48];
    if (g_set.cb_lang == 2) snprintf(t, sizeof(t), "你好，我是%s！", g_set.cb_name[0] ? g_set.cb_name : "Cubot");
    else snprintf(t, sizeof(t), "Hi, I'm %s!", g_set.cb_name[0] ? g_set.cb_name : "Cubot");
    say(t, 2500);
    react(1, 2, 1600);
    xz_say(t);                                           /* she says it out loud */
}

/* ---------------- AI ---------------- */
static void set_close(void);
static void ai_start(bool from_wake)
{
    if (s_st == ST_OFF) return;
    if (s_st == ST_SLEEPING || power_is_off()) wake_up();
    set_close();
    if (s_st == ST_ALARM || s_st == ST_NOTE || s_st == ST_SETTINGS) to_active();
    s_ai = true;
    s_ai_err_since = 0;
    xz_session_start(from_wake);
    touch_alive();
}
static void ai_stop(void)
{
    if (!s_ai) return;
    s_ai = false;
    xz_session_end();
    to_active();
}
void cubot_ai_wake(void) { if (!s_ai) ai_start(true); else touch_alive(); }

/* ---------------- settings sheet (BOOT button) ---------------- */
static lv_obj_t *s_set_info, *s_set_wake, *s_set_snd, *s_set_lang;
static void set_paint(void)
{
    if (!s_set) return;
    char t[300];
    int b = hw_battery_percent();
    snprintf(t, sizeof(t), "%s\n\nPhone code  %04u\nVolume  %d\nWiFi  %s\nBattery  %s%d%%\nFirmware  %s",
             g_set.cb_name[0] ? g_set.cb_name : "Cubot", (unsigned)g_set.pair_code, g_set.volume,
             net_wifi_connected() ? g_set.ssid : (net_wifi_count() ? "saved, off until needed" : "not set up"),
             hw_charging() ? "+" : "", b < 0 ? 0 : b, esp_app_get_description()->version);
    lv_label_set_text(s_set_info, t);
    static const char *WK[] = {"Hey Cubot: screen on", "Hey Cubot: off", "Hey Cubot: always"};
    lv_label_set_text(lv_obj_get_child(s_set_wake, 0), WK[g_set.cb_nowake < 3 ? g_set.cb_nowake : 0]);
    lv_obj_set_style_bg_color(s_set_wake, lv_color_hex(g_set.cb_nowake == 1 ? C_CARD : 0x115E59), 0);
    static const char *LN[] = {"Language: Auto (same as you)", "Language: English", "Language: 中文"};
    lv_label_set_text(lv_obj_get_child(s_set_lang, 0), LN[g_set.cb_lang < 3 ? g_set.cb_lang : 0]);
    lv_label_set_text(lv_obj_get_child(s_set_snd, 0), g_set.mute ? "Sound: off" : "Sound: on");
    lv_obj_set_style_bg_color(s_set_snd, lv_color_hex(g_set.mute ? C_CARD : 0x115E59), 0);
}
static void set_lang_cb(lv_event_t *e)
{
    g_set.cb_lang = (g_set.cb_lang + 1) % 3;
    store_save();
    set_paint();
    ui_toast(g_set.cb_lang == 2 ? "下次跟她说话时生效" : "Takes effect the next time you talk to her");
}
static void set_snd_cb(lv_event_t *e)
{
    g_set.mute = !g_set.mute;
    g_set.dnd = 0;
    store_save();
    if (!g_set.mute) sound_play(SND_CLICK);
    set_paint();
}
static void set_vol_cb(lv_event_t *e)
{
    int v = g_set.volume + (int)(intptr_t)lv_event_get_user_data(e);
    g_set.volume = v < 10 ? 10 : v > 100 ? 100 : v;
    sound_set_volume(g_set.volume);
    if (g_set.mute) g_set.mute = 0;
    store_save();
    sound_play(SND_CLICK);
    set_paint();
}
static void set_wake_cb(lv_event_t *e)
{
    g_set.cb_nowake = (g_set.cb_nowake + 1) % 3;        /* screen on -> off -> always */
    if (g_set.cb_nowake == 2) ui_toast("Always listening uses much more battery");
    store_save();
    wake_apply();
    set_paint();
}
static void set_close(void)
{
    if (s_set) { lv_obj_delete(s_set); s_set = NULL; }
    if (s_st == ST_SETTINGS) to_active();
}
static void set_close_cb(lv_event_t *e) { set_close(); }
static void set_open(void)
{
    if (s_set) { set_close(); return; }
    s_st = ST_SETTINGS; status_changed();
    s_set = lv_obj_create(s_scr);
    lv_obj_set_size(s_set, SCR_W, SCR_H);
    lv_obj_set_pos(s_set, 0, 0);
    lv_obj_set_style_bg_color(s_set, lv_color_hex(0x0F1728), 0);
    lv_obj_set_style_border_width(s_set, 0, 0);
    lv_obj_set_style_radius(s_set, 0, 0);
    lv_obj_remove_flag(s_set, LV_OBJ_FLAG_SCROLLABLE);
    s_set_info = ui_label(s_set, &font_cn20, C_TEXT, "");
    lv_obj_set_width(s_set_info, 360);
    lv_label_set_long_mode(s_set_info, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_set_info, LV_ALIGN_TOP_MID, 0, 40);
    s_set_lang = ui_pill_btn(s_set, "", C_CARD, 0x46D6C6, 366, 52);
    lv_obj_set_pos(s_set_lang, 22, 288);
    lv_obj_add_event_cb(s_set_lang, set_lang_cb, LV_EVENT_CLICKED, NULL);
    s_set_snd = ui_pill_btn(s_set, "", C_CARD, C_TEXT, 170, 52);
    lv_obj_set_pos(s_set_snd, 22, 348);
    lv_obj_add_event_cb(s_set_snd, set_snd_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *vm = ui_pill_btn(s_set, "Vol -", C_CARD, C_TEXT, 92, 52);
    lv_obj_set_pos(vm, 200, 348);
    lv_obj_add_event_cb(vm, set_vol_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-10);
    lv_obj_t *vp = ui_pill_btn(s_set, "Vol +", C_CARD, C_TEXT, 92, 52);
    lv_obj_set_pos(vp, 296, 348);
    lv_obj_add_event_cb(vp, set_vol_cb, LV_EVENT_CLICKED, (void *)(intptr_t)10);
    s_set_wake = ui_pill_btn(s_set, "", C_CARD, C_TEXT, 220, 56);
    lv_obj_set_pos(s_set_wake, 22, 410);
    lv_obj_add_event_cb(s_set_wake, set_wake_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *c = ui_pill_btn(s_set, "Close", C_CARD, C_TEXT, 136, 56);
    lv_obj_set_pos(c, 252, 410);
    lv_obj_add_event_cb(c, set_close_cb, LV_EVENT_CLICKED, NULL);
    set_paint();
}

/* ---------------- phone commands (Cubot page) ---------------- */
static void set_time_hmsw(int h, int m, int sec, int wd)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year + 1900 < 2024) {                      /* no date known: pick one with the right weekday */
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = 2025 - 1900; tm.tm_mon = 0; tm.tm_mday = 5 + wd;   /* 2025-01-05 was a Sunday */
    }
    tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = sec; tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    struct timeval tv = { .tv_sec = t };
    settimeofday(&tv, NULL);
    hw_rtc_write(t);
}

static void handle_cmd(char *c)
{
    int a, b, d, e, f;
    ESP_LOGI(TAG, "cmd: %s", c);
    touch_alive();
    if (sscanf(c, "TIME %d %d %d %d", &a, &b, &d, &e) == 4) set_time_hmsw(a, b, d, e);
    else if (sscanf(c, "GAZE %d %d", &a, &b) == 2) { g_set.cb_gx = a; g_set.cb_gy = b; store_save_later(); }
    else if (sscanf(c, "CLOCK %d", &a) == 1) { g_set.cb_clock = a; store_save_later(); }
    else if (sscanf(c, "VIB %d", &a) == 1) { g_set.cb_vib = a; store_save_later(); }
    else if (sscanf(c, "SLEEP %d", &a) == 1) { g_set.cb_sleep = a; store_save_later(); }
    else if (!strncmp(c, "NAME ", 5)) {
        int n = 0;
        for (const char *p = c + 5; *p && n < 8; p++)
            if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')) g_set.cb_name[n++] = *p;
        g_set.cb_name[n] = 0;
        if (!n) strcpy(g_set.cb_name, "Cubot");
        store_save();
        ble_readvertise();
    }
    else if (sscanf(c, "TIMER %d", &a) == 1) {
        if (a > 0) { s_tmr_total = a; s_tmr_end = now_ms() + (int64_t)a * 1000; }
        else { s_tmr_total = 0; s_tmr_end = 0; }
    }
    else if (!strcmp(c, "NOTE")) { if (s_st == ST_NOTE) to_active(); }
    else if (!strncmp(c, "NOTE ", 5)) {
        snprintf(s_note, sizeof(s_note), "%.40s", c + 5);
        if (s_st == ST_SLEEPING || power_is_off()) wake_up();
        s_st = ST_NOTE; s_em = 1; s_mv = 0;
        buzz(60, false);
    }
    else if (!strncmp(c, "ALARM DEL ", 10)) { a = atoi(c + 10); if (a >= 0 && a < 5) { memset(&g_set.cb_alarm[a], 0, sizeof(g_set.cb_alarm[a])); store_save(); ble_cubot_changed(1); } }
    else if (sscanf(c, "ALARM %d %d %d %d %d", &a, &b, &d, &e, &f) == 5 && a >= 0 && a < 5) {
        const char *lab = c;
        for (int sp = 0; *lab && sp < 6; lab++) if (*lab == ' ') sp++;   /* text after the 6th space */
        g_set.cb_alarm[a].used = 1; g_set.cb_alarm[a].h = b; g_set.cb_alarm[a].m = d;
        g_set.cb_alarm[a].d = e; g_set.cb_alarm[a].on = f;
        snprintf(g_set.cb_alarm[a].label, sizeof(g_set.cb_alarm[a].label), "%s", lab);
        store_save();
        ble_cubot_changed(1);
    }
    else if (!strcmp(c, "DO HELLO")) { if (s_st == ST_SLEEPING) wake_up(); hello(); }
    else if (!strcmp(c, "DO HAPPY")) { if (s_st == ST_SLEEPING) wake_up(); react(1, 2, 1200); buzz(30, false); }
    else if (!strcmp(c, "DO DIZZY")) { if (s_st == ST_SLEEPING) wake_up(); react(8, 5, 2700); sound_play(SND_SWISH); }
    else if (!strcmp(c, "DO FIND")) {
        if (power_is_off() || s_st == ST_SLEEPING) wake_up();
        bsp_display_brightness_set(100);
        react(7, 3, 3000); sound_play(SND_FIND); hw_haptic(500);
    }
    else if (!strcmp(c, "DO SLEEP")) go_sleep();
    else if (!strcmp(c, "DO WAKE")) { wake_up(); }
    else if (!strcmp(c, "DO OFF")) { ai_stop(); s_st = ST_OFF; s_em = 6; s_mv = 0; power_sleep(); }
    else if (!strcmp(c, "DO ON")) { s_st = ST_SLEEPING; wake_up(); }
    status_changed();
}

void cubot_cmd_post(const char *cmd)
{
    char buf[96];
    snprintf(buf, sizeof(buf), "%s", cmd);
    if (s_cmdq) xQueueSend(s_cmdq, buf, 0);
}

int cubot_status_json(char *o, int n)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int left = s_tmr_end ? (int)((s_tmr_end - now_ms() + 999) / 1000) : 0;
    if (left < 0) left = 0;
    char note[60] = "";
    for (int i = 0, j = 0; s_note[i] && j < (int)sizeof(note) - 2; i++) if (s_note[i] != '"' && s_note[i] != '\\') note[j++] = s_note[i], note[j] = 0;
    int r = snprintf(o, n, "{\"n\":\"%s\",\"st\":\"%s\",\"em\":%d,\"mv\":%d,\"ts\":%d,\"tm\":\"%02d:%02d:%02d\",\"wd\":%d,"
                     "\"ck\":%d,\"vb\":%d,\"sl\":%d,\"dr\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"imu\":%d,\"tr\":%d,\"tt\":%d,\"gx\":%d,\"gy\":%d,\"nt\":\"%s\"}",
                     g_set.cb_name[0] ? g_set.cb_name : "Cubot", ST_NAME[s_st], s_em, s_mv, net_time_valid() ? 1 : 0,
                     tm.tm_hour, tm.tm_min, tm.tm_sec, tm.tm_wday, g_set.cb_clock, g_set.cb_vib, g_set.cb_sleep, s_dr,
                     s_x, s_y, hw_imu_ok() ? 1 : 0, left, (int)s_tmr_total, g_set.cb_gx, g_set.cb_gy, s_st == ST_NOTE ? note : "");
    return r < n ? r : n - 1;
}

int cubot_alarms_json(char *o, int n)
{
    int r = snprintf(o, n, "[");
    for (int i = 0; i < 5 && r < n - 80; i++) {
        if (i) r += snprintf(o + r, n - r, ",");
        if (!g_set.cb_alarm[i].used) { r += snprintf(o + r, n - r, "null"); continue; }
        char lab[44];
        int j = 0;
        for (const char *p = g_set.cb_alarm[i].label; *p && j < 40; p++) if (*p != '"' && *p != '\\') lab[j++] = *p;
        lab[j] = 0;
        r += snprintf(o + r, n - r, "[%d,%d,%d,%d,\"%s\"]", g_set.cb_alarm[i].h, g_set.cb_alarm[i].m, g_set.cb_alarm[i].d, g_set.cb_alarm[i].on, lab);
    }
    r += snprintf(o + r, n - r, "]");
    return r < n ? r : n - 1;
}

/* ---------------- sensors ---------------- */
/* On a wrist there is no "upright": the watch is held at all sorts of angles. So her eyes follow
 * how the wrist MOVES relative to how it is being held (a slowly adapting baseline), and the
 * gestures are wrist ones: raise it to look at her, turn it away and she naps, walk and she
 * bounces along, shake hard and she gets dizzy. */

static void read_motion(int64_t now)
{
    static float last_g = 1;
    static int jolts;
    static int64_t jolt_win;
    float x, y, z;
    hw_accel(&x, &y, &z);
    if (!s_base_ok) { s_bx = x; s_by = y; s_base_ok = true; }
    s_bx += (x - s_bx) * 0.015f;                         /* ~3 s to settle into a new pose */
    s_by += (y - s_by) * 0.015f;
    s_x += (clampf((x - s_bx) * 2.2f, -1, 1) - s_x) * 0.3f;
    s_y += (clampf((y - s_by) * 2.2f, -1, 1) - s_y) * 0.3f;
    s_z = z;
    if (!s_base_ok_z && fabsf(z) > 0.6f) { s_zup = z > 0 ? 1 : -1; s_base_ok_z = true; }   /* first guess: as found at start */
    z *= s_zup;                                          /* from here on +z = screen facing you */

    /* direction for the phone page (absolute) */
    const char *dr = "UPRIGHT";
    if (z < -0.6f) dr = "UPSIDE DOWN";
    else if (x > 0.55f) dr = "TILT LEFT";
    else if (x < -0.55f) dr = "TILT RIGHT";
    else if (y > 0.55f) dr = "TILT BACK";
    else if (y < -0.55f) dr = "TILT FORWARD";
    if (strcmp(dr, s_dr)) { s_dr = dr; status_changed(); }

    /* wrist raise: the screen comes up to face you */
    if (z < s_zmin || now - s_zmin_at > 1200) { s_zmin = z; s_zmin_at = now; }
    if (z > 0.75f && s_zmin < 0.3f && now > s_raise_cool) {
        s_raise_cool = now + 3000;
        s_zmin = z;
        if (s_st == ST_SLEEPING) wake_up();
        else if (s_st == ST_ACTIVE && !s_ai) { react(3, 0, 700); s_gaze[0] = 0; s_gaze[1] = -6; }   /* looks up at you */
        touch_alive();
    }

    /* screen turned away (arm down, palm up): nap soon, nobody is looking */
    if (z < -0.15f) { if (!s_away_since) s_away_since = now; }
    else s_away_since = 0;
    if (s_away_since && now - s_away_since > 5000 && s_st == ST_ACTIVE && !s_ai && !s_tmr_end) { s_away_since = 0; go_sleep(); }

    /* walking: steps from the step counter */
    uint32_t st = hw_steps();
    if (st > 0) {
        s_walk_until = now + 1500;
        time_t tt = time(NULL); struct tm tm; localtime_r(&tt, &tm);
        if (net_time_valid() && g_set.step_day != tm.tm_yday) { g_set.step_day = tm.tm_yday; g_set.steps = 0; }
        g_set.steps += st;
    }
    static int64_t step_saved;                           /* keep today's count across restarts */
    static uint32_t steps_at_save;
    if (now - step_saved > 15 * 60000 && g_set.steps != steps_at_save) { step_saved = now; steps_at_save = g_set.steps; store_save(); }

    float g = sqrtf(x * x + y * y + z * z);
    if (fabsf(g - last_g) > 1.3f) {                      /* a hard jolt (an arm swing while walking stays below) */
        if (now - jolt_win > 1000) { jolt_win = now; jolts = 0; }
        if (++jolts >= 5) {
            jolts = 0;
            if (s_st == ST_ALARM) stop_alarm(true);
            else if (s_st == ST_SLEEPING) wake_up();
            else if (s_st != ST_OFF && s_st != ST_SETTINGS) { react(8, 5, 2700); sound_play(SND_SWISH); buzz(80, false); }
            touch_alive();
        }
    }
    last_g = g;
}

/* ---------------- touch ---------------- */
static int64_t s_press_at;
static bool s_pressing, s_said_hello;
static void face_touch(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    int64_t now = now_ms();
    touch_alive();
    lv_point_t p = {0};
    lv_indev_t *in = lv_indev_active();
    if (in) lv_indev_get_point(in, &p);
    static lv_point_t p0;
    if (c == LV_EVENT_PRESSED) {
        s_press_at = now; s_pressing = true; s_said_hello = false; p0 = p; s_finger = false;
        if (fabsf(s_z) > 0.4f) { s_zup = s_z > 0 ? 1 : -1; s_base_ok_z = true; }   /* touching = looking at her */
    }
    else if (c == LV_EVENT_PRESSING) {
        if (!s_finger && (abs(p.x - p0.x) > 18 || abs(p.y - p0.y) > 18) && s_st != ST_PETTING) s_finger = true;
        if (s_finger) {                                  /* eye area centre: (205, 206) on screen */
            s_fx = clampf((p.x - 205) / 192.0f * 16, -12, 12);
            s_fy = clampf((p.y - 206) / 140.0f * 9, -7, 7);
        }
    }
    else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) {
        bool tap = s_pressing && now - s_press_at < 450 && !s_finger;
        bool dragged = s_finger;
        s_pressing = false;
        s_finger = false;
        if (dragged) return;
        if (s_st == ST_PETTING) { to_active(); return; }
        if (!tap) return;
        if (s_st == ST_ALARM) stop_alarm(false);
        else if (s_st == ST_NOTE) to_active();
        else if (s_st == ST_SLEEPING || s_st == ST_WAKING) wake_up();
        else if (s_st == ST_OFF) return;
        else { react(1, 2, 1200); sound_play(SND_CLICK); buzz(20, false); }
    }
}

/* ---------------- the loop ---------------- */
static void paint_labels(int64_t now)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    int b = hw_battery_percent();
    char top[48];
    if (net_time_valid()) snprintf(top, sizeof(top), "%02d:%02d   %lu steps%s%s%d%%", tm.tm_hour, tm.tm_min, (unsigned long)g_set.steps,
                                   b >= 0 ? "   " : "", hw_charging() ? "+" : "", b);
    else snprintf(top, sizeof(top), "%s%d%%", hw_charging() ? "+" : "", b);
    if (b < 0) top[strlen(top) - 3] = 0;
    lv_label_set_text(s_top, top);

    /* big text in place of the eyes: note, alarm, clock while sleeping */
    char big[64] = "";
    if (s_st == ST_NOTE) snprintf(big, sizeof(big), "%s", s_note);
    else if (s_st == ST_ALARM) snprintf(big, sizeof(big), "%02d:%02d\n%s", tm.tm_hour, tm.tm_min, s_alarm_text);
    else if (s_st == ST_SLEEPING && g_set.cb_clock && net_time_valid()) snprintf(big, sizeof(big), "%02d:%02d", tm.tm_hour, tm.tm_min);
    if (big[0]) { lv_label_set_text(s_big, big); lv_obj_remove_flag(s_big, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_HIDDEN); }
    else { lv_obj_add_flag(s_big, LV_OBJ_FLAG_HIDDEN); lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_HIDDEN); }
    lv_obj_set_style_text_font(s_big, s_st == ST_SLEEPING ? &font_num : &font_cn26, 0);

    /* subtitle: AI conversation, or a short line */
    char sub[300] = "", hint[80] = "";
    if (s_ai) {
        int st = xz_state();
        char u[200], bo[300];
        xz_texts(u, sizeof(u), bo, sizeof(bo));
        if (st >= 1 && st <= 4) snprintf(sub, sizeof(sub), "%s", st == 3 ? "" : "Connecting…");
        if (st == 3) snprintf(sub, sizeof(sub), "Activation code %s\nAdd this device at xiaozhi.me", xz_code());
        else if (st == 6) snprintf(sub, sizeof(sub), "%s", u[0] ? u : "Listening…");
        else if (st == 7) snprintf(sub, sizeof(sub), "%s", u[0] ? u : "Thinking…");
        else if (st == 8 || (st == 5 && bo[0])) snprintf(sub, sizeof(sub), "%s", bo);
        else if (st == 9) snprintf(sub, sizeof(sub), "%s", xz_error());
        snprintf(hint, sizeof(hint), "PWR: stop");
    } else if (s_say_until > now) snprintf(sub, sizeof(sub), "%s", s_say);
    else if (s_st == ST_ALARM) snprintf(hint, sizeof(hint), "Tap to stop · shake to snooze");
    else if (s_st == ST_ACTIVE && now - s_last_touch < 8000) snprintf(hint, sizeof(hint), g_set.cb_nowake == 1 ? "PWR: talk" : "Say \"Hey Cubot\" or press PWR");
    lv_label_set_text(s_sub, sub);
    lv_label_set_text(s_hint, hint);
    /* mic level while she listens: the bar turns teal when she hears you */
    int lvl = s_ai ? xz_mic_level() : -1;
    if (lvl >= 0 && xz_state() == 6) {
        int need = xz_mic_floor() * 5 / 2;
        if (need < 50) need = 50;
        int v = lvl * 50 / need;                         /* the threshold sits at the middle */
        lv_bar_set_value(s_meter, v > 100 ? 100 : v, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(s_meter, lv_color_hex(xz_hearing() ? 0x46D6C6 : 0x8D9AB2), LV_PART_INDICATOR);
        lv_obj_remove_flag(s_meter, LV_OBJ_FLAG_HIDDEN);
    } else lv_obj_add_flag(s_meter, LV_OBJ_FLAG_HIDDEN);
}

static void tick(lv_timer_t *tm)
{
    int64_t now = now_ms();
    char c[96];
    while (s_cmdq && xQueueReceive(s_cmdq, c, 0) == pdTRUE) handle_cmd(c);
    bool off = power_is_off();
    if (s_was_off && !off && s_st != ST_OFF) { if (s_st == ST_SLEEPING) wake_up(); touch_alive(); }
    if (s_was_off && !off && s_st == ST_OFF) { power_sleep(); off = true; }   /* powered off: only a button turns her on */
    s_was_off = off;
    read_motion(now);

    /* timed states */
    if ((s_st == ST_REACTING || s_st == ST_WAKING) && now > s_until) to_active();
    if (s_st == ST_ACTIVE && !s_ai) {
        int wmv = now < s_walk_until ? 1 : 0;              /* walking with you: a little bounce */
        if (s_em != 0 || s_mv != wmv) { s_em = 0; s_mv = wmv; status_changed(); }
    }
    if (s_pressing && !s_finger && (s_st == ST_ACTIVE || s_st == ST_PETTING) && now - s_press_at > 450) {
        if (s_st != ST_PETTING) { s_st = ST_PETTING; s_em = 1; s_mv = 6; status_changed(); }
        if (((now - s_press_at) / 600) != ((now - s_press_at - 40) / 600)) buzz(12, false);   /* purr */
        if (!s_said_hello && now - s_press_at > 2000) { s_said_hello = true; hello(); s_st = ST_PETTING; s_em = 1; s_mv = 6; }
    }

    /* AI session face */
    if (s_ai) {
        int st = xz_state();
        int em = 0, mv = 0;
        if (st == 6) { em = 4; mv = 0; }
        else if (st == 7) { em = 4; mv = 1; }
        else if (st == 8) { em = 1; mv = 1; }
        else if (st == 9) { em = 2; mv = 0; if (!s_ai_err_since) s_ai_err_since = now; }
        if (s_st == ST_ACTIVE && (s_em != em || s_mv != mv)) { s_em = em; s_mv = mv; status_changed(); }
        if (st == 6 || st == 7 || st == 8) touch_alive();
        if (!xz_session_active() || xz_paused() || (s_ai_err_since && now - s_ai_err_since > 10000)) ai_stop();
    }

    /* alarms and timer */
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    int mod = lt.tm_hour * 60 + lt.tm_min;
    if (net_time_valid() && mod != s_last_fired && s_st != ST_ALARM) {
        for (int i = 0; i < 5; i++) {
            typeof(g_set.cb_alarm[0]) *a = &g_set.cb_alarm[i];
            if (!a->used || !a->on || a->h != lt.tm_hour || a->m != lt.tm_min) continue;
            if (a->d && !(a->d & (1 << lt.tm_wday))) continue;
            s_last_fired = mod;
            if (!a->d) { a->on = 0; store_save_later(); ble_cubot_changed(1); }   /* one-time alarm */
            if (s_ai) ai_stop();
            ring(a->label);
            break;
        }
    }
    if (s_snooze_at && now > s_snooze_at && s_st != ST_ALARM) { s_snooze_at = 0; ring(s_alarm_text); }
    if (s_tmr_end && now >= s_tmr_end) { s_tmr_end = 0; s_tmr_total = 0; ring("Time's up!"); }
    if (s_st == ST_ALARM) {
        int64_t a = now - s_alarm_started;
        if ((a / 1000) != ((a - 40) / 1000)) { hw_haptic(250); if ((a / 1000) % 2 == 0) sound_play(SND_ALERT); }
        if (a > 120000) stop_alarm(false);
    }

    /* sleep: nap after a while, then the screen goes dark */
    if (s_st == ST_ACTIVE && !s_ai && g_set.cb_sleep && now - s_last_touch > (int64_t)g_set.cb_sleep * 1000) go_sleep();
    if (s_st == ST_SLEEPING && !off && now - s_sleep_since > 15000 && !g_set.cb_clock) power_sleep();
    if (s_st == ST_SLEEPING && !off && now - s_sleep_since > 60000) power_sleep();
    /* idle for a while: dim (any touch, wrist raise or event brings full brightness back) */
    static bool dimmed;
    bool want_dim = s_st == ST_ACTIVE && !s_ai && !s_finger && now - s_last_touch > 10000;
    if (want_dim != dimmed && !off && s_st != ST_SLEEPING) {
        dimmed = want_dim;
        int b = power_brightness();
        bsp_display_brightness_set(dimmed ? (b > 30 ? 30 : b) : b);
    }
    if (s_st == ST_SLEEPING) dimmed = false;

    /* draw (slower while sleeping, nothing while dark) */
    static int frame;
    frame++;
    bool busy = s_st == ST_REACTING || s_st == ST_PETTING || s_st == ST_WAKING || s_st == ST_ALARM || s_finger || s_ai || s_mv;
    int every = s_st == ST_SLEEPING ? 5 : busy ? 1 : 2;  /* 25 / 12 / 5 frames a second */
    if (!off && s_fb && frame % every == 0) {
        memset(s_fb, 0, PW * PH * 2);
        if (s_st != ST_OFF) draw_eyes(now);
        uint32_t h = 2166136261u;                        /* only send the frame to the screen if it changed */
        const uint32_t *w = (const uint32_t *)s_fb;
        for (int i = 0; i < PW * PH / 2; i += 7) h = (h ^ w[i]) * 16777619u;
        static uint32_t last_h;
        if (h != last_h) { last_h = h; lv_obj_invalidate(s_canvas); }
        if (frame % 5 == 0) paint_labels(now);
        if (s_set && frame % 25 == 0) set_paint();
    }
    xz_save_if_needed();

    /* phone page: status twice a second while connected (it animates the preview from it) */
    if (++s_status_tick >= 25 || s_status_tick == 1) { if (s_status_tick >= 25) s_status_tick = 0; ble_cubot_changed(0); }
}

bool cubot_button(int button)
{
    touch_alive();
    if (s_st == ST_OFF) { s_st = ST_SLEEPING; wake_up(); hello(); return true; }
    if (power_is_off()) { if (s_st == ST_ALARM) stop_alarm(false); else wake_up(); return true; }   /* dark screen: just wake her */
    if (button == 0) {                                   /* PWR: talk / stop */
        if (s_st == ST_ALARM) { stop_alarm(false); return true; }
        if (s_ai) ai_stop(); else ai_start(false);
        return true;
    }
    if (s_ai) { ai_stop(); return true; }                /* BOOT: stop talking, else settings */
    if (s_st == ST_ALARM) { stop_alarm(true); return true; }
    set_open();
    return true;
}

void cubot_home(void)
{
    if (!s_scr) return;
    set_close();
    if (lv_screen_active() != s_scr) lv_screen_load(s_scr);
}

void cubot_start(void)
{
    if (g_set.cb_init != 0xC5) {
        g_set.cb_init = 0xC5;
        strcpy(g_set.cb_name, "Cubot");
        g_set.cb_sleep = 30; g_set.cb_clock = 0; g_set.cb_vib = 1; g_set.cb_gx = 1; g_set.cb_gy = 0; g_set.cb_nowake = 0;
        memset(g_set.cb_alarm, 0, sizeof(g_set.cb_alarm));
        store_save();
    }
    g_set.dnd = 0;                                       /* FishWatch's do-not-disturb has no switch here */
    if (g_set.wifi_keep) { g_set.wifi_keep = 0; net_wifi_keep(false); store_save(); }   /* WiFi only when needed */
    g_set.aod = 1;                                       /* raise the wrist to wake her (and talk) */
    if (g_set.volume < 30) { g_set.volume = 60; sound_set_volume(g_set.volume); }
    C_ON = lv_color_to_u16(lv_color_hex(0xDDF3FF));
    C_OFF = 0;
    s_cmdq = xQueueCreate(8, 96);
    s_fb = heap_caps_calloc(PW * PH, 2, MALLOC_CAP_SPIRAM);
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_scr, face_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_scr, face_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_scr, face_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_scr, face_touch, LV_EVENT_PRESS_LOST, NULL);
    s_canvas = lv_canvas_create(s_scr);
    if (s_fb) lv_canvas_set_buffer(s_canvas, s_fb, PW, PH, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(s_canvas, LV_ALIGN_TOP_MID, 0, 110);
    lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    s_top = ui_label(s_scr, &font_cn20, 0x8D9AB2, "");
    lv_obj_align(s_top, LV_ALIGN_TOP_MID, 0, 34);
    s_big = ui_label(s_scr, &font_cn26, 0xDDF3FF, "");
    lv_obj_set_width(s_big, 370);
    lv_label_set_long_mode(s_big, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_big, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_big, LV_ALIGN_TOP_MID, 0, 150);
    lv_obj_add_flag(s_big, LV_OBJ_FLAG_HIDDEN);
    s_sub = ui_label(s_scr, &font_cn20, C_TEXT, "");
    lv_obj_set_width(s_sub, 370);
    lv_label_set_long_mode(s_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_sub, 92);
    lv_obj_set_style_text_align(s_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_sub, LV_ALIGN_TOP_MID, 0, 318);
    s_meter = lv_bar_create(s_scr);
    lv_obj_set_size(s_meter, 240, 10);
    lv_obj_align(s_meter, LV_ALIGN_TOP_MID, 0, 306);
    lv_bar_set_range(s_meter, 0, 100);
    lv_obj_set_style_bg_color(s_meter, lv_color_hex(0x1F2D4B), LV_PART_MAIN);
    lv_obj_add_flag(s_meter, LV_OBJ_FLAG_HIDDEN);
    s_hint = ui_label(s_scr, &font_cn16, 0x5A6B85, "");
    lv_obj_align(s_hint, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_screen_load(s_scr);
    power_keep_awake(true);                              /* Cubot decides when to nap and go dark */
    s_last_touch = now_ms();
    s_last_frame = now_ms();
    ble_new_code();
    ble_start();                                         /* always findable, like the robot */
    s_tm = lv_timer_create(tick, 40, NULL);
    ESP_LOGI(TAG, "Cubot '%s' ready", g_set.cb_name);
}

/* ---------------- voice tools (the AI calls these): timer, alarms, steps ----------------
 * Everything is done by talking to her; changes go through the same command queue the phone page
 * uses, so the face, the phone page and the alarms stay in step. */
const char *cubot_tools_json(void)
{
    return
    "{\"name\":\"self.cubot.timer.set\",\"description\":\"Start a countdown timer on the user's watch (Cubot). seconds: length in seconds (e.g. 5 minutes = 300). 0 cancels the running timer. When it ends Cubot rings and shows Time's up.\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"seconds\":{\"type\":\"integer\"}},\"required\":[\"seconds\"]}},"
    "{\"name\":\"self.cubot.timer.get\",\"description\":\"How much time is left on the watch's countdown timer.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
    "{\"name\":\"self.cubot.alarm.set\",\"description\":\"Set an alarm on the user's watch (Cubot), up to 5 alarms. hour 0-23 and minute 0-59 in the user's local time; label: short text shown when it rings (English letters); repeat: once, daily, weekdays or weekends.\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"hour\":{\"type\":\"integer\"},\"minute\":{\"type\":\"integer\"},\"label\":{\"type\":\"string\"},\"repeat\":{\"type\":\"string\",\"enum\":[\"once\",\"daily\",\"weekdays\",\"weekends\"]}},\"required\":[\"hour\",\"minute\"]}},"
    "{\"name\":\"self.cubot.alarm.list\",\"description\":\"List the alarms set on the user's watch.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
    "{\"name\":\"self.cubot.alarm.delete\",\"description\":\"Delete the watch alarm set for hour:minute (local time). Use hour -1 to delete all alarms.\","
    "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"hour\":{\"type\":\"integer\"},\"minute\":{\"type\":\"integer\"}},\"required\":[\"hour\"]}},"
    "{\"name\":\"self.cubot.steps.get\",\"description\":\"How many steps the user has walked today, counted by the watch.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},";
}

static int jint(cJSON *a, const char *k, int def)
{
    cJSON *v = cJSON_GetObjectItem(a, k);
    return cJSON_IsNumber(v) ? v->valueint : def;
}

int cubot_tool(const char *name, cJSON *args, char *out, int n)
{
    char cmd[96];
    if (!strcmp(name, "self.cubot.timer.set")) {
        int sec = jint(args, "seconds", -1);
        if (sec < 0 || sec > 24 * 3600) { snprintf(out, n, "Invalid length"); return -1; }
        snprintf(cmd, sizeof(cmd), "TIMER %d", sec);
        cubot_cmd_post(cmd);
        if (sec) snprintf(out, n, "Timer started: %d min %d s", sec / 60, sec % 60);
        else snprintf(out, n, "Timer cancelled");
        return 0;
    }
    if (!strcmp(name, "self.cubot.timer.get")) {
        int left = s_tmr_end ? (int)((s_tmr_end - now_ms() + 999) / 1000) : 0;
        if (left > 0) snprintf(out, n, "%d min %d s left", left / 60, left % 60);
        else snprintf(out, n, "No timer running");
        return 0;
    }
    if (!strcmp(name, "self.cubot.alarm.set")) {
        int h = jint(args, "hour", -1), m = jint(args, "minute", 0);
        if (h < 0 || h > 23 || m < 0 || m > 59) { snprintf(out, n, "Invalid time"); return -1; }
        const char *rp = cJSON_GetStringValue(cJSON_GetObjectItem(args, "repeat"));
        int d = !rp ? 0 : !strcmp(rp, "daily") ? 127 : !strcmp(rp, "weekdays") ? 62 : !strcmp(rp, "weekends") ? 65 : 0;
        const char *lb = cJSON_GetStringValue(cJSON_GetObjectItem(args, "label"));
        char lab[41];
        int j = 0;
        for (const char *p = lb ? lb : ""; *p && j < 40; p++) if (*p >= 0x20 && *p < 0x7F && *p != '"' && *p != '\\') lab[j++] = *p;
        lab[j] = 0;
        if (!j) strcpy(lab, "Alarm");
        int slot = -1;
        for (int i = 0; i < 5; i++) if (g_set.cb_alarm[i].used && g_set.cb_alarm[i].h == h && g_set.cb_alarm[i].m == m) slot = i;   /* same time: update it */
        for (int i = 0; i < 5 && slot < 0; i++) if (!g_set.cb_alarm[i].used) slot = i;
        if (slot < 0) { snprintf(out, n, "All 5 alarms are in use; delete one first"); return -1; }
        snprintf(cmd, sizeof(cmd), "ALARM %d %d %d %d 1 %s", slot, h, m, d, lab);
        cubot_cmd_post(cmd);
        snprintf(out, n, "Alarm set for %02d:%02d (%s)%s", h, m, rp && d ? rp : "once", net_time_valid() ? "" : ". Note: the watch clock is not set yet");
        return 0;
    }
    if (!strcmp(name, "self.cubot.alarm.list")) {
        int k = snprintf(out, n, "Alarms:");
        int cnt = 0;
        for (int i = 0; i < 5 && k < n - 80; i++) {
            if (!g_set.cb_alarm[i].used) continue;
            int d = g_set.cb_alarm[i].d;
            k += snprintf(out + k, n - k, " %02d:%02d %.20s %s (%s);", g_set.cb_alarm[i].h, g_set.cb_alarm[i].m, g_set.cb_alarm[i].label,
                          d == 0 ? "once" : d == 127 ? "daily" : d == 62 ? "weekdays" : d == 65 ? "weekends" : "some days",
                          g_set.cb_alarm[i].on ? "on" : "off");
            cnt++;
        }
        if (!cnt) snprintf(out, n, "No alarms set");
        return 0;
    }
    if (!strcmp(name, "self.cubot.alarm.delete")) {
        int h = jint(args, "hour", -2), m = jint(args, "minute", -1), del = 0;
        for (int i = 0; i < 5; i++) {
            if (!g_set.cb_alarm[i].used) continue;
            if (h == -1 || (g_set.cb_alarm[i].h == h && (m < 0 || g_set.cb_alarm[i].m == m))) {
                snprintf(cmd, sizeof(cmd), "ALARM DEL %d", i);
                cubot_cmd_post(cmd);
                del++;
            }
        }
        if (del) snprintf(out, n, "Deleted %d alarm(s)", del);
        else snprintf(out, n, "No alarm at that time");
        return 0;
    }
    if (!strcmp(name, "self.cubot.steps.get")) {
        snprintf(out, n, "%lu steps today", (unsigned long)g_set.steps);
        return 0;
    }
    return -2;
}

#else   /* FishWatch build: nothing of Cubot */
const char *cubot_tools_json(void) { return ""; }
int cubot_tool(const char *name, struct cJSON *args, char *out, int n) { return -2; }
void cubot_start(void) {}
bool cubot_button(int button) { return false; }
void cubot_cmd_post(const char *cmd) {}
int cubot_status_json(char *buf, int len) { return snprintf(buf, len, "{}"); }
int cubot_alarms_json(char *buf, int len) { return snprintf(buf, len, "[]"); }
void cubot_ai_wake(void) {}
void cubot_home(void) {}
#endif
