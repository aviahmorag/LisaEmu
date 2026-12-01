import Foundation
import Testing
@testable import lisaOS

struct DiskBuilderTests {

    @Test func diskImageSizeIsAWholeNumberOfBlocks() {
        #expect(DiskBuilder.isDiskImageSize(532))
        #expect(DiskBuilder.isDiskImageSize(94_208 * 532))
        #expect(!DiskBuilder.isDiskImageSize(0))
        #expect(!DiskBuilder.isDiskImageSize(531))
        #expect(!DiskBuilder.isDiskImageSize(94_208 * 512))
    }

    @Test func checkDiskImageRejectsOtherFiles() throws {
        let folder = FileManager.default.temporaryDirectory
            .appendingPathComponent("lisaOS-tests-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: folder) }

        let good = folder.appendingPathComponent("good.image")
        try Data(count: 532 * 4).write(to: good)
        try DiskBuilder.checkDiskImage(at: good)

        let bad = folder.appendingPathComponent("notes.txt")
        try Data(count: 100).write(to: bad)
        #expect(throws: DiskBuilder.BuildError.notADiskImage("notes.txt")) {
            try DiskBuilder.checkDiskImage(at: bad)
        }
        #expect(throws: (any Error).self) {
            try DiskBuilder.checkDiskImage(at: folder.appendingPathComponent("missing.image"))
        }
    }

    @Test func diskToolsAreInTheApp() throws {
        let script = try DiskBuilder.script(in: Bundle(for: EmulatorViewModel.self))
        #expect(script.lastPathComponent == "build_disk.py")
    }

    @Test func runToolReportsOutputAndFailure() throws {
        let echo = URL(fileURLWithPath: "/bin/echo")
        #expect(try DiskBuilder.runTool(echo, ["built"]) == "built\n")
        #expect(throws: DiskBuilder.BuildError.self) {
            try DiskBuilder.runTool(URL(fileURLWithPath: "/usr/bin/false"), [])
        }
        #expect(throws: DiskBuilder.BuildError.self) {
            try DiskBuilder.runTool(URL(fileURLWithPath: "/nonexistent/tool"), [])
        }
    }
}
