#ifndef MERGE3_H
#define MERGE3_H

#include "ast.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    uint32_t conflicts;
    uint32_t auto_merged_moves;
    uint32_t auto_merged_edits;
} MergeResult;

bool ast_merge3(const AstTree *base_t, const AstTree *ours_t,
                const AstTree *theirs_t, FILE *out, MergeResult *stats);

#endif /* MERGE3_H */
