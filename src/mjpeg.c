#include "mjpeg.h"

#include <stdlib.h>
#include <string.h>

static const uint8_t zigzag[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                   41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                   30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

typedef struct {
    uint8_t vals[256];
    int maxcode[18]; /* -1 when no code has that length */
    int mincode[17];
    int valptr[17];
    int set;
} huff_t;

typedef struct {
    int id, h, v, tq, td, ta;
    int pw, ph; /* plane size, a whole number of MCUs */
    uint8_t *plane;
    size_t cap;
    int pred;
} comp_t;

struct mjpeg {
    uint16_t qt[4][64]; /* zigzag order, as in the file */
    int qset[4];
    huff_t dc[4], ac[4];
    int w, h, ncomp, restart, hmax, vmax;
    comp_t c[3];
    uint8_t *out;
    size_t outcap;
    /* bit reader */
    const uint8_t *p, *end;
    uint32_t buf;
    int cnt, marker;
};

mjpeg_t *mjpeg_new(void) { return calloc(1, sizeof(mjpeg_t)); }

void mjpeg_free(mjpeg_t *m)
{
    if (!m)
        return;
    for (int i = 0; i < 3; i++)
        free(m->c[i].plane);
    free(m->out);
    free(m);
}

static void fill(mjpeg_t *m)
{
    while (m->cnt <= 24) {
        int b = 0;
        if (!m->marker && m->p < m->end) {
            b = *m->p++;
            if (b == 0xff) {
                if (m->p < m->end && *m->p == 0x00) {
                    m->p++; /* stuffed zero */
                } else {
                    m->marker = 1; /* a marker: stay on its FF, feed zeros */
                    m->p--;
                    b = 0;
                }
            }
        }
        m->buf |= (uint32_t)b << (24 - m->cnt);
        m->cnt += 8;
    }
}

static int getbits(mjpeg_t *m, int n)
{
    if (!n)
        return 0;
    fill(m);
    int v = (int)(m->buf >> (32 - n));
    m->buf <<= n;
    m->cnt -= n;
    return v;
}

static int extend(int v, int s) { return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v; }

static int hdecode(mjpeg_t *m, const huff_t *t)
{
    fill(m);
    int code = 0;
    for (int l = 1; l <= 16; l++) {
        code = code << 1 | (int)(m->buf >> 31);
        m->buf <<= 1;
        m->cnt--;
        if (t->maxcode[l] >= 0 && code <= t->maxcode[l])
            return t->vals[(t->valptr[l] + code - t->mincode[l]) & 255];
    }
    return -1;
}

/* 8x8 inverse DCT, fixed point (the usual "islow" factorisation): d holds dequantised coefficients in natural
 * order, the result is written to out with the given stride, level shifted and clamped. */
#define F(x) ((int)((x) * 4096 + 0.5))
#define SH(x) ((x) * 4096)
#define IDCT1D(s0, s1, s2, s3, s4, s5, s6, s7)                                                                         \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3;                                                            \
    p2 = s2;                                                                                                           \
    p3 = s6;                                                                                                           \
    p1 = (p2 + p3) * F(0.5411961f);                                                                                    \
    t2 = p1 + p3 * F(-1.847759065f);                                                                                   \
    t3 = p1 + p2 * F(0.765366865f);                                                                                    \
    p2 = s0;                                                                                                           \
    p3 = s4;                                                                                                           \
    t0 = SH(p2 + p3);                                                                                                  \
    t1 = SH(p2 - p3);                                                                                                  \
    x0 = t0 + t3;                                                                                                      \
    x3 = t0 - t3;                                                                                                      \
    x1 = t1 + t2;                                                                                                      \
    x2 = t1 - t2;                                                                                                      \
    t0 = s7;                                                                                                           \
    t1 = s5;                                                                                                           \
    t2 = s3;                                                                                                           \
    t3 = s1;                                                                                                           \
    p3 = t0 + t2;                                                                                                      \
    p4 = t1 + t3;                                                                                                      \
    p1 = t0 + t3;                                                                                                      \
    p2 = t1 + t2;                                                                                                      \
    p5 = (p3 + p4) * F(1.175875602f);                                                                                  \
    t0 = t0 * F(0.298631336f);                                                                                         \
    t1 = t1 * F(2.053119869f);                                                                                         \
    t2 = t2 * F(3.072711026f);                                                                                         \
    t3 = t3 * F(1.501321110f);                                                                                         \
    p1 = p5 + p1 * F(-0.899976223f);                                                                                   \
    p2 = p5 + p2 * F(-2.562915447f);                                                                                   \
    p3 = p3 * F(-1.961570560f);                                                                                        \
    p4 = p4 * F(-0.390180644f);                                                                                        \
    t3 += p1 + p4;                                                                                                     \
    t2 += p2 + p3;                                                                                                     \
    t1 += p2 + p4;                                                                                                     \
    t0 += p1 + p3;

static uint8_t clamp8(int x) { return (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x); }

static void idct(const int *d, uint8_t *out, int stride)
{
    int tmp[64];
    for (int i = 0; i < 8; i++) {
        const int *s = d + i;
        int *v = tmp + i;
        if (!s[8] && !s[16] && !s[24] && !s[32] && !s[40] && !s[48] && !s[56]) {
            int dc = s[0] * 4; /* only a DC term: every output of the column is the same */
            for (int k = 0; k < 8; k++)
                v[k * 8] = dc;
        } else {
            IDCT1D(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56])
            x0 += 512;
            x1 += 512;
            x2 += 512;
            x3 += 512;
            v[0] = (x0 + t3) >> 10;
            v[56] = (x0 - t3) >> 10;
            v[8] = (x1 + t2) >> 10;
            v[48] = (x1 - t2) >> 10;
            v[16] = (x2 + t1) >> 10;
            v[40] = (x2 - t1) >> 10;
            v[24] = (x3 + t0) >> 10;
            v[32] = (x3 - t0) >> 10;
        }
    }
    for (int i = 0; i < 8; i++) {
        const int *s = tmp + i * 8;
        uint8_t *o = out + i * stride;
        IDCT1D(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7])
        x0 += 65536 + (128 << 17);
        x1 += 65536 + (128 << 17);
        x2 += 65536 + (128 << 17);
        x3 += 65536 + (128 << 17);
        o[0] = clamp8((x0 + t3) >> 17);
        o[7] = clamp8((x0 - t3) >> 17);
        o[1] = clamp8((x1 + t2) >> 17);
        o[6] = clamp8((x1 - t2) >> 17);
        o[2] = clamp8((x2 + t1) >> 17);
        o[5] = clamp8((x2 - t1) >> 17);
        o[3] = clamp8((x3 + t0) >> 17);
        o[4] = clamp8((x3 - t0) >> 17);
    }
}

static int decode_block(mjpeg_t *m, comp_t *c, uint8_t *dst, int stride)
{
    int blk[64];
    const uint16_t *q = m->qt[c->tq];
    memset(blk, 0, sizeof blk);
    int t = hdecode(m, &m->dc[c->td]);
    if (t < 0 || t > 11)
        return -1;
    c->pred += t ? extend(getbits(m, t), t) : 0;
    blk[0] = c->pred * q[0];
    for (int k = 1; k < 64;) {
        int rs = hdecode(m, &m->ac[c->ta]);
        if (rs < 0)
            return -1;
        int r = rs >> 4, s = rs & 15;
        if (!s) {
            if (r != 15)
                break;
            k += 16;
            continue;
        }
        k += r;
        if (k > 63)
            return -1;
        blk[zigzag[k]] = extend(getbits(m, s), s) * q[k];
        k++;
    }
    idct(blk, dst, stride);
    return 0;
}

static int restart_sync(mjpeg_t *m)
{
    /* drop the bits left over, find the next RSTn marker and step over it */
    m->buf = 0;
    m->cnt = 0;
    while (m->p + 1 < m->end && !(m->p[0] == 0xff && m->p[1] >= 0xd0 && m->p[1] <= 0xd7))
        m->p++;
    if (m->p + 1 >= m->end)
        return -1;
    m->p += 2;
    m->marker = 0;
    for (int i = 0; i < m->ncomp; i++)
        m->c[i].pred = 0;
    return 0;
}

static int scan(mjpeg_t *m)
{
    int mcux = (m->w + 8 * m->hmax - 1) / (8 * m->hmax), mcuy = (m->h + 8 * m->vmax - 1) / (8 * m->vmax);
    for (int i = 0; i < m->ncomp; i++) {
        comp_t *c = &m->c[i];
        c->pw = mcux * c->h * 8;
        c->ph = mcuy * c->v * 8;
        size_t need = (size_t)c->pw * c->ph;
        if (need > c->cap) {
            uint8_t *n = realloc(c->plane, need);
            if (!n)
                return -1;
            c->plane = n;
            c->cap = need;
        }
        c->pred = 0;
    }
    int count = 0;
    for (int my = 0; my < mcuy; my++)
        for (int mx = 0; mx < mcux; mx++) {
            if (m->restart && count && count % m->restart == 0 && restart_sync(m))
                return -1;
            count++;
            for (int i = 0; i < m->ncomp; i++) {
                comp_t *c = &m->c[i];
                for (int by = 0; by < c->v; by++)
                    for (int bx = 0; bx < c->h; bx++) {
                        uint8_t *dst = c->plane + (size_t)(my * c->v + by) * 8 * c->pw + (size_t)(mx * c->h + bx) * 8;
                        if (decode_block(m, c, dst, c->pw))
                            return -1;
                    }
            }
        }
    return 0;
}

static int build_huff(huff_t *t, const uint8_t *bits, const uint8_t *vals, int n)
{
    int code = 0, k = 0;
    memset(t, 0, sizeof *t);
    for (int l = 1; l <= 16; l++) {
        t->valptr[l] = k;
        t->mincode[l] = code;
        code += bits[l - 1];
        k += bits[l - 1];
        t->maxcode[l] = bits[l - 1] ? code - 1 : -1;
        if (code > (1 << l))
            return -1;
        code <<= 1;
    }
    if (k > 256 || k > n)
        return -1;
    memcpy(t->vals, vals, (size_t)k);
    t->set = 1;
    return 0;
}

static int to_yuyv(mjpeg_t *m)
{
    int ow = (m->w + 1) & ~1;
    size_t need = (size_t)ow * m->h * 2;
    if (need > m->outcap) {
        uint8_t *n = realloc(m->out, need);
        if (!n)
            return -1;
        m->out = n;
        m->outcap = need;
    }
    int *cx1 = malloc(sizeof(int) * (size_t)ow * 2), *cx2;
    if (!cx1)
        return -1;
    cx2 = cx1 + ow;
    for (int x = 0; x < ow; x++) {
        cx1[x] = m->ncomp == 3 ? x * m->c[1].h / m->hmax : 0;
        cx2[x] = m->ncomp == 3 ? x * m->c[2].h / m->hmax : 0;
    }
    for (int y = 0; y < m->h; y++) {
        const uint8_t *yp = m->c[0].plane + (size_t)y * m->c[0].pw;
        const uint8_t *cb = NULL, *cr = NULL;
        if (m->ncomp == 3) {
            cb = m->c[1].plane + (size_t)(y * m->c[1].v / m->vmax) * m->c[1].pw;
            cr = m->c[2].plane + (size_t)(y * m->c[2].v / m->vmax) * m->c[2].pw;
        }
        uint8_t *o = m->out + (size_t)y * ow * 2;
        for (int x = 0; x < ow; x += 2) {
            /* the chroma of an even pixel is used for the pair */
            o[0] = yp[x];
            o[1] = cb ? cb[cx1[x]] : 128;
            o[2] = x + 1 < m->c[0].pw ? yp[x + 1] : yp[x];
            o[3] = cr ? cr[cx2[x]] : 128;
            o += 4;
        }
    }
    free(cx1);
    return 0;
}

int mjpeg_decode_yuyv(mjpeg_t *m, const uint8_t *jpg, size_t len, int *w, int *h, const uint8_t **yuyv)
{
    const uint8_t *p = jpg, *end = jpg + len;
    int have_sof = 0, scanned = 0;
    if (len < 4 || p[0] != 0xff || p[1] != 0xd8)
        return -1;
    p += 2;
    m->restart = 0;
    while (p + 4 <= end && !scanned) {
        if (p[0] != 0xff) {
            p++;
            continue;
        }
        int mk = p[1];
        if (mk == 0xff) {
            p++;
            continue;
        }
        if (mk == 0xd8 || mk == 0x01 || (mk >= 0xd0 && mk <= 0xd7) || mk == 0x00) {
            p += 2;
            continue;
        }
        if (mk == 0xd9)
            break;
        int seglen = p[2] << 8 | p[3];
        if (seglen < 2 || p + 2 + seglen > end)
            return -1;
        const uint8_t *s = p + 4, *se = p + 2 + seglen;
        switch (mk) {
        case 0xdb: /* DQT */
            while (s < se) {
                int pq = s[0] >> 4, tq = s[0] & 15;
                s++;
                if (tq > 3 || se - s < (pq ? 128 : 64))
                    return -1;
                for (int i = 0; i < 64; i++, s += pq ? 2 : 1)
                    m->qt[tq][i] = pq ? (uint16_t)(s[0] << 8 | s[1]) : s[0];
                m->qset[tq] = 1;
            }
            break;
        case 0xc4: /* DHT */
            while (se - s >= 17) {
                int tc = s[0] >> 4, th = s[0] & 15, n = 0;
                if (tc > 1 || th > 3)
                    return -1;
                for (int i = 1; i <= 16; i++)
                    n += s[i];
                if (n > 256 || se - s < 17 + n)
                    return -1;
                if (build_huff(tc ? &m->ac[th] : &m->dc[th], s + 1, s + 17, n))
                    return -1;
                s += 17 + n;
            }
            break;
        case 0xdd: /* DRI */
            if (se - s < 2)
                return -1;
            m->restart = s[0] << 8 | s[1];
            break;
        case 0xc0:
        case 0xc1: { /* SOF0 / SOF1: baseline and extended sequential, Huffman */
            if (se - s < 6 || s[0] != 8)
                return -1;
            m->h = s[1] << 8 | s[2];
            m->w = s[3] << 8 | s[4];
            m->ncomp = s[5];
            if (m->w < 1 || m->h < 1 || (m->ncomp != 1 && m->ncomp != 3) || se - s < 6 + 3 * m->ncomp)
                return -1;
            m->hmax = m->vmax = 1;
            for (int i = 0; i < m->ncomp; i++) {
                comp_t *c = &m->c[i];
                c->id = s[6 + 3 * i];
                c->h = s[7 + 3 * i] >> 4;
                c->v = s[7 + 3 * i] & 15;
                c->tq = s[8 + 3 * i];
                if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 || c->tq > 3)
                    return -1;
                if (m->ncomp == 1)
                    c->h = c->v = 1; /* a single component is not subsampled */
                if (c->h > m->hmax)
                    m->hmax = c->h;
                if (c->v > m->vmax)
                    m->vmax = c->v;
            }
            have_sof = 1;
            break;
        }
        case 0xc2:
        case 0xc3:
        case 0xc5:
        case 0xc6:
        case 0xc7:
        case 0xc9:
        case 0xca:
        case 0xcb:
        case 0xcd:
        case 0xce:
        case 0xcf:
            return -2; /* progressive, lossless, arithmetic: not supported */
        case 0xda: { /* SOS */
            if (!have_sof || se - s < 1 || s[0] != m->ncomp || se - s < 1 + 2 * m->ncomp + 3)
                return -1;
            for (int i = 0; i < m->ncomp; i++) {
                int id = s[1 + 2 * i], found = 0;
                for (int k = 0; k < m->ncomp; k++)
                    if (m->c[k].id == id) {
                        m->c[k].td = s[2 + 2 * i] >> 4;
                        m->c[k].ta = s[2 + 2 * i] & 15;
                        found = 1;
                    }
                if (!found)
                    return -1;
            }
            for (int i = 0; i < m->ncomp; i++) {
                comp_t *c = &m->c[i];
                if (c->td > 3 || c->ta > 3 || !m->dc[c->td].set || !m->ac[c->ta].set || !m->qset[c->tq])
                    return -1;
            }
            m->p = se;
            m->end = end;
            m->buf = 0;
            m->cnt = 0;
            m->marker = 0;
            if (scan(m))
                return -1;
            scanned = 1;
            continue;
        }
        default:
            break;
        }
        p += 2 + seglen;
    }
    if (!scanned)
        return -1;
    if (to_yuyv(m))
        return -1;
    *w = m->w;
    *h = m->h;
    *yuyv = m->out;
    return 0;
}
