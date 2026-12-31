// PDC Align: everything that is not user interface.
// Finds Live, matches its build to a profile, installs the library, reads status.
import AppKit
import Darwin

/// One supported Live build: an exact UUID and the library made for it.
struct Profile: Equatable {
    let name: String        // "Live 12.4.15"
    let uuid: String
    let library: URL

    static func load(from folder: URL) -> [Profile] {
        let files = (try? FileManager.default.contentsOfDirectory(
            at: folder, includingPropertiesForKeys: nil)) ?? []
        return files.filter { $0.pathExtension == "conf" }.compactMap { file in
            guard let text = try? String(contentsOf: file, encoding: .utf8) else { return nil }
            var values: [String: String] = [:]
            for line in text.split(whereSeparator: \.isNewline) {
                guard let equals = line.firstIndex(of: "=") else { continue }
                values[String(line[..<equals])] = String(line[line.index(after: equals)...])
            }
            guard let label = values["LABEL"], let uuid = values["UUID"],
                  let library = values["LIBRARY"] else { return nil }
            let url = folder.appendingPathComponent((library as NSString).lastPathComponent)
            guard FileManager.default.fileExists(atPath: url.path) else { return nil }
            let name = label.replacingOccurrences(of: "Ableton ", with: "")
                .replacingOccurrences(of: ", ARM64", with: "")
            return Profile(name: name, uuid: uuid.uppercased(), library: url)
        }.sorted { $0.name > $1.name }
    }
}

/// An installed copy of Live. `profile` is nil when the patch does not know it.
struct LiveApp: Identifiable, Equatable {
    static let bundleID = "com.ableton.live"
    let url: URL
    let profile: Profile?

    var id: String { url.path }
    var executable: URL { url.appendingPathComponent("Contents/MacOS/Live") }
    var fileName: String { url.deletingPathExtension().lastPathComponent }
    var title: String { profile?.name ?? fileName.replacingOccurrences(of: "Ableton ", with: "") }

    init?(url: URL, profiles: [Profile]) {
        self.url = url.resolvingSymlinksInPath().standardizedFileURL
        let binary = self.url.appendingPathComponent("Contents/MacOS/Live")
        guard FileManager.default.isExecutableFile(atPath: binary.path) else { return nil }
        let uuid = MachO.arm64UUID(of: binary)
        profile = profiles.first { $0.uuid == uuid }
    }

    static func installed(profiles: [Profile], extra: [String]) -> [LiveApp] {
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
            .compactMap { LiveApp(url: $0, profiles: profiles) }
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

/// Reads only LC_UUID of the ARM64 slice, from a thin or a universal binary.
enum MachO {
    private static let arm64: UInt32 = 0x0100_000c

    static func arm64UUID(of file: URL) -> String? {
        guard let data = try? Data(contentsOf: file, options: .alwaysMapped) else { return nil }
        func word(_ offset: Int) -> UInt32? {
            guard offset >= 0, offset + 4 <= data.count else { return nil }
            return data.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: offset, as: UInt32.self) }
        }
        func big(_ offset: Int) -> Int? { word(offset).map { Int(UInt32(bigEndian: $0)) } }

        var start: Int?
        switch word(0).map({ UInt32(bigEndian: $0) }) {
        case 0xcafe_babe?, 0xcafe_babf?:
            let wide = big(0) == 0xcafe_babf
            for index in 0..<min(big(4) ?? 0, 32) {
                let entry = 8 + index * (wide ? 32 : 20)
                guard big(entry) == Int(arm64) else { continue }
                if wide {
                    guard let high = big(entry + 8), let low = big(entry + 12) else { return nil }
                    start = high << 32 | low
                } else {
                    start = big(entry + 8)
                }
                break
            }
        default:
            start = 0
        }
        guard let start, word(start) == 0xfeed_facf, word(start + 4) == arm64,
              let commands = word(start + 16) else { return nil }
        var offset = start + 32
        for _ in 0..<min(commands, 4096) {
            guard let command = word(offset), let size = word(offset + 4), size >= 8 else { return nil }
            if command == 0x1b, size >= 24, offset + 24 <= data.count {
                let bytes = [UInt8](data[(offset + 8)..<(offset + 24)])
                return NSUUID(uuidBytes: bytes).uuidString
            }
            offset += Int(size)
        }
        return nil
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

    /// Each profile keeps its own file, so switching Live versions reinstalls nothing.
    func install(_ profile: Profile) throws -> URL {
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        let target = folder.appendingPathComponent(profile.library.lastPathComponent)
        let wanted = try Data(contentsOf: profile.library)
        if (try? Data(contentsOf: target)) != wanted {
            try wanted.write(to: target, options: .atomic)
        }
        if !FileManager.default.fileExists(atPath: settings.path) {
            try Self.defaults.write(to: settings, atomically: true, encoding: .utf8)
        }
        return target
    }

    /// The report counts only if it was written by this very process.
    func report(since start: Date, for profile: Profile?) -> PatchReport? {
        guard let profile,
              let changed = (try? FileManager.default.attributesOfItem(atPath: status.path))?[.modificationDate] as? Date,
              changed >= start,
              let text = try? String(contentsOf: status, encoding: .utf8) else { return nil }
        let report = PatchReport(text: text)
        return report.target.hasPrefix(profile.name + " ") ? report : nil
    }

    static let defaults = """
    ; Restart Live after changing this file.
    vst3 = true
    vst2 = true
    devices = true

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

    static func find(profiles: [Profile]) -> RunningLive? {
        for app in NSRunningApplication.runningApplications(withBundleIdentifier: LiveApp.bundleID)
        where !app.isTerminated {
            if let url = app.bundleURL, let live = LiveApp(url: url, profiles: profiles),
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
