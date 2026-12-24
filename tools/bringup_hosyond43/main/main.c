/* Hosyond / LCDwiki ES3C43P bring-up test: 800x480 RGB panel, backlight, touch pin search, SD over SPI.
 * Version: 1.0
 * Date: 2026-12-24
 * Author: Kyle Meeks
 * Version history:
 *   1.0  2026-12-24  First version
 *
 * LCD pins: LCDwiki pin table, except red bit 0 = GPIO45 (the wiki prints 42, which is PCLK; its spreadsheet lists 45 as
 * RGB data). Timings and touch pins are candidates taken from the similar Sunton 8048S043, to be confirmed here.
 * The SD card is never formatted and none of its files are opened for writing. */
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_rom_sys.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

#define W 800
#define H 480
static volatile uint32_t s_frames;
static uint16_t *s_fb;

static bool on_vsync(esp_lcd_panel_handle_t p, const esp_lcd_rgb_panel_event_data_t *e, void *c) { s_frames++; return false; }

static void box(int x, int y, int w, int h, uint16_t c)
{
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++)
        if (i >= 0 && i < W && j >= 0 && j < H) s_fb[j * W + i] = c;
}

/* White 1 px border, eight colour bars, a grey ramp, and one coloured square per corner. */
static void pattern(void)
{
    static const uint16_t bars[8] = {0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000};
    for (int i = 0; i < 8; i++) box(i * 100, 0, 100, 300, bars[i]);
    for (int x = 0; x < W; x++) { int v = x * 32 / W; box(x, 300, 1, 180, (v << 11) | (v << 6) | v); }
    box(0, 0, W, 1, 0xFFFF); box(0, H - 1, W, 1, 0xFFFF); box(0, 0, 1, H, 0xFFFF); box(W - 1, 0, 1, H, 0xFFFF);
    box(8, 8, 40, 40, 0xF800);                  /* top left: red */
    box(W - 48, 8, 40, 40, 0x07E0);             /* top right: green */
    box(8, H - 48, 40, 40, 0x001F);             /* bottom left: blue */
    box(W - 48, H - 48, 40, 40, 0xFFE0);        /* bottom right: yellow */
}

static void lcd(void)
{
    esp_lcd_rgb_panel_config_t c = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = { .pclk_hz = 16000000, .h_res = W, .v_res = H,
                     .hsync_pulse_width = 4, .hsync_back_porch = 8, .hsync_front_porch = 8,
                     .vsync_pulse_width = 4, .vsync_back_porch = 8, .vsync_front_porch = 8,
                     .flags.pclk_active_neg = 1 },
        .data_width = 16, .in_color_format = LCD_COLOR_FMT_RGB565, .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = 1, .bounce_buffer_size_px = W * 10, .dma_burst_size = 64,
        .hsync_gpio_num = 39, .vsync_gpio_num = 41, .de_gpio_num = 40, .pclk_gpio_num = 42, .disp_gpio_num = -1,
        .data_gpio_nums = { 8, 3, 46, 9, 1,   5, 6, 7, 15, 16, 4,   45, 48, 47, 21, 14 },   /* B0-4, G0-5, R0-4 */
        .flags.fb_in_psram = 1,
    };
    esp_lcd_panel_handle_t p;
    ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&c, &p));
    esp_lcd_rgb_panel_event_callbacks_t cb = { .on_vsync = on_vsync };
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_register_event_callbacks(p, &cb, NULL));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(p));
    ESP_ERROR_CHECK(esp_lcd_panel_init(p));
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_get_frame_buffer(p, 1, (void **)&s_fb));
    pattern();
    ledc_timer_config_t t = { .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                              .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK };
    ESP_ERROR_CHECK(ledc_timer_config(&t));
    ledc_channel_config_t ch = { .gpio_num = 2, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_0,
                                 .timer_sel = LEDC_TIMER_0, .duty = 700 };
    ESP_ERROR_CHECK(ledc_channel_config(&ch));
    printf("LCD: started, backlight on GPIO2 at 68%%\n");
}

static i2c_master_dev_handle_t s_tp;

static bool touch_try(int sda, int scl)
{
    i2c_master_bus_config_t b = { .i2c_port = 0, .sda_io_num = sda, .scl_io_num = scl, .clk_source = I2C_CLK_SRC_DEFAULT,
                                  .glitch_ignore_cnt = 7, .flags.enable_internal_pullup = 1 };
    i2c_master_bus_handle_t bus;
    if (i2c_new_master_bus(&b, &bus) != ESP_OK) { printf("TOUCH: bus sda=%d scl=%d failed\n", sda, scl); return false; }
    int found = 0, addr = 0;
    for (int a = 8; a < 0x78; a++) if (i2c_master_probe(bus, a, 20) == ESP_OK) {
        printf("TOUCH: sda=%d scl=%d device at 0x%02x\n", sda, scl, a);
        found++;
        if (a == 0x5D || a == 0x14) addr = a;
    }
    if (addr && found < 8) {
        i2c_device_config_t d = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr, .scl_speed_hz = 400000 };
        uint8_t reg[2] = {0x81, 0x40}, id[11] = {0};
        if (i2c_master_bus_add_device(bus, &d, &s_tp) == ESP_OK &&
            i2c_master_transmit_receive(s_tp, reg, 2, id, sizeof id, 100) == ESP_OK) {
            printf("TOUCH: FOUND product '%.4s' range %dx%d on sda=%d scl=%d\n", (char *)id,
                   id[6] | id[7] << 8, id[8] | id[9] << 8, sda, scl);
            return true;
        }
        if (s_tp) { i2c_master_bus_rm_device(s_tp); s_tp = NULL; }
    }
    i2c_del_master_bus(bus);
    return false;
}

static void touch(void)
{
    static const int pairs[][2] = {{19, 20}, {20, 19}, {17, 18}, {18, 17}};
    gpio_config_t r = { .pin_bit_mask = 1ULL << 38, .mode = GPIO_MODE_OUTPUT };   /* candidate reset pin */
    gpio_config(&r);
    gpio_set_level(38, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(38, 1); vTaskDelay(pdMS_TO_TICKS(120));
    for (int i = 0; i < 4; i++) if (touch_try(pairs[i][0], pairs[i][1])) return;
    printf("TOUCH: not found\n");
}

static bool sd_try(int mosi, int miso)
{
    spi_bus_config_t b = { .mosi_io_num = mosi, .miso_io_num = miso, .sclk_io_num = 12, .quadwp_io_num = -1, .quadhd_io_num = -1 };
    if (spi_bus_initialize(SPI2_HOST, &b, SPI_DMA_CH_AUTO) != ESP_OK) return false;
    gpio_set_pull_mode(miso, GPIO_PULLUP_ONLY);
    sdmmc_host_t h = SDSPI_HOST_DEFAULT();
    h.slot = SPI2_HOST;
    sdspi_device_config_t s = SDSPI_DEVICE_CONFIG_DEFAULT();
    s.gpio_cs = 10; s.host_id = SPI2_HOST;
    esp_vfs_fat_mount_config_t m = { .format_if_mount_failed = false, .max_files = 4 };
    sdmmc_card_t *card;
    esp_err_t e = esp_vfs_fat_sdspi_mount("/sd", &h, &s, &m, &card);
    printf("SD: mosi=%d miso=%d clk=12 cs=10: %s\n", mosi, miso, esp_err_to_name(e));
    if (e != ESP_OK) { spi_bus_free(SPI2_HOST); return false; }
    uint64_t total = 0, freeb = 0;
    esp_vfs_fat_info("/sd", &total, &freeb);
    int n = 0;
    DIR *d = opendir("/sd");
    if (d) { while (readdir(d)) n++; closedir(d); }
    printf("SD: MOUNTED %llu MB, %llu MB free, %d root entries, %d kHz\n", total >> 20, freeb >> 20, n, card->real_freq_khz);
    return true;
}

void app_main(void)
{
    printf("\nBRINGUP hosyond43 1.0\n");
    printf("MEM: internal %u, PSRAM %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    lcd();
    printf("MEM: internal %u, PSRAM %u after LCD\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    touch();
    if (!sd_try(11, 13) && !sd_try(13, 11)) printf("SD: no card mounted with either wiring\n");
    uint32_t last = s_frames;
    for (int t = 0;; t++) {
        uint8_t reg[2] = {0x81, 0x4E}, d[9] = {0};
        if (s_tp && i2c_master_transmit_receive(s_tp, reg, 2, d, sizeof d, 50) == ESP_OK && (d[0] & 0x80)) {
            uint8_t clr[3] = {0x81, 0x4E, 0};
            i2c_master_transmit(s_tp, clr, 3, 50);
            if (d[0] & 0x0F) {
                int x = d[2] | d[3] << 8, y = d[4] | d[5] << 8;
                printf("TOUCH: x=%d y=%d\n", x, y);
                box(x - 5, y - 5, 10, 10, 0xF81F);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
        if (t % 250 == 249) { uint32_t f = s_frames; printf("LCD: %lu frames in ~5 s, BOOT=%d\n", (unsigned long)(f - last), gpio_get_level(0)); last = f; }
    }
}
