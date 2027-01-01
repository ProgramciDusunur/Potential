#include "nnue.h"
#include "nnz.h"
#include "simd.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bit_manipulation.h"
#include "move.h"

#include "incbin.h"
#include "structs.h"
#include "utils.h"

#define STR_HELPER(x) #x
#define STR(x) STR_HELPER(x)

#define TILE_VECS 12

INCBIN(Net, STR(EVALFILE));

const struct Weights *const weights = (const struct Weights *) gNetData;

const int king_bucket_layout[64] = {
    14, 14, 15, 15, 15, 15, 14, 14, // Rank 8 (a8..h8 -> index 0..7)
    14, 14, 15, 15, 15, 15, 14, 14, // Rank 7
    12, 12, 13, 13, 13, 13, 12, 12, // Rank 6
    12, 12, 13, 13, 13, 13, 12, 12, // Rank 5
    10, 10, 11, 11, 11, 11, 10, 10, // Rank 4
     8,  8,  9,  9,  9,  9,  8,  8, // Rank 3
     4,  5,  6,  7,  7,  6,  5,  4, // Rank 2
     0,  1,  2,  3,  3,  2,  1,  0  // Rank 1 (a1..h1 -> index 56..63)
};

int king_bucket(int perspective, int square) {
    return king_bucket_layout[square ^ 0b111000 * perspective];
}

// Feature Weights (Layer 0) -> Layer 1 quantization clamp
static inline uint8_t __attribute__((unused)) screlu_255(int32_t value) {
    value = clamp(value, 0, Q0);
    return (uint8_t)((value * value) >> 8);
}

// Layer 1 -> Layer 2 quantization clamp
static inline int32_t __attribute__((unused)) screlu_l1(int64_t value) {
    int64_t clamped = clamp(value, 0, 16384);
    return (int32_t)((clamped * clamped) >> 16);
}

// Layer 2 -> Layer 3 quantization clamp
static inline int32_t __attribute__((unused)) crelu_l3(int64_t value) {
    return (int32_t)clamp(value, 0, 262144);
}

static inline void add_weights(v16u *restrict accum, const v16u *restrict add) {
    for (int i = 0; i < HIDDEN_VECS; ++i) {
        accum[i] += add[i];
    }
}

static inline void sub_weights(v16u *restrict accum, const v16u *restrict sub) {
    for (int i = 0; i < HIDDEN_VECS; ++i) {
        accum[i] -= sub[i];
    }
}


/* FUSED UPDATES */

static inline void add_sub_weights(v16u *restrict dst, const v16u *restrict src, const v16u *restrict add, const v16u *restrict sub) {
    for (int i = 0; i < HIDDEN_VECS; ++i) {
        dst[i] = src[i] + add[i] - sub[i];
    }
}

static inline void add_sub_sub_weights(v16u *restrict dst, const v16u *restrict src, const v16u *restrict add, const v16u *restrict sub1, const v16u *restrict sub2) {
    for (int i = 0; i < HIDDEN_VECS; ++i) {
        dst[i] = src[i] + add[i] - sub1[i] - sub2[i];
    }
}

static inline void add_add_sub_sub_weights(v16u *restrict dst, const v16u *restrict src, const v16u *restrict add1, const v16u *restrict add2, const v16u *restrict sub1, const v16u *restrict sub2) {
    for (int i = 0; i < HIDDEN_VECS; ++i) {
        dst[i] = src[i] + add1[i] + add2[i] - sub1[i] - sub2[i];
    }
}

void nnue_update_add_sub(board *pos, int prev_ply, int cur_ply, int add_piece, int add_sq, int sub_piece, int sub_sq) {    
    const v16u *w_add, *b_add, *w_sub, *b_sub;
    get_features(pos, add_piece, add_sq, &w_add, &b_add);
    get_features(pos, sub_piece, sub_sq, &w_sub, &b_sub);
    add_sub_weights(pos->accum_white[cur_ply], pos->accum_white[prev_ply], w_add, w_sub);
    add_sub_weights(pos->accum_black[cur_ply], pos->accum_black[prev_ply], b_add, b_sub);
}

void nnue_update_add_sub_sub(board *pos, int prev_ply, int cur_ply, int add_piece, int add_sq, int sub1_piece, int sub1_sq, int sub2_piece, int sub2_sq) {
    const v16u *w_add, *b_add, *w_sub1, *b_sub1, *w_sub2, *b_sub2;
    get_features(pos, add_piece, add_sq, &w_add, &b_add);
    get_features(pos, sub1_piece, sub1_sq, &w_sub1, &b_sub1);
    get_features(pos, sub2_piece, sub2_sq, &w_sub2, &b_sub2);
    add_sub_sub_weights(pos->accum_white[cur_ply], pos->accum_white[prev_ply], w_add, w_sub1, w_sub2);
    add_sub_sub_weights(pos->accum_black[cur_ply], pos->accum_black[prev_ply], b_add, b_sub1, b_sub2);
}

void nnue_update_add_add_sub_sub(board *pos, int prev_ply, int cur_ply, int add1_piece, int add1_sq, int add2_piece, int add2_sq, int sub1_piece, int sub1_sq, int sub2_piece, int sub2_sq) {
    const v16u *w_add1, *b_add1, *w_add2, *b_add2, *w_sub1, *b_sub1, *w_sub2, *b_sub2;
    get_features(pos, add1_piece, add1_sq, &w_add1, &b_add1);
    get_features(pos, add2_piece, add2_sq, &w_add2, &b_add2);
    get_features(pos, sub1_piece, sub1_sq, &w_sub1, &b_sub1);
    get_features(pos, sub2_piece, sub2_sq, &w_sub2, &b_sub2);
    add_add_sub_sub_weights(pos->accum_white[cur_ply], pos->accum_white[prev_ply], w_add1, w_add2, w_sub1, w_sub2);
    add_add_sub_sub_weights(pos->accum_black[cur_ply], pos->accum_black[prev_ply], b_add1, b_add2, b_sub1, b_sub2);
}

void print_features() {
    printf("feature layer bias:");

    for (int i = 0; i < 8; i++) {
        printf(" %d", weights->ftb[i]);
    }

    printf("\n");

    printf("l1 bias:");
    for (int i = 0; i < 8; i++) {
        printf(" %d", weights->l1b[i]);
    }    

    printf("\n");

    printf("l3 bias: %d\n", weights->l3b[0]);
        
    fflush(stdout);
}

void test_nnue_indicies(board *pos) {
    printf("White indices:");
    for (int square = 0; square < 64; square++) {
        int piece = pos->mailbox[square];
        if (piece < 12) {
            int piece_color = (piece >= 6) ? 1 : 0;
            int piece_type  = piece % 6;
            int std_sq = square ^ 56;
            int w_idx = (piece_color * 384) + (piece_type * 64) + std_sq;
            printf(" %d", w_idx);
        }
    }
    printf("\nBlack indices:");
    for (int square = 0; square < 64; square++) {
        int piece = pos->mailbox[square];
        if (piece < 12) {
            int piece_color = (piece >= 6) ? 1 : 0;
            int piece_type  = piece % 6;
            int std_sq = square ^ 56;
            int b_idx = ((1 - piece_color) * 384) + (piece_type * 64) + (std_sq ^ 56);
            printf(" %d", b_idx);
        }
    }
    printf("\n");
}

void get_features(board *pos, int piece, int square, const v16u **w_feat, const v16u **b_feat) {
    int w_king_sq = getLS1BIndex(pos->bitboards[K]);
    int b_king_sq = getLS1BIndex(pos->bitboards[k]);

    int w_bucket = king_bucket(white, w_king_sq);
    int w_mirrored = (w_king_sq % 8) > 3;

    int b_bucket = king_bucket(black, b_king_sq);
    int b_mirrored = (b_king_sq % 8) > 3;

    int w_sq = square ^ 56;
    if (w_mirrored) w_sq ^= 7;

    int b_sq = square;
    if (b_mirrored) b_sq ^= 7;

    *w_feat = (const v16u *) weights->ftw[w_bucket][piece][w_sq];
    *b_feat = (const v16u *) weights->ftw[b_bucket][(piece + 6) % 12][b_sq];
}

void nnue_add_feature(board *pos, int ply, int piece, int square) {
    const v16u *w_feat, *b_feat;
    get_features(pos, piece, square, &w_feat, &b_feat);
    add_weights(pos->accum_white[ply], w_feat);
    add_weights(pos->accum_black[ply], b_feat);
}

void nnue_remove_feature(board *pos, int ply, int piece, int square) {
    const v16u *w_feat, *b_feat;
    get_features(pos, piece, square, &w_feat, &b_feat);
    sub_weights(pos->accum_white[ply], w_feat);
    sub_weights(pos->accum_black[ply], b_feat);
}

void nnue_add_feature_white(board *pos, int ply, int piece, int square) {    
    const v16u *w_feat, *b_feat;
    get_features(pos, piece, square, &w_feat, &b_feat);
    add_weights(pos->accum_white[ply], w_feat);
}

void nnue_add_feature_black(board *pos, int ply, int piece, int square) {    
    const v16u *w_feat, *b_feat;
    get_features(pos, piece, square, &w_feat, &b_feat);
    add_weights(pos->accum_black[ply], b_feat);
}

void nnue_sub_feature_white(board *pos, int ply, int piece, int square) {    
    const v16u *w_feat, *b_feat;
    get_features(pos, piece, square, &w_feat, &b_feat);
    sub_weights(pos->accum_white[ply], w_feat);
}

void nnue_sub_feature_black(board *pos, int ply, int piece, int square) {    
    const v16u *w_feat, *b_feat;
    get_features(pos, piece, square, &w_feat, &b_feat);
    sub_weights(pos->accum_black[ply], b_feat);
}

void nnue_refresh_accumulator(board *pos) {
    int ply = pos->accum_ply < (maxPly + 1) ? pos->accum_ply : (maxPly + 1);
    memcpy(pos->accum_white[ply], weights->ftb, HIDDEN_SIZE * sizeof(int16_t));
    memcpy(pos->accum_black[ply], weights->ftb, HIDDEN_SIZE * sizeof(int16_t));
    uint64_t occ = pos->occupancies[both];
    while (occ) {
        int square = getLS1BIndex(occ);
        occ &= occ - 1;

        int piece = pos->mailbox[square];
        nnue_add_feature(pos, ply, piece, square);
    }
}

// L0 -> L1
static inline void propagate_l0_to_l1(const int16_t *stm_h, const int16_t *stm_t,
                                      const int16_t *nstm_h, const int16_t *nstm_t,
                                      uint8_t *output) {
#if defined(USE_AVX512)
    const __m512i zero = _mm512_setzero_si512();
    const __m512i k255 = _mm512_set1_epi16(255);

    for (int i = 0; i < L1; i += 32) {
        __m512i vh = _mm512_loadu_si512((const __m512i *)&stm_h[i]);
        __m512i vt = _mm512_loadu_si512((const __m512i *)&stm_t[i]);
        __m512i v  = _mm512_add_epi16(vh, vt);
        __m512i c = _mm512_max_epi16(_mm512_min_epi16(v, k255), zero);
        __m512i prod = _mm512_mullo_epi16(c, c);
        __m512i res = _mm512_srli_epi16(prod, 8);
        _mm256_storeu_si256((__m256i *)&output[i], _mm512_cvtepi16_epi8(res));
    }

    for (int i = 0; i < L1; i += 32) {
        __m512i vh = _mm512_loadu_si512((const __m512i *)&nstm_h[i]);
        __m512i vt = _mm512_loadu_si512((const __m512i *)&nstm_t[i]);
        __m512i v  = _mm512_add_epi16(vh, vt);
        __m512i c = _mm512_max_epi16(_mm512_min_epi16(v, k255), zero);
        __m512i prod = _mm512_mullo_epi16(c, c);
        __m512i res = _mm512_srli_epi16(prod, 8);
        _mm256_storeu_si256((__m256i *)&output[i + L1], _mm512_cvtepi16_epi8(res));
    }
#elif defined(USE_AVX2)
    const __m256i zero = _mm256_setzero_si256();
    const __m256i k255 = _mm256_set1_epi16(255);

    for (int i = 0; i < L1; i += 32) {
        __m256i v0 = _mm256_add_epi16(_mm256_loadu_si256((const __m256i *)&stm_h[i]),
                                      _mm256_loadu_si256((const __m256i *)&stm_t[i]));
        __m256i v1 = _mm256_add_epi16(_mm256_loadu_si256((const __m256i *)&stm_h[i + 16]),
                                      _mm256_loadu_si256((const __m256i *)&stm_t[i + 16]));
        __m256i c0 = _mm256_max_epi16(_mm256_min_epi16(v0, k255), zero);
        __m256i c1 = _mm256_max_epi16(_mm256_min_epi16(v1, k255), zero);
        __m256i res0 = _mm256_srli_epi16(_mm256_mullo_epi16(c0, c0), 8);
        __m256i res1 = _mm256_srli_epi16(_mm256_mullo_epi16(c1, c1), 8);
        __m256i pack = _mm256_packus_epi16(res0, res1);
        __m256i perm = _mm256_permute4x64_epi64(pack, 0xd8);
        _mm256_storeu_si256((__m256i *)&output[i], perm);
    }

    for (int i = 0; i < L1; i += 32) {
        __m256i v0 = _mm256_add_epi16(_mm256_loadu_si256((const __m256i *)&nstm_h[i]),
                                      _mm256_loadu_si256((const __m256i *)&nstm_t[i]));
        __m256i v1 = _mm256_add_epi16(_mm256_loadu_si256((const __m256i *)&nstm_h[i + 16]),
                                      _mm256_loadu_si256((const __m256i *)&nstm_t[i + 16]));
        __m256i c0 = _mm256_max_epi16(_mm256_min_epi16(v0, k255), zero);
        __m256i c1 = _mm256_max_epi16(_mm256_min_epi16(v1, k255), zero);
        __m256i res0 = _mm256_srli_epi16(_mm256_mullo_epi16(c0, c0), 8);
        __m256i res1 = _mm256_srli_epi16(_mm256_mullo_epi16(c1, c1), 8);
        __m256i pack = _mm256_packus_epi16(res0, res1);
        __m256i perm = _mm256_permute4x64_epi64(pack, 0xd8);
        _mm256_storeu_si256((__m256i *)&output[i + L1], perm);
    }
#else
    for (int i = 0; i < L1; i++) {
        output[i] = screlu_255(stm_h[i] + stm_t[i]);
        output[i + L1] = screlu_255(nstm_h[i] + nstm_t[i]);
    }
#endif
}

__attribute__((aligned(64))) static int8_t l1w_tiled[OUTPUT_BUCKETS][2 * L1 / 4][L2 * 4];
static bool nnue_initialized = false;

void init_nnue(void) {
    if (nnue_initialized) return;
    init_pawn_pawn_masks();
    for (int b = 0; b < OUTPUT_BUCKETS; b++) {
        for (int t = 0; t < 2 * L1 / 4; t++) {
            for (int j = 0; j < L2; j++) {
                for (int k = 0; k < 4; k++) {
                    l1w_tiled[b][t][j * 4 + k] = weights->l1w[t * 4 + k][b * L2 + j];
                }
            }
        }
    }
    init_nnz();
    nnue_initialized = true;
}

#if defined(USE_AVX512)
static inline __m512i dpbusd_512(__m512i acc, __m512i a, __m512i b) {
#if defined(__AVX512VNNI__)
    return _mm512_dpbusd_epi32(acc, a, b);
#else
    const __m512i low_mask = _mm512_set1_epi8(0x7f);
    const __m512i ones = _mm512_set1_epi16(1);
    __m512i a_lo = _mm512_and_si512(a, low_mask);
    __m512i a_hi = _mm512_sub_epi8(a, a_lo);
    __m512i p_lo = _mm512_maddubs_epi16(a_lo, b);
    __m512i p_hi = _mm512_maddubs_epi16(a_hi, b);
    __m512i s_lo = _mm512_madd_epi16(p_lo, ones);
    __m512i s_hi = _mm512_madd_epi16(p_hi, ones);
    return _mm512_add_epi32(acc, _mm512_add_epi32(s_lo, s_hi));
#endif
}

static inline void propagate_l1_to_l2(const uint8_t *input, const uint16_t *nnz_tiles, int nnz_count, int out_bucket, int32_t *output) {
    const uint32_t *in32 = (const uint32_t *)input;
    __m512i acc0 = _mm512_setzero_si512();
    __m512i acc1 = _mm512_setzero_si512();
    __m512i acc2 = _mm512_setzero_si512();
    __m512i acc3 = _mm512_setzero_si512();

    int i = 0;
    for (; i + 4 <= nnz_count; i += 4) {
        uint16_t t0 = nnz_tiles[i + 0];
        uint16_t t1 = nnz_tiles[i + 1];
        uint16_t t2 = nnz_tiles[i + 2];
        uint16_t t3 = nnz_tiles[i + 3];

        __m512i in_vec0 = _mm512_set1_epi32(in32[t0]);
        __m512i in_vec1 = _mm512_set1_epi32(in32[t1]);
        __m512i in_vec2 = _mm512_set1_epi32(in32[t2]);
        __m512i in_vec3 = _mm512_set1_epi32(in32[t3]);

        __m512i w0 = _mm512_loadu_si512((const __m512i *)l1w_tiled[out_bucket][t0]);
        __m512i w1 = _mm512_loadu_si512((const __m512i *)l1w_tiled[out_bucket][t1]);
        __m512i w2 = _mm512_loadu_si512((const __m512i *)l1w_tiled[out_bucket][t2]);
        __m512i w3 = _mm512_loadu_si512((const __m512i *)l1w_tiled[out_bucket][t3]);

        acc0 = dpbusd_512(acc0, in_vec0, w0);
        acc1 = dpbusd_512(acc1, in_vec1, w1);
        acc2 = dpbusd_512(acc2, in_vec2, w2);
        acc3 = dpbusd_512(acc3, in_vec3, w3);
    }

    for (; i < nnz_count; i++) {
        uint16_t t = nnz_tiles[i];
        __m512i in_vec = _mm512_set1_epi32(in32[t]);
        __m512i w = _mm512_loadu_si512((const __m512i *)l1w_tiled[out_bucket][t]);
        acc0 = dpbusd_512(acc0, in_vec, w);
    }

    __m512i acc = _mm512_add_epi32(_mm512_add_epi32(acc0, acc1), _mm512_add_epi32(acc2, acc3));

    int l1_offset = out_bucket * L2;
    __m512i bias = _mm512_loadu_si512((const __m512i *)&weights->l1b[l1_offset]);
    acc = _mm512_add_epi32(_mm512_srai_epi32(acc, 1), bias);

    __m512i c = _mm512_max_epi32(_mm512_min_epi32(acc, _mm512_set1_epi32(16384)), _mm512_setzero_si512());
    __m512i act = _mm512_srli_epi32(_mm512_mullo_epi32(c, c), 16);
    _mm512_storeu_si512((__m512i *)output, act);
}
#elif defined(USE_AVX2)
static inline __m256i dpbusd_256(__m256i acc, __m256i a, __m256i b) {
#if defined(__AVX_VNNI__)
    return _mm256_dpbusd_epi32(acc, a, b);
#else
    const __m256i low_mask = _mm256_set1_epi8(0x7f);
    const __m256i ones = _mm256_set1_epi16(1);
    __m256i a_lo = _mm256_and_si256(a, low_mask);
    __m256i a_hi = _mm256_sub_epi8(a, a_lo);
    __m256i p_lo = _mm256_maddubs_epi16(a_lo, b);
    __m256i p_hi = _mm256_maddubs_epi16(a_hi, b);
    __m256i s_lo = _mm256_madd_epi16(p_lo, ones);
    __m256i s_hi = _mm256_madd_epi16(p_hi, ones);
    return _mm256_add_epi32(acc, _mm256_add_epi32(s_lo, s_hi));
#endif
}

static inline void propagate_l1_to_l2(const uint8_t *input, const uint16_t *nnz_tiles, int nnz_count, int out_bucket, int32_t *output) {
    const uint32_t *in32 = (const uint32_t *)input;
    __m256i acc0_0 = _mm256_setzero_si256();
    __m256i acc0_1 = _mm256_setzero_si256();
    __m256i acc0_2 = _mm256_setzero_si256();
    __m256i acc0_3 = _mm256_setzero_si256();
    __m256i acc1_0 = _mm256_setzero_si256();
    __m256i acc1_1 = _mm256_setzero_si256();
    __m256i acc1_2 = _mm256_setzero_si256();
    __m256i acc1_3 = _mm256_setzero_si256();

    int i = 0;
    for (; i + 4 <= nnz_count; i += 4) {
        uint16_t t0 = nnz_tiles[i + 0];
        uint16_t t1 = nnz_tiles[i + 1];
        uint16_t t2 = nnz_tiles[i + 2];
        uint16_t t3 = nnz_tiles[i + 3];

        __m256i in_vec0 = _mm256_set1_epi32(in32[t0]);
        __m256i in_vec1 = _mm256_set1_epi32(in32[t1]);
        __m256i in_vec2 = _mm256_set1_epi32(in32[t2]);
        __m256i in_vec3 = _mm256_set1_epi32(in32[t3]);

        const int8_t *w_ptr0 = &l1w_tiled[out_bucket][t0][0];
        const int8_t *w_ptr1 = &l1w_tiled[out_bucket][t1][0];
        const int8_t *w_ptr2 = &l1w_tiled[out_bucket][t2][0];
        const int8_t *w_ptr3 = &l1w_tiled[out_bucket][t3][0];

        __m256i w0_0 = _mm256_loadu_si256((const __m256i *)w_ptr0);
        __m256i w1_0 = _mm256_loadu_si256((const __m256i *)(w_ptr0 + 32));
        __m256i w0_1 = _mm256_loadu_si256((const __m256i *)w_ptr1);
        __m256i w1_1 = _mm256_loadu_si256((const __m256i *)(w_ptr1 + 32));
        __m256i w0_2 = _mm256_loadu_si256((const __m256i *)w_ptr2);
        __m256i w1_2 = _mm256_loadu_si256((const __m256i *)(w_ptr2 + 32));
        __m256i w0_3 = _mm256_loadu_si256((const __m256i *)w_ptr3);
        __m256i w1_3 = _mm256_loadu_si256((const __m256i *)(w_ptr3 + 32));

        acc0_0 = dpbusd_256(acc0_0, in_vec0, w0_0);
        acc0_1 = dpbusd_256(acc0_1, in_vec1, w0_1);
        acc0_2 = dpbusd_256(acc0_2, in_vec2, w0_2);
        acc0_3 = dpbusd_256(acc0_3, in_vec3, w0_3);

        acc1_0 = dpbusd_256(acc1_0, in_vec0, w1_0);
        acc1_1 = dpbusd_256(acc1_1, in_vec1, w1_1);
        acc1_2 = dpbusd_256(acc1_2, in_vec2, w1_2);
        acc1_3 = dpbusd_256(acc1_3, in_vec3, w1_3);
    }

    for (; i < nnz_count; i++) {
        uint16_t t = nnz_tiles[i];
        __m256i in_vec = _mm256_set1_epi32(in32[t]);
        const int8_t *w_ptr = &l1w_tiled[out_bucket][t][0];
        __m256i w0 = _mm256_loadu_si256((const __m256i *)w_ptr);
        __m256i w1 = _mm256_loadu_si256((const __m256i *)(w_ptr + 32));

        acc0_0 = dpbusd_256(acc0_0, in_vec, w0);
        acc1_0 = dpbusd_256(acc1_0, in_vec, w1);
    }

    __m256i acc0 = _mm256_add_epi32(_mm256_add_epi32(acc0_0, acc0_1), _mm256_add_epi32(acc0_2, acc0_3));
    __m256i acc1 = _mm256_add_epi32(_mm256_add_epi32(acc1_0, acc1_1), _mm256_add_epi32(acc1_2, acc1_3));

    int l1_offset = out_bucket * L2;
    __m256i bias0 = _mm256_loadu_si256((const __m256i *)&weights->l1b[l1_offset]);
    __m256i bias1 = _mm256_loadu_si256((const __m256i *)&weights->l1b[l1_offset + 8]);

    acc0 = _mm256_add_epi32(_mm256_srai_epi32(acc0, 1), bias0);
    acc1 = _mm256_add_epi32(_mm256_srai_epi32(acc1, 1), bias1);

    const __m256i zero256 = _mm256_setzero_si256();
    const __m256i k16384_256 = _mm256_set1_epi32(16384);

    __m256i c0 = _mm256_max_epi32(_mm256_min_epi32(acc0, k16384_256), zero256);
    __m256i c1 = _mm256_max_epi32(_mm256_min_epi32(acc1, k16384_256), zero256);

    __m256i act0 = _mm256_srli_epi32(_mm256_mullo_epi32(c0, c0), 16);
    __m256i act1 = _mm256_srli_epi32(_mm256_mullo_epi32(c1, c1), 16);

    _mm256_storeu_si256((__m256i *)output, act0);
    _mm256_storeu_si256((__m256i *)(output + 8), act1);
}
#else
static inline void propagate_l1_to_l2(const uint8_t *input, const uint16_t *nnz_tiles, int nnz_count, int out_bucket, int32_t *output) {
    int32_t sums[L2] = {0};
    int l1_offset = out_bucket * L2;

    for (int idx = 0; idx < nnz_count; idx++) {
        int t = nnz_tiles[idx];
        for (int k = 0; k < 4; k++) {
            int i = t * 4 + k;
            uint8_t in_val = input[i];
            if (!in_val) continue;

            const int8_t *w_row = &weights->l1w[i][l1_offset];
            for (int j = 0; j < L2; j++) {
                sums[j] += (int32_t)in_val * w_row[j];
            }
        }
    }

    for (int j = 0; j < L2; j++) {
        int32_t sum = (sums[j] >> 1) + weights->l1b[l1_offset + j];
        output[j] = screlu_l1(sum);
    }
}
#endif

// L2 -> L3
static inline void propagate_l2_to_l3(const int32_t *input, int out_bucket, int32_t *output) {
#if defined(USE_AVX512)
    int l3_offset = out_bucket * L3;
    __m512i sum0 = _mm512_loadu_si512((const __m512i *)&weights->l2b[l3_offset]);
    __m512i sum1 = _mm512_loadu_si512((const __m512i *)&weights->l2b[l3_offset + 16]);

    for (int j = 0; j < L2; j++) {
        int32_t act = input[j];
        if (!act) continue;

        __m512i act_vec = _mm512_set1_epi32(act);
        const int32_t *w_row = &weights->l2w[j][l3_offset];

        __m512i w0 = _mm512_loadu_si512((const __m512i *)&w_row[0]);
        __m512i w1 = _mm512_loadu_si512((const __m512i *)&w_row[16]);

        sum0 = _mm512_add_epi32(sum0, _mm512_mullo_epi32(act_vec, w0));
        sum1 = _mm512_add_epi32(sum1, _mm512_mullo_epi32(act_vec, w1));
    }

    const __m512i zero = _mm512_setzero_si512();
    const __m512i k262144 = _mm512_set1_epi32(262144);

    sum0 = _mm512_max_epi32(_mm512_min_epi32(sum0, k262144), zero);
    sum1 = _mm512_max_epi32(_mm512_min_epi32(sum1, k262144), zero);

    _mm512_storeu_si512((__m512i *)&output[0], sum0);
    _mm512_storeu_si512((__m512i *)&output[16], sum1);
#elif defined(USE_AVX2)
    int l3_offset = out_bucket * L3;
    __m256i sum0 = _mm256_loadu_si256((const __m256i *)&weights->l2b[l3_offset + 0]);
    __m256i sum1 = _mm256_loadu_si256((const __m256i *)&weights->l2b[l3_offset + 8]);
    __m256i sum2 = _mm256_loadu_si256((const __m256i *)&weights->l2b[l3_offset + 16]);
    __m256i sum3 = _mm256_loadu_si256((const __m256i *)&weights->l2b[l3_offset + 24]);

    for (int j = 0; j < L2; j++) {
        int32_t act = input[j];
        if (!act) continue;

        __m256i act_vec = _mm256_set1_epi32(act);
        const int32_t *w_row = &weights->l2w[j][l3_offset];

        __m256i w0 = _mm256_loadu_si256((const __m256i *)&w_row[0]);
        __m256i w1 = _mm256_loadu_si256((const __m256i *)&w_row[8]);
        __m256i w2 = _mm256_loadu_si256((const __m256i *)&w_row[16]);
        __m256i w3 = _mm256_loadu_si256((const __m256i *)&w_row[24]);

        sum0 = _mm256_add_epi32(sum0, _mm256_mullo_epi32(act_vec, w0));
        sum1 = _mm256_add_epi32(sum1, _mm256_mullo_epi32(act_vec, w1));
        sum2 = _mm256_add_epi32(sum2, _mm256_mullo_epi32(act_vec, w2));
        sum3 = _mm256_add_epi32(sum3, _mm256_mullo_epi32(act_vec, w3));
    }

    const __m256i zero = _mm256_setzero_si256();
    const __m256i k262144 = _mm256_set1_epi32(262144);

    sum0 = _mm256_max_epi32(_mm256_min_epi32(sum0, k262144), zero);
    sum1 = _mm256_max_epi32(_mm256_min_epi32(sum1, k262144), zero);
    sum2 = _mm256_max_epi32(_mm256_min_epi32(sum2, k262144), zero);
    sum3 = _mm256_max_epi32(_mm256_min_epi32(sum3, k262144), zero);

    _mm256_storeu_si256((__m256i *)&output[0], sum0);
    _mm256_storeu_si256((__m256i *)&output[8], sum1);
    _mm256_storeu_si256((__m256i *)&output[16], sum2);
    _mm256_storeu_si256((__m256i *)&output[24], sum3);
#else
    int64_t sums[L3];
    int l3_offset = out_bucket * L3;

    for (int i = 0; i < L3; i++) {
        sums[i] = weights->l2b[l3_offset + i];
    }

    for (int j = 0; j < L2; j++) {
        int32_t act = input[j];
        if (!act) continue;

        const int32_t *w_row = &weights->l2w[j][l3_offset];
        for (int i = 0; i < L3; i++) {
            sums[i] += (int64_t)act * w_row[i];
        }
    }

    for (int i = 0; i < L3; i++) {
        output[i] = crelu_l3(sums[i]);
    }
#endif
}

// L3 -> Output
static inline int propagate_l3_to_out(const int32_t *input, int out_bucket) {
    int64_t out_sum = weights->l3b[out_bucket];

    for (int i = 0; i < L3; i++) {
        int32_t act = input[i];
        // if (!act) continue;
        out_sum += (int64_t)act * weights->l3w[i][out_bucket];
    }

    return (int)((out_sum * SCALE) / 16777216);
}

static inline void accumulate_threats(const v16u *src, v16u *dst, const int *feats, int count) {
    for (int tile = 0; tile < HIDDEN_VECS; tile += TILE_VECS) {
        v16 regs[TILE_VECS];

        for (int k = 0; k < TILE_VECS; k++)
            regs[k] = src[tile + k]; 

        for (int f = 0; f < count; f++) {
            const v16u *w = (const v16u *)weights->ft_threat_weights[feats[f]];
            for (int k = 0; k < TILE_VECS; k++)
                regs[k] += w[tile + k];
        }

        for (int k = 0; k < TILE_VECS; k++)
            dst[tile + k] = regs[k]; 
    }
}

void add_all_threat_inputs(const board *pos, const v16u *src_white, const v16u *src_black, v16u *dst_white, v16u *dst_black) {
    int w_feats[256], b_feats[256];
    int w_count = 0, b_count = 0;

    int w_ksq = getLS1BIndex(pos->bitboards[K]);
    int b_ksq = getLS1BIndex(pos->bitboards[k]);

    int w_flip_mask = ((w_ksq % 8) > 3) ? 7 : 0;
    int b_flip_mask = (((b_ksq % 8) > 3) ? 7 : 0) ^ 56;

    U64 occ = pos->occupancies[both];

    for (int piece = P; piece <= q; piece++) {
        if (piece == K || piece == k) continue;

        U64 pieces = pos->bitboards[piece];
        if (!pieces) continue;

        int base_piece = piece % 6;
        int max_geo = ti_max_geo[base_piece];
        int type_offset = ti_type_offset[base_piece];
        const int (*const geo_tab)[64] = ti_geo[base_piece];

        while (pieces) {
            int sq = getLS1BIndex(pieces);
            popBit(pieces, sq);

            U64 attacks = 0;
            switch(piece) {
                case P: attacks = getPawnAttacks(0, sq); break;
                case p: attacks = getPawnAttacks(1, sq); break;
                case N: case n: attacks = getKnightAttacks(sq); break;
                case B: case b: attacks = getBishopAttacks(sq, occ); break;
                case R: case r: attacks = getRookAttacks(sq, occ); break;
                case Q: case q: attacks = getQueenAttacks(sq, occ); break;
            }
            attacks &= occ;

            while (attacks) {
                int target_sq = getLS1BIndex(attacks);
                popBit(attacks, target_sq);

                int target_piece = pos->mailbox[target_sq];
                if (target_piece >= 12) continue;

                int w_rel_target = target_piece;
                int w_target_id = ti_target_ids[base_piece][w_rel_target];
                if (w_target_id != -1) {
                    int w_mapped_sq = sq ^ w_flip_mask;
                    int w_mapped_target = target_sq ^ w_flip_mask;

                    if (!(base_piece > 0 && ((w_rel_target % 6) == base_piece) && ((w_mapped_target ^ 56) > (w_mapped_sq ^ 56)))) {
                        int geo = geo_tab[w_mapped_sq][w_mapped_target];
                        if (geo != -1) {
                            int offset = (piece >= 6) ? BLACK_TI_SIZE : 0;
                            int feat = offset + type_offset + (w_target_id * max_geo) + geo;
                            w_feats[w_count++] = feat;  
                        }
                    }
                }

                int b_rel_target = (target_piece + 6) % 12;
                int b_target_id = ti_target_ids[base_piece][b_rel_target];
                if (b_target_id != -1) {
                    int b_mapped_sq = sq ^ b_flip_mask;
                    int b_mapped_target = target_sq ^ b_flip_mask;

                    if (!(base_piece > 0 && ((b_rel_target % 6) == base_piece) && ((b_mapped_target ^ 56) > (b_mapped_sq ^ 56)))) {
                        int geo = geo_tab[b_mapped_sq][b_mapped_target];
                        if (geo != -1) {
                            int offset = (piece < 6) ? BLACK_TI_SIZE : 0;
                            int feat = offset + type_offset + (b_target_id * max_geo) + geo;
                            b_feats[b_count++] = feat;
                        }
                    }
                }                         
            }
        }
    }
    accumulate_threats(src_white, dst_white, w_feats, w_count);
    accumulate_threats(src_black, dst_black, b_feats, b_count);
}

void nnue_refresh_threat_accumulator(board *pos) {
    static const v16u zero[HIDDEN_VECS] = {0};
    int ply = pos->accum_ply < (maxPly + 1) ? pos->accum_ply : (maxPly + 1);
    add_all_threat_inputs(pos, zero, zero,
                          (v16u *)pos->threat_accum_white[ply],
                          (v16u *)pos->threat_accum_black[ply]);
}

static inline void accumulate_pawn_pawn(v16u *accum, const int *feats, int count) {
    for (int tile = 0; tile < HIDDEN_VECS; tile += TILE_VECS) {
        v16 regs[TILE_VECS];

        for (int k = 0; k < TILE_VECS; k++)
            regs[k] = accum[tile + k];

        for (int f = 0; f < count; f++) {
            const v16u *w = (const v16u *)weights->ft_pp_weights[feats[f]];
            for (int k = 0; k < TILE_VECS; k++)
                regs[k] += w[tile + k];
        }

        for (int k = 0; k < TILE_VECS; k++)
            accum[tile + k] = regs[k];
    }
}

int nnue_evaluate_pos(board *pos) {
    int ply = pos->accum_ply < (maxPly + 1) ? pos->accum_ply : (maxPly + 1);
    const int16_t *stm_h  = (const int16_t *)((pos->side == white) ? pos->accum_white[ply] : pos->accum_black[ply]);
    const int16_t *nstm_h = (const int16_t *)((pos->side == white) ? pos->accum_black[ply] : pos->accum_white[ply]);

    __attribute__((aligned(64))) int16_t pp_white[L1];
    __attribute__((aligned(64))) int16_t pp_black[L1];
    memcpy(pp_white, pos->threat_accum_white[ply], L1 * sizeof(int16_t));
    memcpy(pp_black, pos->threat_accum_black[ply], L1 * sizeof(int16_t));

    int w_pp_feats[MAX_ACTIVE_PAWN_PAIRS], b_pp_feats[MAX_ACTIVE_PAWN_PAIRS];
    int w_pp_count = 0, b_pp_count = 0;
    get_all_pawn_pawn_features(pos, w_pp_feats, &w_pp_count, b_pp_feats, &b_pp_count);
    accumulate_pawn_pawn((v16u *)pp_white, w_pp_feats, w_pp_count);
    accumulate_pawn_pawn((v16u *)pp_black, b_pp_feats, b_pp_count);

    const int16_t *stm_t  = (pos->side == white) ? pp_white : pp_black;
    const int16_t *nstm_t = (pos->side == white) ? pp_black : pp_white;

    int piece_count = countBits(pos->occupancies[both]);
    int out_bucket = (piece_count - 2) / 4;
    if (out_bucket < 0) out_bucket = 0;
    if (out_bucket > OUTPUT_BUCKETS - 1) out_bucket = OUTPUT_BUCKETS - 1;

   __attribute__((aligned(64))) uint8_t l1_out[2 * L1];
    uint16_t nnz_tiles[528];
    int32_t l2_out[L2];
    int32_t l3_out[L3];

    propagate_l0_to_l1(stm_h, stm_t, nstm_h, nstm_t, l1_out);
    int nnz_count = find_nonzero_indices(l1_out, nnz_tiles);
    propagate_l1_to_l2(l1_out, nnz_tiles, nnz_count, out_bucket, l2_out);
    propagate_l2_to_l3(l2_out, out_bucket, l3_out);
    return propagate_l3_to_out(l3_out, out_bucket);
}

void nnue_update_finny(ThreadData *t, board *pos, int side, int ply) {
    int king_sq = (side == white) ? getLS1BIndex(pos->bitboards[K]) : getLS1BIndex(pos->bitboards[k]);

    int bucket = king_bucket(side, king_sq);
    int mirrored = (king_sq % 8) > 3 ? 1 : 0;

    FinnyEntry *entry = &t->finny_table[side][bucket][mirrored];
    memcpy(side == white ? pos->accum_white[ply] : pos->accum_black[ply], entry->accum, HIDDEN_SIZE * sizeof(int16_t));
    
    for (int piece = P; piece <= k; piece++) {
        U64 bitboard = pos->bitboards[piece];
        if (bitboard != entry->bitboard[piece]) {
            U64 diff = bitboard & (~entry->bitboard[piece]);
            while (diff) {
                int square = getLS1BIndex(diff);

                if (side == white) {
                    nnue_add_feature_white(pos, ply, piece, square);
                } else {
                    nnue_add_feature_black(pos, ply, piece, square);
                }

                diff &= diff - 1;
            }

            diff = (~bitboard) & entry->bitboard[piece];
            while (diff) {
                int square = getLS1BIndex(diff);

                if (side == white) {
                    nnue_sub_feature_white(pos, ply, piece, square);
                } else {
                    nnue_sub_feature_black(pos, ply, piece, square);
                }

                diff &= diff - 1;
            }
            entry->bitboard[piece] = bitboard;
        }
    }

    memcpy(entry->accum, side == white ? pos->accum_white[ply] : pos->accum_black[ply], HIDDEN_SIZE * sizeof(int16_t));
    memcpy(entry->bitboard, pos->bitboards, sizeof(uint64_t) * 12);
}

void reset_finny_table(void) {
    for (int i = 0; i < thread_pool.thread_count; i++) {
        for (int side = 0; side < 2; side++) {
            for (int bucket = 0; bucket < INPUT_BUCKETS; bucket++) {
                for (int mirrored = 0; mirrored < 2; mirrored++) {
                    FinnyEntry *entry = &thread_pool.threads[i]->finny_table[side][bucket][mirrored];
                    memset(entry->bitboard, 0, sizeof(uint64_t) * 12);
                    memcpy(entry->accum, weights->ftb, sizeof(int16_t) * HIDDEN_SIZE);
                }
            }
        }   
    }    
}
