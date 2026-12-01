import Foundation

/// Builds the Lisa OS disk: the reference disk with every file we can build
/// from Apple's source put in. The same steps as `make disk`.
struct DiskBuilder: Sendable {
    let source: URL
    let reference: URL
    let output: URL

    enum BuildError: LocalizedError, Equatable {
        case notADiskImage(String)
        case missingTool(String)
        case stepFailed(String)

        var errorDescription: String? {
            switch self {
            case .notADiskImage(let name):
                return "\(name) isn't a Lisa hard disk image."
            case .missingTool(let name):
                return "\(name) is missing from the app. Build the app again from the project."
            case .stepFailed(let details):
                return details
            }
        }
    }

    /// A ProFile image is a whole number of 532-byte blocks (20 tag + 512 data).
    static let blockSize: UInt64 = 532

    static func isDiskImageSize(_ bytes: UInt64) -> Bool {
        bytes > 0 && bytes % blockSize == 0
    }

    static func checkDiskImage(at url: URL) throws {
        let size = (try FileManager.default.attributesOfItem(atPath: url.path)[.size] as? UInt64) ?? 0
        guard isDiskImageSize(size) else {
            throw BuildError.notADiskImage(url.lastPathComponent)
        }
    }

    /// The disk tools run with Python, which comes with Xcode's command-line tools.
    static let python = URL(fileURLWithPath: "/usr/bin/python3")

    static func script(in bundle: Bundle = .main) throws -> URL {
        // lisafs.py and lisaobj.py sit next to it; build_disk.py imports them.
        for helper in ["lisafs", "lisaobj"] where bundle.url(forResource: helper, withExtension: "py") == nil {
            throw BuildError.missingTool("\(helper).py")
        }
        guard let url = bundle.url(forResource: "build_disk", withExtension: "py") else {
            throw BuildError.missingTool("build_disk.py")
        }
        return url
    }

    /// Returns the report of which files on the disk are ours.
    func run() throws -> String {
        let script = try Self.script()
        let work = FileManager.default.temporaryDirectory
            .appendingPathComponent("lisaOS-build-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: work, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: work) }
        let libraries = work.appendingPathComponent("apple_libraries")
        let system = work.appendingPathComponent("system")

        _ = try Self.runTool(Self.python, [script.path, "libraries", reference.path, libraries.path])

        let result = toolchain_build(source.path, system.path, libraries.path, nil)
        guard result.success else {
            let text = withUnsafeBytes(of: result.error_message) { raw in
                String(decoding: raw.prefix { $0 != 0 }, as: UTF8.self)
            }
            throw BuildError.stepFailed(text.isEmpty ? "The source didn't compile." : text)
        }

        return try Self.runTool(Self.python, [script.path, "image", reference.path, system.path, output.path])
    }

    /// Runs a tool to completion and returns what it printed; a nonzero exit is an error carrying that text.
    static func runTool(_ tool: URL, _ arguments: [String]) throws -> String {
        let process = Process()
        process.executableURL = tool
        process.arguments = arguments
        // One pipe for both streams: nothing can stall on a full, unread pipe.
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = pipe
        do {
            try process.run()
        } catch {
            throw BuildError.stepFailed("\(tool.lastPathComponent) couldn't be started: \(error.localizedDescription)")
        }
        let text = String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
        process.waitUntilExit()
        guard process.terminationStatus == 0 else {
            let details = text.trimmingCharacters(in: .whitespacesAndNewlines)
            throw BuildError.stepFailed(details.isEmpty
                ? "\(tool.lastPathComponent) failed with status \(process.terminationStatus)."
                : details)
        }
        return text
    }
}
