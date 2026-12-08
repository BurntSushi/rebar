/*
 * BurntSushi/rebar KLV Protocol Runner for ByteVerity FP-StreamMatch v2 (MIT License).
 *
 * Reads standard rebar Key-Length-Value (key:len:value\n) frames from stdin and emits
 * standard rebar `<nanos>,<count>\n` timing samples on stdout.
 *
 * Links ONLY against the public 9-symbol C99 header `fp_stream_sdk.h` and stripped
 * portable x86-64-v3 `libfp_stream_v3.so` (ZMM_COUNT = 0, AVX2/BMI2, zero AVX-512).
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fp_stream_sdk.h"

typedef struct {
    char  *data;
    size_t len;
} slice_t;

typedef struct {
    char    *name;
    char    *model;
    slice_t *patterns;
    size_t   n_patterns;
    size_t   cap_patterns;
    uint32_t rule_flag;       /* FP_RULE_LITERAL (0) or FP_RULE_REGEX (1) */
    uint8_t *haystack;
    size_t   haystack_len;
    uint64_t max_iters;
    uint64_t max_warmup_iters;
    uint64_t max_time_ns;
    uint64_t max_warmup_time_ns;
    size_t   chunk_bytes;
    uint64_t live_updates;
    uint32_t threads;
} klv_req_t;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void add_pattern(klv_req_t *r, const char *val, size_t len) {
    if (r->n_patterns == r->cap_patterns) {
        size_t nc = r->cap_patterns ? r->cap_patterns * 2 : 16;
        r->patterns = (slice_t *)realloc(r->patterns, nc * sizeof(slice_t));
        r->cap_patterns = nc;
    }
    char *cp = (char *)malloc(len + 1);
    memcpy(cp, val, len);
    cp[len] = '\0';
    r->patterns[r->n_patterns].data = cp;
    r->patterns[r->n_patterns].len = len;
    r->n_patterns++;
}

/* Parse exact BurntSushi/rebar KLV wire format from stdin: key:len:value\n */
static int parse_klv_stdin(klv_req_t *r) {
    memset(r, 0, sizeof(*r));
    r->max_iters = 10;
    r->max_warmup_iters = 3;
    r->max_time_ns = 3000000000ULL;
    r->max_warmup_time_ns = 1000000000ULL;
    r->chunk_bytes = 65536;
    r->rule_flag = FP_RULE_REGEX;
    r->threads = 1;

    char key[128];
    char lenbuf[64];
    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) break;
        size_t ki = 0;
        while (c != EOF && c != ':' && ki + 1 < sizeof(key)) {
            key[ki++] = (char)c;
            c = fgetc(stdin);
        }
        if (c != ':') return -1;
        key[ki] = '\0';

        size_t li = 0;
        c = fgetc(stdin);
        while (c != EOF && c != ':' && li + 1 < sizeof(lenbuf)) {
            lenbuf[li++] = (char)c;
            c = fgetc(stdin);
        }
        if (c != ':') return -2;
        lenbuf[li] = '\0';
        size_t vlen = (size_t)strtoull(lenbuf, NULL, 10);

        char *val = (char *)malloc(vlen + 1);
        if (!val) return -3;
        if (vlen > 0 && fread(val, 1, vlen, stdin) != vlen) {
            free(val);
            return -4;
        }
        val[vlen] = '\0';
        int nl = fgetc(stdin);
        if (nl != '\n' && nl != EOF) {
            free(val);
            return -5;
        }

        if (strcmp(key, "name") == 0) {
            free(r->name); r->name = val;
        } else if (strcmp(key, "model") == 0) {
            free(r->model); r->model = val;
        } else if (strcmp(key, "pattern") == 0) {
            add_pattern(r, val, vlen);
            free(val);
        } else if (strcmp(key, "pattern-mode") == 0) {
            r->rule_flag = (strcmp(val, "literal") == 0) ? FP_RULE_LITERAL : FP_RULE_REGEX;
            free(val);
        } else if (strcmp(key, "haystack") == 0) {
            free(r->haystack);
            r->haystack = (uint8_t *)val;
            r->haystack_len = vlen;
        } else if (strcmp(key, "max-iters") == 0) {
            r->max_iters = strtoull(val, NULL, 10);
            free(val);
        } else if (strcmp(key, "max-warmup-iters") == 0) {
            r->max_warmup_iters = strtoull(val, NULL, 10);
            free(val);
        } else if (strcmp(key, "max-time") == 0) {
            r->max_time_ns = strtoull(val, NULL, 10);
            free(val);
        } else if (strcmp(key, "max-warmup-time") == 0) {
            r->max_warmup_time_ns = strtoull(val, NULL, 10);
            free(val);
        } else if (strcmp(key, "chunk-bytes") == 0) {
            r->chunk_bytes = (size_t)strtoull(val, NULL, 10);
            if (r->chunk_bytes == 0) r->chunk_bytes = 65536;
            free(val);
        } else if (strcmp(key, "live-updates") == 0) {
            r->live_updates = strtoull(val, NULL, 10);
            free(val);
        } else if (strcmp(key, "threads") == 0) {
            unsigned long t = strtoul(val, NULL, 10);
            if (t < 1) t = 1;
            if (t > 32) t = 32;
            r->threads = (uint32_t)t;
            free(val);
        } else {
            /* Ignore optional rebar metadata keys cleanly */
            free(val);
        }
    }
    if (!r->model) r->model = strdup("count");
    return 0;
}

static void on_match_count(uint32_t rule_id, uint64_t end_off, void *ctx) {
    (void)rule_id;
    (void)end_off;
    uint64_t *cnt = (uint64_t *)ctx;
    (*cnt)++;
}

static fp_engine_t *compile_engine(const klv_req_t *r, int *err_out) {
    fp_engine_t *eng = fp_engine_create(128);
    if (!eng) { *err_out = FP_ERR_OOM; return NULL; }
    for (size_t i = 0; i < r->n_patterns; ++i) {
        int rc = fp_engine_add_rule(eng, (uint32_t)(i + 1),
                                    r->patterns[i].data, r->patterns[i].len,
                                    r->rule_flag);
        if (rc != FP_OK) {
            *err_out = rc;
            fp_engine_destroy(eng);
            return NULL;
        }
    }
    *err_out = FP_OK;
    return eng;
}

static uint64_t scan_range(const fp_engine_t *eng, fp_stream_t *st,
                           const uint8_t *buf, size_t start, size_t end,
                           size_t chunk_bytes) {
    uint64_t cnt = 0;
    fp_stream_reset(eng, st);
    size_t off = start;
    while (off < end) {
        size_t n = end - off;
        if (n > chunk_bytes) n = chunk_bytes;
        fp_stream_scan(eng, st, buf + off, n, on_match_count, &cnt);
        off += n;
    }
    return cnt;
}

/* Persistent worker pool for zero-spawn-jitter multi-threaded streaming scan */
typedef struct {
    const fp_engine_t *eng;
    const uint8_t     *haystack;
    size_t             chunk_bytes;
    uint32_t           n_threads;
    size_t             starts[32];
    size_t             ends[32];
    fp_stream_t       *streams[32];
    uint64_t           counts[32];
    pthread_barrier_t  bar_start;
    pthread_barrier_t  bar_end;
    int                stop;
} mt_pool_t;

typedef struct {
    mt_pool_t *pool;
    uint32_t   tid;
} mt_arg_t;

static void *mt_worker(void *arg) {
    mt_arg_t *a = (mt_arg_t *)arg;
    mt_pool_t *p = a->pool;
    uint32_t tid = a->tid;
    for (;;) {
        pthread_barrier_wait(&p->bar_start);
        if (p->stop) break;
        p->counts[tid] = scan_range(p->eng, p->streams[tid], p->haystack,
                                    p->starts[tid], p->ends[tid], p->chunk_bytes);
        pthread_barrier_wait(&p->bar_end);
    }
    return NULL;
}

static void compute_line_slices(const uint8_t *buf, size_t len, uint32_t n_threads,
                                size_t *starts, size_t *ends) {
    size_t prev = 0;
    for (uint32_t t = 0; t < n_threads; ++t) {
        starts[t] = prev;
        if (t + 1 == n_threads) {
            ends[t] = len;
            prev = len;
        } else {
            size_t target = (size_t)(((uint64_t)(t + 1) * (uint64_t)len) / (uint64_t)n_threads);
            if (target < prev) target = prev;
            while (target < len && buf[target] != '\n') target++;
            if (target < len) target++; /* include newline */
            ends[t] = target;
            prev = target;
        }
    }
}

static int run_dynamic_once(const klv_req_t *req, uint64_t *dt_out, uint64_t *cnt_out, int *err_out) {
    int err = 0;
    uint64_t t0 = now_ns();
    fp_engine_t *eng = compile_engine(req, &err);
    if (!eng) {
        *err_out = err;
        return -1;
    }
    fp_stream_t *st = fp_stream_open(eng);
    uint64_t cnt = 0;
    uint64_t n_upd = req->live_updates ? req->live_updates : 50;
    size_t seg = req->haystack_len / (size_t)(n_upd + 1);
    if (seg == 0) seg = req->haystack_len;
    size_t pos = 0;
    for (uint64_t u = 0; u <= n_upd; ++u) {
        size_t end = (u == n_upd) ? req->haystack_len : (pos + seg);
        /* Snap segment boundary to newline so streaming updates match clean boundaries */
        if (u < n_upd) {
            while (end < req->haystack_len && req->haystack[end] != '\n') end++;
            if (end < req->haystack_len) end++;
        }
        while (pos < end) {
            size_t n = end - pos;
            if (n > req->chunk_bytes) n = req->chunk_bytes;
            fp_stream_scan(eng, st, req->haystack + pos, n, on_match_count, &cnt);
            pos += n;
        }
        if (u < n_upd) {
            char dynpat[64];
            int dlen = snprintf(dynpat, sizeof(dynpat), "LIVE_RULE_UPDATE_%04llu", (unsigned long long)u);
            uint32_t rid = (uint32_t)(req->n_patterns + 1000 + u);
            fp_engine_add_rule(eng, rid, dynpat, (size_t)dlen, FP_RULE_LITERAL);
            if (u > 0) fp_engine_remove_rule(eng, rid - 1);
        }
    }
    fp_stream_close(eng, st);
    fp_engine_destroy(eng);
    *dt_out = now_ns() - t0;
    *cnt_out = cnt;
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        printf("byteverity-fpstream-v3 %s (x86-64-v3, ZMM=0)\n", fp_sdk_version());
        return 0;
    }

    klv_req_t req;
    if (parse_klv_stdin(&req) != 0) {
        fprintf(stderr, "error: invalid KLV input on stdin\n");
        return 2;
    }
    if (req.n_patterns == 0) {
        fprintf(stderr, "error: no pattern provided in KLV request\n");
        return 2;
    }

    if (strcmp(req.model, "compile") == 0) {
        uint64_t wt0 = now_ns();
        for (uint64_t i = 0; i < req.max_warmup_iters; ++i) {
            int err = 0;
            fp_engine_t *eng = compile_engine(&req, &err);
            if (!eng) {
                fprintf(stderr, "unsupported_or_error: fp_engine_add_rule rc=%d\n", err);
                return 3;
            }
            fp_engine_destroy(eng);
            if (now_ns() - wt0 >= req.max_warmup_time_ns) break;
        }
        uint64_t t_all = now_ns();
        for (uint64_t i = 0; i < req.max_iters; ++i) {
            int err = 0;
            uint64_t t0 = now_ns();
            fp_engine_t *eng = compile_engine(&req, &err);
            uint64_t dt = now_ns() - t0;
            if (!eng) {
                fprintf(stderr, "unsupported_or_error: fp_engine_add_rule rc=%d\n", err);
                return 3;
            }
            fp_engine_destroy(eng);
            printf("%llu,%zu\n", (unsigned long long)dt, req.n_patterns);
            if (now_ns() - t_all >= req.max_time_ns) break;
        }
        return 0;
    }

    if (strcmp(req.model, "dynamic-lifecycle") == 0) {
        /* Full lifecycle: compile + open stream + N live O(1) rule updates interleaved with chunk scans */
        uint64_t wt0 = now_ns();
        for (uint64_t i = 0; i < req.max_warmup_iters; ++i) {
            uint64_t dt = 0, cnt = 0;
            int err = 0;
            if (run_dynamic_once(&req, &dt, &cnt, &err) != 0) {
                fprintf(stderr, "unsupported_or_error: fp_engine_add_rule rc=%d\n", err);
                return 3;
            }
            if (now_ns() - wt0 >= req.max_warmup_time_ns) break;
        }
        uint64_t t_all = now_ns();
        for (uint64_t it = 0; it < req.max_iters; ++it) {
            uint64_t dt = 0, cnt = 0;
            int err = 0;
            if (run_dynamic_once(&req, &dt, &cnt, &err) != 0) {
                fprintf(stderr, "unsupported_or_error: fp_engine_add_rule rc=%d\n", err);
                return 3;
            }
            printf("%llu,%llu\n", (unsigned long long)dt, (unsigned long long)cnt);
            if (now_ns() - t_all >= req.max_time_ns) break;
        }
        return 0;
    }

    /* Default rebar `count` model (1T or persistent pthread pool NT) */
    int err = 0;
    fp_engine_t *eng = compile_engine(&req, &err);
    if (!eng) {
        fprintf(stderr, "unsupported_or_error: fp_engine_add_rule rc=%d\n", err);
        return 3;
    }

    if (req.threads <= 1) {
        fp_stream_t *st = fp_stream_open(eng);
        uint64_t wt0 = now_ns();
        for (uint64_t i = 0; i < req.max_warmup_iters; ++i) {
            (void)scan_range(eng, st, req.haystack, 0, req.haystack_len, req.chunk_bytes);
            if (now_ns() - wt0 >= req.max_warmup_time_ns) break;
        }
        uint64_t t_all = now_ns();
        for (uint64_t i = 0; i < req.max_iters; ++i) {
            uint64_t t0 = now_ns();
            uint64_t cnt = scan_range(eng, st, req.haystack, 0, req.haystack_len, req.chunk_bytes);
            uint64_t dt = now_ns() - t0;
            printf("%llu,%llu\n", (unsigned long long)dt, (unsigned long long)cnt);
            if (now_ns() - t_all >= req.max_time_ns) break;
        }
        fp_stream_close(eng, st);
    } else {
        mt_pool_t pool;
        memset(&pool, 0, sizeof(pool));
        pool.eng = eng;
        pool.haystack = req.haystack;
        pool.chunk_bytes = req.chunk_bytes;
        pool.n_threads = req.threads;
        compute_line_slices(req.haystack, req.haystack_len, req.threads, pool.starts, pool.ends);
        for (uint32_t t = 0; t < req.threads; ++t) {
            pool.streams[t] = fp_stream_open(eng);
        }
        pthread_barrier_init(&pool.bar_start, NULL, req.threads);
        pthread_barrier_init(&pool.bar_end, NULL, req.threads);
        pthread_t th[32];
        mt_arg_t args[32];
        for (uint32_t t = 1; t < req.threads; ++t) {
            args[t].pool = &pool;
            args[t].tid = t;
            pthread_create(&th[t], NULL, mt_worker, &args[t]);
        }

        uint64_t wt0 = now_ns();
        for (uint64_t i = 0; i < req.max_warmup_iters; ++i) {
            pthread_barrier_wait(&pool.bar_start);
            pool.counts[0] = scan_range(eng, pool.streams[0], req.haystack,
                                        pool.starts[0], pool.ends[0], req.chunk_bytes);
            pthread_barrier_wait(&pool.bar_end);
            if (now_ns() - wt0 >= req.max_warmup_time_ns) break;
        }
        uint64_t t_all = now_ns();
        for (uint64_t i = 0; i < req.max_iters; ++i) {
            uint64_t t0 = now_ns();
            pthread_barrier_wait(&pool.bar_start);
            pool.counts[0] = scan_range(eng, pool.streams[0], req.haystack,
                                        pool.starts[0], pool.ends[0], req.chunk_bytes);
            pthread_barrier_wait(&pool.bar_end);
            uint64_t dt = now_ns() - t0;
            uint64_t total = 0;
            for (uint32_t t = 0; t < req.threads; ++t) total += pool.counts[t];
            printf("%llu,%llu\n", (unsigned long long)dt, (unsigned long long)total);
            if (now_ns() - t_all >= req.max_time_ns) break;
        }

        pool.stop = 1;
        pthread_barrier_wait(&pool.bar_start);
        for (uint32_t t = 1; t < req.threads; ++t) pthread_join(th[t], NULL);
        pthread_barrier_destroy(&pool.bar_start);
        pthread_barrier_destroy(&pool.bar_end);
        for (uint32_t t = 0; t < req.threads; ++t) fp_stream_close(eng, pool.streams[t]);
    }

    fp_engine_destroy(eng);
    return 0;
}
