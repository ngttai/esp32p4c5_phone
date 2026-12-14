/*
 * Full-range (JFIF) colour for the hardware JPEG decoder.
 *
 * The decoder hands YUV to the 2D-DMA, whose RX channel 0 turns it into RGB with a matrix from ESP-IDF's table:
 * BT.601 TV range (Y 16..235, 298/256 = 1.164 gain). A JPEG is full range (JFIF), so pictures came out with more
 * contrast and the shadows crushed to black (measured: G 42 -> 31, R 50 -> 40). ESP-IDF v6.1 has no full-range
 * option; the matrix is plain registers, so this wraps dma2d_configure_color_space_conversion (linker --wrap, see
 * CMakeLists.txt) and writes the JFIF matrix over it. The hardware still does the work: no time cost.
 *
 * Only the decoder asks RX CSC for YUV -> RGB (the PPA converts on TX, the encoder not at all). BT.709 is left
 * as it is. The encoder is already full range: its JPEGs read back exactly in PIL.
 * Measured on the board (flat patches, RGB888): PIL gives (42,42,42) (50,20,10) (20,60,121) (200,150,101); the
 * TV matrix gave (31,30,30) (40,5,0) (6,51,120) (214,156,100), this one (42,42,42) (50,20,10) (20,60,121)
 * (200,150,100). Decode time unchanged (480x800 3.6 ms, 1920x1080 18.6 ms); YUV444 out plus a software
 * conversion would add 52 ms and 281 ms.
 * Raising ESP-IDF: check the table and register layout (hal/dma2d_types.h, soc/dma2d_struct.h) still match.
 */
#include "esp_private/dma2d.h"
#include "hal/dma2d_types.h"
#include "soc/dma2d_struct.h"

esp_err_t __real_dma2d_configure_color_space_conversion(dma2d_channel_handle_t chan, const dma2d_csc_config_t *config);

/* rows: R, G, B (param h, m, l); columns: Y, Cb, Cr, offset; out = (a*Y + b*Cb + c*Cr + d) >> 8.
 * JFIF: R = Y + 1.402 (Cr-128), G = Y - 0.344136 (Cb-128) - 0.714136 (Cr-128), B = Y + 1.772 (Cb-128).
 * d holds the -128 shifts; the hardware rounds by itself (+128 here came out 1 too high on the board). */
static const int s_jfif[3][4] = {
    {256,    0,  359, -359 * 128},
    {256,  -88, -183, (88 + 183) * 128},
    {256,  454,    0, -454 * 128},
};

static void set_row(volatile dma2d_color_param_reg_t *reg, const int *row)
{
    dma2d_color_param_reg_t v = {};
    v.a = row[0];
    v.b = row[1];
    v.c = row[2];
    v.d = row[3];
    reg->val[0] = v.val[0];
    reg->val[1] = v.val[1];
}

esp_err_t __wrap_dma2d_configure_color_space_conversion(dma2d_channel_handle_t chan, const dma2d_csc_config_t *config)
{
    esp_err_t err = __real_dma2d_configure_color_space_conversion(chan, config);
    /* The config holds tx_csc_option and rx_csc_option in one union and the channel handle is opaque, so look at
     * the result instead: RX 0 (the only RX channel with CSC) now holding the BT.601 TV matrix gets the JFIF one. */
    volatile dma2d_color_param_group_chn_reg_t *g = &DMA2D.in_channel[0].in_color_param_group;
    if (err == ESP_OK && g->param_h.a == 298 && g->param_h.b == 0 && g->param_h.c == 409) {
        set_row(&g->param_h, s_jfif[0]);
        set_row(&g->param_m, s_jfif[1]);
        set_row(&g->param_l, s_jfif[2]);
    }
    return err;
}
