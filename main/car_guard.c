#include "car_guard.h"
#include <ctype.h>
#include <string.h>

#define NODATA_MAX 10       /* unsupported requests are normal, a row of them is a car that went to sleep */
#define QUIET_MAX  2
#define BAD_MAX    2

/* ELM327 datasheet, "Error messages and alerts". "ERROR" alone covers BUS, CAN, FB, DATA and "BUS INIT: ...ERROR". */
static const char *const BUS_WORDS[] = {
    "ERROR", "ERR", "UNABLE TO CONNECT", "BUS BUSY", "BUFFER FULL", "STOPPED", "ALERT", "LV RESET",
};

/* the answer's data as one hex string: no spaces, no "014" length line, no "0:" line numbers. False: something else in it */
static bool data_of(const char *resp, char *out, size_t n)
{
    size_t h = 0;
    bool clean = true;
    for (const char *line = resp; line && *line;) {
        const char *eol = strpbrk(line, "\r\n");
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        const char *colon = memchr(line, ':', len);
        bool note = (len >= 9 && !strncmp(line, "SEARCHING", 9)) || (len >= 8 && !strncmp(line, "BUS INIT", 8));
        if (!note && (colon || len > 3))
            for (const char *p = colon ? colon + 1 : line; p < line + len; p++) {
                if (isspace((unsigned char)*p)) continue;
                if (!isxdigit((unsigned char)*p)) { clean = false; continue; }
                if (h + 1 < n) out[h++] = (char)toupper((unsigned char)*p);
            }
        line = eol ? eol + 1 : NULL;
    }
    out[h] = 0;
    return clean;
}

cg_verdict_t cg_judge(const char *cmd, const char *resp, bool timed_out)
{
    for (size_t i = 0; i < sizeof BUS_WORDS / sizeof *BUS_WORDS; i++)
        if (strstr(resp, BUS_WORDS[i])) return CG_BUS;       /* also when the prompt is missing */
    if (timed_out) return CG_QUIET;
    if (strstr(resp, "NO DATA")) return CG_NODATA;
    char hex[600], want[16];
    if (!data_of(resp, hex, sizeof hex) || strlen(hex) < 4) return CG_BAD;
    size_t n = strlen(cmd) & ~(size_t)1;
    if (n > 4 && cmd[0] == '0') n = 4;                       /* mode and the first PID */
    if (n < 2 || n >= sizeof want) return CG_BAD;
    if (!strncmp(hex, "7F", 2) && !strncmp(hex + 2, cmd, 2)) return CG_NODATA;    /* "not supported", properly said */
    for (size_t i = 0; i <= n; i++) want[i] = i < n ? (char)toupper((unsigned char)cmd[i]) : 0;
    want[0] = (char)(want[0] + 4);                           /* the answer's mode is the request's + 0x40 */
    return strncmp(hex, want, n) ? CG_BAD : CG_OK;
}

const char *cg_step(cg_t *g, cg_verdict_t v)
{
    if (v == CG_BUS) return "The adapter reported a fault on the car's network.";
    g->nodata = v == CG_NODATA ? g->nodata + 1 : 0;
    g->quiet  = v == CG_QUIET ? g->quiet + 1 : 0;
    g->bad    = v == CG_BAD ? g->bad + 1 : 0;
    if (g->bad >= BAD_MAX) return "The answers did not match the requests.";
    if (g->quiet >= QUIET_MAX) return "The adapter stopped answering.";
    if (g->nodata >= NODATA_MAX) return "The car stopped answering. Ignition off?";
    return NULL;
}

bool cg_vin(const char *resp, char out[18])
{
    char hex[600];
    out[0] = 0;
    if (!data_of(resp, hex, sizeof hex) || strncmp(hex, "490201", 6) || strlen(hex) < 6 + 34) return false;
    char v[18];
    for (int i = 0; i < 17; i++) {
        int b = 0;
        for (int k = 0; k < 2; k++) {
            char c = hex[6 + 2 * i + k];
            b = b * 16 + (c <= '9' ? c - '0' : c - 'A' + 10);
        }
        if (!((b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z')) || b == 'I' || b == 'O' || b == 'Q') return false;
        v[i] = (char)b;
    }
    for (const char *p = hex + 40; *p; p++) if (*p != '0' && *p != 'A' && *p != '5') return false;   /* only padding may follow */
    v[17] = 0;
    memcpy(out, v, 18);
    return true;
}
