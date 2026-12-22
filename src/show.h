#ifndef SHOW_DIFF_H
#define SHOW_DIFF_H

#include "diff.h"

#include <stdbool.h>
#include <stdio.h>

bool mvdiff_show(const AstTree *old_t, const AstTree *new_t,
                 const DiffResult *diff,
                 const char *old_name, const char *new_name,
                 bool use_color, bool interactive, FILE *out);

#endif /* SHOW_DIFF_H */
