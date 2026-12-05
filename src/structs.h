//
// Created by erena on 13.09.2024.
//
#pragma once

#ifndef POTENTIAL_STRUCTS_H
#define POTENTIAL_STRUCTS_H

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <pthread.h>

#include "simd.h"

#ifndef U64
#define U64 unsigned long long
#endif

#define Move uint16_t

#define maxPly 256
#define MAX_THREADS 512

#define HIDDEN_SIZE 384
#define HIDDEN_VECS (HIDDEN_SIZE / (int)VEC_ELEMENTS(int16_t))


typedef struct {
    // PSQT accumulator for white and black
    v16u accum_white[HIDDEN_VECS];
    v16u accum_black[HIDDEN_VECS];

    // Threat accumulator for white and black
    v16u threat_accum_white[HIDDEN_VECS];
    v16u threat_accum_black[HIDDEN_VECS];    

    uint8_t  white_king_sq;
    uint8_t  black_king_sq;
    uint8_t  white_bucket;
    uint8_t  black_bucket;

    uint16_t move;

    bool dirty;
    bool is_full_refresh;
    bool side;

    uint8_t mailbox[64];
    U64 bitboards[12];

} lazy_accumulator;

// Finny Table entries
typedef struct {
    int16_t  accum[HIDDEN_SIZE];   // the last computed accumulator for this bucket    
    uint64_t bitboard[12];         // the last known piece positions for this bucket    
} FinnyEntry;

typedef struct  {
    uint64_t pawnThreats;
    uint64_t knightThreats;
    uint64_t bishopThreats;
    uint64_t rookThreats;
    uint64_t queenThreats;
    uint64_t kingThreats;
    uint64_t stmThreats[2];    
} threats;

typedef union {
    struct {
        U64 hashKey;
        U64 pawnKey;
        U64 minorKey;
        U64 majorKey;
        U64 whiteNonPawnKey;
        U64 blackNonPawnKey;
    };
    U64 raw[6];
} ZobristInfo;

typedef struct {
    U64 bitboards[12];
    U64 occupancies[3];
    union {
        ZobristInfo zinfo;
        struct {
            U64 hashKey;
            U64 pawnKey;
            U64 minorKey;
            U64 majorKey;
            U64 whiteNonPawnKey;
            U64 blackNonPawnKey;
        };
    };
    uint8_t mailbox[64];
    int side;
    int castle;
    int enpassant;
    int fifty;
    int full_moves;
    int phase_score;

    int64_t psqt_score;

    U64 pinned[2];
    //U64 check_squares[4];
    threats pieceThreats;

    int ply;
    int seldepth;
    uint8_t rootDepth;
    int nmpPly;

    U64 repetitionTable[1000];
    int repetitionIndex;

    int pvLength[maxPly];
    int pvTable[maxPly][maxPly];

    bool benchmark;    

    int gamePhase;    
} board;

struct copyposition {
    U64 bitboards[12];
    U64 occupancies[3];
    union {
        ZobristInfo zinfo;
        struct {
            U64 hashKey;
            U64 pawnKey;
            U64 minorKey;
            U64 majorKey;
            U64 whiteNonPawnKey;
            U64 blackNonPawnKey;
        };
    };
    uint8_t mailbox[64];
    int side;
    int castle;
    int enpassant;
    int fifty;
    int full_moves;
    int phase_score;
    int64_t psqt_score;

    U64 pinned[2];
    threats pieceThreats;    
};

// transposition table data structure
typedef struct {
    uint64_t hashKey;    // "almost" unique chess position identifier
    uint16_t bestMove;        // best move from the search
    int16_t score;       // score (alpha/beta/PV)
    int16_t static_eval;
    uint8_t depth;       // current search depth
    uint8_t flag;        // flag the type of node (fail-high(score >= beta)/fail-low(score < alpha))
    bool ttPv;           // tt was pv node or not
} tt;                    // transposition table (TT aka hash table)


// move list structure
typedef struct {
    // moves
    uint16_t moves[256];

    // move count
    int count;
} moves;

typedef struct my_time_tag {
    // exit from engine flag
    int quit;
    // UCI "movestogo" command moves counter
    int movestogo;

    // UCI "movetime" command time counter
    int movetime;

    // UCI "time" command holder (ms)
    int time;

    // UCI "inc" command's time increment holder
    int inc;

    // UCI "starttime" command time holder
    int starttime;

    int softLimit;

    int hardLimit;

    uint64_t startTime;

    uint32_t baseSoft;

    uint32_t maxTime;
    
    uint32_t node_limit;
    bool isNodeLimit;

    // UCI "stoptime" command time holder
    int stoptime;

    // variable to flag time control availability
    int timeset;

    // variable to flag when the time is up
    int stopped;
} my_time;

typedef struct  {
    char *fen;
    uint16_t move;
    int score;
} see;

typedef struct {
    char str[128]; // FEN string    
} FenString;

typedef struct {
    uint64_t check_mask[6];
    uint8_t valid;
} check_info_t;

typedef struct {
    int cutoff_count;
    int staticEval;
    uint16_t singular_move;
    uint16_t nmp_refutation_move;
    uint16_t move;
    uint16_t piece;
} SearchStack;

typedef struct {
    // pawnHistory [pawnKey][piece][to]
    int16_t (*pawnHistory)[12][64];
    int pawn_history_mask;

    // continuationCorrectionHistory 4D array
    int16_t contCorrhist[12][64][12][64];

    // pawn correction history [side to move]
    int16_t *pawn_corrhist[2];

    // minor correction history [side to move]
    int16_t *minor_corrhist[2];

    // major correction history [side to move]
    int16_t *major_corrhist[2];

    // non pawn correction history [side to move]
    int16_t *non_pawn_corrhist[2][2];
    
    // continuationHistory[previousPiece][previousTargetSq][currentPiece][currentTargetSq]
    int16_t continuationHistory[12][64][12][64];

    int corrhist_mask;
} SharedHistory;

typedef struct {
    // quietHistory[side to move][fromSquare][toSquare][threatSource][threatTarget]
    int16_t (*quietHistory)[64][64][2][2];

    // captureHistory [piece][toSquare][capturedPiece]
    int16_t (*captureHistory)[64][13];
} SearchData;

typedef struct {
    _Atomic uint64_t nodes_searched;
    int16_t seldepth;
    int16_t rootDepth;
    int score;
    int depthCompleted;
    _Atomic bool stopped;
} SearchInfo;

typedef struct {
    int16_t id;
    pthread_t native_handle;
    SearchInfo search_i;
    SearchData search_d;
    SharedHistory *shared_history;
    board pos;
    SearchStack ss_base[maxPly + 20];  // 20 = STACK_SAFETY_MARGIN
    SearchStack *ss;                   // points to ss_base + STACK_OFFSET (10)
    int search_depth;                  // depth for this thread's search
    my_time *time;                     // pointer to shared time control
    int generation;
    FinnyEntry finny_table[2][4][2];               // [stm][bucket][mirrored]
    lazy_accumulator lazy_accum[maxPly + 2];       // lazy accumulator for accumulator updates
    int accum_ply;
} ThreadData;

typedef struct {
    ThreadData *threads[MAX_THREADS];
    int thread_count;

    SharedHistory **shared_histories;
    int shared_history_count;

    _Atomic bool stop;    
    board root_pos;

    pthread_mutex_t mutex;
    pthread_cond_t  start_cond;
    pthread_cond_t  done_cond;
    int helpers_running;
    bool threads_alive;
    int search_generation;
} ThreadPool;

typedef struct {
    uint8_t CURRENT_STAGE;
    uint16_t tt_move;
    int index;
    int good_noisy_index;
    int bad_noisy_index;
    int quiet_index;
    moves good_noisy;
    moves bad_noisy;
    moves quiet;
} MovePicker;

typedef struct {
    size_t id;
    size_t chunk_size;
    pthread_t thread;
} tt_clear_thread;

#endif //POTENTIAL_STRUCTS_H
