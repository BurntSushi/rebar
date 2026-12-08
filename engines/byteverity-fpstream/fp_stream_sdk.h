/*
 * fp_stream_sdk.h — Minimal Clean C ABI for ByteVerity FP-StreamMatch v2
 *
 * Pure C99 header with opaque handles and zero internal/third-party dependencies.
 * Designed for drop-in integration in AI-guardrail proxies, DLP scanners, and SIEM pipelines.
 */
#ifndef FP_STREAM_SDK_H
#define FP_STREAM_SDK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fp_engine_handle fp_engine_t;
typedef struct fp_stream_handle fp_stream_t;

/* Match callback invoked for each (rule_id, 1-based inclusive-end exclusive byte offset) match */
typedef void (*fp_match_cb_t)(uint32_t rule_id, uint64_t end_offset, void *user_ctx);

/* Rule compilation flags for fp_engine_add_rule() */
#define FP_RULE_LITERAL 0u
#define FP_RULE_REGEX   1u

/* Error codes */
#define FP_OK                  0
#define FP_ERR_INVALID_ARG    -1
#define FP_ERR_UNSUPPORTED    -2
#define FP_ERR_NOT_FOUND      -3
#define FP_ERR_OOM            -4

/* Create an empty streaming engine with live O(1) rule add/remove enabled.
 * min_carry_bytes: minimum cross-chunk overlap buffer reserved per stream (0 => default 128B). */
fp_engine_t *fp_engine_create(uint32_t min_carry_bytes);

/* Add a literal or regex rule (safe both before and after opening streams — O(1) live add!). */
int fp_engine_add_rule(fp_engine_t *eng, uint32_t rule_id,
                       const char *pattern, size_t pattern_len, uint32_t flags);

/* Remove a rule live by rule_id (O(1) tombstone, zero database recompile!). */
int fp_engine_remove_rule(fp_engine_t *eng, uint32_t rule_id);

/* Open a new independent streaming session handle. */
fp_stream_t *fp_stream_open(const fp_engine_t *eng);

/* Scan the next chunk of a stream; invokes cb(rule_id, end_offset, user_ctx) for exact matches. */
int fp_stream_scan(const fp_engine_t *eng, fp_stream_t *stream,
                   const uint8_t *data, size_t len,
                   fp_match_cb_t cb, void *user_ctx);

/* Reset an open stream back to offset 0 (reuses allocation). */
int fp_stream_reset(const fp_engine_t *eng, fp_stream_t *stream);

/* Close and free a streaming session handle. */
void fp_stream_close(const fp_engine_t *eng, fp_stream_t *stream);

/* Destroy the engine and release all memory. */
void fp_engine_destroy(fp_engine_t *eng);

/* Query SDK version string. */
const char *fp_sdk_version(void);

#ifdef __cplusplus
}
#endif

#endif /* FP_STREAM_SDK_H */
