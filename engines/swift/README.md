This directory contains a Swift runner program for benchmarking the [`Regex`
type in Swift's standard library][swift-regex]. The regex engine itself is
developed in the [swift-experimental-string-processing][upstream] repository.

This program makes the following choices:

* It will error if given a haystack that contains invalid UTF-8. Swift's regex
engine only supports UTF-8.
* It will error if given more than one pattern, since `Regex` has no support for
searching for multiple patterns simultaneously.
* Span lengths are reported in terms of UTF-8 code units, even though matching
is done in terms of grapheme clusters. (See below.) Swift's native strings are
UTF-8 internally, so this doesn't require any transcoding.
* Constructing a `Regex` only parses the pattern. The rest of compilation is
deferred until the regex is first used. There is no public API to force full compilation, so
this program runs each new regex on an empty string. Otherwise, the `compile`
model wouldn't measure all of compilation.

## Unicode

### Grapheme clusters

By default, Swift treats a grapheme cluster as the fundamental atom of
matching, where as most other regex engines use a codepoint, a UTF-16 code unit
or a byte. For example, `.` matches all of `e\u{301}`, and `\r\n` is a single
atom that is matched by `\s` once and isn't matched by `\n` at all. This leads
to different match counts on some haystacks, and particularly those with CRLF
line endings. It can also make searches slower.

Repetitions count grapheme clusters too. For example, `\S{8}` matches all of
`Verónica`, which is 8 grapheme clusters but 9 bytes.

It would be possible to match by codepoint instead by setting 
`matchingSemantics(.unicodeScalar)` on the compiled regex. We
don't do this yet because as of Swift 6.4.2, combining that line of code
with `wordBoundaryKind(.simple)` causes `\b` to
[treat digits as non-word characters](#word-boundaries-ignore-digits).

We use `wordBoundaryKind(.simple)` today. Swift's default for `\b` is to use the
[Unicode algorithm for finding word boundaries][uax29], which is not what other
regex engines do. With simple word boundaries, `\b` matches between a word
character and a non-word character.

### Disabling Unicode mode

When a benchmark disables Unicode mode, we enable all of Swift's options for
making character classes ASCII-only. This does not change the atom of matching,
which is still a grapheme cluster.

### Case folding

Case insensitive matching doesn't fully support Unicode case folding. For
example, `s` doesn't match `ſ`. Swift's own test suite has a test for case
folding that is [marked as an expected failure][case-folding].

## Line terminators

Swift treats `\r` and `\r\n` as line terminators, in addition to `\n`. This
means that `.` doesn't match `\r`, and that `$` matches before `\r\n` when
multi-line mode is enabled. Many other regex engines only treat `\n` as a line
terminator, so Swift can report different counts for haystacks with CRLF line
endings.

## Known bugs

These bugs in Swift's regex engine affect this barometer, or the choices made
in this program. All of them are present in Swift 6.4.2. When a new version of
Swift is released, check whether they're fixed and follow the steps below.

After making any of these changes, run `rebar build -e '^swift/stdlib$'` and
then `rebar measure -e '^swift/stdlib$' --test`.

### At sign matches backtick

A case insensitive character class containing `@` also matches a backtick.

* **Issue:** [swift#95812][at-bug]
* **Fix:** [#893][at-fix], backported to Swift 6.4 in [#909][at-fix-6.4]. It's in
the 6.4.4 source.
* **Impact:** The counts for `curated/03-date/ascii` and `curated/03-date/unicode`
are wrong.
* **Once fixed:** Remove the `swift/stdlib` counts from the `curated/03-date`
benchmarks so that they use the default.

### Large alternations miss matches

A regex with more than about 65,536 alternatives can silently miss matches.

* **Issue:** None known.
* **Fix:** [#873][alt-fix], backported to Swift 6.5 in [#924][alt-fix-6.5].
* **Impact:** The counts for `dictionary/compile/english` and
`dictionary/search/english-tiny` are wrong.
* **Once fixed:** Remove the `swift/stdlib` counts from those benchmarks so that
they use the default.

### Word boundaries ignore digits

`\b` treats digits as non-word characters when simple word boundaries are
combined with matching by codepoint.

* **Issue:** [#884][digits-bug]
* **Fix:** [#906][word-fix], backported to Swift 6.5 in [#927][word-fix-6.5].
* **Impact:** None, because we match by grapheme cluster.
* **Once fixed:** Reconsider matching by codepoint, since this is the primary reason we don't.

[#906][word-fix] also changes `\w` to match `Join_Control`, `Mark` and
`Connector_Punctuation`, and `\b` changes accordingly. This isn't a bug, but
the `unicode-join-control`, `unicode-mark` and `unicode-connector-punctuation`
benchmarks in `test/unicode/word` and `test/unicode/word-boundary` will start
failing. When they do, remove `swift/stdlib` from their lists of engines with a
count of `0`.

[swift-regex]: https://developer.apple.com/documentation/swift/regex
[upstream]: https://github.com/swiftlang/swift-experimental-string-processing
[at-bug]: https://github.com/swiftlang/swift/issues/95812
[at-fix]: https://github.com/swiftlang/swift-experimental-string-processing/pull/893
[at-fix-6.4]: https://github.com/swiftlang/swift-experimental-string-processing/pull/909
[alt-fix]: https://github.com/swiftlang/swift-experimental-string-processing/pull/873
[alt-fix-6.5]: https://github.com/swiftlang/swift-experimental-string-processing/pull/924
[digits-bug]: https://github.com/swiftlang/swift-experimental-string-processing/issues/884
[word-fix]: https://github.com/swiftlang/swift-experimental-string-processing/pull/906
[word-fix-6.5]: https://github.com/swiftlang/swift-experimental-string-processing/pull/927
[case-folding]: https://github.com/swiftlang/swift-experimental-string-processing/blob/d1e4269e504a4a6105fe77260f7bd3ec1c984b5d/Tests/RegexTests/UTS18Tests.swift#L248
[uax29]: https://www.unicode.org/reports/tr29/#Word_Boundaries
