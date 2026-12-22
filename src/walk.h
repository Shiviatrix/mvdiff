#ifndef WALK_H
#define WALK_H

#include "rename.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    WALK_START      = 0,
    WALK_KEEP       = 1,
    WALK_MOVE       = 2,
    WALK_CROSS_FILE = 3,
    WALK_RENAME     = 4,
    WALK_REINDENT   = 5,
    WALK_SPLIT      = 6,
    WALK_BROKEN     = 7
} WalkEventKind;

typedef struct {
    char          commit[64];
    char          subject[128];
    char          path[512];
    uint32_t      lo;
    uint32_t      hi;
    int16_t       delta_indent;
    uint32_t      rename_cnt;
    WalkEventKind kind;
    char          detail[128];
} WalkHop;

typedef struct {
    char      dst_path[512];
    uint32_t  dst_lo;
    uint32_t  dst_hi;
    uint32_t  src_trim_lo;
    uint32_t  src_trim_hi;
    int32_t   total_indent;
    RenameMap composed_rm;
    WalkHop  *hops;
    uint32_t  hop_cnt;
    uint32_t  hop_cap;
    bool      ok;
    bool      broken;
    char      broken_commit[64];
    char      broken_reason[128];
} WalkResult;

void walk_result_free(WalkResult *wr);

bool walk_compose_renames(RenameMap *cur, const RenameMap *hop);

bool walk_trace_block(const char *start_ref, const char *end_ref,
                      const char *path, uint32_t lo, uint32_t hi,
                      WalkResult *out);

int cmd_trace(int argc, char **argv);
int cmd_backport(int argc, char **argv);

#endif
