#ifndef MERGE_DIRS_H
#define MERGE_DIRS_H

#include "multi.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char    *path;
    char    *content;
    size_t   len;
    uint32_t conflicts;
    bool     deleted;
} MergedFile;

typedef struct {
    MergedFile *files;
    uint32_t    file_cnt;
    uint32_t    file_cap;
    uint32_t    total_conflicts;
    uint32_t    cross_file_merges;
    uint32_t    dual_move_conflicts;
} MultiMergeResult;

bool ast_merge_multifile(const FileInput *base_files, uint32_t base_cnt,
                         const FileInput *ours_files, uint32_t ours_cnt,
                         const FileInput *theirs_files, uint32_t theirs_cnt,
                         MultiMergeResult *out);
void multi_merge_free(MultiMergeResult *r);

#endif /* MERGE_DIRS_H */
