/* SPDX-License-Identifier: GPL-3.0-only */
/* Screen mirror: what lcd_fill / lcd_blit draw is copied (run-length coded) and sent to the host as
 * short USB-MIDI SysEx messages (straight into the SysEx ring: the SRAM has no room for a buffer; a draw waits for the USB,
 * up to MIRROR_WAIT_MS, then the rest of it is dropped and the screen is redrawn), so web/mirror.html can show the 240x240 screen on a computer (and so on a monitor).
 * Off until the host asks; the host repeats a keepalive, and no keepalive for MIRROR_TIMEOUT_MS switches it off.
 *
 *   host -> FM-1   F0 7D 53 43 c F7      c 0 stop, 1 start (and redraw everything), 2 keepalive
 *   FM-1 -> host   F0 7D 53 43 type packed7(payload) F7, payload bytes packed 7 to 8 (a byte of the 7 top bits
 *                  first, then the 7 low bytes); the last group may be shorter
 *     'R'  (none)                 clear the host's picture (the ring overflowed, a full redraw follows)
 *     'F'  x y w h hi lo          fill the rectangle with the RGB565 colour hi:lo
 *     'W'  x y w h                the pixels of the next 'D' messages go row by row into this rectangle
 *     'D'  tokens                 c < 128: c+1 literal pixels (2 bytes each, hi first); c >= 128: (c & 127) + 1
 *                                 copies of the one pixel that follows
 * Coordinates are bytes (the panel is 240x240). Everything runs in the main loop.
 * 1.6: a message goes in whole (sx_busy, as ota_wire_send): MIDI out (notes, clock, thru, the remote's feedback) never
 * lands inside one. While MIDI out waits, the next message waits for the ring to empty, so MIDI out waits for one or
 * two messages at most (~2-4 ms); without MIDI out, messages go in as soon as there's room (the USB kept busy).
 * The mirror stops when an update or UBOOT starts. */
#if !FELUCCA_OTA
#error "the screen mirror sends through the SysEx ring (FELUCCA_OTA)"
#endif
#define MIRROR_TIMEOUT_MS 6000u
#define MIRROR_WAIT_MS 60u
#define MIRROR_CHUNK 128u                /* raw payload bytes of one 'D' message (packed: 147, 51 USB packets of 64) */

static uint8_t mir_on, mir_lost;
static uint32_t mir_ms, mir_lost_ms;
static const uint8_t mir_none[1] = {0};

_Static_assert((8u + MIRROR_CHUNK + MIRROR_CHUNK / 7u + 8u + 2u) / 3u <= SXQ, "a mirror message fits the SysEx ring");

static uint32_t mir_pack7(const uint8_t *in, uint32_t n, uint8_t *out)
{
    uint32_t i = 0, o = 0;
    while (i < n) {
        uint32_t k = n - i > 7u ? 7u : n - i, j, msb = 0;
        for (j = 0; j < k; j++)
            msb |= (uint32_t)(in[i + j] >> 7) << j;
        out[o++] = (uint8_t)msb;
        for (j = 0; j < k; j++)
            out[o++] = in[i + j] & 0x7Fu;
        i += k;
    }
    return o;
}

/* one F0 7D 53 43 type .. F7 message into the SysEx ring, whole; waits for room (0: the USB did not drain) */
static int mir_send(uint8_t type, const uint8_t *raw, uint32_t n)
{
    uint8_t m[8 + MIRROR_CHUNK + MIRROR_CHUNK / 7u + 8u];
    uint32_t len = 0, i, pk, t0 = fm1_ms;
    m[len++] = 0xF0;
    m[len++] = 0x7D;
    m[len++] = 0x53;
    m[len++] = 0x43;
    m[len++] = type;
    len += mir_pack7(raw, n, m + len);
    m[len++] = 0xF7;
    pk = (len + 2u) / 3u;
    /* room for it; and if MIDI out is waiting, the ring empty first (ep1_tx sends it right after the SysEx) */
    while (SXQ - (so_w - so_r) < pk || (mo_w != mo_r && so_w != so_r)) {
        if (!usb.config || fm1_ms - t0 > MIRROR_WAIT_MS)
            return 0;
        fm1_wdt_feed();
    }
    sx_busy = 1;                                         /* no MIDI out packet inside the message (ep1_tx) */
    for (i = 0; i < len; i += 3u) {
        uint32_t k = len - i >= 3u ? 3u : len - i;
        uint32_t cin = k == 3u && i + 3u < len ? 4u : k == 3u ? 7u : 4u + k;
        sx_out_q[so_w % SXQ] = cin | (uint32_t)m[i] << 8 | (k > 1u ? (uint32_t)m[i + 1u] << 16 : 0u) |
                               (k > 2u ? (uint32_t)m[i + 2u] << 24 : 0u);
        RING_PUBLISH();
        so_w++;
    }
    sx_busy = 0;
    return 1;
}

static void mirror_fill(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint16_t c)
{
    uint8_t b[6];
    if (!mir_on || mir_lost || x > 239u || y > 239u || !w || !h || w > 240u || h > 240u)
        return;
    b[0] = (uint8_t)x;
    b[1] = (uint8_t)y;
    b[2] = (uint8_t)w;
    b[3] = (uint8_t)h;
    b[4] = (uint8_t)(c >> 8);
    b[5] = (uint8_t)c;
    if (!mir_send('F', b, 6u))
        mir_lost = 1;
}

static __attribute__((noinline)) void mirror_blit(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *px)
{
    uint8_t b[MIRROR_CHUNK + 4];
    uint32_t n = w * h, p = 0, nb = 0;
    if (!mir_on || mir_lost || x > 239u || y > 239u || !w || !h || w > 240u || h > 240u)
        return;
    b[0] = (uint8_t)x;
    b[1] = (uint8_t)y;
    b[2] = (uint8_t)w;
    b[3] = (uint8_t)h;
    if (!mir_send('W', b, 4u))
        goto lost;
    while (p < n) {
        uint32_t run = 1, lit, sz;
        while (p + run < n && run < 128u && px[(p + run) * 2u] == px[p * 2u] && px[(p + run) * 2u + 1u] == px[p * 2u + 1u])
            run++;
        if (run >= 2u) {
            lit = 0;
            sz = 3u;
        } else {                                         /* literal: up to 32 pixels, to where a run of 2 starts */
            lit = 1;
            while (p + lit < n && lit < 32u &&
                   !(p + lit + 1u < n && px[(p + lit) * 2u] == px[(p + lit + 1u) * 2u] &&
                     px[(p + lit) * 2u + 1u] == px[(p + lit + 1u) * 2u + 1u]))
                lit++;
            sz = 1u + lit * 2u;
        }
        if (nb + sz > MIRROR_CHUNK) {
            if (!mir_send('D', b, nb))
                goto lost;
            nb = 0;
        }
        if (!lit) {
            b[nb++] = (uint8_t)(0x80u | (run - 1u));
            b[nb++] = px[p * 2u];
            b[nb++] = px[p * 2u + 1u];
            p += run;
        } else {
            b[nb++] = (uint8_t)(lit - 1u);
            for (run = 0; run < lit * 2u; run++)
                b[nb++] = px[p * 2u + run];
            p += lit;
        }
    }
    if (nb && !mir_send('D', b, nb))
        goto lost;
    return;
lost:
    mir_lost = 1;                                        /* the rest is dropped; the redraw follows */
}

static void mirror_service(void)
{
    uint32_t cmd = usb.mirror_cmd;
    if (usb.ota_req || usb.uboot_req)                    /* an update or UBOOT: no mirror (the host opens it again) */
        mir_on = 0;
    if (cmd) {
        usb.mirror_cmd = 0;
        mir_ms = fm1_ms;
        if (cmd == 1u) {                                  /* stop */
            mir_on = 0;
        } else if (cmd == 2u) {                           /* start: the host's picture is empty, redraw it all */
            mir_lost = 0;
            mir_on = 1;
            mir_send('R', mir_none, 0);
            ui.force = 1;
        }
    }
    if (!mir_on)
        return;
    if (fm1_ms - mir_ms > MIRROR_TIMEOUT_MS || !usb.config) {
        mir_on = 0;
        return;
    }
    if (mir_lost && fm1_ms - mir_lost_ms > 150u) {
        mir_lost_ms = fm1_ms;
        mir_lost = 0;
        if (mir_send('R', mir_none, 0))
            ui.force = 1;
        else
            mir_lost = 1;
    }
}
