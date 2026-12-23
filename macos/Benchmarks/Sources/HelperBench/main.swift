// End-to-end benchmark for the macOS clipboard helper.
//
//   HelperBench --helper <ClipboardHelper> [--baseline <ClipboardHelper>]
//               [--download-host <DownloadHost>]
//               [--baseline-download-host <DownloadHost>]
//               [--filter <text>] [--no-pasteboard] [--smoke] [--verbose]
//   HelperBench --list
//
// Plays the parent (leviathan / shen) over the real socket. With --baseline
// the rounds alternate between both builds, so drift in machine load hits
// both. --smoke runs every scenario once and reports only whether the
// contents were right.
//
// Every scenario checks what it receives: a fast wrong answer fails.

import AppKit
import Foundation

struct Options {
    var helper: String?
    var baseline: String?
    var downloadHost: String?
    var baselineDownloadHost: String?
    var filter = ""
    var noPasteboard = false
    var smoke = false
    var verbose = false
    var list = false

    init(_ arguments: [String]) throws {
        var rest = arguments[...]
        while let name = rest.popFirst() {
            switch name {
            case "--no-pasteboard": noPasteboard = true
            case "--smoke": smoke = true
            case "--verbose": verbose = true
            case "--list": list = true
            default:
                guard let value = rest.popFirst() else {
                    throw BenchError("unknown option or missing value: \(name)")
                }
                switch name {
                case "--helper": helper = value
                case "--baseline": baseline = value
                case "--download-host": downloadHost = value
                case "--baseline-download-host": baselineDownloadHost = value
                case "--filter": filter = value
                default: throw BenchError("unknown option: \(name)")
                }
            }
        }
    }
}

/// The two executables built from one checkout.
struct Build {
    let label: String
    let helper: String
    let downloadHost: String?

    func executable(for target: Target) -> String? {
        target == .helper ? helper : downloadHost
    }
}

func start(_ executable: String, _ target: Target, _ files: TestFiles, verbose: Bool) throws -> HelperClient {
    switch target {
    case .helper:
        return try HelperClient(
            executable: executable,
            arguments: ["--mode", "server", "--parent-pid", String(getpid())], verbose: verbose)
    case .downloadHost:
        return try HelperClient(
            executable: executable, arguments: ["--dir", files.downloads.path], verbose: verbose)
    }
}

/// Milliseconds of every round, per build.
func run(_ scenario: Scenario, _ builds: [Build], _ files: TestFiles, _ options: Options) throws -> [[Double]] {
    var samples = [[Double]](repeating: [], count: builds.count)
    // A fresh process per block and the reverse order in the second one, so
    // neither build always goes first.
    let blocks = options.smoke ? 1 : 2
    for block in 0..<blocks {
        let order = block == 0 ? Array(builds.indices) : Array(builds.indices.reversed())
        // Only one helper at a time: each reacts to every clipboard change.
        for index in order {
            guard let executable = builds[index].executable(for: scenario.target) else { continue }
            let client = try start(executable, scenario.target, files, verbose: options.verbose)
            defer { client.shutDown() }
            let operation = try scenario.prepare(client)
            if !options.smoke { _ = try operation() }  // warm-up
            let rounds = options.smoke ? 1 : max(1, scenario.rounds / blocks)
            for _ in 0..<rounds { samples[index].append(try operation()) }
        }
    }
    return samples
}

func median(_ samples: [Double]) -> Double {
    let sorted = samples.sorted()
    let middle = sorted.count / 2
    return sorted.count % 2 == 1 ? sorted[middle] : (sorted[middle - 1] + sorted[middle]) / 2
}

func report(_ scenario: Scenario, _ build: Build, _ samples: [Double]) {
    let sorted = samples.sorted()
    guard let best = sorted.first else { return }
    let middle = median(samples)
    let p90 = sorted[min(sorted.count - 1, sorted.count * 9 / 10)]
    let label = build.label.padding(toLength: 9, withPad: " ", startingAt: 0)
    var line = "  \(label)" + String(format: "%9.2f ms  best %8.2f  p90 %8.2f", middle, best, p90)
    if scenario.bytes > 0 {
        line += String(format: "  %7.0f MiB/s", Double(scenario.bytes) / Double(MiB) / (middle / 1000))
    }
    print(line)
}

func runBenchmark() throws -> Int32 {
    let options = try Options(Array(CommandLine.arguments.dropFirst()))
    let files = try TestFiles()
    defer { files.remove() }
    let scenarios = allScenarios(files)
    if options.list {
        for scenario in scenarios { print(scenario.name) }
        return 0
    }

    guard let helper = options.helper else { throw BenchError("--helper <ClipboardHelper> is required") }
    // build.sh puts the download host next to this executable.
    let sibling = URL(fileURLWithPath: CommandLine.arguments[0])
        .deletingLastPathComponent().appendingPathComponent("DownloadHost").path
    var builds = [Build(label: "helper", helper: helper, downloadHost: options.downloadHost ?? sibling)]
    if let baseline = options.baseline {
        builds.append(Build(label: "baseline", helper: baseline, downloadHost: options.baselineDownloadHost))
    }
    for build in builds {
        for path in [build.helper, build.downloadHost].compactMap({ $0 })
        where !FileManager.default.isExecutableFile(atPath: path) {
            throw BenchError("not an executable: \(path)")
        }
    }

    let chosen = scenarios.filter {
        (options.filter.isEmpty || $0.name.contains(options.filter))
            && !($0.usesPasteboard && options.noPasteboard)
    }
    guard !chosen.isEmpty else { throw BenchError("no scenario matches") }

    var snapshot: PasteboardSnapshot?
    var interrupt: DispatchSourceSignal?
    if chosen.contains(where: { $0.usesPasteboard }) {
        print("""
            NOTE: this run replaces the contents of the clipboard. They are put back at the end,
            but not if the run is killed. Quit leviathan, shen and clipboard managers first: they
            react to every change. --no-pasteboard leaves the clipboard alone.
            """)
        let saved = PasteboardSnapshot()
        snapshot = saved
        signal(SIGINT, SIG_IGN)
        // Not on the main queue: the main thread is busy with the run.
        let source = DispatchSource.makeSignalSource(signal: SIGINT, queue: .global())
        source.setEventHandler {
            // The helper writes to the clipboard until it is gone, so the
            // contents are put back last.
            Child.interrupt()
            files.remove()
            saved.restore()
            exit(130)
        }
        source.resume()
        interrupt = source
    }
    defer {
        snapshot?.restore()
        interrupt?.cancel()
    }

    var failed = 0
    for scenario in chosen {
        do {
            let used = scenario.skipsBaseline ? Array(builds.prefix(1)) : builds
            let samples = try run(scenario, used, files, options)
            if options.smoke {
                print("ok      \(scenario.name)")
                continue
            }
            print(scenario.name)
            for (build, values) in zip(used, samples).reversed() { report(scenario, build, values) }
            if samples.count == 2, !samples[0].isEmpty, !samples[1].isEmpty {
                let change = (median(samples[0]) / median(samples[1]) - 1) * 100
                print(String(format: "  median %+.1f%% against the baseline", change))
            }
        } catch {
            Child.waitForExitIfInterrupted()
            print("FAILED  \(scenario.name): \(error)")
            failed += 1
        }
    }
    Child.waitForExitIfInterrupted()
    print("\(chosen.count) scenarios, \(failed) failed")
    return failed == 0 ? 0 : 1
}

setvbuf(stdout, nil, _IOLBF, 0)  // progress also shows up in a CI log
do {
    exit(try runBenchmark())
} catch {
    FileHandle.standardError.write(Data("HelperBench: \(error)\n".utf8))
    exit(2)
}
