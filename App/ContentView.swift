import SwiftUI

struct ContentView: View {
    @Bindable var viewModel: EmulatorViewModel

    var body: some View {
        VStack(spacing: 0) {
            LisaDisplayView(viewModel: viewModel)
                .frame(minWidth: 720, minHeight: 364)

            HStack {
                Circle()
                    .fill(viewModel.isRunning ? Color.green : Color.red)
                    .frame(width: 8, height: 8)

                Text(viewModel.statusMessage)
                    .font(.system(size: 11, design: .monospaced))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)

                Spacer()

                if viewModel.isBuilding {
                    ProgressView()
                        .controlSize(.small)
                    Text(viewModel.buildProgress)
                        .font(.system(size: 10))
                        .foregroundStyle(.secondary)
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
            .background(Color(nsColor: .controlBackgroundColor))

            // Logs panel
            if viewModel.showLogs {
                VStack(alignment: .leading, spacing: 0) {
                    HStack {
                        Text("Logs")
                            .font(.system(size: 11, weight: .semibold))
                        Spacer()
                        Button("Copy") {
                            NSPasteboard.general.clearContents()
                            NSPasteboard.general.setString(viewModel.logText, forType: .string)
                        }
                        .controlSize(.small)
                        Button("Clear") {
                            viewModel.clearLogs()
                        }
                        .controlSize(.small)
                    }
                    .padding(.horizontal, 8)
                    .padding(.vertical, 4)

                    ScrollView {
                        Text(viewModel.logText.isEmpty ? "No logs yet." : viewModel.logText)
                            .font(.system(size: 11, design: .monospaced))
                            .foregroundStyle(viewModel.logText.isEmpty ? .secondary : .primary)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .textSelection(.enabled)
                            .padding(8)
                    }
                    .frame(height: 150)
                    .background(Color(nsColor: .textBackgroundColor))
                }
                .background(Color(nsColor: .controlBackgroundColor))
            }
        }
        .toolbar {
            ToolbarItem(placement: .automatic) {
                Button {
                    viewModel.chooseDiskImage()
                } label: {
                    Label("Open Disk Image", systemImage: "externaldrive")
                        .labelStyle(.titleAndIcon)
                }
                .help("Choose a Lisa hard disk image to start from")
                .disabled(viewModel.isRunning || viewModel.isBuilding)
            }

            ToolbarItem(placement: .automatic) {
                Button {
                    viewModel.togglePower()
                } label: {
                    Label(
                        viewModel.isRunning ? "Power Off" : "Power On",
                        systemImage: viewModel.isRunning ? "power.circle.fill" : "power.circle"
                    )
                    .labelStyle(.titleAndIcon)
                }
                .disabled(!viewModel.isRunning && !viewModel.hasDisk)
                .help(viewModel.isRunning
                      ? "Turn the Lisa off"
                      : (viewModel.hasDisk ? "Turn the Lisa on" : "Open a disk image first"))
            }

            ToolbarItem(placement: .automatic) {
                Button {
                    viewModel.restart()
                } label: {
                    Label("Restart", systemImage: "arrow.counterclockwise")
                        .labelStyle(.titleAndIcon)
                }
                .help("Restart the Lisa")
                .disabled(!viewModel.isRunning)
            }

            ToolbarItem(placement: .automatic) {
                Menu {
                    Button("Build from Source…") {
                        viewModel.chooseAndBuildFromSource()
                    }
                    .disabled(viewModel.isBuilding || viewModel.isRunning)
                    Divider()
                    Button("CPU Debugger") {
                        viewModel.updateCPUState()
                        viewModel.showDebugger.toggle()
                    }
                    Button(viewModel.showLogs ? "Hide Logs" : "Show Logs") {
                        viewModel.showLogs.toggle()
                    }
                } label: {
                    Label("Developer", systemImage: "wrench.and.screwdriver")
                        .labelStyle(.titleAndIcon)
                }
                .help("Build the Lisa OS disk from source, and debugging tools")
            }
        }
        .alert("The disk is ready", isPresented: Binding(
            get: { viewModel.builtDiskURL != nil },
            set: { if !$0 { viewModel.finishBuild(startNow: false) } }
        )) {
            Button("Start the Lisa") { viewModel.finishBuild(startNow: true) }
            Button("Not Now", role: .cancel) { viewModel.finishBuild(startNow: false) }
        } message: {
            Text("\(viewModel.builtDiskURL?.lastPathComponent ?? "The disk") was built from source. Start the Lisa from it now?")
        }
        .alert("Something went wrong", isPresented: Binding(
            get: { viewModel.alertMessage != nil },
            set: { if !$0 { viewModel.alertMessage = nil } }
        )) {
            Button("OK", role: .cancel) { viewModel.alertMessage = nil }
        } message: {
            Text(viewModel.alertMessage ?? "")
        }
        .sheet(isPresented: $viewModel.showDebugger) {
            DebuggerView(viewModel: viewModel)
        }
    }
}

struct DebuggerView: View {
    var viewModel: EmulatorViewModel

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                Text("CPU Debugger")
                    .font(.headline)
                Spacer()
                Button("Close") {
                    viewModel.showDebugger = false
                }
            }

            ScrollView {
                Text(viewModel.cpuState)
                    .font(.system(size: 12, design: .monospaced))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .textSelection(.enabled)
            }
            .padding(8)
            .background(Color.black.opacity(0.8))
            .foregroundStyle(.green)
            .clipShape(RoundedRectangle(cornerRadius: 4))

            HStack {
                Button("Copy") {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(viewModel.cpuState, forType: .string)
                }
                .buttonStyle(.bordered)

                Button("Step") {
                    _ = emu_run_frame()
                    viewModel.updateCPUState()
                }
                .buttonStyle(.bordered)

                Button("Pause/Resume") {
                    viewModel.togglePause()
                }
                .buttonStyle(.bordered)
            }
        }
        .padding()
        .frame(minWidth: 500, minHeight: 300)
    }
}

#Preview {
    ContentView(viewModel: EmulatorViewModel())
}
