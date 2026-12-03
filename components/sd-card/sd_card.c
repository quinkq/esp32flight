/*
 * The SD card (weather-station fork; planning notes: SDCARD.md).
 *
 * Three things, all written by one low-priority task (its stack in PSRAM), so
 * no other task ever waits for a file system:
 *
 *  1. A copy of the weather station's readings, next to the store, which
 *     stays as it is: its flash ring keeps the last ~23 days for the charts,
 *     the card keeps everything. A card that dies loses nothing the store
 *     doesn't have. Every 30 s the task compares the store's change counter
 *     with its own and copies the changed slots into the month files, as
 *     ws-pull does with the history API; after each mount, all of them (each
 *     slot has a fixed place, so writing one again is harmless, and a torn
 *     record gets repaired).
 *     Month files, by UTC month: /sd/WS/<year>/<month>.BIN, 31 x 96 slots of
 *     the store's 24-byte records (readings_slot_t, its CRC included) at
 *     fixed places, from the 1st 00:00 UTC on; all zeros (ts 0) is an empty
 *     slot. Created at full size, then overwritten in place with plain FatFs
 *     writes (the user accepts the power-cut risk to the folder entries,
 *     2026-12-01; one folder per year limits it to that year's files).
 *
 *  2. The event log. The link task hands its file work over
 *     (outdoor_link_io_elsewhere()): every 5 s this task writes the pending
 *     events to /sd/WS/<year>/EVENTS.TSV, or to /assets/outdoor.tsv while
 *     there's no card, and checks the free space in /assets.
 *
 *  3. The serial log, while switched on from the web page (saved in NVS, so
 *     it stays on across restarts until switched off; the user, 2026-12-01).
 *     Every log line also goes into a 32 KB ring in PSRAM
 *     (esp_log_set_vprintf()), and every 5 s this task moves it into
 *     /sd/WS/LOG/<n>.TXT: a new file every hour of uptime and at every start,
 *     the newest 25 (~24 hours) kept. Lines that don't fit (no card, a burst)
 *     are counted, and the file says how many went missing.
 *
 * Every change of the card's state is an "sd" event. No card, an unusable
 * card or a failed write: the display carries on, and a new try follows every
 * 5 minutes.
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
 * PSRAM (FATFS_ALLOC_PREFER_EXTRAM), and so are this task's.
 */
#include "sd_card.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "outdoor_link.h"
#include "readings_store.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sd_card";

#define MOUNT_POINT      "/sd"
#define ROOT_DIR         MOUNT_POINT "/WS"
#define LOG_DIR          ROOT_DIR "/LOG"
#define MONTH_SLOTS      (31 * 24 * 3600 / READINGS_SLOT_S)              /* 2,976 */
#define MONTH_BYTES      ((off_t)(MONTH_SLOTS * sizeof(readings_slot_t))) /* 71,424 */
#define RUN_BYTES        4096        /* records gathered for one write, and the log's writes; PSRAM */
#define DMA_BUF_BYTES    512         /* one sector per transfer; internal */
#define START_DELAY_MS   20000
#define TICK_MS          5000        /* the events and the serial log */
#define COPY_EVERY       6           /* ticks: the readings every 30 s */
#define RETRY_US         (5LL * 60 * 1000000)
#define TASK_STACK       6144        /* PSRAM */
#define TASK_PRIORITY    2
#define LOG_RING_BYTES   (32 * 1024) /* PSRAM: a minute or two of a busy log */
#define LOG_LINE         200         /* longer lines are cut */
#define LOG_TAKE         512         /* bytes copied per hold of the ring's lock */
#define LOG_FILE_US      (3600LL * 1000000)
#define CLOCK_VALID_FROM 1767225600  /* 2026-01-01: earlier means no time yet */
#define NVS_NS           "sd_card"
#define NVS_LOG_ON       "log_on"

_Static_assert(sizeof(readings_slot_t) == 24, "the month files' record");

static SemaphoreHandle_t s_mux;      /* s_info */
static sd_card_info_t s_info;

/* the task's own */
static sdmmc_card_t *s_card;
static void *s_dma;
static uint8_t *s_run;
static char s_cursor[READINGS_CURSOR_LEN];
static bool s_ever_mounted;
static int s_events_year;            /* its folder exists on the card */
static int s_log_fd = -1;
static uint32_t s_log_seq;           /* the open (or last) file's number; 0: look it up */
static int64_t s_log_opened_us;
static bool s_log_started;           /* a log file was opened since the start */
static uint32_t s_log_noted;         /* dropped lines the file already mentions */

/* the serial log's capture: any task, the ring under s_ring_lock (a few
 * microseconds at a time: the panel needs its interrupts) */
static portMUX_TYPE s_ring_lock = portMUX_INITIALIZER_UNLOCKED;
static char *s_ring;                 /* LOG_RING_BYTES, PSRAM */
static size_t s_ring_head, s_ring_len;
static uint32_t s_ring_dropped;
static vprintf_like_t s_prev_vprintf;
static volatile bool s_clear_assets, s_clear_card;   /* "Clear weather data" asked for */
static volatile bool s_capture;      /* lines go into the ring */
static volatile bool s_log_wanted;   /* the switch */
static volatile bool s_log_fresh;    /* just switched on: the old files go */

/* one copy of readings: the open month file and the run of records for it */
typedef struct {
    int fd;
    int year, month;
    off_t run_at;
    size_t run_len;
    uint32_t slots;
    int err;                         /* errno of the failure */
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

/* ---- the serial log's capture ---- */

static void ring_put(const char *p, size_t n)
{
    portENTER_CRITICAL_SAFE(&s_ring_lock);
    if (LOG_RING_BYTES - s_ring_len < n) {
        s_ring_dropped++;
    } else {
        const size_t first = MIN(n, LOG_RING_BYTES - s_ring_head);
        memcpy(s_ring + s_ring_head, p, first);
        memcpy(s_ring, p + first, n - first);
        s_ring_head = (s_ring_head + n) % LOG_RING_BYTES;
        s_ring_len += n;
    }
    portEXIT_CRITICAL_SAFE(&s_ring_lock);
}

static size_t ring_take(char *out, size_t max)
{
    portENTER_CRITICAL_SAFE(&s_ring_lock);
    const size_t n = MIN(max, s_ring_len);
    const size_t tail = (s_ring_head + LOG_RING_BYTES - s_ring_len) % LOG_RING_BYTES;
    const size_t first = MIN(n, LOG_RING_BYTES - tail);
    if (n > 0) {
        memcpy(out, s_ring + tail, first);
        memcpy(out + first, s_ring, n - first);
        s_ring_len -= n;
    }
    portEXIT_CRITICAL_SAFE(&s_ring_lock);
    return n;
}

static size_t ring_len(void)
{
    portENTER_CRITICAL_SAFE(&s_ring_lock);
    const size_t n = s_ring_len;
    portEXIT_CRITICAL_SAFE(&s_ring_lock);
    return n;
}

static uint32_t ring_dropped(void)
{
    portENTER_CRITICAL_SAFE(&s_ring_lock);
    const uint32_t n = s_ring_dropped;
    portEXIT_CRITICAL_SAFE(&s_ring_lock);
    return n;
}

/* every log line, in the task that logs it: a copy into the ring, then the
 * serial output as before. Small and quick: any task's stack. */
static int log_vprintf(const char *fmt, va_list ap)
{
    if (s_capture && s_ring != NULL) {
        char line[LOG_LINE];
        va_list copy;
        va_copy(copy, ap);
        int n = vsnprintf(line, sizeof(line), fmt, copy);
        va_end(copy);
        if (n > 0) {
            if (n >= (int)sizeof(line)) {
                n = sizeof(line) - 1;
                line[n - 1] = '\n';
            }
            ring_put(line, (size_t)n);
        }
    }
    const vprintf_like_t prev = s_prev_vprintf;
    return prev != NULL ? prev(fmt, ap) : vprintf(fmt, ap);
}

static bool start_capture(void)
{
    if (s_ring == NULL) {
        s_ring = heap_caps_malloc(LOG_RING_BYTES, MALLOC_CAP_SPIRAM);
        if (s_ring == NULL) {
            return false;
        }
    }
    if (s_prev_vprintf == NULL) {
        s_prev_vprintf = esp_log_set_vprintf(log_vprintf);
    }
    s_capture = true;
    return true;
}

static bool flag_get(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, NVS_LOG_ON, &v);
        nvs_close(h);
    }
    return v != 0;
}

static esp_err_t flag_set(bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_LOG_ON, on ? 1 : 0);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err;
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
        .max_files = 4,                    /* a month file, the log, the events, a web reader */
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
    s_events_year = 0;
    s_log_seq = 0;
    update_space();
    set_state(SD_CARD_OK, NULL);
    s_ever_mounted = true;
    return true;
}

static void fail(int err)
{
    char why[32];
    snprintf(why, sizeof(why), "write error %d", err);
    if (s_log_fd >= 0) {
        close(s_log_fd);
        s_log_fd = -1;
    }
    esp_vfs_fat_sdcard_unmount(MOUNT_POINT, s_card);
    s_card = NULL;
    set_state(SD_CARD_FAILED, why);
}

/* ---- 1. the readings ---- */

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

/* "Clear weather data" on the card: every year's month files and event log
 * (the serial log in LOG stays); empty year folders go too */
static void clear_card(void)
{
    int years[32], ny = 0;
    unsigned files = 0;
    DIR *d = opendir(ROOT_DIR);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && ny < (int)(sizeof(years) / sizeof(years[0]))) {
            char *end;
            const long y = strtol(e->d_name, &end, 10);
            if (end != e->d_name && *end == '\0' && y >= 2000 && y <= 2200) {
                years[ny++] = (int)y;
            }
        }
        closedir(d);
    }
    for (int i = 0; i < ny; i++) {
        char dir[24], path[40], names[16][13];
        int nn = 0;
        snprintf(dir, sizeof(dir), ROOT_DIR "/%04d", years[i]);
        DIR *yd = opendir(dir);
        if (yd == NULL) {
            continue;
        }
        struct dirent *e;
        while ((e = readdir(yd)) != NULL && nn < 16) {
            const size_t len = strlen(e->d_name);
            if ((len > 4 && strcmp(e->d_name + len - 4, ".BIN") == 0) || strcmp(e->d_name, "EVENTS.TSV") == 0) {
                strlcpy(names[nn++], e->d_name, sizeof(names[0]));
            }
        }
        closedir(yd);
        for (int k = 0; k < nn; k++) {
            snprintf(path, sizeof(path), "%s/%s", dir, names[k]);
            files += unlink(path) == 0;
        }
        rmdir(dir);                        /* only when empty */
    }
    s_cursor[0] = '\0';                    /* the store's (now empty) contents from scratch */
    s_events_year = 0;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.data_gen++;
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "weather data cleared on the card: %u files", files);
}

/* ---- 2. the event log ---- */

static void events_io(void)
{
    if (s_card == NULL) {
        outdoor_link_io(NULL);             /* /assets, as without a card */
        return;
    }
    const time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    const int year = tm.tm_year + 1900;
    char path[40];
    if (year != s_events_year) {
        snprintf(path, sizeof(path), ROOT_DIR "/%04d", year);
        if (mkdir(path, 0755) == 0 || errno == EEXIST) {
            s_events_year = year;
        }
    }
    snprintf(path, sizeof(path), SD_CARD_EVENTS_FMT, year);
    outdoor_link_io(path);
}

/* ---- 3. the serial log's files ---- */

void sd_card_log_path(uint32_t seq, char *out, size_t n)
{
    snprintf(out, n, LOG_DIR "/%08lu.TXT", (unsigned long)seq);
}

/* a log file's number from its name; 0: not one */
static uint32_t seq_of(const char *name)
{
    char *end;
    const unsigned long seq = strtoul(name, &end, 10);
    return end != name && strcmp(end, ".TXT") == 0 ? (uint32_t)seq : 0;
}

/* The log files: deletes those numbered up to delete_upto, counts the rest;
 * returns the newest number. */
static uint32_t log_scan(uint32_t delete_upto, uint32_t *count, uint64_t *bytes)
{
    uint32_t newest = 0, n = 0;
    uint64_t total = 0;
    DIR *d = opendir(LOG_DIR);
    if (d != NULL) {
        char path[40];
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            const uint32_t seq = seq_of(e->d_name);
            if (seq == 0) {
                continue;
            }
            sd_card_log_path(seq, path, sizeof(path));
            if (seq <= delete_upto) {
                unlink(path);
                continue;
            }
            struct stat st;
            if (stat(path, &st) == 0) {
                total += (uint64_t)st.st_size;
            }
            n++;
            newest = MAX(newest, seq);
        }
        closedir(d);
    }
    if (count != NULL) {
        *count = n;
    }
    if (bytes != NULL) {
        *bytes = total;
    }
    return newest;
}

static void log_close(void)
{
    if (s_log_fd >= 0) {
        fsync(s_log_fd);
        close(s_log_fd);
        s_log_fd = -1;
    }
}

static bool log_open_next(int *err)
{
    if (mkdir(LOG_DIR, 0755) != 0 && errno != EEXIST) {
        *err = errno;
        return false;
    }
    if (s_log_seq == 0) {
        s_log_seq = log_scan(0, NULL, NULL);   /* carry on after the newest on the card */
    }
    s_log_seq++;
    char path[40];
    sd_card_log_path(s_log_seq, path, sizeof(path));
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        *err = errno;
        return false;
    }
    s_log_fd = fd;
    s_log_opened_us = esp_timer_get_time();

    char line[240], when[40] = "time not set yet";
    const time_t now = time(NULL);
    if (now >= CLOCK_VALID_FROM) {
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S %Z", &tm);
    }
    int n = snprintf(line, sizeof(line), "=== display log %lu: %s, uptime %lld s", (unsigned long)s_log_seq,
                     when, (long long)(s_log_opened_us / 1000000));
    if (!s_log_started) {
        n += snprintf(line + n, sizeof(line) - n, ", started by reset reason %d "
                      "(1 power-on, 3 software, 4 panic, 5 int_wdt, 6 task_wdt, 7 other_wdt, 9 brownout)",
                      (int)esp_reset_reason());
    }
    n += snprintf(line + n, sizeof(line) - n, " ===\n");
    n = MIN(n, (int)sizeof(line) - 1);
    if (write(fd, line, n) != n) {
        *err = errno;
        return false;
    }
    s_log_started = true;

    uint32_t files = 0;
    uint64_t bytes = 0;
    log_scan(s_log_seq > SD_CARD_LOG_KEEP ? s_log_seq - SD_CARD_LOG_KEEP : 0, &files, &bytes);
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.log_files = files;
    s_info.log_bytes = bytes + (uint64_t)n;
    xSemaphoreGive(s_mux);
    return true;
}

/* the log's lines from the ring into the current file; false with *err on a
 * failed write */
static bool log_drain(int *err)
{
    if (s_log_fresh) {                     /* just switched on: start afresh */
        s_log_fresh = false;
        log_close();
        uint32_t files = 0;
        uint64_t bytes = 0;
        log_scan(UINT32_MAX, &files, &bytes);
        s_log_seq = 0;
        s_log_noted = ring_dropped();
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_info.log_files = files;
        s_info.log_bytes = bytes;
        xSemaphoreGive(s_mux);
    }
    if (ring_len() == 0) {
        if (!s_capture) {
            log_close();                   /* switched off: the file closes once the rest is in */
        }
        return true;
    }
    if (s_log_fd < 0 || esp_timer_get_time() - s_log_opened_us >= LOG_FILE_US) {
        log_close();
        if (!log_open_next(err)) {
            return false;
        }
    }
    size_t total = 0;
    const uint32_t dropped = ring_dropped();
    if (dropped != s_log_noted) {
        char note[120];
        const int n = snprintf(note, sizeof(note), "--- %lu lines missing here: no card, or the log came "
                               "faster than the card took it ---\n", (unsigned long)(dropped - s_log_noted));
        if (write(s_log_fd, note, n) != n) {
            *err = errno;
            return false;
        }
        s_log_noted = dropped;
        total += n;
    }
    size_t len = 0;
    for (;;) {
        const size_t n = total + len < LOG_RING_BYTES ? ring_take((char *)s_run + len, MIN(LOG_TAKE, RUN_BYTES - len)) : 0;
        len += n;
        if (len > 0 && (len == RUN_BYTES || n == 0)) {
            if (write(s_log_fd, s_run, len) != (ssize_t)len) {
                *err = errno;
                return false;
            }
            total += len;
            len = 0;
        }
        if (n == 0) {
            break;
        }
    }
    if (fsync(s_log_fd) != 0) {
        *err = errno;
        return false;
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.log_bytes += total;
    xSemaphoreGive(s_mux);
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
        outdoor_link_io_elsewhere(false);  /* the link task writes the events again */
        set_state(SD_CARD_FAILED, "no memory");
        vTaskDeleteWithCaps(NULL);
        return;
    }
    int64_t next_try = 0;
    for (uint32_t tick = 0;; tick++) {
        if (s_card == NULL && esp_timer_get_time() >= next_try) {
            if (!try_mount()) {
                next_try = esp_timer_get_time() + RETRY_US;
            }
        }
        if (s_clear_assets) {              /* "Clear weather data": the event log's files here */
            s_clear_assets = false;
            unlink(OUTDOOR_LOG_PATH);
            unlink(OUTDOOR_LOG_OLD_PATH);
        }
        if (s_card != NULL && s_clear_card) {
            s_clear_card = false;
            clear_card();
        }
        int err = 0;
        if (s_card != NULL && (tick % COPY_EVERY == 0 || s_cursor[0] == '\0') && !copy_changes(&err)) {
            fail(err);
            next_try = esp_timer_get_time() + RETRY_US;
        }
        if (s_card != NULL && !log_drain(&err)) {
            fail(err);
            next_try = esp_timer_get_time() + RETRY_US;
        }
        events_io();
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }
}

/* ---- reading the readings back (the web server's task) ---- */

#define READ_SLOTS 96                       /* records per read: one day */

/* a ts's place in its month file; -1 when it isn't in that month or off the grid */
static int place_of(uint32_t ts, int year, int month)
{
    const time_t t = ts;
    struct tm tm;
    gmtime_r(&t, &tm);
    if (tm.tm_year + 1900 != year || tm.tm_mon + 1 != month || tm.tm_sec != 0 || tm.tm_min % 15 != 0) {
        return -1;
    }
    return ((tm.tm_mday - 1) * 24 + tm.tm_hour) * 4 + tm.tm_min / 15;
}

static esp_err_t read_month(int year, int month, uint32_t since, uint32_t before, readings_fn fn, void *ctx)
{
    char path[32];
    snprintf(path, sizeof(path), ROOT_DIR "/%04d/%02d.BIN", year, month);
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    readings_slot_t *buf = heap_caps_malloc(READ_SLOTS * sizeof(*buf), MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        close(fd);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    for (int place = 0; err == ESP_OK && place < MONTH_SLOTS;) {
        const ssize_t got = read(fd, buf, READ_SLOTS * sizeof(*buf));
        if (got < 0) {
            err = ESP_FAIL;
            break;
        }
        const int n = (int)(got / (ssize_t)sizeof(*buf));
        if (n == 0) {
            break;                          /* a file cut short by a power cut */
        }
        for (int i = 0; i < n; i++, place++) {
            const readings_slot_t *s = &buf[i];
            if (s->ts > since && s->ts < before && readings_store_slot_ok(s) &&
                place_of(s->ts, year, month) == place && !fn(s, ctx)) {
                err = ESP_FAIL;
                break;
            }
        }
    }
    free(buf);
    close(fd);
    return err;
}

bool sd_card_has_month(int year, int month)
{
    sd_card_info_t info;
    sd_card_info(&info);
    char path[32];
    snprintf(path, sizeof(path), ROOT_DIR "/%04d/%02d.BIN", year, month);
    struct stat st;
    return info.state == SD_CARD_OK && stat(path, &st) == 0;
}

esp_err_t sd_card_month(int year, int month, readings_fn fn, void *ctx)
{
    sd_card_info_t info;
    sd_card_info(&info);
    if (info.state != SD_CARD_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    return read_month(year, month, 0, UINT32_MAX, fn, ctx);
}

esp_err_t sd_card_slots(uint32_t since, uint32_t before, readings_fn fn, void *ctx)
{
    sd_card_info_t info;
    sd_card_info(&info);
    if (info.state != SD_CARD_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    if (before <= since) {
        return ESP_OK;
    }
    struct tm tm;
    time_t t = since;
    gmtime_r(&t, &tm);
    int year = tm.tm_year + 1900, month = tm.tm_mon + 1;
    t = before;
    gmtime_r(&t, &tm);
    const int last = (tm.tm_year + 1900) * 12 + tm.tm_mon;
    while (year * 12 + month - 1 <= last) {
        const esp_err_t err = read_month(year, month, since, before, fn, ctx);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            return err;
        }
        if (++month > 12) {
            month = 1;
            year++;
        }
    }
    return ESP_OK;
}

/* ---- the interface ---- */

void sd_card_log_early(void)
{
    s_log_wanted = flag_get();
    if (s_log_wanted && !start_capture()) {
        ESP_LOGW(TAG, "no memory for the serial log's buffer");
    }
}

void sd_card_start(void)
{
    s_mux = xSemaphoreCreateMutex();
    if (s_mux == NULL ||
        xTaskCreateWithCaps(sd_task, "sd_card", TASK_STACK, NULL, TASK_PRIORITY, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "not started: no memory");
        return;
    }
    outdoor_link_io_elsewhere(true);       /* from now on this task writes the event log */
}

void sd_card_info(sd_card_info_t *out)
{
    if (s_mux == NULL) {
        memset(out, 0, sizeof(*out));      /* SD_CARD_STARTING */
    } else {
        xSemaphoreTake(s_mux, portMAX_DELAY);
        *out = s_info;
        xSemaphoreGive(s_mux);
    }
    out->log_on = s_log_wanted;
    out->log_dropped = ring_dropped();
    out->clear_pending = s_clear_card;
}

void sd_card_clear(void)
{
    s_clear_card = true;
    s_clear_assets = true;
}

esp_err_t sd_card_log_set(bool on)
{
    const esp_err_t err = flag_set(on);
    if (err != ESP_OK) {
        return err;
    }
    if (on) {
        if (!s_log_wanted) {
            s_log_fresh = true;            /* before the capture starts, so no line lands in an old file */
        }
        if (!start_capture()) {
            return ESP_ERR_NO_MEM;
        }
    } else {
        s_capture = false;
    }
    s_log_wanted = on;
    ESP_LOGI(TAG, "serial log on the SD card: %s", on ? "on" : "off");
    return ESP_OK;
}

size_t sd_card_log_files(uint32_t *seq, size_t max)
{
    sd_card_info_t info;
    sd_card_info(&info);
    if (info.state != SD_CARD_OK || max == 0) {
        return 0;
    }
    uint32_t found[2 * SD_CARD_LOG_KEEP];
    size_t n = 0;
    DIR *d = opendir(LOG_DIR);
    if (d == NULL) {
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < sizeof(found) / sizeof(found[0])) {
        const uint32_t s = seq_of(e->d_name);
        if (s != 0) {
            found[n++] = s;
        }
    }
    closedir(d);
    for (size_t i = 1; i < n; i++) {       /* oldest first */
        const uint32_t v = found[i];
        size_t j = i;
        for (; j > 0 && found[j - 1] > v; j--) {
            found[j] = found[j - 1];
        }
        found[j] = v;
    }
    const size_t from = n > max ? n - max : 0;
    memcpy(seq, found + from, (n - from) * sizeof(*seq));
    return n - from;
}
