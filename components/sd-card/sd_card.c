/*
 * The SD card (weather-station fork; planning notes: SDCARD.md).
 *
 * A copy of the weather station's readings next to the store, which stays as
 * it is: its flash ring keeps the last ~23 days for the charts, the card
 * keeps everything. A card that dies loses nothing the store doesn't have.
 *
 * One low-priority task, its stack in PSRAM:
 *  - mounts the card ~20 s after the start (Wi-Fi and the UI settled), and
 *    while there's none, or after a failure, tries again every 5 minutes;
 *  - every 30 s compares the store's change counter with its own and copies
 *    the changed slots into the month files, as ws-pull does with the history
 *    API; after each mount, all of them (each slot has a fixed place, so
 *    writing one again is harmless, and a torn record gets repaired);
 *  - a failed write: unmount, an "sd" event, the next try in 5 minutes.
 * Every change of state is an "sd" event in the weather station's log.
 *
 * Month files, by UTC month: /sd/WS/<year>/<month>.BIN, 31 x 96 slots of the
 * store's 24-byte records (readings_slot_t, its CRC included) at fixed
 * places, from the 1st 00:00 UTC on; all zeros (ts 0) is an empty slot.
 * Created at full size, then overwritten in place with plain FatFs writes.
 * The user accepts the power-cut risk to the folder entries (decided
 * 2026-12-01); one folder per year limits it to that year's files.
 *
 * The card: SDMMC 1-bit on CLK GPIO12, CMD GPIO11, D0 GPIO13. Its DAT3 is the
 * helper chip's output 4, already high from upstream's board_detect(), so the
 * card starts in SD mode. Every other data line is "not connected": the S3's
 * default slot config names GPIO 12 and 13 as data lines 2 and 3. FAT32 only
 * (exFAT is off in IDF), formatted on a PC: the display never formats.
 *
 * Internal RAM: one 512-byte DMA bounce buffer, allocated once; ~1 KB in all
 * (measured 2026-12-01). IDF 5.5.5's default would allocate up to 8 KB of
 * internal RAM for every transfer from PSRAM. FATFS's own buffers are in
 * PSRAM (FATFS_ALLOC_PREFER_EXTRAM).
 */
#include "sd_card.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "outdoor_link.h"
#include "readings_store.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sd_card";

#define MOUNT_POINT     "/sd"
#define ROOT_DIR        MOUNT_POINT "/WS"
#define MONTH_SLOTS     (31 * 24 * 3600 / READINGS_SLOT_S)              /* 2,976 */
#define MONTH_BYTES     ((off_t)(MONTH_SLOTS * sizeof(readings_slot_t))) /* 71,424 */
#define RUN_BYTES       4096        /* consecutive records gathered for one write; PSRAM */
#define DMA_BUF_BYTES   512         /* one sector per transfer; internal */
#define START_DELAY_MS  20000
#define CHECK_MS        30000
#define RETRY_US        (5LL * 60 * 1000000)
#define TASK_STACK      6144        /* PSRAM */
#define TASK_PRIORITY   2

_Static_assert(sizeof(readings_slot_t) == 24, "the month files' record");

static SemaphoreHandle_t s_mux;     /* s_info */
static sd_card_info_t s_info;
static sdmmc_card_t *s_card;        /* the task's own, like everything below */
static void *s_dma;
static uint8_t *s_run;
static char s_cursor[READINGS_CURSOR_LEN];
static bool s_ever_mounted;

/* one copy: the open month file and the run of records waiting for it */
typedef struct {
    int fd;
    int year, month;
    off_t run_at;
    size_t run_len;
    uint32_t slots;
    int err;                        /* errno of the failure */
} copy_t;

/* ---- the state ---- */

static void update_space(void)
{
    uint64_t total = 0, free_b = 0;
    if (esp_vfs_fat_info(MOUNT_POINT, &total, &free_b) != ESP_OK) {
        return;
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.total_mb = (uint32_t)(total >> 20);
    s_info.free_mb = (uint32_t)(free_b >> 20);
    xSemaphoreGive(s_mux);
}

/* a new state; when it differs from the old one, an event says so */
static void set_state(sd_card_state_t st, const char *why)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    const sd_card_state_t before = s_info.state;
    s_info.state = st;
    strlcpy(s_info.why, why != NULL ? why : "", sizeof(s_info.why));
    const uint32_t gb10 = (uint32_t)(((uint64_t)s_info.free_mb * 10 + 512) / 1024);   /* tenths, rounded */
    xSemaphoreGive(s_mux);
    if (st == before) {
        return;
    }
    char text[128];
    switch (st) {
    case SD_CARD_OK:
        snprintf(text, sizeof(text), "%s: %lu.%lu GB free%s", s_ever_mounted ? "SD card back" : "SD card ready",
                 (unsigned long)(gb10 / 10), (unsigned long)(gb10 % 10),
                 s_ever_mounted ? ", copying the readings again" : "");
        break;
    case SD_CARD_NONE:
        snprintf(text, sizeof(text), "no SD card");
        break;
    case SD_CARD_UNREADABLE:
        snprintf(text, sizeof(text), "SD card can't be used (%s): it needs FAT32, formatted on a PC", why);
        break;
    case SD_CARD_FAILED:
        snprintf(text, sizeof(text), "SD card failed (%s): trying again every 5 min", why);
        break;
    default:
        return;
    }
    ESP_LOGI(TAG, "%s", text);
    outdoor_link_event("sd", text);
}

/* ---- mounting ---- */

static bool try_mount(void)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_DEINIT_ARG;
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;                /* 20 MHz */
    host.dma_aligned_buffer = s_dma;
    host.unaligned_multi_block_rw_max_chunk_size = DMA_BUF_BYTES / 512;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = GPIO_NUM_12;
    slot.cmd = GPIO_NUM_11;
    slot.d0 = GPIO_NUM_13;
    slot.d1 = slot.d2 = slot.d3 = GPIO_NUM_NC;
    slot.d4 = slot.d5 = slot.d6 = slot.d7 = GPIO_NUM_NC;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    const esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = false,   /* never: the card is formatted on a PC */
        .max_files = 2,
        .allocation_unit_size = 0,
    };
    const esp_err_t err = esp_vfs_fat_sdmmc_mount(MOUNT_POINT, &host, &slot, &cfg, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        if (err == ESP_ERR_TIMEOUT) {
            set_state(SD_CARD_NONE, NULL);
        } else {
            set_state(SD_CARD_UNREADABLE, err == ESP_FAIL ? "no FAT32 file system" : esp_err_to_name(err));
        }
        return false;
    }
    if (mkdir(ROOT_DIR, 0755) != 0 && errno != EEXIST) {
        char why[32];
        snprintf(why, sizeof(why), "folder: error %d", errno);
        esp_vfs_fat_sdcard_unmount(MOUNT_POINT, s_card);
        s_card = NULL;
        set_state(SD_CARD_FAILED, why);
        return false;
    }
    ESP_LOGI(TAG, "%s, %lu MB, %d kHz", s_card->cid.name, (unsigned long)((uint64_t)s_card->csd.capacity *
             s_card->csd.sector_size >> 20), s_card->real_freq_khz);
    s_cursor[0] = '\0';                    /* everything the store has, again */
    update_space();
    set_state(SD_CARD_OK, NULL);
    s_ever_mounted = true;
    return true;
}

static void fail(int err)
{
    char why[32];
    snprintf(why, sizeof(why), "write error %d", err);
    esp_vfs_fat_sdcard_unmount(MOUNT_POINT, s_card);
    s_card = NULL;
    set_state(SD_CARD_FAILED, why);
}

/* ---- copying ---- */

static bool flush_run(copy_t *c)
{
    if (c->run_len == 0) {
        return true;
    }
    if (lseek(c->fd, c->run_at, SEEK_SET) != c->run_at || write(c->fd, s_run, c->run_len) != (ssize_t)c->run_len) {
        c->err = errno;
        return false;
    }
    c->run_len = 0;
    return true;
}

static bool close_month(copy_t *c)
{
    if (c->fd < 0) {
        return true;
    }
    bool ok = flush_run(c);
    if (ok && fsync(c->fd) != 0) {
        c->err = errno;
        ok = false;
    }
    if (close(c->fd) != 0 && ok) {
        c->err = errno;
        ok = false;
    }
    c->fd = -1;
    return ok;
}

/* Opens the month's file; a new one, or one cut short by a power cut, grows
 * to full size with empty (zero) slots. The run is empty here. */
static bool open_month(copy_t *c, int year, int month)
{
    char path[32];
    snprintf(path, sizeof(path), ROOT_DIR "/%04d", year);
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        c->err = errno;
        return false;
    }
    snprintf(path, sizeof(path), ROOT_DIR "/%04d/%02d.BIN", year, month);
    const int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        c->err = errno;
        return false;
    }
    off_t at = lseek(fd, 0, SEEK_END);
    if (at < 0) {
        c->err = errno;
        close(fd);
        return false;
    }
    if (at < MONTH_BYTES) {
        memset(s_run, 0, RUN_BYTES);
        while (at < MONTH_BYTES) {
            const size_t n = MIN((size_t)RUN_BYTES, (size_t)(MONTH_BYTES - at));
            if (write(fd, s_run, n) != (ssize_t)n) {
                c->err = errno;
                close(fd);
                return false;
            }
            at += n;
        }
    }
    c->fd = fd;
    c->year = year;
    c->month = month;
    c->run_len = 0;
    return true;
}

/* readings_store_changed()'s callback: oldest first, so consecutive slots
 * gather into one write */
static bool copy_slot(const readings_slot_t *s, void *ctx)
{
    copy_t *c = ctx;
    const time_t t = s->ts;
    struct tm tm;
    gmtime_r(&t, &tm);
    const int year = tm.tm_year + 1900, month = tm.tm_mon + 1;
    const off_t at = (off_t)(((tm.tm_mday - 1) * 24 + tm.tm_hour) * 4 + tm.tm_min / 15) * (off_t)sizeof(*s);
    if (c->fd < 0 || year != c->year || month != c->month) {
        if (!close_month(c) || !open_month(c, year, month)) {
            return false;
        }
    }
    if (c->run_len > 0 && (at != c->run_at + (off_t)c->run_len || c->run_len + sizeof(*s) > RUN_BYTES)) {
        if (!flush_run(c)) {
            return false;
        }
    }
    if (c->run_len == 0) {
        c->run_at = at;
    }
    memcpy(s_run + c->run_len, s, sizeof(*s));
    c->run_len += sizeof(*s);
    c->slots++;
    return true;
}

/* the slots changed since the last copy; false with *err on a failed write */
static bool copy_changes(int *err)
{
    char now[READINGS_CURSOR_LEN];
    readings_store_cursor(now);            /* before the slots: one that changes meanwhile comes again next time */
    if (strcmp(now, s_cursor) == 0) {
        return true;
    }
    const bool all = s_cursor[0] == '\0';
    copy_t c = { .fd = -1 };
    const int64_t t0 = esp_timer_get_time();
    const bool walked = readings_store_changed(s_cursor, 0, copy_slot, &c);
    const bool closed = close_month(&c);
    if (!walked || !closed) {
        *err = c.err;
        return false;
    }
    if (all || c.slots > 0) {
        ESP_LOGI(TAG, "%lu slot%s copied%s in %lld ms", (unsigned long)c.slots, c.slots == 1 ? "" : "s",
                 all ? " (everything the store has)" : "", (esp_timer_get_time() - t0) / 1000);
    }
    strlcpy(s_cursor, now, sizeof(s_cursor));
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.copied_us = esp_timer_get_time();
    xSemaphoreGive(s_mux);
    update_space();
    return true;
}

/* ---- the task ---- */

static void sd_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(START_DELAY_MS));
    s_dma = heap_caps_malloc(DMA_BUF_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_run = heap_caps_malloc(RUN_BYTES, MALLOC_CAP_SPIRAM);
    if (s_dma == NULL || s_run == NULL) {
        ESP_LOGE(TAG, "no memory for the buffers");
        set_state(SD_CARD_FAILED, "no memory");
        vTaskDeleteWithCaps(NULL);
        return;
    }
    int64_t next_try = 0;
    for (;;) {
        if (s_card == NULL && esp_timer_get_time() >= next_try) {
            if (!try_mount()) {
                next_try = esp_timer_get_time() + RETRY_US;
            }
        }
        if (s_card != NULL) {
            int err = 0;
            if (!copy_changes(&err)) {
                fail(err);
                next_try = esp_timer_get_time() + RETRY_US;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(CHECK_MS));
    }
}

void sd_card_start(void)
{
    s_mux = xSemaphoreCreateMutex();
    if (s_mux == NULL ||
        xTaskCreateWithCaps(sd_task, "sd_card", TASK_STACK, NULL, TASK_PRIORITY, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "not started: no memory");
    }
}

void sd_card_info(sd_card_info_t *out)
{
    if (s_mux == NULL) {
        memset(out, 0, sizeof(*out));      /* SD_CARD_STARTING */
        return;
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    *out = s_info;
    xSemaphoreGive(s_mux);
}
