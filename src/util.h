#ifndef UTIL_H
#define UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

typedef enum {
    COLOR_AUTO = 0,
    COLOR_ALWAYS,
    COLOR_NEVER
} ColorMode;

typedef struct {
    FILE *fp;
    pid_t pid;
    bool  active;
} pager_t;

typedef struct {
    char  *p;
    size_t n;
    size_t cap;
} sbuf_t;

typedef struct {
    char   **v;
    uint32_t cnt;
    uint32_t cap;
} svec_t;

bool sb_cat(sbuf_t *b, const char *s, size_t n);
void sb_free(sbuf_t *b);

bool sv_add(svec_t *sv, const char *s, size_t n);
bool sv_has(const svec_t *sv, const char *s);
void sv_free(svec_t *sv);

bool is_ws(char c);
bool is_bin(const char *buf, size_t len);
bool is_junk_line(const char *s, size_t n);
bool is_code_kw(const char *s, size_t n);

char *grab_file(const char *path, size_t *out_len);
bool  dump_file(const char *path, const char *data, size_t len);
bool  mk_dirs(const char *dir);
bool  mk_parent(const char *file_path);

int spawn_cap_raw(char *const argv[], char **out_buf, size_t *out_len, bool quiet_err);

bool parse_color_arg(const char *arg, ColorMode *cm);
bool want_color(ColorMode cm, bool is_tty);
void pager_open(pager_t *pg, bool no_pager);
void pager_close(pager_t *pg);

#endif
