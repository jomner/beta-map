/* beta-map-draw: the fast drawer for beta-map (MIT licence). It draws exactly what beta_map.py draws, the same
 * pixels, but in C, in little memory, and only what changed since the last run.
 *
 *   Build:  cc -std=c99 -O2 -o beta-map-draw beta-map-draw.c -lz -lm
 *   (beta_map.py finds it next to itself and uses it; it isn't meant to be run by hand.) -std=c99 for older
 *   compilers (GCC 4 defaults to C89), and because in ISO C mode GCC doesn't fuse a multiply and an add into one
 *   rounding: fused, some see-through pixels come out 1 off from beta_map.py's. The pragmas below say the same.
 *
 *   beta-map-draw WORLD CACHE STORE [--png-level 0..9] [--seed N] [--night]
 *
 * --seed: the world's seed (level.dat's RandomSeed), for grass and leaves in their biome's colour; without it they
 * all get one green.
 * --night: the Overworld at night too (layers iso0-night..iso3-night and flat-night), lit by the light the world
 * saves with its blocks: moonlight where the sky is open, and torches, lava, glowstone... Turning it on or off draws
 * everything again. (By day the Overworld is lit by the same light: shade under trees, overhangs and roofs, dark
 * caves.)
 *
 * STORE gets the tiles (STORE/<layer>/<zoom>/<x>_<y>.png, the same layers as beta_map.py) and keeps them between
 * runs; CACHE keeps each region's drawing cut into tile pieces, and a list of the region files it drew (size, time
 * and a hash). A run reads only region files whose size or time changed (and redraws them only if their contents
 * did), then rebuilds only the tiles those regions touch, and the zoomed-out tiles over them. At the end it writes
 * CACHE/summary.json: each layer's extent and the torch tiles, for map.json.
 *
 * Safe to stop or fail at any point: new and removed tiles are staged in STORE/.next and only moved into place once
 * everything is drawn, so the website keeps showing the last good map until then. The record in CACHE and a mark
 * in STORE (.drawn) carry the same run id; when they don't match (the tiles were deleted, or beta_map.py drew in
 * Python, which removes them) everything is drawn again.
 *
 * Memory: the region file one chunk at a time (and three rows of 32 chunks unpacked), the top-down data of its
 * 512 x 512 columns, the blocks each column shows (from a little under the ground to its top), and a 512 x 1280 strip
 * of the picture at a time: the isometric picture of a region is 2048 px wide, and every pixel column of it comes only
 * from the blocks on one diagonal (x - z), so it's drawn in strips that line up with the tiles. About 30 MB in all.
 *
 * Big-endian safe (the region files are big-endian anyway): it runs on PowerPC, like a Wii. */
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L     /* (with -std=c99: stat's st_mtim, dirent) */
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <zlib.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#define fseeko _fseeki64
#else
#define MKDIR(p) mkdir(p, 0755)
#endif

#define DRAW_VERSION "c9"   /* bump when the drawing or the cache changes: everything is redrawn (c6: block kinds,
                               biome colours, slab and stair shapes, corner shadows; c8: night light by slabs and stairs;
                               c9: the day lit by the sky) */
#define MAX_REGION 100000   /* region coordinates beyond this (the world border is at 58,594) are ignored */
#define T 512
#define IW 2048
#define IH 1280
#define SW 512              /* strip width */
#define NEAR 12
#define MINZ (-4)
#define INF 255

static int png_level = 1;   /* (1, no PNG filter: measured on our tiles, the fastest, and no other fast choice is smaller) */
/* Where there's no world: the game's own fog colour (Beta 1.7.3: the Overworld's daytime fog 0.753, 0.847, 1.0; the
   Nether's 0.2, 0.03, 0.03), so the map's edges fade into it like the edge of view in game. The page uses the same.
   The third, for the night layers: the Overworld's fog at midnight (the day's times 0.06, 0.06, 0.09). */
static const unsigned char BGS[3][3] = {{192, 216, 255}, {51, 8, 8}, {11, 12, 22}};
static int NIGHT_ON;        /* --night: draw the night layers too */
static int NIGHT;           /* drawing the night now */
static int DAYLIT;          /* drawing the Overworld by day: lit by the sky (the Nether saves no sky light) */

/* ------------------------------------------------------------------ small helpers */
static void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) { fprintf(stderr, "out of memory (%lu bytes)\n", (unsigned long)n); exit(2); } return p; }
/* deflate with a chosen strategy; wbits 15: zlib format (PNG), -15: raw (our own pieces, no checksum to work out).
 * *outn: room in out, then the size. Z_OK if done. */
static int pack(unsigned char *out, uLongf *outn, const unsigned char *in, size_t n, int level, int strategy, int wbits) {
    z_stream z; memset(&z, 0, sizeof z);
    if (deflateInit2(&z, level, Z_DEFLATED, wbits, 8, strategy) != Z_OK) return Z_MEM_ERROR;
    z.next_in = (unsigned char *)in; z.avail_in = (uInt)n; z.next_out = out; z.avail_out = (uInt)*outn;
    int s = deflate(&z, Z_FINISH);
    *outn = z.total_out; deflateEnd(&z);
    return s == Z_STREAM_END ? Z_OK : Z_BUF_ERROR;
}
static int unpack_raw(unsigned char *out, size_t n, const unsigned char *in, size_t inn) {
    z_stream z; memset(&z, 0, sizeof z);
    if (inflateInit2(&z, -15) != Z_OK) return -1;
    z.next_in = (unsigned char *)in; z.avail_in = (uInt)inn; z.next_out = out; z.avail_out = (uInt)n;
    int s = inflate(&z, Z_FINISH); size_t got = z.total_out; inflateEnd(&z);
    return s == Z_STREAM_END && got == n ? 0 : -1;
}
static int png_strategy = Z_DEFAULT_STRATEGY;
static void *xrealloc(void *q, size_t n) { void *p = realloc(q, n ? n : 1); if (!p) { fprintf(stderr, "out of memory (%lu bytes)\n", (unsigned long)n); exit(2); } return p; }
static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put32(unsigned char *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static int floordiv(int a, int b) { int q = a / b; if ((a % b) && ((a < 0) != (b < 0))) q--; return q; }   /* floor */
static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static unsigned char sat(int v) { return v > 255 ? 255 : (unsigned char)v; }

static void mkdirs(const char *path) {
    char buf[4096]; size_t n = strlen(path);
    if (n >= sizeof buf) return;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i <= n; i++)
        if (buf[i] == '/' || buf[i] == '\\' || buf[i] == 0) { char c = buf[i]; buf[i] = 0; MKDIR(buf); buf[i] = c; }
}

static unsigned char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;                                   /* sized to the file: no doubling while reading */
    size_t cap = stat(path, &st) == 0 && st.st_size > 0 ? (size_t)st.st_size + 1 : 1 << 20, n = 0;
    unsigned char *b = xmalloc(cap);
    for (;;) {
        if (n == cap) b = xrealloc(b, cap *= 2);
        size_t r = fread(b + n, 1, cap - n, f);
        if (!r) break;
        n += r;
    }
    fclose(f); *len = n; return b;
}

static int move_over(const char *from, const char *to) {
#ifdef _WIN32
    remove(to);                                     /* (rename doesn't replace there) */
#endif
    return rename(from, to);
}
static int write_file(const char *path, const void *a, size_t an, const void *b, size_t bn) {
    char tmp[4200]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = fwrite(a, 1, an, f) == an && (!bn || fwrite(b, 1, bn, f) == bn);
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(tmp); return -1; }
    return move_over(tmp, path);
}

/* ------------------------------------------------------------------ PNG: 8-bit RGB or RGBA, filter 0 */
static uint32_t crc_of(const unsigned char *t, const unsigned char *d, size_t n) {
    uLong c = crc32(0L, t, 4); return (uint32_t)crc32(c, d, (uInt)n);
}
static unsigned char *png_buf; static size_t png_cap;
static int png_write(const char *path, int w, int h, const unsigned char *px, int alpha) {
    int n = alpha ? 4 : 3; size_t row = (size_t)w * n + 1, raw_n = row * h;
    unsigned char *raw = xmalloc(raw_n);
    for (int y = 0; y < h; y++) { raw[y * row] = 0; memcpy(raw + y * row + 1, px + (size_t)y * w * n, (size_t)w * n); }
    uLongf zn = compressBound(raw_n);
    if (png_cap < zn + 64) { png_cap = zn + 64; png_buf = xrealloc(png_buf, png_cap); }
    unsigned char *o = png_buf;
    memcpy(o, "\x89PNG\r\n\x1a\n", 8);
    unsigned char ihdr[13]; put32(ihdr, w); put32(ihdr + 4, h); ihdr[8] = 8; ihdr[9] = alpha ? 6 : 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    put32(o + 8, 13); memcpy(o + 12, "IHDR", 4); memcpy(o + 16, ihdr, 13); put32(o + 29, crc_of((const unsigned char *)"IHDR", ihdr, 13));
    if (pack(o + 41, &zn, raw, raw_n, png_level, png_strategy, 15) != Z_OK) { free(raw); return -1; }
    free(raw);
    put32(o + 33, (uint32_t)zn); memcpy(o + 37, "IDAT", 4); put32(o + 41 + zn, crc_of((const unsigned char *)"IDAT", o + 41, zn));
    size_t e = 45 + zn;
    put32(o + e, 0); memcpy(o + e + 4, "IEND", 4); put32(o + e + 8, crc_of((const unsigned char *)"IEND", o, 0));
    return write_file(path, o, e + 12, NULL, 0);
}
/* Our own PNGs back (RGB, filter 0 on every row): pixels into px (w*h*3). 0 if read. */
static int png_read_rgb(const char *path, unsigned char *px, int w, int h) {
    size_t len; unsigned char *d = read_file(path, &len);
    if (!d) return -1;
    size_t pos = 8, in = 0; unsigned char *idat = NULL; int ok = 0;
    while (pos + 12 <= len) {
        uint32_t n = be32(d + pos);
        if (n > len - pos - 12) break;
        if (!memcmp(d + pos + 4, "IDAT", 4)) { idat = xrealloc(idat, in + n); memcpy(idat + in, d + pos + 8, n); in += n; }
        pos += 12 + n;
    }
    size_t row = (size_t)w * 3 + 1; uLongf rn = row * h;
    unsigned char *raw = xmalloc(rn);
    if (idat && uncompress(raw, &rn, idat, in) == Z_OK && rn == row * h) {
        ok = 1;
        for (int y = 0; y < h; y++) { if (raw[y * row]) ok = 0; memcpy(px + (size_t)y * w * 3, raw + y * row + 1, (size_t)w * 3); }
    }
    free(raw); free(idat); free(d);
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ blocks (Beta 1.7.3 ids), as in beta_map.py */
static unsigned char COL[256][3], HAS_COL[256];
static const unsigned char OTHER[3] = {150, 150, 150};
static const unsigned char WOOL[16][3] = {{222, 222, 222}, {234, 128, 56}, {190, 74, 201}, {110, 140, 210}, {196, 180, 30},
    {65, 174, 56}, {208, 132, 153}, {64, 64, 64}, {155, 161, 161}, {46, 110, 137}, {126, 61, 181}, {46, 56, 141}, {79, 50, 31},
    {53, 70, 27}, {150, 52, 48}, {25, 22, 22}};
static unsigned char ST[256], WATER[256], CLEAR[256], TREE[256], SMALL[256];
/* What the drawing keeps per block is a code, not the id: ids over 96 (none in Beta) all draw alike, so they're 97;
 * wool is 128 + its colour; water is 9, or 100 + its depth (0..10) where it's a surface; and the kinds that look
 * different by their data value get their own codes from 144 (code_of). The tables below cover both. */
#define C_OTHER 97
#define C_SURF 100
#define C_WOOL 128
enum { C_SPRUCE_LOG = 144, C_BIRCH_LOG, C_PINE_LEAVES, C_BIRCH_LEAVES, C_SLAB /* + stone, sandstone, wood, cobble */,
       C_WSTAIRS = C_SLAB + 4 /* + the way up: +x, -x, +z, -z */, C_CSTAIRS = C_WSTAIRS + 4, C_BED_FOOT = C_CSTAIRS + 4,
       C_BED_HEAD, C_WHEAT /* + growth 0..7 */, C_WET_FARM = C_WHEAT + 8, C_TRAPDOOR };
static unsigned char CODE_RGB[256][3], CODE_L[256][3], CODE_R[256][3];   /* a block's top, left and right side */
static unsigned char HALF[256], STAIRS[256], FLAT_ON[256];   /* drawn half high; stairs; flat on the block under it */
static void shade(const unsigned char *c, double f, unsigned char *o) { for (int i = 0; i < 3; i++) o[i] = sat((int)(c[i] * f)); }
/* a block's code from its id and data value (4 bits) */
static int code_of(int b, int m) {
    switch (b) {
    case 17: return (m & 3) == 1 ? C_SPRUCE_LOG : (m & 3) == 2 ? C_BIRCH_LOG : 17;
    case 18: return (m & 3) == 1 ? C_PINE_LEAVES : (m & 3) == 2 ? C_BIRCH_LEAVES : 18;
    case 35: return C_WOOL + m;
    case 43: return (m & 3) == 1 ? 24 : (m & 3) == 2 ? 5 : (m & 3) == 3 ? 4 : 43;   /* double slabs: as the full block */
    case 44: return C_SLAB + (m & 3);
    case 53: return C_WSTAIRS + (m & 3);
    case 67: return C_CSTAIRS + (m & 3);
    case 26: return m & 8 ? C_BED_HEAD : C_BED_FOOT;
    case 59: return C_WHEAT + (m & 7);
    case 60: return m ? C_WET_FARM : 60;
    case 96: return m & 4 ? 0 : C_TRAPDOOR;                  /* open: up against a wall, too thin to see */
    default: return b > 96 ? C_OTHER : b;
    }
}

/* Grass and oak leaves take their colour from the biome: the game's colour maps, as a blend of three corners (cold,
 * dry, wet), fitted to them (within a few shades), times how dark the block's texture is (the rest of the colours
 * are the textures' averages too). i, j as the game looks them up: (1 - temperature), (1 - rain * temperature), * 255. */
static const int GRASS_C[3][3] = {{143, 178, 155}, {186, 184, 84}, {85, 202, 55}}, LEAF_C[3][3] = {{114, 158, 129}, {169, 165, 41}, {44, 188, 5}};
static void biome_rgb(const int cn[3][3], int f, int i, int j, unsigned char *o) {
    for (int k = 0; k < 3; k++) o[k] = (unsigned char)((i * cn[0][k] + (j - i) * cn[1][k] + (255 - j) * cn[2][k]) * f / 25500);
}

static void tables(void) {
    static const int col[][4] = {{1,125,125,125},{2,106,160,64},{3,134,96,67},{4,112,112,112},{5,180,144,90},{7,60,60,60},
        {8,48,86,200},{9,48,86,200},{10,214,96,20},{11,214,96,20},{12,219,211,160},{13,136,126,126},{14,150,140,110},
        {15,140,128,120},{16,100,100,100},{17,102,81,50},{18,56,108,36},{19,195,195,80},{20,205,232,240},{21,100,110,150},
        {22,30,67,140},{23,110,110,110},{24,216,203,155},{25,100,67,50},{26,160,35,35},{27,150,120,80},{28,150,120,80},
        {29,110,110,90},{30,220,220,220},{33,110,110,90},{34,110,110,90},{35,222,222,222},{41,250,215,60},{42,220,220,220},
        {43,165,165,165},{44,165,165,165},{45,150,80,65},{46,200,60,40},{47,120,90,50},{48,80,110,80},{49,24,20,36},
        {51,240,140,30},{52,30,50,70},{53,180,144,90},{54,150,105,40},{56,129,140,143},{57,100,220,215},{58,140,95,55},
        {59,150,170,50},{60,110,75,45},{61,95,95,95},{62,95,95,95},{64,150,115,70},{65,160,125,75},{67,112,112,112},
        {71,190,190,190},{73,132,107,107},{74,132,107,107},{78,240,250,250},{79,165,195,245},{80,240,250,250},
        {81,20,120,30},{82,160,165,180},{83,140,190,90},{84,100,67,50},{85,150,115,70},{86,200,120,20},{87,120,52,50},
        {88,85,65,50},{89,245,225,140},{90,130,50,210},{91,220,140,30},{92,230,220,220},{93,150,150,150},{94,150,150,150},
        {95,150,105,40},{96,130,100,60}};
    for (size_t i = 0; i < sizeof col / sizeof col[0]; i++) {
        HAS_COL[col[i][0]] = 1; COL[col[i][0]][0] = col[i][1]; COL[col[i][0]][1] = col[i][2]; COL[col[i][0]][2] = col[i][3];
    }
    static const int st[] = {0, 6, 27, 28, 31, 32, 37, 38, 39, 40, 50, 51, 55, 63, 65, 66, 68, 69, 70, 72, 75, 76, 77};
    for (size_t i = 0; i < sizeof st / sizeof st[0]; i++) ST[st[i]] = CLEAR[st[i]] = 1;
    WATER[8] = WATER[9] = 1; CLEAR[85] = CLEAR[20] = CLEAR[8] = CLEAR[9] = 1;
    TREE[17] = TREE[18] = 1;
    static const int small[] = {66, 27, 28, 50, 75, 76, 85, 63, 68};
    for (size_t i = 0; i < sizeof small / sizeof small[0]; i++) SMALL[small[i]] = 1;
    for (int c = C_SURF; c <= C_SURF + 10; c++) WATER[c] = CLEAR[c] = 1;   /* (the codes; ids over 96 never get here) */
    /* the kinds by data value: top and sides (log tops show the rings) */
    static const int kinds[][7] = {{17, 155, 125, 77, 102, 81, 50}, {C_SPRUCE_LOG, 155, 125, 77, 60, 42, 24},
        {C_BIRCH_LOG, 155, 125, 77, 207, 206, 201}, {C_PINE_LEAVES, 50, 79, 50, 50, 79, 50}, {C_BIRCH_LEAVES, 77, 100, 51, 77, 100, 51},
        {C_SLAB, 165, 165, 165, 165, 165, 165}, {C_SLAB + 1, 216, 203, 155, 216, 203, 155}, {C_SLAB + 2, 180, 144, 90, 180, 144, 90},
        {C_SLAB + 3, 112, 112, 112, 112, 112, 112}, {C_BED_FOOT, 143, 23, 23, 128, 45, 27}, {C_BED_HEAD, 175, 116, 117, 151, 102, 84},
        {C_WET_FARM, 80, 52, 30, 80, 52, 30}, {C_TRAPDOOR, 127, 93, 46, 127, 93, 46}, {92, 229, 206, 207, 189, 142, 114}};
    unsigned char top[256][3], side[256][3];
    for (int c = 0; c < 256; c++) {
        const unsigned char *rgb = c < 97 && HAS_COL[c] ? COL[c] : OTHER;
        if (c >= C_WOOL && c < C_WOOL + 16) rgb = WOOL[c - C_WOOL];
        memcpy(top[c], rgb, 3); memcpy(side[c], rgb, 3);
    }
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        for (int k = 0; k < 3; k++) { top[kinds[i][0]][k] = kinds[i][1 + k]; side[kinds[i][0]][k] = kinds[i][4 + k]; }
    for (int d = 0; d < 4; d++) { memcpy(top[C_WSTAIRS + d], COL[53], 3); memcpy(side[C_WSTAIRS + d], COL[53], 3);
                                  memcpy(top[C_CSTAIRS + d], COL[67], 3); memcpy(side[C_CSTAIRS + d], COL[67], 3); }
    for (int s = 0; s < 8; s++) {                           /* wheat: green when it's planted, gold when it's ripe */
        static const int a[3] = {72, 150, 40}, b[3] = {180, 165, 65};
        for (int k = 0; k < 3; k++) top[C_WHEAT + s][k] = side[C_WHEAT + s][k] = (unsigned char)((a[k] * (7 - s) + b[k] * s) / 7);
    }
    for (int c = 0; c < 256; c++) { memcpy(CODE_RGB[c], top[c], 3); shade(side[c], 0.70, CODE_L[c]); shade(side[c], 0.86, CODE_R[c]); }
    /* shapes: half high (slabs, beds, cake), stairs, flat (snow cover, a shut trapdoor). Not full blocks, so what's
     * behind and under them shows (CLEAR) */
    for (int c = C_SLAB; c < C_SLAB + 4; c++) HALF[c] = 1;
    HALF[C_BED_FOOT] = HALF[C_BED_HEAD] = HALF[92] = 1;
    for (int c = C_WSTAIRS; c < C_CSTAIRS + 4; c++) STAIRS[c] = 1;
    FLAT_ON[78] = FLAT_ON[C_TRAPDOOR] = 1;
    for (int c = 0; c < 256; c++) if (HALF[c] || STAIRS[c] || FLAT_ON[c]) CLEAR[c] = 1;
}
static const unsigned char *col_rgb(int id) { return id < 256 && HAS_COL[id] ? COL[id] : OTHER; }

/* ------------------------------------------------------------------ biomes (grass and leaf colours) */
/* Beta saves no biomes: the game works out each column's temperature and rainfall from the world seed (Beta 1.7.3's
 * WorldChunkManager: three layers of simplex noise, each seeded with java.util.Random(seed * a constant)), the same
 * on the server and in every client. This is that, to the last bit, so the colours match the game's. */
typedef struct { uint64_t s; } JRand;
static void jr_seed(JRand *r, int64_t seed) { r->s = ((uint64_t)seed ^ 0x5DEECE66DULL) & ((1ULL << 48) - 1); }
static int32_t jr_next(JRand *r, int bits) {
    r->s = (r->s * 0x5DEECE66DULL + 0xBULL) & ((1ULL << 48) - 1);
    return (int32_t)(uint32_t)(r->s >> (48 - bits));
}
static double jr_double(JRand *r) { int64_t a = jr_next(r, 26), b = jr_next(r, 27); return (double)((a << 27) + b) * (1.0 / (double)(1LL << 53)); }
static int jr_int(JRand *r, int n) {
    if ((n & -n) == n) return (int)(((int64_t)n * jr_next(r, 31)) >> 31);
    for (;;) { int32_t bits = jr_next(r, 31), val = bits % n; if ((int64_t)bits - val + (n - 1) <= INT32_MAX) return val; }
}
typedef struct { int p[512]; double ox, oy; } Simplex;
typedef struct { Simplex o[4]; int n; } Octaves;
static void simplex_init(Simplex *s, JRand *r) {
    s->ox = jr_double(r) * 256; s->oy = jr_double(r) * 256; (void)jr_double(r);   /* (a third offset, unused in 2D) */
    for (int i = 0; i < 256; i++) s->p[i] = i;
    for (int i = 0; i < 256; i++) { int j = jr_int(r, 256 - i) + i, t = s->p[i]; s->p[i] = s->p[j]; s->p[j] = t; s->p[i + 256] = s->p[i]; }
}
static int jfloor(double v) { return v > 0 ? (int)v : (int)v - 1; }      /* the game's own (one off at whole negatives) */
static const int GRAD[12][2] = {{1, 1}, {-1, 1}, {1, -1}, {-1, -1}, {1, 0}, {-1, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {0, 1}, {0, -1}};
static double simplex(const Simplex *s, double x, double y) {
    static double F = 0, G = 0;
    if (F == 0) { F = 0.5 * (sqrt(3.0) - 1.0); G = (3.0 - sqrt(3.0)) / 6.0; }
    x += s->ox; y += s->oy;
    double t = (x + y) * F; int i = jfloor(x + t), j = jfloor(y + t);
    double u = (i + j) * G, x0 = x - (i - u), y0 = y - (j - u);
    int i1 = x0 > y0, j1 = !i1;
    double x1 = x0 - i1 + G, y1 = y0 - j1 + G, x2 = x0 - 1.0 + 2.0 * G, y2 = y0 - 1.0 + 2.0 * G;
    int ii = i & 255, jj = j & 255;
    int g0 = s->p[ii + s->p[jj]] % 12, g1 = s->p[ii + i1 + s->p[jj + j1]] % 12, g2 = s->p[ii + 1 + s->p[jj + 1]] % 12;
    double n0 = 0, n1 = 0, n2 = 0, a;
    a = 0.5 - x0 * x0 - y0 * y0; if (a >= 0) { a *= a; n0 = a * a * (GRAD[g0][0] * x0 + GRAD[g0][1] * y0); }
    a = 0.5 - x1 * x1 - y1 * y1; if (a >= 0) { a *= a; n1 = a * a * (GRAD[g1][0] * x1 + GRAD[g1][1] * y1); }
    a = 0.5 - x2 * x2 - y2 * y2; if (a >= 0) { a *= a; n2 = a * a * (GRAD[g2][0] * x2 + GRAD[g2][1] * y2); }
    return 70.0 * (n0 + n1 + n2);
}
static void octaves_init(Octaves *o, int64_t seed, int n) { JRand r; jr_seed(&r, seed); o->n = n; for (int i = 0; i < n; i++) simplex_init(&o->o[i], &r); }
static double octaves(const Octaves *o, double x, double z, double sx, double sz, double fm) {
    sx /= 1.5; sz /= 1.5;
    double v = 0, f = 1, am = 1;
    for (int i = 0; i < o->n; i++) { v += simplex(&o->o[i], x * (sx * f), z * (sz * f)) * (0.55 / am); f *= fm; am *= 0.5; }
    return v;
}
static Octaves B_T, B_R, B_N; static int have_seed;
static void biome_init(int64_t seed) {
    octaves_init(&B_T, (int64_t)((uint64_t)seed * 9871ULL), 4); octaves_init(&B_R, (int64_t)((uint64_t)seed * 39811ULL), 4);
    octaves_init(&B_N, (int64_t)((uint64_t)seed * 543321ULL), 2); have_seed = 1;
}
static void biome_at(int x, int z, double *temp, double *rain) {
    double t = octaves(&B_T, x, z, 0.02500000037252903, 0.02500000037252903, 0.25);
    double r = octaves(&B_R, x, z, 0.05000000074505806, 0.05000000074505806, 0.3333333333333333);
    double n = octaves(&B_N, x, z, 0.25, 0.25, 0.5882352941176471);
    double d0 = n * 1.1 + 0.5;
    double d3 = (t * 0.15 + 0.7) * (1.0 - 0.01) + d0 * 0.01;
    double d4 = (r * 0.15 + 0.5) * (1.0 - 0.002) + d0 * 0.002;
    d3 = 1.0 - (1.0 - d3) * (1.0 - d3);
    *temp = d3 < 0 ? 0 : d3 > 1 ? 1 : d3; *rain = d4 < 0 ? 0 : d4 > 1 ? 1 : d4;
}

/* ------------------------------------------------------------------ NBT: just Level.Blocks and Level.Data */
static int skip(int t, const unsigned char **pp, const unsigned char *e, int depth) {
    const unsigned char *p = *pp;
    if (depth > 64) return -1;
    switch (t) {
    case 1: p += 1; break;
    case 2: p += 2; break;
    case 3: case 5: p += 4; break;
    case 4: case 6: p += 8; break;
    case 7: case 11: case 12: {
        if (e - p < 4) return -1;
        int32_t n = (int32_t)be32(p); p += 4;
        if (n < 0) return -1;
        size_t sz = t == 7 ? 1 : t == 11 ? 4 : 8;
        if ((size_t)(e - p) / sz < (size_t)n) return -1;
        p += (size_t)n * sz; break;
    }
    case 8: {
        if (e - p < 2) return -1;
        size_t n = (size_t)p[0] << 8 | p[1]; p += 2;
        if ((size_t)(e - p) < n) return -1;
        p += n; break;
    }
    case 9: {
        if (e - p < 5) return -1;
        int et = p[0]; int32_t n = (int32_t)be32(p + 1); p += 5;
        if (n < 0 || (et == 0 && n > 0)) return -1;
        for (int32_t i = 0; i < n; i++) if (skip(et, &p, e, depth + 1)) return -1;
        break;
    }
    case 10:
        for (;;) {
            if (p >= e) return -1;
            int ct = *p++;
            if (!ct) break;
            if (e - p < 2) return -1;
            size_t n = (size_t)p[0] << 8 | p[1]; p += 2;
            if ((size_t)(e - p) < n) return -1;
            p += n;
            if (skip(ct, &p, e, depth + 1)) return -1;
        }
        break;
    default: return -1;
    }
    if (p > e) return -1;
    *pp = p; return 0;
}
/* Blocks (32768) and Data (16384) of a chunk's NBT; 0 if both found. With --night, SkyLight and BlockLight (16384
 * each) too, or NULL if missing. */
static int level_arrays(const unsigned char *p, const unsigned char *e, const unsigned char **blocks, const unsigned char **data,
                        const unsigned char **sky, const unsigned char **blk) {
    *blocks = *data = *sky = *blk = NULL;
    if (e - p < 3 || p[0] != 10) return -1;
    size_t n = (size_t)p[1] << 8 | p[2]; p += 3 + n;
    if (p > e) return -1;
    for (int level = 0; ; ) {                       /* the root compound, then Level inside it */
        if (p >= e) return -1;
        int ct = *p++;
        if (!ct) return level ? (*blocks && *data ? 0 : -1) : -1;
        if (e - p < 2) return -1;
        n = (size_t)p[0] << 8 | p[1]; p += 2;
        if ((size_t)(e - p) < n) return -1;
        const unsigned char *name = p; p += n;
        if (!level && ct == 10 && n == 5 && !memcmp(name, "Level", 5)) { level = 1; continue; }
        if (level && ct == 7 && e - p >= 4) {
            int32_t len = (int32_t)be32(p);
            if (n == 6 && !memcmp(name, "Blocks", 6) && len == 32768 && e - p >= 4 + 32768) *blocks = p + 4;
            if (n == 4 && !memcmp(name, "Data", 4) && len == 16384 && e - p >= 4 + 16384) *data = p + 4;
            if (n == 8 && !memcmp(name, "SkyLight", 8) && len == 16384 && e - p >= 4 + 16384) *sky = p + 4;
            if (n == 10 && !memcmp(name, "BlockLight", 10) && len == 16384 && e - p >= 4 + 16384) *blk = p + 4;
        }
        if (skip(ct, &p, e, 1)) return -1;
        if (level && *blocks && *data && *sky && *blk) return 0;
    }
}

/* ------------------------------------------------------------------ one region file */
/* The file isn't kept in memory (up to some MB): its 4 KB of chunk places are, and each chunk is read when it's
 * unpacked. Chunks are unpacked once each, a row of 32 at a time, keeping three rows: a column's drawing starts 2 under the
 * lowest ground within NEAR (12) blocks, so a row's starts are known once the next row is read, and the blocks kept
 * for a column reach down to its neighbours' starts, known one row later again. */
#define KEEP_ROWS 3
typedef struct {
    FILE *f; long long len; unsigned char head[4096], *in, *out; size_t incap, cap;
    z_stream zraw, zany; int raw_ok, any_ok;
    unsigned char *rows;                               /* KEEP_ROWS x 32 chunks x CHUNK_BYTES */
    unsigned char ok[KEEP_ROWS][32];
} Reader;
/* Blocks 32768 + Data 16384, SkyLight and BlockLight 16384 each */
#define CHUNK_BYTES (32768 + 3 * 16384)

/* chunk i's Blocks and Data (and light), or -1 (missing or broken: it stays blank, as in beta_map.py). zlib data
 * (nearly all) is unpacked raw, past its 2-byte header: zlib's checksum costs a tenth of the whole run otherwise. */
static int chunk(Reader *r, int i, const unsigned char **blocks, const unsigned char **data, const unsigned char **sky,
                 const unsigned char **blk) {
    uint32_t loc = be32(r->head + 4 * i);
    if (!loc) return -1;
    long long off = (long long)(loc >> 8) * 4096;
    if (off + 5 > r->len) return -1;
    unsigned char h5[5];
    if (fseeko(r->f, off, SEEK_SET) || fread(h5, 1, 5, r->f) != 5) return -1;
    size_t ln = be32(h5);
    if (ln < 1) return -1;
    size_t cn = ln - 1;
    if ((long long)cn > r->len - off - 5) cn = (size_t)(r->len - off - 5);
    if (r->incap < cn) { r->incap = cn; r->in = xrealloc(r->in, cn); }
    if (fread(r->in, 1, cn, r->f) != cn) return -1;
    const unsigned char *in = r->in;
    z_stream *z;
    if (h5[4] == 2) {                     /* zlib, as beta_map.py: a bad header is a broken chunk */
        if (cn <= 2 || (in[0] & 15) != 8 || (in[1] & 32) || (in[0] * 256 + in[1]) % 31) return -1;
        if (!r->raw_ok) { memset(&r->zraw, 0, sizeof r->zraw); if (inflateInit2(&r->zraw, -15) != Z_OK) return -1; r->raw_ok = 1; }
        else inflateReset(&r->zraw);
        z = &r->zraw; in += 2; cn -= 2;
        /* (the checksum at the end isn't checked: a chunk whose data unpacks but whose checksum is wrong is drawn,
         * where beta_map.py leaves it blank; that takes damage inside the last 4 bytes, and saves a tenth of the run) */
    } else {                                          /* anything else is gzip, as beta_map.py */
        if (!r->any_ok) { memset(&r->zany, 0, sizeof r->zany); if (inflateInit2(&r->zany, 15 + 16) != Z_OK) return -1; r->any_ok = 1; }
        else inflateReset(&r->zany);
        z = &r->zany;
    }
    z->next_in = (unsigned char *)in; z->avail_in = (uInt)cn;
    size_t got = 0;
    for (;;) {
        if (r->cap - got < 65536) { r->cap = r->cap ? r->cap * 2 : 131072; r->out = xrealloc(r->out, r->cap); }
        z->next_out = r->out + got; z->avail_out = (uInt)(r->cap - got);
        int s = inflate(z, Z_NO_FLUSH);
        got = r->cap - z->avail_out;
        if (s == Z_STREAM_END) break;
        if (s != Z_OK || (z->avail_in == 0 && z->avail_out != 0)) return -1;
        if (got > (64u << 20)) return -1;
    }
    return level_arrays(r->out, r->out + got, blocks, data, sky, blk);
}

/* per column, index z * 512 + x (the region's own, unturned coordinates) */
typedef struct {                                    /* (together: drawing a column reads them all, at once) */
    uint32_t off;                                    /* where its blocks are in codes */
    unsigned char exists, h, up, start, lo, hi;      /* top block, highest drawn, where drawing starts, lowest and
                                                        highest kept (one over the highest drawn: the Nether's top can
                                                        be under solid rock, when the roof has no air under it) */
    unsigned char bi, bj;                            /* its biome, as the colour maps look it up (biome_rgb) */
} Col;
typedef struct {
    Col *col; unsigned char *codes, *light; size_t ncodes, capcodes;   /* light (--night): sky << 4 | block, by codes */
    unsigned char *gr, *rowmin, *water;              /* ground (INF: no column), its min along x within NEAR, water top */
    unsigned char *toplit;                           /* (--night) the light over each column's top block */
} Columns;

static int top_of(const unsigned char *col, int nether, int *hy_out) {
    int hy = 127;
    while (hy >= 0 && !col[hy]) hy--;
    *hy_out = hy;
    int y;
    if (!nether) { y = hy; while (y > 0 && ST[col[y]]) y--; }
    else { y = imin(hy, 126); while (y > 0 && !ST[col[y]]) y--; while (y > 0 && ST[col[y]]) y--; }
    return y;
}

/* the top colour of a code, in a column with biome (bi, bj): grass and oak leaves by the biome, with a seed */
static void code_rgb(int code, int bi, int bj, unsigned char *out) {
    if (have_seed && code == 2) biome_rgb(GRASS_C, 80, bi, bj, out);
    else if (have_seed && code == 18) biome_rgb(LEAF_C, 60, bi, bj, out);
    else memcpy(out, CODE_RGB[code], 3);
}
static int nibble(const unsigned char *data, int k) { return (data[k >> 1] >> (4 * (k & 1))) & 15; }
/* the top-down picture of a column's top block (beta_map.py's block_colour) */
static void block_colour(const unsigned char *col, const unsigned char *data, int base, int y, int bi, int bj, unsigned char *out) {
    int b = col[y];
    if (WATER[b]) {
        int d = y;
        while (d > 0 && WATER[col[d]]) d--;
        const unsigned char *under = col_rgb(col[d]), *w = COL[9];
        double f = (double)imin(y - d, 8) / 8 * 0.3 + 0.62;
        for (int i = 0; i < 3; i++) out[i] = (unsigned char)(int)(w[i] * f + under[i] * (1 - f));
        return;
    }
    int code = code_of(b, nibble(data, base + y));
    if (code) code_rgb(code, bi, bj, out); else memcpy(out, col_rgb(b), 3);
}

/* chunk row q: unpack its chunks into their slot; tops, ground, the top-down picture and heights */
static void row_read(Reader *r, int q, int nether, int rx, int rz, Columns *c, unsigned char *flat, unsigned char *hp) {
    int slot = q % KEEP_ROWS;
    for (int cx = 0; cx < 32; cx++) {
        const unsigned char *blocks, *data, *sky, *blk;
        unsigned char *keep = r->rows + ((size_t)slot * 32 + cx) * CHUNK_BYTES;
        r->ok[slot][cx] = 0;
        if (chunk(r, q * 32 + cx, &blocks, &data, &sky, &blk)) continue;
        memcpy(keep, blocks, 32768); memcpy(keep + 32768, data, 16384);
        /* (no light saved: open sky, no lamps) */
        if (sky) memcpy(keep + 49152, sky, 16384); else memset(keep + 49152, 0xff, 16384);
        if (blk) memcpy(keep + 65536, blk, 16384); else memset(keep + 65536, 0, 16384);
        r->ok[slot][cx] = 1;
        blocks = keep; data = keep + 32768;
        int ox = cx * 16, oz = q * 16;
        for (int lx = 0; lx < 16; lx++) for (int lz = 0; lz < 16; lz++) {
            int base = lx * 2048 + lz * 128, hy, idx = (oz + lz) * T + ox + lx;
            const unsigned char *col = blocks + base;
            /* the biome, worked out once per 4 x 4 columns, at its corner (done first in this order): it changes over
             * tens of blocks, and a shade's step every block or two would only make the pictures bigger */
            if (have_seed && !(lx & 3) && !(lz & 3)) {
                double t, w; biome_at(rx * T + ox + lx, rz * T + oz + lz, &t, &w);
                c->col[idx].bi = (unsigned char)((int)((1.0 - t) * 255.0) / 16 * 16);   /* in steps of 16: no visible */
                c->col[idx].bj = (unsigned char)((int)((1.0 - w * t) * 255.0) / 16 * 16);   /* bands, smaller pictures */
            } else if (have_seed) {
                int k0 = (oz + (lz & ~3)) * T + ox + (lx & ~3);
                c->col[idx].bi = c->col[k0].bi; c->col[idx].bj = c->col[k0].bj;
            }
            int y = top_of(col, nether, &hy);
            if (y < 0) continue;
            c->col[idx].exists = 1; c->col[idx].h = y; c->col[idx].up = nether ? y : hy;
            int g = y;
            while (g > 0 && (CLEAR[col[g]] || TREE[col[g]])) g--;
            c->gr[idx] = g;
            hp[3 * idx] = y; hp[3 * idx + 1] = 255; c->water[idx] = WATER[col[y]];
            block_colour(col, data, base, y, c->col[idx].bi, c->col[idx].bj, flat + 3 * idx);
            c->toplit[idx] = y < 127 ? (unsigned char)(nibble(blocks + 49152, base + y + 1) << 4 | nibble(blocks + 65536, base + y + 1)) : 0xF0;
        }
    }
    for (int z = q * 16; z < q * 16 + 16; z++) for (int x = 0; x < T; x++) {   /* the lowest ground along x */
        int m = INF;
        for (int j = imax(0, x - NEAR); j <= imin(T - 1, x + NEAR); j++) if (c->gr[z * T + j] < m) m = c->gr[z * T + j];
        c->rowmin[z * T + x] = m;
    }
}
/* chunk row q (once row q + 1 is read): where each column's drawing starts */
static void row_start(int q, Columns *c) {
    for (int z = q * 16; z < q * 16 + 16; z++) for (int x = 0; x < T; x++) {
        int m = INF;
        for (int j = imax(0, z - NEAR); j <= imin(T - 1, z + NEAR); j++) if (c->rowmin[j * T + x] < m) m = c->rowmin[j * T + x];
        int fl = m == INF ? 0 : imax(0, m - 2), idx = z * T + x;
        c->col[idx].start = c->col[idx].exists ? imin(c->col[idx].h, fl) : 0;
    }
}
/* chunk row q (once row q + 1's starts are known): the blocks each column shows, as codes, from the lowest start of
 * it and its four neighbours (any of them can look at its side) to one over its top */
static void row_codes(Reader *r, int q, Columns *c) {
    int slot = q % KEEP_ROWS;
    for (int cx = 0; cx < 32; cx++) {
        if (!r->ok[slot][cx]) continue;
        const unsigned char *blocks = r->rows + ((size_t)slot * 32 + cx) * CHUNK_BYTES, *data = blocks + 32768;
        int ox = cx * 16, oz = q * 16;
        for (int lx = 0; lx < 16; lx++) for (int lz = 0; lz < 16; lz++) {
            int x = ox + lx, z = oz + lz, idx = z * T + x, base = lx * 2048 + lz * 128;
            if (!c->col[idx].exists) continue;
            int lo = c->col[idx].start;
            if (x > 0 && c->col[idx - 1].exists) lo = imin(lo, c->col[idx - 1].start);
            if (x < T - 1 && c->col[idx + 1].exists) lo = imin(lo, c->col[idx + 1].start);
            if (z > 0 && c->col[idx - T].exists) lo = imin(lo, c->col[idx - T].start);
            if (z < T - 1 && c->col[idx + T].exists) lo = imin(lo, c->col[idx + T].start);
            const unsigned char *col = blocks + base;
            int hi = imin(127, c->col[idx].up + 1), n = hi - lo + 1;
            c->col[idx].lo = lo; c->col[idx].hi = hi;
            if (c->ncodes + n > c->capcodes) {
                c->capcodes = (c->ncodes + n) * 2; c->codes = xrealloc(c->codes, c->capcodes);
                c->light = xrealloc(c->light, c->capcodes);
            }
            c->col[idx].off = (uint32_t)c->ncodes;
            for (int y = lo; y <= hi; y++)
                c->light[c->ncodes + y - lo] = (unsigned char)(nibble(blocks + 49152, base + y) << 4 | nibble(blocks + 65536, base + y));
            unsigned char *o = c->codes + c->ncodes; c->ncodes += n;
            for (int y = lo; y <= hi; y++) {
                int b = col[y], code = b;
                if (WATER[b]) {
                    if (!(y < 127 && WATER[col[y + 1]])) {
                        int d = y;
                        while (d > 0 && WATER[col[d]]) d--;
                        code = C_SURF + imin(y - d, 10);
                    } else code = 9;
                } else code = code_of(b, nibble(data, base + y));
                o[y - lo] = code;
            }
        }
    }
}

/* ------------------------------------------------------------------ night (--night) */
/* Each face is lit by the light the world saved in the block in front of it (sky << 4 | block light, 0..15 each):
 * the sky's light is moonlight, a cool blue (full where the sky is open), and block light (torches, lava...) is the
 * game's own brightness curve, a little warm; whichever is brighter. */
static double GAME[16];                                /* the game's brightness for light 0..15 (Beta 1.7.3) */
static void night_tables(void) {
    for (int i = 0; i < 16; i++) { double f1 = 1.0 - i / 15.0; GAME[i] = (1.0 - f1) / (f1 * 3.0 + 1.0) * 0.95 + 0.05; }
}
static void night_f(int lv, double *f) {
    static const double MOON[3] = {0.24, 0.29, 0.42}, WARM[3] = {1.0, 0.96, 0.88};
    int sky = lv >> 4, blk = lv & 15, moon = sky - 11 < 0 ? 0 : sky - 11;
    double m = moon / 4.0, b = blk ? GAME[blk] : 0;
    for (int i = 0; i < 3; i++) { double a = MOON[i] * m, t = b * WARM[i]; f[i] = a > t ? a : t; }
}
/* By day: the brighter of the sky's and the block light, on the game's curve, but never darker than 0.3 (a map, not
 * the game: caves stay readable); the shade a little cool, full sun a little warm */
static void day_f(int lv, double *f) {
    static const double COOL[3] = {-0.10, -0.03, 0.10}, SUN[3] = {1, 0.985, 0.95};
    int sky = lv >> 4, blk = lv & 15, l = sky > blk ? sky : blk;
    double g = 0.3 + 0.7 * GAME[l], t = 1 - GAME[l];
    for (int i = 0; i < 3; i++) f[i] = g * (1 + t * COOL[i]) * (sky == 15 ? SUN[i] : 1);
}
static void light_f(int lv, double *f) { if (NIGHT) night_f(lv, f); else day_f(lv, f); }
static void scale3(const unsigned char *c, const double *f, unsigned char *o) { for (int i = 0; i < 3; i++) o[i] = sat((int)(c[i] * f[i])); }
/* the light at height y of a column: over what's kept of it is open sky, under it dark */
static int lit_at(const Columns *c, int idx, int y) {
    if (idx < 0 || !c->col[idx].exists || y > c->col[idx].hi || y > 127) return 0xF0;
    if (y < c->col[idx].lo) return 0;
    return c->light[c->col[idx].off + y - c->col[idx].lo];
}
static inline int code_at(const Columns *c, int idx, int y);
/* the light a face gets from the cell in front of it. Beta keeps no light inside slabs, stairs and farmland (and solid
 * blocks): for a cell with a block and no light, the brightest around it (sky and block light each), from the cell
 * over it and the four beside it; a region's edge counts as open sky */
static int elit(const Columns *c, int idx, int y) {
    int v = lit_at(c, idx, y);
    if (v || idx < 0 || !c->col[idx].exists || !code_at(c, idx, y)) return v;
    int x = idx % T, z = idx / T, s = 0, b = 0;
    int n[5] = {lit_at(c, idx, y + 1), x > 0 ? lit_at(c, idx - 1, y) : 0xF0, x < T - 1 ? lit_at(c, idx + 1, y) : 0xF0,
                z > 0 ? lit_at(c, idx - T, y) : 0xF0, z < T - 1 ? lit_at(c, idx + T, y) : 0xF0};
    for (int i = 0; i < 5; i++) { if (n[i] >> 4 > s) s = n[i] >> 4; if ((n[i] & 15) > b) b = n[i] & 15; }
    return s << 4 | b;
}

/* nflat (--night, the Overworld): the top-down picture at night, or NULL */
static void read_region(Reader *r, int nether, int rx, int rz, Columns *c, unsigned char *flat, unsigned char *hp, unsigned char *nflat) {
    memset(c->col, 0, T * T * sizeof(Col)); memset(c->gr, INF, T * T); memset(c->water, 0, T * T);
    const unsigned char *BG = BGS[nether ? 1 : 0];
    for (int i = 0; i < T * T; i++) memcpy(flat + 3 * i, BG, 3);
    memset(hp, 0, 3 * T * T);
    c->ncodes = 0;
    for (int step = 0; step < 32 + 2; step++) {
        if (step < 32) row_read(r, step, nether, rx, rz, c, flat, hp);
        if (step >= 1 && step - 1 < 32) row_start(step - 1, c);
        if (step >= 2) row_codes(r, step - 2, c);
    }
    /* top-down shading: higher than the block north of it is lit, lower is in shadow (water stays flat) */
    for (int z = 1; z < T; z++) for (int x = 0; x < T; x++) {
        int p = z * T + x;
        if (c->water[p]) continue;
        int dh = hp[3 * p] - hp[3 * (p - T)];
        if (!dh || !memcmp(flat + 3 * p, BG, 3)) continue;
        double f = dh > 0 ? 1.14 : 0.84;
        if (abs(dh) > 2) f = dh > 0 ? 1.24 : 0.72;
        for (int k = 0; k < 3; k++) { int v = (int)(flat[3 * p + k] * f); flat[3 * p + k] = v > 255 ? 255 : v; }
    }
    if (nflat)                                         /* at night: lit by the light over the top block */
        for (int p = 0; p < T * T; p++) {
            if (!c->col[p].exists) { memcpy(nflat + 3 * p, BGS[2], 3); continue; }
            double f[3]; night_f(c->toplit[p], f); scale3(flat + 3 * p, f, nflat + 3 * p);
        }
    if (!nether)                                       /* by day: lit by the light over the top block too */
        for (int p = 0; p < T * T; p++) {
            if (!c->col[p].exists) continue;
            double f[3]; day_f(c->toplit[p], f); scale3(flat + 3 * p, f, flat + 3 * p);
        }
}

/* ------------------------------------------------------------------ the isometric picture, one strip at a time */
typedef struct { unsigned char *rgb, *mask, *wet, *under, *under_a, *tor; int s0, s1; } Strip;
static Strip S;
static int SPRITE_LIT; static double SPRITE_F[3];      /* at night: the light on the small shape being drawn */

static inline void put(int row, int x, const unsigned char *c) {
    if (x < S.s0 || x >= S.s1) return;
    int q = row * SW + x - S.s0;
    if (SPRITE_LIT) scale3(c, SPRITE_F, S.rgb + 3 * q); else memcpy(S.rgb + 3 * q, c, 3);
    S.mask[q] = 255; S.wet[q] = 0; S.tor[q] = 0;
}
/* a solid block: the top (2 pixels, then 4) and two sides (2 x 2 each), straight into the strip when it's all inside */
static void cube(int row, int X, const unsigned char *t, const unsigned char *l, const unsigned char *r) {
    if (X < S.s0 || X + 3 >= S.s1) {
        put(row, X + 1, t); put(row, X + 2, t);
        for (int x = 0; x < 4; x++) put(row + 1, X + x, t);
        for (int rr = 2; rr <= 3; rr++) { put(row + rr, X, l); put(row + rr, X + 1, l); put(row + rr, X + 2, r); put(row + rr, X + 3, r); }
        return;
    }
    static const signed char PX[14] = {1, 2, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3}, PY[14] = {0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3};
    for (int i = 0; i < 14; i++) {
        int q = (row + PY[i]) * SW + X - S.s0 + PX[i];
        const unsigned char *c = i < 6 ? t : (PX[i] < 2 ? l : r);
        unsigned char *o = S.rgb + 3 * q; o[0] = c[0]; o[1] = c[1]; o[2] = c[2];
        S.mask[q] = 255; S.wet[q] = 0; S.tor[q] = 0;
    }
}
static inline void blend(int row, int x, const unsigned char *c, double a, int water) {
    if (x < S.s0 || x >= S.s1) return;
    int q = row * SW + x - S.s0;
    unsigned char p0[3]; int a0;
    if (water) {
        if (!S.wet[q]) { memcpy(S.under + 3 * q, S.rgb + 3 * q, 3); S.under_a[q] = S.mask[q]; S.wet[q] = 1; }
        memcpy(p0, S.under + 3 * q, 3); a0 = S.under_a[q];
    } else { memcpy(p0, S.rgb + 3 * q, 3); a0 = S.mask[q]; S.wet[q] = 0; }
    for (int i = 0; i < 3; i++) S.rgb[3 * q + i] = (unsigned char)(int)(c[i] * a + p0[i] * (1 - a));
    double m = nearbyint(255 * a + a0 * (1 - a));   /* Python's round(): halves to even */
    S.mask[q] = m > 255 ? 255 : (unsigned char)(int)m; S.tor[q] = 0;
}
/* a 4 x 4 picture of a block from four rows: T top, L left side, R right side, . nothing */
static void shape(int row, int X, const char *r0, const char *r1, const char *r2, const char *r3,
                  const unsigned char *t, const unsigned char *l, const unsigned char *r) {
    const char *rows[4] = {r0, r1, r2, r3};
    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
        char ch = rows[y][x];
        if (ch != '.') put(row + y, X + x, ch == 'T' ? t : ch == 'L' ? l : r);
    }
}
static const double AO[4] = {1, 0.84, 0.72, 0.62};      /* a top pixel's shade by how many solid blocks touch it */
static void darken(int row, int x, double f) {
    if (x < S.s0 || x >= S.s1) return;
    unsigned char *o = S.rgb + 3 * (row * SW + x - S.s0);
    for (int i = 0; i < 3; i++) o[i] = (unsigned char)(int)(o[i] * f);
}
static void torch(int row, int x, int v) { if (x >= S.s0 && x < S.s1) S.tor[row * SW + x - S.s0] = v; }

static void sprite(int b, int row, int X) {
    if (b == 66 || b == 27 || b == 28) {               /* rails: on the top of the block under them */
        static const unsigned char gold[3] = {170, 140, 60}, plain[3] = {118, 98, 78};
        const unsigned char *c = b == 27 ? gold : plain;
        put(row + 2, X + 1, c); put(row + 2, X + 2, c);
        for (int x = 0; x < 4; x++) put(row + 3, X + x, c);
    } else if (b == 50 || b == 75 || b == 76) {        /* torches: a flame and a stick, in their own layer */
        torch(row + 1, X + 1, b == 50 ? 1 : 2); torch(row + 2, X + 1, 3);
    } else if (b == 37 || b == 38) {                   /* flowers: one pixel, just above the block under them */
        static const unsigned char dand[3] = {0xff, 0xe2, 0x28}, rose[3] = {0xd6, 0x22, 0x22};
        put(row + 1, X + 1, b == 37 ? dand : rose);
    } else if (b == 85) {                              /* fence post */
        const unsigned char *c = COL[85]; unsigned char l[3], r[3];
        shade(c, 0.70, l); shade(c, 0.86, r);
        put(row, X + 1, c); put(row, X + 2, c);
        for (int k = 1; k <= 3; k++) { put(row + k, X + 1, l); put(row + k, X + 2, r); }
    } else if (b == 63 || b == 68) {                   /* signs */
        static const unsigned char c[3] = {180, 144, 90}, post[3] = {110, 85, 55}; unsigned char a[3], d[3];
        shade(c, 0.8, a); shade(c, 0.86, d);
        put(row + 1, X + 1, c); put(row + 1, X + 2, c); put(row + 2, X + 1, a); put(row + 2, X + 2, d);
        if (b == 63) put(row + 3, X + 1, post);
    }
}

static inline int orig_of(int lx, int lz, int k) {     /* view k's (lx, lz) -> the region's own column index: each */
    switch (k) {                                       /* quarter turn is (lx, lz) -> (lz, 511 - lx) */
    case 1: return (511 - lx) * T + lz;
    case 2: return (511 - lz) * T + 511 - lx;
    case 3: return lx * T + 511 - lz;
    default: return lz * T + lx;
    }
}
static inline int code_at(const Columns *c, int idx, int y) {
    if (y < c->col[idx].lo || y > c->col[idx].hi) return 0;
    return c->codes[c->col[idx].off + y - c->col[idx].lo];
}

static void draw_strip(const Columns *c, int k) {
    static const unsigned char WATER0[3] = {34, 82, 214}, SIDE10[3] = {34, 68, 170}, SIDE20[3] = {28, 56, 140};
    static const unsigned char GLASS0[3] = {205, 232, 240};
    int w = S.s1 - S.s0;
    for (int row = 0; row < IH; row++) {
        size_t q = (size_t)row * SW;
        memset(S.rgb + 3 * q, 0, 3 * w); memset(S.mask + q, 0, w); memset(S.wet + q, 0, w);
        memset(S.under + 3 * q, 0, 3 * w); memset(S.under_a + q, 0, w); memset(S.tor + q, 0, w);
    }
    for (int v = 0; v < 1023; v++) {                   /* back to front: x + z grows towards the viewer */
        /* (only the columns that reach into the strip: X = 4 lx - 2 v + 1022, from s0 - 3 to s1 - 1) */
        int lx0 = imax(imax(0, v - 511), floordiv(S.s0 - 1025 + 2 * v + 3, 4)), lx1 = imin(imin(511, v), floordiv(S.s1 - 1023 + 2 * v, 4));
        for (int lx = lx0; lx <= lx1; lx++) {
            int lz = v - lx, X = 2 * (lx - lz) + 1022;
            if (X + 3 < S.s0 || X >= S.s1) continue;
            int idx = orig_of(lx, lz, k);
            if (!c->col[idx].exists) continue;
            int up = c->col[idx].up;
            int i1 = lx < 511 ? orig_of(lx + 1, lz, k) : -1, i2 = lz < 511 ? orig_of(lx, lz + 1, k) : -1;
            int e1 = i1 >= 0 && c->col[i1].exists, e2 = i2 >= 0 && c->col[i2].exists;
            int h1 = e1 ? c->col[i1].h : -1, h2 = e2 ? c->col[i2].h : -1;
            for (int y = c->col[idx].start; y <= up; y++) {
                int b = code_at(c, idx, y);
                if (!b) continue;
                int row = (lx + lz) - 2 * y + 254;
                if (SMALL[b] || b == 37 || b == 38) {
                    if (NIGHT || DAYLIT) { light_f(elit(c, idx, y), SPRITE_F); SPRITE_LIT = 1; }
                    sprite(b, row, X); SPRITE_LIT = 0; continue;
                }
                if (ST[b]) continue;
                int b1 = y <= h1 ? code_at(c, i1, y) : 0, b2 = y <= h2 ? code_at(c, i2, y) : 0;
                int open1 = y > h1 || CLEAR[b1], open2 = y > h2 || CLEAR[b2];
                /* at night, water and glass are lit by the light over them */
                unsigned char WATER_RGB[3], SIDE1[3], SIDE2[3], GLASS_RGB[3];
                const unsigned char *water_rgb = WATER0, *side1 = SIDE10, *side2 = SIDE20, *glass_rgb = GLASS0;
                if ((NIGHT || DAYLIT) && (WATER[b] || b == 20)) {
                    double f[3]; light_f(elit(c, idx, y + 1), f);
                    scale3(WATER0, f, WATER_RGB); scale3(SIDE10, f, SIDE1); scale3(SIDE20, f, SIDE2); scale3(GLASS0, f, GLASS_RGB);
                    water_rgb = WATER_RGB; side1 = SIDE1; side2 = SIDE2; glass_rgb = GLASS_RGB;
                }
                if (WATER[b]) {
                    if (b >= C_SURF && b <= C_SURF + 10) {   /* the surface: the deeper, the less of the floor shows */
                        double a = 0.52 + (b - C_SURF) * 0.038;
                        blend(row, X + 1, water_rgb, a, 1); blend(row, X + 2, water_rgb, a, 1);
                        for (int x = 0; x < 4; x++) blend(row + 1, X + x, water_rgb, a, 1);
                    }
                    if (e1 && open1 && !(y <= h1 && WATER[b1]))
                        { blend(row + 2, X + 2, side1, 0.7, 1); blend(row + 2, X + 3, side1, 0.7, 1); blend(row + 3, X + 2, side1, 0.7, 1); blend(row + 3, X + 3, side1, 0.7, 1); }
                    if (e2 && open2 && !(y <= h2 && WATER[b2]))
                        { blend(row + 2, X, side2, 0.7, 1); blend(row + 2, X + 1, side2, 0.7, 1); blend(row + 3, X, side2, 0.7, 1); blend(row + 3, X + 1, side2, 0.7, 1); }
                    continue;
                }
                if (!(y == 127 || CLEAR[code_at(c, idx, y + 1)] || open1 || open2)) continue;
                if (b == 20) {                         /* glass: tinted, see-through */
                    unsigned char g1[3], g8[3], g9[3];
                    for (int i = 0; i < 3; i++) { g1[i] = glass_rgb[i]; g8[i] = (int)(glass_rgb[i] * .8); g9[i] = (int)(glass_rgb[i] * .9); }
                    blend(row, X + 1, g1, 0.38, 0); blend(row, X + 2, g1, 0.38, 0);
                    for (int x = 0; x < 4; x++) blend(row + 1, X + x, g1, 0.38, 0);
                    blend(row + 2, X, g8, 0.38, 0); blend(row + 2, X + 1, g8, 0.38, 0); blend(row + 3, X, g8, 0.38, 0); blend(row + 3, X + 1, g8, 0.38, 0);
                    blend(row + 2, X + 2, g9, 0.38, 0); blend(row + 2, X + 3, g9, 0.38, 0); blend(row + 3, X + 2, g9, 0.38, 0); blend(row + 3, X + 3, g9, 0.38, 0);
                    continue;
                }
                const unsigned char *t = CODE_RGB[b], *l = CODE_L[b], *r = CODE_R[b];
                unsigned char bt[3], bl[3], br[3];
                if (have_seed && (b == 2 || b == 18)) {   /* grass, oak leaves: the biome's colour */
                    code_rgb(b, c->col[idx].bi, c->col[idx].bj, bt); shade(bt, 0.70, bl); shade(bt, 0.86, br);
                    t = bt; l = bl; r = br;
                }
                if (b == 2 && code_at(c, idx, y + 1) == 78) { l = CODE_L[78]; r = CODE_R[78]; }   /* snowy grass: white sides */
                unsigned char nt[3], nl[3], nr[3];
                if (NIGHT || DAYLIT) {                           /* the top lit from above, each side by the block in front of it */
                    double ft[3], fl[3], fr[3];
                    if (HALF[b] || FLAT_ON[b] || STAIRS[b]) {   /* (too low to have a side of their own) */
                        light_f(elit(c, idx, FLAT_ON[b] ? y : y + 1), ft); memcpy(fl, ft, sizeof ft); memcpy(fr, ft, sizeof ft);
                    } else {
                        light_f(elit(c, idx, y + 1), ft);
                        light_f(e1 ? elit(c, i1, y) : elit(c, idx, y + 1), fr);
                        light_f(e2 ? elit(c, i2, y) : elit(c, idx, y + 1), fl);
                    }
                    scale3(t, ft, nt); scale3(l, fl, nl); scale3(r, fr, nr); t = nt; l = nl; r = nr;
                }
                if (HALF[b]) { shape(row, X, "....", ".TT.", "TTTT", "LLRR", t, l, r); continue; }
                if (FLAT_ON[b]) { shape(row, X, "....", "....", ".TT.", "TTTT", t, l, r); continue; }
                if (STAIRS[b]) {                       /* the high half's side, turned for this view */
                    static const unsigned char VIEW[4][4] = {{0, 1, 2, 3}, {2, 3, 1, 0}, {1, 0, 3, 2}, {3, 2, 0, 1}};
                    static const char *ST4[4][4] = {{"..T.", ".TTT", "TTRR", "LLRR"}, {".T..", "TTR.", "LLTT", "LLRR"},
                                                    {".T..", "TTT.", "LLTT", "LLRR"}, {"..T.", ".LTT", "TTRR", "LLRR"}};
                    const char *const *p = ST4[VIEW[k][(b - C_WSTAIRS) & 3]];
                    shape(row, X, p[0], p[1], p[2], p[3], t, l, r); continue;
                }
                cube(row, X, t, l, r);
                /* corner shadows: the top darker along the sides where a solid block stands one higher next to it
                 * (not when the block on top hides it: that covers the whole top) */
                if (y < 127 && !CLEAR[code_at(c, idx, y + 1)]) continue;
                int sol[8];                            /* -x, +x, -z, +z, then -x-z, +x-z, -x+z, +x+z (this view's) */
                static const signed char DX[8] = {-1, 1, 0, 0, -1, 1, -1, 1}, DZ[8] = {0, 0, -1, 1, -1, -1, 1, 1};
                for (int n = 0; n < 8; n++) {
                    int ax = lx + DX[n], az = lz + DZ[n];
                    sol[n] = 0;
                    if (ax < 0 || ax > 511 || az < 0 || az > 511) continue;
                    int j = orig_of(ax, az, k);
                    if (!c->col[j].exists || y + 1 > c->col[j].hi) continue;
                    int a = code_at(c, j, y + 1);
                    sol[n] = a && !CLEAR[a];
                }
                if (sol[0] | sol[1] | sol[2] | sol[3] | sol[4] | sol[5] | sol[6] | sol[7]) {
                    int cnt[6] = {sol[0] + sol[4], sol[2] + sol[4], sol[0] + sol[3] + sol[6], sol[3] + sol[7], sol[1] + sol[7], sol[2] + sol[1] + sol[5]};
                    static const signed char PR[6] = {0, 0, 1, 1, 1, 1}, PC[6] = {1, 2, 0, 1, 2, 3};
                    for (int n = 0; n < 6; n++) if (cnt[n]) darken(row + PR[n], X + PC[n], AO[cnt[n]]);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ tile pieces (CACHE/p-<world>-<view>-<rx>_<rz>.bin) */
/* A region's picture in view k, cut at the tile edges: per piece the tile, its place in it, and raw deflate of: each
 * row's drawn part (from, to: 2 bytes each; a region's picture is a diamond, so that's under half of it), then those
 * parts' alpha, rgb (premultiplied by alpha) and torch codes. Header: "BMP3", count; then 32-byte entries (the last
 * is the unpacked size); then the data. */
typedef struct { int tx, ty, x0, y0, w, h; uint32_t off, len, raw; } Piece;
#define PIECE_MAX (4 * T + 5 * (size_t)SW * T)    /* the most a piece unpacks to */
typedef struct { Piece *p; int n, cap; unsigned char *data; size_t dn, dcap; } Pieces;

static void turn_region(int *rx, int *rz, int k) { for (int i = 0; i < k; i++) { int a = *rx; *rx = -*rz - 1; *rz = a; } }

static void cut_strip(Pieces *ps, int X0, int Y0, unsigned char *tmp) {
    int w = S.s1 - S.s0, tx = floordiv(X0 + S.s0, T), x0 = X0 + S.s0 - tx * T;
    for (int r0 = 0; r0 < IH; ) {
        int ty = floordiv(Y0 + r0, T), r1 = imin(IH, (ty + 1) * T - Y0), h = r1 - r0;
        size_t n = 0;                                  /* each row's drawn part, and how much that is in all */
        static int from[T], to[T];
        for (int row = r0; row < r1; row++) {
            const unsigned char *m = S.mask + row * SW, *t = S.tor + row * SW;
            int a = 0, b = w;
            while (a < w && !m[a] && !t[a]) a++;
            while (b > a && !m[b - 1] && !t[b - 1]) b--;
            from[row - r0] = a; to[row - r0] = b; n += b - a;
        }
        if (n) {
            size_t raw = 4 * (size_t)h + 5 * n;
            unsigned char *al = tmp + 4 * h, *rgb = al + n, *tor = rgb + 3 * n;
            for (int row = r0; row < r1; row++) {
                int a = from[row - r0], m = to[row - r0] - a; size_t q = (size_t)row * SW + a;
                unsigned char *e = tmp + 4 * (row - r0); e[0] = a >> 8; e[1] = a; e[2] = (a + m) >> 8; e[3] = a + m;
                memcpy(al, S.mask + q, m); memcpy(rgb, S.rgb + 3 * q, 3 * m); memcpy(tor, S.tor + q, m);
                al += m; rgb += 3 * m; tor += m;
            }
            uLongf zn = compressBound(raw) + 64;       /* (raw deflate: a little over compressBound to be safe) */
            if (ps->dcap < ps->dn + zn) { ps->dcap = (ps->dn + zn) * 2; ps->data = xrealloc(ps->data, ps->dcap); }
            if (pack(ps->data + ps->dn, &zn, tmp, raw, 1, Z_DEFAULT_STRATEGY, -15) != Z_OK) { fprintf(stderr, "compress failed\n"); exit(2); }
            if (ps->n == ps->cap) { ps->cap = ps->cap ? ps->cap * 2 : 32; ps->p = xrealloc(ps->p, ps->cap * sizeof(Piece)); }
            Piece *p = &ps->p[ps->n++];
            p->tx = tx; p->ty = ty; p->x0 = x0; p->y0 = Y0 + r0 - ty * T; p->w = w; p->h = h;
            p->off = (uint32_t)ps->dn; p->len = (uint32_t)zn; p->raw = (uint32_t)raw;
            ps->dn += zn;
        }
        r0 = r1;
    }
}
static int save_pieces(const char *path, const Pieces *ps) {
    size_t hn = 8 + 32 * (size_t)ps->n;
    unsigned char *h = xmalloc(hn);
    memcpy(h, "BMP3", 4); put32(h + 4, ps->n);
    for (int i = 0; i < ps->n; i++) {
        unsigned char *e = h + 8 + 32 * i; const Piece *p = &ps->p[i];
        put32(e, (uint32_t)p->tx); put32(e + 4, (uint32_t)p->ty); put32(e + 8, p->x0); put32(e + 12, p->y0);
        put32(e + 16, (uint32_t)(p->w << 16 | p->h)); put32(e + 20, p->off); put32(e + 24, p->len); put32(e + 28, p->raw);
    }
    int r = write_file(path, h, hn, ps->data, ps->dn);
    free(h); return r;
}
/* the piece of tile (tx, ty) in a pieces file, unpacked into buf (PIECE_MAX); 0 if there is one */
static int load_piece(const char *path, int tx, int ty, Piece *out, unsigned char *buf) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char h[8], e[32]; int found = -1;
    if (fread(h, 1, 8, f) == 8 && !memcmp(h, "BMP3", 4)) {
        uint32_t n = be32(h + 4);
        for (uint32_t i = 0; i < n && n < 100000; i++) {
            if (fread(e, 1, 32, f) != 32) break;
            if ((int32_t)be32(e) == tx && (int32_t)be32(e + 4) == ty) {
                uint32_t x0 = be32(e + 8), y0 = be32(e + 12);
                out->tx = tx; out->ty = ty;
                out->w = be32(e + 16) >> 16; out->h = be32(e + 16) & 0xffff; out->off = be32(e + 20); out->len = be32(e + 24);
                out->raw = be32(e + 28);
                /* (our own file, but never trusted: it has to fit the tile, its rows the piece, and its data its size) */
                if (x0 > T || y0 > T || out->w < 1 || out->h < 1 || out->w > T || out->h > T) break;
                out->x0 = (int)x0; out->y0 = (int)y0;
                if (out->x0 + out->w > T || out->y0 + out->h > T) break;
                if (out->raw < 4u * out->h || out->raw > 4u * out->h + 5u * out->w * out->h || out->len > compressBound(out->raw) + 64) break;
                unsigned char *z = xmalloc(out->len);
                if (!fseek(f, 8 + 32 * (long)n + (long)out->off, SEEK_SET) && fread(z, 1, out->len, f) == out->len
                    && !unpack_raw(buf, out->raw, z, out->len)) {
                    size_t sum = 0; found = 0;
                    for (int r = 0; r < out->h; r++) {
                        int a = buf[4 * r] << 8 | buf[4 * r + 1], b = buf[4 * r + 2] << 8 | buf[4 * r + 3];
                        if (a > b || b > out->w) found = -1;
                        sum += b - a;
                    }
                    if (4 * (size_t)out->h + 5 * sum != out->raw) found = -1;
                }
                free(z); break;
            }
        }
    }
    fclose(f); return found;
}

/* ------------------------------------------------------------------ the world's regions and what was drawn last time */
/* what a run does with a region */
enum { KEEP,                /* drawn before, the same file: nothing to do */
       DRAW,                /* new, or changed: draw it */
       SAME_FILE,           /* (while reading the record: same size and time as last time) */
       CHECK };             /* (same: size or time differ; drawn again only if its contents do) */
typedef struct { int w, rx, rz; long long size, mtime; uint64_t hash; int dirty, gone; char path[1400]; } Region;

/* "r.<x>.<z>.mcr", the numbers written plainly (no "+", no leading zeros, no "-0") and inside MAX_REGION: the
 * same names beta_map.py takes. 0 if it is one. */
static int region_name(const char *s, int *rx, int *rz) {
    if (strncmp(s, "r.", 2)) return -1;
    s += 2;
    for (int i = 0; i < 2; i++) {
        int neg = *s == '-'; s += neg;
        if (*s < '0' || *s > '9' || (s[0] == '0' && s[1] >= '0' && s[1] <= '9') || (neg && s[0] == '0')) return -1;
        long v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (*s++ - '0'); if (v > MAX_REGION) return -1; }
        if (*s++ != '.') return -1;
        *(i ? rz : rx) = (int)(neg ? -v : v);
    }
    return strcmp(s, "mcr") ? -1 : 0;
}
/* where a region's picture goes in view k: its top-left pixel (X0, Y0); the region turned for that view */
static void region_origin(int rx, int rz, int k, int *trx, int *trz, int *X0, int *Y0) {
    turn_region(&rx, &rz, k);
    *trx = rx; *trz = rz; *X0 = (rx - rz) * 1024 - 1022; *Y0 = (rx + rz) * 512 - 254;
}
static Region *R; static int NR, CAPR;
static const char *WNAME[2] = {"overworld", "nether"};
static const char *ISO[2] = {"iso", "nether-iso"}, *FLAT[2] = {"flat", "nether"}, *HEIGHT[2] = {"height", "nether-height"};
#define NIGHT_FLAT "flat-night"
/* views 0..3, and 4..7 the same at night (the Overworld, with --night) */
static void iso_layer(char *out, size_t n, int w, int k) { snprintf(out, n, k >= 4 ? "%s%d-night" : "%s%d", ISO[w], k & 3); }
static int views(int w) { return NIGHT_ON && w == 0 ? 8 : 4; }

static void find_regions(const char *world) {
    for (int w = 0; w < 2; w++) {
        char dir[1100]; snprintf(dir, sizeof dir, w ? "%s/DIM-1/region" : "%s/region", world);
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            int rx, rz;
            if (region_name(e->d_name, &rx, &rz)) continue;
            char p[1400]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            struct stat st;
            if (stat(p, &st) || st.st_size <= 8192) continue;   /* beta_map.py: too small to have a chunk */
            if (NR == CAPR) { CAPR = CAPR ? CAPR * 2 : 64; R = xrealloc(R, CAPR * sizeof(Region)); }
            Region *g = &R[NR++]; memset(g, 0, sizeof *g);
            g->w = w; g->rx = rx; g->rz = rz; g->size = st.st_size;
#if defined(__linux__)
            g->mtime = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#else
            g->mtime = (long long)st.st_mtime * 1000000000LL;
#endif
            snprintf(g->path, sizeof g->path, "%s", p);
        }
        closedir(d);
    }
}
static uint64_t fnv(FILE *f) {                         /* the whole file's, read 64 KB at a time */
    static unsigned char b[65536]; size_t n; uint64_t h = 1469598103934665603ULL;
    rewind(f);
    while ((n = fread(b, 1, sizeof b, f)) > 0) for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

/* tiles to redo, per layer: a growing list of (x, y), made unique before use */
typedef struct { int *xy; int n, cap; } TileSet;
static void ts_add(TileSet *s, int x, int y) {
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 256; s->xy = xrealloc(s->xy, s->cap * 2 * sizeof(int)); }
    s->xy[2 * s->n] = x; s->xy[2 * s->n + 1] = y; s->n++;
}
static int cmp_xy(const void *a, const void *b) {
    const int *p = a, *q = b; return p[0] != q[0] ? (p[0] < q[0] ? -1 : 1) : p[1] != q[1] ? (p[1] < q[1] ? -1 : 1) : 0;
}
static void ts_unique(TileSet *s) {
    if (!s->n) return;
    qsort(s->xy, s->n, 2 * sizeof(int), cmp_xy);
    int m = 1;
    for (int i = 1; i < s->n; i++) if (cmp_xy(s->xy + 2 * i, s->xy + 2 * (m - 1))) { s->xy[2 * m] = s->xy[2 * i]; s->xy[2 * m + 1] = s->xy[2 * i + 1]; m++; }
    s->n = m;
}

static char STORE[1024], CACHE[1024], STAGE[1100];
static void pieces_path(char *out, size_t n, const Region *g, int k) { snprintf(out, n, "%s/p-%d-%d-%d_%d.bin", CACHE, g->w, k, g->rx, g->rz); }

/* Tiles: written and removed in STAGE (a removal is an empty file there), read from STAGE first; commit() moves
 * them into STORE at the end of a run that got that far. */
static void tile_path(char *out, size_t n, const char *base, const char *layer, int z, int x, int y) {
    snprintf(out, n, "%s/%s/%d/%d_%d.png", base, layer, z, x, y);
}
static void staged_dir(const char *layer, int z) { char d[1200]; snprintf(d, sizeof d, "%s/%s/%d", STAGE, layer, z); mkdirs(d); }
static void tile_write(const char *layer, int z, int x, int y, const unsigned char *px, int alpha) {
    char p[1200]; staged_dir(layer, z); tile_path(p, sizeof p, STAGE, layer, z, x, y);
    if (png_write(p, T, T, px, alpha)) { fprintf(stderr, "can't write %s\n", p); exit(1); }
}
static void tile_remove(const char *layer, int z, int x, int y) {
    char p[1200]; tile_path(p, sizeof p, STORE, layer, z, x, y);
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);                                 /* only if it's there now (or staged: then it's replaced) */
    tile_path(p, sizeof p, STAGE, layer, z, x, y);
    if (!f) { remove(p); return; }
    staged_dir(layer, z);
    if (write_file(p, "", 0, NULL, 0)) { fprintf(stderr, "can't write %s\n", p); exit(1); }
}
static int tile_read_rgb(const char *layer, int z, int x, int y, unsigned char *px) {
    char p[1200]; struct stat st;
    tile_path(p, sizeof p, STAGE, layer, z, x, y);
    if (stat(p, &st) == 0) return st.st_size ? png_read_rgb(p, px, T, T) : -1;   /* staged, or staged as removed */
    tile_path(p, sizeof p, STORE, layer, z, x, y);
    return png_read_rgb(p, px, T, T);
}

/* the tiles a region's picture covers in view k (0..3) */
static void iso_tiles(const Region *g, int k, TileSet *s) {
    int rx, rz, X0, Y0; region_origin(g->rx, g->rz, k, &rx, &rz, &X0, &Y0);
    for (int ty = floordiv(Y0, T); ty <= floordiv(Y0 + IH - 1, T); ty++)
        for (int tx = floordiv(X0, T); tx <= floordiv(X0 + IW - 1, T); tx++) ts_add(s, tx, ty);
}

/* ------------------------------------------------------------------ compose, zoom out */
typedef struct { int i, key0, key1; } Order;
static int cmp_order(const void *a, const void *b) {
    const Order *p = a, *q = b;
    return p->key0 != q->key0 ? (p->key0 < q->key0 ? -1 : 1) : p->key1 != q->key1 ? (p->key1 < q->key1 ? -1 : 1) : 0;
}
/* tile (tx, ty) of view k from the pieces of the regions over it, back to front, into buf; written (or removed if
 * nothing's there), with its torch layer. 1 if it has anything. View k + 4: view k at night (the same torches). */
static int compose_tile(int w, int k, int tx, int ty, unsigned char *buf, unsigned char *tb, unsigned char *planes, unsigned char *rgba) {
    Order *ord = xmalloc((NR + 1) * sizeof(Order)); int n = 0;
    const unsigned char *BG = k >= 4 ? BGS[2] : BGS[w];
    for (int i = 0; i < NR; i++) {
        const Region *g = &R[i];
        if (g->w != w || g->gone) continue;
        int rx, rz, X0, Y0; region_origin(g->rx, g->rz, k & 3, &rx, &rz, &X0, &Y0);
        if (X0 + IW <= tx * T || X0 >= (tx + 1) * T || Y0 + IH <= ty * T || Y0 >= (ty + 1) * T) continue;
        ord[n].i = i; ord[n].key0 = rx + rz; ord[n].key1 = rx; n++;
    }
    qsort(ord, n, sizeof(Order), cmp_order);
    for (int i = 0; i < T * T; i++) memcpy(buf + 3 * i, BG, 3);
    memset(tb, 0, T * T);
    int drawn = 0;
    for (int o = 0; o < n; o++) {
        char pp[1200]; Piece p;
        pieces_path(pp, sizeof pp, &R[ord[o].i], k);
        if (load_piece(pp, tx, ty, &p, planes)) continue;
        size_t pn = (p.raw - 4 * (size_t)p.h) / 5, s = 0;
        const unsigned char *al = planes + 4 * p.h, *rgb = al + pn, *tor = rgb + 3 * pn;
        for (int r = 0; r < p.h; r++) {
            int a0 = planes[4 * r] << 8 | planes[4 * r + 1], a1 = planes[4 * r + 2] << 8 | planes[4 * r + 3];
            for (int x = a0; x < a1; x++, s++) {
                int t = (p.y0 + r) * T + p.x0 + x, a = al[s];
                if (a) {                                /* covers torches of the regions behind */
                    drawn = 1; tb[t] = 0;
                    if (a == 255) memcpy(buf + 3 * t, rgb + 3 * s, 3);
                    else {
                        double f = 1 - a / 255.0;
                        for (int c = 0; c < 3; c++) buf[3 * t + c] = sat((int)(rgb[3 * s + c] + buf[3 * t + c] * f));
                    }
                }
                if (tor[s]) tb[t] = tor[s];
            }
        }
    }
    free(ord);
    char layer[64];
    iso_layer(layer, sizeof layer, w, k);
    if (drawn) tile_write(layer, 0, tx, ty, buf, 0); else tile_remove(layer, 0, tx, ty);
    if (k >= 4) return drawn;
    snprintf(layer, sizeof layer, "%s%d-torches", ISO[w], k);
    int any = 0;
    static const unsigned char TORCH[4][4] = {{0, 0, 0, 0}, {255, 214, 80, 255}, {200, 40, 30, 255}, {100, 75, 45, 255}};
    for (int i = 0; i < T * T; i++) {
        int v = tb[i] < 4 ? tb[i] : 0;
        memcpy(rgba + 4 * i, TORCH[v], 4); if (v) any = 1;
    }
    if (any) tile_write(layer, 0, tx, ty, rgba, 1); else tile_remove(layer, 0, tx, ty);
    return drawn;
}

/* The zoomed-out tiles (zoom -1 to MINZ) over the redone ones, made as those go by: the redone tiles come in Z order
 * (zorder below), so the four under each zoomed-out tile come one after another, and it's made in memory from them,
 * reading back only those not redone. One tile in the making per zoom. */
static struct { const char *layer; const unsigned char *BG; unsigned char *px[-MINZ], *child; int on[-MINZ], x[-MINZ], y[-MINZ], seen[-MINZ], have[-MINZ]; } Z;
static void half_into(int d, int qx, int qy, const unsigned char *src) {   /* src at half size, into quarter (qx, qy) */
    for (int y = 0; y < T / 2; y++) {
        const unsigned char *r1 = src + (size_t)(2 * y) * T * 3, *r2 = r1 + T * 3;
        unsigned char *o = Z.px[d] + ((size_t)(qy * (T / 2) + y) * T + qx * (T / 2)) * 3;
        for (int x = 0; x < T / 2; x++)
            for (int c = 0; c < 3; c++) o[3 * x + c] = (r1[6 * x + c] + r1[6 * x + 3 + c] + r2[6 * x + c] + r2[6 * x + 3 + c]) >> 2;
    }
}
static void zoom_feed(int d, int x, int y, const unsigned char *px);
static void zoom_finish(int d) {                       /* the tile in the making at zoom -1 - d: done */
    if (!Z.on[d]) return;
    Z.on[d] = 0;
    for (int q = 0; q < 4; q++)
        if (!(Z.seen[d] >> q & 1) && !tile_read_rgb(Z.layer, -d, Z.x[d] * 2 + (q & 1), Z.y[d] * 2 + (q >> 1), Z.child)) {
            half_into(d, q & 1, q >> 1, Z.child); Z.have[d] = 1;
        }
    if (Z.have[d]) tile_write(Z.layer, -1 - d, Z.x[d], Z.y[d], Z.px[d], 0); else tile_remove(Z.layer, -1 - d, Z.x[d], Z.y[d]);
    if (d + 1 < -MINZ) zoom_feed(d + 1, Z.x[d], Z.y[d], Z.have[d] ? Z.px[d] : NULL);
}
/* tile (x, y) one zoom in from zoom -1 - d is done: its pixels, or NULL if it's empty */
static void zoom_feed(int d, int x, int y, const unsigned char *px) {
    int X = floordiv(x, 2), Y = floordiv(y, 2), q = (x - 2 * X) + 2 * (y - 2 * Y);
    if (Z.on[d] && (Z.x[d] != X || Z.y[d] != Y)) zoom_finish(d);
    if (!Z.on[d]) {
        Z.on[d] = 1; Z.x[d] = X; Z.y[d] = Y; Z.seen[d] = Z.have[d] = 0;
        for (int j = 0; j < T * T; j++) memcpy(Z.px[d] + 3 * j, Z.BG, 3);
    }
    Z.seen[d] |= 1 << q;
    if (px) { half_into(d, q & 1, q >> 1, px); Z.have[d] = 1; }
}
static void zoom_start(const char *layer, const unsigned char *BG) { Z.layer = layer; Z.BG = BG; }
static void zoom_end(void) { for (int d = 0; d < -MINZ; d++) zoom_finish(d); }

/* Z order: the bits of x and y interleaved (from 2^20 up, so negative ones sort too), so tiles that share a
 * zoomed-out tile, at every zoom, are next to each other */
static uint64_t zkey(int x, int y) {
    uint64_t k = 0; uint32_t a = (uint32_t)(x + (1 << 20)), b = (uint32_t)(y + (1 << 20));
    for (int i = 0; i < 22; i++) k |= (uint64_t)(a >> i & 1) << (2 * i) | (uint64_t)(b >> i & 1) << (2 * i + 1);
    return k;
}
static int cmp_z(const void *a, const void *b) {
    const int *p = a, *q = b; uint64_t m = zkey(p[0], p[1]), n = zkey(q[0], q[1]);
    return m < n ? -1 : m > n;
}
static void zorder(TileSet *s) { ts_unique(s); qsort(s->xy, s->n, 2 * sizeof(int), cmp_z); }

/* ------------------------------------------------------------------ summary.json: extents and torch tiles */
static int list_tiles(const char *layer, int **xy) {
    char d[1200]; snprintf(d, sizeof d, "%s/%s/0", STORE, layer);
    DIR *dd = opendir(d); int n = 0, cap = 0; *xy = NULL;
    if (!dd) return 0;
    struct dirent *e;
    while ((e = readdir(dd))) {
        int x, y; char tail[8];
        if (sscanf(e->d_name, "%d_%d.%7s", &x, &y, tail) != 3 || strcmp(tail, "png")) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; *xy = xrealloc(*xy, cap * 2 * sizeof(int)); }
        (*xy)[2 * n] = x; (*xy)[2 * n + 1] = y; n++;
    }
    closedir(dd);
    return n;
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void summary(void) {
    char path[1200]; snprintf(path, sizeof path, "%s/summary.json", CACHE);
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "can't write %s\n", path); exit(1); }
    fprintf(f, "{\"layers\": {");
    int first = 1;
    for (int w = 0; w < 2; w++) {
        int n = 0, x0 = 0, z0 = 0, x1 = 0, z1 = 0;
        for (int i = 0; i < NR; i++) if (R[i].w == w && !R[i].gone) {
            if (!n++) { x0 = x1 = R[i].rx; z0 = z1 = R[i].rz; }
            x0 = imin(x0, R[i].rx); x1 = imax(x1, R[i].rx); z0 = imin(z0, R[i].rz); z1 = imax(z1, R[i].rz);
        }
        if (!n) continue;
        fprintf(f, "%s\"%s\": {\"bounds\": [%d, %d, %d, %d]}", first ? "" : ", ", FLAT[w], x0 * T, z0 * T, (x1 + 1) * T, (z1 + 1) * T);
        if (views(w) > 4) fprintf(f, ", \"%s\": {\"bounds\": [%d, %d, %d, %d]}", NIGHT_FLAT, x0 * T, z0 * T, (x1 + 1) * T, (z1 + 1) * T);
        first = 0;
        for (int k = 0; k < views(w); k++) {
            char layer[64]; int *xy; iso_layer(layer, sizeof layer, w, k);
            int m = list_tiles(layer, &xy);
            if (m) {
                int a = xy[0], b = xy[1], c = xy[0], d = xy[1];
                for (int i = 1; i < m; i++) { a = imin(a, xy[2 * i]); b = imin(b, xy[2 * i + 1]); c = imax(c, xy[2 * i]); d = imax(d, xy[2 * i + 1]); }
                fprintf(f, ", \"%s\": {\"bounds\": [%d, %d, %d, %d]}", layer, a * T, b * T, (c + 1) * T, (d + 1) * T);
            } else fprintf(f, ", \"%s\": {\"bounds\": null}", layer);
            free(xy);
            if (k >= 4) continue;
            snprintf(layer, sizeof layer, "%s%d-torches", ISO[w], k);
            m = list_tiles(layer, &xy);
            char **names = xmalloc((m + 1) * sizeof(char *));
            for (int i = 0; i < m; i++) { names[i] = xmalloc(32); snprintf(names[i], 32, "%d,%d", xy[2 * i], xy[2 * i + 1]); }
            qsort(names, m, sizeof(char *), cmp_str);   /* (sorted as text, like beta_map.py) */
            fprintf(f, ", \"%s\": {\"list\": [", layer);
            for (int i = 0; i < m; i++) { fprintf(f, "%s\"%s\"", i ? ", " : "", names[i]); free(names[i]); }
            fprintf(f, "]}");
            free(names); free(xy);
        }
    }
    fprintf(f, "}}\n");
    fclose(f);
}

/* ------------------------------------------------------------------ the run */
/* every layer's every zoom folder: fn(layer, z) */
static void each_layer(void (*fn)(const char *, int)) {
    for (int w = 0; w < 2; w++) {
        const char *names[2] = {FLAT[w], HEIGHT[w]};
        for (int j = 0; j < 2; j++) for (int z = 0; z >= MINZ; z--) fn(names[j], z);
        for (int k = 0; k < 4; k++) {
            char layer[64];
            snprintf(layer, sizeof layer, "%s%d", ISO[w], k);
            for (int z = 0; z >= MINZ; z--) fn(layer, z);
            snprintf(layer, sizeof layer, "%s%d-torches", ISO[w], k);
            for (int z = 0; z >= MINZ; z--) fn(layer, z);
            if (w) continue;                           /* the night layers, drawn or not (so they go when it's off) */
            iso_layer(layer, sizeof layer, w, k + 4);
            for (int z = 0; z >= MINZ; z--) fn(layer, z);
        }
    }
    for (int z = 0; z >= MINZ; z--) fn(NIGHT_FLAT, z);
}
/* the tile file names (x_y.png) in a folder: fn(folder, name) for each */
static void each_png(const char *dir, void (*fn)(const char *, const char *, const char *, int), const char *layer, int z) {
    DIR *dd = opendir(dir); struct dirent *e;
    if (!dd) return;
    while ((e = readdir(dd))) {
        size_t n = strlen(e->d_name);
        if (n > 4 && !strcmp(e->d_name + n - 4, ".png")) fn(dir, e->d_name, layer, z);
    }
    closedir(dd);
}
static void drop_staged(const char *dir, const char *name, const char *layer, int z) {
    (void)layer; (void)z; char p[1500]; snprintf(p, sizeof p, "%s/%s", dir, name); remove(p);
}
static void clear_stage_dir(const char *layer, int z) {   /* what a run that stopped early left staged */
    char d[1200]; snprintf(d, sizeof d, "%s/%s/%d", STAGE, layer, z); each_png(d, drop_staged, layer, z);
}
static void unstage_tile(const char *dir, const char *name, const char *layer, int z) {
    char from[1500], to[1500], d[1200]; struct stat st;
    snprintf(from, sizeof from, "%s/%s", dir, name);
    snprintf(d, sizeof d, "%s/%s/%d", STORE, layer, z); snprintf(to, sizeof to, "%s/%s", d, name);
    if (stat(from, &st)) return;
    if (!st.st_size) { remove(to); remove(from); return; }   /* staged as removed */
    mkdirs(d);
    if (move_over(from, to)) { fprintf(stderr, "can't move %s into place\n", from); exit(1); }
}
static void commit_dir(const char *layer, int z) {
    char d[1200]; snprintf(d, sizeof d, "%s/%s/%d", STAGE, layer, z); each_png(d, unstage_tile, layer, z);
}
static void remove_live(const char *dir, const char *name, const char *layer, int z) {
    int x, y;
    (void)dir; if (sscanf(name, "%d_%d.png", &x, &y) == 2) tile_remove(layer, z, x, y);
}
static void stage_remove_dir(const char *layer, int z) {
    char d[1200]; snprintf(d, sizeof d, "%s/%s/%d", STORE, layer, z); each_png(d, remove_live, layer, z);
}
/* starting over (a new drawing version, or a record that doesn't match the tiles): every tile there
 * now is staged as removed (the ones drawn again replace that), and the old pieces go */
static void start_over(void) {
    each_layer(stage_remove_dir);
    DIR *dd = opendir(CACHE); struct dirent *e;
    if (!dd) return;
    while ((e = readdir(dd))) {
        size_t n = strlen(e->d_name);
        if (!strncmp(e->d_name, "p-", 2) && n > 4 && !strcmp(e->d_name + n - 4, ".bin")) {
            char p[1500]; snprintf(p, sizeof p, "%s/%s", CACHE, e->d_name); remove(p);
        }
    }
    closedir(dd);
}

/* the first line of a file, or "" */
static void first_line(const char *path, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    out[0] = 0;
    if (!f) return;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: beta-map-draw WORLD CACHE STORE [--png-level 0..9] [--seed N] [--night]\n(run by beta_map.py)\n"); return 1; }
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--png-level") && i + 1 < argc) png_level = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) biome_init(strtoll(argv[++i], NULL, 10));   /* the world's: biome colours */
        else if (!strcmp(argv[i], "--night")) NIGHT_ON = 1;
    }
    if (png_level < 0 || png_level > 9) png_level = 1;
    tables(); night_tables();
    snprintf(CACHE, sizeof CACHE, "%s", argv[2]); snprintf(STORE, sizeof STORE, "%s", argv[3]);
    snprintf(STAGE, sizeof STAGE, "%s/.next", STORE);
    mkdirs(CACHE); mkdirs(STORE);
    each_layer(clear_stage_dir);
    find_regions(argv[1]);

    /* what was drawn last time: the record's first line names the version and the run, and the tiles'
     * mark has to say the same, or the tiles aren't the ones the record describes */
    char statep[1200], markp[1200], head[256], mark[256], want[64];
    snprintf(statep, sizeof statep, "%s/state.txt", CACHE); snprintf(markp, sizeof markp, "%s/.drawn", STORE);
    first_line(statep, head, sizeof head); first_line(markp, mark, sizeof mark);
    const char *ver = NIGHT_ON ? DRAW_VERSION "n" : DRAW_VERSION;   /* (night on or off: everything is drawn again) */
    snprintf(want, sizeof want, "beta-map-draw %s run ", ver);
    int same_version = head[0] && !strncmp(head, want, strlen(want)) && !strcmp(head, mark);
    FILE *sf = same_version ? fopen(statep, "r") : NULL;
    if (sf) {
        char line[512];
        if (!fgets(line, sizeof line, sf)) line[0] = 0;   /* (the first line, read above) */
        while (fgets(line, sizeof line, sf)) {
            int w, rx, rz; long long size, mtime; unsigned long long hash;
            if (sscanf(line, "%d %d %d %lld %lld %llx", &w, &rx, &rz, &size, &mtime, &hash) != 6) continue;
            if (w < 0 || w > 1 || rx < -MAX_REGION || rx > MAX_REGION || rz < -MAX_REGION || rz > MAX_REGION) continue;
            int found = 0;
            for (int i = 0; i < NR; i++) if (R[i].w == w && R[i].rx == rx && R[i].rz == rz && !R[i].gone) {
                found = 1; R[i].hash = hash;
                R[i].dirty = R[i].size == size && R[i].mtime == mtime ? SAME_FILE : CHECK;
            }
            if (!found) {                               /* gone since: its tiles change */
                if (NR == CAPR) { CAPR = CAPR ? CAPR * 2 : 64; R = xrealloc(R, CAPR * sizeof(Region)); }
                Region *g = &R[NR++]; memset(g, 0, sizeof *g); g->w = w; g->rx = rx; g->rz = rz; g->gone = 1;
            }
        }
        fclose(sf);
    }
    if (!same_version) { start_over(); for (int i = 0; i < NR; i++) R[i].dirty = DRAW; }
    for (int i = 0; i < NR; i++) {
        if (R[i].gone) { R[i].dirty = DRAW; continue; }
        if (R[i].dirty == KEEP) R[i].dirty = DRAW;     /* not in the record: new */
        else if (R[i].dirty == SAME_FILE) {            /* unchanged, if its pieces are all there */
            R[i].dirty = KEEP;
            for (int k = 0; k < views(R[i].w); k++) {
                char p[1200]; pieces_path(p, sizeof p, &R[i], k);
                FILE *t = fopen(p, "rb");
                if (t) fclose(t); else R[i].dirty = DRAW;
            }
        }
    }

    int nw[2] = {0, 0}, todo = 0, done = 0;
    for (int i = 0; i < NR; i++) if (!R[i].gone) nw[R[i].w]++;
    for (int i = 0; i < NR; i++) if (R[i].dirty) todo++;
    printf("%d Overworld and %d Nether region(s); %d to check or draw\n", nw[0], nw[1], todo); fflush(stdout);

    for (int w = 0; w < 2; w++) {
        char d[1200];
        snprintf(d, sizeof d, "%s/%s/0", STORE, FLAT[w]); mkdirs(d);
        snprintf(d, sizeof d, "%s/%s/0", STORE, HEIGHT[w]); mkdirs(d);
        for (int k = 0; k < 4; k++) {
            snprintf(d, sizeof d, "%s/%s%d/0", STORE, ISO[w], k); mkdirs(d);
            snprintf(d, sizeof d, "%s/%s%d-torches/0", STORE, ISO[w], k); mkdirs(d);
            if (k + 4 < views(w)) { char layer[64]; iso_layer(layer, sizeof layer, w, k + 4); snprintf(d, sizeof d, "%s/%s/0", STORE, layer); mkdirs(d); }
        }
    }
    if (NIGHT_ON) { char d[1200]; snprintf(d, sizeof d, "%s/%s/0", STORE, NIGHT_FLAT); mkdirs(d); }
    TileSet iso_dirty[2][4] = {{{0}}}, flat_dirty[2] = {{0}};
    Columns c = {0};
    c.col = xmalloc(T * T * sizeof(Col));
    c.gr = xmalloc(T * T); c.rowmin = xmalloc(T * T); c.water = xmalloc(T * T); c.toplit = xmalloc(T * T);
    unsigned char *flat = xmalloc(3 * T * T), *hp = xmalloc(3 * T * T), *tmp = xmalloc(PIECE_MAX);
    unsigned char *nflat = NIGHT_ON ? xmalloc(3 * T * T) : NULL;
    S.rgb = xmalloc(3 * (size_t)SW * IH); S.mask = xmalloc((size_t)SW * IH); S.wet = xmalloc((size_t)SW * IH);
    S.under = xmalloc(3 * (size_t)SW * IH); S.under_a = xmalloc((size_t)SW * IH); S.tor = xmalloc((size_t)SW * IH);
    Reader rd = {0}; rd.rows = xmalloc((size_t)KEEP_ROWS * 32 * CHUNK_BYTES);
    static const int S0[5] = {0, 510, 1022, 1534, 2046}, S1[5] = {510, 1022, 1534, 2046, 2048};
    for (int i = 0; i < NR; i++) {
        Region *g = &R[i];
        if (!g->dirty) continue;
        char p[1200];
        if (!g->gone) {
            rd.f = fopen(g->path, "rb");               /* (gone while we looked: as if it weren't there) */
            if (!rd.f || fseeko(rd.f, 0, SEEK_END) || (rd.len = ftello(rd.f)) < 8192 || fseeko(rd.f, 0, SEEK_SET)
                || fread(rd.head, 1, 4096, rd.f) != 4096) { if (rd.f) fclose(rd.f); rd.f = NULL; g->gone = 1; }
        }
        if (g->gone) {
            for (int k = 0; k < 8; k++) { if (k < 4) iso_tiles(g, k, &iso_dirty[g->w][k]); pieces_path(p, sizeof p, g, k); remove(p); }
            ts_add(&flat_dirty[g->w], g->rx, g->rz);
            tile_remove(FLAT[g->w], 0, g->rx, g->rz); tile_remove(HEIGHT[g->w], 0, g->rx, g->rz);
            if (views(g->w) > 4) tile_remove(NIGHT_FLAT, 0, g->rx, g->rz);
            done++; continue;
        }
        uint64_t h = fnv(rd.f);
        int drawn_before = 1;
        for (int k = 0; k < views(g->w) && drawn_before; k++) { pieces_path(p, sizeof p, g, k); FILE *t = fopen(p, "rb"); if (t) fclose(t); else drawn_before = 0; }
        if (g->dirty == CHECK && h == g->hash && drawn_before) { g->dirty = KEEP; fclose(rd.f); rd.f = NULL; done++; continue; }
        g->hash = h; g->dirty = DRAW;
        printf("  drawing %s r.%d.%d (%d/%d)\n", WNAME[g->w], g->rx, g->rz, ++done, todo); fflush(stdout);
        int night = views(g->w) > 4;
        read_region(&rd, g->w == 1, g->rx, g->rz, &c, flat, hp, night ? nflat : NULL);
        fclose(rd.f); rd.f = NULL;
        tile_write(FLAT[g->w], 0, g->rx, g->rz, flat, 0);
        tile_write(HEIGHT[g->w], 0, g->rx, g->rz, hp, 0);
        if (night) tile_write(NIGHT_FLAT, 0, g->rx, g->rz, nflat, 0);
        ts_add(&flat_dirty[g->w], g->rx, g->rz);
        for (int k = 0; k < views(g->w); k++) {        /* (4..7: the same views at night) */
            int rx, rz, X0, Y0; region_origin(g->rx, g->rz, k & 3, &rx, &rz, &X0, &Y0);
            Pieces ps = {0};
            NIGHT = k >= 4; DAYLIT = g->w == 0 && k < 4;
            for (int s = 0; s < 5; s++) { S.s0 = S0[s]; S.s1 = S1[s]; draw_strip(&c, k & 3); cut_strip(&ps, X0, Y0, tmp); }
            NIGHT = 0; DAYLIT = 0;
            pieces_path(p, sizeof p, g, k);
            if (save_pieces(p, &ps)) { fprintf(stderr, "can't write %s\n", p); return 1; }
            free(ps.p); free(ps.data);
            if (k < 4) iso_tiles(g, k, &iso_dirty[g->w][k]);
        }
    }
    if (rd.raw_ok) inflateEnd(&rd.zraw);
    if (rd.any_ok) inflateEnd(&rd.zany);
    free(rd.in); free(rd.out); free(rd.rows); free(c.codes); free(c.light); free(c.gr); free(c.rowmin); free(c.water); free(c.toplit);
    free(S.rgb); free(S.mask); free(S.wet); free(S.under); free(S.under_a); free(S.tor);
    free(c.col);

    /* the tiles those regions touch, and the zoomed-out ones over them as they go by */
    unsigned char *buf = xmalloc(3 * T * T), *tb = xmalloc(T * T), *rgba = xmalloc(4 * T * T);
    for (int d = 0; d < -MINZ; d++) Z.px[d] = xmalloc(3 * T * T);
    Z.child = hp;
    for (int w = 0; w < 2; w++) {
        if (flat_dirty[w].n) {
            zorder(&flat_dirty[w]); zoom_start(FLAT[w], BGS[w]);
            for (int i = 0; i < flat_dirty[w].n; i++) {
                int x = flat_dirty[w].xy[2 * i], y = flat_dirty[w].xy[2 * i + 1];
                zoom_feed(0, x, y, tile_read_rgb(FLAT[w], 0, x, y, flat) ? NULL : flat);
            }
            zoom_end();
            if (views(w) > 4) {
                zoom_start(NIGHT_FLAT, BGS[2]);
                for (int i = 0; i < flat_dirty[w].n; i++) {
                    int x = flat_dirty[w].xy[2 * i], y = flat_dirty[w].xy[2 * i + 1];
                    zoom_feed(0, x, y, tile_read_rgb(NIGHT_FLAT, 0, x, y, flat) ? NULL : flat);
                }
                zoom_end();
            }
        }
        for (int k = 0; k < views(w); k++) {
            TileSet *s = &iso_dirty[w][k & 3];
            if (!s->n) continue;
            if (k < 4) zorder(s);
            char layer[64]; iso_layer(layer, sizeof layer, w, k);
            printf("  %s: %d tile(s) to redo\n", layer, s->n); fflush(stdout);
            zoom_start(layer, k >= 4 ? BGS[2] : BGS[w]);
            for (int i = 0; i < s->n; i++) {
                int x = s->xy[2 * i], y = s->xy[2 * i + 1];
                zoom_feed(0, x, y, compose_tile(w, k, x, y, buf, tb, tmp, rgba) ? buf : NULL);
            }
            zoom_end();
        }
    }
    for (int d = 0; d < -MINZ; d++) free(Z.px[d]);
    free(buf); free(tb); free(rgba); free(flat); free(nflat); free(hp); free(tmp); free(png_buf);
    for (int w = 0; w < 2; w++) { free(flat_dirty[w].xy); for (int k = 0; k < 4; k++) free(iso_dirty[w][k].xy); }

    /* everything's drawn: the staged tiles go into place, then the record and the tiles' mark, with a new run id
     * (stopped before this, the site still has the last good map; stopped during it, the record and the mark don't
     * match, so the next run starts over) */
    each_layer(commit_dir);
    char line[128], tmpstate[1300];
    snprintf(line, sizeof line, "beta-map-draw %s run %lx-%lx\n", ver, (unsigned long)time(NULL), (unsigned long)clock());
    snprintf(tmpstate, sizeof tmpstate, "%s.tmp", statep);
    sf = fopen(tmpstate, "w");
    if (!sf) { fprintf(stderr, "can't write %s\n", tmpstate); return 1; }
    fputs(line, sf);
    for (int i = 0; i < NR; i++) if (!R[i].gone)
        fprintf(sf, "%d %d %d %lld %lld %016llx\n", R[i].w, R[i].rx, R[i].rz, R[i].size, R[i].mtime, (unsigned long long)R[i].hash);
    if (fclose(sf) || move_over(tmpstate, statep)) { fprintf(stderr, "can't write %s\n", statep); return 1; }
    if (write_file(markp, line, strlen(line), NULL, 0)) { fprintf(stderr, "can't write %s\n", markp); return 1; }
    summary();
    printf("done\n");
    return 0;
}
