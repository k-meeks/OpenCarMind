/* Hosyond 4.3" (ES3C43P) dashboard: landscape 800x480, touch, LVGL 9 through esp_lvgl_port.
 * Version: 1.0
 * Date: 2026-12-24
 * Author: Kyle Meeks
 * Version history:
 *   1.0  2026-12-24  First version: five touch pages with the car board's data
 *
 * One LVGL screen: status bar, five page containers (one visible), tab bar. Page numbers match display.c, so
 * display_current_page() means the same on both boards. A theme change rebuilds the widgets. */
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_attr.h"
#include "car_link.h"
#include "os_hooks.h"
#include "esp_check.h"
#include "esp_cpu.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "board.h"
#include "display.h"
#include "econ.h"
#include "ml_infer.h"
#include "ml_params.h"
#include "power_state.h"
#include "remote_config.h"
#include "rev_task.h"
#include "sched_mon.h"
#include "sdlog.h"
#include "status.h"
#include "sys_mode.h"
#include "uploader.h"
#include "version.h"

LV_FONT_DECLARE(h43_font_110)
static const char *TAG = "h43";

/* ---------------------------------------------------------------- LVGL heap in PSRAM (CONFIG_LV_USE_CUSTOM_MALLOC) */
void lv_mem_init(void) {}
void lv_mem_deinit(void) {}
lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes) { (void)mem; (void)bytes; return NULL; }
void lv_mem_remove_pool(lv_mem_pool_t pool) { (void)pool; }
void *lv_malloc_core(size_t size) { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
void *lv_realloc_core(void *p, size_t n) { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
void lv_free_core(void *p) { heap_caps_free(p); }
void lv_mem_monitor_core(lv_mem_monitor_t *mon) { (void)mon; }
lv_result_t lv_mem_test_core(void) { return LV_RESULT_OK; }

/* ---------------------------------------------------------------- theme (the car board's palette, display.c) */
typedef struct { uint32_t bg, tile, text, muted, accent, ok, warn, bad, border, est, high; } theme_t;
static const theme_t DARK  = {0x000000, 0x0B0B0B, 0xF2ECE1, 0xB8B8B8, 0x8CC8FF, 0x56F487, 0xFCCA21, 0xE64343, 0x4A4A4A, 0xF2A13A, 0xF08E54};
static const theme_t LIGHT = {0xFFFFFF, 0xFCFCFC, 0x15202D, 0x4A5563, 0x1D4ED8, 0x15803D, 0xB45309, 0xC62828, 0x8C8C8C, 0xB45309, 0xC2410C};
static const theme_t *T = &DARK;

#define F16 &lv_font_montserrat_16
#define F18 &lv_font_montserrat_18
#define F20 &lv_font_montserrat_20
#define F28 &lv_font_montserrat_28
#define F48 &lv_font_montserrat_48
#define DEG "\xC2\xB0"

#define N_PAGES 6
#define P_CAR   5
#define TAB_W   (BOARD_LCD_H_RES / N_PAGES)
#define BAR_H   40
#define TAB_H   56
#define PAGE_H  (BOARD_LCD_V_RES - BAR_H - TAB_H)      /* 384 */

static esp_lcd_panel_handle_t s_panel;
static i2c_master_dev_handle_t s_tp;
static lv_display_t *s_disp;
static lv_timer_t *s_timer;
static volatile int s_page;
static int s_shown = -1;
#if CONFIG_OCM_BENCH
static volatile bool s_demo;
static volatile int s_force_theme;                     /* 0 = as configured, 1 dark, 2 light */
#endif

/* widgets */
static lv_obj_t *w_ble, *w_sd, *w_wifi, *w_state, *w_clock, *w_page[N_PAGES], *w_tab[N_PAGES];
static lv_obj_t *d_speed, *d_speed_u, *d_rpm, *d_rpm_bar, *d_val[4], *d_cap[4];
#define T_ROWS 8
static lv_obj_t *t_left[T_ROWS], *t_right[T_ROWS];
#define E_STD 12
#define E_CUSTOM 8
#define E_EVENTS 5
static lv_obj_t *e_val[E_STD], *e_cap[E_STD], *e_cval[E_CUSTOM], *e_ccap[E_CUSTOM], *e_ev[E_EVENTS];
#define F_CARDS 4
static lv_obj_t *f_head, *f_insight, *f_pos, *f_card[F_CARDS], *f_code[F_CARDS], *f_sev[F_CARDS], *f_desc[F_CARDS], *f_cause[F_CARDS];
static int s_fault_group;
static int64_t s_fault_next_ms;
static uint32_t s_fault_rev;
#define S_TILES 6
#define S_JOBS  3
static lv_obj_t *s_val[S_TILES], *s_job[S_JOBS], *s_jobv[S_JOBS], *s_jobbar[S_JOBS], *s_load;
static lv_obj_t *s_class, *s_prob, *s_est[3], *s_checks, *s_fw;
static lv_obj_t *o_banner, *o_banner_l, *o_popup, *o_popup_l, *o_prompt, *o_prompt_l, *o_arc, *o_arc_l, *o_off, *o_off_t, *o_off_s;

/* ---------------------------------------------------------------- helpers: a set that changes nothing redraws nothing */
static void txt(lv_obj_t *l, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void txt(lv_obj_t *l, const char *fmt, ...)
{
    char b[200];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (strcmp(lv_label_get_text(l), b)) lv_label_set_text(l, b);
}
static void col(lv_obj_t *o, uint32_t c)
{
    if (lv_color_to_u32(lv_obj_get_style_text_color(o, 0)) != lv_color_to_u32(lv_color_hex(c))) lv_obj_set_style_text_color(o, lv_color_hex(c), 0);
}
static void bgcol(lv_obj_t *o, uint32_t c, lv_part_t part)
{
    if (lv_color_to_u32(lv_obj_get_style_bg_color(o, part)) != lv_color_to_u32(lv_color_hex(c))) lv_obj_set_style_bg_color(o, lv_color_hex(c), part);
}
static void show(lv_obj_t *o, bool on)
{
    if (on == !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *label(lv_obj_t *p, const lv_font_t *f, uint32_t c, int x, int y, const char *t)
{
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(c), 0);
    lv_label_set_text(l, t);
    lv_obj_set_pos(l, x, y);
    return l;
}
/* a label in a fixed box: long text ends in dots, never over its neighbour */
static lv_obj_t *boxed(lv_obj_t *p, const lv_font_t *f, uint32_t c, int x, int y, int w, int h, lv_text_align_t al)
{
    lv_obj_t *l = label(p, f, c, x, y, "");
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_size(l, w, h);
    lv_obj_set_style_text_align(l, al, 0);
    return l;
}
static lv_obj_t *box(lv_obj_t *p, int x, int y, int w, int h, uint32_t bg)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return o;
}
static lv_obj_t *card(lv_obj_t *p, int x, int y, int w, int h)
{
    lv_obj_t *o = box(p, x, y, w, h, T->tile);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(T->border), 0);
    lv_obj_set_style_radius(o, 10, 0);
    return o;
}
static lv_obj_t *bar(lv_obj_t *p, int x, int y, int w, int h, int max)
{
    lv_obj_t *b = lv_bar_create(p);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_bar_set_range(b, 0, max);
    lv_obj_set_style_bg_color(b, lv_color_hex(T->border), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(b, lv_color_hex(T->accent), LV_PART_INDICATOR);
    lv_obj_set_style_radius(b, h / 2, LV_PART_MAIN);
    lv_obj_set_style_radius(b, h / 2, LV_PART_INDICATOR);
    return b;
}

/* ---------------------------------------------------------------- pages */
static lv_obj_t *c_car[CAR_MAX], *c_head, *c_text, *c_go, *c_go_l, *c_test, *c_test_l;
static int64_t s_armed;                                /* the test's instructions are up: a second touch starts it */
static void show_page(int p)
{
    s_page = s_shown = p;
    for (int i = 0; i < N_PAGES; i++) {
        show(w_page[i], i == p);
        bgcol(w_tab[i], i == p ? T->accent : T->tile, 0);
        col(lv_obj_get_child(w_tab[i], 0), i == p ? T->bg : T->muted);
    }
}
static void tab_cb(lv_event_t *e)
{
    show_page((int)(intptr_t)lv_event_get_user_data(e));
    if (s_timer) lv_timer_ready(s_timer);
}
/* a touch on the banner does what a BOOT tap does (button_task in app_main.c) */
static void banner_cb(lv_event_t *e)
{
    STATUS_LOCK();
    g_status.alarm_text[0] = 0;
    g_status.alarm_critical = false;
    STATUS_UNLOCK();
}
static void popup_cb(lv_event_t *e) { STATUS_LOCK(); g_status.sys_popup[0] = 0; STATUS_UNLOCK(); }

typedef struct { const char *cap; obd_field_t f; const char *fmt; } item_t;
static const item_t ITEMS[E_STD] = {
    {"Throttle %", F_throttle, "%.0f"}, {"Load %", F_load, "%.0f"}, {"Timing " DEG, F_timing, "%.1f"},
    {"Short trim %", F_stft1, "%.1f"},  {"Long trim %", F_ltft1, "%.1f"}, {"Airflow g/s", F_maf, "%.1f"},
    {"Manifold kPa", F_map, "%.0f"},    {"Intake " DEG, F_iat, "%.0f"},   {"Oil " DEG, F_oil, "%.0f"},
    {"Catalyst " DEG, F_cat_b1s1, "%.0f"}, {"Fuel /h", F_fuel_rate, "%.1f"}, {"Run min", F_run_time, "%.0f"},
};

static void build_drive(lv_obj_t *p)
{
    lv_obj_t *c = card(p, 8, 8, 388, 212);
    label(c, F20, T->muted, 16, 10, "Speed");
    d_speed_u = boxed(c, F20, T->muted, 250, 10, 122, 24, LV_TEXT_ALIGN_RIGHT);
    d_speed = boxed(c, &h43_font_110, T->accent, 0, 66, 386, 84, LV_TEXT_ALIGN_CENTER);
    lv_label_set_long_mode(d_speed, LV_LABEL_LONG_CLIP);
    c = card(p, 404, 8, 388, 212);
    label(c, F20, T->muted, 16, 10, "Engine speed");
    lv_obj_t *u = boxed(c, F20, T->muted, 250, 10, 122, 24, LV_TEXT_ALIGN_RIGHT);
    lv_label_set_text(u, "rpm");
    d_rpm = boxed(c, &h43_font_110, T->text, 0, 66, 386, 84, LV_TEXT_ALIGN_CENTER);
    lv_label_set_long_mode(d_rpm, LV_LABEL_LONG_CLIP);
    d_rpm_bar = bar(c, 16, 176, 354, 16, 7000);
    for (int i = 0; i < 4; i++) {
        c = card(p, 8 + i * 198, 228, 190, 148);
        d_cap[i] = boxed(c, F20, T->muted, 8, 14, 172, 24, LV_TEXT_ALIGN_CENTER);
        d_val[i] = boxed(c, F48, T->text, 4, 62, 180, 54, LV_TEXT_ALIGN_CENTER);
    }
}

static void build_trip(lv_obj_t *p)
{
    static const char *l[T_ROWS] = {"Adapter", "VIN", "Protocol", "Codes", "Pending", "Wi-Fi", "SD card", "Session"};
    static const char *r[T_ROWS] = {"This drive", "Fuel used", "Economy", "Fuel total", "Calibration", "Tank", "Range", "Ambient"};
    for (int k = 0; k < 2; k++) {
        lv_obj_t *c = card(p, k ? 404 : 8, 8, 388, 368);
        label(c, F20, T->accent, 16, 10, k ? "Trip and fuel" : "Car and connection");
        for (int i = 0; i < T_ROWS; i++) {
            int y = 48 + i * 39;
            label(c, F18, T->muted, 16, y, k ? r[i] : l[i]);
            (k ? t_right : t_left)[i] = boxed(c, F18, T->text, 126, y, 246, 22, LV_TEXT_ALIGN_RIGHT);
        }
    }
}

static void build_engine(lv_obj_t *p)
{
    for (int i = 0; i < E_STD; i++) {
        lv_obj_t *c = card(p, 8 + (i % 6) * 132, 8 + (i / 6) * 90, 124, 82);
        e_cap[i] = boxed(c, F16, T->muted, 4, 8, 114, 20, LV_TEXT_ALIGN_CENTER);
        lv_label_set_text(e_cap[i], ITEMS[i].cap);
        e_val[i] = boxed(c, F28, T->text, 4, 38, 114, 34, LV_TEXT_ALIGN_CENTER);
    }
    for (int i = 0; i < E_CUSTOM; i++) {
        lv_obj_t *c = card(p, 8 + i * 99, 188, 91, 60);
        e_ccap[i] = boxed(c, F16, T->muted, 3, 5, 83, 20, LV_TEXT_ALIGN_CENTER);
        e_cval[i] = boxed(c, F18, T->text, 3, 31, 83, 22, LV_TEXT_ALIGN_CENTER);
    }
    lv_obj_t *c = card(p, 8, 256, 784, 120);
    for (int i = 0; i < E_EVENTS; i++) e_ev[i] = boxed(c, F16, T->text, 12, 7 + i * 21, 758, 20, LV_TEXT_ALIGN_LEFT);
}

static void build_faults(lv_obj_t *p)
{
    f_head = label(p, F20, T->accent, 12, 10, "Faults");
    f_insight = boxed(p, F18, T->text, 150, 11, 520, 22, LV_TEXT_ALIGN_LEFT);
    f_pos = boxed(p, F18, T->muted, 680, 11, 108, 22, LV_TEXT_ALIGN_RIGHT);
    for (int i = 0; i < F_CARDS; i++) {
        lv_obj_t *c = f_card[i] = card(p, 8 + (i % 2) * 396, 44 + (i / 2) * 168, 388, 160);
        lv_obj_set_style_border_width(c, 2, 0);
        f_code[i] = label(c, F28, T->text, 14, 8, "");
        f_sev[i] = boxed(c, F18, T->bad, 220, 14, 150, 22, LV_TEXT_ALIGN_RIGHT);
        f_desc[i] = boxed(c, F20, T->text, 14, 48, 356, 50, LV_TEXT_ALIGN_LEFT);
        f_cause[i] = boxed(c, F18, T->muted, 14, 104, 356, 46, LV_TEXT_ALIGN_LEFT);
    }
}

static void build_system(lv_obj_t *p)
{
    static const char *cap[S_TILES] = {"CPU 0 / 1", "MIPS 0 / 1", "RAM free", "PSRAM free", "Chip temp", "Uptime"};
    for (int i = 0; i < S_TILES; i++) {
        lv_obj_t *c = card(p, 8 + i * 132, 8, 124, 76);
        lv_label_set_text(boxed(c, F16, T->muted, 4, 8, 114, 20, LV_TEXT_ALIGN_CENTER), cap[i]);
        s_val[i] = boxed(c, F20, T->text, 4, 38, 114, 26, LV_TEXT_ALIGN_CENTER);
    }
    lv_obj_t *c = card(p, 8, 92, 388, 252);
    label(c, F20, T->accent, 16, 10, "Jobs");
    s_load = boxed(c, F18, T->muted, 130, 11, 242, 22, LV_TEXT_ALIGN_RIGHT);
    for (int i = 0; i < S_JOBS; i++) {
        s_job[i] = boxed(c, F18, T->text, 16, 56 + i * 64, 200, 22, LV_TEXT_ALIGN_LEFT);
        s_jobv[i] = boxed(c, F18, T->text, 220, 56 + i * 64, 152, 22, LV_TEXT_ALIGN_RIGHT);
        s_jobbar[i] = bar(c, 16, 84 + i * 64, 354, 10, 1000);
    }
    c = card(p, 404, 92, 388, 252);
    label(c, F20, T->accent, 16, 10, "On-board AI");
    s_prob = boxed(c, F18, T->muted, 220, 11, 152, 22, LV_TEXT_ALIGN_RIGHT);
    s_class = boxed(c, F28, T->text, 16, 48, 354, 34, LV_TEXT_ALIGN_LEFT);
    static const char *en[3] = {"Brake pressure", "Engine torque", "Fuel rate"};
    for (int i = 0; i < 3; i++) {
        label(c, F18, T->muted, 16, 100 + i * 34, en[i]);
        s_est[i] = boxed(c, F18, T->text, 200, 100 + i * 34, 172, 22, LV_TEXT_ALIGN_RIGHT);
    }
    s_checks = boxed(c, F16, T->muted, 16, 214, 354, 20, LV_TEXT_ALIGN_LEFT);
    s_fw = boxed(p, F16, T->muted, 12, 354, 776, 20, LV_TEXT_ALIGN_LEFT);
}

/* the Car page: pick the car, test an adapter, connect and disconnect (car_link.h) */
static void car_cb(lv_event_t *e) { s_armed = 0; car_link_pick((int)(intptr_t)lv_event_get_user_data(e)); lv_timer_ready(s_timer); }
static void go_cb(lv_event_t *e)
{
    s_armed = 0;
    if (car_link_active()) car_link_stop(); else car_link_start(false);
    lv_timer_ready(s_timer);
}
static void test_cb(lv_event_t *e)
{
    int64_t now = esp_timer_get_time() / 1000;
    if (car_link_active() || car_link_car() < 0) return;
    if (s_armed && now - s_armed > 700) { s_armed = 0; car_link_start(true); }
    else if (!s_armed) s_armed = now;
    lv_timer_ready(s_timer);
}
static lv_obj_t *button(lv_obj_t *p, int x, int y, int w, int h, lv_event_cb_t cb, intptr_t arg, lv_obj_t **l, const lv_font_t *f)
{
    lv_obj_t *b = card(p, x, y, w, h);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_PRESSED, (void *)arg);
    *l = label(b, f, T->text, 0, 0, "");
    lv_obj_center(*l);
    return b;
}
static void build_car(lv_obj_t *p)
{
    lv_obj_t *l;
    int n = car_link_count(), h = n > 3 ? 66 : 112;
    for (int i = 0; i < CAR_MAX; i++) {
        c_car[i] = NULL;
        if (i >= n) continue;
        c_car[i] = button(p, 12, 12 + i * (h + 8), 290, h, car_cb, i, &l, F20);
        lv_label_set_text(l, car_link_name(i));
    }
    c_head = boxed(p, F28, T->text, 322, 14, 466, 34, LV_TEXT_ALIGN_LEFT);
    c_text = boxed(p, F20, T->muted, 322, 60, 466, 196, LV_TEXT_ALIGN_LEFT);
    lv_label_set_long_mode(c_text, LV_LABEL_LONG_WRAP);
    c_test = button(p, 322, 272, 225, 100, test_cb, 0, &c_test_l, F20);
    c_go   = button(p, 563, 272, 225, 100, go_cb, 0, &c_go_l, F28);
}
static void refresh_car(void)
{
    char b[160];
    int64_t now = esp_timer_get_time() / 1000;
    cl_mode_t m = car_link_mode();
    int car = car_link_car(), r = car_link_result();
    bool ok = car_link_passed();
    if (s_armed && (now - s_armed > 30000 || m != CL_OFF)) s_armed = 0;
    for (int i = 0; i < car_link_count(); i++) {
        if (!c_car[i]) continue;
        bgcol(c_car[i], i == car ? T->accent : T->tile, 0);
        col(lv_obj_get_child(c_car[i], 0), i == car ? T->bg : m != CL_OFF ? T->border : T->text);
    }
    car_link_text(b, sizeof b);
    if (car < 0) { txt(c_head, "Pick your car"); txt(c_text, "The board uses that car's own protocol and never searches for one."); }
    else if (s_armed) {
        txt(c_head, "Before the test");
        txt(c_text, "Park, parking brake on.\nEngine OFF, ignition ON.\nNote which dash lights are on.\n\n"
                    "If a new one appears, touch Disconnect and pull the adapter out.");
    } else {
        txt(c_head, "%s", m == CL_TEST ? "Testing, under a minute" : m == CL_ON ? "Connected or connecting" : r > 0 ? "Test passed" :
                          r < 0 ? "Stopped" : "Not connected");
        if (m == CL_OFF && !r) txt(c_text, ok ? "This adapter passed its test on this car." : "Test an adapter on this car first. The test only reads.");
        else txt(c_text, "%s", b);
    }
    col(c_head, s_armed || m == CL_TEST ? T->warn : m == CL_ON || r > 0 ? T->ok : r < 0 ? T->bad : T->text);
    txt(c_test_l, "%s", s_armed ? "Start the test" : "Test adapter");
    show(c_test, car >= 0 && m == CL_OFF);
    bgcol(c_test, s_armed ? T->warn : T->tile, 0);
    col(c_test_l, s_armed ? T->bg : T->text);
    txt(c_go_l, "%s", m == CL_OFF ? "Connect" : "Disconnect");
    show(c_go, m != CL_OFF || (ok && !s_armed));
    bgcol(c_go, m == CL_OFF ? T->ok : T->bad, 0);
    col(c_go_l, T->bg);
}

static lv_obj_t *overlay(int y, int h, uint32_t bg, lv_obj_t **lbl, const lv_font_t *f)
{
    lv_obj_t *o = box(lv_layer_top(), 0, y, BOARD_LCD_H_RES, h, bg);
    *lbl = boxed(o, f, T->bg, 12, (h - lv_font_get_line_height(f)) / 2, BOARD_LCD_H_RES - 24, lv_font_get_line_height(f), LV_TEXT_ALIGN_CENTER);
    show(o, false);
    return o;
}

static void build(void)
{
    static void (*const pages[N_PAGES])(lv_obj_t *) = {build_drive, build_trip, build_engine, build_faults, build_system, build_car};
    static const char *names[N_PAGES] = {"Drive", "Trip", "Engine", "Faults", "System", "Car"};
    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);
    lv_obj_clean(lv_layer_top());
    lv_obj_set_style_bg_color(scr, lv_color_hex(T->bg), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    w_ble   = label(scr, F20, T->muted, 14, 9, LV_SYMBOL_BLUETOOTH);
    w_sd    = label(scr, F20, T->muted, 44, 9, LV_SYMBOL_SD_CARD);
    w_wifi  = label(scr, F20, T->muted, 76, 9, LV_SYMBOL_WIFI);
    w_state = boxed(scr, F18, T->muted, 120, 10, 570, 22, LV_TEXT_ALIGN_LEFT);
    w_clock = boxed(scr, F20, T->text, 700, 9, 86, 24, LV_TEXT_ALIGN_RIGHT);

    for (int i = 0; i < N_PAGES; i++) {
        w_page[i] = box(scr, 0, BAR_H, BOARD_LCD_H_RES, PAGE_H, T->bg);
        pages[i](w_page[i]);
        lv_obj_t *t = w_tab[i] = box(scr, i * TAB_W, BOARD_LCD_V_RES - TAB_H, i == N_PAGES - 1 ? BOARD_LCD_H_RES - i * TAB_W : TAB_W, TAB_H, T->tile);
        lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(t, tab_cb, LV_EVENT_PRESSED, (void *)(intptr_t)i);
        lv_obj_center(label(t, F20, T->muted, 0, 0, names[i]));
    }

    o_popup  = overlay(0, BAR_H, T->warn, &o_popup_l, F20);
    o_banner = overlay(0, 72, T->bad, &o_banner_l, F28);
    o_prompt = overlay(BOARD_LCD_V_RES - TAB_H, TAB_H, T->warn, &o_prompt_l, F20);
    lv_obj_add_flag(o_popup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(o_popup, popup_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(o_banner, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(o_banner, banner_cb, LV_EVENT_CLICKED, NULL);

    o_arc = lv_arc_create(lv_layer_top());                 /* the ring while BOOT is held */
    lv_obj_set_size(o_arc, 200, 200);
    lv_obj_center(o_arc);
    lv_arc_set_rotation(o_arc, 270);
    lv_arc_set_bg_angles(o_arc, 0, 360);
    lv_arc_set_range(o_arc, 0, 100);
    lv_obj_remove_style(o_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(o_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(o_arc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o_arc, lv_color_hex(T->bg), 0);
    lv_obj_set_style_bg_opa(o_arc, LV_OPA_COVER, 0);
    lv_obj_set_style_arc_color(o_arc, lv_color_hex(T->border), LV_PART_MAIN);
    o_arc_l = label(o_arc, F20, T->text, 0, 0, "");
    lv_obj_set_style_text_align(o_arc_l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(o_arc_l);
    show(o_arc, false);

    o_off = box(lv_layer_top(), 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, T->bg);
    o_off_t = boxed(o_off, F48, T->text, 0, 160, 800, 54, LV_TEXT_ALIGN_CENTER);
    o_off_s = boxed(o_off, F28, T->warn, 0, 250, 800, 34, LV_TEXT_ALIGN_CENTER);
    show(o_off, false);
    show_page(s_page);
}

/* ---------------------------------------------------------------- refresh */
static double temp(double c, units_t u) { return u == UNITS_US ? c * 9.0 / 5.0 + 32.0 : c; }
static double gal(units_t u) { return u == UNITS_US ? 3.785411784 : u == UNITS_UK ? 4.54609 : 1.0; }

static void ble_text(const app_status_t *st)
{
    static ble_state_t last = -1;
    static int64_t since;
    int64_t now = esp_timer_get_time() / 1000;
    if (st->ble != last) { last = st->ble; since = now; }
    int s = (int)((now - since) / 1000);
    switch (st->ble) {
    case BLE_ST_SCANNING:    txt(w_state, "Searching for %s  %d s", st->adapter_saved && st->adapter_name[0] ? st->adapter_name : "adapter", s); break;
    case BLE_ST_CONNECTING:  txt(w_state, "Connecting  %d s", s); break;
    case BLE_ST_DISCOVERING: txt(w_state, "Reading adapter services  %d s", s); break;
    case BLE_ST_ELM_INIT:    txt(w_state, "Waiting for the car. Ignition on?  %d s", s); break;
    case BLE_ST_LOGGING:     txt(w_state, "Logging"); break;
    case BLE_ST_LOCKED:      txt(w_state, "Adapter locked: turn off its password in its own app"); break;
    default:                 txt(w_state, "%s", car_link_result() < 0 ? "Stopped. See the Car page" : "Not connected. Use the Car page"); break;
    }
    const obd_values_t *o = &st->obd;
    if (st->ble == BLE_ST_LOGGING && o->status_valid && (o->mil_on || o->dtc_count)) {
        txt(w_state, LV_SYMBOL_WARNING "  Check engine %s, %u code%s", o->mil_on ? "on" : "off", o->dtc_count, o->dtc_count == 1 ? "" : "s");
        col(w_state, T->bad);
    } else if (!st->sd_mounted && now > 8000) {              /* the card mounts a few seconds after the screen is up */
        txt(w_state, LV_SYMBOL_WARNING "  SD card: %s", st->sd_error[0] ? st->sd_error : "not mounted");
        col(w_state, T->warn);
    } else col(w_state, st->ble == BLE_ST_LOGGING ? T->ok : T->muted);
}

static void refresh_drive(const app_status_t *st, units_t un, bool live)
{
    const obd_values_t *o = &st->obd;
    txt(d_speed_u, un == UNITS_METRIC ? "km/h" : "mph");
    if (live && OBD_HAS(o, F_speed)) txt(d_speed, "%d", (int)(econ_dist_to_unit(o->f[F_speed], un) + 0.5)); else txt(d_speed, "--");
    int rpm = live && OBD_HAS(o, F_rpm) ? (int)o->f[F_rpm] : -1;
    if (rpm >= 0) txt(d_rpm, "%d", rpm); else txt(d_rpm, "--");
    lv_bar_set_value(d_rpm_bar, rpm > 0 ? rpm : 0, LV_ANIM_OFF);
    bgcol(d_rpm_bar, rpm > 5500 ? T->bad : rpm > 4000 ? T->warn : T->accent, LV_PART_INDICATOR);

    txt(d_cap[0], "Coolant %s", un == UNITS_US ? DEG "F" : DEG "C");
    txt(d_cap[1], "Battery V");
    txt(d_cap[2], un == UNITS_METRIC ? "km/L" : un == UNITS_UK ? "mpg (UK)" : "mpg");
    txt(d_cap[3], "Fuel %%");
    uint32_t c0 = T->text, c1 = T->text, c2 = T->text;
    if (live && OBD_HAS(o, F_coolant)) {
        float c = o->f[F_coolant];
        txt(d_val[0], "%.0f", temp(c, un));
        c0 = c > 105 ? T->bad : c < 60 ? T->accent : T->text;
    } else txt(d_val[0], "--");
    if (live && o->adapter_v_valid) { txt(d_val[1], "%.1f", (double)o->adapter_voltage_v); if (o->adapter_voltage_v < 12.0f) c1 = T->warn; }
    else if (live && OBD_HAS(o, F_modv)) txt(d_val[1], "%.1f", (double)o->f[F_modv]);
    else txt(d_val[1], "--");
    float kpl = o->econ_trip_kpl >= 0 ? o->econ_trip_kpl : o->econ_inst_kpl;
    if (live && kpl >= 0) { txt(d_val[2], "%.1f", (double)econ_to_unit(kpl, un)); if (econ_src_is_estimate((fuel_src_t)o->fuel_src)) c2 = T->est; }
    else txt(d_val[2], "--");
    if (live && OBD_HAS(o, F_fuel_level)) txt(d_val[3], "%.0f", (double)o->f[F_fuel_level]); else txt(d_val[3], "--");
    col(d_val[0], c0); col(d_val[1], c1); col(d_val[2], c2);
}

static void econ_line(lv_obj_t *l, double litres, double km, units_t un)
{
    if (litres < 0.02 || km < 0.5) txt(l, "--");
    else if (un == UNITS_METRIC) txt(l, "%.1f L/100 km", 100.0 * litres / km);
    else txt(l, "%.1f mpg", (double)econ_to_unit((float)(km / litres), un));
}

static void refresh_trip(const app_status_t *st, units_t un, bool live)
{
    static const char *wifi[] = {"off", "scanning", "connecting", "connected", "idle"};
    const obd_values_t *o = &st->obd;
    const char *vol = un == UNITS_METRIC ? "L" : "gal", *dist = un == UNITS_METRIC ? "km" : "mi";
    double g = gal(un);
    if (st->adapter_name[0]) txt(t_left[0], "%s  %d dBm", st->adapter_name, st->adapter_rssi); else txt(t_left[0], "--");
    txt(t_left[1], "%s", o->vin[0] ? o->vin : "--");
    txt(t_left[2], "%s", o->protocol[0] ? o->protocol : "--");
    txt(t_left[3], "%s", o->dtcs[0] ? o->dtcs : "none");
    txt(t_left[4], "%s", o->pending_dtcs[0] ? o->pending_dtcs : "none");
    txt(t_left[5], "%s", wifi[st->wifi]);
    txt(t_left[6], "%s", st->sd_mounted ? "ready" : st->sd_error[0] ? st->sd_error : "not mounted");
    txt(t_left[7], "%lu, %lu rows", (unsigned long)st->session_id, (unsigned long)st->rows_written);
    rev_status_t r;
    rev_get_status(&r);
    txt(t_right[0], "%.1f %s", econ_dist_to_unit((float)o->trip_km, un), dist);
    txt(t_right[1], "%.2f %s", o->trip_fuel_l / g, vol);
    econ_line(t_right[2], o->trip_fuel_l, o->trip_km, un);
    txt(t_right[3], "%.1f %s", r.life_l / g, vol);
    txt(t_right[4], "x%.2f", (double)r.cal);
    if (r.tank.ready && r.tank.left_raw_l >= 0) {
        txt(t_right[5], "%.1f %s left", r.tank.left_raw_l * r.cal / g, vol);
        if (r.tank.range_km >= 0) txt(t_right[6], "%.0f %s", econ_dist_to_unit(r.tank.range_km, un), dist); else txt(t_right[6], "--");
    } else {
        txt(t_right[5], "learning, %.1f of %.0f %s", r.tank.band_l * r.cal / g, REV_TANK_READY_L / g, vol);
        txt(t_right[6], "--");
    }
    if (live && OBD_HAS(o, F_ambient)) txt(t_right[7], "%.0f %s", temp(o->f[F_ambient], un), un == UNITS_US ? DEG "F" : DEG "C"); else txt(t_right[7], "--");
}

static void refresh_engine(const app_status_t *st, units_t un, bool live)
{
    const obd_values_t *o = &st->obd;
    for (int i = 0; i < E_STD; i++) {
        obd_field_t f = ITEMS[i].f;
        bool have = live && OBD_HAS(o, f), est = false;
        double v = have ? o->f[f] : 0;
        if (f == F_iat || f == F_oil || f == F_cat_b1s1) v = temp(v, un);
        else if (f == F_run_time) v /= 60;
        else if (f == F_fuel_rate) {
            if (!have && live && o->fuel_lph_calc >= 0) { have = true; v = o->fuel_lph_calc; est = econ_src_is_estimate((fuel_src_t)o->fuel_src); }
            v /= gal(un);
            txt(e_cap[i], un == UNITS_METRIC ? "Fuel L/h" : "Fuel gal/h");
        }
        if (have) { char b[16]; snprintf(b, sizeof b, ITEMS[i].fmt, v); txt(e_val[i], "%s", b); } else txt(e_val[i], "--");
        col(e_val[i], est ? T->est : T->text);
    }
    for (int i = 0; i < E_CUSTOM; i++) {
        show(lv_obj_get_parent(e_cval[i]), i < o->custom_count);
        if (i >= o->custom_count) continue;
        txt(e_ccap[i], "%s", o->custom_name[i]);
        if (live && (o->custom_valid & (1 << i))) txt(e_cval[i], "%.4g%s", (double)o->custom[i], o->custom_unit[i]); else txt(e_cval[i], "--");
    }
    bool saved = false;
    for (int i = 0; i < E_EVENTS; i++) {
        if (i >= st->event_count) { txt(e_ev[i], "%s", i ? "" : "No events yet"); col(e_ev[i], T->muted); continue; }
        const sys_event_t *e = &st->events[(st->event_head + EVENT_MAX - 1 - i) % EVENT_MAX];
        unsigned long m = (unsigned long)(e->uptime_ms / 60000), s = (unsigned long)(e->uptime_ms / 1000 % 60);
        if (!strcmp(e->text, "Safe to turn off")) {         /* the newest one shows the state now, as on the car board */
            if (saved) { txt(e_ev[i], "%lu:%02lu  Saved", m, s); col(e_ev[i], T->muted); continue; }
            saved = true;
            power_state_t ps = power_state(sdlog_ok(), sdlog_saved(), sdlog_ms_since_write(), sys_mode_get() == MODE_DRIVE, uploader_busy());
            txt(e_ev[i], "%lu:%02lu  %s", m, s, power_state_text(ps));
            col(e_ev[i], ps == POWER_SAFE ? T->ok : T->bad);
            continue;
        }
        txt(e_ev[i], "%lu:%02lu  %s", m, s, e->text);
        col(e_ev[i], e->level == EV_ERROR ? T->bad : e->level == EV_WARN ? T->warn : T->text);
    }
}

static void refresh_faults(const app_status_t *st)
{
    const fault_report_t *r = &st->faults;
    int64_t now = esp_timer_get_time() / 1000;
    if (st->fault_rev != s_fault_rev) { s_fault_rev = st->fault_rev; s_fault_group = 0; s_fault_next_ms = now + 8000; }
    int groups = (r->n + F_CARDS - 1) / F_CARDS;
    if (groups > 0 && now >= s_fault_next_ms) { s_fault_group = (s_fault_group + 1) % groups; s_fault_next_ms = now + 8000; }
    if (groups == 0 || s_fault_group >= groups) s_fault_group = 0;
    int first = s_fault_group * F_CARDS, last = first + F_CARDS < r->n ? first + F_CARDS : r->n;
    col(f_head, r->mil_on ? T->bad : T->accent);
    txt(f_insight, "%s", r->insight[0] ? r->insight : "Waiting for the first code check");
    if (r->n) txt(f_pos, "%d-%d of %d", first + 1, last, r->n); else txt(f_pos, "%s", "");
    for (int i = 0; i < F_CARDS; i++) {
        show(f_card[i], first + i < r->n);
        if (first + i >= r->n) continue;
        const fault_t *f = &r->faults[first + i];
        uint32_t c = f->severity >= SEV_CRITICAL ? T->bad : f->severity == SEV_HIGH ? T->high : f->severity == SEV_MEDIUM ? T->warn : T->muted;
        lv_obj_set_style_border_color(f_card[i], lv_color_hex(c), 0);
        txt(f_code[i], "%s%s", f->code, f->is_new ? "  new" : "");
        txt(f_sev[i], "%s", fault_severity_name(f->severity));
        col(f_sev[i], c);
        txt(f_desc[i], "%s", f->desc);
        if (f->group >= 0) txt(f_cause[i], "%s: %s", r->groups[f->group].title, r->groups[f->group].cause); else txt(f_cause[i], "%s", f->cause ? f->cause : "");
    }
}

static void refresh_system(const app_status_t *st, units_t un)
{
    txt(s_val[0], "%d / %d %%", st->cpu_pct[0], st->cpu_pct[1]);
    txt(s_val[1], "%.0f / %.0f", (double)st->pmu_mips[0], (double)st->pmu_mips[1]);
    txt(s_val[2], "%u KB", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    txt(s_val[3], "%.1f MB", st->psram_free_kb / 1024.0);
    if (isfinite(st->chip_temp_c)) txt(s_val[4], "%.0f %s", temp(st->chip_temp_c, un), un == UNITS_US ? DEG "F" : DEG "C"); else txt(s_val[4], "--");
    txt(s_val[5], "%lu min", (unsigned long)(esp_timer_get_time() / 60000000));

    sched_system_t sys;
    sched_get_system(&sys);
    txt(s_load, "Load  %.0f / %.0f %%", (double)sys.util[0] * 100, (double)sys.util[1] * 100);
    col(s_load, sys.schedulable ? T->muted : T->bad);
    sched_stats_t js[S_JOBS];
    int n = sched_get_stats(js, S_JOBS);
    for (int i = 0; i < S_JOBS; i++) {
        show(s_job[i], i < n); show(s_jobv[i], i < n); show(s_jobbar[i], i < n);
        if (i >= n) continue;
        const sched_stats_t *j = &js[i];
        txt(s_job[i], "%s", !strcmp(j->name, "obd_poll") ? "Car data" : !strcmp(j->name, "ml") ? "AI model" : !strcmp(j->name, "rev") ? "Learning" : j->name);
        if (!j->expected) txt(s_jobv[i], "idle");
        else if (j->stalls) txt(s_jobv[i], "%lu stuck", (unsigned long)j->stalls);
        else if (j->misses) txt(s_jobv[i], "%lu late", (unsigned long)j->misses);
        else if (!j->runs) txt(s_jobv[i], "not yet");
        else txt(s_jobv[i], "%.1f ms", j->last_us / 1000.0);
        bool trouble = j->expected && (j->misses || j->stalls);
        col(s_jobv[i], trouble ? T->warn : j->expected ? T->text : T->muted);
        uint64_t fill = j->runs && j->deadline_ms ? (uint64_t)j->last_us / j->deadline_ms : 0;     /* per mille of the deadline */
        lv_bar_set_value(s_jobbar[i], fill > 1000 ? 1000 : (int)fill, LV_ANIM_OFF);
        bgcol(s_jobbar[i], fill > 1000 ? T->bad : fill > 700 ? T->warn : T->ok, LV_PART_INDICATOR);
    }

    ml_stats_t m;
    ml_get_stats(&m);
    bool have = m.ready && m.windows > 0 && m.last_class >= 0 && m.last_class < ML_N_CLASSES;
    bool fresh = have && esp_timer_get_time() / 1000 - m.last_at_ms < 3000;
    if (!m.ready) txt(s_class, "%s", sys.safe_mode ? "Safe mode" : "Model off");
    else if (!have) txt(s_class, "No drive yet");
    else txt(s_class, "%c%s", toupper((unsigned char)ML_CLASSES[m.last_class][0]), ML_CLASSES[m.last_class] + 1);
    col(s_class, fresh ? T->text : T->muted);
    if (have) txt(s_prob, "%.0f %% sure", (double)m.last_prob * 100); else txt(s_prob, "%s", "");
    const char *fu = un == UNITS_METRIC ? "L/h" : "gal/h";
    if (!have) for (int i = 0; i < 3; i++) txt(s_est[i], "--");
    else {
        if (m.last_class == 0) txt(s_est[0], "holding"); else txt(s_est[0], "%.1f bar", (double)m.last_est[0]);
        if (m.model != ML_MODEL_REV) txt(s_est[1], "%.0f Nm", (double)m.last_est[1]);
        else if (!isfinite(st->obd.torque_nm)) txt(s_est[1], "--");
        else if (m.last_class == 0) txt(s_est[1], "idle");
        else txt(s_est[1], "%.0f Nm", (double)st->obd.torque_nm);
        bool learned = m.model == ML_MODEL_REV && m.learned_ok && m.learned_lph >= 0;
        txt(s_est[2], "%.1f %s", (double)(learned ? m.learned_lph : m.last_est[2]) / gal(un), fu);
    }
    for (int i = 0; i < 3; i++) col(s_est[i], fresh ? T->est : T->muted);
    txt(s_checks, "%lu checks, %lu skipped", (unsigned long)m.windows, (unsigned long)(m.dropped + m.failed));
    txt(s_fw, "%s   BOOT button: tap = next page, 2 s = power off, 8 s = forget adapter", CARMIND_FW_STRING);
}

#if CONFIG_OCM_BENCH
/* invented values for layout checks: this screen's copy only, never logged */
static void demo_fill(app_status_t *st)
{
    obd_values_t *o = &st->obd;
    static const struct { obd_field_t f; float v; } d[] = {
        {F_speed, 104}, {F_rpm, 2480}, {F_coolant, 91}, {F_fuel_level, 63}, {F_throttle, 24}, {F_load, 47}, {F_timing, 21.5f},
        {F_stft1, -2.3f}, {F_ltft1, 4.7f}, {F_maf, 18.4f}, {F_map, 54}, {F_iat, 31}, {F_oil, 98}, {F_cat_b1s1, 642}, {F_run_time, 2520}, {F_ambient, 17}};
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) { o->f[d[i].f] = d[i].v; OBD_SET(o, d[i].f); }
    st->ble = BLE_ST_LOGGING;
    snprintf(st->adapter_name, sizeof st->adapter_name, "DEMO");
    snprintf(o->vin, sizeof o->vin, "DEMO0000000000000");
    snprintf(o->protocol, sizeof o->protocol, "A6");
    snprintf(o->dtcs, sizeof o->dtcs, "P0301 P0171 P0420");
    o->adapter_v_valid = true; o->adapter_voltage_v = 14.1f;
    o->econ_trip_kpl = 12.4f; o->fuel_lph_calc = 7.9f; o->fuel_src = FUEL_MAF; o->trip_km = 42.5; o->trip_fuel_l = 3.43f;
    o->custom_count = 2; o->custom_valid = 1; o->custom[0] = 33.5f;
    snprintf(o->custom_name[0], 16, "Tire FL"); snprintf(o->custom_unit[0], 8, "psi"); snprintf(o->custom_name[1], 16, "Tire FR");
    static fault_report_t r;                               /* analysed once: the engine keeps its own "seen" list */
    if (!r.n) { fault_engine_analyse(o->dtcs, "P0455", "", true, &r); fault_engine_reset(); }
    st->faults = r;
}
#endif

static const theme_t *want_theme(const app_status_t *st)
{
    const remote_config_t *rc = remote_config_get();
#if CONFIG_OCM_BENCH
    if (s_force_theme) return s_force_theme == 2 ? &LIGHT : &DARK;
#endif
    if (rc->theme_mode) return rc->theme_mode == 2 ? &LIGHT : &DARK;
    if (!st->time_synced && !st->clock_estimated) return &DARK;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int h = tm.tm_hour, a = rc->day_start_hour, b = rc->day_end_hour;
    return (a < b ? h >= a && h < b : h >= a || h < b) ? &LIGHT : &DARK;
}

static void refresh_cb(lv_timer_t *t)
{
    EXT_RAM_BSS_ATTR static app_status_t st;
    status_get(&st);
#if CONFIG_OCM_BENCH
    if (s_demo) demo_fill(&st);
#endif
    const theme_t *w = want_theme(&st);
    static int cars;                                       /* the car list is read after the screen is up */
    if (w != T || cars != car_link_count()) { T = w; cars = car_link_count(); build(); }
    if (s_shown != s_page) show_page(s_page);
    units_t un = (units_t)st.units;
    bool live = st.ble == BLE_ST_LOGGING;

    col(w_ble, live ? T->ok : st.ble == BLE_ST_LOCKED ? T->bad : st.ble >= BLE_ST_CONNECTING ? T->warn : T->muted);
    col(w_sd, st.sd_mounted ? T->ok : T->bad);
    col(w_wifi, st.wifi == WIFI_ST_CONNECTED ? T->ok : st.wifi == WIFI_ST_CONNECTING ? T->warn : T->muted);
    ble_text(&st);
    if (st.time_synced || st.clock_estimated) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        txt(w_clock, "%02d:%02d", tm.tm_hour, tm.tm_min);
    } else txt(w_clock, "--:--");
    col(w_clock, st.time_synced ? T->text : T->warn);

    static uint8_t bl;
    if (remote_config_get()->backlight_pct != bl) { bl = remote_config_get()->backlight_pct; display_set_backlight(bl); }

    switch (s_page) {
    case 0: refresh_drive(&st, un, live); break;
    case 1: refresh_trip(&st, un, live); break;
    case 2: refresh_engine(&st, un, live); break;
    case 3: refresh_faults(&st); break;
    case P_CAR: refresh_car(); break;
    default: refresh_system(&st, un); break;
    }

    int64_t now = esp_timer_get_time() / 1000;
    bool alarm = st.alarm_text[0] && now < st.alarm_until_ms;
    if (alarm) txt(o_banner_l, "%s%s", st.alarm_text, st.alarm_critical ? "  (touch = OK)" : "");
    show(o_banner, alarm);
    bool pop = !alarm && st.sys_popup[0] && now < st.sys_popup_until_ms;
    if (pop) { txt(o_popup_l, "%s", st.sys_popup); bgcol(o_popup, st.sys_popup_error ? T->bad : T->warn, 0); }
    show(o_popup, pop);
    bool ask = st.prompt_text[0] && now < st.prompt_until_ms;
    if (ask) {                                             /* "tap" in these texts means the BOOT button */
        char b[80];
        snprintf(b, sizeof b, "%s", st.prompt_text);
        for (char *c = b; *c; c++) if (*c == '\n') *c = ' ';
        txt(o_prompt_l, "BOOT button:  %s", b);
    }
    show(o_prompt, ask);
    if (st.hold_pct) {
        lv_arc_set_value(o_arc, st.hold_pct);
        lv_obj_set_style_arc_color(o_arc, lv_color_hex(st.hold_stage ? T->bad : T->accent), LV_PART_INDICATOR);
        txt(o_arc_l, "%s", st.hold_stage == 2 ? "Release:\nforget\nadapter" : st.hold_stage == 1 ? "Release:\npower off" : "Hold...");
    }
    show(o_arc, st.hold_pct && !st.shutdown_stage);
    if (st.shutdown_stage) {
        bool saving = st.shutdown_stage == 1;
        txt(o_off_t, "%s", saving ? "Turning off" : "Off");
        txt(o_off_s, "%s", saving ? "Saving the drive. Don't unplug yet." : "Safe to unplug. Press BOOT to start.");
        col(o_off_s, saving ? T->warn : T->ok);
    }
    show(o_off, st.shutdown_stage);
}

/* ---------------------------------------------------------------- GT911 touch */
static void touch_read(lv_indev_t *in, lv_indev_data_t *d)
{
    static lv_point_t last;
    static bool down;
    static const uint8_t reg[2] = {0x81, 0x4E}, clr[3] = {0x81, 0x4E, 0};
    uint8_t b[6];
    if (i2c_master_transmit_receive(s_tp, reg, 2, b, sizeof b, 10) != ESP_OK) down = false;
    else if (b[0] & 0x80) {                                /* a new sample; without one the last state holds */
        i2c_master_transmit(s_tp, clr, 3, 10);
        down = (b[0] & 0x0F) != 0;
        if (down) { last.x = b[2] | b[3] << 8; last.y = b[4] | b[5] << 8; }
    }
    d->point = last;
    d->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static esp_err_t touch_init(void)
{
    gpio_config_t r = { .pin_bit_mask = 1ULL << BOARD_TOUCH_RST, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&r);
    gpio_set_level(BOARD_TOUCH_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BOARD_TOUCH_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    i2c_master_bus_config_t bc = { .i2c_port = BOARD_I2C_PORT, .sda_io_num = BOARD_I2C_SDA, .scl_io_num = BOARD_I2C_SCL,
                                   .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7, .flags.enable_internal_pullup = 1 };
    i2c_master_bus_handle_t bus;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bc, &bus), TAG, "i2c");
    ESP_RETURN_ON_ERROR(i2c_master_probe(bus, BOARD_TOUCH_ADDR, 50), TAG, "no GT911 at 0x%02x", BOARD_TOUCH_ADDR);
    i2c_device_config_t dc = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = BOARD_TOUCH_ADDR, .scl_speed_hz = 400000 };
    return i2c_master_bus_add_device(bus, &dc, &s_tp);
}

/* ---------------------------------------------------------------- bench keys on UART0 */
#if CONFIG_OCM_BENCH
/* Refill timing, one level below the frame counter further down. The panel sends one 20-line bounce buffer while the
   driver's DMA interrupt refills the other from PSRAM, so a refill must end within one buffer time of its DMA event, or old
   lines go out as a thin wrong strip. One buffer is 1025 us and a frame is exactly 25 of them, and the pixel clock and
   esp_timer share one crystal: on-time interrupts all have the same phase modulo 1025 us. The phases go out as a histogram of
   start and end times (25 us bins); the edge of the main peak is "on time". */
#include "esp_private/gdma.h"
#define BB_US 1025                                     /* 820 x 20 clocks at 16 MHz */
#define BINS  41
static gdma_event_callback_t s_eof_cb;
static volatile uint32_t s_refills, s_max_copy, s_sum_copy, s_isr_core, s_late, s_max_end;
static volatile int s_base = -1;                       /* the on-time phase, us: set from the first histogram */
static DRAM_ATTR uint32_t s_h0[BINS], s_hc[BINS];
static RTC_NOINIT_ATTR uint32_t s_core_sel;            /* key c: the other core for the display interrupts, then restart */
static bool IRAM_ATTR bench_eof(gdma_channel_handle_t ch, gdma_event_data_t *e, void *u)
{
    int64_t t0 = esp_timer_get_time();
    bool y = s_eof_cb(ch, e, u);
    uint32_t copy = (uint32_t)(esp_timer_get_time() - t0);
    s_isr_core = esp_cpu_get_core_id();
    s_refills++;
    s_sum_copy += copy;
    if (copy > s_max_copy) s_max_copy = copy;
    uint32_t ph = (uint32_t)(t0 % BB_US);
    if (s_base >= 0) {
        uint32_t d = (ph + BB_US - s_base) % BB_US;
        if (d > BB_US - 30) d = 0;                     /* a few us early is on time */
        if (d + copy > s_max_end) s_max_end = d + copy;
        if (d + copy > BB_US) s_late++;
    }
    s_h0[ph / 25]++;
    s_hc[copy / 25 < BINS ? copy / 25 : BINS - 1]++;
    return y;
}
static void hist(const char *name, uint32_t *h)
{
    char b[260];
    int n = 0;
    for (int i = 0; i < BINS; i++) { n += snprintf(b + n, sizeof b - n, "%lu ", (unsigned long)h[i]); h[i] = 0; }
    printf("HIST %s core%lu %s\n", name, (unsigned long)s_isr_core, b);
}
esp_err_t __real_gdma_register_tx_event_callbacks(gdma_channel_handle_t ch, gdma_tx_event_callbacks_t *cb, void *u);
esp_err_t __wrap_gdma_register_tx_event_callbacks(gdma_channel_handle_t ch, gdma_tx_event_callbacks_t *cb, void *u)
{
    if (s_eof_cb || !cb->on_trans_eof) return __real_gdma_register_tx_event_callbacks(ch, cb, u);   /* the panel is the first */
    gdma_tx_event_callbacks_t mine = *cb;
    s_eof_cb = cb->on_trans_eof;
    mine.on_trans_eof = bench_eof;
    return __real_gdma_register_tx_event_callbacks(ch, &mine, u);
}
/* Whole-frame counter. The driver must refill its bounce buffers once per frame; a VSYNC that did not see exactly one
   finished frame since the last one means a late refill, seen as a picture that jumps. esp_lvgl_port owns the panel
   callbacks, so its registration is wrapped (main/CMakeLists.txt, --wrap). */
static esp_lcd_rgb_panel_event_callbacks_t s_port_cbs;
static volatile uint32_t s_vsyncs, s_done, s_bad;
static bool IRAM_ATTR bench_done(esp_lcd_panel_handle_t p, const esp_lcd_rgb_panel_event_data_t *e, void *c)
{
    s_done++;
    return s_port_cbs.on_frame_buf_complete ? s_port_cbs.on_frame_buf_complete(p, e, c) : false;
}
static bool IRAM_ATTR bench_vsync(esp_lcd_panel_handle_t p, const esp_lcd_rgb_panel_event_data_t *e, void *c)
{
    static uint32_t last;
    uint32_t d = s_done;
    if (d - last != 1) s_bad++;
    last = d;
    s_vsyncs++;
    return false;
}
esp_err_t __real_esp_lcd_rgb_panel_register_event_callbacks(esp_lcd_panel_handle_t p, const esp_lcd_rgb_panel_event_callbacks_t *cb, void *ctx);
esp_err_t __wrap_esp_lcd_rgb_panel_register_event_callbacks(esp_lcd_panel_handle_t p, const esp_lcd_rgb_panel_event_callbacks_t *cb, void *ctx)
{
    s_port_cbs = *cb;
    const esp_lcd_rgb_panel_event_callbacks_t mine = { .on_vsync = bench_vsync, .on_frame_buf_complete = bench_done };
    return __real_esp_lcd_rgb_panel_register_event_callbacks(p, &mine, ctx);
}
#include "mbedtls/base64.h"
/* The visible frame as run-length pairs (count, RGB565; little endian) in base64 lines. The log is silent meanwhile. */
static void screenshot(void)
{
    lvgl_port_lock(0);
    lv_refr_now(s_disp);
    void *a, *b;
    esp_lcd_rgb_panel_get_frame_buffer(s_panel, 2, &a, &b);
    const uint16_t *px = lv_display_get_buf_active(s_disp)->data == a ? b : a;
    uint16_t *copy = heap_caps_malloc(800 * 480 * 2, MALLOC_CAP_SPIRAM);
    if (copy) memcpy(copy, px, 800 * 480 * 2);
    lvgl_port_unlock();
    if (!copy) { printf("SHOT no memory\n"); return; }
    esp_log_level_set("*", ESP_LOG_NONE);
    fflush(stdout);
    printf("\nSHOT BEGIN %d\n", s_page);
    uint16_t run[48];
    unsigned char out[136];
    int k = 0;
    size_t n;
    for (int i = 0; i < 800 * 480;) {
        int j = i;
        while (j < 800 * 480 && copy[j] == copy[i] && j - i < 65535) j++;
        run[k++] = (uint16_t)(j - i); run[k++] = copy[i];
        i = j;
        if (k == 48 || i == 800 * 480) {
            mbedtls_base64_encode(out, sizeof out, &n, (unsigned char *)run, k * 2);
            printf("%s\n", (char *)out);
            k = 0;
        }
    }
    printf("SHOT END\n");
    esp_log_level_set("*", ESP_LOG_INFO);
    free(copy);
}
static void bench_task(void *arg)
{
    for (int n = 1;; n++) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (n % 100 == 0) ESP_LOGI(TAG, "display: %lu frames, %lu glitches, internal RAM %u (lowest %u), PSRAM %u",
                                   (unsigned long)s_vsyncs, (unsigned long)s_bad, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                                   (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        if (n % 100 == 0) {
            uint32_t c = s_refills;
            if (n >= 200 && s_base < 0) { int m = 0; for (int i = 1; i < BINS; i++) if (s_h0[i] > s_h0[m]) m = i; s_base = m * 25; }
            TaskHandle_t obd = xTaskGetHandle("obd");
            if (obd) ESP_LOGI(TAG, "obd stack: %u B never used", (unsigned)uxTaskGetStackHighWaterMark(obd));
            ESP_LOGI(TAG, "late: %lu so far, slowest start+copy %lu of %d us", (unsigned long)s_late, (unsigned long)s_max_end, BB_US);
            s_max_end = 0;
            ESP_LOGI(TAG, "refill: %lu, copy avg %lu max %lu us of %d, core %lu", (unsigned long)c, (unsigned long)(c ? s_sum_copy / c : 0),
                     (unsigned long)s_max_copy, BB_US, (unsigned long)s_isr_core);
            hist("start", s_h0);
            hist("copy", s_hc);
            s_refills = s_sum_copy = s_max_copy = 0;
        }
        int c = getchar();
        if (c >= '1' && c < '1' + N_PAGES) s_page = c - '1';
        else if (c == 'x') abort();                    /* a crash: the board must come back disconnected */
        else if (c == 'n') car_link_pick((car_link_car() + 1) % car_link_count());
        else if (c == 'T') car_link_start(true);
        else if (c == 'C') car_link_start(false);
        else if (c == 'D') car_link_stop();
        else if (c == 'd') s_demo = !s_demo;
        else if (c == 't') s_force_theme = s_force_theme == 2 ? 1 : 2;
        else if (c == 's') screenshot();
        else if (c == 'c') { s_core_sel = s_core_sel == 0xC0DE0001 ? 0 : 0xC0DE0001; OCM_SYS_RESET(SYS_RESET_REBOOT, esp_restart()); }
        else if (c == EOF) clearerr(stdin);
    }
}
#endif

/* ---------------------------------------------------------------- display.h */
static esp_err_t panel_start(void)
{
    static const int data[] = BOARD_LCD_DATA;
    esp_lcd_rgb_panel_config_t pc = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = { .pclk_hz = BOARD_LCD_PCLK_HZ, .h_res = BOARD_LCD_H_RES, .v_res = BOARD_LCD_V_RES,
                     .hsync_pulse_width = 4, .hsync_back_porch = 8, .hsync_front_porch = 8,
                     .vsync_pulse_width = 4, .vsync_back_porch = 8, .vsync_front_porch = 8, .flags.pclk_active_neg = 1 },
        .data_width = 16, .in_color_format = LCD_COLOR_FMT_RGB565, .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = 2, .bounce_buffer_size_px = BOARD_LCD_H_RES * 20, .dma_burst_size = 64,
        .hsync_gpio_num = BOARD_LCD_HSYNC, .vsync_gpio_num = BOARD_LCD_VSYNC, .de_gpio_num = BOARD_LCD_DE,
        .pclk_gpio_num = BOARD_LCD_PCLK, .disp_gpio_num = GPIO_NUM_NC, .flags.fb_in_psram = 1,
    };
    for (int i = 0; i < 16; i++) pc.data_gpio_nums[i] = data[i];
    ESP_RETURN_ON_ERROR(esp_lcd_new_rgb_panel(&pc, &s_panel), TAG, "panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "reset");
    return esp_lcd_panel_init(s_panel);
}

/* The driver's interrupts run on the core that creates the panel. Core 1, with LVGL: on core 0 Bluetooth delayed refills by up to
   0.5 ms, and with LVGL on the other core the copies took up to 1.2 ms of the 1.025 ms allowed. */
#if CONFIG_OCM_BENCH
#define PANEL_CORE (s_core_sel == 0xC0DE0001 ? 0 : 1)
#else
#define PANEL_CORE 1
#endif
static esp_err_t s_panel_err;
static void panel_task(void *arg)
{
    s_panel_err = panel_start();
    xTaskNotifyGive((TaskHandle_t)arg);
    vTaskDelete(NULL);
}

esp_err_t display_init(void)
{
    if (xTaskCreatePinnedToCore(panel_task, "panel", 4096, xTaskGetCurrentTaskHandle(), 5, NULL, PANEL_CORE) != pdPASS) return ESP_ERR_NO_MEM;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    ESP_RETURN_ON_ERROR(s_panel_err, TAG, "panel start");

    lvgl_port_cfg_t port = ESP_LVGL_PORT_INIT_CONFIG();
    port.task_stack = 12288;
    port.task_priority = 4;
    port.task_affinity = PANEL_CORE;                       /* drawing on the interrupt's core pauses for a refill instead of competing with it */
    ESP_RETURN_ON_ERROR(lvgl_port_init(&port), TAG, "lvgl port");
    const lvgl_port_display_cfg_t dc = {
        .panel_handle = s_panel, .buffer_size = BOARD_LCD_H_RES * BOARD_LCD_V_RES, .double_buffer = true,
        .hres = BOARD_LCD_H_RES, .vres = BOARD_LCD_V_RES, .color_format = LV_COLOR_FORMAT_RGB565, .flags.direct_mode = 1,
    };
    const lvgl_port_display_rgb_cfg_t rc = { .flags = { .bb_mode = 1, .avoid_tearing = 1 } };
    s_disp = lvgl_port_add_disp_rgb(&dc, &rc);
    if (!s_disp) return ESP_FAIL;

    bool touch = touch_init() == ESP_OK;                   /* without touch the BOOT button still changes pages */
    lvgl_port_lock(0);
    if (touch) {
        lv_indev_t *in = lv_indev_create();
        lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(in, touch_read);
        lv_indev_set_display(in, s_disp);
    }
    build();
    s_timer = lv_timer_create(refresh_cb, 100, NULL);
    lvgl_port_unlock();

    ledc_timer_config_t tc = { .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                               .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK };
    ledc_timer_config(&tc);
    ledc_channel_config_t cc = { .gpio_num = BOARD_LCD_BL, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_0,
                                 .timer_sel = LEDC_TIMER_0, .duty = 1023 * remote_config_get()->backlight_pct / 100 };
    ledc_channel_config(&cc);
#if CONFIG_OCM_BENCH
    xTaskCreateWithCaps(bench_task, "bench", 4096, NULL, 1, NULL, MALLOC_CAP_SPIRAM);
#endif
    ESP_LOGI(TAG, "ready, touch %s", touch ? "on" : "NOT found");
    return ESP_OK;
}

int display_current_page(void) { return s_page; }

void display_next_page(void)
{
    s_page = (s_page + 1) % N_PAGES;
    if (lvgl_port_lock(50)) { if (s_timer) lv_timer_ready(s_timer); lvgl_port_unlock(); }
}

void display_set_backlight(uint8_t pct)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 1023 * pct / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void display_sleep(void) { display_set_backlight(0); }

void display_fade_off(int ms)
{
    int start = remote_config_get()->backlight_pct, steps = ms / 20 > 0 ? ms / 20 : 1;
    for (int i = steps - 1; i >= 0; i--) { display_set_backlight((uint8_t)(start * i / steps)); vTaskDelay(pdMS_TO_TICKS(20)); }
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    gpio_set_direction(BOARD_LCD_BL, GPIO_MODE_OUTPUT);
    gpio_set_level(BOARD_LCD_BL, 0);
    gpio_hold_en(BOARD_LCD_BL);                            /* dark through deep sleep; app_main releases it at boot */
}
