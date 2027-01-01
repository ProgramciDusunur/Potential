#ifndef POTENTIAL_NNUE_H
#define POTENTIAL_NNUE_H

#include <stdbool.h>
#include "structs.h"
#include "board_constants.h"
#include "threads.h"
#include "threats.h"
#include "threat_geo.h"
#include "pawn_pawn.h"

/* Quantization Constants */

// L0 -> L1 quantization
#define Q0 255
// L1 -> L2 quantization
#define Q1 128
// L2 -> L3 quantization
#define Q2 64

// Hidden Layer 1 Size
#define L1 384
// Hidden Layer 2 Size
#define L2 16
// Hidden Layer 3 Size
#define L3 32


#define OUTPUT_BUCKETS 8
#define INPUT_BUCKETS 16

#define SCALE 382

struct Weights {
    int16_t ftw[INPUT_BUCKETS][12][64][L1];           // (feature weights)
    int16_t ft_threat_weights[THREAT_INPUTS][L1];     // (threat weights)
    int16_t ftb[L1];                                  // (feature bias)
    int16_t ft_pp_weights[PAWN_PAWN_INPUTS][L1];      // (pawn-pawn weights)
    int8_t  l1w[2 * L1][OUTPUT_BUCKETS * L2];         // (layer 1 weights)
    int32_t l1b[OUTPUT_BUCKETS * L2];                 // (layer 1 bias)
    int32_t l2w[L2][OUTPUT_BUCKETS * L3];             // (layer 2 weights)
    int32_t l2b[OUTPUT_BUCKETS * L3];                 // (layer 2 bias)
    int32_t l3w[L3][OUTPUT_BUCKETS];                  // (layer 3 weights)
    int32_t l3b[OUTPUT_BUCKETS];                      // (layer 3 bias)
};

int king_bucket(int perspective, int square);
void get_features(board *pos, int piece, int square, const v16u **w_feat, const v16u **b_feat);
void init_nnue(void);

void reset_finny_table(void);
void nnue_update_finny(ThreadData *t, board *pos, int side, int ply);

int nnue_evaluate_pos(board *pos);
void test_nnue_indicies(board *pos);
void add_all_threat_inputs(const board *pos, const v16u *src_white, const v16u *src_black, v16u *dst_white, v16u *dst_black);

extern const struct Weights *const weights;

void nnue_add_feature(board *pos, int ply, int piece, int square);
void nnue_remove_feature(board *pos, int ply, int piece, int square);
void nnue_refresh_accumulator(board *pos);
void nnue_refresh_threat_accumulator(board *pos);


void nnue_update_add_sub(board *pos, int prev_ply, int cur_ply, int add_piece, int add_sq, int sub_piece, int sub_sq);
void nnue_update_add_sub_sub(board *pos, int prev_ply, int cur_ply, int add_piece, int add_sq, int sub1_piece, int sub1_sq, int sub2_piece, int sub2_sq);
void nnue_update_add_add_sub_sub(board *pos, int prev_ply, int cur_ply, int add1_piece, int add1_sq, int add2_piece, int add2_sq, int sub1_piece, int sub1_sq, int sub2_piece, int sub2_sq);

#endif
 //POTENTIAL_NNUE_H
