import SwiftUI

@main
struct lisaOSApp: App {
    @State private var viewModel = EmulatorViewModel()

    var body: some Scene {
        // One window: there is one Lisa.
        Window("Lisa", id: "lisa") {
            ContentView(viewModel: viewModel)
        }
        .windowStyle(.titleBar)
        .defaultSize(width: 900, height: 520)
        .commands {
            CommandGroup(replacing: .newItem) {
                Button("Open Disk Image…") {
                    viewModel.chooseDiskImage()
                }
                .keyboardShortcut("o", modifiers: [.command])
                .disabled(viewModel.isRunning || viewModel.isBuilding)
            }

            CommandMenu("Machine") {
                Button(viewModel.isRunning ? "Power Off" : "Power On") {
                    viewModel.togglePower()
                }
                .keyboardShortcut("p", modifiers: [.command, .shift])
                .disabled(!viewModel.isRunning && !viewModel.hasDisk)

                Button("Restart") {
                    viewModel.restart()
                }
                .keyboardShortcut("r", modifiers: [.command, .shift])
                .disabled(!viewModel.isRunning)
            }
        }
    }
}
