#ifndef AST_BTREE_H
#define AST_BTREE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define BTREE_ORDER 16
#define BTREE_MAX   (BTREE_ORDER * 2) /* 32 */
#define NODE_NONE   0u
#define LINE_NONE   UINT32_MAX

typedef uint32_t NodeId;
typedef uint32_t LineId;

typedef enum {
    NODE_LEAF     = 1,
    NODE_INTERNAL = 2,
    NODE_BLOCK    = 3
} NodeKind;

typedef enum {
    ITEM_LINE  = 0,
    ITEM_BLOCK = 1
} ItemKind;

typedef enum {
    PARSE_BRACES = 0,
    PARSE_INDENT = 1
} ParseMode;

typedef struct {
    uint32_t byte_off;
    uint32_t byte_len;    /* includes trailing newline if present */
    uint16_t indent;      /* leading whitespace columns (space=1, tab=4) */
    uint16_t trim_off;    /* offset from byte_off to first non-ws byte */
    uint32_t trim_len;    /* trimmed length (no leading ws, no trailing \r\n) */
    uint64_t exact_hash;  /* hash of raw src[byte_off .. +byte_len] */
    uint64_t norm_hash;   /* hash of trimmed src[byte_off+trim_off .. +trim_len] */
} LineRec;

typedef struct {
    uint8_t  kind;        /* ITEM_LINE or ITEM_BLOCK */
    uint32_t id;          /* LineId or NodeId(NODE_BLOCK) */
} LeafItem;

typedef struct {
    uint8_t  kind;        /* NodeKind */
    uint8_t  count;       /* active items (leaf) or children (internal) */
    uint16_t depth;       /* nesting depth (block) or tree height (0 = leaf) */
    uint32_t total_lines; /* order-statistic line count */
    uint32_t total_bytes; /* total raw byte count */
    uint64_t exact_hash;  /* bottom-up exact Merkle hash */
    uint64_t norm_hash;   /* indentation-invariant Merkle hash */
    NodeId   parent;      /* parent node id (NODE_NONE for root block) */
    union {
        struct {
            LeafItem items[BTREE_MAX];
            NodeId   prev_leaf;
            NodeId   next_leaf;
        } leaf;
        struct {
            NodeId   children[BTREE_MAX];
            uint32_t child_lines[BTREE_MAX];
        } internal;
        struct {
            NodeId   body_root;   /* B-tree root (NODE_LEAF or NODE_INTERNAL) */
            LineId   open_line;   /* header line (e.g. `void f() {`) or LINE_NONE */
            LineId   close_line;  /* footer line (e.g. `}`) or LINE_NONE */
            uint16_t base_indent;
            int16_t  lazy_indent; /* reserved for O(1) move re-indentation */
        } block;
    } u;
} AstNode;

typedef struct {
    const char *src;
    size_t      src_len;
    LineRec    *lines;
    uint32_t    line_cnt;
    uint32_t    line_cap;
    AstNode    *nodes;    /* arena: nodes[0] is reserved NODE_NONE */
    uint32_t    node_cnt;
    uint32_t    node_cap;
    NodeId      root_block;
} AstTree;

uint64_t  ast_hash_bytes(const char *data, size_t len);
ParseMode ast_detect_mode(const char *path);
bool      ast_parse(AstTree *t, const char *buf, size_t len, ParseMode mode);
void     ast_free(AstTree *t);
LineId   ast_find_line(const AstTree *t, NodeId block_id, uint32_t line_idx);
NodeId   ast_first_leaf(const AstTree *t, NodeId block_id);
void     ast_recompute_hashes(AstTree *t, NodeId node_id);
bool     ast_emit(const AstTree *t, FILE *out);
void     ast_dump(const AstTree *t, FILE *out);

#endif /* AST_BTREE_H */
