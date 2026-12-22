#ifndef RENAME_H
#define RENAME_H

#include "ast.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t base_lo;
    uint32_t base_hi;
    uint32_t dst_file;
    uint32_t dst_lo;
    uint32_t dst_hi;
    int16_t  delta_indent;
    uint32_t matched;
} RenameSeg;

typedef struct {
    char    *old_id;
    char    *new_id;
    uint32_t count;
} RenamePair;

typedef struct {
    RenamePair *items;
    uint32_t    cnt;
    uint32_t    cap;
    bool        ambiguous;
} RenameMap;

uint64_t rename_alpha_hash(const char *s, size_t n);

bool rename_find_blocks(const AstTree *base_t, uint32_t b_lo, uint32_t b_hi,
                        const AstTree *dst_trees, uint32_t dst_cnt,
                        uint32_t exclude_file,
                        RenameSeg **out_segs, uint32_t *out_cnt);

bool rename_extract_map(const AstTree *base_t, uint32_t b_lo, uint32_t b_hi,
                        const AstTree *dst_t, uint32_t d_lo, uint32_t d_hi,
                        RenameMap *out);

bool rename_maps_consistent(const RenameMap *a, const RenameMap *b);

void rename_map_free(RenameMap *rm);

bool rename_rewrite_text(const char *src, size_t len, const RenameMap *rm,
                         char **out_buf, size_t *out_len);

#endif
