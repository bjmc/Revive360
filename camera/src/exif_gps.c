/*
 * Write GPS EXIF tags into a JPEG on the card, so the position and heading
 * travel with the file when the user reads the microSD directly.
 *
 * The TIFF/IFD work is done by the camera's own libexif.so.12 (present in the
 * stock rootfs on both Gear 360 models; the firmware is frozen). It is opened
 * at run time with dlopen, so the host sim build uses the host's libexif.so.12
 * and the camera binary uses the stock rootfs's (g360rd is linked against the
 * camera's glibc, so the dlopen matches; camera/Makefile).
 *
 * libexif has no whole-JPEG save, so the JPEG marker scan and APP1 splice
 * stay here. The file is rewritten by copying it to a temporary sibling and
 * replacing the original with it (see replace_file in util.c: it moves the
 * original aside and restores it if the rename fails).
 */
#include "server.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------- libexif (dlopen) */

/* The public ABI of libexif 0.6.x (the camera ships 0.6.21-era; host has
 * 0.6.25). Only what we use; the struct layouts are part of the stable public
 * header. */
typedef uint16_t ExifShort;
typedef uint32_t ExifLong;
typedef struct { ExifLong numerator; ExifLong denominator; } ExifRational;

enum { EXIF_IFD_0 = 0, EXIF_IFD_1, EXIF_IFD_EXIF, EXIF_IFD_GPS, EXIF_IFD_INTEROPERABILITY, EXIF_IFD_COUNT };
enum { EXIF_BYTE_ORDER_MOTOROLA = 0, EXIF_BYTE_ORDER_INTEL = 1 };
enum {
    EXIF_DATA_OPTION_IGNORE_UNKNOWN_TAGS = 1 << 0,
    EXIF_DATA_OPTION_FOLLOW_SPECIFICATION = 1 << 1,
    EXIF_DATA_OPTION_DONT_CHANGE_MAKER_NOTE = 1 << 2
};

typedef struct _ExifData ExifData;
typedef struct _ExifContent ExifContent;
typedef struct _ExifEntry ExifEntry;
typedef struct _ExifDataPrivate ExifDataPrivate;
typedef struct _ExifContentPrivate ExifContentPrivate;
typedef struct _ExifEntryPrivate ExifEntryPrivate;

struct _ExifEntry {
    int tag;
    int format;
    unsigned long components;
    unsigned char *data;
    unsigned int size;
    ExifContent *parent;
    ExifEntryPrivate *priv;
};

struct _ExifContent {
    ExifEntry **entries;
    unsigned int count;
    ExifData *parent;
    ExifContentPrivate *priv;
};

struct _ExifData {
    ExifContent *ifd[EXIF_IFD_COUNT];
    unsigned char *data;
    unsigned int size;
    ExifDataPrivate *priv;
};

enum {
    GPS_VERSION_ID = 0x0000,
    GPS_LATITUDE_REF = 0x0001,
    GPS_LATITUDE = 0x0002,
    GPS_LONGITUDE_REF = 0x0003,
    GPS_LONGITUDE = 0x0004,
    GPS_ALTITUDE_REF = 0x0005,
    GPS_ALTITUDE = 0x0006,
    GPS_TIME_STAMP = 0x0007,
    GPS_IMG_DIRECTION_REF = 0x0010,
    GPS_IMG_DIRECTION = 0x0011,
    GPS_MAP_DATUM = 0x0012,
    GPS_DATE_STAMP = 0x001d,
};

static struct {
    int tried;
    void *h;
    ExifData *(*data_new)(void);
    void (*data_load_data)(ExifData *, const unsigned char *, unsigned int);
    void (*data_save_data)(ExifData *, unsigned char **, unsigned int *);
    void (*data_free)(ExifData *);
    void (*data_set_option)(ExifData *, int);
    void (*data_unset_option)(ExifData *, int);
    int (*data_get_byte_order)(ExifData *);
    ExifEntry *(*content_get_entry)(ExifContent *, int);
    void (*content_add_entry)(ExifContent *, ExifEntry *);
    ExifEntry *(*entry_new)(void);
    void (*entry_unref)(ExifEntry *);
    void (*entry_initialize)(ExifEntry *, int);
    void (*set_rational)(unsigned char *, int, ExifRational);
} ex;

#define LOAD(sym, field) do { ex.field = dlsym(ex.h, sym); if (!ex.field) goto fail; } while (0)

static pthread_mutex_t ex_mu = PTHREAD_MUTEX_INITIALIZER;

static int exif_load(void)
{
    pthread_mutex_lock(&ex_mu);
    if (ex.tried) {
        int rc = ex.h ? 0 : -1;
        pthread_mutex_unlock(&ex_mu);
        return rc;
    }
    ex.h = dlopen("libexif.so.12", RTLD_NOW | RTLD_LOCAL);
    if (!ex.h) {
        ex.tried = 1;
        pthread_mutex_unlock(&ex_mu);
        return -1;
    }
    LOAD("exif_data_new", data_new);
    LOAD("exif_data_load_data", data_load_data);
    LOAD("exif_data_save_data", data_save_data);
    LOAD("exif_data_free", data_free);
    LOAD("exif_data_set_option", data_set_option);
    LOAD("exif_data_unset_option", data_unset_option);
    LOAD("exif_data_get_byte_order", data_get_byte_order);
    LOAD("exif_content_get_entry", content_get_entry);
    LOAD("exif_content_add_entry", content_add_entry);
    LOAD("exif_entry_new", entry_new);
    LOAD("exif_entry_unref", entry_unref);
    LOAD("exif_entry_initialize", entry_initialize);
    LOAD("exif_set_rational", set_rational);
    ex.tried = 1;
    pthread_mutex_unlock(&ex_mu);
    return 0;
fail:
    dlclose(ex.h);
    ex.h = NULL;
    ex.tried = 1;
    pthread_mutex_unlock(&ex_mu);
    return -1;
}

/* --------------------------------------------------------------- GPS IFD */

/* Format and element count of the GPS tags we write (EXIF 2.2 GPS IFD). */
static int gps_tag_layout(int tag, int *format, unsigned long *components, unsigned *size)
{
    switch (tag) {
    case GPS_VERSION_ID:         *format = 1; *components = 4; *size = 4; return 0;      /* BYTE */
    case GPS_LATITUDE_REF:
    case GPS_LONGITUDE_REF:      *format = 2; *components = 2; *size = 2; return 0;      /* ASCII */
    case GPS_LATITUDE:
    case GPS_LONGITUDE:
    case GPS_TIME_STAMP:         *format = 5; *components = 3; *size = 24; return 0;     /* RATIONAL */
    case GPS_ALTITUDE_REF:       *format = 1; *components = 1; *size = 1; return 0;      /* BYTE */
    case GPS_ALTITUDE:
    case GPS_IMG_DIRECTION:      *format = 5; *components = 1; *size = 8; return 0;      /* RATIONAL */
    case GPS_IMG_DIRECTION_REF:  *format = 2; *components = 2; *size = 2; return 0;      /* ASCII */
    case GPS_MAP_DATUM:          *format = 2; *components = 8; *size = 8; return 0;      /* ASCII */
    case GPS_DATE_STAMP:         *format = 2; *components = 11; *size = 11; return 0;    /* ASCII */
    default: return -1;
    }
}

static ExifEntry *gps_entry(ExifData *d, int tag)
{
    ExifContent *gps = d->ifd[EXIF_IFD_GPS];
    ExifEntry *e;
    int format;
    unsigned long components;
    unsigned size;
    if (!gps || gps_tag_layout(tag, &format, &components, &size) < 0)
        return NULL;
    e = ex.content_get_entry(gps, tag);
    if (!e) {
        e = ex.entry_new();
        if (!e)
            return NULL;
        e->tag = tag;
        ex.content_add_entry(gps, e);       /* takes its own reference */
        ex.entry_initialize(e, tag);        /* sets the tag's fields; may leave data NULL */
        ex.entry_unref(e);
    }
    if (!e->data || e->size < size) {
        unsigned char *nd = realloc(e->data, size);
        if (!nd)
            return NULL;
        memset(nd, 0, size);
        e->data = nd;
        e->size = size;
    }
    e->format = format;
    e->components = components;
    return e;
}

static void dms(double v, unsigned char *out, int order)
{
    double a = v < 0 ? -v : v;
    unsigned deg = (unsigned)a;
    double m = (a - deg) * 60.0;
    unsigned min = (unsigned)m;
    double s = (m - min) * 60.0;
    ExifRational r;
    r.numerator = deg; r.denominator = 1;
    ex.set_rational(out, order, r);
    r.numerator = min; r.denominator = 1;
    ex.set_rational(out + sizeof(ExifRational), order, r);
    r.numerator = (ExifLong)(s * 10000.0 + 0.5); r.denominator = 10000;
    ex.set_rational(out + 2 * sizeof(ExifRational), order, r);
}

static int set_ascii(ExifData *d, int tag, const char *s, unsigned n)
{
    ExifEntry *e = gps_entry(d, tag);
    if (!e || e->size < n)
        return -1;
    memset(e->data, 0, e->size);
    memcpy(e->data, s, strnlen(s, n));
    return 0;
}

static int set_rational(ExifData *d, int tag, ExifLong num, ExifLong den)
{
    ExifEntry *e = gps_entry(d, tag);
    ExifRational r = { num, den };
    if (!e || e->size < sizeof(ExifRational))
        return -1;
    ex.set_rational(e->data, ex.data_get_byte_order(d), r);
    return 0;
}

int exif_gps_write(const char *path, double lat, double lon, int has_alt, double alt,
                   int has_heading, double heading, int64_t utc_ms)
{
    FILE *f = NULL;
    long fsize;
    unsigned char *jpeg = NULL, *tiff = NULL, *saved = NULL;
    unsigned int tiff_len = 0, saved_len = 0;
    size_t seg_start = 0, seg_end = 0;
    ExifData *d = NULL;
    int rc = -1, have_exif = 0;
    int byte_order;

    if (exif_load() < 0)
        return -1;

    f = fopen(path, "rb");
    if (!f)
        return -1;
    if (fseek(f, 0, SEEK_END) != 0 || (fsize = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0)
        goto out;
    jpeg = malloc((size_t)fsize);
    if (!jpeg || fread(jpeg, 1, (size_t)fsize, f) != (size_t)fsize)
        goto out;
    fclose(f);          /* the original is replaced below; release it first */
    f = NULL;

    /* Locate the APP1 Exif segment (between SOI and SOS). */
    {
        long pos = 2;
        while (pos + 4 <= fsize) {
            unsigned char *m = jpeg + pos;
            unsigned len;
            if (m[0] != 0xFF)
                break;
            if (m[1] == 0xFF) { pos++; continue; }
            if (m[1] == 0xDA || m[1] == 0xD9)
                break;
            len = (unsigned)m[2] << 8 | m[3];
            if (len < 2 || pos + 2 + len > fsize)
                break;
            if (m[1] == 0xE1 && len > 8 && memcmp(m + 4, "Exif\0\0", 6) == 0) {
                have_exif = 1;
                seg_start = (size_t)pos;
                seg_end = seg_start + 2 + len;
                tiff = m + 4;           /* "Exif\0\0" + TIFF: libexif needs the prefix for the thumbnail */
                tiff_len = len - 2;
                break;
            }
            pos += 2 + len;
        }
    }
    if (!have_exif)
        goto out;

    /* Parse the existing metadata (all IFDs, MakerNote, thumbnail) from the APP1 payload. The
     * defaults would drop unknown tags and "fix" the tags to the spec while loading; both are
     * turned off, and the MakerNote option set, before the payload is read so nothing the camera
     * wrote is altered. */
    d = ex.data_new();
    if (!d)
        goto out;
    ex.data_unset_option(d, EXIF_DATA_OPTION_IGNORE_UNKNOWN_TAGS);
    ex.data_unset_option(d, EXIF_DATA_OPTION_FOLLOW_SPECIFICATION);
    ex.data_set_option(d, EXIF_DATA_OPTION_DONT_CHANGE_MAKER_NOTE);
    ex.data_load_data(d, tiff, tiff_len);
    byte_order = ex.data_get_byte_order(d);

    if (set_ascii(d, GPS_VERSION_ID, "\x02\x02\x00\x00", 4) < 0)
        goto out;

    {
        ExifEntry *e;
        if (set_ascii(d, GPS_LATITUDE_REF, lat < 0 ? "S" : "N", 2) < 0)
            goto out;
        e = gps_entry(d, GPS_LATITUDE);
        if (!e || e->size < 3 * sizeof(ExifRational))
            goto out;
        dms(lat, e->data, byte_order);
        if (set_ascii(d, GPS_LONGITUDE_REF, lon < 0 ? "W" : "E", 2) < 0)
            goto out;
        e = gps_entry(d, GPS_LONGITUDE);
        if (!e || e->size < 3 * sizeof(ExifRational))
            goto out;
        dms(lon, e->data, byte_order);
    }

    if (has_alt) {
        ExifEntry *e = gps_entry(d, GPS_ALTITUDE_REF);
        if (!e || e->size < 1)
            goto out;
        e->data[0] = alt < 0 ? 1 : 0;
        if (set_rational(d, GPS_ALTITUDE, (ExifLong)(alt < 0 ? -alt * 1000.0 + 0.5 : alt * 1000.0 + 0.5), 1000) < 0)
            goto out;
    }

    if (has_heading && heading == heading && heading > -1e9 && heading < 1e9) {
        double h = heading;
        ExifLong centi;
        /* Normalise to 0..<360: the float-to-unsigned cast of a negative value is undefined. */
        if (h < 0 || h >= 360.0) {
            h -= 360.0 * (double)(long long)(h / 360.0);
            if (h < 0)
                h += 360.0;
            if (h >= 360.0)
                h -= 360.0;
        }
        centi = (ExifLong)(h * 100.0 + 0.5);
        if (centi >= 36000)
            centi = 0;                      /* 359.999 rounded up to 360.00 */
        if (set_ascii(d, GPS_IMG_DIRECTION_REF, "T", 2) < 0)
            goto out;
        if (set_rational(d, GPS_IMG_DIRECTION, centi, 100) < 0)
            goto out;
    }

    {
        time_t sec = utc_ms > 0 ? (time_t)(utc_ms / 1000) : (time_t)clock_to_utc(time(NULL));
        struct tm tm;
        char ds[24];
        gmtime_r(&sec, &tm);
        snprintf(ds, sizeof ds, "%04d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
        if (set_ascii(d, GPS_MAP_DATUM, "WGS-84\0", 8) < 0)
            goto out;
        if (set_ascii(d, GPS_DATE_STAMP, ds, 11) < 0)
            goto out;
        {
            ExifEntry *e = gps_entry(d, GPS_TIME_STAMP);
            ExifRational r;
            if (!e || e->size < 3 * sizeof(ExifRational))
                goto out;
            r.numerator = (ExifLong)tm.tm_hour; r.denominator = 1;
            ex.set_rational(e->data, byte_order, r);
            r.numerator = (ExifLong)tm.tm_min; r.denominator = 1;
            ex.set_rational(e->data + sizeof(ExifRational), byte_order, r);
            r.numerator = (ExifLong)tm.tm_sec; r.denominator = 1;
            ex.set_rational(e->data + 2 * sizeof(ExifRational), byte_order, r);
        }
    }

    ex.data_save_data(d, &saved, &saved_len);
    if (!saved || saved_len < 8 || seg_end < 4)
        goto out;

    {
        char tmp[1024];
        int fd;
        unsigned char *seg = malloc(saved_len + 4);   /* FFE1, length, payload ("Exif\0\0"+TIFF) */
        size_t segen = saved_len + 4;
        if (!seg)
            goto out;
        if (saved_len + 2 > 0xFFFF) { free(seg); goto out; }
        seg[0] = 0xFF; seg[1] = 0xE1;
        seg[2] = (unsigned char)((saved_len + 2) >> 8);
        seg[3] = (unsigned char)(saved_len + 2);
        memcpy(seg + 4, saved, saved_len);

        snprintf(tmp, sizeof tmp, "%s.g360tmp", path);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) { free(seg); goto out; }
        if ((seg_start && write(fd, jpeg, seg_start) != (ssize_t)seg_start) ||
            write(fd, seg, segen) != (ssize_t)segen) {
            close(fd); unlink(tmp); free(seg); goto out;
        }
        free(seg);
        if (seg_end < (size_t)fsize) {
            size_t off = seg_end;
            while (off < (size_t)fsize) {
                ssize_t w = write(fd, jpeg + off, (size_t)fsize - off);
                if (w <= 0) { close(fd); unlink(tmp); goto out; }
                off += (size_t)w;
            }
        }
        if (fsync(fd) < 0) { close(fd); unlink(tmp); goto out; }
        if (close(fd) < 0) { unlink(tmp); goto out; }
        if (replace_file(tmp, path) < 0) { unlink(tmp); goto out; }
        rc = 0;
    }

out:
    if (d)
        ex.data_free(d);
    free(saved);
    free(jpeg);
    if (f) fclose(f);
    return rc;
}
