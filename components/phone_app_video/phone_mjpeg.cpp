/* Raw MJPEG reading: see phone_mjpeg.h */
#include "phone_mjpeg.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include "driver/jpeg_decode.h"

namespace {
constexpr size_t FRAME_MAX = 2 * 1024 * 1024;   // largest picture
} // namespace

bool phone_mjpeg_is_raw(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot && (strcasecmp(dot, ".mjpeg") == 0 || strcasecmp(dot, ".mjpg") == 0);
}

/* Moves the file to the next start of a picture (FF D8 FF) at or after its position */
bool phone_mjpeg_sync(FILE *f, long end)
{
    uint8_t buf[512];
    long base = ftell(f);
    while (base + 3 <= end) {
        fseek(f, base, SEEK_SET);
        const size_t n = fread(buf, 1, sizeof(buf), f);
        if (n < 3) {
            break;
        }
        for (size_t i = 0; i + 3 <= n; i++) {
            if (buf[i] == 0xFF && buf[i + 1] == 0xD8 && buf[i + 2] == 0xFF) {
                fseek(f, base + static_cast<long>(i), SEEK_SET);
                return true;
            }
        }
        base += static_cast<long>(n) - 2;
    }
    return false;
}

/* Reads the next picture into in (decoder memory, grown as needed) and leaves the file just after it.
 * The marker segments are walked by their lengths, so a picture inside one (an EXIF thumbnail) does not
 * end the frame early; the coded data after SOS ends at the first marker that is not a stuffed FF 00 or
 * a restart. A broken picture is skipped: the search goes on from the next start. False at the end. */
bool phone_mjpeg_read(FILE *f, long end, uint8_t *&in, size_t &in_size, uint32_t &size)
{
    constexpr size_t BLOCK = 16 * 1024;
    const jpeg_decode_memory_alloc_cfg_t cfg = {.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
    for (int tries = 0; tries < 16; tries++) {
        if (!phone_mjpeg_sync(f, end)) {
            return false;
        }
        const long start = ftell(f);
        size_t len = 0;
        bool eof = false;
        /* at least n bytes of the picture in the buffer */
        auto need = [&](size_t n) {
            while (len < n) {
                if (len + BLOCK > in_size) {
                    if (len + BLOCK > FRAME_MAX + BLOCK) {
                        return false;
                    }
                    size_t got = 0;
                    auto *b = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(std::max(in_size * 2, len + BLOCK), &cfg, &got));
                    if (!b) {
                        return false;
                    }
                    if (len) {
                        memcpy(b, in, len);
                    }
                    free(in);
                    in = b;
                    in_size = got;
                }
                const size_t r = fread(in + len, 1, BLOCK, f);
                if (r == 0) {
                    eof = true;
                    return false;
                }
                len += r;
            }
            return true;
        };
        size_t i = 2;           // after SOI
        bool whole = false;
        while (need(i + 2) && in[i] == 0xFF) {
            const uint8_t m = in[i + 1];
            if (m == 0xFF) {                            // fill byte
                i++;
                continue;
            }
            if (m == 0xD9) {                            // EOI
                i += 2;
                whole = true;
                break;
            }
            if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {    // markers without a length
                i += 2;
                continue;
            }
            if (!need(i + 4)) {
                break;
            }
            i += 2 + (static_cast<size_t>(in[i + 2]) << 8 | in[i + 3]);
            if (m != 0xDA) {
                continue;
            }
            /* coded data up to the next real marker */
            bool marker = false;
            while (need(i + 2)) {
                auto *p = static_cast<uint8_t *>(memchr(in + i, 0xFF, len - i - 1));
                if (!p) {
                    i = len - 1;
                    continue;
                }
                i = static_cast<size_t>(p - in);
                const uint8_t b = in[i + 1];
                if (b == 0x00 || (b >= 0xD0 && b <= 0xD7)) {
                    i += 2;
                } else if (b == 0xFF) {
                    i++;
                } else {
                    marker = true;
                    break;
                }
            }
            if (!marker) {
                break;
            }
        }
        if (whole) {
            size = static_cast<uint32_t>(i);
            fseek(f, start + static_cast<long>(i), SEEK_SET);
            return true;
        }
        if (eof) {
            return false;
        }
        fseek(f, start + 2, SEEK_SET);       // broken: look for the next picture
    }
    return false;
}
