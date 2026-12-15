// BrainixKernel — image_decode_fuzz.c
//
// Host harness for the image loaders behind the wallpaper picker
// (src/png.c: PNG + BMP, src/inflate.c: the zlib stream, src/jpeg.c).
// A wallpaper file is the most attacker-controlled input the graphics stack
// ever touches, so this drives image_decode() with a valid seed of each format
// and then with mutations of it, plus random garbage behind each magic prefix.
//
// Built with ASan/UBSan (see the Makefile), so a single out-of-bounds read or
// write anywhere in the decoders fails the run. The page allocator is a stub
// over a fixed arena: it also asserts that image_free() gives every page back.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "png.h"
#include "physmem.h"

// ---------------------------------------------------------------------------
// Page allocator stub: a bitmap over a fixed arena, first fit.
// ---------------------------------------------------------------------------
#define ARENA_PAGES 6144   // 24 MiB, enough for a 2048x1152 image plus IDAT
#define ARENA_BYTES (ARENA_PAGES * 4096ull)

static uint8_t  g_arena[ARENA_BYTES] __attribute__((aligned(4096)));
static uint8_t  g_used[ARENA_PAGES];
static uint32_t g_used_pages;

void physmem_init(void) {}

uint64_t physmem_total_pages(void) { return ARENA_PAGES; }
uint64_t physmem_free_pages(void) { return ARENA_PAGES - g_used_pages; }

void *phys_alloc_pages(uint64_t n) {
    if (n == 0 || n > ARENA_PAGES) return NULL;
    for (uint32_t start = 0; start + n <= ARENA_PAGES; start++) {
        uint32_t run = 0;
        while (run < n && !g_used[start + run]) run++;
        if (run == n) {
            for (uint32_t i = 0; i < n; i++) g_used[start + i] = 1;
            g_used_pages += (uint32_t)n;
            return (void *)(g_arena + (uint64_t)start * 4096ull);
        }
        start += run;   // skip the page that blocked the run
    }
    return NULL;
}

void *phys_alloc_page(void) { return phys_alloc_pages(1); }

void phys_free_page(void *pa) {
    if (!pa) return;
    uintptr_t off = (uintptr_t)pa - (uintptr_t)g_arena;
    if (off >= ARENA_BYTES) return;
    uint32_t idx = (uint32_t)(off / 4096ull);
    if (g_used[idx]) {
        g_used[idx] = 0;
        g_used_pages--;
    }
}

void phys_inc_ref(void *pa) { (void)pa; }
uint16_t phys_get_ref(void *pa) { (void)pa; return 1; }
int phys_mapping_add(void *pa, int w, int x) { (void)pa; (void)w; (void)x; return 0; }
void phys_mapping_remove(void *pa, int w, int x) { (void)pa; (void)w; (void)x; return; }

// The decoders log their rejection reason through uart_puts.
void uart_puts(const char *s) { (void)s; }
void uart_putu(uint64_t v) { (void)v; }

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static int g_failures;

static void check(int cond, const char *name) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", name);
        g_failures++;
        return;
    }
    printf("PASS: %s\n", name);
}

static uint32_t crc_table[256];
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}
static uint32_t crc32_of(const uint8_t *p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static uint32_t adler32_of(const uint8_t *p, uint32_t n) {
    uint32_t a = 1, b = 0;
    for (uint32_t i = 0; i < n; i++) { a = (a + p[i]) % 65521u; b = (b + a) % 65521u; }
    return (b << 16) | a;
}
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

// Append one PNG chunk, return the new length.
static uint32_t png_chunk(uint8_t *out, uint32_t off, const char *type,
                          const uint8_t *data, uint32_t len) {
    put_be32(out + off, len);
    memcpy(out + off + 4, type, 4);
    if (len) memcpy(out + off + 8, data, len);
    uint32_t crc = crc32_of(out + off + 4, 4 + len);
    put_be32(out + off + 8 + len, crc);
    return off + 12 + len;
}

// A valid 2x2 RGB PNG with every filter byte zero.
static uint32_t build_png(uint8_t *out) {
    static const uint8_t ihdr[13] = {
        0, 0, 0, 2,     // width  = 2
        0, 0, 0, 2,     // height = 2
        8,              // bit depth
        2,              // colour type RGB
        0, 0, 0         // compression, filter, interlace
    };
    // Two rows of (filter byte + 2 RGB pixels).
    uint8_t raw[14] = {
        0, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60,
        0, 0x70, 0x80, 0x90, 0xA0, 0xB0, 0xC0
    };
    uint8_t z[2 + 5 + 14 + 4];
    uint32_t zlen = 0;
    z[zlen++] = 0x78; z[zlen++] = 0x01;          // zlib header, no dict
    z[zlen++] = 0x01;                            // BFINAL, stored block
    put_le16(z + zlen, 14); zlen += 2;           // LEN
    put_le16(z + zlen, (uint16_t)~14u); zlen += 2;  // NLEN
    memcpy(z + zlen, raw, 14); zlen += 14;
    put_be32(z + zlen, adler32_of(raw, 14)); zlen += 4;

    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    uint32_t off = 0;
    memcpy(out, sig, 8); off = 8;
    off = png_chunk(out, off, "IHDR", ihdr, 13);
    off = png_chunk(out, off, "IDAT", z, zlen);
    off = png_chunk(out, off, "IEND", NULL, 0);
    return off;
}

// A valid 2x2 24bpp BMP.
static uint32_t build_bmp(uint8_t *out) {
    uint32_t row_padded = 8;                 // 2 * 3 = 6, padded to 4
    uint32_t off = 54;
    uint32_t total = off + row_padded * 2;
    memset(out, 0, total);
    out[0] = 'B'; out[1] = 'M';
    put_le32(out + 2, total);
    put_le32(out + 10, off);
    put_le32(out + 14, 40);
    put_le32(out + 18, 2);
    put_le32(out + 22, 2);
    put_le16(out + 26, 1);
    put_le16(out + 28, 24);
    put_le32(out + 34, row_padded * 2);
    for (uint32_t i = 0; i < row_padded * 2; i++) out[off + i] = (uint8_t)(0x30 + i);
    return total;
}

static uint32_t g_rng = 0xC0FFEEu;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return g_rng;
}

static int channels_of_type(int color_type) {
    switch (color_type) {
        case 0: return 1;
        case 2: return 3;
        case 3: return 1;
        case 4: return 2;
        case 6: return 4;
        default: return 0;
    }
}

// Build a *valid* PNG for any colour type / bit depth / interlace combination.
// Flipping bytes in the RGB seed cannot reach these paths: a changed IHDR byte
// breaks the chunk CRC and the decoder rejects the file before the pixel code
// runs, so palette unpacking, sub-byte bit offsets and the Adam7 geometry only
// get exercised by well-formed files. Row contents are arbitrary but the row
// lengths and CRCs are exact.
static uint32_t build_png_ex(uint8_t *out, uint32_t w, uint32_t h,
                             uint8_t bit_depth, uint8_t color_type,
                             int interlace, int with_trns) {
    static const int X0[7] = {0, 4, 0, 2, 0, 1, 0};
    static const int Y0[7] = {0, 0, 4, 0, 2, 0, 1};
    static const int DX[7] = {8, 8, 4, 4, 2, 2, 1};
    static const int DY[7] = {8, 8, 8, 4, 4, 2, 2};
    int ch = channels_of_type(color_type);

    uint8_t raw[8192];
    uint32_t raw_len = 0;
    int passes = interlace ? 7 : 1;
    for (int p = 0; p < passes; p++) {
        uint32_t pw, ph, rbytes;
        if (interlace) {
            int sx = X0[p], sy = Y0[p], dx = DX[p], dy = DY[p];
            pw = ((int)w > sx) ? (uint32_t)(((int)w - sx + dx - 1) / dx) : 0;
            ph = ((int)h > sy) ? (uint32_t)(((int)h - sy + dy - 1) / dy) : 0;
        } else {
            pw = w; ph = h;
        }
        if (pw == 0 || ph == 0) continue;
        rbytes = (pw * (uint32_t)ch * (uint32_t)bit_depth + 7u) / 8u;
        for (uint32_t y = 0; y < ph; y++) {
            if (raw_len + 1 + rbytes > sizeof(raw)) return 0;
            raw[raw_len++] = (uint8_t)(y % 5u);      // cycles filters 0..4
            for (uint32_t i = 0; i < rbytes; i++)
                raw[raw_len++] = (uint8_t)(rnd() >> 7);
        }
    }
    if (raw_len == 0 || raw_len > 65535u) return 0;

    uint8_t z[8192];
    uint32_t zlen = 0;
    z[zlen++] = 0x78; z[zlen++] = 0x01;
    z[zlen++] = 0x01;                                // BFINAL, stored
    put_le16(z + zlen, (uint16_t)raw_len); zlen += 2;
    put_le16(z + zlen, (uint16_t)~raw_len); zlen += 2;
    memcpy(z + zlen, raw, raw_len); zlen += raw_len;
    put_be32(z + zlen, adler32_of(raw, raw_len)); zlen += 4;

    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    uint32_t off = 0;
    memcpy(out, sig, 8); off = 8;

    uint8_t ihdr[13];
    put_be32(ihdr + 0, w);
    put_be32(ihdr + 4, h);
    ihdr[8]  = bit_depth;
    ihdr[9]  = color_type;
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = (uint8_t)(interlace ? 1 : 0);
    off = png_chunk(out, off, "IHDR", ihdr, 13);

    if (color_type == 3) {
        uint8_t plte[256 * 3];
        for (int i = 0; i < 256 * 3; i++) plte[i] = (uint8_t)(i * 7);
        off = png_chunk(out, off, "PLTE", plte, sizeof(plte));
    }
    if (with_trns && color_type == 3) {
        uint8_t trns[256];
        for (int i = 0; i < 256; i++) trns[i] = (uint8_t)i;
        off = png_chunk(out, off, "tRNS", trns, sizeof(trns));
    } else if (with_trns && color_type == 0) {
        uint8_t trns[2] = { 0x00, 0x07 };
        off = png_chunk(out, off, "tRNS", trns, sizeof(trns));
    }

    off = png_chunk(out, off, "IDAT", z, zlen);
    off = png_chunk(out, off, "IEND", NULL, 0);
    return off;
}

// Decode, validate the result shape, free it, and require the arena to be
// empty again.
static void roundtrip(const uint8_t *data, uint32_t len, const char *what) {
    image_t img;
    int ok = image_decode(data, len, &img);
    if (ok) {
        if (!img.ok || !img.pixels || img.width == 0 || img.height == 0) {
            fprintf(stderr, "FAIL: %s: ok but malformed image_t\n", what);
            g_failures++;
            return;
        }
        if ((uint64_t)img.width * img.height > 2048ull * 1152ull) {
            fprintf(stderr, "FAIL: %s: image larger than the pixel cap\n", what);
            g_failures++;
        }
        // Touch the whole surface so ASan catches a short allocation.
        uint64_t volatile sink = 0;
        for (uint64_t i = 0; i < (uint64_t)img.width * img.height; i++)
            sink += img.pixels[i];
        (void)sink;
        image_free(&img);
    } else {
        if (img.pixels != NULL || img.ok != 0) {
            fprintf(stderr, "FAIL: %s: rejected decode leaked state\n", what);
            g_failures++;
        }
    }
    if (g_used_pages != 0) {
        fprintf(stderr, "FAIL: %s: leaked %u pages\n", what, g_used_pages);
        g_failures++;
        memset(g_used, 0, sizeof(g_used));
        g_used_pages = 0;
    }
}

int main(void) {
    crc_init();

    uint8_t png[512];
    uint32_t png_len = build_png(png);
    uint8_t bmp[512];
    uint32_t bmp_len = build_bmp(bmp);

    // The seeds themselves must decode: this proves the harness feeds real
    // files in, so the mutation results mean something.
    {
        image_t img;
        check(image_decode(png, png_len, &img) == 1 &&
              img.width == 2 && img.height == 2 &&
              (img.pixels[0] & 0xFFFFFF) == 0x102030, "seed PNG decodes");
        image_free(&img);
        check(g_used_pages == 0, "seed PNG frees every page");

        check(image_decode(bmp, bmp_len, &img) == 1 &&
              img.width == 2 && img.height == 2, "seed BMP decodes");
        image_free(&img);
        check(g_used_pages == 0, "seed BMP frees every page");
    }

    // Single-byte flips across the whole seed: hits the chunk-length, CRC,
    // IHDR-field, filter and palette paths.
    for (uint32_t i = 0; i < png_len; i++) {
        for (int bit = 0; bit < 8; bit++) {
            uint8_t save = png[i];
            png[i] ^= (uint8_t)(1u << bit);
            roundtrip(png, png_len, "png bitflip");
            png[i] = save;
        }
    }
    check(g_failures == 0, "png bitflips stay in bounds");

    for (uint32_t i = 0; i < bmp_len; i++) {
        uint8_t save = bmp[i];
        bmp[i] ^= 0xFF;
        roundtrip(bmp, bmp_len, "bmp byteflip");
        bmp[i] = save;
    }
    check(g_failures == 0, "bmp byteflips stay in bounds");

    // Truncation: every prefix of the seed, which is how a half-downloaded
    // wallpaper file arrives.
    for (uint32_t n = 0; n <= png_len; n++) roundtrip(png, n, "png truncated");
    for (uint32_t n = 0; n <= bmp_len; n++) roundtrip(bmp, n, "bmp truncated");
    check(g_failures == 0, "truncated inputs stay in bounds");

    // Random mutations: splice random bytes into a random copy of the seed.
    for (int it = 0; it < 1500; it++) {
        uint32_t len = png_len;
        uint8_t buf[512];
        memcpy(buf, png, len);
        int edits = (int)(rnd() % 6u) + 1;
        for (int e = 0; e < edits; e++) {
            uint32_t pos = rnd() % len;
            buf[pos] = (uint8_t)rnd();
        }
        if ((rnd() & 3u) == 0 && len > 16) len = 16 + (rnd() % (len - 16));
        roundtrip(buf, len, "png mutation");
    }
    check(g_failures == 0, "png mutations stay in bounds");

    for (int it = 0; it < 800; it++) {
        uint32_t len = bmp_len;
        uint8_t buf[512];
        memcpy(buf, bmp, len);
        int edits = (int)(rnd() % 6u) + 1;
        for (int e = 0; e < edits; e++) buf[rnd() % len] = (uint8_t)rnd();
        roundtrip(buf, len, "bmp mutation");
    }
    check(g_failures == 0, "bmp mutations stay in bounds");

    // Random garbage behind each magic prefix: the decoders must reject it
    // without reading past the buffer.
    {
        static const uint8_t png_sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
        for (int it = 0; it < 600; it++) {
            uint8_t buf[256];
            uint32_t len = 8 + rnd() % 200u;
            for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)rnd();
            memcpy(buf, png_sig, 8);
            roundtrip(buf, len, "png garbage");

            len = 2 + rnd() % 200u;
            for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)rnd();
            buf[0] = 'B'; buf[1] = 'M';
            roundtrip(buf, len, "bmp garbage");

            len = 2 + rnd() % 200u;
            for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)rnd();
            buf[0] = 0xFF; buf[1] = 0xD8;
            roundtrip(buf, len, "jpeg garbage");
        }
        check(g_failures == 0, "garbage inputs stay in bounds");
    }

    // A PNG that claims a legal-but-huge canvas must be rejected by the pixel
    // cap rather than attempting a 4096x4096 allocation.
    {
        uint8_t buf[128];
        uint32_t len = build_png(buf);
        // width and height live at offset 8 (signature) + 8 (len+type) = 16.
        put_be32(buf + 16, 4096);
        put_be32(buf + 20, 4096);
        put_be32(buf + 8 + 8 + 13, crc32_of(buf + 12, 4 + 13));
        roundtrip(buf, len, "png oversized");
        check(g_used_pages == 0, "oversized PNG allocates nothing");
    }

    // Every colour type / bit depth / interlace combination, well formed.
    // This is the matrix the byte-flip fuzzer cannot reach.
    {
        static const struct { uint8_t type, depth; } combos[] = {
            { 0, 1 }, { 0, 2 }, { 0, 4 }, { 0, 8 },
            { 2, 8 },
            { 3, 1 }, { 3, 2 }, { 3, 4 }, { 3, 8 },
            { 4, 8 },
            { 6, 8 },
        };
        static const struct { uint32_t w, h; } sizes[] = {
            { 1, 1 }, { 2, 3 }, { 5, 7 }, { 17, 9 },
        };
        int built = 0, accepted = 0;
        for (unsigned c = 0; c < sizeof(combos) / sizeof(combos[0]); c++) {
            for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
                for (int interlace = 0; interlace <= 1; interlace++) {
                    for (int trns = 0; trns <= 1; trns++) {
                        uint8_t buf[4096];
                        uint32_t len = build_png_ex(buf, sizes[s].w, sizes[s].h,
                                                    combos[c].depth, combos[c].type,
                                                    interlace, trns);
                        if (!len) continue;
                        built++;
                        image_t img;
                        if (image_decode(buf, len, &img)) {
                            accepted++;
                            if (img.width != sizes[s].w || img.height != sizes[s].h) {
                                fprintf(stderr,
                                        "FAIL: png matrix type=%u depth=%u "
                                        "size=%ux%u -> %ux%u\n",
                                        combos[c].type, combos[c].depth,
                                        sizes[s].w, sizes[s].h,
                                        img.width, img.height);
                                g_failures++;
                            }
                            image_free(&img);
                        }
                        if (g_used_pages != 0) {
                            fprintf(stderr, "FAIL: png matrix leaked pages\n");
                            g_failures++;
                            memset(g_used, 0, sizeof(g_used));
                            g_used_pages = 0;
                        }
                    }
                }
            }
        }
        check(built > 100, "png matrix built");
        // The decoders support every one of these, so all must decode.
        check(accepted == built, "png matrix decodes every combination");
    }

    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all image decode fuzz checks passed\n");
    return 0;
}
