// browser/main/storage.c
// microSD on its own SPI host. Nothing here ever formats the card or touches internal flash.
#include <ctype.h>
#include <dirent.h>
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
#define SAVED_  DIR_ "/saved"
#define DOWN_   DIR_ "/downloads"

settings_t settings = { .brightness = 100, .dark = 1, .engine = ENGINE_GOOGLE, .zoom = 1, .searx = SEARX_DEFAULT, .volume = 60 };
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
    esp_vfs_fat_mount_config_t mc = { .format_if_mount_failed = false, .max_files = 8 };
    sdmmc_card_t *card = NULL;
    if (esp_vfs_fat_sdspi_mount("/sdcard", &host, &dev, &mc, &card) != ESP_OK) {
        spi_bus_free(SPI3_HOST);
        return;
    }
    mkdir(DIR_, 0775);
    mkdir(SAVED_, 0775);
    mkdir(DOWN_, 0775);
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
    fprintf(f, "brightness=%d\ndark=%d\nsearch2=%d\nzoom_step=%d\nsearx_base=%s\npiped_base=%s\ninvidious_base=%s\nvolume=%d\nseed=%d\nresolver=%s\n",
            settings.brightness, settings.dark, settings.engine, settings.zoom, settings.searx,
            settings.piped, settings.invid, settings.volume, settings.seed, settings.resolver);
    end_save(f, DIR_ "/settings.cfg");
}

static void load_settings(void) {
    FILE *f = ready ? fopen(DIR_ "/settings.cfg", "r") : NULL;
    if (!f) return;
    char line[160];
    int v;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "brightness=%d", &v) == 1) settings.brightness = v < 10 ? 10 : v > 100 ? 100 : v;
        else if (sscanf(line, "dark=%d", &v) == 1) settings.dark = v != 0;
        else if (sscanf(line, "search2=%d", &v) == 1) settings.engine = v >= 0 && v < ENGINE_COUNT ? v : ENGINE_FROGFIND;
        else if (sscanf(line, "search=%d", &v) == 1)            // before Openverse, Mojeek was 6
            settings.engine = v == 6 ? 7 : v >= 0 && v < 6 ? v : ENGINE_FROGFIND;
        else if (!strncmp(line, "resolver=", 9)) { chomp(line); snprintf(settings.resolver, sizeof(settings.resolver), "%s", line + 9); }
        else if (sscanf(line, "seed=%d", &v) == 1) settings.seed = v;
        else if (sscanf(line, "volume=%d", &v) == 1) settings.volume = v < 0 ? 0 : v > 100 ? 100 : v;
        else if (!strncmp(line, "piped_base=", 11)) { chomp(line); snprintf(settings.piped, sizeof(settings.piped), "%s", line + 11); }
        else if (!strncmp(line, "invidious_base=", 15)) { chomp(line); snprintf(settings.invid, sizeof(settings.invid), "%s", line + 15); }
        else if (sscanf(line, "engine=%d", &v) == 1) {        // older file: 0 was the old default (DuckDuckGo)
            // 4 and 5 (SearXNG, Commons) have since swapped places
            settings.engine = v == 4 ? 5 : v == 5 ? 4 : v == 6 ? 7 : v > 0 && v < 4 ? v : ENGINE_FROGFIND;
        }
        else if (sscanf(line, "zoom_step=%d", &v) == 1) settings.zoom = v < 0 ? 0 : v >= ZOOM_STEPS ? ZOOM_STEPS - 1 : v;
        else if (!strncmp(line, "searx_base=", 11)) {
            chomp(line);
            if (line[11]) snprintf(settings.searx, sizeof(settings.searx), "%s", line + 11);
        }
    }
    fclose(f);
}

// Sites that work without JavaScript
static const char *const SEED[][2] = {
    { "https://hub.invalid/", "Audio Hub" },
    { "https://en.wikipedia.org/wiki/Main_Page", "Wikipedia" },
    { "https://www.flickr.com/", "Flickr" },
    { "https://news.ycombinator.com/", "Hacker News" },
    { "http://68k.news/", "68k.news" },
    { "https://lite.cnn.com/", "CNN Lite" },
    { "https://www.npr.org/sections/news/", "NPR News" },
    { "https://www.google.com/", "Google" },
    { "https://lobste.rs/", "Lobsters" },
    { "http://wttr.in/Hama?T&0", "wttr.in Hama" },
    { "https://www.gutenberg.org/", "Project Gutenberg" },
};
_Static_assert(sizeof(SEED) / sizeof(SEED[0]) <= BOOKMARK_MAX, "too many default bookmarks");

static void seed_marks(void) {
    nmarks = (int)(sizeof(SEED) / sizeof(SEED[0]));
    for (int i = 0; i < nmarks; i++) set_entry(&marks[i], SEED[i][0], SEED[i][1]);
}

int bookmark_reset(void) {
    if (!marks) return 0;
    if (ready) {                                        // keep the old list, in case it had your own links
        struct stat st;
        if (!stat(DIR_ "/bookmarks.txt", &st)) {
            unlink(DIR_ "/bookmarks.bak");
            rename(DIR_ "/bookmarks.txt", DIR_ "/bookmarks.bak");
        }
    }
    seed_marks();
    save_list(DIR_ "/bookmarks.txt", marks, nmarks);
    return ready;
}

static int find_mark(const char *url);

void storage_init(void) {
    marks = heap_caps_calloc(BOOKMARK_MAX, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    hist = heap_caps_calloc(HISTORY_MAX, sizeof(entry_t), MALLOC_CAP_SPIRAM);
    if (!marks || !hist) return;
    mount();
    wifi_load();
    load_settings();
    nmarks = load_list(DIR_ "/bookmarks.txt", marks, BOOKMARK_MAX);
    if (nmarks < 0) {                           // first run, or no card
        seed_marks();
        save_list(DIR_ "/bookmarks.txt", marks, nmarks);
    }
    if (settings.seed == 2) {           // once: add the Audio Hub to an existing list
        if (find_mark(SEED[0][0]) < 0) bookmark_toggle(SEED[0][0], SEED[0][1]);
        settings.seed = 3;
        storage_save_settings();
    }
    if (settings.seed < 2) {            // once: update an existing list and the old FrogFind default
        static const char *const DEAD[] = { "http://frogfind.com/", "https://www.mojeek.com/", "https://lite.duckduckgo.com/lite/" };
        for (int i = 0; i < 3; i++)
            if (find_mark(DEAD[i]) >= 0) bookmark_toggle(DEAD[i], "");
        for (int i = 0; i < 7; i++)
            if (find_mark(SEED[i][0]) < 0) bookmark_toggle(SEED[i][0], SEED[i][1]);
        if (settings.engine == ENGINE_FROGFIND) settings.engine = ENGINE_GOOGLE;
        settings.seed = 3;
        storage_save_settings();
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

// ---------- offline pages and downloads ----------
static unsigned hash_of(const char *s) {
    unsigned h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

// Keeps [A-Za-z0-9._-]; everything else becomes one '_'
static void sanitize(const char *s, char *out, size_t n) {
    size_t len = 0;
    for (; *s && len + 1 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c < 128 && isalnum(c)) || c == '-' || c == '.') out[len++] = (char)c;
        else if (len && out[len - 1] != '_') out[len++] = '_';
    }
    out[len] = 0;
    if (!len || out[0] == '.') snprintf(out, n, "page");
}

static int safe_name(const char *s) {
    size_t n = strlen(s);
    if (n < 6 || n > 63 || s[0] == '.' || strcmp(s + n - 5, ".html")) return 0;
    for (; *s; s++)
        if (!((unsigned char)*s < 128 && isalnum((unsigned char)*s)) && !strchr("._-", *s)) return 0;
    return 1;
}

static int write_file(const char *path, const char *head, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    if (head) fputs(head, f);
    int ok = fwrite(data, 1, len, f) == len;
    if (fclose(f)) ok = 0;
    if (!ok) unlink(path);
    return ok;
}

int storage_save_page(const char *title, const char *url, int plain, const char *html, size_t len) {
    if (!ready || !html) return 0;
    char name[48], path[128], head[URL_MAX + 48];
    sanitize(title && title[0] ? title : url, name, sizeof(name));
    snprintf(path, sizeof(path), SAVED_ "/%s-%04x.html", name, hash_of(url) & 0xFFFF);
    snprintf(head, sizeof(head), "<!--saved-from:%d %s -->\n", plain != 0, url);
    return write_file(path, head, html, len);
}

void storage_list_saved(void (*cb)(const char *name, void *ctx), void *ctx) {
    DIR *d = ready ? opendir(SAVED_) : NULL;
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (safe_name(e->d_name)) cb(e->d_name, ctx);
    closedir(d);
}

char *storage_load_page(const char *name, size_t *len) {
    char path[128];
    if (!ready || !safe_name(name)) return NULL;
    snprintf(path, sizeof(path), SAVED_ "/%s", name);
    struct stat st;
    if (stat(path, &st) || st.st_size <= 0 || st.st_size > 1600 * 1024) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *d = heap_caps_malloc((size_t)st.st_size + 1, MALLOC_CAP_SPIRAM);
    if (d) {
        *len = fread(d, 1, (size_t)st.st_size, f);
        d[*len] = 0;
    }
    fclose(f);
    return d;
}

void storage_delete_page(const char *name) {
    char path[128];
    if (!ready || !safe_name(name)) return;
    snprintf(path, sizeof(path), SAVED_ "/%s", name);
    unlink(path);
}

int storage_save_download(const char *url, const void *data, size_t len, char *path, size_t n) {
    if (!ready || len < 4) return 0;
    const unsigned char *d = data;
    const char *ext = d[0] == 0xFF && d[1] == 0xD8 ? "jpg" : !memcmp(d, "\x89PNG", 4) ? "png" :
                      !memcmp(d, "GIF8", 4) ? "gif" : !memcmp(d, "RIFF", 4) ? "webp" : NULL;
    if (!ext) return 0;                                 // not an image
    char name[40];
    const char *end = url + strcspn(url, "?#"), *slash = end;
    while (slash > url && slash[-1] != '/') slash--;
    char seg[64];
    snprintf(seg, sizeof(seg), "%.*s", (int)(end - slash), slash);
    char *dot = strrchr(seg, '.');
    if (dot) *dot = 0;
    sanitize(seg, name, sizeof(name));
    snprintf(path, n, DOWN_ "/%s-%08x.%s", name, hash_of(url), ext);
    return write_file(path, NULL, data, len);
}

void storage_list_downloads(void (*cb)(const char *name, void *ctx), void *ctx) {
    DIR *d = ready ? opendir(DOWN_) : NULL;
    if (!d) return;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        if (e->d_name[0] != '.') cb(e->d_name, ctx);
    closedir(d);
}
