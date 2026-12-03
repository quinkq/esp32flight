/*
 * The SD card (weather-station fork): a copy of the weather station's
 * readings, kept for good, next to the store and its ~23 days in flash,
 * which stay as they are; the event log; and, while switched on, the serial
 * log. Details in sd_card.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "readings_store.h"

/* The event log on the card: one file per year (UTC), lines as in /assets
 * (unix time, kind, text, tab-separated). */
#define SD_CARD_EVENTS_FMT  "/sd/WS/%04d/EVENTS.TSV"

/* The serial log on the card: numbered files, a new one every hour of uptime
 * and at every start; the newest SD_CARD_LOG_KEEP (~24 hours) are kept. */
#define SD_CARD_LOG_KEEP    25

typedef enum {
    SD_CARD_STARTING,   /* not tried yet: ~20 s after the start */
    SD_CARD_NONE,       /* no card answers */
    SD_CARD_UNREADABLE, /* a card, but it can't be used (no FAT32 file system, ...): see why */
    SD_CARD_OK,         /* mounted; the readings are copied to it */
    SD_CARD_FAILED,     /* a write failed: unmounted, tried again every 5 min; see why */
} sd_card_state_t;

typedef struct {
    sd_card_state_t state;
    uint32_t free_mb, total_mb;         /* SD_CARD_OK */
    int64_t  copied_us;                 /* esp_timer time of the last copy into the card; 0: none since the start */
    char     why[48];                   /* SD_CARD_UNREADABLE, SD_CARD_FAILED */
    uint32_t data_gen;                  /* goes up each time the card's weather data is cleared */
    bool     clear_pending;             /* asked to clear, the card not mounted yet */
    /* the serial log */
    bool     log_on;
    uint32_t log_files;
    uint64_t log_bytes;
    uint32_t log_dropped;               /* lines lost since the start: no card, or the log came too fast */
} sd_card_info_t;

/* Once at boot, right after nvs_flash_init(): starts capturing the serial
 * log if it's switched on, so a restart's first lines are in it too. */
void sd_card_log_early(void);

/* Once at boot, after readings_store_init() and before outdoor_link_start():
 * starts its own low-priority task, which mounts the card ~20 s later and
 * takes over the event log's file work from the link task. */
void sd_card_start(void);

/* A copy of the current state. Any task. */
void sd_card_info(sd_card_info_t *out);

/* "Clear weather data", after readings_store_clear() and
 * outdoor_link_events_clear(): the event log's files in /assets go at the
 * task's next tick (within 5 s), the card's month files and event logs as
 * soon as it's mounted (now, or when it's back, unless the display restarts
 * first). The serial log stays. Any task. */
void sd_card_clear(void);

/* The serial log's switch, from the web page: saved, so it stays on across
 * restarts until switched off. Switching it on starts afresh (the old files
 * go); switching it off keeps the files for reading. */
esp_err_t sd_card_log_set(bool on);

/* The card's copies of the readings, oldest first, to fn (any task; fn
 * returning false stops it), each checked (CRC, its place in the file).
 *  - sd_card_month(): one UTC month. ESP_ERR_INVALID_STATE: no card;
 *    ESP_ERR_NOT_FOUND: nothing on the card for that month; ESP_FAIL: a read
 *    failed or fn stopped.
 *  - sd_card_slots(): those with since < ts < before, across months (none
 *    there: skipped). */
bool sd_card_has_month(int year, int month);
esp_err_t sd_card_month(int year, int month, readings_fn fn, void *ctx);
esp_err_t sd_card_slots(uint32_t since, uint32_t before, readings_fn fn, void *ctx);

/* The serial log's files, oldest first: their numbers, at most max. */
size_t sd_card_log_files(uint32_t *seq, size_t max);
void sd_card_log_path(uint32_t seq, char *out, size_t n);
