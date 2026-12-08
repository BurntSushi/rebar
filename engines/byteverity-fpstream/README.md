# `byteverity/fpstream` — ByteVerity Stream-Search v2.0 KLV Runner

MIT-licensed C99 `rebar` KLV runner (`main.c`, `fp_stream_sdk.h`, `build.sh`) linking against the stripped, portable Linux `x86-64-v3` (`ZMM=0`, `GLIBC <= 2.38`, zero AVX-512) streaming engine evaluation library `libfp_stream_v3.so` downloaded from [`byteverity/byteverity-benchmarks` `stream-search-v2.0`](https://github.com/byteverity/byteverity-benchmarks/releases/tag/stream-search-v2.0).

## Build Security & Portability
- `build.sh` pins both the evaluation archive SHA-256 (`0a124c52194151af2a8a8b74a9dac2c8724eaab5b1fcdec4d1d4532080381abe`) and ByteVerity's Ed25519 release public-key SHA-256 (`c274ef1051cdc5d064141672b4ef4426682c85453bf68e7ee55aa07c210237a5`), and requires mandatory `openssl pkeyutl -verify` verification before extracting.
- Requires Linux `x86_64` (`x86-64-v3` / AVX2+BMI2, `GLIBC <= 2.38`) and build tools `cc`, `curl`, `openssl`, `sha256sum`, and `tar`.

## Supported Models & Semantic Scope
- **Standard upstream `rebar` models (strictly single-threaded):**
  - `count`: Streaming chunked search with exact non-overlapping `LeftmostFirst` match counts across fixed-width byte-oriented patterns (unambiguous regex-escaped literals and strictly fixed-width ASCII byte classes / `.` / `\d` / `\w` / `\s`).
  - `compile`: Measures engine creation, rule compilation, and stream readiness; verifies the compiled engine outside the measured interval by scanning `haystack` and emitting the verified match count.
- **Explicit fail-closed rejections (non-zero exit):**
  - Unsupported models (`count-spans`, `count-captures`, `grep`, `grep-captures`, `regex-redux`, or unknown models).
  - `unicode = true` and `case-insensitive = true` (plus any malformed boolean or KLV frame).
  - Variable-width regexes (quantifiers `*`, `+`, `?`, `{m,n}`, unequal-width alternations `|`, capture/non-capture groups), anchors (`^`, `$`, `\b`), inline flags, lookarounds, backreferences, and empty-matching patterns.
- **Documented ByteVerity extension (kept outside standard upstream definitions):**
  - `dynamic-lifecycle`: Interleaved streaming scan with live `O(1)` rule add/remove (tested in ByteVerity's external qualification suite).

## Licensing
- `main.c`, `fp_stream_sdk.h`, and `build.sh` are **MIT-licensed**.
- The downloaded `libfp_stream_v3.so` evaluation library is proprietary object code provided free for public benchmarking and non-production evaluation under the [ByteVerity Software & Evaluation Licence v1.0](https://byteverity.github.io/byteverity-benchmarks/license.html) (`mohit@byteverity.com`). Schedule C, Section 3.2(b) explicitly permits continuous automated public leaderboard verification against published releases (including `BurntSushi/rebar`), separate from the 90-day internal business evaluation period.
