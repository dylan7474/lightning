/*
 * lightning.c - proof-of-concept lightning strike monitor with a live
 * ncurses map.
 *
 * Connects to the Blitzortung.org community lightning-detection network
 * over a TLS WebSocket and plots each strike on a Web Mercator lat/lon
 * map -- the same projection OpenStreetMap tiles use -- with a real
 * coastline tile as the background so strikes land in recognizable
 * places. This is an unofficial, reverse-engineered
 * protocol (no API key, no formal docs/SLA), pulled directly from the
 * live map's own JS (lbr.js / live_lightning_maps.js): connect, send
 * {"a":111} once the socket opens, then each message is a strike object
 *
 *   { "lat": .., "lon": .., "time": <unix ns>, "pol": -1|1, ... }
 *
 * run through a small per-message LZW-style compressor before being sent
 * as text (see lzw_decode() below, a straight C port of the site's own
 * decode()) -- it must be un-LZW'd before it's valid JSON.
 *
 * Strikes fade from a bright flash to a dim dot and expire after
 * MAX_AGE_SEC, giving a rolling picture of recent activity. Optionally
 * pass a "home" latitude/longitude (and alert radius in km) on the
 * command line: it's marked on the map, and a strike landing inside the
 * radius triggers a terminal bell and a status-bar alert.
 *
 * The websocket client (libwebsockets) is serviced non-blocking each
 * frame alongside ncurses input, so the map keeps redrawing (and stays
 * responsive to 'q') even while reconnecting.
 *
 * Controls: q to quit.
 *
 * Usage:
 *   ./lightning                          # map every strike seen
 *   ./lightning <lat> <lon> [radius_km]  # also mark + alert near <lat,lon>
 *   ./lightning --help                   # fade-timing flags
 *
 * Testing hook: set LIGHTNING_DEBUG_LOG=/path/to/file to dump connection
 * events, raw/decoded frames, and every stored strike there -- useful if
 * Blitzortung's protocol drifts again, without corrupting the ncurses
 * screen (which owns stdout/the terminal while running).
 *
 * Map background: a TILES_PER_SIDE x TILES_PER_SIDE mosaic of whole-world
 * OpenStreetMap tiles (currently zoom 1: 2x2 = 4 tiles, 512x512px total,
 * ~40KB) is fetched once, cached to disk per-tile for 30 days (see
 * get_tile_cache_path()), stitched, and rendered as ANSI-256-color
 * half-block art behind the strikes -- see the "OSM background tile"
 * section below. This is a deliberately light touch on OSM's shared tile
 * server (a handful of small requests, heavily cached) per their tile
 * usage policy; attribution is shown in the
 * legend as required by that policy. If the fetch/decode fails for any
 * reason (offline, cache dir unwritable, etc.) the map falls back to a
 * plain lat/lon grid -- it never blocks strikes from being tracked.
 *
 * Build:  make
 * Run:    ./lightning [lat lon [radius_km]]
 *
 * Web mode: pass --serve (optionally --port=N, --webroot=DIR) to run
 * headless and serve a zoomable Leaflet map over HTTP instead of drawing
 * the ncurses UI -- see the "web server mode" section below. The same
 * strike decoder and OSM tile disk cache feed both frontends; only the
 * presentation differs. Static assets live under webroot/ (default
 * "webroot" relative to the cwd); tiles are fetched from OpenStreetMap
 * and disk-cached per z/x/y on first request rather than pre-mosaiced,
 * since the browser can pan/zoom to any tile instead of the fixed
 * whole-world view the ncurses map draws.
 */

#define _POSIX_C_SOURCE 200809L /* gmtime_r */
#define _DEFAULT_SOURCE 1       /* M_PI via math.h */

#include <curl/curl.h>
#include <libwebsockets.h>
#include <json-c/json.h>
#include <ncurses.h>
#include <png.h>
#include "vendor/civetweb/civetweb.h" /* vendored embeddable HTTP server, see vendor/civetweb/LICENSE.md */

#include <errno.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

/* ---------- Tunables ---------------------------------------------------- */

#define MIN_W 50
#define MIN_H 15
#define TICK_MS 80 /* ~12 frames/sec -- plenty for a slowly-changing map */
#define RECONNECT_DELAY_SEC 2

/* A terminal character cell is roughly this many times taller than it is
 * wide; the map projection below uses it to keep the map visually square
 * instead of looking horizontally squashed. (A whole-world Web Mercator
 * tile is naturally 1:1 -- that's the point of the projection -- so unlike
 * a naive equirectangular map this needs no extra 2x longitude factor.) */
#define CHAR_ASPECT 2.0

#define MAX_MARKS 4096 /* ring buffer of recent strikes */

/* Default strike aging thresholds (seconds), overridable via
 * --flash=/--recent=/--fade=/--max-age= (see print_usage). */
#define FLASH_AGE_DEFAULT 2
#define RECENT_AGE_DEFAULT 15
#define FADE_AGE_DEFAULT 60
#define MAX_AGE_DEFAULT 180

/* Web Mercator is only defined up to this latitude (where it would
 * otherwise go to infinity) -- the standard "square" world tile bound
 * used by every slippy-map tile server, OSM included. */
#define MERC_MAX_LAT 85.05112878

/* A mosaic of TILES_PER_SIDE x TILES_PER_SIDE whole-world tiles, stitched
 * into one (TILES_PER_SIDE*TILE_PX)-square image. zoom 1 (2x2 = 4 tiles,
 * 512x512px total) roughly doubles the linear resolution of the zoom-0
 * single tile for 4 small, heavily-cached requests instead of 1 -- still a
 * light touch on OSM's shared tile infrastructure. */
#define TILE_ZOOM 1
#define TILE_PX 256
#define TILES_PER_SIDE (1 << TILE_ZOOM)
#define TILE_USER_AGENT "lightning-ncurses-poc/1.0 (personal hobby project; small disk-cached tile mosaic)"
#define TILE_CACHE_MAX_AGE_SEC (30 * 24 * 60 * 60) /* coastlines don't move; 30 days is plenty */
#define TILE_FETCH_TIMEOUT_SEC 15L

/* Community-run mirrors that actually serve the websocket on SERVER_PORT
 * (confirmed live via a manual upgrade handshake -- ws5/ws6 currently just
 * redirect to the main site on this port and were dropped from the list).
 * Cycled through on every (re)connect attempt so a single mirror outage
 * doesn't stop the feed. */
static const char *const MIRRORS[] = {
    "ws1.blitzortung.org",
    "ws7.blitzortung.org",
};
#define NUM_MIRRORS ((int)(sizeof(MIRRORS) / sizeof(MIRRORS[0])))
static int mirror_idx = 0;

/* Blitzortung's websocket listener now lives on the standard HTTPS port --
 * the old port 3000 (documented by third-party client libraries) is
 * refused everywhere as of 2026-08. */
#define SERVER_PORT 443
#define SERVER_PATH "/"

/* Web server mode (--serve) tunables -- see the "web server mode" section. */
#define DEFAULT_WEB_PORT 8080
#define DEFAULT_WEBROOT "webroot"
#define WEB_TILE_MAX_ZOOM 19 /* standard OSM slippy-map zoom ceiling */
#define SSE_RING_SIZE MAX_MARKS /* backlog kept for newly-connecting browsers */

enum { CP_POS = 1, CP_NEG, CP_HOME, CP_GRID, CP_OK, CP_WARN, CP_ERR };

/* ---------- Global state -------------------------------------------------*/

static volatile sig_atomic_t interrupted = 0;
static struct lws *client_wsi = NULL;
static time_t reconnect_at = 0;

static int use_color;

/* Web server mode (--serve): when set, main() skips ncurses entirely and
 * runs an embedded HTTP server instead (see "web server mode" below). The
 * strike decoder and websocket plumbing above are unchanged either way. */
static int serve_mode = 0;
static int web_port = DEFAULT_WEB_PORT;
static const char *webroot_dir = DEFAULT_WEBROOT;

/* Guards every field below that a web-server worker thread can touch
 * concurrently with the main thread: marks[]/mark_next/mark_filled/
 * total_strikes, and conn_state/status_msg. In ncurses-only mode there's
 * only ever one thread touching them, so this is uncontended overhead --
 * simpler to hold it unconditionally than to fork the logic in two. */
static pthread_mutex_t data_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Map area: an aspect-corrected sub-rectangle of the screen, letterboxed
 * (centered) within the space left after the three status/legend rows. */
static int map_rows, map_cols;
static int map_y0, map_x0;

/* OSM background tile, decoded once at startup (see setup_map_tile()). */
static unsigned char *tile_rgb = NULL; /* tile_w * tile_h * 3 bytes */
static int tile_w = 0, tile_h = 0;
static int tile_loaded = 0;

/* Per-screen-cell background render, rebuilt whenever the tile loads or the
 * terminal resizes (see build_map_background()). One ncurses color pair per
 * unique (top-half-color, bottom-half-color) combination actually seen. */
typedef struct {
    short pair;
    unsigned char has;
} BgCell;
static BgCell *map_bg = NULL;
#define BG_PAIR_BASE 20 /* above the small fixed CP_* pairs */
#define MAX_BG_PAIRS 1024
typedef struct {
    unsigned char top, bot;
    short pair;
} BgPairEntry;
static BgPairEntry bg_pair_cache[MAX_BG_PAIRS];
static int bg_pair_cache_n = 0;

/* Optional "home" location for proximity alerts (see argv). */
static int have_home = 0;
static double home_lat = 0.0, home_lon = 0.0, alert_radius_km = 100.0;

/* Strike aging thresholds, in seconds -- see print_usage(). */
static double flash_age = FLASH_AGE_DEFAULT;
static double recent_age = RECENT_AGE_DEFAULT;
static double fade_age = FADE_AGE_DEFAULT;
static double max_age = MAX_AGE_DEFAULT;

enum { CONN_CONNECTING = 0, CONN_OK, CONN_WARN, CONN_ERR };
static int conn_state = CONN_CONNECTING;
static char status_msg[160] = "connecting...";

typedef struct {
    double lat, lon;
    int pol;
    time_t seen_at;
} StrikeMark;

static StrikeMark marks[MAX_MARKS];
static int mark_next = 0;   /* next write index (circular) */
static int mark_filled = 0; /* has the buffer wrapped at least once? */
static long total_strikes = 0;

/* Testing hook: set LIGHTNING_DEBUG_LOG=/path/to/file to dump every raw
 * message received from the server there, for diagnosing protocol drift
 * without corrupting the ncurses screen. */
static FILE *debug_log = NULL;

/* ---------- receive buffering ----------------------------------------
 * A strike message can arrive split across several LWS_CALLBACK_CLIENT_RECEIVE
 * fragments; accumulate until lws reports the final fragment of the frame. */
static char *rxbuf = NULL;
static size_t rxlen = 0, rxcap = 0;

static void rxbuf_append(const void *data, size_t len) {
    if (rxlen + len > rxcap) {
        rxcap = (rxlen + len) * 2 + 256;
        rxbuf = realloc(rxbuf, rxcap);
    }
    memcpy(rxbuf + rxlen, data, len);
    rxlen += len;
}

/* ---------- geo helpers --------------------------------------------------*/

static double haversine_km(double lat1, double lon1, double lat2, double lon2) {
    const double R = 6371.0; /* mean Earth radius, km */
    double dlat = (lat2 - lat1) * M_PI / 180.0;
    double dlon = (lon2 - lon1) * M_PI / 180.0;
    double a = sin(dlat / 2) * sin(dlat / 2) +
               cos(lat1 * M_PI / 180.0) * cos(lat2 * M_PI / 180.0) *
                   sin(dlon / 2) * sin(dlon / 2);
    return R * 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
}

/* Web Mercator projection -- the same one every slippy-map tile server
 * (OSM included) uses, so strikes line up with the coastline tile drawn
 * behind them. Aspect-corrected via init_screen_dims(). Returns absolute
 * screen coordinates (the map_y0/map_x0 letterbox offset already folded
 * in). merc_frac_to_row() is split out separately because
 * build_map_background() needs the same north(0)-to-south(1) fraction at
 * half-row resolution to sample the tile. */
static double lat_to_merc_frac(double lat) {
    if (lat > MERC_MAX_LAT) lat = MERC_MAX_LAT;
    if (lat < -MERC_MAX_LAT) lat = -MERC_MAX_LAT;
    double rad = lat * M_PI / 180.0;
    double merc_y = log(tan(M_PI / 4.0 + rad / 2.0));
    return (1.0 - merc_y / M_PI) / 2.0; /* 0 at north edge, 1 at south edge */
}

static int merc_frac_to_row(double frac) {
    int row = (int)(frac * (map_rows - 1) + 0.5);
    if (row < 0) row = 0;
    if (row >= map_rows) row = map_rows - 1;
    return row;
}

static int lat_to_row(double lat) {
    return map_y0 + merc_frac_to_row(lat_to_merc_frac(lat));
}

static int lon_to_col(double lon) {
    while (lon > 180) lon -= 360;
    while (lon < -180) lon += 360;
    int col = (int)((lon + 180.0) / 360.0 * (map_cols - 1) + 0.5);
    if (col < 0) col = 0;
    if (col >= map_cols) col = map_cols - 1;
    return map_x0 + col;
}

/* ---------- OSM background tile ------------------------------------------
 * Fetches, caches, decodes, and stitches a whole-world OSM tile mosaic as
 * the map's background. See the file header for the policy/caching notes.
 */

static void get_cache_dir(char *buf, size_t n) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    if (xdg && *xdg) {
        snprintf(buf, n, "%s/lightning-tile-cache", xdg);
    } else if (home && *home) {
        snprintf(buf, n, "%s/.cache/lightning-tile-cache", home);
    } else {
        snprintf(buf, n, "/tmp/lightning-tile-cache");
    }
    /* Best-effort directory creation -- one attempt at the parent too, in
     * case e.g. ~/.cache itself doesn't exist yet. Failure here just means
     * the later fopen() fails and that tile falls back to unavailable. */
    if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
        char parent[400];
        snprintf(parent, sizeof parent, "%s", buf);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            mkdir(parent, 0755);
            mkdir(buf, 0755);
        }
    }
}

static void get_tile_cache_path(int z, int x, int y, char *buf, size_t n) {
    char dir[400];
    get_cache_dir(dir, sizeof dir);
    snprintf(buf, n, "%s/osm-z%d-x%d-y%d.png", dir, z, x, y);
}

static int cache_is_fresh(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return difftime(time(NULL), st.st_mtime) < TILE_CACHE_MAX_AGE_SEC;
}

struct curl_buf {
    char *data;
    size_t len;
};

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    struct curl_buf *buf = userdata;
    size_t add = size * nmemb;
    char *nd = realloc(buf->data, buf->len + add);
    if (!nd) return 0; /* signals an error to curl */
    buf->data = nd;
    memcpy(buf->data + buf->len, ptr, add);
    buf->len += add;
    return add;
}

static int fetch_tile_to_cache(const char *url, const char *path) {
    CURL *curl = curl_easy_init();
    if (!curl) return 0;

    struct curl_buf buf = {NULL, 0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, TILE_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, TILE_FETCH_TIMEOUT_SEC);
    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    int ok = (res == CURLE_OK && http_code == 200 && buf.len > 0);
    if (ok) {
        /* Write to a per-thread temp file and rename() into place, rather
         * than writing `path` directly: in --serve mode, concurrent browser
         * requests for a tile nobody's fetched yet can race here (each on
         * its own civetweb worker thread), and an interleaved direct write
         * would leave a corrupt cache entry that cache_is_fresh() would
         * then keep serving for up to TILE_CACHE_MAX_AGE_SEC. rename() is
         * atomic, so the last writer simply wins with a complete file. */
        char tmp_path[450];
        snprintf(tmp_path, sizeof tmp_path, "%s.tmp-%lx", path, (unsigned long)pthread_self());
        FILE *f = fopen(tmp_path, "wb");
        if (f) {
            size_t written = fwrite(buf.data, 1, buf.len, f);
            fclose(f);
            if (written == buf.len && rename(tmp_path, path) == 0) {
                ok = 1;
            } else {
                remove(tmp_path);
                ok = 0;
            }
        } else {
            ok = 0;
        }
    } else if (res != CURLE_OK) {
        fprintf(stderr, "lightning: map tile fetch failed: %s\n", curl_easy_strerror(res));
    } else if (http_code != 200) {
        fprintf(stderr, "lightning: map tile fetch failed: HTTP %ld\n", http_code);
    }
    free(buf.data);
    return ok;
}

/* Decodes one TILE_PX x TILE_PX tile directly into its quadrant of the
 * larger `dest_w`-wide mosaic buffer -- libpng's row_stride parameter lets
 * it write each decoded row straight to the right offset, so no separate
 * copy/stitch pass is needed. */
static int decode_tile_into(const char *path, unsigned char *dest, int dest_w, int dest_x, int dest_y) {
    png_image image;
    memset(&image, 0, sizeof image);
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_file(&image, path)) {
        fprintf(stderr, "lightning: map tile decode failed (%s): %s\n", path, image.message);
        return 0;
    }
    image.format = PNG_FORMAT_RGB;
    if ((int)image.width != TILE_PX || (int)image.height != TILE_PX) {
        fprintf(stderr, "lightning: map tile %s is %ux%u, expected %dx%d\n", path, image.width,
                image.height, TILE_PX, TILE_PX);
        png_image_free(&image);
        return 0;
    }
    png_bytep buffer = dest + ((size_t)dest_y * dest_w + dest_x) * 3;
    if (!png_image_finish_read(&image, NULL, buffer, dest_w * 3, NULL)) {
        fprintf(stderr, "lightning: map tile decode failed (%s): %s\n", path, image.message);
        png_image_free(&image);
        return 0;
    }
    png_image_free(&image);
    return 1;
}

/* Fetches (using the disk cache when fresh) and decodes the TILES_PER_SIDE
 * x TILES_PER_SIDE tile mosaic into one stitched image. Sets tile_loaded
 * on success; on any failure leaves it 0 and the caller falls back to a
 * plain grid -- this must never be treated as fatal. */
static void setup_map_tile(void) {
    int n = TILES_PER_SIDE;
    tile_w = n * TILE_PX;
    tile_h = n * TILE_PX;
    unsigned char *buf = malloc((size_t)tile_w * (size_t)tile_h * 3);
    if (!buf) return;

    int all_ok = 1;
    for (int ty = 0; ty < n && all_ok; ty++) {
        for (int tx = 0; tx < n && all_ok; tx++) {
            char path[420];
            get_tile_cache_path(TILE_ZOOM, tx, ty, path, sizeof path);

            if (cache_is_fresh(path)) {
                fprintf(stderr, "lightning: using cached map tile %d/%d/%d\n", TILE_ZOOM, tx, ty);
            } else {
                char url[128];
                snprintf(url, sizeof url, "https://tile.openstreetmap.org/%d/%d/%d.png", TILE_ZOOM, tx,
                         ty);
                fprintf(stderr, "lightning: fetching map tile %d/%d/%d from OpenStreetMap...\n",
                        TILE_ZOOM, tx, ty);
                if (!fetch_tile_to_cache(url, path)) {
                    fprintf(stderr, "lightning: tile fetch failed (will try any stale cached copy)\n");
                    /* fall through -- an older cached copy may still be usable */
                }
            }

            if (!decode_tile_into(path, buf, tile_w, tx * TILE_PX, ty * TILE_PX)) {
                all_ok = 0;
            }
        }
    }

    if (all_ok) {
        tile_rgb = buf;
        tile_loaded = 1;
    } else {
        free(buf);
        fprintf(stderr, "lightning: no usable map tiles; starting with a plain grid\n");
    }
}

/* Standard xterm 256-color quantization: the nearest color in the 6x6x6
 * RGB cube (indices 16-231) or the grayscale ramp (232-255), whichever is
 * closer. Used because it's supported essentially everywhere modern
 * terminals are, unlike true 24-bit color. */
static int rgb_to_xterm256(int r, int g, int b) {
    static const int levels[6] = {0, 95, 135, 175, 215, 255};
    int best_cube = 16, best_cube_dist = 1 << 30;
    for (int ri = 0; ri < 6; ri++) {
        for (int gi = 0; gi < 6; gi++) {
            for (int bi = 0; bi < 6; bi++) {
                int dr = r - levels[ri], dg = g - levels[gi], db = b - levels[bi];
                int dist = dr * dr + dg * dg + db * db;
                if (dist < best_cube_dist) {
                    best_cube_dist = dist;
                    best_cube = 16 + 36 * ri + 6 * gi + bi;
                }
            }
        }
    }

    int gray_avg = (r + g + b) / 3;
    int best_gray = 232, best_gray_dist = 1 << 30;
    for (int i = 0; i < 24; i++) {
        int d = gray_avg - (8 + 10 * i);
        int dist = d * d;
        if (dist < best_gray_dist) {
            best_gray_dist = dist;
            best_gray = 232 + i;
        }
    }
    int gval = 8 + 10 * (best_gray - 232);
    int dr = r - gval, dg = g - gval, db = b - gval;
    int full_gray_dist = dr * dr + dg * dg + db * db;

    return (full_gray_dist < best_cube_dist) ? best_gray : best_cube;
}

/* Looks up (or lazily allocates) the ncurses color pair for one
 * (top-half-color, bottom-half-color) combination. Returns 0 -- "no pair
 * available" -- once MAX_BG_PAIRS or the terminal's COLOR_PAIRS limit is
 * reached; callers must skip drawing that cell rather than pass 0 to
 * COLOR_PAIR() (0 is the terminal's default pair, not "none"). */
static short get_bg_pair(unsigned char top, unsigned char bot) {
    for (int i = 0; i < bg_pair_cache_n; i++) {
        if (bg_pair_cache[i].top == top && bg_pair_cache[i].bot == bot) {
            return bg_pair_cache[i].pair;
        }
    }
    if (bg_pair_cache_n >= MAX_BG_PAIRS || BG_PAIR_BASE + bg_pair_cache_n >= COLOR_PAIRS) {
        return 0;
    }
    short pid = (short)(BG_PAIR_BASE + bg_pair_cache_n);
    init_pair(pid, top, bot);
    bg_pair_cache[bg_pair_cache_n].top = top;
    bg_pair_cache[bg_pair_cache_n].bot = bot;
    bg_pair_cache[bg_pair_cache_n].pair = pid;
    bg_pair_cache_n++;
    return pid;
}

/* Rebuilds the per-cell background render for the current map_rows/
 * map_cols, sampling two source pixel rows per screen row (top/bottom
 * half, like bounce.c's half-block trick) so vertical resolution roughly
 * doubles. Must run after init_colors() (needs COLOR_PAIRS) and after
 * map_rows/map_cols/map_y0/map_x0 are current -- called from the end of
 * init_screen_dims(). */
static void build_map_background(void) {
    free(map_bg);
    map_bg = NULL;
    bg_pair_cache_n = 0;

    if (!tile_loaded || !use_color || map_rows <= 0 || map_cols <= 0) {
        return;
    }

    map_bg = calloc((size_t)map_rows * (size_t)map_cols, sizeof(BgCell));
    if (!map_bg) return;

    int total_halves = map_rows * 2;
    for (int row = 0; row < map_rows; row++) {
        double top_frac = (double)(row * 2) / (double)(total_halves - 1);
        double bot_frac = (double)(row * 2 + 1) / (double)(total_halves - 1);
        int sy_top = (int)(top_frac * (tile_h - 1) + 0.5);
        int sy_bot = (int)(bot_frac * (tile_h - 1) + 0.5);
        if (sy_top < 0) sy_top = 0;
        if (sy_top >= tile_h) sy_top = tile_h - 1;
        if (sy_bot < 0) sy_bot = 0;
        if (sy_bot >= tile_h) sy_bot = tile_h - 1;

        for (int col = 0; col < map_cols; col++) {
            double x_frac = (map_cols > 1) ? (double)col / (double)(map_cols - 1) : 0.0;
            int sx = (int)(x_frac * (tile_w - 1) + 0.5);
            if (sx < 0) sx = 0;
            if (sx >= tile_w) sx = tile_w - 1;

            const unsigned char *ptop = tile_rgb + ((size_t)sy_top * tile_w + sx) * 3;
            const unsigned char *pbot = tile_rgb + ((size_t)sy_bot * tile_w + sx) * 3;
            int top256 = rgb_to_xterm256(ptop[0], ptop[1], ptop[2]);
            int bot256 = rgb_to_xterm256(pbot[0], pbot[1], pbot[2]);

            short pid = get_bg_pair((unsigned char)top256, (unsigned char)bot256);
            BgCell *cell = &map_bg[row * map_cols + col];
            cell->pair = pid;
            cell->has = (pid != 0);
        }
    }
}

/* ---------- LZW-style decompression -------------------------------------
 * Blitzortung compresses each strike message with a small per-message LZW
 * variant before sending it as a WebSocket text frame (see decode() in the
 * live map's own lbr.js). It operates on Unicode code points: codes 0-255
 * are literal bytes, codes >=256 are dictionary back-references built up
 * while decoding -- so every dictionary entry is just a concatenation of
 * earlier bytes and can be stored as a plain byte string. This is a
 * straight port of that decode() function.
 *
 * Returns a malloc'd NUL-terminated buffer (caller frees), or NULL if
 * `in` isn't validly-encoded UTF-8 or is empty. */
static char *lzw_decode(const unsigned char *in, size_t inlen) {
    uint32_t *cps = malloc(inlen * sizeof(uint32_t));
    size_t ncp = 0, i = 0;
    while (i < inlen) {
        unsigned char c0 = in[i];
        uint32_t cp;
        int extra;
        if (c0 < 0x80) {
            cp = c0;
            extra = 0;
        } else if ((c0 & 0xE0) == 0xC0) {
            cp = c0 & 0x1F;
            extra = 1;
        } else if ((c0 & 0xF0) == 0xE0) {
            cp = c0 & 0x0F;
            extra = 2;
        } else if ((c0 & 0xF8) == 0xF0) {
            cp = c0 & 0x07;
            extra = 3;
        } else {
            free(cps);
            return NULL;
        }
        if (i + (size_t)extra >= inlen) {
            free(cps);
            return NULL;
        }
        for (int k = 1; k <= extra; k++) {
            unsigned char cc = in[i + k];
            if ((cc & 0xC0) != 0x80) {
                free(cps);
                return NULL;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        cps[ncp++] = cp;
        i += (size_t)extra + 1;
    }
    if (ncp == 0 || cps[0] >= 256) {
        free(cps);
        return NULL;
    }

    typedef struct {
        unsigned char *b;
        size_t len;
    } Entry;
    size_t dict_cap = ncp + 1;
    Entry *dict = calloc(dict_cap, sizeof(Entry));
    size_t dict_n = 0;

    size_t out_cap = ncp * 4 + 16;
    unsigned char *out = malloc(out_cap);
    size_t out_len = 0;

    unsigned char c_val = (unsigned char)cps[0];
    unsigned char *f_buf = malloc(1);
    f_buf[0] = c_val;
    size_t f_len = 1;
    out[out_len++] = c_val;

    for (size_t b = 1; b < ncp; b++) {
        uint32_t a_code = cps[b];
        unsigned char *a_buf;
        size_t a_len;
        unsigned char a_lit;
        int a_is_new_alloc = 0;

        if (a_code < 256) {
            a_lit = (unsigned char)a_code;
            a_buf = &a_lit;
            a_len = 1;
        } else {
            size_t idx = a_code - 256;
            if (idx < dict_n && dict[idx].b) {
                a_buf = dict[idx].b;
                a_len = dict[idx].len;
            } else {
                /* KwKwK special case: reference to the entry about to be
                 * defined this very iteration. */
                a_len = f_len + 1;
                a_buf = malloc(a_len);
                memcpy(a_buf, f_buf, f_len);
                a_buf[f_len] = c_val;
                a_is_new_alloc = 1;
            }
        }

        if (out_len + a_len > out_cap) {
            out_cap = (out_len + a_len) * 2;
            out = realloc(out, out_cap);
        }
        memcpy(out + out_len, a_buf, a_len);
        out_len += a_len;

        unsigned char new_c = a_buf[0];

        /* dict entry for this iteration: previous f + new c */
        size_t entry_len = f_len + 1;
        unsigned char *entry_buf = malloc(entry_len);
        memcpy(entry_buf, f_buf, f_len);
        entry_buf[f_len] = new_c;
        dict[dict_n].b = entry_buf;
        dict[dict_n].len = entry_len;
        dict_n++;

        free(f_buf);
        f_buf = malloc(a_len);
        memcpy(f_buf, a_buf, a_len);
        f_len = a_len;
        c_val = new_c;

        if (a_is_new_alloc) free(a_buf);
    }

    free(f_buf);
    free(cps);
    for (size_t k = 0; k < dict_n; k++) free(dict[k].b);
    free(dict);

    if (out_len + 1 > out_cap) {
        out_cap = out_len + 1;
        out = realloc(out, out_cap);
    }
    out[out_len] = '\0';
    return (char *)out;
}

/* Forward declarations: defined in the "web server mode" section below,
 * called from handle_strike_json() and callback_blitzortung() above the
 * point they're needed. Both are no-ops unless --serve is active. */
static void sse_push_strike(double lat, double lon, int pol, time_t seen_at);
static void sse_push_status(void);

/* ---------- strike handling --------------------------------------------*/

static void handle_strike_json(const unsigned char *raw, size_t rawlen) {
    char *text = lzw_decode(raw, rawlen);
    if (!text) {
        if (debug_log) {
            fprintf(debug_log, "RX (undecodable, %zu bytes)\n", rawlen);
            fflush(debug_log);
        }
        return;
    }
    if (debug_log) {
        fprintf(debug_log, "RX decoded: %s\n", text);
        fflush(debug_log);
    }

    struct json_object *root = json_tokener_parse(text);
    free(text);
    if (!root) {
        return; /* not a strike object we understand; ignore */
    }

    struct json_object *o;
    double lat = 0, lon = 0;
    int pol = 0;

    if (json_object_object_get_ex(root, "lat", &o)) lat = json_object_get_double(o);
    if (json_object_object_get_ex(root, "lon", &o)) lon = json_object_get_double(o);
    if (json_object_object_get_ex(root, "pol", &o)) pol = json_object_get_int(o);
    json_object_put(root);

    /* Not every message is a strike (e.g. keepalives) -- skip anything
     * without a plausible lat/lon. */
    if (lat == 0 && lon == 0) {
        return;
    }

    time_t seen_at = time(NULL);
    pthread_mutex_lock(&data_mutex);
    StrikeMark *m = &marks[mark_next];
    m->lat = lat;
    m->lon = lon;
    m->pol = pol;
    m->seen_at = seen_at;
    mark_next = (mark_next + 1) % MAX_MARKS;
    if (mark_next == 0) mark_filled = 1;
    total_strikes++;
    long strike_no = total_strikes;
    pthread_mutex_unlock(&data_mutex);

    if (debug_log) {
        fprintf(debug_log, "STRIKE #%ld lat=%.4f lon=%.4f pol=%d\n", strike_no, lat, lon, pol);
        fflush(debug_log);
    }
    sse_push_strike(lat, lon, pol, seen_at); /* no-op unless --serve */

    if (have_home) {
        double dist = haversine_km(home_lat, home_lon, lat, lon);
        if (dist <= alert_radius_km) {
            if (!serve_mode) beep(); /* ncurses isn't initialized in web mode */
            pthread_mutex_lock(&data_mutex);
            conn_state = CONN_WARN;
            snprintf(status_msg, sizeof status_msg,
                     "*** NEARBY STRIKE %.1fkm at %.2f,%.2f ***", dist, lat, lon);
            pthread_mutex_unlock(&data_mutex);
        }
    }
}

/* ---------- websocket plumbing -----------------------------------------*/

static int callback_blitzortung(struct lws *wsi, enum lws_callback_reasons reason,
                                 void *user, void *in, size_t len) {
    (void)user;

    switch (reason) {
    case LWS_CALLBACK_CLIENT_ESTABLISHED:
        pthread_mutex_lock(&data_mutex);
        conn_state = CONN_OK;
        snprintf(status_msg, sizeof status_msg, "connected: %s", MIRRORS[mirror_idx]);
        pthread_mutex_unlock(&data_mutex);
        sse_push_status();
        if (debug_log) {
            fprintf(debug_log, "ESTABLISHED: %s\n", MIRRORS[mirror_idx]);
            fflush(debug_log);
        }
        lws_callback_on_writable(wsi);
        break;

    case LWS_CALLBACK_CLIENT_WRITEABLE: {
        static const char sub[] = "{\"a\":111}"; /* subscribe -- see lbr.js's loadStrikes() */
        unsigned char buf[LWS_PRE + sizeof(sub)];
        memcpy(buf + LWS_PRE, sub, sizeof(sub) - 1);
        int n = lws_write(wsi, buf + LWS_PRE, sizeof(sub) - 1, LWS_WRITE_TEXT);
        if (debug_log) {
            fprintf(debug_log, "SENT sub (%d bytes written): %s\n", n, sub);
            fflush(debug_log);
        }
        break;
    }

    case LWS_CALLBACK_CLIENT_RECEIVE:
        if (debug_log) {
            fprintf(debug_log, "RECV %zu bytes (final=%d): %.*s\n", len, lws_is_final_fragment(wsi),
                    (int)len, (const char *)in);
            fflush(debug_log);
        }
        rxbuf_append(in, len);
        if (lws_is_final_fragment(wsi)) {
            handle_strike_json((const unsigned char *)rxbuf, rxlen);
            rxlen = 0;
        }
        break;

    case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
        pthread_mutex_lock(&data_mutex);
        conn_state = CONN_ERR;
        snprintf(status_msg, sizeof status_msg, "connection error on %s: %.100s",
                 MIRRORS[mirror_idx], in ? (char *)in : "(unknown)");
        pthread_mutex_unlock(&data_mutex);
        sse_push_status();
        if (debug_log) {
            fprintf(debug_log, "CONNECTION_ERROR: %s\n", status_msg);
            fflush(debug_log);
        }
        client_wsi = NULL;
        mirror_idx = (mirror_idx + 1) % NUM_MIRRORS;
        break;

    case LWS_CALLBACK_CLIENT_CLOSED:
        pthread_mutex_lock(&data_mutex);
        conn_state = CONN_WARN;
        snprintf(status_msg, sizeof status_msg, "connection to %s closed", MIRRORS[mirror_idx]);
        pthread_mutex_unlock(&data_mutex);
        sse_push_status();
        if (debug_log) {
            fprintf(debug_log, "CLOSED: %s\n", status_msg);
            fflush(debug_log);
        }
        client_wsi = NULL;
        mirror_idx = (mirror_idx + 1) % NUM_MIRRORS;
        break;

    default:
        break;
    }
    return 0;
}

/* Older libwebsockets (e.g. 4.1.x, as still shipped by some distros'
 * -dev packages) doesn't define this terminator macro; {0} zero-initializes
 * every field of struct lws_protocols regardless of how many that
 * particular version has, so it's a portable stand-in either way. */
#ifndef LWS_PROTOCOL_LIST_TERM
#define LWS_PROTOCOL_LIST_TERM {0}
#endif

static const struct lws_protocols protocols[] = {
    {"blitzortung", callback_blitzortung, 0, 65536, 0, NULL, 0},
    LWS_PROTOCOL_LIST_TERM,
};

static void sigint_handler(int sig) {
    (void)sig;
    interrupted = 1;
}

static struct lws *connect_client(struct lws_context *context) {
    const char *host = MIRRORS[mirror_idx];
    struct lws_client_connect_info ccinfo;
    memset(&ccinfo, 0, sizeof ccinfo);
    ccinfo.context = context;
    ccinfo.address = host;
    ccinfo.port = SERVER_PORT;
    ccinfo.path = SERVER_PATH;
    ccinfo.host = host;
    /* Deliberately no ccinfo.protocol / ccinfo.origin: a manual handshake
     * test (curl with hand-built Upgrade headers) against the real server
     * got a clean 101 Switching Protocols with neither Sec-WebSocket-Protocol
     * nor Origin set, and the server never streamed data when this client
     * requested a (locally-invented) subprotocol name over the wire.
     * local_protocol_name still binds this connection to our callback
     * locally without emitting that header. */
    ccinfo.local_protocol_name = protocols[0].name;
    ccinfo.ssl_connection = LCCSCF_USE_SSL;
    return lws_client_connect_via_info(&ccinfo);
}

/* ---------- web server mode (--serve) -------------------------------------
 * An alternate frontend to the same strike decoder above: instead of an
 * ncurses map, main() (in serve mode) starts an embedded HTTP server
 * (civetweb, vendored under vendor/civetweb/ -- see that directory's
 * LICENSE.md) that serves:
 *
 *   GET  /                  static Leaflet page from --webroot (civetweb's
 *                            own document-root static file handler; no
 *                            custom code here)
 *   GET  /tiles/Z/X/Y.png   OSM tile cache/proxy -- reuses get_tile_cache_path()/
 *                            cache_is_fresh()/fetch_tile_to_cache() from the
 *                            ncurses map background above verbatim; unlike
 *                            that mosaic, tiles are cached individually and
 *                            fetched on demand as the browser pans/zooms.
 *   GET  /api/status        one-shot JSON connection/strike-count snapshot
 *   GET  /api/strikes       JSON array of recently-seen strikes (replayed
 *                            from the SSE ring below), so a freshly loaded
 *                            page doesn't start with an empty map
 *   GET  /api/stream        text/event-stream of live "strike"/"status"
 *                            JSON objects as they happen
 *
 * civetweb runs its own internal worker-thread pool for these handlers,
 * concurrently with the main thread's lws_service() loop -- hence
 * data_mutex above, and the small ring buffer + condvar below, rather than
 * the single-threaded assumptions the ncurses code can get away with. */

/* Ring of recent strike/status JSON blobs (each a serialized object with a
 * "type" field), broadcast to every open /api/stream connection and
 * replayed for /api/strikes and /api/status. Sized like the ncurses marks[]
 * ring since both bound "how far back can a client catch up". */
static char *sse_ring[SSE_RING_SIZE];
static long sse_seq = 0; /* total messages ever pushed */
static pthread_mutex_t sse_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sse_cond = PTHREAD_COND_INITIALIZER;

static void sse_ring_push(const char *json) {
    pthread_mutex_lock(&sse_mutex);
    char **slot = &sse_ring[sse_seq % SSE_RING_SIZE];
    free(*slot);
    *slot = strdup(json);
    sse_seq++;
    pthread_cond_broadcast(&sse_cond);
    pthread_mutex_unlock(&sse_mutex);
}

/* Snapshot of connection/strike-count state as a malloc'd compact JSON
 * string (caller frees). Used both for GET /api/status and as the body of
 * periodic "status" events pushed into the SSE ring. */
static long count_recent_strikes(time_t now) {
    pthread_mutex_lock(&data_mutex);
    int start = mark_filled ? mark_next : 0;
    int count = mark_filled ? MAX_MARKS : mark_next;
    long recent = 0;
    for (int i = 0; i < count; i++) {
        StrikeMark *m = &marks[(start + i) % MAX_MARKS];
        if (difftime(now, m->seen_at) <= 60) recent++;
    }
    pthread_mutex_unlock(&data_mutex);
    return recent;
}

static char *build_status_json(void) {
    long recent60 = count_recent_strikes(time(NULL));

    pthread_mutex_lock(&data_mutex);
    long total = total_strikes;
    int state = conn_state;
    char msg[sizeof status_msg];
    memcpy(msg, status_msg, sizeof msg);
    pthread_mutex_unlock(&data_mutex);

    const char *state_str = state == CONN_OK     ? "ok"
                             : state == CONN_WARN ? "warn"
                             : state == CONN_ERR  ? "err"
                                                   : "connecting";

    struct json_object *j = json_object_new_object();
    json_object_object_add(j, "type", json_object_new_string("status"));
    json_object_object_add(j, "total", json_object_new_int64(total));
    json_object_object_add(j, "recent60", json_object_new_int64(recent60));
    json_object_object_add(j, "state", json_object_new_string(state_str));
    json_object_object_add(j, "msg", json_object_new_string(msg));
    if (have_home) {
        json_object_object_add(j, "home_lat", json_object_new_double(home_lat));
        json_object_object_add(j, "home_lon", json_object_new_double(home_lon));
        json_object_object_add(j, "home_radius_km", json_object_new_double(alert_radius_km));
    }
    char *out = strdup(json_object_to_json_string_ext(j, JSON_C_TO_STRING_PLAIN));
    json_object_put(j);
    return out;
}

static void sse_push_strike(double lat, double lon, int pol, time_t seen_at) {
    if (!serve_mode) return;
    struct json_object *j = json_object_new_object();
    json_object_object_add(j, "type", json_object_new_string("strike"));
    json_object_object_add(j, "lat", json_object_new_double(lat));
    json_object_object_add(j, "lon", json_object_new_double(lon));
    json_object_object_add(j, "pol", json_object_new_int(pol));
    json_object_object_add(j, "t", json_object_new_int64((int64_t)seen_at));
    sse_ring_push(json_object_to_json_string_ext(j, JSON_C_TO_STRING_PLAIN));
    json_object_put(j);
}

static void sse_push_status(void) {
    if (!serve_mode) return;
    char *json = build_status_json();
    if (json) {
        sse_ring_push(json);
        free(json);
    }
}

/* GET /tiles/Z/X/Y.png -- serves a cached tile, fetching it from
 * OpenStreetMap first if the cache is missing or stale. Deliberately thin:
 * all the caching/fetch logic is shared with the ncurses map background
 * (see get_tile_cache_path() et al. above), so this only adds bounds
 * checking and handing the resulting file to civetweb. Unlike the ncurses
 * mosaic, there's no decode step -- the cached PNG bytes go straight to the
 * browser, which decodes them itself. */
static int tiles_handler(struct mg_connection *conn, void *cbdata) {
    (void)cbdata;
    const struct mg_request_info *ri = mg_get_request_info(conn);
    int z, x, y;
    if (!ri || !ri->local_uri || sscanf(ri->local_uri, "/tiles/%d/%d/%d.png", &z, &x, &y) != 3) {
        mg_send_http_error(conn, 400, "bad tile path, want /tiles/Z/X/Y.png");
        return 400;
    }
    if (z < 0 || z > WEB_TILE_MAX_ZOOM) {
        mg_send_http_error(conn, 400, "zoom out of range");
        return 400;
    }
    long side = 1L << z;
    if (x < 0 || y < 0 || x >= side || y >= side) {
        mg_send_http_error(conn, 400, "tile x/y out of range for zoom");
        return 400;
    }

    char path[420];
    get_tile_cache_path(z, x, y, path, sizeof path);

    if (!cache_is_fresh(path)) {
        char url[160];
        snprintf(url, sizeof url, "https://tile.openstreetmap.org/%d/%d/%d.png", z, x, y);
        if (!fetch_tile_to_cache(url, path)) {
            /* an older cached copy may still be usable -- fall through and
             * let the stat() below decide */
        }
    }

    struct stat st;
    if (stat(path, &st) != 0) {
        mg_send_http_error(conn, 502, "tile unavailable (fetch failed and nothing cached)");
        return 502;
    }
    mg_send_file(conn, path);
    return 200;
}

/* GET /api/status -- one-shot snapshot, for a page's initial load. */
static int api_status_handler(struct mg_connection *conn, void *cbdata) {
    (void)cbdata;
    char *json = build_status_json();
    if (!json) {
        mg_send_http_error(conn, 500, "out of memory");
        return 500;
    }
    size_t len = strlen(json);
    mg_send_http_ok(conn, "application/json", (long long)len);
    mg_write(conn, json, len);
    free(json);
    return 200;
}

/* GET /api/strikes -- JSON array of strikes currently in the SSE ring
 * (i.e. up to the last SSE_RING_SIZE seen), for seeding a freshly loaded
 * page before the live /api/stream catches up. Status entries mixed into
 * the same ring are skipped. */
static int api_strikes_handler(struct mg_connection *conn, void *cbdata) {
    (void)cbdata;

    pthread_mutex_lock(&sse_mutex);
    long cur = sse_seq;
    long start = (cur > SSE_RING_SIZE) ? cur - SSE_RING_SIZE : 0;
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    buf[len++] = '[';
    int first = 1;
    for (long i = start; i < cur; i++) {
        const char *msg = sse_ring[i % SSE_RING_SIZE];
        if (!msg || strstr(msg, "\"type\":\"strike\"") == NULL) continue;
        size_t mlen = strlen(msg);
        if (len + mlen + 4 > cap) {
            cap = (len + mlen + 4) * 2;
            buf = realloc(buf, cap);
        }
        if (!first) buf[len++] = ',';
        memcpy(buf + len, msg, mlen);
        len += mlen;
        first = 0;
    }
    buf[len++] = ']';
    pthread_mutex_unlock(&sse_mutex);

    mg_send_http_ok(conn, "application/json", (long long)len);
    mg_write(conn, buf, len);
    free(buf);
    return 200;
}

/* GET /api/stream -- Server-Sent Events. Sent as chunked transfer-encoding
 * (mg_send_http_ok's content_length=-1) so it works as a well-formed
 * HTTP/1.1 response of unknown/unbounded length through any intermediary,
 * not just a direct connection. Blocks on sse_cond until new data lands in
 * the ring or a 3s keepalive timeout elapses (SSE clients/proxies expect
 * *something* periodically); exits when a write fails (client gone) or the
 * process is shutting down. */
static int api_stream_handler(struct mg_connection *conn, void *cbdata) {
    (void)cbdata;
    mg_send_http_ok(conn, "text/event-stream; charset=utf-8", -1);

    pthread_mutex_lock(&sse_mutex);
    long last_seen = sse_seq;
    pthread_mutex_unlock(&sse_mutex);

    while (!interrupted) {
        pthread_mutex_lock(&sse_mutex);
        if (last_seen == sse_seq) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 3;
            pthread_cond_timedwait(&sse_cond, &sse_mutex, &ts);
        }
        long cur = sse_seq;
        pthread_mutex_unlock(&sse_mutex);
        if (interrupted) break;

        if (cur == last_seen) {
            static const char ka[] = ": keepalive\n\n";
            if (mg_send_chunk(conn, ka, (unsigned)(sizeof(ka) - 1)) <= 0) break;
            continue;
        }

        long start = (cur - last_seen > SSE_RING_SIZE) ? cur - SSE_RING_SIZE : last_seen;
        int fail = 0;
        for (long i = start; i < cur && !fail; i++) {
            pthread_mutex_lock(&sse_mutex);
            char *msg = sse_ring[i % SSE_RING_SIZE] ? strdup(sse_ring[i % SSE_RING_SIZE]) : NULL;
            pthread_mutex_unlock(&sse_mutex);
            if (!msg) continue;

            size_t need = strlen(msg) + 8; /* "data: " + msg + "\n\n" */
            char *chunk = malloc(need);
            int n = snprintf(chunk, need, "data: %s\n\n", msg);
            free(msg);
            if (n > 0 && mg_send_chunk(conn, chunk, (unsigned)n) <= 0) fail = 1;
            free(chunk);
        }
        if (fail) break;
        last_seen = cur;
    }

    mg_send_chunk(conn, "", 0); /* terminate the chunked body */
    return 200;
}

/* ---------- ncurses UI ---------------------------------------------------*/

static void init_colors(void) {
    use_color = has_colors();
    if (!use_color) return;
    start_color();
    use_default_colors();
    init_pair(CP_POS, COLOR_YELLOW, -1);
    init_pair(CP_NEG, COLOR_CYAN, -1);
    init_pair(CP_HOME, COLOR_GREEN, -1);
    init_pair(CP_GRID, COLOR_WHITE, -1);
    init_pair(CP_OK, COLOR_GREEN, -1);
    init_pair(CP_WARN, COLOR_YELLOW, -1);
    init_pair(CP_ERR, COLOR_RED, -1);
}

static void init_screen_dims(void) {
    if (COLS < MIN_W || LINES < MIN_H) {
        endwin();
        fprintf(stderr, "lightning: terminal too small (need at least %dx%d, have %dx%d)\n",
                MIN_W, MIN_H, COLS, LINES);
        exit(1);
    }
    int avail_rows = LINES - 3; /* legend row + connection line + stats bar */
    int avail_cols = COLS;

    /* Fit the largest aspect-correct map that fits in the available area
     * (see CHAR_ASPECT), then letterbox (center) it within the rest. A
     * whole-world Web Mercator tile is naturally 1:1, so this only needs
     * to correct for the terminal character aspect ratio. */
    int cols_if_full_height = (int)(avail_rows * CHAR_ASPECT);
    if (cols_if_full_height <= avail_cols) {
        map_rows = avail_rows;
        map_cols = cols_if_full_height > 0 ? cols_if_full_height : 1;
        map_y0 = 0;
        map_x0 = (avail_cols - map_cols) / 2;
    } else {
        map_cols = avail_cols;
        map_rows = (int)(map_cols / CHAR_ASPECT);
        if (map_rows < 1) map_rows = 1;
        map_x0 = 0;
        map_y0 = (avail_rows - map_rows) / 2;
    }

    build_map_background();
}

#define GLYPH_UPPER_HALF "\xe2\x96\x80" /* U+2580 UPPER HALF BLOCK */

static void draw_map_background(void) {
    if (!map_bg) return;
    for (int row = 0; row < map_rows; row++) {
        for (int col = 0; col < map_cols; col++) {
            BgCell *cell = &map_bg[row * map_cols + col];
            if (!cell->has) continue;
            attron(COLOR_PAIR(cell->pair));
            mvaddstr(map_y0 + row, map_x0 + col, GLYPH_UPPER_HALF);
            attroff(COLOR_PAIR(cell->pair));
        }
    }
}

static void draw_grid(void) {
    int attr = use_color ? COLOR_PAIR(CP_GRID) : 0;
    attron(attr | A_DIM);
    int eq_row = lat_to_row(0);
    for (int x = 0; x < map_cols; x++) mvaddch(eq_row, map_x0 + x, '-');
    int pm_col = lon_to_col(0);
    for (int y = 0; y < map_rows; y++) mvaddch(map_y0 + y, pm_col, '|');
    mvaddch(eq_row, pm_col, '+');
    attroff(attr | A_DIM);
}

static void draw_home(void) {
    if (!have_home) return;
    int y = lat_to_row(home_lat);
    int x = lon_to_col(home_lon);
    int attr = use_color ? COLOR_PAIR(CP_HOME) : 0;
    attron(attr | A_BOLD);
    mvaddch(y, x, '+');
    attroff(attr | A_BOLD);
}

/* Draws every unexpired strike, oldest first, so the newest ends up on
 * top wherever two strikes land in the same cell. */
static void draw_marks(time_t now, long *recent_count) {
    int start = mark_filled ? mark_next : 0;
    int count = mark_filled ? MAX_MARKS : mark_next;
    *recent_count = 0;

    for (int i = 0; i < count; i++) {
        int idx = (start + i) % MAX_MARKS;
        StrikeMark *m = &marks[idx];
        double age = difftime(now, m->seen_at);
        if (age <= 60) (*recent_count)++;
        if (age > max_age) continue;

        int y = lat_to_row(m->lat);
        int x = lon_to_col(m->lon);

        int pair = (m->pol >= 0) ? CP_POS : CP_NEG;
        int attr = use_color ? COLOR_PAIR(pair) : 0;
        char glyph;
        if (age <= flash_age) {
            attr |= A_BOLD;
            glyph = '*';
        } else if (age <= recent_age) {
            attr |= A_BOLD;
            glyph = 'o';
        } else if (age <= fade_age) {
            glyph = '.';
        } else {
            attr |= A_DIM;
            glyph = '.';
        }

        attron(attr);
        mvaddch(y, x, glyph);
        attroff(attr);
    }
}

/* Small helper for laying out the legend left-to-right: prints `text` at
 * the running cursor column with `attr`, then advances past it. */
static int legend_x;
static void legend_put(int row, int attr, const char *text) {
    if (attr) attron(attr);
    mvprintw(row, legend_x, "%s", text);
    if (attr) attroff(attr);
    legend_x += (int)strlen(text);
}

static void draw_legend(void) {
    int row = LINES - 3;
    int pos = use_color ? COLOR_PAIR(CP_POS) : 0;
    int neg = use_color ? COLOR_PAIR(CP_NEG) : 0;
    int home = use_color ? COLOR_PAIR(CP_HOME) : 0;

    move(row, 0);
    clrtoeol();
    legend_x = 1;
    legend_put(row, 0, "legend: ");
    legend_put(row, pos | A_BOLD, "*");
    legend_put(row, 0, "new  ");
    legend_put(row, pos | A_BOLD, "o");
    legend_put(row, 0, "recent  ");
    legend_put(row, pos, ".");
    legend_put(row, 0, "fading  ");
    legend_put(row, pos | A_DIM, ".");
    legend_put(row, 0, "old   ");
    legend_put(row, pos, "pos");
    legend_put(row, 0, "/");
    legend_put(row, neg, "neg");
    legend_put(row, 0, " polarity   ");
    legend_put(row, home | A_BOLD, "+");
    legend_put(row, 0, "home");
    if (map_bg) {
        legend_put(row, A_DIM, "   map: \xc2\xa9 OpenStreetMap contributors");
    }
}

static void draw_status(long recent_count) {
    int conn_row = LINES - 2;
    int stats_row = LINES - 1;

    move(conn_row, 0);
    clrtoeol();
    int attr = use_color ? COLOR_PAIR(conn_state == CONN_OK      ? CP_OK
                                       : conn_state == CONN_WARN ? CP_WARN
                                       : conn_state == CONN_ERR  ? CP_ERR
                                                                  : 0)
                          : 0;
    attron(attr);
    mvprintw(conn_row, 0, " %s", status_msg);
    attroff(attr);

    move(stats_row, 0);
    attron(A_REVERSE);
    mvhline(stats_row, 0, ' ', COLS);
    if (have_home) {
        mvprintw(stats_row, 0, " strikes:%-6ld last60s:%-5ld home:%.2f,%.2f r=%.0fkm   q:quit",
                 total_strikes, recent_count, home_lat, home_lon, alert_radius_km);
    } else {
        mvprintw(stats_row, 0, " strikes:%-6ld last60s:%-5ld   q:quit", total_strikes, recent_count);
    }
    attroff(A_REVERSE);
}

static void draw(void) {
    time_t now = time(NULL);
    long recent_count;

    erase();
    if (map_bg) {
        draw_map_background();
    } else {
        draw_grid(); /* fallback when the OSM tile isn't available */
    }
    draw_marks(now, &recent_count);
    draw_home();
    draw_legend();
    draw_status(recent_count);
    refresh();
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "usage: %s [lat lon [radius_km]] [--flash=SEC] [--recent=SEC] [--fade=SEC] [--max-age=SEC] [--no-map]\n"
            "       %s --serve [--port=N] [--webroot=DIR] [lat lon [radius_km]]\n"
            "  lat lon        mark a home location; alert on strikes within radius_km (default %.0f)\n"
            "  --flash=SEC    bright '*' duration for a brand-new strike (default %d, ncurses UI only)\n"
            "  --recent=SEC   bold 'o' duration right after the flash (default %d, ncurses UI only)\n"
            "  --fade=SEC     normal '.' duration before dimming (default %d, ncurses UI only)\n"
            "  --max-age=SEC  strikes older than this stop being drawn (default %d, ncurses UI only)\n"
            "  --no-map       skip the OpenStreetMap tile background (grid only, no network fetch;\n"
            "                 ncurses UI only -- --serve always fetches tiles on demand, per-request)\n"
            "  --serve        run headless and serve a zoomable web map instead of the ncurses UI\n"
            "  --port=N       web server port for --serve (default %d)\n"
            "  --webroot=DIR  static frontend files to serve for --serve (default \"%s\")\n",
            prog, prog, alert_radius_km, FLASH_AGE_DEFAULT, RECENT_AGE_DEFAULT, FADE_AGE_DEFAULT,
            MAX_AGE_DEFAULT, DEFAULT_WEB_PORT, DEFAULT_WEBROOT);
}

int main(int argc, char **argv) {
    int pos_idx = 0;
    double pos_vals[3] = {0, 0, 0};
    int no_map = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strncmp(a, "--flash=", 8) == 0) {
            flash_age = atof(a + 8);
        } else if (strncmp(a, "--recent=", 9) == 0) {
            recent_age = atof(a + 9);
        } else if (strncmp(a, "--fade=", 7) == 0) {
            fade_age = atof(a + 7);
        } else if (strncmp(a, "--max-age=", 10) == 0) {
            max_age = atof(a + 10);
        } else if (strcmp(a, "--no-map") == 0) {
            no_map = 1;
        } else if (strcmp(a, "--serve") == 0) {
            serve_mode = 1;
        } else if (strncmp(a, "--port=", 7) == 0) {
            web_port = atoi(a + 7);
        } else if (strncmp(a, "--webroot=", 10) == 0) {
            webroot_dir = a + 10;
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (pos_idx < 3) {
            pos_vals[pos_idx++] = atof(a);
        } else {
            fprintf(stderr, "unexpected argument: %s\n", a);
            print_usage(argv[0]);
            return 1;
        }
    }
    if (pos_idx >= 2) {
        home_lat = pos_vals[0];
        home_lon = pos_vals[1];
        have_home = 1;
    }
    if (pos_idx >= 3) {
        alert_radius_km = pos_vals[2];
    }

    const char *dbg_path = getenv("LIGHTNING_DEBUG_LOG");
    if (dbg_path) debug_log = fopen(dbg_path, "w");

    setlocale(LC_ALL, ""); /* needed for the map background's UTF-8 half-block glyph */
    signal(SIGINT, sigint_handler);
    lws_set_log_level(0, NULL); /* keep lws's own logging off the ncurses screen */

    curl_global_init(CURL_GLOBAL_DEFAULT);
    /* Web mode fetches/caches tiles per-request as the browser pans/zooms
     * (see tiles_handler()); the ncurses UI needs its whole-world mosaic
     * built once up front instead. */
    if (!no_map && !serve_mode) setup_map_tile(); /* prints its own progress/errors; never fatal */

    if (!serve_mode) {
        initscr();
        cbreak();
        noecho();
        curs_set(0);
        keypad(stdscr, TRUE);
        nodelay(stdscr, TRUE);

        init_colors();
        init_screen_dims(); /* also builds the map background, now that colors are up */
    }

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof info);
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.protocols = protocols;
    info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;

    struct lws_context *context = lws_create_context(&info);
    if (!context) {
        if (!serve_mode) endwin();
        fprintf(stderr, "lws_create_context failed\n");
        return 1;
    }

    client_wsi = connect_client(context);
    if (!client_wsi) {
        if (!serve_mode) endwin();
        fprintf(stderr, "initial connect failed\n");
        lws_context_destroy(context);
        return 1;
    }

    struct mg_context *mg_ctx = NULL;
    if (serve_mode) {
        struct mg_callbacks callbacks;
        memset(&callbacks, 0, sizeof callbacks);
        char port_str[16];
        snprintf(port_str, sizeof port_str, "%d", web_port);
        const char *options[] = {"document_root", webroot_dir, "listening_ports",
                                  port_str,        "num_threads", "16",
                                  "enable_directory_listing", "no", NULL};
        mg_ctx = mg_start(&callbacks, NULL, options);
        if (!mg_ctx) {
            fprintf(stderr, "lightning: failed to start web server on port %d (webroot=%s)\n", web_port,
                    webroot_dir);
            lws_context_destroy(context);
            curl_global_cleanup();
            return 1;
        }
        mg_set_request_handler(mg_ctx, "/tiles", tiles_handler, NULL);
        mg_set_request_handler(mg_ctx, "/api/stream", api_stream_handler, NULL);
        mg_set_request_handler(mg_ctx, "/api/strikes", api_strikes_handler, NULL);
        mg_set_request_handler(mg_ctx, "/api/status", api_status_handler, NULL);
        fprintf(stderr, "lightning: serving http://0.0.0.0:%d/ (webroot=%s)\n", web_port, webroot_dir);
    }

    time_t last_status_push = 0;
    while (!interrupted) {
        lws_service(context, serve_mode ? 100 : 0); /* poll the websocket; blocking is fine in
                                                       * serve mode since nothing else needs the
                                                       * main thread's attention between polls */

        if (!client_wsi && !interrupted) {
            time_t now = time(NULL);
            if (reconnect_at == 0) {
                reconnect_at = now + RECONNECT_DELAY_SEC;
            } else if (now >= reconnect_at) {
                client_wsi = connect_client(context);
                reconnect_at = 0;
            }
        }

        if (serve_mode) {
            time_t now = time(NULL);
            if (now != last_status_push) { /* ~1/sec heartbeat so recent60 keeps updating */
                sse_push_status();
                last_status_push = now;
            }
            continue;
        }

        int ch;
        while ((ch = getch()) != ERR) {
            switch (ch) {
            case 'q':
            case 'Q':
                interrupted = 1;
                break;
            case KEY_RESIZE:
                init_screen_dims();
                break;
            default:
                break;
            }
        }

        draw();
        napms(TICK_MS);
    }

    if (mg_ctx) mg_stop(mg_ctx);
    if (!serve_mode) endwin();
    lws_context_destroy(context);
    curl_global_cleanup();
    free(rxbuf);
    free(tile_rgb);
    free(map_bg);
    return 0;
}
