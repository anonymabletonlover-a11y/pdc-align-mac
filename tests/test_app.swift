// Checks the app logic in a temporary folder. Usage: test_app <libPDCAlign.dylib> [Live.app ...]
import AppKit

var failures = 0
func check(_ passed: Bool, _ what: String) {
    print(passed ? "ok    \(what)" : "FAIL  \(what)")
    if !passed { failures += 1 }
}

let arguments = CommandLine.arguments
let library = URL(fileURLWithPath: arguments[1])
let files = FileManager.default

let folder = files.temporaryDirectory.appendingPathComponent("pdc-\(UUID().uuidString)")
let support = Support(folder: folder)
defer { try? files.removeItem(at: folder) }

/// A stand-in for a copy of Live, with this test as its program.
func makeLive(_ version: String, id: String = LiveApp.bundleID) throws -> URL {
    let app = files.temporaryDirectory.appendingPathComponent("pdc-\(UUID().uuidString)/Ableton Live.app")
    try files.createDirectory(at: app.appendingPathComponent("Contents/MacOS"), withIntermediateDirectories: true)
    try files.copyItem(atPath: arguments[0], toPath: app.path + "/Contents/MacOS/Live")
    let info = ["CFBundleIdentifier": id, "CFBundleExecutable": "Live", "CFBundlePackageType": "APPL",
                "CFBundleShortVersionString": version]
    try PropertyListSerialization.data(fromPropertyList: info, format: .xml, options: 0)
        .write(to: app.appendingPathComponent("Contents/Info.plist"))
    return app
}

// Which copies of Live are supported
for (version, title, supported) in [("12.4.15 (2026-10-16_0bfbf08671)", "Live 12.4.15", true),
                                    ("12.0", "Live 12.0", true), ("13.0b29 (2026-11-27_x)", "Live 13.0b29", true),
                                    ("13.2.1", "Live 13.2.1", true), ("11.3.43", "Live 11.3.43", false),
                                    ("14.0", "Live 14.0", false), ("120.1", "Live 120.1", false)] {
    let url = try makeLive(version)
    let live = LiveApp(url: url)
    check(live?.title == title && live?.supported == supported, "\(title) is \(supported ? "" : "not ")supported")
    try files.removeItem(at: url.deletingLastPathComponent())
}
let other = try makeLive("12.0", id: "com.example.other")
check(LiveApp(url: other) == nil, "another app is not Live")
try files.removeItem(at: other.deletingLastPathComponent())

// Installing
let installed = try support.install(library)
check(files.contentsEqual(atPath: installed.path, andPath: library.path), "the library is installed")
let first = try files.attributesOfItem(atPath: installed.path)[.systemFileNumber] as! Int
_ = try support.install(library)
let second = try files.attributesOfItem(atPath: installed.path)[.systemFileNumber] as! Int
check(first == second, "an unchanged library is not rewritten")
try Data("old".utf8).write(to: installed)
check(files.contentsEqual(atPath: try support.install(library).path, andPath: library.path),
      "an outdated library is replaced")
try Data("1.0".utf8).write(to: folder.appendingPathComponent("Live-12.4.15.dylib")) // left by 1.0.0

// Settings
check(support.isOn("vst3") && support.isOn("devices") && support.isOn("import_boost"), "settings default to on")
try support.set("devices", to: false)
check(!support.isOn("devices") && support.isOn("vst2"), "one setting changes alone")
try "; note\nvst3 = true\nvst2 = false\n".write(to: support.settings, atomically: true, encoding: .utf8)
check(support.isOn("devices") && !support.isOn("vst2"), "a missing key counts as on")
try support.set("devices", to: false)
check(try String(contentsOf: support.settings, encoding: .utf8) == "; note\nvst3 = true\nvst2 = false\ndevices = false\n",
      "a missing key is added and comments stay")

// Status
let text = """
PDC Align 1.1.0
Target: Live 12.4.15 ARM64

VST3 hook: installed
VST2 hook: disabled
Built-in devices: transport installed
Fast project loading: installed

    10015        VST3 wrapper 0x1   corrected
      512        Echo (built-in)   transport corrected
        0        VST3 wrapper 0x2   nothing to correct
       64        VST3 wrapper 0x3   ready, waiting for sound

Plugin units not yet linked: 2
"""
let report = PatchReport(text: text)
check(report.corrected == 2 && report.unneeded == 1 && report.waiting == 1 && report.unlinked == 2 && !report.problem,
      "status counts: \(report.summary)")
check(PatchReport(text: "Target: x\nVST3 hook: FAILED\n").problem, "a failed hook is reported")
check(PatchReport(text: "Target: x\nFast project loading: FAILED\n").problem, "failed fast loading is reported")
try text.write(to: support.status, atomically: true, encoding: .utf8)
let same = try makeLive("12.4.15 (x)"), newer = try makeLive("12.4.16 (x)")
let recent = Date().addingTimeInterval(-5), future = Date().addingTimeInterval(5)
check(support.report(since: recent, for: LiveApp(url: same)!) != nil, "a fresh status belongs to the running Live")
check(support.report(since: future, for: LiveApp(url: same)!) == nil, "a status from an earlier run is ignored")
check(support.report(since: recent, for: LiveApp(url: newer)!) == nil, "a status from another version is ignored")
for url in [same, newer] { try files.removeItem(at: url.deletingLastPathComponent()) }

// Removing
try support.removePatch()
let left = try files.contentsOfDirectory(atPath: folder.path)
check(left == ["settings.ini"], "removal keeps only the settings: \(left)")

// Real apps
check(LiveApp(url: URL(fileURLWithPath: "/System/Applications/Calculator.app")) == nil, "Calculator is not Live")
for path in arguments.dropFirst(2) {
    let live = LiveApp(url: URL(fileURLWithPath: path))
    check(live?.supported == true, "\(path) is \(live?.title ?? "?"), blocks libraries: \(live?.blocksInsertedLibraries ?? false)")
}
print(failures == 0 ? "All app checks passed." : "\(failures) app checks failed.")
exit(failures == 0 ? 0 : 1)
