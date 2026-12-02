/*
 * Remote taps (weather-station fork; the user's idea, 2026-12-01): a second
 * LVGL pointer next to the touch panel, pressed from the web page /screen,
 * where a click on the screenshot taps the display at that spot. Upstream's
 * touch code stays as it is.
 *
 * A tap holds the pointer down for TAP_MS: LVGL reads it every ~30 ms, so it
 * sees a press and then a release at the same spot (a click), well short of
 * a long press. Like a finger, it counts as activity: it wakes the screen
 * from the screensaver or dimming.
 */
#include "screen_remote.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "lvgl.h"
#include "waveshare_rgb_lcd_port.h"

#define TAP_MS 120

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static int16_t s_x, s_y;
static int64_t s_until_us;              /* pressed until then */
static bool s_ready;

static void read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    portENTER_CRITICAL(&s_lock);
    const bool pressed = esp_timer_get_time() < s_until_us;
    data->point.x = s_x;
    data->point.y = s_y;
    portEXIT_CRITICAL(&s_lock);
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void screen_remote_init(void)
{
    static lv_indev_drv_t drv;
    lv_indev_drv_init(&drv);
    drv.type = LV_INDEV_TYPE_POINTER;
    drv.read_cb = read_cb;
    s_ready = lv_indev_drv_register(&drv) != NULL;
}

bool screen_remote_tap(int x, int y)
{
    int w = 0, h = 0;
    waveshare_lcd_get_res(&w, &h);
    if (!s_ready || x < 0 || y < 0 || x >= w || y >= h) {
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    s_x = (int16_t)x;
    s_y = (int16_t)y;
    s_until_us = esp_timer_get_time() + TAP_MS * 1000;
    portEXIT_CRITICAL(&s_lock);
    return true;
}
