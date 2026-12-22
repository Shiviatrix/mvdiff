#ifndef DIFF_MATCH_H
#define DIFF_MATCH_H

#include "ast.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    DIFF_KEEP   = 0,
    DIFF_MOVE   = 1,
    DIFF_DELETE = 2,
    DIFF_INSERT = 3
} DiffOpKind;

/* Block-local edit inside a DIFF_KEEP or DIFF_MOVE block */
typedef struct {
    uint32_t old_off;
    uint32_t old_len;
    uint32_t new_off;
    uint32_t new_len;
} InnerEdit;

typedef struct {
    DiffOpKind kind;
    uint32_t   old_start;
    uint32_t   old_len;
    uint32_t   new_start;
    uint32_t   new_len;
    int16_t    delta_indent;  /* new_indent - old_indent (first non-blank line) */
    uint32_t   matched_lines; /* exact norm_hash-matching lines in this op */
    uint32_t   inner_start;   /* index into DiffResult.inners */
    uint32_t   inner_cnt;     /* number of InnerEdit records */
} DiffOp;

typedef struct {
    DiffOp    *ops;
    uint32_t   op_cnt;
    uint32_t   op_cap;
    InnerEdit *inners;
    uint32_t   inner_cnt;
    uint32_t   inner_cap;
    uint32_t   moved_lines;
    uint32_t   kept_lines;
    uint32_t   inserted_lines;
    uint32_t   deleted_lines;
} DiffResult;

bool ast_diff(const AstTree *old_t, const AstTree *new_t, DiffResult *out);
void diff_result_free(DiffResult *res);
void diff_result_dump(const DiffResult *res, FILE *out);

#endif /* DIFF_MATCH_H */
