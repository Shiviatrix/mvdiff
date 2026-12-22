#ifndef PATCH_APPLY_H
#define PATCH_APPLY_H

#include "diff.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    PATCH_KEEP   = 0,
    PATCH_MOVE   = 1,
    PATCH_DELETE = 2,
    PATCH_INSERT = 3
} PatchOpKind;

typedef struct {
    uint32_t old_off;
    uint32_t old_len;
    uint32_t new_off;
    uint32_t new_len;
    char    *old_text;
    size_t   old_text_len;
    char    *new_text;
    size_t   new_text_len;
} PatchInnerEdit;

typedef struct {
    PatchOpKind kind;
    uint32_t    old_start;
    uint32_t    old_len;
    uint32_t    new_start;
    uint32_t    new_len;
    int16_t     delta_indent;
    uint64_t    block_norm_hash;
    uint64_t    sub_hashes[4];
    uint32_t    sub_lens[4];
    uint64_t    sub_first_line[4];
    uint64_t    dst_prev_hash;     /* dst neighbor hashes for MOVE/INSERT/DELETE */
    uint64_t    dst_next_hash;
    char       *delete_text;       /* raw bytes for PATCH_DELETE (reverse + drifted) */
    size_t      delete_len;
    char       *insert_text;       /* raw bytes for PATCH_INSERT */
    size_t      insert_len;
    uint32_t    inner_start;
    uint32_t    inner_cnt;
} PatchOp;

typedef struct {
    uint32_t        old_line_cnt;
    uint64_t        old_file_hash;
    uint32_t        new_line_cnt;
    uint64_t        new_file_hash;
    PatchOp        *ops;
    uint32_t        op_cnt;
    uint32_t        op_cap;
    PatchInnerEdit *inners;
    uint32_t        inner_cnt;
    uint32_t        inner_cap;
} MovePatch;

bool patch_build(const AstTree *old_t, const AstTree *new_t,
                 const DiffResult *diff, MovePatch *out);
void patch_free(MovePatch *p);
bool patch_serialize(const MovePatch *p, FILE *out);
bool patch_parse(const char *buf, size_t len, MovePatch *out);
bool patch_apply_exact(const AstTree *old_t, const MovePatch *p, FILE *out);
bool patch_apply_reverse(const AstTree *new_t, const MovePatch *p, FILE *out);

#endif /* PATCH_APPLY_H */
