/*
 * BurntSushi/rebar KLV Protocol Runner for ByteVerity Stream-Search v2.0 (MIT License).
 *
 * Reads standard rebar Key-Length-Value (key:len:value\n) frames from stdin and emits
 * standard rebar `<nanos>,<count>\n` timing samples on stdout.
 *
 * Supported standard rebar models (strictly single-threaded):
 *   - `count`:   Non-overlapping LeftmostFirst match count across chunked streaming scans.
 *   - `compile`: Compilation latency followed by untimed verification scan of `haystack`.
 *
 * Documented ByteVerity extension (non-standard, kept outside upstream rebar definitions):
 *   - `dynamic-lifecycle`: Interleaved streaming scan + live O(1) rule add/remove.
 *
 * Semantic discipline:
 *   - Explicitly parses and rejects `unicode=true`, `case-insensitive=true`, unknown models,
 *     malformed booleans/numbers/KLV frames, and multi-thread partition requests on standard
 *     rebar models.
 *   - Accepts only fixed-width byte-oriented patterns whose exact non-overlapping LeftmostFirst
 *     spans `(end_offset - width, end_offset, rule_id)` are mathematically determined by the
 *     public SDK callback `(rule_id, end_offset)`. Variable-width regexes (quantifiers,
 *     unequal-width alternations, etc.) and unsupported regex syntax fail closed (exit != 0).
 *
 * Links ONLY against the public 9-symbol C99 header `fp_stream_sdk.h` and stripped portable
 * x86-64-v3 `libfp_stream_v3.so` (ZMM=0, GLIBC <= 2.38).
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fp_stream_sdk.h"

typedef struct {
    char    *raw;
    size_t   raw_len;
    char    *compiled;
    size_t   compiled_len;
    uint32_t rule_flag;     /* FP_RULE_LITERAL (0) or FP_RULE_REGEX (1) */
    uint64_t fixed_width;   /* Exact constant match width in bytes (> 0) */
} pat_spec_t;

typedef struct {
    char       *name;
    char       *model;
    int         has_model;
    int         has_haystack;
    int         unicode;
    int         case_insensitive;
    int         explicit_literal_mode;
    pat_spec_t *patterns;
    size_t      n_patterns;
    size_t      cap_patterns;
    uint8_t    *haystack;
    size_t      haystack_len;
    uint64_t    max_iters;
    uint64_t    max_warmup_iters;
    uint64_t    max_time_ns;
    uint64_t    max_warmup_time_ns;
    size_t      chunk_bytes;
    uint64_t    live_updates;
    uint32_t    threads;
} klv_req_t;

typedef struct {
    uint64_t start;
    uint64_t end;
    uint32_t rule_id;
} match_span_t;

typedef struct {
    const klv_req_t *req;
    match_span_t    *items;
    size_t           len;
    size_t           cap;
    int              error;
} match_collector_t;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void free_req(klv_req_t *r) {
    if (!r) return;
    free(r->name);
    free(r->model);
    free(r->haystack);
    for (size_t i = 0; i < r->n_patterns; ++i) {
        free(r->patterns[i].raw);
        free(r->patterns[i].compiled);
    }
    free(r->patterns);
    memset(r, 0, sizeof(*r));
}

static void free_collector(match_collector_t *mc) {
    if (!mc) return;
    free(mc->items);
    mc->items = NULL;
    mc->len = 0;
    mc->cap = 0;
    mc->error = 0;
}

static int parse_u64_strict(const char *s, size_t len, uint64_t *out) {
    if (len == 0) return -1;
    uint64_t val = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < '0' || ch > '9') return -1;
        uint64_t d = (uint64_t)(ch - '0');
        if (val > (UINT64_MAX - d) / 10ULL) return -1;
        val = val * 10ULL + d;
    }
    *out = val;
    return 0;
}

static int parse_bool_strict(const char *s, size_t len, int *out) {
    if (len == 4 && memcmp(s, "true", 4) == 0) {
        *out = 1;
        return 0;
    }
    if (len == 5 && memcmp(s, "false", 5) == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int hex_val(unsigned char ch) {
    if (ch >= '0' && ch <= '9') return (int)(ch - '0');
    if (ch >= 'a' && ch <= 'f') return (int)(ch - 'a' + 10);
    if (ch >= 'A' && ch <= 'F') return (int)(ch - 'A' + 10);
    return -1;
}

static int is_regex_punct_escape(unsigned char ch) {
    switch (ch) {
        case '\\': case '.': case '+': case '*': case '?':
        case '(': case ')': case '[': case ']': case '{': case '}':
        case '|': case '^': case '$': case '#': case '&': case '-':
        case '~': case '\'': case '"': case '/': case ':': case ';':
        case '!': case '@': case '%': case ',': case '=': case '<':
        case '>': case '`': case '_': case ' ':
            return 1;
        default:
            return 0;
    }
}

static int decode_single_escape(const char *s, size_t len, size_t *pos, uint8_t *out_byte) {
    /* *pos points to byte after '\\' */
    if (*pos >= len) return -1;
    unsigned char ch = (unsigned char)s[*pos];
    switch (ch) {
        case 'n': *out_byte = '\n'; (*pos)++; return 0;
        case 'r': *out_byte = '\r'; (*pos)++; return 0;
        case 't': *out_byte = '\t'; (*pos)++; return 0;
        case 'f': *out_byte = '\f'; (*pos)++; return 0;
        case 'v': *out_byte = '\v'; (*pos)++; return 0;
        case 'a': *out_byte = '\a'; (*pos)++; return 0;
        case 'x': {
            if (*pos + 2 >= len) return -1;
            int hi = hex_val((unsigned char)s[*pos + 1]);
            int lo = hex_val((unsigned char)s[*pos + 2]);
            if (hi < 0 || lo < 0) return -1;
            *out_byte = (uint8_t)((hi << 4) | lo);
            *pos += 3;
            return 0;
        }
        default:
            if (is_regex_punct_escape(ch)) {
                *out_byte = ch;
                (*pos)++;
                return 0;
            }
            return -1;
    }
}

/*
 * Try to decode a standard rebar regex pattern as an unambiguous exact byte literal.
 * Returns 1 if unambiguously literal (writes unescaped bytes to *out_buf / *out_len),
 * returns 0 if the pattern contains genuine regex syntax or unsupported escapes,
 * returns -1 on allocation failure.
 */
static int try_decode_unambiguous_literal(const char *pat, size_t len,
                                          char **out_buf, size_t *out_len) {
    if (len == 0) return 0;
    char *buf = (char *)malloc(len + 1);
    if (!buf) return -1;
    size_t oi = 0;
    for (size_t i = 0; i < len; ) {
        unsigned char ch = (unsigned char)pat[i];
        if (ch == '\\') {
            i++;
            uint8_t b = 0;
            if (decode_single_escape(pat, len, &i, &b) != 0) {
                free(buf);
                return 0;
            }
            buf[oi++] = (char)b;
        } else if (ch == '.' || ch == '[' || ch == ']' || ch == '(' || ch == ')' ||
                   ch == '*' || ch == '+' || ch == '?' || ch == '{' || ch == '}' ||
                   ch == '|' || ch == '^' || ch == '$') {
            free(buf);
            return 0;
        } else {
            buf[oi++] = (char)ch;
            i++;
        }
    }
    if (oi == 0) {
        free(buf);
        return 0;
    }
    buf[oi] = '\0';
    *out_buf = buf;
    *out_len = oi;
    return 1;
}

/*
 * Check if a regex pattern is a strictly fixed-width byte-oriented sequence of atoms
 * supported with exact non-overlapping semantics:
 *   - `.` (1 byte, non-newline)
 *   - `\d`, `\w`, `\s` (1 ASCII byte)
 *   - literal / escaped single byte (`\xHH`, `\n`, escaped punctuation, plain byte)
 *   - simple non-empty ASCII byte character class `[...]` or `[^...]` (1 byte)
 * Rejects quantifiers (*, +, ?, {..}), alternations (|), groups ((..)), anchors (^, $, \b),
 * inline flags, backreferences, nested classes, Unicode escapes, and empty patterns.
 * Returns fixed width (> 0) if valid, or 0 if variable-width / unsupported.
 */
static uint64_t analyze_fixed_width_regex(const char *pat, size_t len) {
    if (len == 0) return 0;
    uint64_t width = 0;
    for (size_t i = 0; i < len; ) {
        unsigned char ch = (unsigned char)pat[i];
        if (ch == '*' || ch == '+' || ch == '?' || ch == '{' || ch == '}' ||
            ch == '|' || ch == '(' || ch == ')' || ch == '^' || ch == '$' || ch == ']') {
            return 0;
        } else if (ch == '.') {
            width++;
            i++;
        } else if (ch == '\\') {
            i++;
            if (i >= len) return 0;
            unsigned char esc = (unsigned char)pat[i];
            if (esc == 'd' || esc == 'w' || esc == 's') {
                width++;
                i++;
            } else {
                uint8_t b = 0;
                if (decode_single_escape(pat, len, &i, &b) != 0) return 0;
                width++;
            }
        } else if (ch == '[') {
            i++;
            if (i >= len) return 0;
            if (pat[i] == '^') i++;
            size_t items = 0;
            int closed = 0;
            while (i < len) {
                unsigned char c = (unsigned char)pat[i];
                if (c == ']' && items > 0) {
                    i++;
                    closed = 1;
                    break;
                }
                if (c == '[') {
                    /* Reject nested character classes / POSIX classes conservatively */
                    return 0;
                }
                if (c >= 0x80) {
                    /* Non-ASCII bytes inside [...] could span multi-byte codepoints */
                    return 0;
                }
                if (c == '\\') {
                    i++;
                    if (i >= len) return 0;
                    unsigned char ec = (unsigned char)pat[i];
                    if (ec == 'd' || ec == 'w' || ec == 's') {
                        i++;
                    } else {
                        uint8_t b = 0;
                        if (decode_single_escape(pat, len, &i, &b) != 0) return 0;
                    }
                    items++;
                } else {
                    i++;
                    items++;
                }
            }
            if (!closed || items == 0) return 0;
            width++;
        } else {
            width++;
            i++;
        }
    }
    return width;
}

static int add_pattern(klv_req_t *r, const char *val, size_t len) {
    if (r->n_patterns == r->cap_patterns) {
        size_t nc = r->cap_patterns ? r->cap_patterns * 2 : 16;
        if (nc < r->cap_patterns || nc > SIZE_MAX / sizeof(pat_spec_t)) return -1;
        pat_spec_t *np = (pat_spec_t *)realloc(r->patterns, nc * sizeof(pat_spec_t));
        if (!np) return -1;
        r->patterns = np;
        r->cap_patterns = nc;
    }
    char *cp = (char *)malloc(len + 1);
    if (!cp) return -1;
    if (len > 0) memcpy(cp, val, len);
    cp[len] = '\0';
    memset(&r->patterns[r->n_patterns], 0, sizeof(pat_spec_t));
    r->patterns[r->n_patterns].raw = cp;
    r->patterns[r->n_patterns].raw_len = len;
    r->n_patterns++;
    return 0;
}

/* Classify every parsed pattern into exact literal or fixed-width regex; fail closed otherwise. */
static int classify_all_patterns(klv_req_t *r) {
    if (r->n_patterns > (size_t)(UINT32_MAX - 1024u)) {
        fprintf(stderr, "error: too many patterns (%zu)\n", r->n_patterns);
        return -1;
    }
    for (size_t i = 0; i < r->n_patterns; ++i) {
        pat_spec_t *p = &r->patterns[i];
        if (p->raw_len == 0) {
            fprintf(stderr, "unsupported: empty pattern at index %zu\n", i);
            return -2;
        }
        if (r->explicit_literal_mode) {
            char *cp = (char *)malloc(p->raw_len + 1);
            if (!cp) return -1;
            memcpy(cp, p->raw, p->raw_len);
            cp[p->raw_len] = '\0';
            p->compiled = cp;
            p->compiled_len = p->raw_len;
            p->rule_flag = FP_RULE_LITERAL;
            p->fixed_width = (uint64_t)p->raw_len;
            continue;
        }
        char *lit_buf = NULL;
        size_t lit_len = 0;
        int is_lit = try_decode_unambiguous_literal(p->raw, p->raw_len, &lit_buf, &lit_len);
        if (is_lit < 0) return -1;
        if (is_lit == 1) {
            p->compiled = lit_buf;
            p->compiled_len = lit_len;
            p->rule_flag = FP_RULE_LITERAL;
            p->fixed_width = (uint64_t)lit_len;
        } else {
            uint64_t fw = analyze_fixed_width_regex(p->raw, p->raw_len);
            if (fw == 0) {
                fprintf(stderr,
                        "unsupported: pattern %zu is variable-width or uses unsupported regex syntax\n",
                        i);
                return -2;
            }
            char *cp = (char *)malloc(p->raw_len + 1);
            if (!cp) return -1;
            memcpy(cp, p->raw, p->raw_len);
            cp[p->raw_len] = '\0';
            p->compiled = cp;
            p->compiled_len = p->raw_len;
            p->rule_flag = FP_RULE_REGEX;
            p->fixed_width = fw;
        }
    }
    return 0;
}

/* Parse exact BurntSushi/rebar KLV wire format from stdin: key:len:value\n */
static int parse_klv_stdin(klv_req_t *r) {
    memset(r, 0, sizeof(*r));
    r->max_iters = 10;
    r->max_warmup_iters = 3;
    r->max_time_ns = 3000000000ULL;
    r->max_warmup_time_ns = 1000000000ULL;
    r->chunk_bytes = 65536;
    r->threads = 1;

    char key[128];
    char lenbuf[64];
    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) break;
        size_t ki = 0;
        while (c != EOF && c != ':' && ki + 1 < sizeof(key)) {
            if (c == '\n') return -1;
            key[ki++] = (char)c;
            c = fgetc(stdin);
        }
        if (c != ':' || ki == 0) return -1;
        key[ki] = '\0';

        size_t li = 0;
        c = fgetc(stdin);
        while (c != EOF && c != ':' && li + 1 < sizeof(lenbuf)) {
            lenbuf[li++] = (char)c;
            c = fgetc(stdin);
        }
        if (c != ':' || li == 0) return -2;
        lenbuf[li] = '\0';

        uint64_t vlen_u64 = 0;
        if (parse_u64_strict(lenbuf, li, &vlen_u64) != 0) return -2;
        if (vlen_u64 > (uint64_t)(SIZE_MAX - 1)) return -3;
        size_t vlen = (size_t)vlen_u64;

        char *val = (char *)malloc(vlen + 1);
        if (!val) return -3;
        if (vlen > 0 && fread(val, 1, vlen, stdin) != vlen) {
            free(val);
            return -4;
        }
        val[vlen] = '\0';
        int nl = fgetc(stdin);
        if (nl != '\n') {
            free(val);
            return -5;
        }

        if (strcmp(key, "name") == 0) {
            free(r->name);
            r->name = val;
        } else if (strcmp(key, "model") == 0) {
            if (memchr(val, '\0', vlen) != NULL) { free(val); return -6; }
            free(r->model);
            r->model = val;
            r->has_model = 1;
        } else if (strcmp(key, "pattern") == 0) {
            int rc = add_pattern(r, val, vlen);
            free(val);
            if (rc != 0) return -3;
        } else if (strcmp(key, "unicode") == 0) {
            int b = 0;
            if (parse_bool_strict(val, vlen, &b) != 0) { free(val); return -7; }
            r->unicode = b;
            free(val);
        } else if (strcmp(key, "case-insensitive") == 0) {
            int b = 0;
            if (parse_bool_strict(val, vlen, &b) != 0) { free(val); return -8; }
            r->case_insensitive = b;
            free(val);
        } else if (strcmp(key, "pattern-mode") == 0) {
            if (vlen == 7 && memcmp(val, "literal", 7) == 0) {
                r->explicit_literal_mode = 1;
            } else if (vlen == 5 && memcmp(val, "regex", 5) == 0) {
                r->explicit_literal_mode = 0;
            } else {
                free(val);
                return -9;
            }
            free(val);
        } else if (strcmp(key, "haystack") == 0) {
            free(r->haystack);
            r->haystack = (uint8_t *)val;
            r->haystack_len = vlen;
            r->has_haystack = 1;
        } else if (strcmp(key, "max-iters") == 0) {
            if (parse_u64_strict(val, vlen, &r->max_iters) != 0) { free(val); return -10; }
            free(val);
        } else if (strcmp(key, "max-warmup-iters") == 0) {
            if (parse_u64_strict(val, vlen, &r->max_warmup_iters) != 0) { free(val); return -10; }
            free(val);
        } else if (strcmp(key, "max-time") == 0) {
            if (parse_u64_strict(val, vlen, &r->max_time_ns) != 0) { free(val); return -10; }
            free(val);
        } else if (strcmp(key, "max-warmup-time") == 0) {
            if (parse_u64_strict(val, vlen, &r->max_warmup_time_ns) != 0) { free(val); return -10; }
            free(val);
        } else if (strcmp(key, "chunk-bytes") == 0) {
            uint64_t cb = 0;
            if (parse_u64_strict(val, vlen, &cb) != 0 || cb == 0 || cb > (uint64_t)SIZE_MAX) {
                free(val);
                return -10;
            }
            r->chunk_bytes = (size_t)cb;
            free(val);
        } else if (strcmp(key, "live-updates") == 0) {
            if (parse_u64_strict(val, vlen, &r->live_updates) != 0) { free(val); return -10; }
            free(val);
        } else if (strcmp(key, "threads") == 0) {
            uint64_t t = 0;
            if (parse_u64_strict(val, vlen, &t) != 0 || t == 0 || t > 32) {
                free(val);
                return -10;
            }
            r->threads = (uint32_t)t;
            free(val);
        } else {
            /* Ignore optional unknown metadata keys per rebar KLV.md */
            free(val);
        }
    }
    return 0;
}

static void on_match_collect(uint32_t rule_id, uint64_t end_off, void *ctx) {
    match_collector_t *mc = (match_collector_t *)ctx;
    if (mc->error) return;
    if (rule_id == 0 || (size_t)rule_id > mc->req->n_patterns) {
        mc->error = 1;
        return;
    }
    uint64_t w = mc->req->patterns[rule_id - 1].fixed_width;
    if (w == 0 || end_off < w) {
        mc->error = 1;
        return;
    }
    if (mc->len == mc->cap) {
        size_t nc = mc->cap ? mc->cap * 2 : 64;
        if (nc < mc->cap || nc > SIZE_MAX / sizeof(match_span_t)) {
            mc->error = 1;
            return;
        }
        match_span_t *ni = (match_span_t *)realloc(mc->items, nc * sizeof(match_span_t));
        if (!ni) {
            mc->error = 1;
            return;
        }
        mc->items = ni;
        mc->cap = nc;
    }
    mc->items[mc->len].start = end_off - w;
    mc->items[mc->len].end = end_off;
    mc->items[mc->len].rule_id = rule_id;
    mc->len++;
}

static int cmp_match_leftmost_first(const void *a, const void *b) {
    const match_span_t *ma = (const match_span_t *)a;
    const match_span_t *mb = (const match_span_t *)b;
    if (ma->start != mb->start) return (ma->start < mb->start) ? -1 : 1;
    if (ma->rule_id != mb->rule_id) return (ma->rule_id < mb->rule_id) ? -1 : 1;
    if (ma->end != mb->end) return (ma->end < mb->end) ? -1 : 1;
    return 0;
}

static uint64_t resolve_leftmost_first_count(match_collector_t *mc) {
    size_t n = mc->len;
    if (n <= 1) return (uint64_t)n;

    /* Fast path: already sorted and strictly non-overlapping */
    int non_overlap_sorted = 1;
    for (size_t i = 1; i < n; ++i) {
        if (mc->items[i].start < mc->items[i - 1].end) {
            non_overlap_sorted = 0;
            break;
        }
    }
    if (non_overlap_sorted) return (uint64_t)n;

    /* Exact LeftmostFirst non-overlapping selection for fixed-width patterns */
    qsort(mc->items, n, sizeof(match_span_t), cmp_match_leftmost_first);
    uint64_t count = 0;
    uint64_t cur_end = 0;
    for (size_t i = 0; i < n; ++i) {
        if (mc->items[i].start >= cur_end) {
            count++;
            cur_end = mc->items[i].end;
        }
    }
    return count;
}

static fp_engine_t *compile_engine(const klv_req_t *r, int *err_out) {
    uint64_t max_w = 128;
    for (size_t i = 0; i < r->n_patterns; ++i) {
        if (r->patterns[i].fixed_width > max_w) max_w = r->patterns[i].fixed_width;
    }
    uint32_t carry = (max_w > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)max_w;
    fp_engine_t *eng = fp_engine_create(carry);
    if (!eng) {
        *err_out = FP_ERR_OOM;
        return NULL;
    }
    for (size_t i = 0; i < r->n_patterns; ++i) {
        int rc = fp_engine_add_rule(eng, (uint32_t)(i + 1),
                                    r->patterns[i].compiled, r->patterns[i].compiled_len,
                                    r->patterns[i].rule_flag);
        if (rc != FP_OK) {
            *err_out = rc;
            fp_engine_destroy(eng);
            return NULL;
        }
    }
    *err_out = FP_OK;
    return eng;
}

static int verified_count_scan(const fp_engine_t *eng, fp_stream_t *st,
                               const klv_req_t *req, match_collector_t *mc,
                               uint64_t *count_out) {
    mc->req = req;
    mc->len = 0;
    mc->error = 0;

    int rc = fp_stream_reset(eng, st);
    if (rc != FP_OK) return rc;

    size_t off = 0;
    while (off < req->haystack_len) {
        size_t n = req->haystack_len - off;
        if (n > req->chunk_bytes) n = req->chunk_bytes;
        rc = fp_stream_scan(eng, st, req->haystack + off, n, on_match_collect, mc);
        if (rc != FP_OK) return rc;
        if (mc->error) return FP_ERR_OOM;
        off += n;
    }
    *count_out = resolve_leftmost_first_count(mc);
    return FP_OK;
}

static void on_match_raw_count(uint32_t rule_id, uint64_t end_off, void *ctx) {
    (void)rule_id;
    (void)end_off;
    uint64_t *cnt = (uint64_t *)ctx;
    (*cnt)++;
}

static int run_dynamic_once(const klv_req_t *req, uint64_t *dt_out, uint64_t *cnt_out, int *err_out) {
    int err = FP_OK;
    uint64_t n_upd = req->live_updates ? req->live_updates : 50;
    if (n_upd > (uint64_t)(UINT32_MAX - 1024u) ||
        req->n_patterns > (size_t)(UINT32_MAX - 1024u) - (size_t)n_upd) {
        *err_out = FP_ERR_INVALID_ARG;
        return -1;
    }

    uint64_t t0 = now_ns();
    fp_engine_t *eng = compile_engine(req, &err);
    if (!eng) {
        *err_out = err;
        return -1;
    }
    fp_stream_t *st = fp_stream_open(eng);
    if (!st) {
        fp_engine_destroy(eng);
        *err_out = FP_ERR_OOM;
        return -1;
    }

    uint64_t cnt = 0;
    size_t seg = (n_upd + 1 > 0) ? (req->haystack_len / (size_t)(n_upd + 1)) : req->haystack_len;
    if (seg == 0) seg = req->haystack_len;
    size_t pos = 0;

    for (uint64_t u = 0; u <= n_upd; ++u) {
        size_t end;
        if (u == n_upd || pos >= req->haystack_len) {
            end = req->haystack_len;
        } else {
            size_t rem = req->haystack_len - pos;
            end = (seg >= rem) ? req->haystack_len : (pos + seg);
            while (end < req->haystack_len && req->haystack[end] != '\n') end++;
            if (end < req->haystack_len) end++;
        }
        if (end > req->haystack_len) end = req->haystack_len;

        while (pos < end) {
            size_t n = end - pos;
            if (n > req->chunk_bytes) n = req->chunk_bytes;
            int rc = fp_stream_scan(eng, st, req->haystack + pos, n, on_match_raw_count, &cnt);
            if (rc != FP_OK) {
                fp_stream_close(eng, st);
                fp_engine_destroy(eng);
                *err_out = rc;
                return -1;
            }
            pos += n;
        }

        if (u < n_upd) {
            char dynpat[64];
            int dlen = snprintf(dynpat, sizeof(dynpat), "LIVE_RULE_UPDATE_%04llu", (unsigned long long)u);
            if (dlen <= 0 || (size_t)dlen >= sizeof(dynpat)) {
                fp_stream_close(eng, st);
                fp_engine_destroy(eng);
                *err_out = FP_ERR_INVALID_ARG;
                return -1;
            }
            uint32_t rid = (uint32_t)(req->n_patterns + 1000u + u);
            int rc = fp_engine_add_rule(eng, rid, dynpat, (size_t)dlen, FP_RULE_LITERAL);
            if (rc != FP_OK) {
                fp_stream_close(eng, st);
                fp_engine_destroy(eng);
                *err_out = rc;
                return -1;
            }
            if (u > 0) {
                rc = fp_engine_remove_rule(eng, rid - 1u);
                if (rc != FP_OK) {
                    fp_stream_close(eng, st);
                    fp_engine_destroy(eng);
                    *err_out = rc;
                    return -1;
                }
            }
        }
    }

    fp_stream_close(eng, st);
    fp_engine_destroy(eng);
    *dt_out = now_ns() - t0;
    *cnt_out = cnt;
    *err_out = FP_OK;
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        printf("byteverity-fpstream %s (x86-64-v3, ZMM=0)\n", fp_sdk_version());
        return 0;
    }

    klv_req_t req;
    int prc = parse_klv_stdin(&req);
    if (prc != 0) {
        fprintf(stderr, "error: invalid KLV input on stdin (code=%d)\n", prc);
        free_req(&req);
        return 2;
    }
    if (!req.has_model || !req.model || req.model[0] == '\0') {
        fprintf(stderr, "error: missing required KLV field 'model'\n");
        free_req(&req);
        return 2;
    }
    if (!req.has_haystack) {
        fprintf(stderr, "error: missing required KLV field 'haystack'\n");
        free_req(&req);
        return 2;
    }
    if (req.n_patterns == 0) {
        fprintf(stderr, "error: no pattern provided in KLV request\n");
        free_req(&req);
        return 2;
    }

    int is_count = (strcmp(req.model, "count") == 0);
    int is_compile = (strcmp(req.model, "compile") == 0);
    int is_dynamic = (strcmp(req.model, "dynamic-lifecycle") == 0);
    if (!is_count && !is_compile && !is_dynamic) {
        fprintf(stderr, "unsupported benchmark model '%s'\n", req.model);
        free_req(&req);
        return 3;
    }

    if (req.unicode) {
        fprintf(stderr, "unsupported: unicode=true is not supported by byteverity/fpstream\n");
        free_req(&req);
        return 3;
    }
    if (req.case_insensitive) {
        fprintf(stderr, "unsupported: case-insensitive=true is not supported by byteverity/fpstream\n");
        free_req(&req);
        return 3;
    }
    if ((is_count || is_compile) && req.threads != 1) {
        fprintf(stderr, "unsupported: standard rebar models require single-threaded execution (threads=1)\n");
        free_req(&req);
        return 3;
    }

    int crc = classify_all_patterns(&req);
    if (crc != 0) {
        free_req(&req);
        return (crc == -2) ? 3 : 2;
    }

    match_collector_t mc;
    memset(&mc, 0, sizeof(mc));

    if (is_compile) {
        uint64_t wt0 = now_ns();
        for (uint64_t i = 0; i < req.max_warmup_iters; ++i) {
            int err = FP_OK;
            fp_engine_t *eng = compile_engine(&req, &err);
            if (!eng) {
                fprintf(stderr, "unsupported_or_error: compile_engine rc=%d\n", err);
                free_collector(&mc);
                free_req(&req);
                return 3;
            }
            fp_stream_t *st = fp_stream_open(eng);
            if (!st) {
                fp_engine_destroy(eng);
                fprintf(stderr, "error: fp_stream_open failed\n");
                free_collector(&mc);
                free_req(&req);
                return 3;
            }
            uint64_t verify_cnt = 0;
            int vrc = verified_count_scan(eng, st, &req, &mc, &verify_cnt);
            fp_stream_close(eng, st);
            fp_engine_destroy(eng);
            if (vrc != FP_OK) {
                fprintf(stderr, "error: compile verification scan failed rc=%d\n", vrc);
                free_collector(&mc);
                free_req(&req);
                return 3;
            }
            if (now_ns() - wt0 >= req.max_warmup_time_ns) break;
        }

        uint64_t t_all = now_ns();
        for (uint64_t i = 0; i < req.max_iters; ++i) {
            int err = FP_OK;
            uint64_t t0 = now_ns();
            fp_engine_t *eng = compile_engine(&req, &err);
            fp_stream_t *st = eng ? fp_stream_open(eng) : NULL;
            uint64_t dt = now_ns() - t0;
            if (!eng || !st) {
                if (st) fp_stream_close(eng, st);
                if (eng) fp_engine_destroy(eng);
                fprintf(stderr, "unsupported_or_error: compile_engine rc=%d\n", err);
                free_collector(&mc);
                free_req(&req);
                return 3;
            }
            /* Verification search runs strictly outside measured compile interval. */
            uint64_t count = 0;
            int vrc = verified_count_scan(eng, st, &req, &mc, &count);
            fp_stream_close(eng, st);
            fp_engine_destroy(eng);
            if (vrc != FP_OK) {
                fprintf(stderr, "error: compile verification scan failed rc=%d\n", vrc);
                free_collector(&mc);
                free_req(&req);
                return 3;
            }
            printf("%llu,%llu\n", (unsigned long long)dt, (unsigned long long)count);
            if (now_ns() - t_all >= req.max_time_ns) break;
        }
        free_collector(&mc);
        free_req(&req);
        return 0;
    }

    if (is_dynamic) {
        uint64_t wt0 = now_ns();
        for (uint64_t i = 0; i < req.max_warmup_iters; ++i) {
            uint64_t dt = 0, cnt = 0;
            int err = FP_OK;
            if (run_dynamic_once(&req, &dt, &cnt, &err) != 0) {
                fprintf(stderr, "unsupported_or_error: dynamic-lifecycle rc=%d\n", err);
                free_collector(&mc);
                free_req(&req);
                return 3;
            }
            if (now_ns() - wt0 >= req.max_warmup_time_ns) break;
        }
        uint64_t t_all = now_ns();
        for (uint64_t it = 0; it < req.max_iters; ++it) {
            uint64_t dt = 0, cnt = 0;
            int err = FP_OK;
            if (run_dynamic_once(&req, &dt, &cnt, &err) != 0) {
                fprintf(stderr, "unsupported_or_error: dynamic-lifecycle rc=%d\n", err);
                free_collector(&mc);
                free_req(&req);
                return 3;
            }
            printf("%llu,%llu\n", (unsigned long long)dt, (unsigned long long)cnt);
            if (now_ns() - t_all >= req.max_time_ns) break;
        }
        free_collector(&mc);
        free_req(&req);
        return 0;
    }

    /* Standard rebar `count` model (strictly single-threaded) */
    int err = FP_OK;
    fp_engine_t *eng = compile_engine(&req, &err);
    if (!eng) {
        fprintf(stderr, "unsupported_or_error: compile_engine rc=%d\n", err);
        free_collector(&mc);
        free_req(&req);
        return 3;
    }
    fp_stream_t *st = fp_stream_open(eng);
    if (!st) {
        fp_engine_destroy(eng);
        fprintf(stderr, "error: fp_stream_open failed\n");
        free_collector(&mc);
        free_req(&req);
        return 3;
    }

    uint64_t wt0 = now_ns();
    for (uint64_t i = 0; i < req.max_warmup_iters; ++i) {
        uint64_t cnt = 0;
        int rc = verified_count_scan(eng, st, &req, &mc, &cnt);
        if (rc != FP_OK) {
            fprintf(stderr, "error: scan failed during warmup rc=%d\n", rc);
            fp_stream_close(eng, st);
            fp_engine_destroy(eng);
            free_collector(&mc);
            free_req(&req);
            return 3;
        }
        if (now_ns() - wt0 >= req.max_warmup_time_ns) break;
    }

    uint64_t t_all = now_ns();
    for (uint64_t i = 0; i < req.max_iters; ++i) {
        uint64_t cnt = 0;
        uint64_t t0 = now_ns();
        int rc = verified_count_scan(eng, st, &req, &mc, &cnt);
        uint64_t dt = now_ns() - t0;
        if (rc != FP_OK) {
            fprintf(stderr, "error: scan failed rc=%d\n", rc);
            fp_stream_close(eng, st);
            fp_engine_destroy(eng);
            free_collector(&mc);
            free_req(&req);
            return 3;
        }
        printf("%llu,%llu\n", (unsigned long long)dt, (unsigned long long)cnt);
        if (now_ns() - t_all >= req.max_time_ns) break;
    }

    fp_stream_close(eng, st);
    fp_engine_destroy(eng);
    free_collector(&mc);
    free_req(&req);
    return 0;
}
