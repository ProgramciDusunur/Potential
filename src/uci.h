//
// Created by erena on 3.07.2024.
//

#pragma once

#include "structs.h"

#include <string.h>
#include <stdio.h>
#include "move.h"
#include "timeman.h"
#include "search.h"
#include "fen.h"
#include "bench.h"
#include <inttypes.h>
#include "generate_fen.h"
#include "magic.h"
#include "threads.h"

extern bool uci_minimal;


#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

void uciProtocol(int argc, char *argv[], board *position, my_time *time_ctrl);
void check_node_limit(my_time* time, ThreadData* t);
uint16_t parse_move(char *move_string, board* position);
void parse_position(char *command, board* position, ThreadData *t);
void goCommand(char *command, ThreadData *t, board* root_pos, my_time* time);
void printMoveList(moves *moveList);
int areSubStringsEqual(char *command, char *uciCommand, int stringSize);
void read_input(my_time* time, board* pos);
void communicate(my_time* time, board *pos);
