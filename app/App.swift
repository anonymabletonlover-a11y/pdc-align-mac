// PDC Align: one window that starts Live with the patch and shows how it is doing.
import AppKit
import SwiftUI

@MainActor
final class Model: ObservableObject {
    enum Activity: Equatable {
        case idle
        case starting(LiveApp)
        case waitingToQuit(RunningLive, next: LiveApp)
    }

    @Published var lives: [LiveApp] = []
    @Published var running: RunningLive?
    @Published var report: PatchReport?
    @Published var activity = Activity.idle
    @Published var projects: [URL] = []
    @Published var problem: String?
    @Published var showsSettings = false

    let support: Support
    let profiles: [Profile]
    private var deadline = Date.distantPast

    init(support: Support = .standard,
         profiles: [Profile] = Profile.load(
            from: Bundle.main.bundleURL.appendingPathComponent("Contents/Resources/profiles"))) {
        self.support = support
        self.profiles = profiles
    }

    private var chosen: [String] {
        get { UserDefaults.standard.stringArray(forKey: "chosenLives") ?? [] }
        set { UserDefaults.standard.set(newValue, forKey: "chosenLives") }
    }

    func findLives() {
        lives = LiveApp.installed(profiles: profiles, extra: chosen)
    }

    // MARK: Deciding what a click on the icon or a dropped project means

    func begin(showWindowOnly: Bool) {
        findLives()
        tick()
        guard !showWindowOnly, activity == .idle else { return }
        if let running {
            if report != nil, !projects.isEmpty { openProjects(in: running) }
        } else if lives.count == 1, lives[0].profile != nil {
            start(lives[0])
        }
    }

    private func openProjects(in running: RunningLive) {
        let files = projects
        projects = []
        Task {
            do {
                try await Launcher.open(files, in: running)
                quitSoon()
            } catch { problem = error.localizedDescription }
        }
    }

    // MARK: Starting and restarting

    func start(_ live: LiveApp) {
        problem = nil
        if let running {
            // One Live at a time: both versions would write the same status file.
            guard running.app.terminate() else {
                problem = "Could not ask \(running.live.title) to quit. Quit it yourself and try again."
                return
            }
            activity = .waitingToQuit(running, next: live)
            running.app.activate()
            return
        }
        do {
            let library = try live.profile.map { try support.install($0) }
            let files = projects
            projects = []
            deadline = Date().addingTimeInterval(30)
            activity = .starting(live)
            Task {
                do {
                    try await Launcher.start(live, library: library, projects: files)
                    if library == nil { quitSoon() }
                } catch {
                    activity = .idle
                    projects = files
                    problem = "Live did not start: \(error.localizedDescription)"
                }
            }
        } catch {
            problem = "Could not install the patch: \(error.localizedDescription)"
        }
    }

    func cancelWaiting() { activity = .idle }

    /// Called every second while the window is open.
    func tick() {
        let found = RunningLive.find(profiles: profiles)
        if found != running { running = found }
        let latest = running.flatMap { support.report(since: $0.started, for: $0.live.profile) }
        if latest != report { report = latest }

        switch activity {
        case .idle:
            break
        case .waitingToQuit(let old, let next):
            if old.app.isTerminated {
                running = nil
                activity = .idle
                start(next)
            }
        case .starting(let live):
            if report != nil {
                activity = .idle
                if report?.problem == false { quitSoon() }
            } else if Date() > deadline {
                activity = .idle
                guard live.profile != nil else { return }
                if running == nil {
                    problem = "Live closed right after starting. The log may say why."
                } else if live.blocksInsertedLibraries {
                    problem = "Live is running, but macOS blocked the patch: this copy of Live is signed in a way that does not allow added libraries."
                } else {
                    problem = "Live is running, but the patch did not load. The log may say why."
                }
            }
        }
    }

    /// The window has done its job once Live runs with the patch.
    private func quitSoon() {
        guard !showsSettings else { return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak self] in
            guard let self, !self.showsSettings, self.problem == nil else { return }
            NSApp.terminate(nil)
        }
    }

    // MARK: Settings

    func isOn(_ name: String) -> Bool { support.isOn(name) }

    func set(_ name: String, to value: Bool) {
        objectWillChange.send()
        do { try support.set(name, to: value) }
        catch { problem = "Could not save the setting: \(error.localizedDescription)" }
    }

    func chooseLive() {
        let panel = NSOpenPanel()
        panel.message = "Choose an Ableton Live app"
        panel.directoryURL = URL(fileURLWithPath: "/Applications")
        panel.allowedContentTypes = [.applicationBundle]
        guard panel.runModal() == .OK, let url = panel.url else { return }
        guard let live = LiveApp(url: url, profiles: profiles) else {
            problem = "\(url.lastPathComponent) is not Ableton Live."
            return
        }
        problem = nil
        if !lives.contains(where: { $0.id == live.id }) {
            chosen.append(live.id)
            findLives()
        }
    }

    func showLogs() {
        try? FileManager.default.createDirectory(at: support.folder, withIntermediateDirectories: true)
        let file = FileManager.default.fileExists(atPath: support.log.path) ? support.log : support.folder
        NSWorkspace.shared.activateFileViewerSelecting([file])
    }

    func removePatch() {
        let alert = NSAlert()
        if running != nil {
            alert.messageText = "Quit Live first"
            alert.informativeText = "The patch can be removed when Live is not running."
            alert.runModal()
            return
        }
        alert.messageText = "Remove the patch?"
        alert.informativeText = "Ableton Live itself was never changed. Your settings and logs stay. Opening Live from this app installs the patch again."
        alert.addButton(withTitle: "Remove")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn else { return }
        do {
            try support.removePatch()
            let done = NSAlert()
            done.messageText = "The patch was removed"
            done.informativeText = "Start Live from its own icon. You can move PDC Align to the Trash."
            done.runModal()
            NSApp.terminate(nil)
        } catch {
            problem = "Could not remove the patch: \(error.localizedDescription)"
        }
    }
}

// MARK: - Window

struct ContentView: View {
    @ObservedObject var model: Model

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            if !model.projects.isEmpty { projectNote }
            switch model.activity {
            case .starting(let live):
                progress("Starting \(live.title)…")
            case .waitingToQuit(let old, _):
                progress("Waiting for \(old.live.title) to quit…",
                         detail: "Live may ask you to save your project.")
                Button("Cancel") { model.cancelWaiting() }
            case .idle:
                if let running = model.running { status(running) }
                launchButtons
            }
            if let problem = model.problem {
                Label(problem, systemImage: "exclamationmark.triangle.fill")
                    .foregroundStyle(.orange)
                    .fixedSize(horizontal: false, vertical: true)
            }
            Divider()
            settings
        }
        .padding(20)
        .frame(width: 380)
        .fixedSize(horizontal: false, vertical: true)
    }

    private var projectNote: some View {
        let names = model.projects.map { $0.deletingPathExtension().lastPathComponent }
        return Label("Choose a Live version to open “\(names.joined(separator: "”, “"))”",
                     systemImage: "doc.fill")
            .fixedSize(horizontal: false, vertical: true)
    }

    private func progress(_ text: String, detail: String? = nil) -> some View {
        HStack(spacing: 12) {
            ProgressView().controlSize(.small)
            VStack(alignment: .leading, spacing: 2) {
                Text(text).font(.headline)
                if let detail { Text(detail).foregroundStyle(.secondary) }
            }
        }
        .padding(.vertical, 8)
    }

    @ViewBuilder
    private func status(_ running: RunningLive) -> some View {
        let report = model.report
        let good = report?.problem == false
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: good ? "checkmark.circle.fill" : "exclamationmark.circle.fill")
                .font(.title2)
                .foregroundStyle(good ? .green : .orange)
            VStack(alignment: .leading, spacing: 3) {
                if let report {
                    Text(good ? "\(running.live.title) is running with the patch"
                              : "The patch is only partly working")
                        .font(.headline)
                    Text(good ? report.summary : "Some parts could not be installed. The log says which.")
                        .foregroundStyle(.secondary)
                } else {
                    Text("\(running.live.title) is running without the patch").font(.headline)
                    if running.live.profile == nil {
                        Text("This version is not supported yet.").foregroundStyle(.secondary)
                    }
                }
            }
            .fixedSize(horizontal: false, vertical: true)
        }
        .accessibilityElement(children: .combine)
    }

    @ViewBuilder
    private var launchButtons: some View {
        if model.lives.isEmpty && model.running == nil {
            Text("Ableton Live was not found").font(.headline)
            Button("Choose Live…") { model.chooseLive() }
        }
        ForEach(model.lives) { live in
            // The version that already runs with the patch needs no button.
            if live.id != model.running?.live.id || (model.report == nil && live.profile != nil) {
                LiveButton(live: live, detail: detail(for: live)) { model.start(live) }
            }
        }
    }

    private func detail(for live: LiveApp) -> String {
        if live.profile == nil { return "Not supported yet. Opens without the patch" }
        guard let running = model.running else { return "Open with the patch" }
        return running.live.id == live.id ? "Restart with the patch"
                                          : "Quit \(running.live.title) and open this one"
    }

    private var settings: some View {
        DisclosureGroup("Settings", isExpanded: $model.showsSettings) {
            VStack(alignment: .leading, spacing: 10) {
                toggle("VST3 plugins", "vst3")
                toggle("VST2 plugins", "vst2")
                toggle("Built-in Live devices", "devices")
                Text("Changes apply the next time Live starts.")
                    .font(.callout).foregroundStyle(.secondary)
                HStack {
                    Button("Add Live…") { model.chooseLive() }
                    Button("Show Log") { model.showLogs() }
                    Spacer()
                    Button("Remove Patch…") { model.removePatch() }
                }
                .padding(.top, 4)
            }
            .padding(.top, 10)
            .frame(maxWidth: .infinity, alignment: .leading)
        }
    }

    private func toggle(_ title: String, _ name: String) -> some View {
        Toggle(title, isOn: Binding(get: { model.isOn(name) }, set: { model.set(name, to: $0) }))
    }
}

struct LiveButton: View {
    let live: LiveApp
    let detail: String
    let action: () -> Void
    @State private var hovering = false

    var body: some View {
        Button(action: action) {
            HStack(spacing: 12) {
                Image(nsImage: NSWorkspace.shared.icon(forFile: live.url.path))
                    .resizable().frame(width: 40, height: 40)
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 2) {
                    Text(live.title).font(.title3.weight(.semibold))
                    Text(detail).foregroundStyle(.secondary)
                }
                Spacer(minLength: 0)
            }
            .padding(10)
            .background(Color.primary.opacity(hovering ? 0.12 : 0.06),
                        in: RoundedRectangle(cornerRadius: 10))
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
    }
}

// MARK: - Application

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    let model = Model()
    private var window: NSWindow!
    private var timer: Timer?
    private var ready = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        buildMenu()
        let content = NSHostingController(rootView: ContentView(model: model))
        content.sizingOptions = .preferredContentSize
        window = NSWindow(contentViewController: content)
        window.title = "PDC Align"
        window.styleMask = [.titled, .closable, .miniaturizable]
        window.isReleasedWhenClosed = false

        // Hold Option while opening to get the window without starting anything.
        model.begin(showWindowOnly: NSEvent.modifierFlags.contains(.option))
        ready = true
        window.layoutIfNeeded()
        window.center()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate()
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.model.tick() }
        }
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        let sets = urls.filter { $0.isFileURL && $0.pathExtension.lowercased() == "als" }
        guard !sets.isEmpty else { return }
        model.projects = sets
        if ready { model.begin(showWindowOnly: false) }
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        if ready { model.findLives(); model.tick() }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    private func buildMenu() {
        let main = NSMenu()
        let app = NSMenu()
        app.addItem(withTitle: "About PDC Align",
                    action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        app.addItem(.separator())
        app.addItem(withTitle: "Hide PDC Align", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        app.addItem(withTitle: "Quit PDC Align", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        let file = NSMenu(title: "File")
        file.addItem(withTitle: "Close", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        for menu in [app, file] {
            let item = NSMenuItem()
            item.submenu = menu
            main.addItem(item)
        }
        NSApp.mainMenu = main
    }
}
