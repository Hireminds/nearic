#include "display_port.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "bsp/display.h"
#include "bsp/esp-box-3.h"
#include "bsp/touch.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_tt21100.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "touch_filter.h"

static const char *TAG = "nearic_disp";

#ifndef CONFIG_NEARIC_BOX3_LCD_SPI_MHZ
#define CONFIG_NEARIC_BOX3_LCD_SPI_MHZ 40
#endif

enum {
    NEARIC_BOX3_BAND_LINES = 30,
    NEARIC_BOX3_BAND_PIXELS = BSP_LCD_H_RES * NEARIC_BOX3_BAND_LINES,
    NEARIC_BOX3_BAND_BYTES = NEARIC_BOX3_BAND_PIXELS * (int)sizeof(uint16_t),
    NEARIC_LVGL_FRAME_MS = 16,
    NEARIC_DMA_QUEUE_CAP = 4,
};

#if CONFIG_NEARIC_BOX3_LCD_SPI_MHZ != 40
/* Exact ILI9342C vendor init table matching ESP-BOX-3 / BOX-3B BSP (SLPOUT/DISPON handled by driver). */
static const ili9341_lcd_init_cmd_t s_ili9342c_init[] = {
    {0xC8, (uint8_t[]){0xFF, 0x93, 0x42}, 3, 0},
    {0xC0, (uint8_t[]){0x0E, 0x0E}, 2, 0},
    {0xC5, (uint8_t[]){0xD0}, 1, 0},
    {0xC1, (uint8_t[]){0x02}, 1, 0},
    {0xB4, (uint8_t[]){0x02}, 1, 0},
    {0xE0, (uint8_t[]){0x00, 0x03, 0x08, 0x06, 0x13, 0x09, 0x39, 0x39, 0x48, 0x02, 0x0A, 0x08, 0x17, 0x17, 0x0F}, 15, 0},
    {0xE1, (uint8_t[]){0x00, 0x28, 0x29, 0x01, 0x0D, 0x03, 0x3F, 0x33, 0x52, 0x04, 0x0F, 0x0E, 0x37, 0x38, 0x0F}, 15, 0},
    {0xB1, (uint8_t[]){0x00, 0x1B}, 2, 0},
    {0x36, (uint8_t[]){0x08}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0xB7, (uint8_t[]){0x06}, 1, 0},
};
#endif

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_touch_handle_t s_tp;
static lv_display_t *s_disp;
static uint16_t *s_bufs[2];

/* DMA ownership tracking (internal DRAM for ISR safety). */
static portMUX_TYPE s_dma_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_buf_in_dma[2];
static uint8_t s_inflight_queue[NEARIC_DMA_QUEUE_CAP];
static uint8_t s_inflight_head;
static uint8_t s_inflight_tail;
static uint8_t s_inflight_count;
static SemaphoreHandle_t s_dma_done_sem;

/* Frame-synchronized touch state. */
static atomic_bool s_touch_irq_pending;
static atomic_bool s_finger_down;
static bool s_touch_has_irq;
static nearic_touch_filter_t s_touch_filter;
static lv_point_t s_last_point;

static inline uint32_t IRAM_ATTR swap_rgb565_pair(uint32_t w)
{
    return ((w & 0x00FF00FFU) << 8) | ((w >> 8) & 0x00FF00FFU);
}

static void IRAM_ATTR swap_rgb565_fast(uint16_t *buf, size_t pixel_count)
{
    if (pixel_count == 0U) {
        return;
    }

    size_t i = 0U;
    if ((((uintptr_t)buf) & 3U) != 0U) {
        const uint16_t v = buf[0];
        buf[0] = (uint16_t)((v << 8) | (v >> 8));
        i = 1U;
    }

    uint8_t *p = (uint8_t *)__builtin_assume_aligned(buf + i, 4);
    size_t words = (pixel_count - i) >> 1;

    while (words >= 4U) {
        uint32_t w0, w1, w2, w3;
        memcpy(&w0, p, sizeof(w0));
        memcpy(&w1, p + 4, sizeof(w1));
        memcpy(&w2, p + 8, sizeof(w2));
        memcpy(&w3, p + 12, sizeof(w3));
        w0 = swap_rgb565_pair(w0);
        w1 = swap_rgb565_pair(w1);
        w2 = swap_rgb565_pair(w2);
        w3 = swap_rgb565_pair(w3);
        memcpy(p, &w0, sizeof(w0));
        memcpy(p + 4, &w1, sizeof(w1));
        memcpy(p + 8, &w2, sizeof(w2));
        memcpy(p + 12, &w3, sizeof(w3));
        p += 16;
        words -= 4U;
        i += 8U;
    }

    while (words > 0U) {
        uint32_t w;
        memcpy(&w, p, sizeof(w));
        w = swap_rgb565_pair(w);
        memcpy(p, &w, sizeof(w));
        p += 4;
        --words;
        i += 2U;
    }

    if (i < pixel_count) {
        const uint16_t v = buf[i];
        buf[i] = (uint16_t)((v << 8) | (v >> 8));
    }
}

static bool IRAM_ATTR on_color_trans_done_isr(esp_lcd_panel_io_handle_t io,
                                              esp_lcd_panel_io_event_data_t *edata,
                                              void *user_ctx)
{
    (void)io;
    (void)edata;
    (void)user_ctx;

    portENTER_CRITICAL_ISR(&s_dma_lock);
    if (s_inflight_count > 0U) {
        const uint8_t idx = s_inflight_queue[s_inflight_head];
        s_inflight_head = (uint8_t)((s_inflight_head + 1U) % NEARIC_DMA_QUEUE_CAP);
        --s_inflight_count;
        if (idx < 2U) {
            s_buf_in_dma[idx] = false;
        }
    }
    portEXIT_CRITICAL_ISR(&s_dma_lock);

    BaseType_t hpw = pdFALSE;
    if (s_dma_done_sem != NULL) {
        xSemaphoreGiveFromISR(s_dma_done_sem, &hpw);
    }
    return hpw == pdTRUE;
}

static bool buf_is_in_dma(int idx)
{
    portENTER_CRITICAL(&s_dma_lock);
    const bool busy = s_buf_in_dma[idx];
    portEXIT_CRITICAL(&s_dma_lock);
    return busy;
}

static void wait_buf_idle(int idx)
{
    while (buf_is_in_dma(idx)) {
        (void)xSemaphoreTake(s_dma_done_sem, pdMS_TO_TICKS(20));
    }
}

static void display_flush_wait_cb(lv_display_t *disp)
{
    (void)disp;
    wait_buf_idle(0);
    wait_buf_idle(1);
}

static void display_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const int32_t x1 = area->x1;
    const int32_t y1 = area->y1;
    const int32_t x2 = area->x2;
    const int32_t y2 = area->y2;
    const int cur_idx = (px_map == (uint8_t *)s_bufs[1]) ? 1 : 0;
    const int other_idx = 1 - cur_idx;
    if (x2 < x1 || y2 < y1) {
        wait_buf_idle(other_idx);
        lv_display_flush_ready(disp);
        return;
    }

    const size_t pixel_count = (size_t)(x2 - x1 + 1) * (size_t)(y2 - y1 + 1);

    /* Normally already free; ensures we never touch a buffer still in SPI DMA. */
    wait_buf_idle(cur_idx);

    /* Byte-swap RGB565 on CPU in IRAM while the previous band streams over SPI3 DMA. */
    swap_rgb565_fast((uint16_t *)px_map, pixel_count);

    /* Sleep on semaphore until the previous band's SPI3 DMA finishes (yielding Core 0 to
     * nearic_spotter and WSS) so CASET/RASET never busy-wait inside spi_device and other_idx is
     * guaranteed idle before lv_display_flush_ready hands it back to LVGL for the next band. */
    wait_buf_idle(other_idx);

    portENTER_CRITICAL(&s_dma_lock);
    if (s_inflight_count < NEARIC_DMA_QUEUE_CAP) {
        s_inflight_queue[s_inflight_tail] = (uint8_t)cur_idx;
        s_inflight_tail = (uint8_t)((s_inflight_tail + 1U) % NEARIC_DMA_QUEUE_CAP);
        ++s_inflight_count;
    }
    s_buf_in_dma[cur_idx] = true;
    portEXIT_CRITICAL(&s_dma_lock);

    const esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, x1, y1, x2 + 1, y2 + 1, px_map);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_dma_lock);
        if (s_inflight_count > 0U) {
            const uint8_t last = (uint8_t)((s_inflight_tail + NEARIC_DMA_QUEUE_CAP - 1U) % NEARIC_DMA_QUEUE_CAP);
            if (s_inflight_queue[last] == (uint8_t)cur_idx) {
                s_inflight_tail = last;
                --s_inflight_count;
            }
        }
        s_buf_in_dma[cur_idx] = false;
        portEXIT_CRITICAL(&s_dma_lock);
    }

    lv_display_flush_ready(disp);
}

static void on_display_refr_request(lv_event_t *e)
{
    (void)e;
    (void)lvgl_port_task_wake(LVGL_PORT_EVENT_DISPLAY, NULL);
}

/* esp_lvgl_port advances LVGL time in timer_period_ms steps from an esp_timer callback. A tick
 * callback reads the same monotonic clock with 1 ms resolution, and LVGL then ignores the port's
 * lv_tick_inc() increments, so the two sources never fight. */
static uint32_t lvgl_tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void IRAM_ATTR on_touch_isr(esp_lcd_touch_handle_t tp)
{
    (void)tp;
    atomic_store(&s_touch_irq_pending, true);
    /* Wake lvgl_port_task immediately only on initial touch-down from idle; mid-drag interrupts
     * stay frame-synchronized with the 16 ms indev read timer. */
    if (!atomic_load(&s_finger_down)) {
        (void)lvgl_port_task_wake(LVGL_PORT_EVENT_DISPLAY, NULL);
    }
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    const bool irq = atomic_exchange(&s_touch_irq_pending, false);
    const bool was_down = atomic_load(&s_finger_down);
    if (s_touch_has_irq && !irq && !was_down) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = s_last_point;
        return;
    }

    esp_lcd_touch_point_data_t pt[1] = {0};
    uint8_t cnt = 0U;
    esp_err_t err = esp_lcd_touch_read_data(s_tp);
    if (err == ESP_OK) {
        err = esp_lcd_touch_get_data(s_tp, pt, &cnt, 1U);
    }
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Touch read failed: %s", esp_err_to_name(err));
        cnt = 0U;
    }

    const bool pressed = cnt > 0U;
    int32_t fx = 0;
    int32_t fy = 0;
    nearic_touch_filter_step(&s_touch_filter,
                             pressed,
                             (int32_t)pt[0].x,
                             (int32_t)pt[0].y,
                             esp_timer_get_time(),
                             BSP_LCD_H_RES,
                             BSP_LCD_V_RES,
                             &fx,
                             &fy);

    atomic_store(&s_finger_down, pressed);
    s_last_point.x = fx;
    s_last_point.y = fy;
    data->point = s_last_point;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

esp_err_t nearic_display_port_init(lv_display_t **out_disp)
{
    if (s_disp != NULL) {
        if (out_disp != NULL) {
            *out_disp = s_disp;
        }
        return ESP_OK;
    }

    esp_err_t ret = ESP_OK;
    bool spi_ready = false;
    bool lvgl_started = false;

    s_dma_done_sem = xSemaphoreCreateCounting(NEARIC_DMA_QUEUE_CAP, 0);
    ESP_GOTO_ON_FALSE(s_dma_done_sem != NULL, ESP_ERR_NO_MEM, err, TAG, "DMA semaphore alloc failed");

    s_bufs[0] = heap_caps_aligned_alloc(16, NEARIC_BOX3_BAND_BYTES,
                                        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_bufs[1] = heap_caps_aligned_alloc(16, NEARIC_BOX3_BAND_BYTES,
                                        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(s_bufs[0] != NULL && s_bufs[1] != NULL, ESP_ERR_NO_MEM, err, TAG,
                      "Internal SRAM DMA band buffer alloc failed");

    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_stack = 10240;
    lvgl_cfg.task_affinity = 0;
    ESP_GOTO_ON_ERROR(lvgl_port_init(&lvgl_cfg), err, TAG, "lvgl_port_init failed");
    lvgl_started = true;

#if CONFIG_NEARIC_BOX3_LCD_SPI_MHZ == 40
    const bsp_display_config_t bsp_disp_cfg = {
        .max_transfer_sz = NEARIC_BOX3_BAND_BYTES,
    };
    ret = bsp_display_new(&bsp_disp_cfg, &s_panel, &s_io);
    if (ret != ESP_OK) {
        s_panel = NULL;
        s_io = NULL;
        goto err;
    }
    spi_ready = true;
    const esp_lcd_panel_io_callbacks_t io_cbs = {
        .on_color_trans_done = on_color_trans_done_isr,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_panel_io_register_event_callbacks(s_io, &io_cbs, NULL), err, TAG,
                      "Panel IO callback registration failed");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), err, TAG, "Panel display on failed");
#else
    ESP_GOTO_ON_ERROR(bsp_display_brightness_init(), err, TAG, "Brightness init failed");
    ESP_GOTO_ON_ERROR(bsp_i2c_init(), err, TAG, "I2C init failed");

    const spi_bus_config_t bus_cfg = {
        .sclk_io_num = BSP_LCD_PCLK,
        .mosi_io_num = BSP_LCD_DATA0,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = NEARIC_BOX3_BAND_BYTES,
    };
    ESP_GOTO_ON_ERROR(spi_bus_initialize(BSP_LCD_SPI_NUM, &bus_cfg, SPI_DMA_CH_AUTO), err, TAG,
                      "SPI3 init failed");
    spi_ready = true;

    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = BSP_LCD_DC,
        .cs_gpio_num = BSP_LCD_CS,
        .pclk_hz = CONFIG_NEARIC_BOX3_LCD_SPI_MHZ * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
        .on_color_trans_done = on_color_trans_done_isr,
        .user_ctx = NULL,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_cfg, &s_io),
                      err, TAG, "Panel IO init failed");

    const ili9341_vendor_config_t vendor_cfg = {
        .init_cmds = s_ili9342c_init,
        .init_cmds_size = sizeof(s_ili9342c_init) / sizeof(s_ili9342c_init[0]),
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BSP_LCD_RST,
        .flags.reset_active_high = 1,
        .rgb_ele_order = BSP_LCD_COLOR_SPACE,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
    };

    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
    if (i2c_bus != NULL && i2c_master_probe(i2c_bus, ESP_LCD_TOUCH_IO_I2C_TT21100_ADDRESS, 100) == ESP_OK) {
        ESP_GOTO_ON_ERROR(esp_lcd_new_panel_st7789(s_io, &panel_cfg, &s_panel), err, TAG,
                          "ST7789 panel init failed");
    } else {
        panel_cfg.vendor_config = (void *)&vendor_cfg;
        ESP_GOTO_ON_ERROR(esp_lcd_new_panel_ili9341(s_io, &panel_cfg, &s_panel), err, TAG,
                          "ILI9342C panel init failed");
    }

    ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(s_panel), err, TAG, "Panel reset failed");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_init(s_panel), err, TAG, "Panel init failed");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_mirror(s_panel, true, true), err, TAG, "Panel mirror failed");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), err, TAG, "Panel display on failed");
#endif

    /* Touch shares reset with LCD on BOX-3: initialize after esp_lcd_panel_reset(). */
    ESP_GOTO_ON_ERROR(bsp_touch_new(NULL, &s_tp), err, TAG, "Touch init failed");
    nearic_touch_filter_reset(&s_touch_filter);
    s_last_point = (lv_point_t){0, 0};
    atomic_store(&s_finger_down, false);
    atomic_store(&s_touch_irq_pending, true);
    s_touch_has_irq = false;
    if (s_tp->config.int_gpio_num != GPIO_NUM_NC) {
        ESP_GOTO_ON_ERROR(esp_lcd_touch_register_interrupt_callback(s_tp, on_touch_isr), err, TAG,
                          "Touch IRQ registration failed");
        s_touch_has_irq = true;
    }

    s_buf_in_dma[0] = false;
    s_buf_in_dma[1] = false;
    s_inflight_head = 0U;
    s_inflight_tail = 0U;
    s_inflight_count = 0U;

    ESP_GOTO_ON_FALSE(lvgl_port_lock(0), ESP_ERR_TIMEOUT, err, TAG, "LVGL lock failed");

    lv_tick_set_cb(lvgl_tick_ms);

    lv_display_t *disp = lv_display_create(BSP_LCD_H_RES, BSP_LCD_V_RES);
    if (disp == NULL) {
        lvgl_port_unlock();
        ret = ESP_ERR_NO_MEM;
        goto err;
    }
    lv_display_set_default(disp);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, s_bufs[0], s_bufs[1], NEARIC_BOX3_BAND_BYTES, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, display_flush_cb);
    lv_display_set_flush_wait_cb(disp, display_flush_wait_cb);
    lv_display_add_event_cb(disp, on_display_refr_request, LV_EVENT_REFR_REQUEST, NULL);

    lv_timer_t *refr_timer = lv_display_get_refr_timer(disp);
    if (refr_timer != NULL) {
        lv_timer_set_period(refr_timer, NEARIC_LVGL_FRAME_MS);
    }
    lv_timer_t *anim_timer = lv_anim_get_timer();
    if (anim_timer != NULL) {
        lv_timer_set_period(anim_timer, NEARIC_LVGL_FRAME_MS);
    }

    lv_indev_t *indev = lv_indev_create();
    if (indev == NULL) {
        lv_display_delete(disp);
        lvgl_port_unlock();
        ret = ESP_ERR_NO_MEM;
        goto err;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_mode(indev, LV_INDEV_MODE_TIMER);
    lv_indev_set_display(indev, disp);
    lv_indev_set_read_cb(indev, touch_read_cb);
    lv_timer_t *read_timer = lv_indev_get_read_timer(indev);
    if (read_timer != NULL) {
        lv_timer_set_period(read_timer, NEARIC_LVGL_FRAME_MS);
    }

    s_disp = disp;
    lvgl_port_unlock();

    ESP_LOGI(TAG, "Display port ready (%dx%d, SPI %d MHz, 2x%u-line SRAM DMA, HoldRelease touch)",
             BSP_LCD_H_RES, BSP_LCD_V_RES, CONFIG_NEARIC_BOX3_LCD_SPI_MHZ, (unsigned)NEARIC_BOX3_BAND_LINES);

    if (out_disp != NULL) {
        *out_disp = s_disp;
    }
    return ESP_OK;

err:
    if (s_tp != NULL) {
        if (s_touch_has_irq) {
            (void)esp_lcd_touch_register_interrupt_callback(s_tp, NULL);
            s_touch_has_irq = false;
        }
        (void)esp_lcd_touch_del(s_tp);
        s_tp = NULL;
    }
    if (s_panel != NULL) {
        (void)esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io != NULL) {
        (void)esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    if (spi_ready) {
        (void)spi_bus_free(BSP_LCD_SPI_NUM);
    }
    if (lvgl_started) {
        (void)lvgl_port_deinit();
    }
    free(s_bufs[0]);
    free(s_bufs[1]);
    s_bufs[0] = NULL;
    s_bufs[1] = NULL;
    if (s_dma_done_sem != NULL) {
        vSemaphoreDelete(s_dma_done_sem);
        s_dma_done_sem = NULL;
    }
    return ret;
}

bool nearic_display_port_lock(uint32_t timeout_ms)
{
    return lvgl_port_lock(timeout_ms);
}

void nearic_display_port_unlock(void)
{
    lvgl_port_unlock();
}

esp_err_t nearic_display_port_backlight_on(void)
{
    return bsp_display_backlight_on();
}
