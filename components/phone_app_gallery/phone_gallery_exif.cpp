/* EXIF fields for the Gallery info sheet: see phone_gallery_exif.h */
#include "phone_gallery_exif.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr size_t HEAD_MAX = 128 * 1024;     // APP1 (at most 64 KB), maybe an ICC profile, then the frame header

enum : uint16_t {
    TYPE_ASCII = 2, TYPE_SHORT = 3, TYPE_LONG = 4, TYPE_RATIONAL = 5,
};

const int TYPE_SIZE[] = {0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8};

struct Tiff {
    const uint8_t *p;
    size_t len;
    bool big;                   // "MM" byte order

    bool u16(size_t off, uint16_t &v) const
    {
        if (off > len || len - off < 2) {
            return false;
        }
        v = big ? (p[off] << 8 | p[off + 1]) : (p[off + 1] << 8 | p[off]);
        return true;
    }

    bool u32(size_t off, uint32_t &v) const
    {
        if (off > len || len - off < 4) {
            return false;
        }
        v = big ? (uint32_t(p[off]) << 24 | p[off + 1] << 16 | p[off + 2] << 8 | p[off + 3])
            : (uint32_t(p[off + 3]) << 24 | p[off + 2] << 16 | p[off + 1] << 8 | p[off]);
        return true;
    }
};

struct Entry {
    uint16_t tag, type;
    uint32_t count;
    size_t data;                // offset of the value in the TIFF block
};

/* Where the value of the entry at off lies; false when it is outside the block */
bool read_entry(const Tiff &t, size_t off, Entry &e)
{
    uint32_t inline_or_off;
    if (!t.u16(off, e.tag) || !t.u16(off + 2, e.type) || !t.u32(off + 4, e.count) || !t.u32(off + 8, inline_or_off)) {
        return false;
    }
    if (e.type == 0 || e.type >= sizeof(TYPE_SIZE) / sizeof(TYPE_SIZE[0]) || e.count > t.len) {
        return false;
    }
    const size_t size = static_cast<size_t>(TYPE_SIZE[e.type]) * e.count;
    e.data = size <= 4 ? off + 8 : inline_or_off;
    return e.data <= t.len && size <= t.len - e.data;
}

void get_ascii(const Tiff &t, const Entry &e, char *out, size_t out_len)
{
    if (e.type != TYPE_ASCII || out_len == 0) {
        return;
    }
    size_t n = e.count < out_len ? e.count : out_len - 1;
    memcpy(out, t.p + e.data, n);
    out[n] = '\0';
    /* trailing spaces and NULs, as some cameras pad the fields */
    n = strlen(out);
    while (n && out[n - 1] == ' ') {
        out[--n] = '\0';
    }
}

bool get_uint(const Tiff &t, const Entry &e, uint32_t &v)
{
    if (e.count < 1) {
        return false;
    }
    if (e.type == TYPE_SHORT) {
        uint16_t s;
        if (!t.u16(e.data, s)) {
            return false;
        }
        v = s;
        return true;
    }
    return e.type == TYPE_LONG && t.u32(e.data, v);
}

bool get_rational(const Tiff &t, const Entry &e, uint32_t i, uint32_t r[2])
{
    return e.type == TYPE_RATIONAL && i < e.count && t.u32(e.data + 8 * i, r[0]) && t.u32(e.data + 8 * i + 4, r[1]);
}

/* Degrees, minutes, seconds into degrees */
bool get_degrees(const Tiff &t, const Entry &e, double &deg)
{
    double v = 0, scale = 1;
    for (uint32_t i = 0; i < 3; i++, scale *= 60) {
        uint32_t r[2];
        if (!get_rational(t, e, i, r)) {
            return false;
        }
        if (r[1]) {
            v += static_cast<double>(r[0]) / r[1] / scale;
        }
    }
    deg = v;
    return true;
}

/* Call fn for each entry of the IFD at off */
template <typename Fn>
void for_each(const Tiff &t, uint32_t off, Fn fn)
{
    uint16_t n;
    if (off == 0 || !t.u16(off, n)) {
        return;
    }
    for (uint16_t i = 0; i < n; i++) {
        Entry e;
        if (read_entry(t, off + 2 + 12u * i, e)) {
            fn(e);
        }
    }
}

void parse_tiff(const Tiff &t, uint32_t ifd0, GalleryExif &out)
{
    uint32_t exif_ifd = 0, gps_ifd = 0;
    char date_plain[20] = "";
    for_each(t, ifd0, [&](const Entry &e) {
        uint32_t v;
        switch (e.tag) {
        case 0x010F: get_ascii(t, e, out.make, sizeof(out.make)); break;
        case 0x0110: get_ascii(t, e, out.model, sizeof(out.model)); break;
        case 0x0132: get_ascii(t, e, date_plain, sizeof(date_plain)); break;
        case 0x0112: if (get_uint(t, e, v) && v >= 1 && v <= 8) {
                out.orientation = static_cast<int>(v);
            }
            break;
        case 0x8769: if (get_uint(t, e, v)) {
                exif_ifd = v;
            }
            break;
        case 0x8825: if (get_uint(t, e, v)) {
                gps_ifd = v;
            }
            break;
        default: break;
        }
    });
    if (exif_ifd != ifd0) {
        for_each(t, exif_ifd, [&](const Entry &e) {
            uint32_t v;
            switch (e.tag) {
            case 0x829A: get_rational(t, e, 0, out.exposure); break;
            case 0x829D: get_rational(t, e, 0, out.f_number); break;
            case 0x920A: get_rational(t, e, 0, out.focal); break;
            case 0x8827: if (get_uint(t, e, v)) {
                    out.iso = static_cast<int>(v);
                }
                break;
            case 0x9003: get_ascii(t, e, out.date, sizeof(out.date)); break;
            default: break;
            }
        });
    }
    if (!out.date[0]) {
        memcpy(out.date, date_plain, sizeof(out.date));
    }
    if (gps_ifd && gps_ifd != ifd0 && gps_ifd != exif_ifd) {
        char lat_ref = 0, lon_ref = 0;
        bool has_lat = false, has_lon = false;
        for_each(t, gps_ifd, [&](const Entry &e) {
            char ref[2] = "";
            switch (e.tag) {
            case 1: get_ascii(t, e, ref, sizeof(ref)); lat_ref = ref[0]; break;
            case 2: has_lat = get_degrees(t, e, out.lat); break;
            case 3: get_ascii(t, e, ref, sizeof(ref)); lon_ref = ref[0]; break;
            case 4: has_lon = get_degrees(t, e, out.lon); break;
            default: break;
            }
        });
        out.has_gps = has_lat && has_lon && !(out.lat == 0 && out.lon == 0);
        if (lat_ref == 'S') {
            out.lat = -out.lat;
        }
        if (lon_ref == 'W') {
            out.lon = -out.lon;
        }
    }
}

} // namespace

bool gallery_exif_parse(const uint8_t *data, size_t len, GalleryExif &out)
{
    out = {};
    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) {
        return false;
    }
    /* walk the segments up to the image data: the EXIF block (APP1) and the frame header (SOFn) */
    size_t pos = 2;
    while (pos + 4 <= len) {
        if (data[pos] != 0xFF) {
            break;
        }
        const uint8_t marker = data[pos + 1];
        if (marker == 0xFF) {                   /* fill byte */
            pos++;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) { /* image data */
            break;
        }
        const size_t seg = data[pos + 2] << 8 | data[pos + 3];
        if (seg < 2) {
            break;
        }
        const uint8_t *body = data + pos + 4;
        const size_t body_len = seg - 2;
        const bool whole = pos + 4 + body_len <= len;
        const bool sof = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (sof && whole && body_len >= 5 && !out.width) {
            out.height = body[1] << 8 | body[2];
            out.width = body[3] << 8 | body[4];
        }
        if (marker == 0xE1 && !out.found && whole && body_len >= 14 && memcmp(body, "Exif\0\0", 6) == 0) {
            Tiff t = {body + 6, body_len - 6, false};
            uint16_t magic;
            uint32_t ifd0;
            t.big = t.p[0] == 'M' && t.p[1] == 'M';
            if ((t.big || (t.p[0] == 'I' && t.p[1] == 'I')) && t.u16(2, magic) && magic == 42 && t.u32(4, ifd0)) {
                out.found = true;
                parse_tiff(t, ifd0, out);
            }
        }
        pos += 2 + seg;
    }
    return out.found;
}

bool gallery_exif_read(const char *path, GalleryExif &out)
{
    out = {};
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    auto *buf = static_cast<uint8_t *>(malloc(HEAD_MAX));
    bool ok = false;
    if (buf) {
        const size_t n = fread(buf, 1, HEAD_MAX, f);
        ok = gallery_exif_parse(buf, n, out);
        free(buf);
    }
    fclose(f);
    return ok;
}

#ifdef GALLERY_EXIF_HOST_TEST
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        GalleryExif x;
        const bool ok = gallery_exif_read(argv[i], x);
        printf("%s: ok=%d found=%d make='%s' model='%s' date='%s' exp=%u/%u f=%u/%u focal=%u/%u iso=%d orient=%d gps=%d %.6f %.6f wh=%dx%d\n",
               argv[i], ok, x.found, x.make, x.model, x.date, x.exposure[0], x.exposure[1], x.f_number[0], x.f_number[1],
               x.focal[0], x.focal[1], x.iso, x.orientation, x.has_gps, x.lat, x.lon, x.width, x.height);
    }
    return 0;
}
#endif
