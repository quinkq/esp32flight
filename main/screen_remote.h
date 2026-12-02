/*
 * Remote taps (weather-station fork): a second LVGL pointer next to the touch
 * panel, pressed from the web page /screen (a click on the screenshot).
 */
#pragma once

#include <stdbool.h>

/* Once, after ui_init(), with the LVGL lock held. */
void screen_remote_init(void);

/* A tap at (x, y), screen pixels as in /screen.bmp. Any task. False when
 * it's off the screen or the pointer isn't set up. */
bool screen_remote_tap(int x, int y);
