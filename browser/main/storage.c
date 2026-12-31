// browser/main/storage.c
// microSD on its own SPI host. Nothing here ever formats the card or touches internal flash.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "sdkconfig.h"
#include "sdmmc_cmd.h"
#include "storage.h"

#if !CONFIG_FATFS_LFN_HEAP && !CONFIG_FATFS_LFN_STACK
#error "Add CONFIG_FATFS_LFN_HEAP=y to browser/sdkconfig.defaults (bookmarks.txt is a long file name)"
#endif

#define SD_MISO 9
#define SD_MOSI 11
#define SD_CS   10
#define SD_SCK  13
#define DIR_    "/sdcard/browser"

settings_t settings = { .brightness = 100, .dark = 1, .engine = 0 };
static int ready, nmarks, nhist;
static entry_t *marks, *hist;                   // hist[0] is the oldest

static void mount(void) {
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    host.max_freq_khz = 10000;
    spi_bus_config_t bus = { .mosi_io_num = SD_MOSI, .miso_io_num = SD_MISO, .sclk_io_num = SD_SCK,
                             .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096 };
    if (spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return;
    gpio_set_pull_mode(SD_MISO, GPIO_PULLUP_ONLY);
    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.gpio_cs = SD_CS;
    dev.host_id = SPI3_HOST;
    esp_vfs_fat_mount_config_t mc = { .format_if_mount_failed = false, .max_files = 3 };
    sdmmc_card_t *card = NULL;
    if (esp_vfs_fat_sdspi_mount("/sdcard", &host, &dev, &mc, &card) != ESP_OK) {
        spi_bus_free(SPI3_HOST);
        return;
    }
    mkdir(DIR_, 0775);
    struct stat st;
    ready = !stat(DIR_, &st);
}

static void chomp(char *s) { s[strcspn(s, "\r\n")] = 0; }

// Writes a .tmp file first, so pulling the power cannot leave a half-written file in place
static FILE *begin_save(void) { return ready ? fopen(DIR_ "/save.tmp", "w") : NULL; }
static void end_save(FILE *f, const char *path) {
    int bad = ferror(f);
    if (fclose(f) || bad) { unlink(DIR_ "/save.tmp"); return; }
    unlink(path);
    rename(DIR_ "/save.tmp", path);
}

// One "url<TAB>title" line per entry. Returns the count, or -1 if there is no file.
static int load_list(const char *path, entry_t *list, int max) {
    FILE *f = ready ? fopen(path, "r") : NULL;
    if (!f) return -1;
    static char line[URL_MAX + 64];
    int n = 0;
    while (n < max && fgets(line, sizeof(line), f)) {
        chomp(line);
        char *tab = strchr(line, '\t');
        if (tab) *tab++ = 0;
        if (!line[0] || strlen(line) >= URL_MAX) continue;
        strcpy(list[n].url, line);
        snprintf(list[n].title, sizeof(list[n].title), "%s", tab && *tab ? tab : line);
        n++;
    }
    fclose(f);
    return n;
}

static void save_list(const char *path, const entry_t *list, int n) {
    FILE *f = begin_save();
    if (!f) return;
    for (int i = 0; i < n; i++) fprintf(f, "%s\t%s\n", list[i].url, list[i].title);
    end_save(f, path);
}

static void set_entry(entry_t *e, const char *url, const char *title) {
    snprintf(e->url, sizeof(e->url), "%s", url);
    snprintf(e->title, sizeof(e->title), "%s", title && title[0] ? title : url);
    for (char *p = e->title; *p; p++)
        if ((unsigned char)*p < 32) *p = ' ';
}

void storage_save_settings(void) {
    FILE *f = begin_save();
    if (!f) return;
    fprintf(f, "brightness=%d\ndark=%d\nengine=%d\n", settings.brightness, settings.dark, settings.engine);
    end_save(f, DIR_ "/settings.cfg");
}

static void load_settings(void) {
    FILE *f = ready ? fopen(DIR_ "/settings.cfg", "r") : NULL;
    if (!f) return;
    char line[40];
    int v;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "brightness=%d", &v) == 1) settings.brightness = v < 10 ? 10 : v > 100 ? 100 : v;
        else if (sscanf(line, "dark=%d", &v) == 1) settings.dark = v != 0;
        else if (sscanf(line, "engine=%d", &v) == 1) settings.engine = v >= 0 && v < 4 ? v : 0;
    }
    fclose(f);
}

void storage_init(void) {
    static const char *const SEED[][2] = {
        { "https://en.wikipedia.org/wiki/Main_Page", "Wikipedia" },
        { "https://lite.duckduckgo.com/lite/", "DuckDuckGo Lite" },
        { "https://www.google.com/webhp?gbv=1", "Google Basic" },
        { "https://news.ycombinator.com/", "Hacker News" },
        { "http://frogfind.com/", "FrogFind" },
        { "http://68k.news/", "68k.news" },
    };
    marks = heap_caps_calloc(BOOKMARK_MAX, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    hist = heap_caps_calloc(HISTORY_MAX, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    if (!marks || !hist) return;
    mount();
    wifi_load();
    load_settings();
    nmarks = load_list(DIR_ "/bookmarks.txt", marks, BOOKMARK_MAX);
    if (nmarks < 0) {                           // first run, or no card
        nmarks = (int)(sizeof(SEED) / sizeof(SEED[0]));
        for (int i = 0; i < nmarks; i++) set_entry(&marks[i], SEED[i][0], SEED[i][1]);
        save_list(DIR_ "/bookmarks.txt", marks, nmarks);
    }
    nhist = load_list(DIR_ "/history.txt", hist, HISTORY_MAX);
    if (nhist < 0) nhist = 0;
}

int storage_ready(void) { return ready; }

static wifi_entry_t wifi[WIFI_MAX];                 // internal RAM
static int nwifi;

int wifi_count(void) { return nwifi; }
const wifi_entry_t *wifi_get(int i) { return &wifi[i]; }

static int wifi_find(const char *ssid) {
    for (int i = 0; i < nwifi; i++)
        if (!strcmp(wifi[i].ssid, ssid)) return i;
    return -1;
}

int wifi_upsert(const char *ssid, const char *pass) {
    int i = wifi_find(ssid);
    if (i < 0) {
        if (nwifi == WIFI_MAX) return 0;
        i = nwifi++;
        snprintf(wifi[i].ssid, sizeof(wifi[i].ssid), "%s", ssid);
        wifi[i].pass[0] = 0;
    } else if (!pass[0]) return 1;
    snprintf(wifi[i].pass, sizeof(wifi[i].pass), "%s", pass);
    return 1;
}

void wifi_remove(const char *ssid) {
    int i = wifi_find(ssid);
    if (i < 0) return;
    memmove(&wifi[i], &wifi[i + 1], (size_t)(nwifi - i - 1) * sizeof(wifi[0]));
    memset(&wifi[--nwifi], 0, sizeof(wifi[0]));
}

// Next line that is not blank or a comment
static int wifi_line(FILE *f, char *s, int cap) {
    while (fgets(s, cap, f)) {
        if (!strncmp(s, "\xEF\xBB\xBF", 3)) memmove(s, s + 3, strlen(s + 3) + 1);    // Notepad BOM
        chomp(s);
        if (s[0] && s[0] != '#') return 1;
    }
    return 0;
}

void wifi_load(void) {
    FILE *f = ready ? fopen("/sdcard/wifi.txt", "r") : NULL;
    if (!f) return;                                 // keep what is in RAM
    char a[100], b[100];
    nwifi = 0;
    while (nwifi < WIFI_MAX && wifi_line(f, a, sizeof(a))) {
        if (!wifi_line(f, b, sizeof(b)) || !strcmp(b, "-")) b[0] = 0;
        if (strlen(a) <= 32 && strlen(b) <= 63) wifi_upsert(a, b);
    }
    memset(b, 0, sizeof(b));
    fclose(f);
}

void wifi_save(void) {
    FILE *f = begin_save();
    if (!f) return;
    for (int i = 0; i < nwifi; i++)
        fprintf(f, "%s\n%s\n", wifi[i].ssid, wifi[i].pass[0] ? wifi[i].pass : "-");
    end_save(f, "/sdcard/wifi.txt");
}

int bookmark_count(void) { return nmarks > 0 ? nmarks : 0; }
const entry_t *bookmark_get(int i) { return &marks[i]; }

static int find_mark(const char *url) {
    for (int i = 0; i < bookmark_count(); i++)
        if (!strcmp(marks[i].url, url)) return i;
    return -1;
}

int bookmark_has(const char *url) { return url[0] && find_mark(url) >= 0; }

void bookmark_toggle(const char *url, const char *title) {
    if (!marks || !url[0]) return;
    int i = find_mark(url);
    if (i >= 0) {
        memmove(&marks[i], &marks[i + 1], (size_t)(nmarks - i - 1) * sizeof(entry_t));
        nmarks--;
    } else if (nmarks < BOOKMARK_MAX) {
        set_entry(&marks[nmarks++], url, title);
    }
    save_list(DIR_ "/bookmarks.txt", marks, nmarks);
}

int history_count(void) { return nhist; }
const entry_t *history_get(int i) { return &hist[nhist - 1 - i]; }

void history_add(const char *url, const char *title) {
    if (!hist || !url[0]) return;
    if (nhist && !strcmp(hist[nhist - 1].url, url)) return;
    if (nhist == HISTORY_MAX) memmove(hist, hist + 1, (size_t)(--nhist) * sizeof(entry_t));
    set_entry(&hist[nhist++], url, title);
    save_list(DIR_ "/history.txt", hist, nhist);
}

void history_clear(void) {
    nhist = 0;
    save_list(DIR_ "/history.txt", hist, 0);
}
