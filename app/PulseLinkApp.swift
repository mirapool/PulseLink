// PulseLink.app: a small window around the clocklink bridge.
//
// Opening the app starts the bundled `clocklink` (Contents/MacOS) on the chosen
// MIDI source and shows its log. Changing a setting and pressing Apply restarts
// the bridge. Closing the window or quitting sends the bridge Ctrl-C (SIGINT),
// so it stops Link transport and leaves the session cleanly, then the app exits.

import AppKit
import CoreMIDI

private enum Pref {
  static let source = "midiSource"
  static let quantum = "quantum"
  static let offsetMs = "offsetMs"
}

final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuDelegate {
  private var window: NSWindow!
  private var statusLabel: NSTextField!
  private var textView: NSTextView!
  private var restartButton: NSButton!
  private var sourcePopup: NSPopUpButton!
  private var quantumField: NSTextField!
  private var offsetField: NSTextField!

  private var process: Process?
  private var pending = ""          // partial output line
  private var quitting = false
  private var restartPending = false

  // State parsed from the log
  private var midi = "waiting"
  private var transport = "stopped"
  private var peers = 0

  private let defaults = UserDefaults.standard

  func applicationDidFinishLaunching(_ note: Notification) {
    defaults.register(defaults: [Pref.quantum: 4.0, Pref.offsetMs: 0.0])
    buildMenu()
    buildWindow()
    warnIfOtherBridgeRunning()
    // Ask for the MIDI source on first run, or when the saved one isn't there.
    // A source given on the command line (-midiSource NAME) or PULSELINK_ARGS skips this.
    let saved = defaults.string(forKey: Pref.source)
    let fromArgs = defaults.volatileDomain(forName: UserDefaults.argumentDomain)[Pref.source] != nil
      || !(ProcessInfo.processInfo.environment["PULSELINK_ARGS"] ?? "").isEmpty
    if fromArgs {
      startBridge()
    } else if saved == nil {
      promptForSource(firstRun: true) { [weak self] in self?.startBridge() }
    } else if let s = saved, !Self.midiSources().contains(where: { $0.title == s }) {
      promptForSource(firstRun: false) { [weak self] in self?.startBridge() }
    } else {
      startBridge()
    }
  }

  // MARK: - MIDI source dialog

  /// Sheet asking which MIDI source carries the DAW's clock. The name can be
  /// picked from the list or typed, so a bus that doesn't exist yet works too:
  /// the bridge waits for it and connects when it appears.
  private func promptForSource(firstRun: Bool, then done: (() -> Void)? = nil) {
    let alert = NSAlert()
    let saved = defaults.string(forKey: Pref.source)
    if firstRun {
      alert.messageText = "Which MIDI source carries your DAW's clock?"
    } else if let s = saved, !Self.midiSources().contains(where: { $0.title == s }) {
      alert.messageText = "MIDI source \"\(s)\" isn't available"
    } else {
      alert.messageText = "Choose the MIDI source"
    }
    alert.informativeText = """
      Pick a source or type the name of an IAC bus. Use a bus that only carries \
      clock for PulseLink, not one already used for other MIDI connections.

      To make one: Audio MIDI Setup ▸ Window ▸ Show MIDI Studio ▸ IAC Driver, \
      add a port (for example "PulseLink Clock"), then send your DAW's MIDI clock to it. \
      A name that doesn't exist yet is fine: PulseLink connects when it appears.
      """
    let sources = Self.midiSources()
    let box = NSComboBox(frame: NSRect(x: 0, y: 0, width: 300, height: 26))
    box.completes = true
    box.addItems(withObjectValues: sources.map { $0.isIAC ? $0.title + "  (IAC)" : $0.title })
    box.stringValue = saved ?? Self.defaultSource() ?? "PulseLink Clock"
    alert.accessoryView = box
    alert.addButton(withTitle: "Use This Source")
    alert.addButton(withTitle: firstRun ? "Use Suggested" : "Keep \"\(saved ?? "")\"")
    alert.addButton(withTitle: "Open Audio MIDI Setup")
    alert.window.initialFirstResponder = box

    alert.beginSheetModal(for: window) { [weak self] resp in
      guard let self else { return }
      switch resp {
      case .alertFirstButtonReturn:
        let name = box.stringValue.replacingOccurrences(of: "  (IAC)", with: "")
          .trimmingCharacters(in: .whitespaces)
        if !name.isEmpty { self.defaults.set(name, forKey: Pref.source) }
      case .alertThirdButtonReturn:
        NSWorkspace.shared.open(URL(fileURLWithPath: "/System/Applications/Utilities/Audio MIDI Setup.app"))
        // Ask again once the bus has been made.
        DispatchQueue.main.async { self.promptForSource(firstRun: firstRun, then: done) }
        return
      default:
        if self.defaults.string(forKey: Pref.source) == nil, let s = Self.defaultSource() {
          self.defaults.set(s, forKey: Pref.source)
        }
      }
      self.refreshSourceMenu()
      done?()
    }
  }

  @objc private func chooseSource(_ sender: Any?) {
    promptForSource(firstRun: false) { [weak self] in self?.applyCurrentSettings() }
  }

  // MARK: - Settings

  /// MIDI sources as shown in the menu: the display name ("828 MIDI", "Pulse").
  /// clocklink's --port matches it exactly against the name or display name.
  private static func midiSources() -> [(title: String, isIAC: Bool)] {
    (0..<MIDIGetNumberOfSources()).compactMap { i in
      let ep = MIDIGetSource(i)
      func prop(_ obj: MIDIObjectRef, _ key: CFString) -> String? {
        var v: Unmanaged<CFString>?
        guard MIDIObjectGetStringProperty(obj, key, &v) == noErr else { return nil }
        return v?.takeRetainedValue() as String?
      }
      let display = (prop(ep, kMIDIPropertyDisplayName) ?? prop(ep, kMIDIPropertyName) ?? "")
        .trimmingCharacters(in: .whitespaces)
      guard !display.isEmpty else { return nil }
      var entity = MIDIEntityRef(), device = MIDIDeviceRef()
      var owner = prop(ep, kMIDIPropertyDriverOwner) ?? ""
      if owner.isEmpty, MIDIEndpointGetEntity(ep, &entity) == noErr,
         MIDIEntityGetDevice(entity, &device) == noErr {
        owner = prop(device, kMIDIPropertyDriverOwner) ?? ""
      }
      return (display, owner.localizedCaseInsensitiveContains("IAC"))
    }
  }

  /// First run: prefer an IAC bus, else the first source.
  private static func defaultSource() -> String? {
    let all = midiSources()
    return (all.first { $0.isIAC } ?? all.first)?.title
  }

  private var bridgeArgs: [String] {
    // PULSELINK_ARGS (space-separated) overrides everything, for testing.
    if let s = ProcessInfo.processInfo.environment["PULSELINK_ARGS"], !s.isEmpty {
      return s.split(separator: " ").map(String.init)
    }
    var args: [String] = []
    if let src = defaults.string(forKey: Pref.source) { args += ["--port", src] }
    args += ["--quantum", Self.num(defaults.double(forKey: Pref.quantum))]
    let off = defaults.double(forKey: Pref.offsetMs)
    if off != 0 { args += ["--offset-ms", Self.num(off)] }
    return args
  }

  private static func num(_ v: Double) -> String {
    v == v.rounded() ? String(Int(v)) : String(v)
  }

  private func refreshSourceMenu() {
    let current = defaults.string(forKey: Pref.source)
    let present = Self.midiSources().map(\.title)
    var names = present
    if let c = current, !names.contains(c) { names.append(c) } // keep a missing choice visible
    sourcePopup.removeAllItems()
    if names.isEmpty {
      sourcePopup.addItem(withTitle: "No MIDI sources")
      sourcePopup.isEnabled = false
      return
    }
    sourcePopup.isEnabled = true
    sourcePopup.addItems(withTitles: names)
    if let c = current {
      sourcePopup.selectItem(withTitle: c)
      if !present.contains(c) { sourcePopup.selectedItem?.title = c + " (not present)" }
    }
  }

  func menuNeedsUpdate(_ menu: NSMenu) {
    // Re-list sources each time the popup opens (IAC buses come and go).
    let selected = defaults.string(forKey: Pref.source)
    var names = Self.midiSources().map(\.title)
    if let c = selected, !names.contains(c) { names.append(c) }
    menu.removeAllItems()
    for n in names { menu.addItem(withTitle: n, action: nil, keyEquivalent: "") }
    if let c = selected { sourcePopup.selectItem(withTitle: c) }
  }

  @objc private func apply(_ sender: Any?) {
    let q = quantumField.doubleValue, off = offsetField.doubleValue
    guard q > 0 else {
      append("Bar length must be greater than 0 beats.\n")
      quantumField.doubleValue = defaults.double(forKey: Pref.quantum)
      return
    }
    if let title = sourcePopup.selectedItem?.title, sourcePopup.isEnabled {
      defaults.set(title.replacingOccurrences(of: " (not present)", with: ""), forKey: Pref.source)
    }
    defaults.set(q, forKey: Pref.quantum)
    defaults.set(off, forKey: Pref.offsetMs)
    applyCurrentSettings()
  }

  /// Restart the bridge with the saved settings.
  private func applyCurrentSettings() {
    if let p = process, p.isRunning {
      restartPending = true
      statusLabel.stringValue = "Restarting bridge…"
      p.interrupt()
    } else {
      startBridge()
    }
  }

  // MARK: - Bridge process

  private func bridgeURL() -> URL {
    Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/clocklink")
  }

  private func startBridge() {
    midi = "waiting"
    transport = "stopped"
    peers = 0
    let p = Process()
    p.executableURL = bridgeURL()
    p.arguments = bridgeArgs
    let pipe = Pipe()
    p.standardOutput = pipe
    p.standardError = pipe
    pipe.fileHandleForReading.readabilityHandler = { [weak self] h in
      let data = h.availableData
      guard !data.isEmpty, let s = String(data: data, encoding: .utf8) else { return }
      DispatchQueue.main.async { self?.consume(s) }
    }
    p.terminationHandler = { [weak self] proc in
      DispatchQueue.main.async { self?.bridgeEnded(proc) }
    }
    do {
      try p.run()
      process = p
      restartButton.isHidden = true
      append("── clocklink \(bridgeArgs.joined(separator: " ")) ──\n")
      updateStatus()
    } catch {
      append("Could not start clocklink at \(bridgeURL().path): \(error.localizedDescription)\n")
      statusLabel.stringValue = "Bridge not running"
      restartButton.isHidden = false
    }
  }

  private func bridgeEnded(_ proc: Process) {
    (proc.standardOutput as? Pipe)?.fileHandleForReading.readabilityHandler = nil
    process = nil
    if quitting {
      NSApp.reply(toApplicationShouldTerminate: true)
      return
    }
    if restartPending {
      restartPending = false
      startBridge()
      return
    }
    append("── clocklink exited (status \(proc.terminationStatus)) ──\n")
    statusLabel.stringValue = "Bridge stopped. Link is no longer driven by the MIDI clock."
    restartButton.isHidden = false
  }

  @objc private func restart(_ sender: Any?) { startBridge() }

  // Another clocklink bridge in the same Link session fights this one.
  private func warnIfOtherBridgeRunning() {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/bin/ps")
    p.arguments = ["-axo", "pid=,command="]
    let pipe = Pipe()
    p.standardOutput = pipe
    guard (try? p.run()) != nil else { return }
    // Read before waiting: ps output can exceed the pipe buffer.
    let data = pipe.fileHandleForReading.readDataToEndOfFile()
    p.waitUntilExit()
    let out = String(data: data, encoding: .utf8) ?? ""
    let others = out.split(separator: "\n").filter {
      $0.contains("clocklink") && !$0.contains("--monitor") && !$0.contains("--list") &&
        !$0.contains("--watch") && !$0.contains(Bundle.main.bundlePath)
    }
    if !others.isEmpty {
      append("WARNING: another clocklink bridge is already running. Two bridges in one Link "
             + "session fight each other. Stop it (Ctrl-C in its Terminal):\n")
      others.forEach { append("   \($0.trimmingCharacters(in: .whitespaces))\n") }
    }
  }

  // MARK: - Log and status

  private func consume(_ s: String) {
    pending += s
    while let r = pending.range(of: "\n") {
      let line = String(pending[..<r.lowerBound])
      pending.removeSubrange(..<r.upperBound)
      parse(line)
      append(line + "\n")
    }
    updateStatus()
  }

  private func parse(_ line: String) {
    if let r = line.range(of: "Link peers: ") {
      peers = Int(line[r.upperBound...].prefix { $0.isNumber }) ?? peers
    } else if line.contains("MIDI connected") {
      midi = "connected"
    } else if line.contains("MIDI source lost") || line.contains("not found; waiting") {
      midi = "source not found - waiting"
    } else if line.contains("Link PLAY") {
      transport = "playing"
    } else if line.contains(" INFO STOP (") || line.contains("stopping Link") {
      transport = "stopped"
    }
  }

  private func updateStatus() {
    guard process != nil, !restartPending else { return }
    let peerText: String
    switch peers {
    case 0: peerText = "no Link peers yet"
    case 1: peerText = "1 Link peer"
    default: peerText = "\(peers) Link peers"
    }
    statusLabel.stringValue = "MIDI: \(midi)   ·   Link: \(transport)   ·   \(peerText)"
  }

  private func append(_ s: String) {
    guard let storage = textView.textStorage else { return }
    let atBottom = textView.visibleRect.maxY >= textView.bounds.maxY - 20
    let attrs: [NSAttributedString.Key: Any] = [
      .font: NSFont.monospacedSystemFont(ofSize: 11, weight: .regular),
      .foregroundColor: NSColor.textColor,
    ]
    storage.append(NSAttributedString(string: s, attributes: attrs))
    let maxChars = 400_000
    if storage.length > maxChars {
      storage.deleteCharacters(in: NSRange(location: 0, length: storage.length - maxChars / 2))
    }
    if atBottom { textView.scrollToEndOfDocument(nil) }
  }

  // MARK: - Quit: Ctrl-C the bridge, wait for it, then exit

  func applicationShouldTerminateAfterLastWindowClosed(_ app: NSApplication) -> Bool { true }

  func applicationShouldTerminate(_ app: NSApplication) -> NSApplication.TerminateReply {
    guard let p = process, p.isRunning else { return .terminateNow }
    quitting = true
    statusLabel.stringValue = "Stopping bridge…"
    p.interrupt() // SIGINT: clocklink stops Link transport and leaves the session
    DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
      if p.isRunning { p.terminate() }
      DispatchQueue.main.asyncAfter(deadline: .now() + 1) { NSApp.reply(toApplicationShouldTerminate: true) }
    }
    return .terminateLater
  }

  // MARK: - UI

  private func label(_ s: String) -> NSTextField {
    let l = NSTextField(labelWithString: s)
    l.font = NSFont.systemFont(ofSize: 12)
    return l
  }

  private func numberField(_ value: Double, width: CGFloat, tip: String) -> NSTextField {
    let f = NSTextField(string: Self.num(value))
    f.alignment = .right
    f.toolTip = tip
    f.widthAnchor.constraint(equalToConstant: width).isActive = true
    return f
  }

  private func buildWindow() {
    window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 780, height: 460),
                      styleMask: [.titled, .closable, .miniaturizable, .resizable],
                      backing: .buffered, defer: false)
    window.title = "PulseLink - MIDI clock → Ableton Link"
    window.delegate = self
    window.setFrameAutosaveName("PulseLinkMain")
    if window.frame.origin == .zero { window.center() }

    sourcePopup = NSPopUpButton(frame: .zero, pullsDown: false)
    sourcePopup.menu?.delegate = self
    sourcePopup.toolTip = "The MIDI source your DAW sends clock to (e.g. an IAC bus)"
    sourcePopup.widthAnchor.constraint(greaterThanOrEqualToConstant: 200).isActive = true
    refreshSourceMenu()

    quantumField = numberField(defaults.double(forKey: Pref.quantum), width: 50,
                               tip: "Bar length in quarter-note beats: 4 for 4/4, 3 for 3/4 or 6/8")
    offsetField = numberField(defaults.double(forKey: Pref.offsetMs), width: 60,
                              tip: "Latency trim in ms: positive = Link later, negative = earlier")
    let otherButton = NSButton(title: "Other…", target: self, action: #selector(chooseSource(_:)))
    otherButton.toolTip = "Type a MIDI source name, e.g. a custom IAC bus"
    let applyButton = NSButton(title: "Apply", target: self, action: #selector(apply(_:)))
    applyButton.keyEquivalent = "\r"

    let settings = NSStackView(views: [
      label("MIDI source"), sourcePopup, otherButton,
      label("Bar length (beats)"), quantumField,
      label("Offset (ms)"), offsetField, applyButton,
    ])
    settings.orientation = .horizontal
    settings.alignment = .centerY
    settings.spacing = 6
    settings.setCustomSpacing(16, after: otherButton)
    settings.setCustomSpacing(16, after: quantumField)
    settings.setCustomSpacing(12, after: offsetField)

    statusLabel = NSTextField(labelWithString: "Starting…")
    statusLabel.font = NSFont.systemFont(ofSize: 13, weight: .medium)
    statusLabel.lineBreakMode = .byTruncatingTail
    statusLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

    restartButton = NSButton(title: "Restart bridge", target: self, action: #selector(restart(_:)))
    restartButton.isHidden = true

    let top = NSStackView(views: [statusLabel, restartButton])
    top.orientation = .horizontal
    top.alignment = .centerY

    let scroll = NSTextView.scrollableTextView()
    textView = scroll.documentView as? NSTextView
    textView.isEditable = false
    textView.isRichText = false
    textView.textContainerInset = NSSize(width: 6, height: 6)

    let hint = NSTextField(labelWithString:
      "Run one bridge per Link session. Close this window to stop the bridge.")
    hint.font = NSFont.systemFont(ofSize: 11)
    hint.textColor = .secondaryLabelColor

    let stack = NSStackView(views: [settings, top, scroll, hint])
    stack.orientation = .vertical
    stack.alignment = .leading
    stack.spacing = 8
    stack.edgeInsets = NSEdgeInsets(top: 12, left: 12, bottom: 10, right: 12)
    stack.translatesAutoresizingMaskIntoConstraints = false

    let content = NSView()
    content.addSubview(stack)
    NSLayoutConstraint.activate([
      stack.leadingAnchor.constraint(equalTo: content.leadingAnchor),
      stack.trailingAnchor.constraint(equalTo: content.trailingAnchor),
      stack.topAnchor.constraint(equalTo: content.topAnchor),
      stack.bottomAnchor.constraint(equalTo: content.bottomAnchor),
      scroll.widthAnchor.constraint(equalTo: stack.widthAnchor, constant: -24),
      top.widthAnchor.constraint(equalTo: stack.widthAnchor, constant: -24),
    ])
    window.contentView = content
    window.makeKeyAndOrderFront(nil)
    NSApp.activate(ignoringOtherApps: true)
  }

  private func buildMenu() {
    let main = NSMenu()
    let appItem = NSMenuItem()
    main.addItem(appItem)
    let appMenu = NSMenu()
    appMenu.addItem(withTitle: "Choose MIDI Source…", action: #selector(chooseSource(_:)), keyEquivalent: ",")
    appMenu.addItem(.separator())
    appMenu.addItem(withTitle: "Quit PulseLink", action: #selector(NSApplication.terminate(_:)),
                    keyEquivalent: "q")
    appItem.submenu = appMenu

    let editItem = NSMenuItem()
    main.addItem(editItem)
    let editMenu = NSMenu(title: "Edit")
    editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
    editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
    editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
    editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
    editItem.submenu = editMenu
    NSApp.mainMenu = main
  }
}

let app = NSApplication.shared
let delegate = AppDelegate()
// SIGTERM (logout, `kill`) quits the same way as closing the window.
signal(SIGTERM, SIG_IGN)
let termSource = DispatchSource.makeSignalSource(signal: SIGTERM, queue: .main)
termSource.setEventHandler {
  // Via the run loop, not inside this main-queue block: terminate runs a nested
  // loop that must still be able to drain the main queue.
  NSApp.perform(#selector(NSApplication.terminate(_:)), with: nil, afterDelay: 0)
}
termSource.resume()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
