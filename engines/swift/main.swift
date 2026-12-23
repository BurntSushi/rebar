import Foundation

func fail(_ message: String, code: Int32 = 1) throws -> Never {
    try FileHandle.standardError.write(contentsOf: Data((message + "\n").utf8))
    exit(code)
}

let usage = "usage: main [--help] < input"

switch Array(CommandLine.arguments.dropFirst()) {
case []:
    let input = try FileHandle.standardInput.readToEnd() ?? Data()
    let benchmark = try parseKLV(input)
    let regex = try compileRegex(
        pattern: benchmark.pattern, caseInsensitive: benchmark.caseInsensitive,
        unicode: benchmark.unicode)

    let samples =
        switch benchmark.model {
        case "compile": try compile(benchmark)
        case "count": try count(benchmark, regex)
        case "count-spans": try countSpans(benchmark, regex)
        case "count-captures": try countCaptures(benchmark, regex)
        case "grep": try grep(benchmark, regex)
        case "grep-captures": try grepCaptures(benchmark, regex)
        case "regex-redux": try regexRedux(benchmark)
        default: throw KLVError(message: "Unrecognized model: \(benchmark.model)")
        }
    for sample in samples {
        print("\(sample.duration.nanoseconds),\(sample.count)")
    }
case ["--help"], ["-h"]:
    print(usage)
default:
    try fail(usage, code: 64)  // EX_USAGE
}

/// A single benchmark execution, read from KLV
struct Benchmark {
    var name = ""
    var model = ""
    var pattern = ""
    var haystack = ""
    var caseInsensitive = false
    var unicode = false
    var maxIters = 0
    var maxWarmupIters = 0
    var maxTime = 0  // nanoseconds
    var maxWarmupTime = 0  // nanoseconds
}

struct KLVError: Error {
    let message: String
}

struct Sample {
    var duration: Duration
    var count: Int
}

func parseKLV(_ input: Data) throws -> Benchmark {
    var benchmark = Benchmark()
    var rest = [UInt8](input)[...]

    func field() throws -> String {
        guard let colon = rest.firstIndex(of: UInt8(ascii: ":")) else {
            throw KLVError(message: "missing ':'")
        }
        defer { rest = rest[(colon + 1)...] }

        guard let result = String(validating: rest[..<colon], as: UTF8.self) else {
            throw KLVError(message: "Invalid UTF-8 value for field")
        }

        return result
    }

    func int(_ s: String) throws -> Int {
        guard let n = Int(s) else { throw KLVError(message: "bad integer: \(s)") }
        return n
    }

    var seenPattern = false
    while !rest.isEmpty {
        let key = try field()
        let length = try int(field())
        guard length >= 0, length < rest.count else {
            throw KLVError(message: "bad length for \(key)")
        }
        let bytes = rest.prefix(length)
        rest = rest.dropFirst(length)
        guard rest.popFirst() == UInt8(ascii: "\n") else {
            throw KLVError(message: "KLV missing newline")
        }
        // Foundation's String(bytes:encoding:) strips a leading byte order mark,
        // which would make us search a different haystack than other engines.
        guard let value = String(validating: bytes, as: UTF8.self) else {
            // Value must be UTF-8, since Swift.Regex only support UTF-8 haystacks
            throw KLVError(message: "invalid UTF-8 value for \(key)")
        }

        switch key {
        case "name": benchmark.name = value
        case "model": benchmark.model = value
        case "pattern":
            benchmark.pattern = value
            if seenPattern {
                throw KLVError(message: "Too many patterns, this engine only supports one")
            }
            seenPattern = true
        case "haystack": benchmark.haystack = value
        case "case-insensitive": benchmark.caseInsensitive = value == "true"
        case "unicode": benchmark.unicode = value == "true"
        case "max-iters": benchmark.maxIters = try int(value)
        case "max-warmup-iters": benchmark.maxWarmupIters = try int(value)
        case "max-time": benchmark.maxTime = try int(value)
        case "max-warmup-time": benchmark.maxWarmupTime = try int(value)
        default: throw KLVError(message: "unknown key: \(key)")
        }
    }

    guard benchmark.model == "regex-redux" || seenPattern else {
        throw KLVError(message: "No pattern provided")
    }

    return benchmark
}

/// Run the given `bench` function repeatedly until either the maximum
/// time or number of iterations has been reached and return the set of
/// samples.
func run(_ benchmark: Benchmark, bench: () throws -> Int) throws -> [Sample] {
    try runAndCount(benchmark, bench: bench, count: { $0 })
}

/// Run the given `bench` function repeatedly until either the maximum
/// time or number of iterations has been reached and return the set of
/// samples. The count for each sample is determined by running `count` on
/// the result of `bench`. The execution time of `count` is specifically
/// not included in the sample's duration.
///
/// This variant only exists for the 'compile' model. We want to only
/// measure compile time, but still do extra work that we specifically
/// don't measure to produce a count to ensure the compile regex behaves as
/// expected.
func runAndCount<T>(_ benchmark: Benchmark, bench: () throws -> T, count: (T) -> Int) throws
    -> [Sample]
{
    var samples = [Sample]()

    let clock = ContinuousClock()
    let warmupStart = clock.now
    for _ in 0..<benchmark.maxWarmupIters {
        let result = try bench()
        // We still compute the count in case there was a problem doing so,
        // even though we don't do anything with the count.
        let _ = count(result)
        if warmupStart.duration(to: .now).nanoseconds >= benchmark.maxWarmupTime {
            break
        }
    }

    let runStart = clock.now
    for _ in 0..<benchmark.maxIters {
        let bench_start = clock.now
        let result = try bench()
        let elapsed = bench_start.duration(to: .now)

        samples.append(Sample(duration: elapsed, count: count(result)))

        if runStart.duration(to: .now).nanoseconds >= benchmark.maxTime {
            break
        }
    }

    return samples
}

func compileRegex(pattern: String, caseInsensitive: Bool, unicode: Bool) throws -> Regex<
    AnyRegexOutput
> {
    let regex = try Regex(pattern)
        .wordBoundaryKind(.simple)
        .ignoresCase(caseInsensitive)
        .asciiOnlyDigits(!unicode)
        .asciiOnlyWhitespace(!unicode)
        .asciiOnlyWordCharacters(!unicode)
        .asciiOnlyCharacterClasses(!unicode)

    // Regex.init only parses the pattern. The rest of compilation is deferred
    // until the first match, which would make the compile model measure too
    // little and could leak compilation into search timings. There's no public
    // API to force it, so match against an empty string to keep the cost
    // negligible.
    let _ = "".prefixMatch(of: regex)
    return regex
}

func compile(_ benchmark: Benchmark) throws -> [Sample] {
    try runAndCount(
        benchmark,
        bench: {
            try compileRegex(
                pattern: benchmark.pattern, caseInsensitive: benchmark.caseInsensitive,
                unicode: benchmark.unicode)
        },
        count: { benchmark.haystack.matches(of: $0).count })
}

func count(_ benchmark: Benchmark, _ regex: Regex<AnyRegexOutput>) throws -> [Sample] {
    return try run(benchmark) {
        benchmark.haystack.matches(of: regex).count
    }
}

func countSpans(_ benchmark: Benchmark, _ regex: Regex<AnyRegexOutput>) throws -> [Sample] {
    return try run(benchmark) {
        benchmark.haystack.matches(of: regex).reduce(
            0,
            { partial, match in
                partial
                    // Make sure we count the span in UTF 8 units, not in grapheme units, to match what other engines do
                    + benchmark.haystack.utf8.distance(
                        from: match.range.lowerBound, to: match.range.upperBound)
            })
    }
}

func countCaptures(_ benchmark: Benchmark, _ regex: Regex<AnyRegexOutput>) throws -> [Sample] {
    return try run(benchmark) {
        return benchmark.haystack.matches(of: regex).reduce(
            0,
            { partial, match in
                partial + match.output.count(where: { $0.range != nil })
            })
    }
}

func grepLines(_ haystack: String) -> some Sequence<Substring> {
    let lf = UInt8(ascii: "\n")
    let cr = UInt8(ascii: "\r")
    var lines = haystack.utf8.split(separator: lf, omittingEmptySubsequences: false)
    // An empty input or a final LF leaves an empty slice after the last line.
    if lines.last?.isEmpty == true {
        lines.removeLast()
    }
    return lines.lazy.map { line in
        let contents = line.last == cr ? line.dropLast() : line
        return haystack[contents.startIndex..<contents.endIndex]
    }
}

func grep(_ benchmark: Benchmark, _ regex: Regex<AnyRegexOutput>) throws -> [Sample] {
    return try run(benchmark) {
        grepLines(benchmark.haystack).count(where: { $0.contains(regex) })
    }
}

func grepCaptures(_ benchmark: Benchmark, _ regex: Regex<AnyRegexOutput>) throws -> [Sample] {
    return try run(benchmark) {
        grepLines(benchmark.haystack).reduce(
            0,
            { partial, line in
                partial
                    + line.matches(of: regex).reduce(
                        0,
                        { partial, match in
                            partial + match.output.count(where: { $0.range != nil })
                        })
            })
    }
}

func regexRedux(_ benchmark: Benchmark) throws -> [Sample] {
    return try run(benchmark) {
        var out = ""
        var seq = benchmark.haystack
        let ilen = seq.count
        let flatten = try compileRegex(
            pattern: ">[^\n]*\n|\n", caseInsensitive: benchmark.caseInsensitive,
            unicode: benchmark.unicode)
        seq.replace(flatten, with: "")
        let clen = seq.count

        let variants = [
            "agggtaaa|tttaccct",
            "[cgt]gggtaaa|tttaccc[acg]",
            "a[act]ggtaaa|tttacc[agt]t",
            "ag[act]gtaaa|tttac[agt]ct",
            "agg[act]taaa|ttta[agt]cct",
            "aggg[acg]aaa|ttt[cgt]ccct",
            "agggt[cgt]aa|tt[acg]accct",
            "agggta[cgt]a|t[acg]taccct",
            "agggtaa[cgt]|[acg]ttaccct",
        ]
        for variant in variants {
            let re = try compileRegex(
                pattern: variant, caseInsensitive: benchmark.caseInsensitive,
                unicode: benchmark.unicode
            )
            print("\(variant) \(seq.matches(of: re).count)", to: &out)
        }

        let substs = [
            ("tHa[Nt]", "<4>"),
            ("aND|caN|Ha[DS]|WaS", "<3>"),
            ("a[NSt]|BY", "<2>"),
            ("<[^>]*>", "|"),
            ("\\|[^|][^|]*\\|", "-"),
        ]
        for (re, replacement) in substs {
            seq.replace(
                try compileRegex(
                    pattern: re, caseInsensitive: benchmark.caseInsensitive,
                    unicode: benchmark.unicode),
                with: replacement)
        }

        print("\n\(ilen)\n\(clen)\n\(seq.count)", terminator: "", to: &out)

        let expected = """
            agggtaaa|tttaccct 6
            [cgt]gggtaaa|tttaccc[acg] 26
            a[act]ggtaaa|tttacc[agt]t 86
            ag[act]gtaaa|tttac[agt]ct 58
            agg[act]taaa|ttta[agt]cct 113
            aggg[acg]aaa|ttt[cgt]ccct 31
            agggt[cgt]aa|tt[acg]accct 31
            agggta[cgt]a|t[acg]taccct 32
            agggtaa[cgt]|[acg]ttaccct 43

            1016745
            1000000
            547899
            """
        guard out == expected else {
            throw KLVError(message: "Incorrect output for regex-redux")
        }

        return seq.count
    }
}

extension Duration {
    var nanoseconds: Int64 {
        Int64(attoseconds / 1_000_000_000)
    }
}
