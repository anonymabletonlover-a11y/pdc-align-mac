// PDC Align: everything that is not user interface.
// Finds Live, installs the library, starts Live with it, reads its status.
import AppKit
import Darwin

/// An installed copy of Live. The library works out the rest inside Live itself.
struct LiveApp: Identifiable, Equatable {
    static let bundleID = "com.ableton.live"
    static let majors = 12...13
    let url: URL
    let version: String     // "12.4.15"
    let supported: Bool     // Live 12 or 13 with an Apple Silicon build

    var id: String { url.path }
    var executable: URL { url.appendingPathComponent("Contents/MacOS/Live") }
    /// Also how the library names this copy in status.txt.
    var title: String { "Live \(version)" }

    init?(url: URL) {
        self.url = url.resolvingSymlinksInPath().standardizedFileURL
        // Read from the file: Bundle would remember the version from before an update.
        guard FileManager.default.isExecutableFile(
                atPath: self.url.appendingPathComponent("Contents/MacOS/Live").path),
              let data = try? Data(contentsOf: self.url.appendingPathComponent("Contents/Info.plist")),
              let info = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
              info["CFBundleIdentifier"] as? String == Self.bundleID,
              let full = info["CFBundleShortVersionString"] as? String,
              let version = full.split(separator: " ").first.map(String.init) else { return nil }
        self.version = version
        let major = Int(version.prefix { $0.isNumber }) ?? 0
        let architectures = Bundle(url: self.url)?.executableArchitectures ?? []
        supported = Self.majors.contains(major) &&
            architectures.contains(NSNumber(value: NSBundleExecutableArchitectureARM64))
    }

    static func installed(extra: [String]) -> [LiveApp] {
        var candidates = NSWorkspace.shared.urlsForApplications(withBundleIdentifier: bundleID)
        let home = FileManager.default.homeDirectoryForCurrentUser
        for folder in [URL(fileURLWithPath: "/Applications"), home.appendingPathComponent("Applications")] {
            let items = (try? FileManager.default.contentsOfDirectory(
                at: folder, includingPropertiesForKeys: nil)) ?? []
            candidates += items.filter {
                $0.pathExtension == "app" && $0.lastPathComponent.hasPrefix("Ableton Live")
            }
        }
        candidates += extra.map { URL(fileURLWithPath: $0) }
        var seen = Set<String>()
        return candidates.filter { !$0.path.contains("/.Trash/") }
            .compactMap { LiveApp(url: $0) }
            .filter { seen.insert($0.id).inserted }
            .sorted { $0.title.localizedStandardCompare($1.title) == .orderedDescending }
    }

    /// Apple's hardened runtime ignores inserted libraries without an entitlement.
    var blocksInsertedLibraries: Bool {
        var code: SecStaticCode?
        var info: CFDictionary?
        guard SecStaticCodeCreateWithPath(url as CFURL, [], &code) == errSecSuccess, let code,
              SecCodeCopySigningInformation(
                code, SecCSFlags(rawValue: kSecCSSigningInformation), &info) == errSecSuccess,
              let values = info as? [String: Any] else { return false }
        let flags = (values[kSecCodeInfoFlags as String] as? NSNumber)?.uint32Value ?? 0
        guard flags & 0x10000 != 0 else { return false }
        let rights = values[kSecCodeInfoEntitlementsDict as String] as? [String: Any] ?? [:]
        func has(_ key: String) -> Bool { rights["com.apple.security.cs." + key] as? Bool == true }
        return !(has("allow-dyld-environment-variables") && has("disable-library-validation"))
    }
}

/// What the library itself wrote to status.txt.
struct PatchReport: Equatable {
    var target = ""
    var corrected = 0, waiting = 0, unneeded = 0, unlinked = 0
    var problem = false

    init(text: String) {
        for line in text.split(whereSeparator: \.isNewline).map(String.init) {
            if line.hasPrefix("Target: ") { target = String(line.dropFirst(8)) }
            else if line.hasSuffix("nothing to correct") { unneeded += 1 }
            else if line.hasSuffix("ready, waiting for sound") { waiting += 1 }
            else if line.hasSuffix("corrected") { corrected += 1 }
            else if line.hasPrefix("Plugin units not yet linked: ") {
                unlinked = Int(line.dropFirst(29)) ?? 0
            } else if line.contains("FAILED") { problem = true }
        }
    }

    var summary: String {
        var parts: [String] = []
        if corrected > 0 { parts.append("\(corrected) \(corrected == 1 ? "device" : "devices") corrected") }
        if waiting > 0 { parts.append("\(waiting) waiting for sound") }
        if unneeded > 0 { parts.append("\(unneeded) \(unneeded == 1 ? "needs" : "need") no correction") }
        if unlinked > 0 { parts.append("\(unlinked) not linked") }
        return parts.isEmpty ? "No devices to correct yet" : parts.joined(separator: " · ")
    }
}

/// ~/Library/Application Support/PDC Align
struct Support {
    let folder: URL

    static let standard = Support(folder: FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Application Support/PDC Align"))

    var status: URL { folder.appendingPathComponent("status.txt") }
    var log: URL { folder.appendingPathComponent("macOS.log") }
    var settings: URL { folder.appendingPathComponent("settings.ini") }

    /// One library serves every supported version of Live.
    func install(_ library: URL) throws -> URL {
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        let target = folder.appendingPathComponent("libPDCAlign.dylib")
        let wanted = try Data(contentsOf: library)
        if (try? Data(contentsOf: target)) != wanted {
            try wanted.write(to: target, options: .atomic)
        }
        if !FileManager.default.fileExists(atPath: settings.path) {
            try Self.defaults.write(to: settings, atomically: true, encoding: .utf8)
        }
        return target
    }

    /// The report counts only if it was written by this very process.
    func report(since start: Date, for live: LiveApp) -> PatchReport? {
        guard let changed = (try? FileManager.default.attributesOfItem(atPath: status.path))?[.modificationDate] as? Date,
              changed >= start,
              let text = try? String(contentsOf: status, encoding: .utf8) else { return nil }
        let report = PatchReport(text: text)
        return report.target.hasPrefix(live.title + " ") ? report : nil
    }

    static let defaults = """
    ; Restart Live after changing this file.
    vst3 = true
    vst2 = true
    devices = true
    import_boost = true

    """

    private static func key(of line: String) -> String? {
        guard !line.hasPrefix(";"), let equals = line.firstIndex(of: "=") else { return nil }
        return line[..<equals].trimmingCharacters(in: .whitespaces)
    }

    func isOn(_ name: String) -> Bool {
        guard let text = try? String(contentsOf: settings, encoding: .utf8) else { return true }
        for line in text.components(separatedBy: .newlines) where Self.key(of: line) == name {
            let value = line[line.index(after: line.firstIndex(of: "=")!)...]
                .trimmingCharacters(in: .whitespaces).lowercased()
            return !(value.hasPrefix("0") || value.hasPrefix("f") || value.hasPrefix("n"))
        }
        return true
    }

    func set(_ name: String, to value: Bool) throws {
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        let text = (try? String(contentsOf: settings, encoding: .utf8)) ?? Self.defaults
        var lines = text.components(separatedBy: "\n")
        while lines.last == "" { lines.removeLast() }
        let line = "\(name) = \(value)"
        if let index = lines.firstIndex(where: { Self.key(of: $0) == name }) {
            lines[index] = line
        } else {
            lines.append(line)
        }
        try (lines.joined(separator: "\n") + "\n").write(to: settings, atomically: true, encoding: .utf8)
    }

    /// Settings and logs stay for troubleshooting.
    func removePatch() throws {
        let items = (try? FileManager.default.contentsOfDirectory(
            at: folder, includingPropertiesForKeys: nil)) ?? []
        let known: Set = ["libPDCAlign.dylib", "live_app_path.txt", "live_uuid.txt", "status.txt",
                          "status.tmp"]
        for item in items {
            let name = item.lastPathComponent
            if known.contains(name) || (name.hasPrefix("Live-") && name.hasSuffix(".dylib")) {
                try FileManager.default.removeItem(at: item)
            }
        }
    }
}

/// The Live process that is running now, however it was started.
struct RunningLive: Equatable {
    let app: NSRunningApplication
    let live: LiveApp
    let started: Date

    static func find() -> RunningLive? {
        for app in NSRunningApplication.runningApplications(withBundleIdentifier: LiveApp.bundleID)
        where !app.isTerminated {
            if let url = app.bundleURL, let live = LiveApp(url: url),
               let started = startTime(of: app.processIdentifier) {
                return RunningLive(app: app, live: live, started: started)
            }
        }
        return nil
    }

    static func startTime(of pid: pid_t) -> Date? {
        var info = kinfo_proc()
        var size = MemoryLayout<kinfo_proc>.stride
        var query = [CTL_KERN, KERN_PROC, KERN_PROC_PID, pid]
        guard sysctl(&query, 4, &info, &size, nil, 0) == 0, size > 0 else { return nil }
        let time = info.kp_proc.p_starttime
        return Date(timeIntervalSince1970: Double(time.tv_sec) + Double(time.tv_usec) / 1e6)
    }
}

enum Launcher {
    /// macOS itself starts Live, so Live keeps its own permissions and Dock icon.
    /// Both Live versions share one bundle identifier: a new instance must be
    /// requested, or macOS may bring the other version forward instead.
    static func start(_ live: LiveApp, library: URL?, projects: [URL]) async throws {
        let options = NSWorkspace.OpenConfiguration()
        options.createsNewApplicationInstance = true
        options.architecture = CPU_TYPE_ARM64
        if let library { options.environment = ["DYLD_INSERT_LIBRARIES": library.path] }
        if projects.isEmpty {
            _ = try await NSWorkspace.shared.openApplication(at: live.url, configuration: options)
        } else {
            _ = try await NSWorkspace.shared.open(projects, withApplicationAt: live.url, configuration: options)
        }
    }

    static func open(_ projects: [URL], in running: RunningLive) async throws {
        _ = try await NSWorkspace.shared.open(
            projects, withApplicationAt: running.live.url, configuration: .init())
    }
}
