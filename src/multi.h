#ifndef MULTIFILE_H
#define MULTIFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *name;
    const char *data;
    size_t      len;
} FileInput;

typedef struct {
    uint32_t old_file;
    uint32_t old_line;
    uint32_t old_len;
    uint32_t new_file;
    uint32_t new_line;
    uint32_t new_len;
    int16_t  delta_indent;
    uint32_t matched_lines;
    uint32_t inner_cnt;
} CrossFileMove;

bool ast_diff_multifile(const FileInput *old_files, uint32_t old_cnt,
                        const FileInput *new_files, uint32_t new_cnt,
                        CrossFileMove **out_moves, uint32_t *out_cnt);

#endif /* MULTIFILE_H */
