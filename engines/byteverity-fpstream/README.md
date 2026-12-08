# `byteverity/fpstream` — ByteVerity Stream-Search v2.0 KLV Runner

MIT-licensed C99 `rebar` KLV runner (`main.c` + public 9-symbol C99 header `fp_stream_sdk.h`) linking against the portable `x86-64-v3` (`ZMM=0`, `GLIBC <= 2.38`) streaming engine library `libfp_stream_v3.so` downloaded with SHA-256 + Ed25519 verification from [`byteverity/byteverity-benchmarks` `stream-search-v2.0`](https://github.com/byteverity/byteverity-benchmarks/releases/tag/stream-search-v2.0).

## Supported KLV Models
- `count` (1T or multi-thread streaming scan across chunk boundaries)
- `compile` (rule database compilation latency)
- `dynamic-lifecycle` (interleaved streaming scan + live `O(1)` rule add/remove without database recompile)

## Licensing
- `main.c`, `fp_stream_sdk.h`, and `build.sh` are MIT-licensed.
- The downloaded `libfp_stream_v3.so` evaluation library is free for public benchmarking & non-production evaluation (Schedule C) and personal non-commercial use (Schedule A) under the [ByteVerity Software & Evaluation Licence v1.0](https://byteverity.github.io/byteverity-benchmarks/license.html) (`mohit@byteverity.com`).
