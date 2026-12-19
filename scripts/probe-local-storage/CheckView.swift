// SPDX-License-Identifier: MIT
import SwiftUI

@main
struct LocalStorageCheck: App {
    var body: some Scene {
        WindowGroup { CheckView() }
    }
}

struct CheckView: View {
    @State private var sample: Sample?
    @State private var busy = false
    @State private var ranOnSimulator = false
    @Environment(\.scenePhase) private var phase
    private var cleanupBlocked: Bool {
        sample?.ordinary.leftMarker == true || sample?.withContext?.leftMarker == true
    }

    private func run() async {
        guard !busy && !cleanupBlocked && phase == .active else { return }
        busy = true
        let reading = await Task.detached(priority: .userInitiated) { LocalCheck.run() }.value
        sample = reading
        busy = false
        #if targetEnvironment(simulator)
        if ProcessInfo.processInfo.arguments.contains("--local-check-ci") {
            // The simulator runner reads fixed status fields from its own app container.
            do {
                let url = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
                try JSONEncoder().encode(reading).write(to: url.appendingPathComponent("sample.json"),
                                                       options: .atomic)
            } catch {
                print("Simulator report unavailable")
            }
        }
        #endif
    }

    var body: some View {
        NavigationStack {
            List {
                Section {
                    Label("仅测试这个 App 自己创建的临时标记", systemImage: "lock.shield")
                        .font(.headline)
                    Text("无需 Apple 账户，也无需输入密码。检查会尝试写入、读回并删除测试标记。")
                        .foregroundStyle(.secondary)
                    #if targetEnvironment(simulator)
                    Label("模拟器对照", systemImage: "desktopcomputer").font(.caption)
                    #else
                    Label("设备测试", systemImage: "iphone").font(.caption)
                    #endif
                }
                Section {
                    Button {
                        Task { await run() }
                    } label: {
                        HStack {
                            Spacer()
                            if busy { ProgressView().tint(.white) }
                            Text(busy ? "正在检查" : sample == nil ? "开始检查" : "再检查一次").bold()
                            Spacer()
                        }.padding(.vertical, 6)
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(busy || phase != .active || cleanupBlocked)
                    .listRowBackground(Color.clear)
                    .listRowInsets(EdgeInsets())
                }
                if let sample {
                    Section("本机验证能力") {
                        LabeledContent("系统能否发起验证") {
                            Text(sample.policyAvailable ? "可用" :
                                    sample.policyError.map { "不可用  \($0)" } ?? "未知")
                        }
                    }
                    TrialView(title: "普通钥匙串读写", trial: sample.ordinary)
                    if let second = sample.withContext {
                        TrialView(title: "使用新的本机验证上下文", trial: second)
                    }
                    Section {
                        if cleanupBlocked {
                            Label("有测试标记未清理，已停止。请保留删除错误码。", systemImage: "exclamationmark.triangle")
                                .foregroundStyle(.orange)
                        }
                        Text("这里的结果只反映当前 App 的读写能力，无法验证 Apple 账户登录或 iCloud 同步。")
                            .foregroundStyle(.secondary)
                    }
                }
            }
            .navigationTitle("本机存储检查")
            .task(id: phase) {
                #if targetEnvironment(simulator)
                if phase == .active && !ranOnSimulator &&
                    ProcessInfo.processInfo.arguments.contains("--local-check-ci") {
                    ranOnSimulator = true
                    await run()
                }
                #endif
            }
        }
    }
}

struct TrialView: View {
    let title: String
    let trial: Trial

    private func row(_ name: String, _ status: Int32?) -> some View {
        LabeledContent(name) {
            if let status {
                if status == 0 {
                    Label("通过", systemImage: "checkmark.circle.fill").foregroundStyle(.green)
                } else {
                    Text("错误  \(status)").foregroundStyle(.orange).monospacedDigit()
                }
            } else {
                Text("未执行").foregroundStyle(.secondary)
            }
        }
    }

    var body: some View {
        Section {
            row("写入", trial.add)
            row("读回", trial.read)
            if let matched = trial.matched {
                LabeledContent("内容核对", value: matched ? "一致" : "不一致")
            }
            row("删除", trial.remove)
        } header: {
            Text(title)
        }
    }
}
