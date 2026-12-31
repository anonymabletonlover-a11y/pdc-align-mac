// Checks the app logic in a temporary folder. Usage: test_app <profiles folder> [Live.app ...]
import AppKit

var failures = 0
func check(_ passed: Bool, _ what: String) {
    print(passed ? "ok    \(what)" : "FAIL  \(what)")
    if !passed { failures += 1 }
}

let arguments = CommandLine.arguments
let profiles = Profile.load(from: URL(fileURLWithPath: arguments[1]))
check(profiles.map(\.name) == ["Live 12.4.15"], "the profile loads")

let folder = FileManager.default.temporaryDirectory.appendingPathComponent("pdc-\(UUID().uuidString)")
let support = Support(folder: folder)
defer { try? FileManager.default.removeItem(at: folder) }

// Installing
for profile in profiles {
    let file = try support.install(profile)
    check(FileManager.default.contentsEqual(atPath: file.path, andPath: profile.library.path),
          "\(profile.name) library is installed under its own name")
}
let first = try FileManager.default.attributesOfItem(atPath: folder.appendingPathComponent(profiles[0].library.lastPathComponent).path)[.systemFileNumber] as! Int
_ = try support.install(profiles[0])
let second = try FileManager.default.attributesOfItem(atPath: folder.appendingPathComponent(profiles[0].library.lastPathComponent).path)[.systemFileNumber] as! Int
check(first == second, "an unchanged library is not rewritten")
try Data("old".utf8).write(to: folder.appendingPathComponent(profiles[0].library.lastPathComponent))
check(FileManager.default.contentsEqual(atPath: try support.install(profiles[0]).path, andPath: profiles[0].library.path),
      "an outdated library is replaced")

// Settings
check(support.isOn("vst3") && support.isOn("devices"), "settings default to on")
try support.set("devices", to: false)
check(!support.isOn("devices") && support.isOn("vst2"), "one setting changes alone")
try "; note\nvst3 = true\nvst2 = false\n".write(to: support.settings, atomically: true, encoding: .utf8)
check(support.isOn("devices") && !support.isOn("vst2"), "a missing key counts as on")
try support.set("devices", to: false)
check(try String(contentsOf: support.settings, encoding: .utf8) == "; note\nvst3 = true\nvst2 = false\ndevices = false\n",
      "a missing key is added and comments stay")

// Status
let text = """
PDC Align 1.3.1
Target: Live 12.4.15 ARM64

VST3 hook: installed
VST2 hook: disabled
Built-in devices: transport installed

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
try text.write(to: support.status, atomically: true, encoding: .utf8)
check(support.report(since: Date().addingTimeInterval(-5), for: profiles[0]) != nil, "a fresh status belongs to the running Live")
check(support.report(since: Date().addingTimeInterval(5), for: profiles[0]) == nil, "a status from an earlier run is ignored")
check(support.report(since: Date().addingTimeInterval(-5), for: Profile(name: "Live 0.0", uuid: "", library: folder)) == nil, "a status from another version is ignored")

// Removing
try support.removePatch()
let left = try FileManager.default.contentsOfDirectory(atPath: folder.path)
check(left == ["settings.ini"], "removal keeps only the settings: \(left)")

// Not Live, and real copies of Live
check(MachO.arm64UUID(of: URL(fileURLWithPath: "/etc/hosts")) == nil, "a text file has no UUID")
check(LiveApp(url: URL(fileURLWithPath: "/System/Applications/Calculator.app"), profiles: profiles) == nil, "another app is not Live")
for path in arguments.dropFirst(2) {
    let live = LiveApp(url: URL(fileURLWithPath: path), profiles: profiles)
    check(live?.profile != nil, "\(path) is \(live?.title ?? "?"), blocks libraries: \(live?.blocksInsertedLibraries ?? false)")
}
print(failures == 0 ? "All app checks passed." : "\(failures) app checks failed.")
exit(failures == 0 ? 0 : 1)
