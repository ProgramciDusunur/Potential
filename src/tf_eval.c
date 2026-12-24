#ifdef USE_TRANSFORMER

#include "tf_eval.h"
#include "board_constants.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX512F__) || defined(__AVX2__)
#include <immintrin.h>
#endif

#ifndef TF_EVALFILE
#define TF_EVALFILE "C:/Users/erena/Desktop/tf_checkpoints/transformer_step100000.bin"
#endif

#define TF_MAGIC_TRN1  0x54524E31U
#define TF_MAGIC_TRN2  0x54524E32U
#define TF_MAGIC_TRN3  0x54524E33U
#define TF_REL_BUCKETS 225
#define TF_VALUE_HID   128
#define TF_SEQ_LEN    64
#define TF_IN_CH      16
#define TF_SCALE      400.0f

// 64-byte hizali bellek (AVX-512 cache-line dostu)
static void *tf_alloc64(size_t bytes) {
    size_t aligned = (bytes + 63U) & ~((size_t)63U);
#if defined(_WIN32)
    return _aligned_malloc(aligned, 64);
#else
    void *p = NULL;
    if (posix_memalign(&p, 64, aligned) != 0) return NULL;
    return p;
#endif
}

static void tf_free64(void *p) {
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}

// Per-output-row symmetric INT8 quantized weight matrix (in_dim multiple of 64)
typedef struct {
    int8_t  *wq;       // [out_dim, in_dim]
    float   *w_scale;  // [out_dim]
    int32_t *w_sum;    // [out_dim] = sum_i wq[o, i] (uint8 +128 offset duzeltmesi)
    const float *bias; // [out_dim] veya NULL
    uint32_t in_dim;
    uint32_t out_dim;
} QLinear;

typedef struct {
    float *norm1_w;
    float *qkv_w;
    float *proj_w;
    float *norm2_w;
    float *fc1_w;
    float *fc1_b;
    float *fc2_w;
    float *fc2_b;

    // TRN2 smolgen
    float *s_comp_w;  // [SMOL_COMP, D]
    float *s_fc1_w;   // [SMOL_HID, 64*SMOL_COMP]
    float *s_fc1_b;   // [SMOL_HID]
    float *s_norm_w;  // [SMOL_HID]
    float *s_fc2_w;   // [H*SMOL_GEN, SMOL_HID]
    float *s_fc2_b;   // [H*SMOL_GEN]

    // TRN3 2D relative position bias
    float *rel_bias;  // [H, 225]
    float *rel_mat;   // [H, 64*64] pre-expanded

    QLinear q_qkv;
    QLinear q_proj;
    QLinear q_fc1;
    QLinear q_fc2;
} TFBlockWeights;

typedef struct {
    uint32_t has_smolgen;
    uint32_t has_relpos;
    uint32_t d_model;
    uint32_t n_layers;
    uint32_t n_heads;
    uint32_t ffn_dim;
    uint32_t value_ch;
    uint32_t d_head;
    uint32_t smol_comp;
    uint32_t smol_hid;
    uint32_t smol_gen;

    float *raw;
    float *pos_emb;
    float *smol_out_w; // [SMOL_GEN, 4096] (shared, TRN2)
    float *embed_w;
    float *embed_b;
    TFBlockWeights *blocks;
    float *norm_w;
    float *v_proj_w;
    float *v_proj_b;
    float *v_fc1_w;
    float *v_fc1_b;
    float *v_fc2_w;
    float *v_fc2_b;

    QLinear q_vproj;
    QLinear q_vfc1;
    int initialized;
} TFNet;

static TFNet g_tf = {0};

typedef struct {
    float   *x;
    float   *h;
    float   *qkv;
    float   *att;
    float   *ff_all;
    float   *tmp_all;
    float   *flat;
    float   *vh;
    uint8_t *xq;
    float   *x_scale;
    // TRN2 smolgen scratch
    float   *s_comp;
    float   *s_hid;
    float   *s_gen;
    float   *s_bias;   // [H, 64*64]
    int ready;
} TFScratch;

static _Thread_local TFScratch t_scratch = {0};

static float *tf_take(float **cursor, size_t n) {
    float *p = *cursor;
    *cursor += n;
    return p;
}

static void tf_qlinear_init(QLinear *ql, const float *w, const float *b,
                            uint32_t in_dim, uint32_t out_dim) {
    ql->in_dim  = in_dim;
    ql->out_dim = out_dim;
    ql->bias    = b;
    ql->wq      = (int8_t *)tf_alloc64((size_t)out_dim * in_dim);
    ql->w_scale = (float *)tf_alloc64((size_t)out_dim * sizeof(float));
    ql->w_sum   = (int32_t *)tf_alloc64((size_t)out_dim * sizeof(int32_t));

    for (uint32_t o = 0; o < out_dim; o++) {
        const float *row = w + (size_t)o * in_dim;
        float max_abs = 0.0f;
        for (uint32_t i = 0; i < in_dim; i++) {
            float a = fabsf(row[i]);
            if (a > max_abs) max_abs = a;
        }
        float scale = (max_abs > 1e-12f) ? (max_abs / 127.0f) : 1.0f;
        float inv   = 1.0f / scale;
        ql->w_scale[o] = scale;

        int8_t *qrow = ql->wq + (size_t)o * in_dim;
        int32_t sum = 0;
        for (uint32_t i = 0; i < in_dim; i++) {
            int q = (int)lroundf(row[i] * inv);
            if (q > 127) q = 127;
            if (q < -127) q = -127;
            qrow[i] = (int8_t)q;
            sum += q;
        }
        ql->w_sum[o] = sum;
    }
}

static void tf_qlinear_free(QLinear *ql) {
    tf_free64(ql->wq);
    tf_free64(ql->w_scale);
    tf_free64(ql->w_sum);
    memset(ql, 0, sizeof(*ql));
}

static void tf_ensure_scratch(void) {
    if (t_scratch.ready) return;
    uint32_t D = g_tf.d_model;
    uint32_t F = g_tf.ffn_dim;
    uint32_t V = g_tf.value_ch;
    uint32_t max_in = D;
    if (F > max_in) max_in = F;
    if (TF_SEQ_LEN * V > max_in) max_in = TF_SEQ_LEN * V;

    t_scratch.x       = (float *)tf_alloc64((size_t)TF_SEQ_LEN * D * sizeof(float));
    t_scratch.h       = (float *)tf_alloc64((size_t)TF_SEQ_LEN * D * sizeof(float));
    t_scratch.qkv     = (float *)tf_alloc64((size_t)TF_SEQ_LEN * 3 * D * sizeof(float));
    t_scratch.att     = (float *)tf_alloc64((size_t)TF_SEQ_LEN * D * sizeof(float));
    t_scratch.ff_all  = (float *)tf_alloc64((size_t)TF_SEQ_LEN * F * sizeof(float));
    t_scratch.tmp_all = (float *)tf_alloc64((size_t)TF_SEQ_LEN * D * sizeof(float));
    t_scratch.flat    = (float *)tf_alloc64((size_t)TF_SEQ_LEN * V * sizeof(float));
    t_scratch.vh      = (float *)tf_alloc64((size_t)TF_VALUE_HID * sizeof(float));
    t_scratch.xq      = (uint8_t *)tf_alloc64((size_t)TF_SEQ_LEN * max_in);
    t_scratch.x_scale = (float *)tf_alloc64((size_t)TF_SEQ_LEN * sizeof(float));
    if (g_tf.has_smolgen) {
        t_scratch.s_comp = (float *)tf_alloc64((size_t)TF_SEQ_LEN * g_tf.smol_comp * sizeof(float));
        t_scratch.s_hid  = (float *)tf_alloc64((size_t)g_tf.smol_hid * sizeof(float));
        t_scratch.s_gen  = (float *)tf_alloc64((size_t)g_tf.n_heads * g_tf.smol_gen * sizeof(float));
        t_scratch.s_bias = (float *)tf_alloc64((size_t)g_tf.n_heads * TF_SEQ_LEN * TF_SEQ_LEN * sizeof(float));
    }
    t_scratch.ready = 1;
}

int tf_init(const char *path) {
    if (g_tf.initialized) return 1;
    const char *p = (path && path[0]) ? path : TF_EVALFILE;

    FILE *f = fopen(p, "rb");
    if (!f) {
        fprintf(stderr, "info string [TF] dosya acilamadi: %s\n", p);
        return 0;
    }

    uint32_t magic = 0;
    if (fread(&magic, sizeof(uint32_t), 1, f) != 1 ||
        (magic != TF_MAGIC_TRN1 && magic != TF_MAGIC_TRN2 && magic != TF_MAGIC_TRN3)) {
        fprintf(stderr, "info string [TF] gecersiz magic/header: %s\n", p);
        fclose(f);
        return 0;
    }

    if (magic == TF_MAGIC_TRN1 || magic == TF_MAGIC_TRN3) {
        uint32_t hdr[5];
        if (fread(hdr, sizeof(uint32_t), 5, f) != 5) { fclose(f); return 0; }
        g_tf.has_smolgen = 0;
        g_tf.has_relpos  = (magic == TF_MAGIC_TRN3);
        g_tf.d_model  = hdr[0];
        g_tf.n_layers = hdr[1];
        g_tf.n_heads  = hdr[2];
        g_tf.ffn_dim  = hdr[3];
        g_tf.value_ch = hdr[4];
    } else {
        uint32_t hdr[8];
        if (fread(hdr, sizeof(uint32_t), 8, f) != 8) { fclose(f); return 0; }
        g_tf.has_smolgen = 1;
        g_tf.has_relpos  = 0;
        g_tf.d_model   = hdr[0];
        g_tf.n_layers  = hdr[1];
        g_tf.n_heads   = hdr[2];
        g_tf.ffn_dim   = hdr[3];
        g_tf.value_ch  = hdr[4];
        g_tf.smol_comp = hdr[5];
        g_tf.smol_hid  = hdr[6];
        g_tf.smol_gen  = hdr[7];
    }
    g_tf.d_head = g_tf.d_model / g_tf.n_heads;

    long pos = ftell(f);
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    fseek(f, pos, SEEK_SET);

    size_t n_bytes  = (size_t)(end - pos);
    size_t n_floats = n_bytes / sizeof(float);
    g_tf.raw = (float *)tf_alloc64(n_bytes);
    if (!g_tf.raw || fread(g_tf.raw, 1, n_bytes, f) != n_bytes) {
        fprintf(stderr, "info string [TF] agirliklar okunamadi: %s\n", p);
        fclose(f);
        tf_free64(g_tf.raw);
        g_tf.raw = NULL;
        return 0;
    }
    fclose(f);

    uint32_t D = g_tf.d_model;
    uint32_t F = g_tf.ffn_dim;
    uint32_t V = g_tf.value_ch;
    float *c = g_tf.raw;

    g_tf.pos_emb = tf_take(&c, (size_t)TF_SEQ_LEN * D);
    if (g_tf.has_smolgen) {
        g_tf.smol_out_w = tf_take(&c, (size_t)g_tf.smol_gen * TF_SEQ_LEN * TF_SEQ_LEN);
    }
    g_tf.embed_w = tf_take(&c, (size_t)D * TF_IN_CH);
    g_tf.embed_b = tf_take(&c, D);

    g_tf.blocks = (TFBlockWeights *)calloc(g_tf.n_layers, sizeof(TFBlockWeights));
    for (uint32_t l = 0; l < g_tf.n_layers; l++) {
        TFBlockWeights *b = &g_tf.blocks[l];
        if (g_tf.has_relpos) {
            uint32_t H = g_tf.n_heads;
            b->rel_bias = tf_take(&c, (size_t)H * TF_REL_BUCKETS);
            b->rel_mat  = (float *)tf_alloc64((size_t)H * TF_SEQ_LEN * TF_SEQ_LEN * sizeof(float));
            for (uint32_t head = 0; head < H; head++) {
                for (uint32_t i = 0; i < TF_SEQ_LEN; i++) {
                    int ri = (int)(i >> 3), fi = (int)(i & 7);
                    for (uint32_t j = 0; j < TF_SEQ_LEN; j++) {
                        int rj = (int)(j >> 3), fj = (int)(j & 7);
                        int bucket = (ri - rj + 7) * 15 + (fi - fj + 7);
                        b->rel_mat[(size_t)head * 4096 + (size_t)i * 64 + j] =
                            b->rel_bias[(size_t)head * TF_REL_BUCKETS + (uint32_t)bucket];
                    }
                }
            }
        }
        b->norm1_w = tf_take(&c, D);
        b->qkv_w   = tf_take(&c, (size_t)3 * D * D);
        b->proj_w  = tf_take(&c, (size_t)D * D);
        if (g_tf.has_smolgen) {
            uint32_t SC = g_tf.smol_comp;
            uint32_t SH = g_tf.smol_hid;
            uint32_t SG = g_tf.smol_gen;
            uint32_t H  = g_tf.n_heads;
            b->s_comp_w = tf_take(&c, (size_t)SC * D);
            b->s_fc1_w  = tf_take(&c, (size_t)SH * TF_SEQ_LEN * SC);
            b->s_fc1_b  = tf_take(&c, SH);
            b->s_norm_w = tf_take(&c, SH);
            b->s_fc2_w  = tf_take(&c, (size_t)H * SG * SH);
            b->s_fc2_b  = tf_take(&c, (size_t)H * SG);
        }
        b->norm2_w = tf_take(&c, D);
        b->fc1_w   = tf_take(&c, (size_t)F * D);
        b->fc1_b   = tf_take(&c, F);
        b->fc2_w   = tf_take(&c, (size_t)D * F);
        b->fc2_b   = tf_take(&c, D);

        tf_qlinear_init(&b->q_qkv,  b->qkv_w,  NULL,     D, 3 * D);
        tf_qlinear_init(&b->q_proj, b->proj_w, NULL,     D, D);
        tf_qlinear_init(&b->q_fc1,  b->fc1_w,  b->fc1_b, D, F);
        tf_qlinear_init(&b->q_fc2,  b->fc2_w,  b->fc2_b, F, D);
    }

    g_tf.norm_w   = tf_take(&c, D);
    g_tf.v_proj_w = tf_take(&c, (size_t)V * D);
    g_tf.v_proj_b = tf_take(&c, V);
    g_tf.v_fc1_w  = tf_take(&c, (size_t)TF_VALUE_HID * TF_SEQ_LEN * V);
    g_tf.v_fc1_b  = tf_take(&c, TF_VALUE_HID);
    g_tf.v_fc2_w  = tf_take(&c, TF_VALUE_HID);
    g_tf.v_fc2_b  = tf_take(&c, 1);

    tf_qlinear_init(&g_tf.q_vproj, g_tf.v_proj_w, g_tf.v_proj_b, D, V);
    tf_qlinear_init(&g_tf.q_vfc1,  g_tf.v_fc1_w,  g_tf.v_fc1_b,  TF_SEQ_LEN * V, TF_VALUE_HID);

    size_t used = (size_t)(c - g_tf.raw);
    if (used != n_floats) {
        fprintf(stderr, "info string [TF] boyut uyusmazligi: %zu vs %zu\n", used, n_floats);
        tf_free();
        return 0;
    }

    g_tf.initialized = 1;
#if defined(__AVX512VNNI__)
    const char *isa = "INT8-16x-AVX512VNNI";
#elif defined(__AVX2__)
    const char *isa = "INT8-AVX2";
#else
    const char *isa = "INT8-SCALAR";
#endif
    const char *arch_tag = g_tf.has_smolgen ? "+SMOLGEN" : (g_tf.has_relpos ? "+RELPOS" : "");
    printf("info string [TF] yuklendi (%s%s): %s (D=%u L=%u H=%u FFN=%u VCH=%u)\n",
           isa, arch_tag, p, D, g_tf.n_layers, g_tf.n_heads, F, V);
    fflush(stdout);
    return 1;
}

void tf_free(void) {
    if (g_tf.blocks) {
        for (uint32_t l = 0; l < g_tf.n_layers; l++) {
            tf_qlinear_free(&g_tf.blocks[l].q_qkv);
            tf_qlinear_free(&g_tf.blocks[l].q_proj);
            tf_qlinear_free(&g_tf.blocks[l].q_fc1);
            tf_qlinear_free(&g_tf.blocks[l].q_fc2);
            if (g_tf.blocks[l].rel_mat) tf_free64(g_tf.blocks[l].rel_mat);
        }
        free(g_tf.blocks);
    }
    tf_qlinear_free(&g_tf.q_vproj);
    tf_qlinear_free(&g_tf.q_vfc1);
    tf_free64(g_tf.raw);
    memset(&g_tf, 0, sizeof(g_tf));
}

// ---------- VEKTORIZE AKTIVASYON, NORM & QUANT ----------

static inline float tf_gelu_scalar(float x) {
    float c = 0.7978845608f * (x + 0.044715f * x * x * x);
    if (c > 3.0f) return x;
    if (c < -3.0f) return 0.0f;
    float c2 = c * c;
    return 0.5f * x * (1.0f + c * (27.0f + c2) / (27.0f + 9.0f * c2));
}

static void tf_gelu_inplace(float *data, uint32_t n) {
    uint32_t i = 0;
#if defined(__AVX512F__)
    const __m512 vk1   = _mm512_set1_ps(0.7978845608f);
    const __m512 vk2   = _mm512_set1_ps(0.044715f);
    const __m512 vc27  = _mm512_set1_ps(27.0f);
    const __m512 vc9   = _mm512_set1_ps(9.0f);
    const __m512 vhalf = _mm512_set1_ps(0.5f);
    const __m512 vone  = _mm512_set1_ps(1.0f);
    const __m512 vmax  = _mm512_set1_ps(3.0f);
    const __m512 vmin  = _mm512_set1_ps(-3.0f);

    for (; i + 16 <= n; i += 16) {
        __m512 x  = _mm512_loadu_ps(data + i);
        __m512 x2 = _mm512_mul_ps(x, x);
        __m512 c  = _mm512_mul_ps(vk1, _mm512_fmadd_ps(vk2, _mm512_mul_ps(x2, x), x));
        c = _mm512_max_ps(vmin, _mm512_min_ps(vmax, c));
        __m512 c2 = _mm512_mul_ps(c, c);
        __m512 num = _mm512_mul_ps(c, _mm512_add_ps(vc27, c2));
        __m512 den = _mm512_fmadd_ps(vc9, c2, vc27);
        __m512 th  = _mm512_div_ps(num, den);
        __m512 out = _mm512_mul_ps(_mm512_mul_ps(vhalf, x), _mm512_add_ps(vone, th));
        _mm512_storeu_ps(data + i, out);
    }
#endif
    for (; i < n; i++) data[i] = tf_gelu_scalar(data[i]);
}

static void tf_rmsnorm(const float *restrict x, const float *restrict w,
                       float *restrict out, uint32_t D) {
    uint32_t i = 0;
#if defined(__AVX512F__)
    __m512 vss = _mm512_setzero_ps();
    for (; i + 16 <= D; i += 16) {
        __m512 vx = _mm512_loadu_ps(x + i);
        vss = _mm512_fmadd_ps(vx, vx, vss);
    }
    float ss = _mm512_reduce_add_ps(vss);
    for (; i < D; i++) ss += x[i] * x[i];
    float inv = 1.0f / sqrtf(ss / (float)D + FLT_EPSILON);
    __m512 vinv = _mm512_set1_ps(inv);
    i = 0;
    for (; i + 16 <= D; i += 16) {
        __m512 vx = _mm512_loadu_ps(x + i);
        __m512 vw = _mm512_loadu_ps(w + i);
        _mm512_storeu_ps(out + i, _mm512_mul_ps(_mm512_mul_ps(vx, vinv), vw));
    }
    for (; i < D; i++) out[i] = x[i] * inv * w[i];
#else
    float ss = 0.0f;
    for (i = 0; i < D; i++) ss += x[i] * x[i];
    float inv = 1.0f / sqrtf(ss / (float)D + FLT_EPSILON);
    for (i = 0; i < D; i++) out[i] = x[i] * inv * w[i];
#endif
}

static void tf_quantize_tokens(const float *restrict x, uint8_t *restrict xq,
                               float *restrict x_scale, uint32_t n_tok, uint32_t in_dim) {
    for (uint32_t t = 0; t < n_tok; t++) {
        const float *row = x + (size_t)t * in_dim;
        uint8_t *qrow = xq + (size_t)t * in_dim;
#if defined(__AVX512F__)
        __m512 vmax = _mm512_setzero_ps();
        uint32_t i = 0;
        for (; i + 16 <= in_dim; i += 16) {
            __m512 vx = _mm512_abs_ps(_mm512_loadu_ps(row + i));
            vmax = _mm512_max_ps(vmax, vx);
        }
        float max_abs = _mm512_reduce_max_ps(vmax);
        for (; i < in_dim; i++) {
            float a = fabsf(row[i]);
            if (a > max_abs) max_abs = a;
        }
        float scale = (max_abs > 1e-12f) ? (max_abs / 127.0f) : 1.0f;
        float inv   = 1.0f / scale;
        x_scale[t] = scale;

        __m512  vinv = _mm512_set1_ps(inv);
        __m512i v128 = _mm512_set1_epi32(128);
        __m512i v0   = _mm512_setzero_si512();
        __m512i v255 = _mm512_set1_epi32(255);
        i = 0;
        for (; i + 16 <= in_dim; i += 16) {
            __m512  vf = _mm512_mul_ps(_mm512_loadu_ps(row + i), vinv);
            __m512i vi = _mm512_add_epi32(_mm512_cvtps_epi32(vf), v128);
            vi = _mm512_max_epi32(v0, _mm512_min_epi32(v255, vi));
            _mm_storeu_si128((__m128i *)(qrow + i), _mm512_cvtusepi32_epi8(vi));
        }
        for (; i < in_dim; i++) {
            int q = (int)lroundf(row[i] * inv) + 128;
            if (q < 0) q = 0;
            if (q > 255) q = 255;
            qrow[i] = (uint8_t)q;
        }
#else
        float max_abs = 0.0f;
        for (uint32_t i = 0; i < in_dim; i++) {
            float a = fabsf(row[i]);
            if (a > max_abs) max_abs = a;
        }
        float scale = (max_abs > 1e-12f) ? (max_abs / 127.0f) : 1.0f;
        float inv   = 1.0f / scale;
        x_scale[t] = scale;
        for (uint32_t i = 0; i < in_dim; i++) {
            int q = (int)lroundf(row[i] * inv) + 128;
            if (q < 0) q = 0;
            if (q > 255) q = 255;
            qrow[i] = (uint8_t)q;
        }
#endif
    }
}

static inline int32_t tf_dot_u8_i8(const uint8_t *a, const int8_t *b, uint32_t len) {
#if defined(__AVX512VNNI__)
    __m512i acc = _mm512_setzero_si512();
    uint32_t i = 0;
    for (; i + 64 <= len; i += 64) {
        acc = _mm512_dpbusd_epi32(acc,
                                  _mm512_loadu_si512((const __m512i *)(a + i)),
                                  _mm512_load_si512((const __m512i *)(b + i)));
    }
    int32_t sum = _mm512_reduce_add_epi32(acc);
    for (; i < len; i++) sum += (int32_t)a[i] * (int32_t)b[i];
    return sum;
#elif defined(__AVX2__)
    __m256i acc = _mm256_setzero_si256();
    const __m256i low_mask = _mm256_set1_epi8(0x7f);
    const __m256i ones = _mm256_set1_epi16(1);
    uint32_t i = 0;
    for (; i + 32 <= len; i += 32) {
        __m256i va = _mm256_loadu_si256((const __m256i *)(a + i));
        __m256i vb = _mm256_loadu_si256((const __m256i *)(b + i));
        __m256i a_lo = _mm256_and_si256(va, low_mask);
        __m256i a_hi = _mm256_sub_epi8(va, a_lo);
        __m256i s_lo = _mm256_madd_epi16(_mm256_maddubs_epi16(a_lo, vb), ones);
        __m256i s_hi = _mm256_madd_epi16(_mm256_maddubs_epi16(a_hi, vb), ones);
        acc = _mm256_add_epi32(acc, _mm256_add_epi32(s_lo, s_hi));
    }
    __m128i hi = _mm256_extracti128_si256(acc, 1);
    __m128i lo = _mm256_castsi256_si128(acc);
    __m128i s  = _mm_add_epi32(lo, hi);
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
    int32_t sum = _mm_cvtsi128_si32(s);
    for (; i < len; i++) sum += (int32_t)a[i] * (int32_t)b[i];
    return sum;
#else
    int32_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum += (int32_t)a[i] * (int32_t)b[i];
    return sum;
#endif
}

// 16 token ayni anda: 32 ZMM register'in 16'si akkumulator, agirlik L2'den sadece 4 kez okunur!
static void tf_qlinear_batch(const QLinear *ql, const float *x, float *out,
                             uint32_t n_tok, uint8_t *xq, float *x_scale) {
    uint32_t in_dim  = ql->in_dim;
    uint32_t out_dim = ql->out_dim;
    tf_quantize_tokens(x, xq, x_scale, n_tok, in_dim);

    uint32_t t = 0;
#if defined(__AVX512VNNI__)
    for (; t + 16 <= n_tok; t += 16) {
        const uint8_t *ab = xq + (size_t)t * in_dim;
        const float   *xs = x_scale + t;
        float         *ob = out + (size_t)t * out_dim;

        for (uint32_t o = 0; o < out_dim; o++) {
            const int8_t *wrow = ql->wq + (size_t)o * in_dim;
            __m512i a0  = _mm512_setzero_si512(), a1  = _mm512_setzero_si512();
            __m512i a2  = _mm512_setzero_si512(), a3  = _mm512_setzero_si512();
            __m512i a4  = _mm512_setzero_si512(), a5  = _mm512_setzero_si512();
            __m512i a6  = _mm512_setzero_si512(), a7  = _mm512_setzero_si512();
            __m512i a8  = _mm512_setzero_si512(), a9  = _mm512_setzero_si512();
            __m512i a10 = _mm512_setzero_si512(), a11 = _mm512_setzero_si512();
            __m512i a12 = _mm512_setzero_si512(), a13 = _mm512_setzero_si512();
            __m512i a14 = _mm512_setzero_si512(), a15 = _mm512_setzero_si512();

            for (uint32_t i = 0; i < in_dim; i += 64) {
                __m512i vw = _mm512_load_si512((const __m512i *)(wrow + i));
                a0  = _mm512_dpbusd_epi32(a0,  _mm512_load_si512((const __m512i *)(ab +  0 * in_dim + i)), vw);
                a1  = _mm512_dpbusd_epi32(a1,  _mm512_load_si512((const __m512i *)(ab +  1 * in_dim + i)), vw);
                a2  = _mm512_dpbusd_epi32(a2,  _mm512_load_si512((const __m512i *)(ab +  2 * in_dim + i)), vw);
                a3  = _mm512_dpbusd_epi32(a3,  _mm512_load_si512((const __m512i *)(ab +  3 * in_dim + i)), vw);
                a4  = _mm512_dpbusd_epi32(a4,  _mm512_load_si512((const __m512i *)(ab +  4 * in_dim + i)), vw);
                a5  = _mm512_dpbusd_epi32(a5,  _mm512_load_si512((const __m512i *)(ab +  5 * in_dim + i)), vw);
                a6  = _mm512_dpbusd_epi32(a6,  _mm512_load_si512((const __m512i *)(ab +  6 * in_dim + i)), vw);
                a7  = _mm512_dpbusd_epi32(a7,  _mm512_load_si512((const __m512i *)(ab +  7 * in_dim + i)), vw);
                a8  = _mm512_dpbusd_epi32(a8,  _mm512_load_si512((const __m512i *)(ab +  8 * in_dim + i)), vw);
                a9  = _mm512_dpbusd_epi32(a9,  _mm512_load_si512((const __m512i *)(ab +  9 * in_dim + i)), vw);
                a10 = _mm512_dpbusd_epi32(a10, _mm512_load_si512((const __m512i *)(ab + 10 * in_dim + i)), vw);
                a11 = _mm512_dpbusd_epi32(a11, _mm512_load_si512((const __m512i *)(ab + 11 * in_dim + i)), vw);
                a12 = _mm512_dpbusd_epi32(a12, _mm512_load_si512((const __m512i *)(ab + 12 * in_dim + i)), vw);
                a13 = _mm512_dpbusd_epi32(a13, _mm512_load_si512((const __m512i *)(ab + 13 * in_dim + i)), vw);
                a14 = _mm512_dpbusd_epi32(a14, _mm512_load_si512((const __m512i *)(ab + 14 * in_dim + i)), vw);
                a15 = _mm512_dpbusd_epi32(a15, _mm512_load_si512((const __m512i *)(ab + 15 * in_dim + i)), vw);
            }

            int32_t corr = 128 * ql->w_sum[o];
            float ws = ql->w_scale[o];
            float b  = ql->bias ? ql->bias[o] : 0.0f;
            ob[ 0 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a0)  - corr) * (xs[ 0] * ws) + b;
            ob[ 1 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a1)  - corr) * (xs[ 1] * ws) + b;
            ob[ 2 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a2)  - corr) * (xs[ 2] * ws) + b;
            ob[ 3 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a3)  - corr) * (xs[ 3] * ws) + b;
            ob[ 4 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a4)  - corr) * (xs[ 4] * ws) + b;
            ob[ 5 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a5)  - corr) * (xs[ 5] * ws) + b;
            ob[ 6 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a6)  - corr) * (xs[ 6] * ws) + b;
            ob[ 7 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a7)  - corr) * (xs[ 7] * ws) + b;
            ob[ 8 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a8)  - corr) * (xs[ 8] * ws) + b;
            ob[ 9 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a9)  - corr) * (xs[ 9] * ws) + b;
            ob[10 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a10) - corr) * (xs[10] * ws) + b;
            ob[11 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a11) - corr) * (xs[11] * ws) + b;
            ob[12 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a12) - corr) * (xs[12] * ws) + b;
            ob[13 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a13) - corr) * (xs[13] * ws) + b;
            ob[14 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a14) - corr) * (xs[14] * ws) + b;
            ob[15 * out_dim + o] = (float)(_mm512_reduce_add_epi32(a15) - corr) * (xs[15] * ws) + b;
        }
    }
#endif
    for (; t < n_tok; t++) {
        const uint8_t *at = xq + (size_t)t * in_dim;
        float xs = x_scale[t];
        float *ot = out + (size_t)t * out_dim;
        for (uint32_t o = 0; o < out_dim; o++) {
            const int8_t *wrow = ql->wq + (size_t)o * in_dim;
            int32_t dot = tf_dot_u8_i8(at, wrow, in_dim) - 128 * ql->w_sum[o];
            float b = ql->bias ? ql->bias[o] : 0.0f;
            ot[o] = (float)dot * (xs * ql->w_scale[o]) + b;
        }
    }
}

static void tf_linear_fp32(const float *x, const float *w, const float *b,
                           float *out, uint32_t in_dim, uint32_t out_dim) {
    for (uint32_t o = 0; o < out_dim; o++) {
        const float *row = w + (size_t)o * in_dim;
        float acc = b ? b[o] : 0.0f;
        for (uint32_t i = 0; i < in_dim; i++) acc += x[i] * row[i];
        out[o] = acc;
    }
}

static void tf_encode_board(const board *pos, float out[TF_SEQ_LEN][TF_IN_CH]) {
    memset(out, 0, sizeof(float) * TF_SEQ_LEN * TF_IN_CH);
    int stm = pos->side;

    float c0 = (float)(stm ? !!(pos->castle & bk) : !!(pos->castle & wk));
    float c1 = (float)(stm ? !!(pos->castle & bq) : !!(pos->castle & wq));
    float c2 = (float)(stm ? !!(pos->castle & wk) : !!(pos->castle & bk));
    float c3 = (float)(stm ? !!(pos->castle & wq) : !!(pos->castle & bq));

    for (int sq = 0; sq < 64; sq++) {
        int dst = stm ? sq : (sq ^ 56);
        uint8_t pc = pos->mailbox[sq];
        if (pc < 12) {
            int color = pc / 6;
            int ptype = pc % 6;
            int rel_color = color ^ stm;
            out[dst][rel_color * 6 + ptype] = 1.0f;
        }
        out[dst][12] = c0;
        out[dst][13] = c1;
        out[dst][14] = c2;
        out[dst][15] = c3;
    }
}

int tf_evaluate_pos(const board *pos) {
    if (!g_tf.initialized) {
        if (!tf_init(TF_EVALFILE)) return 0;
    }
    tf_ensure_scratch();

    float in[TF_SEQ_LEN][TF_IN_CH];
    tf_encode_board(pos, in);

    uint32_t D = g_tf.d_model;
    uint32_t H = g_tf.n_heads;
    uint32_t d = g_tf.d_head;
    uint32_t F = g_tf.ffn_dim;
    uint32_t V = g_tf.value_ch;
    float scale = 1.0f / sqrtf((float)d);

    float   *x       = t_scratch.x;
    float   *h       = t_scratch.h;
    float   *qkv     = t_scratch.qkv;
    float   *att     = t_scratch.att;
    float   *ff_all  = t_scratch.ff_all;
    float   *tmp_all = t_scratch.tmp_all;
    float   *flat    = t_scratch.flat;
    float   *vh      = t_scratch.vh;
    uint8_t *xq      = t_scratch.xq;
    float   *xs      = t_scratch.x_scale;

    // 1) Embedding + pos_emb
    for (uint32_t t = 0; t < TF_SEQ_LEN; t++) {
        float *xt = x + (size_t)t * D;
        tf_linear_fp32(in[t], g_tf.embed_w, g_tf.embed_b, xt, TF_IN_CH, D);
        const float *pe = g_tf.pos_emb + (size_t)t * D;
        for (uint32_t i = 0; i < D; i++) xt[i] += pe[i];
    }

    // 2) Pre-RMSNorm Transformer bloklari
    for (uint32_t l = 0; l < g_tf.n_layers; l++) {
        const TFBlockWeights *b = &g_tf.blocks[l];

        for (uint32_t t = 0; t < TF_SEQ_LEN; t++) {
            tf_rmsnorm(x + (size_t)t * D, b->norm1_w, h + (size_t)t * D, D);
        }
        tf_qlinear_batch(&b->q_qkv, h, qkv, TF_SEQ_LEN, xq, xs);

        // TRN2 smolgen dinamik [H, 64, 64] dikkat bias'i uretimi
        if (g_tf.has_smolgen) {
            uint32_t SC = g_tf.smol_comp;
            uint32_t SH = g_tf.smol_hid;
            uint32_t SG = g_tf.smol_gen;
            for (uint32_t t = 0; t < TF_SEQ_LEN; t++) {
                tf_linear_fp32(h + (size_t)t * D, b->s_comp_w, NULL,
                               t_scratch.s_comp + (size_t)t * SC, D, SC);
            }
            tf_linear_fp32(t_scratch.s_comp, b->s_fc1_w, b->s_fc1_b,
                           t_scratch.s_hid, TF_SEQ_LEN * SC, SH);
            tf_gelu_inplace(t_scratch.s_hid, SH);
            tf_rmsnorm(t_scratch.s_hid, b->s_norm_w, t_scratch.s_hid, SH);
            tf_linear_fp32(t_scratch.s_hid, b->s_fc2_w, b->s_fc2_b,
                           t_scratch.s_gen, SH, H * SG);

            // s_bias[head, 0..4095] = sum_k s_gen[head, k] * smol_out_w[k, 0..4095]
            for (uint32_t head = 0; head < H; head++) {
                const float *sg_row = t_scratch.s_gen + (size_t)head * SG;
                float *dst = t_scratch.s_bias + (size_t)head * 4096;
                memset(dst, 0, 4096 * sizeof(float));
                for (uint32_t k = 0; k < SG; k++) {
                    float coeff = sg_row[k];
                    const float *wrow = g_tf.smol_out_w + (size_t)k * 4096;
#if defined(__AVX512F__)
                    __m512 vc = _mm512_set1_ps(coeff);
                    for (uint32_t j = 0; j < 4096; j += 16) {
                        __m512 acc = _mm512_loadu_ps(dst + j);
                        acc = _mm512_fmadd_ps(vc, _mm512_loadu_ps(wrow + j), acc);
                        _mm512_storeu_ps(dst + j, acc);
                    }
#else
                    for (uint32_t j = 0; j < 4096; j++) dst[j] += coeff * wrow[j];
#endif
                }
            }
        }

        // 64x64 Multi-Head Self-Attention
#if defined(__AVX512F__)
        if (d == 32) {
            const __m512 vscale = _mm512_set1_ps(scale);
            const __m512 vlog2e = _mm512_set1_ps(1.4426950408889634f);
            const __m512 vmin   = _mm512_set1_ps(-88.0f);
            const __m512 vc0    = _mm512_set1_ps(1.0f);
            const __m512 vc1    = _mm512_set1_ps(0.69314718f);
            const __m512 vc2    = _mm512_set1_ps(0.24022651f);
            const __m512 vc3    = _mm512_set1_ps(0.05550411f);
            const __m512i v127  = _mm512_set1_epi32(127);

            for (uint32_t t = 0; t < TF_SEQ_LEN; t++) {
                float *at = att + (size_t)t * D;
                for (uint32_t head = 0; head < H; head++) {
                    const float *q = qkv + (size_t)t * 3 * D + head * 32;
                    const float *sb = g_tf.has_smolgen
                        ? (t_scratch.s_bias + (size_t)head * 4096 + (size_t)t * 64)
                        : (g_tf.has_relpos ? (b->rel_mat + (size_t)head * 4096 + (size_t)t * 64) : NULL);
                    __m512 q0 = _mm512_mul_ps(_mm512_loadu_ps(q),      vscale);
                    __m512 q1 = _mm512_mul_ps(_mm512_loadu_ps(q + 16), vscale);

                    float scores[TF_SEQ_LEN];
                    float max_s = -1e30f;
                    for (uint32_t s = 0; s < TF_SEQ_LEN; s++) {
                        const float *k = qkv + (size_t)s * 3 * D + D + head * 32;
                        __m512 acc = _mm512_mul_ps(q0, _mm512_loadu_ps(k));
                        acc = _mm512_fmadd_ps(q1, _mm512_loadu_ps(k + 16), acc);
                        float dot = _mm512_reduce_add_ps(acc);
                        if (sb) dot += sb[s];
                        scores[s] = dot;
                        if (dot > max_s) max_s = dot;
                    }

                    __m512 vmax = _mm512_set1_ps(max_s);
                    __m512 vsum = _mm512_setzero_ps();
                    for (uint32_t s = 0; s < TF_SEQ_LEN; s += 16) {
                        __m512 xx = _mm512_max_ps(_mm512_sub_ps(_mm512_loadu_ps(scores + s), vmax), vmin);
                        __m512 t2 = _mm512_mul_ps(xx, vlog2e);
                        __m512 fl = _mm512_roundscale_ps(t2, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
                        __m512 fr = _mm512_sub_ps(t2, fl);
                        __m512 p = _mm512_fmadd_ps(vc3, fr, vc2);
                        p = _mm512_fmadd_ps(p, fr, vc1);
                        p = _mm512_fmadd_ps(p, fr, vc0);
                        __m512i exp_i = _mm512_slli_epi32(_mm512_add_epi32(_mm512_cvtps_epi32(fl), v127), 23);
                        __m512 e = _mm512_mul_ps(p, _mm512_castsi512_ps(exp_i));
                        _mm512_storeu_ps(scores + s, e);
                        vsum = _mm512_add_ps(vsum, e);
                    }
                    float inv_e = 1.0f / _mm512_reduce_add_ps(vsum);

                    __m512 out0 = _mm512_setzero_ps();
                    __m512 out1 = _mm512_setzero_ps();
                    for (uint32_t s = 0; s < TF_SEQ_LEN; s++) {
                        __m512 w = _mm512_set1_ps(scores[s] * inv_e);
                        const float *v = qkv + (size_t)s * 3 * D + 2 * D + head * 32;
                        out0 = _mm512_fmadd_ps(w, _mm512_loadu_ps(v),      out0);
                        out1 = _mm512_fmadd_ps(w, _mm512_loadu_ps(v + 16), out1);
                    }
                    _mm512_storeu_ps(at + head * 32,      out0);
                    _mm512_storeu_ps(at + head * 32 + 16, out1);
                }
            }
        } else
#endif
        {
            for (uint32_t t = 0; t < TF_SEQ_LEN; t++) {
                float *at = att + (size_t)t * D;
                for (uint32_t head = 0; head < H; head++) {
                    const float *q = qkv + (size_t)t * 3 * D + head * d;
                    float scores[TF_SEQ_LEN];
                    float max_s = -1e30f;

                    const float *sb = g_tf.has_smolgen
                        ? (t_scratch.s_bias + (size_t)head * 4096 + (size_t)t * 64)
                        : (g_tf.has_relpos ? (b->rel_mat + (size_t)head * 4096 + (size_t)t * 64) : NULL);
                    for (uint32_t s = 0; s < TF_SEQ_LEN; s++) {
                        const float *k = qkv + (size_t)s * 3 * D + D + head * d;
                        float dot = 0.0f;
                        for (uint32_t i = 0; i < d; i++) dot += q[i] * k[i];
                        scores[s] = dot * scale + (sb ? sb[s] : 0.0f);
                        if (scores[s] > max_s) max_s = scores[s];
                    }

                    float sum_e = 0.0f;
                    for (uint32_t s = 0; s < TF_SEQ_LEN; s++) {
                        scores[s] = expf(scores[s] - max_s);
                        sum_e += scores[s];
                    }
                    float inv_e = 1.0f / sum_e;

                    float *out_h = at + head * d;
                    for (uint32_t i = 0; i < d; i++) out_h[i] = 0.0f;
                    for (uint32_t s = 0; s < TF_SEQ_LEN; s++) {
                        float w = scores[s] * inv_e;
                        const float *v = qkv + (size_t)s * 3 * D + 2 * D + head * d;
                        for (uint32_t i = 0; i < d; i++) out_h[i] += w * v[i];
                    }
                }
            }
        }

        tf_qlinear_batch(&b->q_proj, att, tmp_all, TF_SEQ_LEN, xq, xs);
        for (uint32_t i = 0; i < TF_SEQ_LEN * D; i++) x[i] += tmp_all[i];

        for (uint32_t t = 0; t < TF_SEQ_LEN; t++) {
            tf_rmsnorm(x + (size_t)t * D, b->norm2_w, h + (size_t)t * D, D);
        }
        tf_qlinear_batch(&b->q_fc1, h, ff_all, TF_SEQ_LEN, xq, xs);
        tf_gelu_inplace(ff_all, TF_SEQ_LEN * F);
        tf_qlinear_batch(&b->q_fc2, ff_all, tmp_all, TF_SEQ_LEN, xq, xs);
        for (uint32_t i = 0; i < TF_SEQ_LEN * D; i++) x[i] += tmp_all[i];
    }

    // 3) Son RMSNorm + Value Head
    for (uint32_t t = 0; t < TF_SEQ_LEN; t++) {
        tf_rmsnorm(x + (size_t)t * D, g_tf.norm_w, h + (size_t)t * D, D);
    }
    tf_qlinear_batch(&g_tf.q_vproj, h, flat, TF_SEQ_LEN, xq, xs);
    tf_gelu_inplace(flat, TF_SEQ_LEN * V);

    tf_qlinear_batch(&g_tf.q_vfc1, flat, vh, 1, xq, xs);
    tf_gelu_inplace(vh, TF_VALUE_HID);

    float logit = 0.0f;
    tf_linear_fp32(vh, g_tf.v_fc2_w, g_tf.v_fc2_b, &logit, TF_VALUE_HID, 1);

    return (int)lroundf(logit * TF_SCALE);
}

#endif // USE_TRANSFORMER
