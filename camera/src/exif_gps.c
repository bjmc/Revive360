/*
 * Write GPS EXIF tags into a JPEG on the card, so the position and heading
 * travel with the file when the user reads the microSD directly.
 *
 * We parse the single APP1 "Exif" segment as TIFF (both byte orders),
 * append a fresh value area to its payload with the new GPS IFD (and, when
 * the camera wrote none, an Exif-style GPS pointer in IFD0), and leave
 * everything else (Exif IFD, MakerNote, IFD1 thumbnail, image data) byte for
 * byte where it was. The file is rewritten in place by copying it to a
 * temporary sibling and renaming over the original.
 */
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TIFF_SHORT 3
#define TIFF_LONG  4
#define TIFF_RATIONAL 5
#define TIFF_ASCII 2
#define TIFF_BYTE  1

#define TAG_EXIF_IFD 0x8769
#define TAG_GPS_IFD  0x8825

typedef struct {
    unsigned char *p;
    size_t len, cap;
    int le;
} tbuf_t;

static void put16(tbuf_t *b, unsigned v)
{
    unsigned char x[2];
    if (b->le) { x[0] = (unsigned char)v; x[1] = (unsigned char)(v >> 8); }
    else       { x[0] = (unsigned char)(v >> 8); x[1] = (unsigned char)v; }
    if (b->len + 2 <= b->cap) memcpy(b->p + b->len, x, 2);
    b->len += 2;
}

static void put32(tbuf_t *b, uint32_t v)
{
    unsigned char x[4];
    if (b->le) { x[0] = (unsigned char)v; x[1] = (unsigned char)(v >> 8); x[2] = (unsigned char)(v >> 16); x[3] = (unsigned char)(v >> 24); }
    else       { x[0] = (unsigned char)(v >> 24); x[1] = (unsigned char)(v >> 16); x[2] = (unsigned char)(v >> 8); x[3] = (unsigned char)v; }
    if (b->len + 4 <= b->cap) memcpy(b->p + b->len, x, 4);
    b->len += 4;
}

static void put_bytes(tbuf_t *b, const void *src, size_t n)
{
    if (b->len + n <= b->cap) memcpy(b->p + b->len, src, n);
    b->len += n;
}

static unsigned rd16(const unsigned char *p, int le)
{
    return le ? (unsigned)(p[0] | p[1] << 8) : (unsigned)(p[0] << 8 | p[1]);
}

static uint32_t rd32(const unsigned char *p, int le)
{
    return le ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24
              : (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/* Rational degrees/minutes/seconds for a non-negative angle. */
static void dms(double v, uint32_t *r)
{
    uint32_t deg, min, sec;
    deg = (uint32_t)v;
    v = (v - deg) * 60.0;
    min = (uint32_t)v;
    sec = (uint32_t)((v - min) * 60.0 * 10000.0 + 0.5);
    r[0] = deg; r[1] = 1; r[2] = min; r[3] = 1; r[4] = sec; r[5] = 10000;
}

typedef struct {
    int has_lat, has_lon, has_alt, has_heading, has_time;
    double lat, lon, alt, heading;
    int64_t utc_ms;
} geo_t;

/* Append a GPS IFD with the given values; returns its offset in the TIFF. */
static uint32_t append_gps_ifd(tbuf_t *t, const geo_t *g)
{
    tbuf_t out;
    uint32_t base, n;
    int entries = 1;                                    /* GPSVersionID */

    if (g->has_lat) entries += 2;
    if (g->has_lon) entries += 2;
    if (g->has_alt) entries += 2;
    if (g->has_heading) entries += 2;
    if (g->has_time) entries += 3;                      /* timestamp, datestamp, map datum */

    out.p = malloc(4096);
    if (!out.p)
        return 0;
    out.len = 0;
    out.cap = 4096;
    out.le = t->le;

    base = (uint32_t)t->len;
    put16(&out, (unsigned)entries);
    n = base + 2 + (uint32_t)entries * 12 + 4;

    put16(&out, 0); put16(&out, TIFF_BYTE); put32(&out, 4);
    put_bytes(&out, "\x02\x02\x00\x00", 4);

    if (g->has_lat) {
        unsigned char ref = g->lat < 0 ? 'S' : 'N';
        put16(&out, 1); put16(&out, TIFF_ASCII); put32(&out, 2);
        put_bytes(&out, &ref, 1); put_bytes(&out, "\0\0\0", 3);
        put16(&out, 2); put16(&out, TIFF_RATIONAL); put32(&out, 3); put32(&out, n);
        n += 24;
    }
    if (g->has_lon) {
        unsigned char ref = g->lon < 0 ? 'W' : 'E';
        put16(&out, 3); put16(&out, TIFF_ASCII); put32(&out, 2);
        put_bytes(&out, &ref, 1); put_bytes(&out, "\0\0\0", 3);
        put16(&out, 4); put16(&out, TIFF_RATIONAL); put32(&out, 3); put32(&out, n);
        n += 24;
    }
    if (g->has_alt) {
        unsigned char ref = g->alt < 0 ? 1 : 0;
        put16(&out, 5); put16(&out, TIFF_BYTE); put32(&out, 1);
        put_bytes(&out, &ref, 1); put_bytes(&out, "\0\0\0", 3);
        put16(&out, 6); put16(&out, TIFF_RATIONAL); put32(&out, 1); put32(&out, n);
        n += 8;
    }
    if (g->has_heading) {
        put16(&out, 0x10); put16(&out, TIFF_ASCII); put32(&out, 2);
        put_bytes(&out, "T\0\0\0", 4);
        put16(&out, 0x11); put16(&out, TIFF_RATIONAL); put32(&out, 1); put32(&out, n);
        n += 8;
    }
    if (g->has_time) {
        put16(&out, 7); put16(&out, TIFF_RATIONAL); put32(&out, 3); put32(&out, n);
        n += 24;
        put16(&out, 0x12); put16(&out, TIFF_ASCII); put32(&out, 8); put32(&out, n);
        n += 8;
        put16(&out, 0x1d); put16(&out, TIFF_ASCII); put32(&out, 11); put32(&out, n);
        n += 12;
    }
    put32(&out, 0);

    if (g->has_lat) {
        uint32_t r[6];
        int k;
        dms(g->lat < 0 ? -g->lat : g->lat, r);
        for (k = 0; k < 6; k++) put32(&out, r[k]);
    }
    if (g->has_lon) {
        uint32_t r[6];
        int k;
        dms(g->lon < 0 ? -g->lon : g->lon, r);
        for (k = 0; k < 6; k++) put32(&out, r[k]);
    }
    if (g->has_alt) {
        uint32_t mm = g->alt < 0 ? (uint32_t)(-g->alt * 1000.0 + 0.5) : (uint32_t)(g->alt * 1000.0 + 0.5);
        put32(&out, mm); put32(&out, 1000);
    }
    if (g->has_heading) {
        double h = g->heading;
        while (h < 0) h += 360.0;
        while (h >= 360.0) h -= 360.0;
        put32(&out, (uint32_t)(h * 100.0 + 0.5)); put32(&out, 100);
    }
    if (g->has_time) {
        time_t sec = g->utc_ms > 0 ? (time_t)(g->utc_ms / 1000) : time(NULL);
        struct tm tm;
        char ds[16] = "";
        gmtime_r(&sec, &tm);
        put32(&out, (uint32_t)tm.tm_hour); put32(&out, 1);
        put32(&out, (uint32_t)tm.tm_min); put32(&out, 1);
        put32(&out, (uint32_t)tm.tm_sec); put32(&out, 1);
        put_bytes(&out, "WGS-84\0\0", 8);
        snprintf(ds, sizeof ds, "%04d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
        put_bytes(&out, ds, 12);
    }

    {
        unsigned char *np = realloc(t->p, t->len + out.len);
        if (!np) { free(out.p); return 0; }
        t->p = np;
        memcpy(t->p + t->len, out.p, out.len);
        t->len += out.len;
        t->cap = t->len;
    }
    free(out.p);
    return base;
}

int exif_gps_write(const char *path, double lat, double lon, int has_alt, double alt,
                   int has_heading, double heading, int64_t utc_ms)
{
    FILE *f = NULL;
    long fsize, pos;
    unsigned char *jpeg = NULL, *tiff = NULL, *app1 = NULL;
    size_t tiff_len = 0, new_tiff_len, new_app1_len;
    int le, rc = -1, have_exif = 0;
    tbuf_t t;
    geo_t g;

    if (!(lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0))
        return -1;
    memset(&g, 0, sizeof g);
    g.has_lat = g.has_lon = 1;
    g.lat = lat; g.lon = lon;
    g.has_alt = has_alt; g.alt = alt;
    g.has_heading = has_heading; g.heading = heading;
    g.has_time = 1; g.utc_ms = utc_ms;

    f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0 || (fsize = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) goto out;
    jpeg = malloc((size_t)fsize);
    if (!jpeg || fread(jpeg, 1, (size_t)fsize, f) != (size_t)fsize) goto out;

    /* Locate the APP1 Exif segment. */
    pos = 2;
    while (pos + 4 <= fsize) {
        unsigned char *m = jpeg + pos;
        unsigned len;
        if (m[0] != 0xFF) break;
        if (m[1] == 0xFF) { pos++; continue; }
        if (m[1] == 0xDA || m[1] == 0xD9) break;
        len = (unsigned)rd16(m + 2, 0);
        if (len < 2 || pos + 2 + len > fsize) break;
        if (m[1] == 0xE1 && len > 8 && memcmp(m + 4, "Exif\0\0", 6) == 0) {
            have_exif = 1;
            tiff = m + 10;
            tiff_len = len - 8;
            break;
        }
        pos += 2 + len;
    }
    if (!have_exif) goto out;

    le = (tiff[0] == 'I');
    if (!((tiff[0] == 'I' && tiff[1] == 'I') || (tiff[0] == 'M' && tiff[1] == 'M'))) goto out;
    if (rd16(tiff + 2, le) != 42) goto out;

    {
        uint32_t ifd0 = rd32(tiff + 4, le);
        unsigned n, i;
        unsigned char *nt;
        uint32_t gps_entry_pos = 0;
        int have_gps = 0;

        if (ifd0 + 2 > tiff_len) goto out;
        n = rd16(tiff + ifd0, le);
        if (ifd0 + 2 + (uint32_t)n * 12 + 4 > tiff_len) goto out;
        for (i = 0; i < n; i++) {
            unsigned char *e = tiff + ifd0 + 2 + i * 12;
            if (rd16(e, le) == TAG_GPS_IFD) {
                gps_entry_pos = (uint32_t)(e - tiff);
                have_gps = 1;
                break;
            }
        }

        /* Copy the TIFF into a growable buffer and append the new value area. */
        {
            size_t pad = (tiff_len + 1) & ~(size_t)1;   /* even offset */
            nt = malloc(pad + 4096);
            if (!nt) goto out;
            memset(nt, 0, pad + 4096);
            memcpy(nt, tiff, tiff_len);
            t.p = nt; t.len = pad; t.cap = pad + 4096; t.le = le;
        }

        {
            uint32_t new_gps = append_gps_ifd(&t, &g);
            if (!new_gps) { free(t.p); goto out; }

            if (have_gps) {
                /* Repoint IFD0's GPS pointer; the old GPS IFD stays as unreachable bytes. */
                unsigned char *e = t.p + gps_entry_pos;
                if (le) { e[8] = new_gps; e[9] = new_gps >> 8; e[10] = new_gps >> 16; e[11] = new_gps >> 24; }
                else    { e[8] = new_gps >> 24; e[9] = new_gps >> 16; e[10] = new_gps >> 8; e[11] = new_gps; }
            } else {
                /* Add a GPS pointer to IFD0 by appending a rebuilt copy of it. */
                unsigned nn = n + 1, j, k;
                uint32_t new_ifd0;
                size_t newsize = t.len + 2 + (size_t)nn * 12 + 4;
                unsigned char *grown = realloc(t.p, newsize);
                if (!grown) { free(t.p); goto out; }
                t.p = grown;
                t.cap = newsize;
                new_ifd0 = (uint32_t)t.len;
                {
                    unsigned char old_ifd0[2 + 64 * 12 + 4];
                    if (n > 64) { free(t.p); goto out; }
                    memcpy(old_ifd0, t.p + ifd0, 2 + (size_t)n * 12 + 4);
                    put16(&t, nn);
                    for (j = 0, k = 0; j < nn; j++) {
                        if (k >= n || rd16(old_ifd0 + 2 + k * 12, le) >= TAG_GPS_IFD) {
                            put16(&t, TAG_GPS_IFD); put16(&t, TIFF_LONG); put32(&t, 1); put32(&t, new_gps);
                        } else {
                            put_bytes(&t, old_ifd0 + 2 + k * 12, 12);
                            k++;
                        }
                    }
                    put32(&t, rd32(old_ifd0 + 2 + n * 12, le));
                }
                if (le) {
                    t.p[4] = (unsigned char)new_ifd0; t.p[5] = (unsigned char)(new_ifd0 >> 8);
                    t.p[6] = (unsigned char)(new_ifd0 >> 16); t.p[7] = (unsigned char)(new_ifd0 >> 24);
                } else {
                    t.p[4] = (unsigned char)(new_ifd0 >> 24); t.p[5] = (unsigned char)(new_ifd0 >> 16);
                    t.p[6] = (unsigned char)(new_ifd0 >> 8); t.p[7] = (unsigned char)new_ifd0;
                }
            }

            new_tiff_len = t.len;
            new_app1_len = new_tiff_len + 8;   /* length field, "Exif\0\0" and tiff */
            if (new_app1_len > 0xFFFF) { free(t.p); goto out; }
            app1 = malloc(new_app1_len + 2);   /* plus the FFE1 marker */
            if (!app1) { free(t.p); goto out; }
            app1[0] = 0xFF; app1[1] = 0xE1;
            app1[2] = (unsigned char)(new_app1_len >> 8);
            app1[3] = (unsigned char)new_app1_len;
            memcpy(app1 + 4, "Exif\0\0", 6);
            memcpy(app1 + 10, t.p, new_tiff_len);
            free(t.p);
        }
    }

    /* Rewrite: SOI, new APP1, original bytes after the old APP1 segment. */
    {
        char tmp[1024];
        int fd;
        size_t old_seg_end = (size_t)pos + 2 + rd16(jpeg + pos + 2, 0);
        snprintf(tmp, sizeof tmp, "%s.g360tmp", path);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) goto out;
        if (write(fd, jpeg, 2) != 2) goto fail_tmp;
        if (write(fd, app1, new_app1_len + 2) != (ssize_t)(new_app1_len + 2)) goto fail_tmp;
        if (old_seg_end < (size_t)fsize) {
            size_t off = old_seg_end;
            while (off < (size_t)fsize) {
                ssize_t w = write(fd, jpeg + off, (size_t)fsize - off);
                if (w <= 0) goto fail_tmp;
                off += (size_t)w;
            }
        }
        if (fsync(fd) < 0) goto fail_tmp;
        if (close(fd) < 0) goto out;
        if (rename(tmp, path) < 0) { unlink(tmp); goto out; }
        rc = 0;
        goto out;
fail_tmp:
        close(fd);
        unlink(tmp);
        goto out;
    }

out:
    if (f) fclose(f);
    free(jpeg);
    free(app1);
    return rc;
}
