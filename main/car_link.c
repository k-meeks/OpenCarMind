#include "car_link.h"
#include "car_guard.h"
#include "obd_ble.h"
#include "elm327.h"
#include "events.h"
#include "sdlog.h"
#include "status.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "car";
#define GENTLE_MS     60000     /* the first minute of a connection... */
#define GENTLE_GAP_MS 500       /* ...two requests a second */
#define GAP_MS        250       /* then four */
#define FIND_MS       45000
#define LINKS_MAX     3         /* Bluetooth links per tap */

static struct { char name[28]; char proto; char ok[18]; } s_car[CAR_MAX];     /* ok: address of the adapter that passed here */
static int s_n, s_pick = -1;
static volatile cl_mode_t s_mode;
static volatile bool s_closing;
static volatile int s_result;
static volatile int64_t s_since, s_link_at, s_last;
static int s_links;
static cg_t s_guard;
static char s_text[160] = "Not connected.";
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

void car_link_say(const char *fmt, ...)
{
    char b[sizeof s_text];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    portENTER_CRITICAL(&s_mux);
    memcpy(s_text, b, sizeof b);
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "%s", b);
}

void car_link_text(char *out, size_t n)
{
    char b[sizeof s_text];
    portENTER_CRITICAL(&s_mux);
    memcpy(b, s_text, sizeof b);
    portEXIT_CRITICAL(&s_mux);
    snprintf(out, n, "%s", b);
}

/* ---------------------------------------------------------------- cars */
void car_link_init(void)
{
    for (const char *p = CONFIG_OCM_CARS; *p && s_n < CAR_MAX;) {       /* "name:protocol;name:protocol" */
        const char *end = strchrnul(p, ';'), *c = memchr(p, ':', (size_t)(end - p));
        if (c && c + 1 < end && c[1] >= '1' && c[1] <= '9') {           /* '0', the automatic search, is not accepted */
            snprintf(s_car[s_n].name, sizeof s_car[s_n].name, "%.*s", (int)(c - p), p);
            s_car[s_n++].proto = c[1];
        } else ESP_LOGE(TAG, "OCM_CARS: '%.*s' skipped", (int)(end - p), p);
        p = *end ? end + 1 : end;
    }
    nvs_handle_t h;
    if (nvs_open("cars", NVS_READONLY, &h) != ESP_OK) return;
    char name[28];
    size_t len = sizeof name;
    if (nvs_get_str(h, "pick", name, &len) == ESP_OK)
        for (int i = 0; i < s_n; i++) if (!strcmp(name, s_car[i].name)) s_pick = i;
    for (int i = 0; i < s_n; i++) {                 /* kept as "name|protocol|adapter": an edited car list tests again */
        char key[8], v[64], want[40];
        snprintf(key, sizeof key, "ok%d", i);
        len = sizeof v;
        int w = snprintf(want, sizeof want, "%s|%c|", s_car[i].name, s_car[i].proto);
        if (nvs_get_str(h, key, v, &len) == ESP_OK && !strncmp(v, want, w)) snprintf(s_car[i].ok, sizeof s_car[i].ok, "%s", v + w);
    }
    nvs_close(h);
}

int car_link_count(void) { return s_n; }
const char *car_link_name(int i) { return i >= 0 && i < s_n ? s_car[i].name : ""; }
int car_link_car(void) { return s_pick; }
char car_link_proto(void) { return s_pick >= 0 ? s_car[s_pick].proto : 0; }

void car_link_pick(int i)
{
    if (car_link_active() || i < 0 || i >= s_n || i == s_pick) return;
    s_pick = i;
    s_result = 0;
    nvs_handle_t h;
    if (nvs_open("cars", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "pick", s_car[i].name);
        nvs_commit(h);
        nvs_close(h);
    }
    car_link_say("Not connected.");
}

bool car_link_passed(void)
{
    char a[18];
    return s_pick >= 0 && s_car[s_pick].ok[0] && obd_ble_saved(a) && !strcmp(a, s_car[s_pick].ok);
}

/* ---------------------------------------------------------------- the connection */
cl_mode_t car_link_mode(void) { return s_mode; }

void car_link_start(bool test)
{
    if (car_link_active() || s_closing || s_pick < 0 || (!test && !car_link_passed())) return;
    memset(&s_guard, 0, sizeof s_guard);
    s_links = 0;
    s_link_at = 0;
    s_result = 0;
    s_since = now_ms();
    if (test) {                                     /* the test takes the adapter it finds, not the one from before */
        obd_ble_forget_adapter();
        STATUS_LOCK(); g_status.adapter_saved = false; STATUS_UNLOCK();
    }
    car_link_say(test ? "Looking for an adapter..." : "Looking for your adapter...");
    s_mode = test ? CL_TEST : CL_ON;
    elm_resume();
    obd_ble_hold(false);
}

void car_link_stop(void)
{
    if (!car_link_active()) return;
    s_mode = CL_OFF;
    obd_ble_hold(true);
    car_link_say("Disconnected.");
}

void car_link_fail(const char *why)
{
    if (!car_link_active()) return;                 /* the user was first */
    s_mode = CL_OFF;
    s_closing = true;                               /* car_link_tick() closes the link from the OBD task */
    s_result = -1;
    car_link_say("Stopped: %s", why);
    sys_event(EV_WARN, "Car link stopped: %.37s", why);
}

void car_link_begin(void)
{
    s_link_at = now_ms();
    memset(&s_guard, 0, sizeof s_guard);
    if (++s_links > LINKS_MAX) car_link_fail("The Bluetooth link kept dropping.");
}

void car_link_wait_turn(void)
{
    int64_t gap = now_ms() - s_link_at < GENTLE_MS ? GENTLE_GAP_MS : GAP_MS;
    int64_t left = s_last + gap - now_ms();
    if (left > 0) vTaskDelay(pdMS_TO_TICKS(left) + 1);
    s_last = now_ms();
}

void car_link_answer(const char *cmd, const char *resp, bool timed_out)
{
    cg_verdict_t v = cg_judge(cmd, resp, timed_out);
    if (v >= CG_QUIET) ESP_LOGW(TAG, "%s: verdict %d on '%s'", cmd, v, resp);
    const char *why = cg_step(&s_guard, v);
    if (why) car_link_fail(why);
}

void car_link_test_passed(void)
{
    char a[18], key[8], v[64];
    if (s_mode != CL_TEST || !obd_ble_saved(a)) return;
    snprintf(s_car[s_pick].ok, sizeof s_car[s_pick].ok, "%s", a);
    snprintf(key, sizeof key, "ok%d", s_pick);
    snprintf(v, sizeof v, "%s|%c|%s", s_car[s_pick].name, s_car[s_pick].proto, a);
    nvs_handle_t h;
    if (nvs_open("cars", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, key, v);
        nvs_commit(h);
        nvs_close(h);
    }
    s_result = 1;
    s_mode = CL_OFF;
    s_closing = true;
}

int car_link_result(void) { return s_result; }

void car_link_tick(void)
{
    const char *rep = obd_ble_adapter_report();
    if (rep) {
        ESP_LOGI(TAG, "%s", rep);
        sdlog_save_text_atomic(SDLOG_DIR "/adapter.txt", rep);
    }
    if (s_closing) {
        char r[32];
        if (elm_link_is_up()) elm_transact("ATPC", r, sizeof r, 1000);      /* the adapter lets go of the car's network */
        obd_ble_hold(true);
        s_closing = false;
    }
    if (s_mode == CL_TEST && !s_link_at && now_ms() - s_since > FIND_MS) car_link_fail("No usable adapter found. Is it plugged in?");
}
