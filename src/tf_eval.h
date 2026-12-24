#ifndef POTENTIAL_TF_EVAL_H
#define POTENTIAL_TF_EVAL_H

#include "structs.h"

#ifdef USE_TRANSFORMER
int  tf_init(const char *path);
int  tf_evaluate_pos(const board *pos);
void tf_free(void);
#endif

#endif // POTENTIAL_TF_EVAL_H
