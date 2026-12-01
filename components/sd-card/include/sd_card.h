/*
 * The SD card (weather-station fork): a copy of the weather station's
 * readings, kept for good, next to the store and its ~23 days in flash,
 * which stay as they are. Details in sd_card.c.
 */
#pragma once

#include <stdint.h>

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
} sd_card_info_t;

/* Once at boot, after readings_store_init(): starts its own low-priority
 * task, which mounts the card ~20 s later. */
void sd_card_start(void);

/* A copy of the current state. Any task. */
void sd_card_info(sd_card_info_t *out);
