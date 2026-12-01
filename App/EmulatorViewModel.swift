import SwiftUI
import Observation
import AppKit

@Observable
@MainActor
final class EmulatorViewModel {
    var displayImage: CGImage?
    var isRunning = false
    var cpuState = ""
    var statusMessage = "Open a disk image, then click Power On."
    var showDebugger = false

    /// The disk image Power On starts from.
    var diskImageURL: URL?

    var isBuilding = false
    var buildProgress = ""
    /// Set when a build finishes; the window asks whether to start the Lisa from it.
    var builtDiskURL: URL?
    /// A problem to show the user; nil when there is none.
    var alertMessage: String?

    var showLogs = false
    var logText = ""

    private var emulatorTimer: Timer?

    let screenWidth = Int(emu_screen_width())
    let screenHeight = Int(emu_screen_height())

    var hasDisk: Bool { diskImageURL != nil }

    init() {
        emu_init()
    }

    func cleanup() {
        emulatorTimer?.invalidate()
        emulatorTimer = nil
        emu_destroy()
    }

    // MARK: - Disk image

    func chooseDiskImage() {
        let panel = NSOpenPanel()
        panel.title = "Open Disk Image"
        panel.message = "Choose a Lisa hard disk image."
        panel.prompt = "Open"
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        guard panel.runModal() == .OK, let url = panel.url else { return }
        openDiskImage(url: url)
    }

    func openDiskImage(url: URL) {
        do {
            try DiskBuilder.checkDiskImage(at: url)
        } catch {
            alertMessage = error.localizedDescription
            log(error.localizedDescription)
            return
        }
        diskImageURL = url
        statusMessage = "\(url.lastPathComponent) is ready. Click Power On."
        log("Disk image: \(url.path)")
    }

    // MARK: - Power

    /// Every Power On is a cold boot: a new machine with the disk as it is on file.
    func startEmulation() {
        guard let url = diskImageURL else {
            statusMessage = "Open a disk image, then click Power On."
            return
        }
        emu_destroy()
        emu_init()
        guard emu_mount_profile(url.path) else {
            fail("\(url.lastPathComponent) couldn't be opened as a Lisa hard disk image.")
            return
        }
        guard emu_reset() else {
            fail("\(url.lastPathComponent) has no Lisa system to start from.")
            return
        }
        log("Power On: \(url.path)")
        isRunning = true
        statusMessage = "Running"
        _ = emu_run_frame()
        updateDisplay()
        startTimer()
    }

    func stopEmulation() {
        emulatorTimer?.invalidate()
        emulatorTimer = nil
        isRunning = false
        emu_set_running(false)
        displayImage = nil
        if let url = diskImageURL {
            statusMessage = "\(url.lastPathComponent) is ready. Click Power On."
        } else {
            statusMessage = "Open a disk image, then click Power On."
        }
        log("Power Off")
    }

    func togglePower() {
        if isRunning { stopEmulation() } else { startEmulation() }
    }

    func restart() {
        guard isRunning else { return }
        stopEmulation()
        startEmulation()
    }

    /// Pause or resume without losing the machine's state (debugger).
    func togglePause() {
        if emulatorTimer != nil {
            emulatorTimer?.invalidate()
            emulatorTimer = nil
            statusMessage = "Paused"
        } else if isRunning {
            statusMessage = "Running"
            startTimer()
        }
    }

    private func startTimer() {
        emulatorTimer = Timer.scheduledTimer(withTimeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in
            guard let vm = self else { return }
            Task { @MainActor in
                vm.runFrame()
            }
        }
    }

    private func fail(_ message: String) {
        statusMessage = message
        alertMessage = message
        log(message)
    }

    private func runFrame() {
        guard isRunning else { return }

        _ = emu_run_frame()
        updateDisplay()

        if showDebugger {
            updateCPUState()
        }

        if emu_is_halted() {
            updateCPUState()
            log("The processor halted.\n\(cpuState)")
            stopEmulation()
            fail("The Lisa stopped: its processor halted. The log has the details.")
        }
    }

    private func updateDisplay() {
        guard let fbPointer = emu_get_framebuffer() else { return }

        let width = screenWidth
        let height = screenHeight
        let bytesPerRow = width * 4

        let data = Data(bytes: fbPointer, count: width * height * 4)

        guard let provider = CGDataProvider(data: data as CFData) else { return }

        let colorSpace = CGColorSpaceCreateDeviceRGB()
        let bitmapInfo = CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)

        displayImage = CGImage(
            width: width,
            height: height,
            bitsPerComponent: 8,
            bitsPerPixel: 32,
            bytesPerRow: bytesPerRow,
            space: colorSpace,
            bitmapInfo: bitmapInfo,
            provider: provider,
            decode: nil,
            shouldInterpolate: false,
            intent: .defaultIntent
        )
    }

    func updateCPUState() {
        var buffer = [CChar](repeating: 0, count: 1024)
        emu_get_cpu_state(&buffer, 1024)
        cpuState = String(cString: buffer)
    }

    // MARK: - Build from Source

    /// Ask for the three things a build needs, then build in the background.
    func chooseAndBuildFromSource() {
        guard !isBuilding, !isRunning else { return }

        let sourcePanel = NSOpenPanel()
        sourcePanel.title = "Build from Source"
        sourcePanel.message = "Choose the folder with Apple's Lisa OS source code (usually named Lisa_Source)."
        sourcePanel.prompt = "Choose"
        sourcePanel.canChooseFiles = false
        sourcePanel.canChooseDirectories = true
        guard sourcePanel.runModal() == .OK, let sourceURL = sourcePanel.url else { return }
        guard toolchain_validate_source(sourceURL.path) else {
            alertMessage = "\(sourceURL.lastPathComponent) isn't a Lisa OS source folder. Choose the folder that contains LISA_OS."
            return
        }
        // A few routines Apple never released are ours; the toolchain reads them from here.
        let gapfill = sourceURL.deletingLastPathComponent().appendingPathComponent("gapfill")
        guard FileManager.default.fileExists(atPath: gapfill.path) else {
            alertMessage = "The gapfill folder from the LisaEmu project has to be next to \(sourceURL.lastPathComponent). "
                + "Put the source folder inside the project folder and try again."
            return
        }

        let referencePanel = NSOpenPanel()
        referencePanel.title = "Build from Source"
        referencePanel.message = "Choose a Lisa Office System 3.0 hard disk image to start from. "
            + "The files built from source replace Apple's on a copy; this image isn't changed."
        referencePanel.prompt = "Choose"
        referencePanel.canChooseDirectories = false
        guard referencePanel.runModal() == .OK, let referenceURL = referencePanel.url else { return }
        do {
            try DiskBuilder.checkDiskImage(at: referenceURL)
        } catch {
            alertMessage = error.localizedDescription
            return
        }

        let savePanel = NSSavePanel()
        savePanel.title = "Build from Source"
        savePanel.message = "Choose where to save the new disk."
        savePanel.prompt = "Build"
        savePanel.nameFieldStringValue = "LisaOS.image"
        guard savePanel.runModal() == .OK, let outputURL = savePanel.url else { return }
        guard outputURL.standardizedFileURL != referenceURL.standardizedFileURL else {
            alertMessage = "Choose a different name: the new disk can't replace the image it's built from."
            return
        }

        build(DiskBuilder(source: sourceURL, reference: referenceURL, output: outputURL))
    }

    private func build(_ builder: DiskBuilder) {
        isBuilding = true
        showLogs = true
        buildProgress = "Building…"
        statusMessage = "Building the disk from source…"
        log("Building \(builder.output.path) from \(builder.source.path)")

        // The Pascal parser recurses deeply; give it an 8 MB stack.
        let thread = Thread { [weak self] in
            let result = Result { try builder.run() }
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.isBuilding = false
                self.buildProgress = ""
                switch result {
                case .success(let report):
                    self.log(report)
                    self.statusMessage = "\(builder.output.lastPathComponent) is built."
                    self.builtDiskURL = builder.output
                case .failure(let error):
                    self.fail("The build didn't finish. \(error.localizedDescription)")
                }
            }
        }
        thread.stackSize = 8 * 1024 * 1024
        thread.start()
    }

    /// The user's answer to "start the Lisa from the disk just built?".
    func finishBuild(startNow: Bool) {
        guard let url = builtDiskURL else { return }
        builtDiskURL = nil
        openDiskImage(url: url)
        if startNow, diskImageURL == url {
            startEmulation()
        }
    }

    func log(_ message: String) {
        let timestamp = DateFormatter.localizedString(from: Date(), dateStyle: .none, timeStyle: .medium)
        logText += "[\(timestamp)] \(message)\n"
    }

    func clearLogs() {
        logText = ""
    }

    // MARK: - Input

    func keyDown(_ keyCode: UInt16) {
        let lisaKeycode = mapKeyCode(keyCode)
        if lisaKeycode >= 0 {
            emu_key_down(Int32(lisaKeycode))
        }
    }

    func keyUp(_ keyCode: UInt16) {
        let lisaKeycode = mapKeyCode(keyCode)
        if lisaKeycode >= 0 {
            emu_key_up(Int32(lisaKeycode))
        }
    }

    func mouseMove(dx: Int, dy: Int) {
        emu_mouse_move(Int32(dx), Int32(dy))
    }

    func mouseDown() {
        emu_mouse_button(true)
    }

    func mouseUp() {
        emu_mouse_button(false)
    }

    /// Map a macOS virtual keyCode (kVK_ANSI_*) to a Lisa physical keycode.
    /// Lisa keycodes come from Lisa_Source/LISA_OS/LIBS/LIBHW/LIBHW-LEGENDS.TEXT
    /// (Final US layout, Primary section at keycode $40..$7F).
    private func mapKeyCode(_ macKeyCode: UInt16) -> Int {
        let keyMap: [UInt16: Int] = [
            // Letters
            0x00: 0x70, // A
            0x0B: 0x6E, // B
            0x08: 0x6D, // C
            0x02: 0x7B, // D
            0x0E: 0x60, // E
            0x03: 0x69, // F
            0x05: 0x6A, // G
            0x04: 0x6B, // H
            0x22: 0x53, // I
            0x26: 0x54, // J
            0x28: 0x55, // K
            0x25: 0x59, // L
            0x2E: 0x58, // M
            0x2D: 0x6F, // N
            0x1F: 0x5F, // O
            0x23: 0x44, // P
            0x0C: 0x75, // Q
            0x0F: 0x65, // R
            0x01: 0x76, // S
            0x11: 0x66, // T
            0x20: 0x52, // U
            0x09: 0x6C, // V
            0x0D: 0x77, // W
            0x07: 0x7A, // X
            0x10: 0x67, // Y
            0x06: 0x79, // Z

            // Top-row digits
            0x12: 0x74, // 1
            0x13: 0x71, // 2
            0x14: 0x72, // 3
            0x15: 0x73, // 4
            0x17: 0x64, // 5
            0x16: 0x61, // 6
            0x1A: 0x62, // 7
            0x1C: 0x63, // 8
            0x19: 0x50, // 9
            0x1D: 0x51, // 0

            // Punctuation / symbols
            0x1B: 0x40, // -
            0x18: 0x41, // =
            0x2A: 0x42, // \
            0x21: 0x56, // [
            0x1E: 0x57, // ]
            0x29: 0x5A, // ;
            0x27: 0x5B, // '
            0x2B: 0x5D, // ,
            0x2F: 0x5E, // .
            0x2C: 0x4C, // / ?
            0x32: 0x68, // `

            // Control keys
            0x31: 0x5C, // Space
            0x24: 0x48, // Return
            0x30: 0x78, // Tab
            0x33: 0x45, // BackSpace (Delete)
            0x35: 0x20, // Esc → Clear

            // Modifiers — Lisa treats these as real keycodes
            0x38: 0x7E, // Left Shift
            0x3C: 0x7E, // Right Shift
            0x39: 0x7D, // Caps Lock
            0x3A: 0x7C, // Left Option
            0x3D: 0x7C, // Right Option (treat as L-Option)
            0x37: 0x7F, // Left Command (Apple/Command)
            0x36: 0x7F, // Right Command

            // Arrow keys
            0x7B: 0x22, // Left
            0x7C: 0x23, // Right
            0x7D: 0x2B, // Down
            0x7E: 0x27, // Up
        ]
        return keyMap[macKeyCode] ?? -1
    }
}
