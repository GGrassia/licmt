/* licmt - lossless compressor for Bayer sensor mosaics (and 8/16-bit gray/RGB images). */
/* ---- reproducibility guards: these builds would silently produce an incompatible bitstream ---- */
#if defined(__i386__) && !defined(__SSE2_MATH__)
#error "licmt requires SSE2 floating point (64-bit build, or -msse2 -mfpmath=sse): x87 math breaks reproducibility"
#endif
#if defined(_M_IX86) && (!defined(_M_IX86_FP) || _M_IX86_FP < 2)
#error "licmt requires SSE2 floating point (/arch:SSE2 or a 64-bit build): x87 math breaks reproducibility"
#endif
#if defined(__FAST_MATH__) || defined(_M_FP_FAST)
#error "do not build licmt with -ffast-math or /fp:fast: it breaks reproducibility between machines"
#endif
#if defined(_M_FP_CONTRACT)
#error "do not build licmt with /fp:contract: FMA contraction breaks reproducibility between machines"
#endif

#define LICMT_VERSION "1.1.0"
#define LICT_BITSTREAM 1

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  ifndef __USE_MINGW_ANSI_STDIO
#    define __USE_MINGW_ANSI_STDIO 1
#  endif
#  include <windows.h>
#  include <process.h>
#else
#  include <pthread.h>
#  include <unistd.h>
#endif
/*
 * LICM - Lossless Image Context Mixing
 * Compressore lossless per immagini a 8/16 bit (grigio, RGB, mosaico Bayer RAW).
 * Privilegia la dimensione sulla velocità.
 *
 * Pipeline per ogni pixel:
 *  1. 13-15 predittori (fissi, NLMS adattivi, inter-canale)
 *  2. fusione pesata in base agli errori recenti di ciascun predittore
 *  3. correzione del bias per contesto
 *  4. residuo scomposto in decisioni binarie
 *  5. 8 modelli di contesto x 2 velocità -> 2 mixer logistici -> 2 APM/SSE
 *  6. codifica aritmetica binaria a 32 bit
 *
 * Tutta la matematica che influenza il bitstream usa solo + - * / IEEE double
 * o interi: niente exp/log/pow, quindi encoder e decoder coincidono su
 * piattaforme diverse purché si compili SENZA -ffast-math e CON -ffp-contract=off.
 *
 * Compilazione: gcc -O2 -ffp-contract=off -o licm licm.c
 * Uso:   licm c [-b] input.pgm|ppm output.licm     (-b = mosaico Bayer)
 *        licm d input.licm output.pgm|ppm
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#ifndef MIXA
#define MIXA 2
#endif
#ifndef OL2L
#define OL2L 0.9995
#endif
#ifndef LIM1
#define LIM1 30
#endif
#ifndef LIM2
#define LIM2 250
#endif
#ifndef WINIT
#define WINIT 16
#endif
#ifndef MSH
#define MSH 16
#endif
#ifndef LR
#define LR 6
#endif

typedef uint8_t U8; typedef uint16_t U16; typedef uint32_t U32; typedef int64_t I64;

/* ---------------- squash / stretch (dominio logistico intero) ---------------- */
static int squash(int d) {
    static const int t[33] = {1,2,3,6,10,16,27,45,73,120,194,310,488,747,1101,1546,
        2047,2549,2994,3348,3607,3785,3901,3975,4022,4050,4068,4079,4085,4089,4092,4093,4094};
    if (d > 2047) return 4095;
    if (d < -2047) return 1;
    int w = d & 127; d = (d >> 7) + 16;
    return (t[d] * (128 - w) + t[d + 1] * w + 64) >> 7;
}
static short stretchT[4096];
static void init_stretch(void) {
    int pi = 0;
    for (int x = -2047; x <= 2047; x++) {
        int v = squash(x);
        for (int i = pi; i <= v; i++) stretchT[i] = (short)x;
        pi = v + 1;
    }
    for (int i = pi; i < 4096; i++) stretchT[i] = 2047;
}
#define stretch(p) (stretchT[p])

/* ---------------- codificatore aritmetico ---------------- */
typedef struct { U32 x1, x2, x; U8 *buf; size_t pos, len, cap; } AC;
static void ac_put(AC *a, U8 c) {
    if (a->pos == a->cap) { a->cap = a->cap ? a->cap * 2 : 1 << 20; a->buf = realloc(a->buf, a->cap); }
    a->buf[a->pos++] = c;
}
static int ac_get(AC *a) { return a->pos < a->len ? a->buf[a->pos++] : 0; }
static void ac_init_dec(AC *a) { a->x1 = 0; a->x2 = 0xffffffff; a->x = 0; for (int i = 0; i < 4; i++) a->x = (a->x << 8) | ac_get(a); }
static int ac_code(AC *a, int dec, int bit, int p /*P(1), 12 bit*/) {
    U32 xmid = a->x1 + (U32)(((uint64_t)(a->x2 - a->x1) * (U32)p) >> 12);
    if (dec) bit = a->x <= xmid;
    if (bit) a->x2 = xmid; else a->x1 = xmid + 1;
    while (((a->x1 ^ a->x2) & 0xff000000) == 0) {
        if (dec) a->x = (a->x << 8) | ac_get(a); else ac_put(a, a->x2 >> 24);
        a->x1 <<= 8; a->x2 = (a->x2 << 8) | 255;
    }
    return bit;
}
static void ac_flush(AC *a) { for (int i = 0; i < 4; i++) { ac_put(a, a->x1 >> 24); a->x1 <<= 8; } }

/* ---------------- modelli di contesto ---------------- */
#define NNODE 256
#define NM 13
#define NH 3
#define HBITS 22
#define NIN (NM * 2 + 1)
typedef struct { U16 p1, p2; U8 n1, n2; } Slot;
static int rec[1024];

/* mixer */
#define NMIX 2

/* APM / SSE */
typedef struct { U16 *t; int n, idx; } APM;

/* Stato completo del modello: uno per thread, reinizializzato all'inizio di ogni riquadro. */
typedef struct {
    Slot *mt[NM]; int msize[NM];
    int mctx[NM];            /* contesto del pixel corrente per ogni modello */
    Slot *cur[NM];
    int tx[NIN];
    int *mw[NMIX]; int mnsel[NMIX], msel[NMIX], mdot[NMIX], mpr[NMIX];
    APM apm1, apm2;
    int pixQE, pixQA, pixQB; /* contesti degli APM */
} Model;
static int apm_alloc(APM *a, int n) { a->n = n; a->t = malloc(sizeof(U16) * n * 33); return a->t != NULL; }
static void apm_reset(APM *a) {
    for (int i = 0; i < a->n; i++) for (int j = 0; j < 33; j++) a->t[i * 33 + j] = (U16)(squash((j - 16) * 128) * 16);
    a->idx = 0;
}
static int apm_p(APM *a, int pr, int cx) {
    int s = stretch(pr) + 2048, lo = s >> 7, w = s & 127;
    a->idx = lo + cx * 33;
    int r = (a->t[a->idx] * (128 - w) + a->t[a->idx + 1] * w) >> 11;
    if (w >= 64) a->idx++;
    return r < 1 ? 1 : r > 4095 ? 4095 : r;
}
static void apm_upd(APM *a, int y, int rate) {
    int g = (y << 16) + (y << rate) - y - y;
    a->t[a->idx] += (g - a->t[a->idx]) >> rate;
}


static const int model_sz[NM] = {4 * 32, 32 * 64, 27 * 32, 16 * 32, 36 * 32, 48 * 32, 64, 32 * 16 * 4, 32 * 32, 27 * 64 * 16, (1 << HBITS) / NNODE, (1 << HBITS) / NNODE, (1 << HBITS) / NNODE};
static const int model_nsel[NMIX] = {NNODE, 32 * 4};

/* tabelle costanti condivise in sola lettura: chiamare una volta prima di avviare i thread */
static void tables_init(void) {
    init_stretch();
    for (int i = 0; i < 1024; i++) rec[i] = (int)(65536.0 / (i + 1.6));
}
static void model_free(Model *M) {
    for (int m = 0; m < NM; m++) free(M->mt[m]);
    for (int k = 0; k < NMIX; k++) free(M->mw[k]);
    free(M->apm1.t); free(M->apm2.t);
    memset(M, 0, sizeof *M);
}
static int model_alloc(Model *M) {
    memset(M, 0, sizeof *M);
    int ok = 1;
    for (int m = 0; m < NM; m++) { M->msize[m] = model_sz[m]; ok &= (M->mt[m] = malloc(sizeof(Slot) * model_sz[m] * NNODE)) != NULL; }
    for (int k = 0; k < NMIX; k++) { M->mnsel[k] = model_nsel[k]; ok &= (M->mw[k] = malloc(sizeof(int) * NIN * model_nsel[k])) != NULL; }
    ok &= apm_alloc(&M->apm1, NNODE * 32);
    ok &= apm_alloc(&M->apm2, NNODE * 64);
    if (!ok) model_free(M);
    return ok;
}
/* riporta il modello allo stato iniziale, identico a uno appena creato */
static void model_reset(Model *M) {
    for (int m = 0; m < NM; m++)
        for (int i = 0; i < M->msize[m] * NNODE; i++) { M->mt[m][i].p1 = M->mt[m][i].p2 = 32768; M->mt[m][i].n1 = M->mt[m][i].n2 = 0; }
    for (int k = 0; k < NMIX; k++)
        for (int i = 0; i < NIN * M->mnsel[k]; i++) M->mw[k][i] = (1 << 16) / WINIT;
    apm_reset(&M->apm1); apm_reset(&M->apm2);
    memset(M->mctx, 0, sizeof M->mctx); memset(M->cur, 0, sizeof M->cur); memset(M->tx, 0, sizeof M->tx);
    memset(M->msel, 0, sizeof M->msel); memset(M->mdot, 0, sizeof M->mdot); memset(M->mpr, 0, sizeof M->mpr);
    M->pixQE = M->pixQA = M->pixQB = 0;
}

static void slot_upd(Slot *s, int y) {
    int t = y ? 65535 : 0;
    s->p1 += (int)(((I64)(t - s->p1) * rec[s->n1]) >> 16); if (s->n1 < LIM1) s->n1++;
    s->p2 += (int)(((I64)(t - s->p2) * rec[s->n2]) >> 16); if (s->n2 < LIM2) s->n2++;
}

/* codifica/decodifica di un bit nel nodo 'node' */
static int code_bit(Model *M, AC *a, int dec, int node, int bit) {
    for (int m = 0; m < NM; m++) {
        Slot *s = M->cur[m] = m < NM - NH ? &M->mt[m][M->mctx[m] * NNODE + node]
                 : &M->mt[m][(((U32)M->mctx[m] * 2654435761u) ^ ((U32)node * 0x9E3779B1u)) >> (32 - HBITS)];
        int p1 = s->p1 >> 4, p2 = s->p2 >> 4;
        if (p1 < 1) p1 = 1; if (p1 > 4095) p1 = 4095;
        if (p2 < 1) p2 = 1; if (p2 > 4095) p2 = 4095;
        M->tx[2 * m] = stretch(p1); M->tx[2 * m + 1] = stretch(p2);
    }
    M->tx[NIN - 1] = 256;
    M->msel[0] = node; M->msel[1] = M->pixQE * 4 + (node == 0 ? 0 : node == 1 ? 1 : node < 26 ? 2 : 3);
    int st = 0;
    for (int k = 0; k < NMIX; k++) {
        int *w = M->mw[k] + M->msel[k] * NIN; I64 dot = 0;
        for (int i = 0; i < NIN; i++) dot += (I64)M->tx[i] * w[i];
        int d = (int)(dot >> 16);
        if (d > 2047) d = 2047; if (d < -2047) d = -2047;
        M->mdot[k] = d; M->mpr[k] = squash(d); st += d;
    }
    int pm = squash(st / NMIX);
    int pa1 = apm_p(&M->apm1, pm, node * 32 + M->pixQE);
    int pa2 = apm_p(&M->apm2, pm, node * 64 + M->pixQA * 8 + M->pixQB);
    int p = (pm * 2 + pa1 * 3 + pa2 * 3 + 4) >> 3;
    if (p < 1) p = 1; if (p > 4095) p = 4095;

    bit = ac_code(a, dec, bit, p);

    for (int m = 0; m < NM; m++) slot_upd(M->cur[m], bit);
    for (int k = 0; k < NMIX; k++) {
        int *w = M->mw[k] + M->msel[k] * NIN;
        int err = ((bit << 12) - M->mpr[k]) * LR;
        for (int i = 0; i < NIN; i++) w[i] += (M->tx[i] * err + (1 << (MSH - 1))) >> MSH;
    }
    apm_upd(&M->apm1, bit, 7); apm_upd(&M->apm2, bit, 7);
    return bit;
}

/* residuo -> albero binario: zero?, segno, lunghezza unaria, mantissa */
static int code_residual(Model *M, AC *a, int dec, int e) {
    int nz = code_bit(M, a, dec, 0, e != 0);
    if (!nz) return 0;
    int sg = code_bit(M, a, dec, 1, e < 0);
    int v = e < 0 ? -e : e, k = 0;
    if (!dec) { while ((v >> (k + 1)) != 0) k++; }
    int kk = 0;
    while (kk < 24) {
        int b = code_bit(M, a, dec, 2 + kk, kk < k);
        if (!b) break;
        kk++;
    }
    k = kk;
    int r = 1, first = 0;
    for (int j = 0; j < k; j++) {
        int bitpos = k - 1 - j;
        int sub = j == 0 ? 0 : j == 1 ? 1 + first : 3 + (j - 2 < 4 ? j - 2 : 4);
        int b = code_bit(M, a, dec, 26 + k * 8 + sub, (v >> bitpos) & 1);
        if (j == 0) first = b;
        r = (r << 1) | b;
    }
    return sg ? -r : r;
}

/* ---------------- immagine ---------------- */
typedef struct {
    int w, h, ch, maxval, mode;     /* mode: 0 grigio/RGB, 1 Bayer */
    int *pix;                       /* interleaved, w*h*ch */
} Image;

static int qlog(I64 v) {               /* log2 a mezzi passi */
    if (v <= 0) return 0;
    int b = 0; I64 t = v; while (t) { b++; t >>= 1; }
    int half = b >= 2 ? (int)((v >> (b - 2)) & 1) : 0;
    return 2 * b - 1 + half;
}
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ---------------- minimi quadrati online (OLS con oblio esponenziale) ----------------
 * Ad ogni pixel aggiorna la matrice di covarianza e risolve il sistema con Cholesky:
 * è un predittore lineare ri-addestrato continuamente sul vicinato già codificato. */
#define OLS_MAX 24
#ifndef OLSK
#define OLSK 4
#endif
typedef struct { int n, cnt; double lambda, nu; double C[OLS_MAX * OLS_MAX], b[OLS_MAX], w[OLS_MAX]; } OLS;
static void ols_init(OLS *o, int n, double lambda, double nu) { memset(o, 0, sizeof *o); o->n = n; o->lambda = lambda; o->nu = nu; }
static double ols_pred(OLS *o, const double *x) { double s = 0; for (int i = 0; i < o->n; i++) s += o->w[i] * x[i]; return s; }
static void ols_upd(OLS *o, const double *x, double y) {
    int n = o->n; double l = o->lambda, k = 1.0 - l;
    for (int i = 0; i < n; i++) {
        double *row = o->C + i * OLS_MAX, kx = k * x[i];
        for (int j = 0; j < n; j++) row[j] = l * row[j] + kx * x[j];
        o->b[i] = l * o->b[i] + kx * y;
    }
    if (++o->cnt % OLSK) return;
    double L[OLS_MAX * OLS_MAX];
    for (int i = 0; i < n; i++) for (int j = 0; j <= i; j++) {
        double s = o->C[i * OLS_MAX + j] + (i == j ? o->nu : 0.0);
        for (int t = 0; t < j; t++) s -= L[i * OLS_MAX + t] * L[j * OLS_MAX + t];
        if (i == j) { if (s <= 0) return; L[i * OLS_MAX + i] = sqrt(s); }
        else L[i * OLS_MAX + j] = s / L[j * OLS_MAX + j];
    }
    double z[OLS_MAX];
    for (int i = 0; i < n; i++) { double s = o->b[i]; for (int t = 0; t < i; t++) s -= L[i * OLS_MAX + t] * z[t]; z[i] = s / L[i * OLS_MAX + i]; }
    for (int i = n - 1; i >= 0; i--) { double s = z[i]; for (int t = i + 1; t < n; t++) s -= L[t * OLS_MAX + i] * o->w[t]; o->w[i] = s / L[i * OLS_MAX + i]; }
}

#define NPMAX 20
#define NL_IN 16
#define PX 3
#define PY 3
#define NOLS 4
typedef struct {
    int w, h, stride;
    int *v;                  /* valori con bordo di PX/PY pixel */
    int ref, ref2;           /* piani di riferimento (-1 nessuno) */
    int maxv;                /* valore massimo del piano (i piani differenza hanno 2*maxval) */
    float *perr[3];          /* errori assoluti per predittore, 3 righe */
    int *res[3];             /* residui finali, 3 righe */
    double nlw[2][NL_IN];    /* pesi NLMS (veloce, lento) */
    OLS ols[NOLS - 1], olsp[4], ols2; int ols2init;
} Plane;

#define PAD 2
#define P(p, x, y) ((p)->v[((y) + PY) * (p)->stride + (x) + PX])

/* processa l'intera immagine (encoder e decoder condividono questo codice) */
static void process(Model *M, Plane *pl, int np, AC *a, int dec) {
    int W = pl[0].w, H = pl[0].h;
    for (int q = 0; q < np; q++) {
        Plane *p = &pl[q]; int mid = (p->maxv + 1) / 2;
        for (int y = -PY; y < 0; y++) for (int x = -PX; x < W + PX; x++) P(p, x, y) = mid;
    }
    for (int y = 0; y < H; y++) {
        for (int q = 0; q < np; q++) {
            Plane *p = &pl[q], *r = p->ref >= 0 ? &pl[p->ref] : NULL, *r2 = p->ref2 >= 0 ? &pl[p->ref2] : NULL;
            int maxval = p->maxv;
            /* bordi: colonne sinistre della riga corrente = primo pixel della riga sopra */
            for (int x = -PX; x < 0; x++) P(p, x, y) = P(p, 0, y - 1);
            float *eC = p->perr[y % 3] + PAD * NPMAX, *eN = p->perr[(y + 2) % 3] + PAD * NPMAX, *eNN = p->perr[(y + 1) % 3] + PAD * NPMAX;
            int *rC = p->res[y % 3] + PAD, *rN = p->res[(y + 2) % 3] + PAD, *rNN = p->res[(y + 1) % 3] + PAD;
            int *rR = r ? r->res[y % 3] + PAD : NULL;
            memset(p->perr[y % 3], 0, sizeof(float) * (W + 2 * PAD) * NPMAX);
            memset(p->res[y % 3], 0, sizeof(int) * (W + 2 * PAD));
            for (int x = 0; x < W; x++) {
                int N = P(p, x, y - 1), Wv = P(p, x - 1, y), NW = P(p, x - 1, y - 1), NE = P(p, x + 1, y - 1);
                int NN = P(p, x, y - 2), WW = P(p, x - 2, y), NNE = P(p, x + 1, y - 2), NWW = P(p, x - 2, y - 1);
                int NNW = P(p, x - 1, y - 2), NEE = P(p, x + 2, y - 1), NNEE = P(p, x + 2, y - 2), WWW = P(p, x - 3, y);
                int NNN = P(p, x, y - 3), NNWW = P(p, x - 2, y - 2);

                double pr[NPMAX]; int npred = 0;
                pr[npred++] = Wv;
                pr[npred++] = N;
                pr[npred++] = N + Wv - NW;
                { int mx = N > Wv ? N : Wv, mn = N < Wv ? N : Wv;
                  pr[npred++] = NW >= mx ? mn : NW <= mn ? mx : N + Wv - NW; }
                pr[npred++] = (Wv + NE) * 0.5;
                pr[npred++] = Wv + NE - N;
                pr[npred++] = N + NE - NNE;
                pr[npred++] = (N + Wv) * 0.5;
                pr[npred++] = Wv + (NE - NW) * 0.5;

                /* ingressi centrati sulla media locale, comuni a NLMS e OLS */
                double m = (N + Wv + NE + NW) * 0.25, din[OLS_MAX]; int nin = 0;
                din[nin++] = N - m; din[nin++] = Wv - m; din[nin++] = NW - m; din[nin++] = NE - m;
                din[nin++] = NN - m; din[nin++] = WW - m; din[nin++] = NNE - m; din[nin++] = NWW - m;
                int nsp_small = nin;
                din[nin++] = NNW - m; din[nin++] = NEE - m; din[nin++] = NNEE - m; din[nin++] = WWW - m;
                din[nin++] = NNN - m; din[nin++] = NNWW - m;
                int nsp = nin;
                int R = 0, RW = 0, RN = 0, RNW = 0;
                if (r) {
                    R = P(r, x, y); RW = P(r, x - 1, y); RN = P(r, x, y - 1); RNW = P(r, x - 1, y - 1);
                    int RNE = P(r, x + 1, y - 1), RE = P(r, x + 1, y), RS = R; (void)RS;
                    double mr = (RN + RW + RNE + RNW) * 0.25;
                    din[nin++] = R - mr; din[nin++] = RN - mr; din[nin++] = RW - mr; din[nin++] = RNE - mr;
                    din[nin++] = RE - mr; din[nin++] = RNW - mr;
                }
                if (r2) {
                    int Q = P(r2, x, y), QW = P(r2, x - 1, y), QN = P(r2, x, y - 1), QE = P(r2, x + 1, y);
                    double mq = (QW + QN) * 0.5;
                    din[nin++] = Q - mq; din[nin++] = QW - mq; din[nin++] = QN - mq; din[nin++] = QE - mq;
                }
                /* NLMS su vicinato piccolo + riferimento */
                double dl[NL_IN]; int nl = 0;
                for (int i = 0; i < nsp_small; i++) dl[nl++] = din[i];
                for (int i = nsp; i < nin && nl < NL_IN; i++) dl[nl++] = din[i];
                double nrm = 1.0;
                for (int i = 0; i < nl; i++) nrm += dl[i] * dl[i];
                int iNL = npred;
                for (int f = 0; f < 2; f++) {
                    double s = m;
                    for (int i = 0; i < nl; i++) s += p->nlw[f][i] * dl[i];
                    pr[npred++] = s;
                }
                /* OLS: tutto il vicinato (lento e veloce) + uno ridotto */
                double xo[NOLS][OLS_MAX];
                int iOLS = npred;
                memcpy(xo[0], din, sizeof(double) * nin); p->ols[0].n = nin;
                memcpy(xo[1], din, sizeof(double) * nin); p->ols[1].n = nin;
                { int k = 0; for (int i = 0; i < nsp_small; i++) xo[2][k++] = din[i];
                  for (int i = nsp; i < nin && k < 12; i++) xo[2][k++] = din[i]; p->ols[2].n = k; }
                OLS *op[NOLS] = {&p->ols[0], &p->ols[1], &p->ols[2], &p->olsp[(x & 1) | ((y & 1) << 1)]};
                memcpy(xo[3], din, sizeof(double) * nin); op[3]->n = nin;
                for (int o = 0; o < NOLS; o++) pr[npred++] = m + ols_pred(op[o], xo[o]);
                if (r) {
                    pr[npred++] = Wv + (R - RW);
                    pr[npred++] = N + (R - RN);
                    pr[npred++] = (N + Wv - NW) + (R - (RN + RW - RNW));
                    pr[npred++] = (Wv + N) * 0.5 + (R - (RW + RN) * 0.5);
                }

                /* fusione pesata sugli errori recenti */
                double sw = 0, sp = 0, smin = 1e300, pmin = 1e300, pmax = -1e300;
                for (int i = 0; i < npred; i++) {
                    double S = 2.0 * eC[(x - 1) * NPMAX + i] + 2.0 * eN[x * NPMAX + i]
                             + eN[(x - 1) * NPMAX + i] + eN[(x + 1) * NPMAX + i] + eC[(x - 2) * NPMAX + i]
#if BW
                             + eN[(x + 2) * NPMAX + i] + eN[(x - 2) * NPMAX + i] + eNN[x * NPMAX + i] + eNN[(x+1) * NPMAX + i]+ eNN[(x-1) * NPMAX + i]
#endif
                             ;
                    double wgt = 1.0 / (S * S + 0.25);
                    sw += wgt; sp += wgt * pr[i];
                    if (S < smin) smin = S;
                    if (pr[i] < pmin) pmin = pr[i];
                    if (pr[i] > pmax) pmax = pr[i];
                }
                double pblend = sp / sw;
                double x2[OLS_MAX]; int n2 = 0;
                for (int i = 0; i < npred && n2 < OLS_MAX - 1; i++) x2[n2++] = pr[i] - m;
                x2[n2++] = pblend - m;
                p->ols2.n = n2;
                double pf = m + ols_pred(&p->ols2, x2);
                if (!p->ols2init) pf = pblend;
                pf = (pf * MIXA + pblend * (4 - MIXA)) * 0.25;
                if (pf < 0) pf = 0; if (pf > maxval) pf = maxval;
                int pred = (int)(pf + 0.5);

                /* contesti */
                I64 E = 2LL * abs(rC[x - 1]) + 2LL * abs(rN[x]) + abs(rN[x - 1]) + abs(rN[x + 1]) + abs(rC[x - 2]) + abs(rNN[x]);
                int qE = clampi(qlog(E), 0, 31);
                int qE8 = qlog(E / 8);
                int qa = clampi(qlog(abs(rC[x - 1])) - qE8 + 4, 0, 7);
                int qb = clampi(qlog(abs(rN[x])) - qE8 + 4, 0, 7);
                int s1 = (N > NW) - (N < NW), s2 = (Wv > NW) - (Wv < NW), s3 = (NE > N) - (NE < N);
                int tex27 = (s1 + 1) * 9 + (s2 + 1) * 3 + (s3 + 1);
                int qsp = clampi(qlog((I64)(pmax - pmin)) - qE8 + 8, 0, 15);
                int sgW = (rC[x - 1] > 0) - (rC[x - 1] < 0), sgN = (rN[x] > 0) - (rN[x] < 0);
                int crossq = 0;
                if (r) { int rr = rR[x]; int sg = (rr > 0) - (rr < 0); crossq = (sg + 1) * 16 + clampi(qlog(abs(rr)) - qE8 + 8, 0, 15); }
                int qmin = clampi(qlog((I64)(smin * 4)), 0, 31);
                int frac = clampi((int)((pf - pred + 0.5) * 4), 0, 3); /* posizione sub-intera della predizione */

                M->mctx[0] = (q & 3) * 32 + qE;
                M->mctx[1] = qE * 64 + qa * 8 + qb;
                M->mctx[2] = tex27 * 32 + qE;
                M->mctx[3] = qsp * 32 + qE;
                M->mctx[4] = (((sgW + 1) * 3 + (sgN + 1)) * 4 + frac) * 32 + qE;
                M->mctx[5] = crossq * 32 + qE;
                M->mctx[6] = ((q & 3) * 4 + frac) * 4 + (x & 1) + 2 * (y & 1);
                M->mctx[7] = (qmin * 16 + (qE >> 1)) * 4 + (x & 1) + 2 * (y & 1);
                M->mctx[8] = (int)(((I64)pred * 32) / (maxval + 1)) * 32 + qE;
                M->mctx[9] = (tex27 * 64 + qa * 8 + qb) * 16 + (qE >> 1);
                M->pixQE = qE; M->pixQA = qa; M->pixQB = qb;

                /* codifica */
                int val;
                if (!dec) { val = P(p, x, y); code_residual(M, a, 0, val - pred); }
                else { val = clampi(pred + code_residual(M, a, 1, 0), 0, maxval); P(p, x, y) = val; }

                /* aggiornamenti */
                rC[x] = val - pred;
                for (int i = 0; i < npred; i++) { double d = val - pr[i]; eC[x * NPMAX + i] = (float)(d < 0 ? -d : d); }
                static const double mu[2] = {0.006, 0.0008};
                for (int f = 0; f < 2; f++) {
                    double g = mu[f] * (val - pr[iNL + f]) / nrm;
                    for (int i = 0; i < nl; i++) p->nlw[f][i] += g * dl[i];
                }
                (void)iOLS;
                ols_upd(&p->ols2, x2, val - m); p->ols2init = 1;
                for (int o = 0; o < NOLS; o++) ols_upd(op[o], xo[o], val - m);
            }
            for (int x = W; x < W + PX; x++) P(p, x, y) = P(p, W - 1, y);
        }
    }
}

/* ---------------- I/O PNM ---------------- */
static int pnm_tok(FILE *f) {
    int c, v = 0;
    do { c = fgetc(f); if (c == '#') while (c != '\n' && c != EOF) c = fgetc(f); } while (c == ' ' || c == '\t' || c == '\n' || c == '\r');
    while (c >= '0' && c <= '9') { v = v * 10 + c - '0'; c = fgetc(f); }
    return v;
}
static int read_pnm(const char *fn, Image *im) {
    FILE *f = fopen(fn, "rb"); if (!f) return 0;
    if (fgetc(f) != 'P') { fclose(f); return 0; }
    int t = fgetc(f);
    if (t != '5' && t != '6') { fclose(f); return 0; }
    im->ch = t == '6' ? 3 : 1;
    im->w = pnm_tok(f); im->h = pnm_tok(f); im->maxval = pnm_tok(f);
    size_t n = (size_t)im->w * im->h * im->ch;
    im->pix = malloc(sizeof(int) * n);
    int bps = im->maxval > 255 ? 2 : 1;
    for (size_t i = 0; i < n; i++) {
        int v = fgetc(f);
        if (bps == 2) v = (v << 8) | fgetc(f);
        if (v < 0) { fclose(f); return 0; }
        im->pix[i] = v;
    }
    fclose(f); return 1;
}
static int write_pnm(const char *fn, Image *im) {
    FILE *f = fopen(fn, "wb"); if (!f) return 0;
    fprintf(f, "P%c\n%d %d\n%d\n", im->ch == 3 ? '6' : '5', im->w, im->h, im->maxval);
    size_t n = (size_t)im->w * im->h * im->ch;
    for (size_t i = 0; i < n; i++) { if (im->maxval > 255) fputc(im->pix[i] >> 8, f); fputc(im->pix[i] & 255, f); }
    fclose(f); return 1;
}

/* ---------------- piani: layout ---------------- */
/* costruisce l'elenco piani. perm[k] = sorgente del piano k.
 * RGB: G, R, B (R e B usano G come riferimento).
 * Bayer: i 4 sottopiani, con i due verdi per primi. */
static int setup_planes(Image *im, Plane *pl, int perm[4]) {
    int np, pw, ph;
    if (im->mode == 1) { np = 4; pw = im->w / 2; ph = im->h / 2; }
    else { np = im->ch; pw = im->w; ph = im->h; }
    for (int k = 0; k < np; k++) {
        Plane *p = &pl[k]; memset(p, 0, sizeof(Plane));
        p->w = pw; p->h = ph; p->stride = pw + 2 * PX;
        p->v = calloc((size_t)(pw + 2 * PX) * (ph + PY), sizeof(int));
        p->ref = k == 0 ? -1 : 0; p->ref2 = k >= 2 ? 1 : -1;
        p->maxv = k == 0 ? im->maxval : 2 * im->maxval;
        ols_init(&p->ols[0], 0, 0.996, 0.001);
        ols_init(&p->ols[1], 0, 0.999, 0.001);
        ols_init(&p->ols[2], 0, 0.98, 0.001);
        ols_init(&p->ols2, 0, OL2L, 0.001);
        for (int t = 0; t < 4; t++) ols_init(&p->olsp[t], 0, 0.998, 0.001);
        for (int r = 0; r < 3; r++) {
            p->perr[r] = calloc((size_t)(pw + 2 * PAD) * NPMAX, sizeof(float));
            p->res[r] = calloc((size_t)(pw + 2 * PAD), sizeof(int));
        }
    }
    (void)perm;
    return np;
}
static void planes_free(Plane *pl, int np) {
    for (int k = 0; k < np; k++) { free(pl[k].v); for (int r = 0; r < 3; r++) { free(pl[k].perr[r]); free(pl[k].res[r]); } }
}
static void split(Image *im, Plane *pl, int np, int perm[4]) {
    for (int k = 0; k < np; k++) {
        Plane *p = &pl[k];
        for (int y = 0; y < p->h; y++) for (int x = 0; x < p->w; x++) {
            int v;
            if (im->mode == 1) { int ox = perm[k] & 1, oy = perm[k] >> 1; v = im->pix[(size_t)(2 * y + oy) * im->w + 2 * x + ox]; }
            else v = im->pix[((size_t)y * im->w + x) * im->ch + perm[k]];
            if (k > 0) v = v - P(&pl[0], x, y) + im->maxval;   /* piano differenza rispetto al riferimento */
            P(p, x, y) = v;
        }
    }
}
static void merge(Image *im, Plane *pl, int np, int perm[4]) {
    for (int k = 0; k < np; k++) {
        Plane *p = &pl[k];
        for (int y = 0; y < p->h; y++) for (int x = 0; x < p->w; x++) {
            int v = P(p, x, y);
            if (k > 0) v = v + P(&pl[0], x, y) - im->maxval;
            if (im->mode == 1) { int ox = perm[k] & 1, oy = perm[k] >> 1; im->pix[(size_t)(2 * y + oy) * im->w + 2 * x + ox] = v; }
            else im->pix[((size_t)y * im->w + x) * im->ch + perm[k]] = v;
        }
    }
}



/* ===== tiled container (LICT) ===== */
typedef struct { int x, y, w, h; } Tile;

static void detect_perm(Image *im, int perm[4]) {
    if (im->mode == 1) {
        I64 d1 = 0, d2 = 0;
        for (int y = 0; y + 1 < im->h; y += 2) for (int x = 0; x + 1 < im->w; x += 2) {
            int *r0 = im->pix + (size_t)y * im->w + x, *r1 = r0 + im->w;
            d1 += llabs((I64)r0[0] - r1[1]); d2 += llabs((I64)r0[1] - r1[0]);
        }
        if (d1 <= d2) { perm[0] = 0; perm[1] = 3; perm[2] = 1; perm[3] = 2; }
        else          { perm[0] = 1; perm[1] = 2; perm[2] = 0; perm[3] = 3; }
    } else if (im->ch == 3) { perm[0] = 1; perm[1] = 0; perm[2] = 2; perm[3] = 3; }
    else { perm[0] = 0; perm[1] = 1; perm[2] = 2; perm[3] = 3; }
}

static int make_tiles(int W, int H, int T, Tile **out) {
    int nx = (W + T - 1) / T, ny = (H + T - 1) / T, n = 0;
    Tile *t = malloc(sizeof(Tile) * (size_t)nx * ny);
    if (!t) return -1;
    for (int y = 0; y < H; y += T) for (int x = 0; x < W; x += T) {
        t[n].x = x; t[n].y = y; t[n].w = W - x < T ? W - x : T; t[n].h = H - y < T ? H - y : T; n++;
    }
    *out = t; return n;
}

/* encode one tile with a freshly reset model; returns 0 on allocation failure */
static int enc_tile(Model *M, const Image *im, Tile t, const int perm_in[4], U8 **out, size_t *len) {
    int perm[4]; memcpy(perm, perm_in, sizeof perm);
    model_reset(M);
    Image s = *im; s.w = t.w; s.h = t.h;
    s.pix = malloc(sizeof(int) * (size_t)t.w * t.h * im->ch);
    if (!s.pix) return 0;
    for (int y = 0; y < t.h; y++)
        memcpy(s.pix + (size_t)y * t.w * im->ch, im->pix + ((size_t)(t.y + y) * im->w + t.x) * im->ch, sizeof(int) * t.w * im->ch);
    Plane pl[4]; AC a; memset(&a, 0, sizeof a);
    int np = setup_planes(&s, pl, perm); split(&s, pl, np, perm);
    a.x1 = 0; a.x2 = 0xffffffff; process(M, pl, np, &a, 0); ac_flush(&a);
    planes_free(pl, np); free(s.pix);
    *out = a.buf; *len = a.pos;
    return a.buf != NULL;
}

/* decode one tile into the shared output buffer (tiles never overlap) */
static int dec_tile(Model *M, const Image *meta, Tile t, const int perm_in[4], const U8 *in, size_t len, U16 *dst) {
    int perm[4]; memcpy(perm, perm_in, sizeof perm);
    model_reset(M);
    Image s = *meta; s.w = t.w; s.h = t.h;
    s.pix = calloc((size_t)t.w * t.h * meta->ch, sizeof(int));
    AC a; memset(&a, 0, sizeof a);
    a.buf = malloc(len + 8);
    if (!s.pix || !a.buf) { free(s.pix); free(a.buf); return 0; }
    memcpy(a.buf, in, len); a.len = len; a.pos = 0;
    Plane pl[4];
    int np = setup_planes(&s, pl, perm); ac_init_dec(&a); process(M, pl, np, &a, 1); merge(&s, pl, np, perm);
    for (int y = 0; y < t.h; y++) for (int x = 0; x < t.w * meta->ch; x++)
        dst[((size_t)(t.y + y) * meta->w) * meta->ch + (size_t)t.x * meta->ch + x] = (U16)s.pix[(size_t)y * t.w * meta->ch + x];
    planes_free(pl, np); free(s.pix); free(a.buf);
    return 1;
}

/* ===== portable threads ===== */
#ifdef _WIN32
typedef HANDLE thr_t;
typedef CRITICAL_SECTION lock_t;
#define THR_FN unsigned __stdcall
static void lock_init(lock_t *l) { InitializeCriticalSection(l); }
static void lock_on(lock_t *l) { EnterCriticalSection(l); }
static void lock_off(lock_t *l) { LeaveCriticalSection(l); }
static void lock_done(lock_t *l) { DeleteCriticalSection(l); }
static int thr_start(thr_t *t, unsigned (__stdcall *fn)(void *), void *arg) { *t = (HANDLE)_beginthreadex(NULL, 0, fn, arg, 0, NULL); return *t != 0; }
static void thr_join(thr_t t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
static int ncores(void) { SYSTEM_INFO si; GetSystemInfo(&si); return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1; }
#else
typedef pthread_t thr_t;
typedef pthread_mutex_t lock_t;
#define THR_FN void *
static void lock_init(lock_t *l) { pthread_mutex_init(l, NULL); }
static void lock_on(lock_t *l) { pthread_mutex_lock(l); }
static void lock_off(lock_t *l) { pthread_mutex_unlock(l); }
static void lock_done(lock_t *l) { pthread_mutex_destroy(l); }
static int thr_start(thr_t *t, void *(*fn)(void *), void *arg) { return pthread_create(t, NULL, fn, arg) == 0; }
static void thr_join(thr_t t) { pthread_join(t, NULL); }
static int ncores(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? (int)n : 1; }
#endif

typedef struct {
    int dec, n, next, fail;
    lock_t lock;
    const Image *im; const Tile *t; const int *perm;
    U8 **out; size_t *len;                  /* encode: one buffer per tile */
    const U8 *in; const size_t *off;        /* decode: input stream and tile offsets */
    U16 *dst;                               /* decode: shared output */
} Job;

static THR_FN worker(void *arg) {
    Job *j = arg;
    Model *M = malloc(sizeof(Model));
    if (!M || !model_alloc(M)) { free(M); lock_on(&j->lock); j->fail = 1; lock_off(&j->lock); return 0; }
    for (;;) {
        lock_on(&j->lock); int i = j->fail ? j->n : j->next++; lock_off(&j->lock);
        if (i >= j->n) break;
        int ok = j->dec ? dec_tile(M, j->im, j->t[i], j->perm, j->in + j->off[i], j->len[i], j->dst)
                        : enc_tile(M, j->im, j->t[i], j->perm, &j->out[i], &j->len[i]);
        if (!ok) { lock_on(&j->lock); j->fail = 1; lock_off(&j->lock); }
    }
    model_free(M); free(M);
    return 0;
}

/* runs all tiles on 'jobs' threads; the output never depends on the number of threads */
static int run_jobs(Job *j, int jobs) {
    if (jobs > j->n) jobs = j->n;
    if (jobs < 1) jobs = 1;
    thr_t *th = malloc(sizeof(thr_t) * jobs);
    if (!th) return 1;
    lock_init(&j->lock); j->next = 0; j->fail = 0;
    int started = 0;
    for (; started < jobs; started++) if (!thr_start(&th[started], worker, j)) break;
    if (started == 0) j->fail = 1;
    for (int k = 0; k < started; k++) thr_join(th[k]);
    lock_done(&j->lock); free(th);
    return j->fail;
}

/* ===== file I/O (64-bit safe, no ftell) ===== */
static U8 *read_all(const char *fn, size_t *len) {
    FILE *f = fopen(fn, "rb"); if (!f) return NULL;
    size_t cap = 1 << 20, n = 0; U8 *b = malloc(cap);
    while (b) {
        if (n == cap) { U8 *nb = realloc(b, cap * 2); if (!nb) { free(b); b = NULL; break; } b = nb; cap *= 2; }
        size_t r = fread(b + n, 1, cap - n, f); n += r;
        if (r == 0) break;
    }
    if (b && ferror(f)) { free(b); b = NULL; }
    fclose(f); *len = n; return b;
}
static void w32(FILE *f, U32 v) { for (int i = 3; i >= 0; i--) fputc((v >> (8 * i)) & 255, f); }
static U32 r32(const U8 *p) { return ((U32)p[0] << 24) | ((U32)p[1] << 16) | ((U32)p[2] << 8) | p[3]; }

int main(int argc, char **argv) {
    int bayer = 0, T = 512, jobs = ncores(), ai = 2;
    if (argc == 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "v"))) {
        printf("licmt %s (bitstream LICT %d)\n", LICMT_VERSION, LICT_BITSTREAM);
        return 0;
    }
    if (argc < 2) goto usage;
    while (ai < argc && argv[ai][0] == '-') {
        if (!strcmp(argv[ai], "-b")) bayer = 1;
        else if (!strcmp(argv[ai], "-t") && ai + 1 < argc) T = atoi(argv[++ai]);
        else if (!strcmp(argv[ai], "-j") && ai + 1 < argc) jobs = atoi(argv[++ai]);
        else goto usage;
        ai++;
    }
    if (argc - ai != 2 || (argv[1][0] != 'c' && argv[1][0] != 'd') || argv[1][1] || T < 16 || (T & 1) || jobs < 1) goto usage;
    tables_init();

    if (argv[1][0] == 'c') {
        Image im; int perm[4];
        if (!read_pnm(argv[ai], &im)) { fprintf(stderr, "error reading PNM input\n"); return 1; }
        im.mode = 0;
        if (bayer) {
            if (im.ch != 1 || (im.w & 1) || (im.h & 1)) { fprintf(stderr, "Bayer mode needs a PGM with even width and height\n"); return 1; }
            im.mode = 1;
        }
        detect_perm(&im, perm);
        Tile *t; int n = make_tiles(im.w, im.h, T, &t);
        if (n < 1) { fprintf(stderr, "out of memory\n"); return 1; }
        Job j; memset(&j, 0, sizeof j);
        j.dec = 0; j.n = n; j.im = &im; j.t = t; j.perm = perm;
        j.out = calloc(n, sizeof(U8 *)); j.len = calloc(n, sizeof(size_t));
        if (!j.out || !j.len) { fprintf(stderr, "out of memory\n"); return 1; }
        if (run_jobs(&j, jobs)) { fprintf(stderr, "error while compressing (out of memory?)\n"); return 1; }
        FILE *f = fopen(argv[ai + 1], "wb"); if (!f) { fprintf(stderr, "cannot write %s\n", argv[ai + 1]); return 1; }
        fwrite("LICT", 1, 4, f); fputc(LICT_BITSTREAM, f);
        w32(f, im.w); w32(f, im.h); fputc(im.ch, f); fputc(im.mode, f); w32(f, im.maxval);
        for (int k = 0; k < 4; k++) fputc(perm[k], f);
        w32(f, T); w32(f, n);
        unsigned long long fsz = 31 + 4ull * n;
        for (int i = 0; i < n; i++) { w32(f, (U32)j.len[i]); fsz += j.len[i]; }
        for (int i = 0; i < n; i++) fwrite(j.out[i], 1, j.len[i], f);
        if (fclose(f) != 0) { fprintf(stderr, "error writing %s\n", argv[ai + 1]); return 1; }
        unsigned long long raw = (unsigned long long)im.w * im.h * im.ch * (im.maxval > 255 ? 2 : 1);
        int used = jobs < n ? jobs : n;
        fprintf(stderr, "%llu -> %llu bytes (%.3f bpp/channel, %d tiles, %d threads)\n", raw, fsz,
                8.0 * (double)fsz / ((double)im.w * im.h * im.ch), n, used);
        for (int i = 0; i < n; i++) free(j.out[i]);
        free(j.out); free(j.len); free(t); free(im.pix);
    } else {
        size_t L; U8 *b = read_all(argv[ai], &L);
        if (!b) { fprintf(stderr, "cannot read %s\n", argv[ai]); return 1; }
        if (L < 31 || memcmp(b, "LICT", 4)) { fprintf(stderr, "not a LICT file\n"); return 1; }
        if (b[4] != LICT_BITSTREAM) { fprintf(stderr, "unsupported LICT bitstream version %d (this licmt reads %d)\n", b[4], LICT_BITSTREAM); return 1; }
        Image im; int perm[4];
        im.w = r32(b + 5); im.h = r32(b + 9); im.ch = b[13]; im.mode = b[14]; im.maxval = r32(b + 15);
        for (int k = 0; k < 4; k++) perm[k] = b[19 + k];
        int Tf = r32(b + 23), n = r32(b + 27);
        Tile *t;
        if (Tf < 16 || make_tiles(im.w, im.h, Tf, &t) != n) { fprintf(stderr, "inconsistent header\n"); return 1; }
        if (L < 31 + 4ull * n) { fprintf(stderr, "truncated or corrupted file\n"); return 1; }
        size_t *off = malloc(sizeof(size_t) * n), *len = malloc(sizeof(size_t) * n), p = 31 + 4 * (size_t)n;
        for (int i = 0; i < n; i++) { len[i] = r32(b + 31 + 4 * (size_t)i); off[i] = p; p += len[i]; }
        if (p != L) { fprintf(stderr, "truncated or corrupted file\n"); return 1; }
        U16 *dst = malloc(sizeof(U16) * (size_t)im.w * im.h * im.ch);
        if (!dst) { fprintf(stderr, "out of memory\n"); return 1; }
        Job j; memset(&j, 0, sizeof j);
        j.dec = 1; j.n = n; j.im = &im; j.t = t; j.perm = perm; j.in = b; j.off = off; j.len = len; j.dst = dst;
        if (run_jobs(&j, jobs)) { fprintf(stderr, "error while decompressing (out of memory?)\n"); return 1; }
        im.pix = malloc(sizeof(int) * (size_t)im.w * im.h * im.ch);
        if (!im.pix) { fprintf(stderr, "out of memory\n"); return 1; }
        for (size_t i = 0; i < (size_t)im.w * im.h * im.ch; i++) im.pix[i] = dst[i];
        if (!write_pnm(argv[ai + 1], &im)) { fprintf(stderr, "error writing %s\n", argv[ai + 1]); return 1; }
        free(im.pix); free(dst); free(off); free(len); free(t); free(b);
    }
    return 0;
usage:
    fprintf(stderr, "licmt %s (bitstream LICT %d)\n"
                    "usage: licmt c [-b] [-t tile_side] [-j threads] in.pgm|ppm out.lict\n"
                    "       licmt d [-j threads] in.lict out.pgm|ppm\n", LICMT_VERSION, LICT_BITSTREAM);
    return 1;
}
