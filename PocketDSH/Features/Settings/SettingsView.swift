import SwiftUI
import PocketDSHCore

struct SettingsView: View {
    @EnvironmentObject private var settings: SettingsStore
    @EnvironmentObject private var keychain: KeychainStore
    @EnvironmentObject private var pluginStore: PluginStore
    @EnvironmentObject private var runtime: RuntimeCapabilityStore
    @EnvironmentObject private var appState: AppState

    @State private var apiKeyDraft = ""
    @State private var revealKey = false
    @State private var keyMessage: String?
    @State private var keyError: String?
    @State private var isTestingKey = false
    @State private var showTierCSmoke = false
    @State private var showE2Smoke = false
    @State private var showExecProbe = false
    @State private var showDarkSwordLab = false
    @State private var showCorunaLab = false

    var body: some View {
        NavigationStack {
            ZStack {
                PocketTheme.background
                    .ignoresSafeArea()

                ScrollView(showsIndicators: false) {
                    // Nine cards in one column is a long scroll with nothing to
                    // aim at. Grouping them gives the screen three landmarks -
                    // what the agent talks to, what runs locally, and what this
                    // build is - so a setting can be found by category rather
                    // than by scrolling until it appears.
                    VStack(alignment: .leading, spacing: PocketSpacing.lg) {
                        SectionLabel(title: "Connection")
                        apiKeyCard
                        modelCard
                        languageCard

                        SectionLabel(title: "Workspace")
                            .padding(.top, PocketSpacing.sm)
                        pluginsCard

                        SectionLabel(title: "Local runtime")
                            .padding(.top, PocketSpacing.sm)
                        runtimeCard
                        jitCard
                        tierCCard
                        darkSwordCard

                        SectionLabel(title: "About this build")
                            .padding(.top, PocketSpacing.sm)
                        compatibilityCard
                        aboutCard
                    }
                    .padding(.horizontal, 20)
                    .padding(.top, 10)
                    .padding(.bottom, 36)
                }
            }
            .sheet(isPresented: $showE2Smoke) {
                E2SmokeView()
                    .environmentObject(appState)
            }
            .sheet(isPresented: $showTierCSmoke) {
                TierCSmokeView()
            }
            .sheet(isPresented: $showExecProbe) {
                ExecProbeView()
            }
            .sheet(isPresented: $showDarkSwordLab) {
                DarkSwordLabView()
            }
            .sheet(isPresented: $showCorunaLab) {
                CorunaLabView()
            }
            .navigationTitle("Settings")
            .navigationBarTitleDisplayMode(.inline)
            .onAppear(perform: loadKey)
        }
    }

    private var apiKeyCard: some View {
        VStack(alignment: .leading, spacing: 13) {
            HStack {
                SectionLabel(title: "DeepSeek API")
                Spacer()
                StatusPill(
                    text: keychain.hasKey ? "Key stored" : "No key",
                    tint: keychain.hasKey ? PocketTheme.accent : PocketTheme.amber
                )
            }

            Text("The key is saved in the iOS Keychain. It is never written into a project file or conversation.")
                .font(.caption)
                .foregroundStyle(PocketTheme.secondaryText)

            HStack(spacing: 8) {
                Group {
                    if revealKey {
                        TextField("sk-…", text: $apiKeyDraft)
                    } else {
                        SecureField("sk-…", text: $apiKeyDraft)
                    }
                }
                .font(.system(.body, design: .monospaced))
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .padding(PocketSpacing.md)
                .background {
                    RoundedRectangle(cornerRadius: 13, style: .continuous)
                        .fill(PocketTheme.elevatedSurface)
                }
                .overlay {
                    RoundedRectangle(cornerRadius: 13, style: .continuous)
                        .stroke(PocketTheme.stroke.opacity(0.6), lineWidth: 1)
                }

                Button {
                    revealKey.toggle()
                } label: {
                    Image(systemName: revealKey ? "eye.slash" : "eye")
                        .foregroundStyle(PocketTheme.secondaryText)
                        .frame(width: 44, height: 44)
                }
                .buttonStyle(.plain)
                .accessibilityLabel(revealKey ? "Hide key" : "Show key")
            }

            HStack(spacing: 10) {
                Button("Save key") {
                    saveKey()
                }
                .buttonStyle(PrimaryButtonStyle())

                Button("Remove") {
                    removeKey()
                }
                .buttonStyle(SecondaryButtonStyle())
                .disabled(!keychain.hasKey)

                // Saving a key only proves it was stored. This is the one place
                // the app can tell you it actually works, before a task fails
                // halfway through.
                Button {
                    testKey()
                } label: {
                    if isTestingKey {
                        ProgressView()
                    } else {
                        Text("Test")
                    }
                }
                .buttonStyle(SecondaryButtonStyle())
                .disabled(isTestingKey || (apiKeyDraft.isEmpty && !keychain.hasKey))
            }

            if let keyMessage {
                Text(keyMessage)
                    .font(.caption)
                    .foregroundStyle(PocketTheme.accent)
            }
            if let keyError {
                Text(keyError)
                    .font(.caption)
                    .foregroundStyle(PocketTheme.red)
            }
        }
        .pocketCard()
    }

    private var modelCard: some View {
        VStack(alignment: .leading, spacing: 14) {
            SectionLabel(title: "Agent")

            HStack {
                Text("Model")
                    .font(.subheadline)
                    .foregroundStyle(PocketTheme.primaryText)
                Spacer()
                Picker("Model", selection: $settings.model) {
                    ForEach(settings.availableModels, id: \.self) { model in
                        Text(model).tag(model)
                    }
                }
                .pickerStyle(.menu)
                .tint(PocketTheme.accent)
            }

            Divider()
                .overlay(PocketTheme.stroke.opacity(0.6))

            HStack {
                Text("Reasoning effort")
                    .font(.subheadline)
                    .foregroundStyle(PocketTheme.primaryText)
                Spacer()
                Picker("Reasoning effort", selection: $settings.reasoningEffort) {
                    ForEach(ReasoningEffort.allCases) { effort in
                        Text(effort.title).tag(effort)
                    }
                }
                .pickerStyle(.menu)
                .tint(PocketTheme.accent)
            }

            Toggle(isOn: $settings.thinkingEnabled) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("Thinking mode")
                        .font(.subheadline)
                        .foregroundStyle(PocketTheme.primaryText)
                    Text("Off by default for predictable tool use. DeepSeek thinking mode may add latency.")
                        .font(.caption)
                        .foregroundStyle(PocketTheme.secondaryText)
                }
            }
            .tint(PocketTheme.accent)

            Divider()
                .overlay(PocketTheme.stroke.opacity(0.6))

            Stepper(value: $settings.maxSteps, in: 3...20) {
                HStack {
                    Text("Maximum steps")
                        .font(.subheadline)
                        .foregroundStyle(PocketTheme.primaryText)
                    Spacer()
                    Text("\(settings.maxSteps)")
                        .font(.subheadline.monospacedDigit())
                        .foregroundStyle(PocketTheme.secondaryText)
                }
            }
            .tint(PocketTheme.accent)

            Toggle(isOn: $settings.showsToolDetails) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("Show tool output")
                        .font(.subheadline)
                        .foregroundStyle(PocketTheme.primaryText)
                    Text("Raw stdout, diffs and file results in the task log.")
                        .font(.caption)
                        .foregroundStyle(PocketTheme.secondaryText)
                }
            }
            .tint(PocketTheme.accent)
        }
        .pocketCard()
    }

    private var languageCard: some View {
        VStack(alignment: .leading, spacing: 12) {
            SectionLabel(title: "Language")
            Picker("Language", selection: $settings.language) {
                ForEach(AppLanguage.allCases) { language in
                    Text(language.title).tag(language)
                }
            }
            .pickerStyle(.segmented)
        }
        .pocketCard()
    }

    private var pluginsCard: some View {
        NavigationLink {
            PluginsView()
        } label: {
            HStack(spacing: 12) {
                IconTile(systemName: "puzzlepiece.extension.fill", tint: PocketTheme.violet, size: 40)
                VStack(alignment: .leading, spacing: 3) {
                    Text("Plugins")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(PocketTheme.primaryText)
                    Text("\(pluginStore.plugins.count) installed · \(pluginStore.plugins.filter(\.enabled).count) enabled")
                        .font(.caption)
                        .foregroundStyle(PocketTheme.secondaryText)
                    if !pluginStore.loadFailures.isEmpty {
                        // A plugin that failed to load is still installed. Saying only the count
                        // hid the difference between "not installed" and "installed, unreadable".
                        Text("\(pluginStore.loadFailures.count) could not be loaded")
                            .font(.caption2)
                            .foregroundStyle(PocketTheme.amber)
                    }
                }
                Spacer()
                Image(systemName: "chevron.right")
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(PocketTheme.secondaryText)
            }
            .padding(14)
            .background {
                RoundedRectangle(cornerRadius: 18, style: .continuous)
                    .fill(PocketTheme.surface)
            }
            .overlay {
                RoundedRectangle(cornerRadius: 18, style: .continuous)
                    .stroke(PocketTheme.stroke.opacity(0.65), lineWidth: 1)
            }
        }
        .buttonStyle(.plain)
    }

    private var runtimeCard: some View {
        VStack(alignment: .leading, spacing: 12) {
            SectionLabel(title: "Local runtime")

            HStack(spacing: 10) {
                IconTile(systemName: "terminal.fill", tint: PocketTheme.accent, size: 40)
                VStack(alignment: .leading, spacing: 2) {
                    // The card described Lua alone, from before there was anything else to
                    // describe. What is local is a choice, and the screen offers it.
                    Text("On-device runtimes")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(PocketTheme.primaryText)
                    Text("Lua 5.4 embedded, or a real Alpine shell and CPython 3.12 interpreted in the guest. Neither uses a JIT or a host subprocess.")
                        .font(.caption)
                        .foregroundStyle(PocketTheme.secondaryText)
                }
            }

            Divider()
                .overlay(PocketTheme.stroke.opacity(0.6))

            VStack(alignment: .leading, spacing: 6) {
                runtimeLine("Available", "base, string, table, math, utf8, coroutine, print")
                runtimeLine("Blocked", "io, os, package, debug, dofile, loadfile")
                runtimeLine("Not available", "shell, fork/exec, Python, Node, network, Xcode")
            }

            Text("iOS apps cannot launch arbitrary system binaries. Unsupported operations fail explicitly; nothing is silently forwarded to a server.")
                .font(.caption2)
                .foregroundStyle(PocketTheme.secondaryText)
        }
        .pocketCard()
    }

    private var jitCard: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                SectionLabel(title: "JIT & Runtime")
                Spacer()
                StatusPill(
                    text: runtime.jit.isAvailable ? "JIT detected" : "No JIT",
                    tint: runtime.jit.isAvailable ? PocketTheme.accent : PocketTheme.amber
                )
            }

            Text(runtime.detail)
                .font(.caption)
                .foregroundStyle(PocketTheme.secondaryText)

            Toggle(isOn: $runtime.preferJIT) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("Prefer JIT acceleration")
                        .font(.subheadline)
                        .foregroundStyle(PocketTheme.primaryText)
                    Text("A toggle cannot grant JIT. Your signature must provide the entitlement; this only controls the preference.")
                        .font(.caption)
                        .foregroundStyle(PocketTheme.secondaryText)
                }
            }
            .tint(PocketTheme.accent)

            // A segmented control rather than a menu: switching the Linux backend is the kind
            // of thing worth doing in one tap, and the four choices fit. The full name of the
            // selected backend is repeated underneath, because a single letter cannot carry
            // the difference between iSH and E2.
            Picker("Runtime preference", selection: $runtime.preferredTier) {
                ForEach(RuntimeTier.allCases) { tier in
                    Text(tier.shortTitle).tag(tier)
                }
            }
            .pickerStyle(.segmented)
            .tint(PocketTheme.accent)

            LabeledContent("Selected backend", value: runtime.preferredTier.title)
                .font(.caption)
            LabeledContent("Tier D session", value: runtime.e2Available ? "running" : "not running")
                .font(.caption)

            Button {
                showE2Smoke = true
            } label: {
                Label("Run the Tier D smoke test", systemImage: "terminal")
            }
            .buttonStyle(.bordered)
            .tint(PocketTheme.accent)

            // Selecting D does not make D active: the label flips only after a command has
            // actually run, so the screen never claims a backend it has not seen work. That
            // rule is right, and it is confusing without being stated.
            if runtime.preferredTier == .tierD && !runtime.e2Available {
                Text("Tier D becomes active the first time it runs a command. Run the smoke test above, or have the agent call run_linux.")
                    .font(.caption)
                    .foregroundStyle(PocketTheme.secondaryText)
            }

            LabeledContent("JIT probe", value: runtime.jit.entitlementSummary)
                .font(.caption)
            LabeledContent("Active backend", value: runtime.backendSummary)
                .font(.caption)
            LabeledContent("Linux session", value: runtime.linuxAvailable ? "running" : "not running")
                .font(.caption)

            if runtime.tierCRequestedButUnavailable {
                Banner(
                    icon: "exclamationmark.triangle",
                    title: "Tier C is experimental",
                    message: "The iSH Alpine backend is not in this build, so the agent falls back to the embedded runtime. Tier D is the one that runs a real shell here.",
                    tint: PocketTheme.amber
                )
            }
        }
        .pocketCard()
    }

    private var darkSwordCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            SectionLabel(title: "DarkSword · Lab")
            Text("Loads the DarkSword chain from this bundle in a WKWebView (probe build: kernel r/w check only). iOS 18.4–18.6.2 unpatched devices.")
                .font(.caption)
                .foregroundStyle(PocketTheme.secondaryText)
            Button {
                showDarkSwordLab = true
            } label: {
                Label("Open DarkSword lab", systemImage: "doc.text.magnifyingglass")
            }
            .buttonStyle(SecondaryButtonStyle())
            .frame(maxWidth: .infinity)
            Text("Coruna: iOS 13.0–17.2.1 kit (Stage1 → Stage2 → Stage3 + payloads). Raw kit, no probe cut.")
                .font(.caption)
                .foregroundStyle(PocketTheme.secondaryText)
            Button {
                showCorunaLab = true
            } label: {
                Label("Open Coruna lab", systemImage: "cross.case")
            }
            .buttonStyle(SecondaryButtonStyle())
            .frame(maxWidth: .infinity)
        }
        .pocketCard()
    }

    private var tierCCard: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                SectionLabel(title: "Tier C · Experimental")
                Spacer()
                StatusPill(text: "Linked", tint: PocketTheme.amber)
            }

            Text("iSH Alpine runs a persistent shell inside this app. run_linux executes in that shell, and the active project is mounted read-write at /workspace, so guest commands see the same files the Swift tools do. It is not in the shipping build: Tier D runs the shell there, with a fresh session per command.")
                .font(.caption)
                .foregroundStyle(PocketTheme.secondaryText)

            Text("GPLv3: distribution requires source/license compliance.")
                .font(.caption2)
                .foregroundStyle(PocketTheme.amber)

            Button {
                showTierCSmoke = true
            } label: {
                Label("Run Tier C smoke test", systemImage: "terminal")
            }
            .buttonStyle(SecondaryButtonStyle())
            .frame(maxWidth: .infinity)

            Button {
                showExecProbe = true
            } label: {
                Label("Execution probe", systemImage: "cpu")
            }
            .buttonStyle(SecondaryButtonStyle())
            .frame(maxWidth: .infinity)

            if runtime.linuxAvailable {
                Button(role: .destructive) {
                    Task { await appState.linuxRuntime.discardSession() }
                } label: {
                    Label("Stop Linux session", systemImage: "stop.circle")
                }
                .buttonStyle(SecondaryButtonStyle())
                .frame(maxWidth: .infinity)
            }
        }
        .pocketCard()
    }

    /// The tool line shown in the compatibility card. Kept beside the card rather than
    /// inline so a test or a check can compare it against the declared tools.
    static var capabilitySummary: String {
        "Mapped now: " + ToolNames.mappedNow.joined(separator: ", ") +
            ".\nNot yet: " + ToolNames.notYet.joined(separator: ", ") + "."
    }

    private var compatibilityCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            SectionLabel(title: "DSH compatibility")

            Text("This build implements a native tool loop and a DSH-inspired filesystem subset. It does not embed the Node/Cordis DSH runtime, so arbitrary DSH plugins are not loadable.")
                .font(.caption)
                .foregroundStyle(PocketTheme.secondaryText)

            // This line said "Not yet: subagents" long after subagent was implemented in
            // AgentRunner, so the app told the user a capability was missing while the
            // model could already call it. Generated from the same list the catalogue uses
            // so it cannot drift again.
            Text(Self.capabilitySummary)
                .font(.caption2.monospaced())
                .foregroundStyle(PocketTheme.primaryText.opacity(0.85))
        }
        .pocketCard()
    }

    private var aboutCard: some View {
        VStack(alignment: .leading, spacing: 8) {
            SectionLabel(title: "About")
            Text("PocketDSH \(version) (\(build))")
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(PocketTheme.primaryText)
            Text("Local-first iOS coding agent. Model inference uses the DeepSeek API; your files stay on this phone.")
                .font(.caption)
                .foregroundStyle(PocketTheme.secondaryText)
            Text("No analytics · no remote workspace · API key in Keychain")
                .font(.caption2)
                .foregroundStyle(PocketTheme.secondaryText.opacity(0.8))
        }
        .pocketCard()
    }

    private var version: String {
        Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "0.1.0"
    }

    /// The build number, shown beside the version.
    ///
    /// The two move independently now: every build of a given day shares a marketing version and
    /// differs only here, so showing one of them still left two installs looking identical.
    private var build: String {
        Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? "?"
    }

    private func runtimeLine(_ label: String, _ value: String) -> some View {
        HStack(alignment: .top, spacing: 8) {
            Text(label)
                .font(.caption2.weight(.semibold))
                .foregroundStyle(PocketTheme.secondaryText)
                .frame(width: 78, alignment: .leading)
            Text(value)
                .font(.caption2.monospaced())
                .foregroundStyle(PocketTheme.primaryText.opacity(0.85))
            Spacer(minLength: 0)
        }
    }

    private func loadKey() {
        apiKeyDraft = keychain.apiKey() ?? ""
    }

    private func saveKey() {
        keyMessage = nil
        keyError = nil
        do {
            try keychain.save(apiKeyDraft)
            keyMessage = keychain.hasKey ? "Saved to Keychain." : "Key removed."
        } catch {
            keyError = error.localizedDescription
        }
    }

    private func testKey() {
        keyMessage = nil
        keyError = nil
        let candidate = apiKeyDraft.isEmpty ? (keychain.apiKey() ?? "") : apiKeyDraft
        guard !candidate.isEmpty else {
            keyError = NSLocalizedString("Enter a key first.", comment: "")
            return
        }
        isTestingKey = true
        // Explicitly main-actor: this Task writes @State when it finishes.
        Task { @MainActor in
            defer { isTestingKey = false }
            do {
                keyMessage = try await DeepSeekClient().verify(
                    apiKey: candidate,
                    model: settings.model
                )
            } catch {
                keyError = error.localizedDescription
            }
        }
    }

    private func removeKey() {
        keyMessage = nil
        keyError = nil
        do {
            try keychain.delete()
            apiKeyDraft = ""
            keyMessage = "Removed from Keychain."
        } catch {
            keyError = error.localizedDescription
        }
    }
}
