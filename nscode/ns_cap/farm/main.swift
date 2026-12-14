import Foundation
import Network
import CryptoKit

let fm = FileManager.default
let args = CommandLine.arguments
guard args.count >= 2 else { exit(2) }
let trainer = URL(fileURLWithPath: args[1])
let codeFile = trainer.deletingLastPathComponent().appendingPathComponent("pairing-code")
if !fm.fileExists(atPath: codeFile.path) {
    let alphabet = Array("ABCDEFGHJKLMNPQRSTUVWXYZ23456789")
    let key = String((0..<16).map { _ in alphabet.randomElement()! })
    guard fm.createFile(atPath: codeFile.path, contents: Data(key.utf8), attributes: [.posixPermissions: 0o600]) else { exit(1) }
}
let code = try String(contentsOf: codeFile, encoding: .utf8)
guard code.count == 16 else { throw FarmError("Invalid pairing code file.") }
let port = NWEndpoint.Port(rawValue: FarmProtocol.port)!

// Keep completed models and the ordered journal outside the build tree.
// Only UUIDs become paths. An interrupted run restarts from its saved input.
actor FarmQueue {
    let root: URL
    let executable: URL
    private var jobs: [FarmJob]
    private var worker: Process?

    init(root: URL, executable: URL) throws {
        self.root = root
        self.executable = executable
        try fm.createDirectory(at: root, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        let journal = root.appendingPathComponent("queue.json")
        var saved: [FarmJob] = []
        if fm.fileExists(atPath: journal.path) {
            saved = try JSONDecoder().decode([FarmJob].self, from: Data(contentsOf: journal))
        }
        for i in saved.indices where saved[i].state == .training {
            saved[i].state = .queued
        }
        jobs = saved
    }

    private func dir(_ id: UUID) -> URL { root.appendingPathComponent(id.uuidString) }

    private func save() throws {
        try JSONEncoder().encode(jobs).write(to: root.appendingPathComponent("queue.json"), options: .atomic)
    }

    func submit(_ data: Data, name: String, detail: Bool, voxel: Bool) throws -> FarmJob {
        guard jobs.count < 500, jobs.filter({ $0.state == .queued }).count < 32 else {
            throw FarmError("Queue full. Remove old tasks or wait for training to finish.")
        }
        guard ["CAP1","CAP2","CAP3","CAP4","CAP5"].contains(String(decoding: data.prefix(4), as: UTF8.self)),
              !name.isEmpty, name.utf8.count <= 255, !name.contains("/"), !name.hasPrefix("."),
              name.rangeOfCharacter(from: .controlCharacters) == nil else { throw FarmError("Invalid scan.") }
        let job = FarmJob(id: UUID(), name: name, detail: detail, voxel: voxel, created: Date(), digest: Data(SHA256.hash(data: data)))
        let folder = dir(job.id)
        try fm.createDirectory(at: folder, withIntermediateDirectories: false)
        do {
            try data.write(to: folder.appendingPathComponent("input.nscap"), options: .atomic)
            jobs.append(job)
            try save()
        } catch {
            jobs.removeAll { $0.id == job.id }
            try? fm.removeItem(at: folder)
            throw error
        }
        advance()
        return job
    }

    func list() -> [FarmJob] {
        var result = jobs
        if let i = result.firstIndex(where: { $0.state == .training }),
           let text = try? String(contentsOf: dir(result[i].id).appendingPathComponent("progress"), encoding: .utf8) {
            result[i].progress = min(999, max(0, Int(text) ?? 0))
        }
        return result
    }

    func advance() {
        guard worker == nil else { return }
        while let i = jobs.firstIndex(where: { $0.state == .queued }) {
            let id = jobs[i].id
            let folder = dir(id)
            let task = Process()
            task.executableURL = executable
            let progress = folder.appendingPathComponent("progress")
            try? fm.removeItem(at: progress)
            var env = ["NS_ARG0": folder.appendingPathComponent("input.nscap").path,
                       "NS_ARG1": folder.appendingPathComponent("output.nsgs").path,
                       "NS_CAP_PROGRESS": progress.path]
            if jobs[i].voxel == true { env["NS_ARG2"] = "--voxel" }
            else { env["NS_ARG2"] = jobs[i].detail ? "--detail" : "--standard" }
            task.environment = env
            task.terminationHandler = { process in
                Task { await self.finished(id, status: process.terminationStatus) }
            }
            do {
                jobs[i].state = .training
                try save()
                try task.run()
                worker = task
                return
            } catch {
                jobs[i].state = .failed
                jobs[i].error = "Could not launch trainer."
                try? save()
            }
        }
    }

    private func finished(_ id: UUID, status: Int32) {
        worker = nil
        defer { advance() }
        guard let i = jobs.firstIndex(where: { $0.id == id }) else { return }
        let folder = dir(id)
        if jobs[i].state != .cancelled {
            let result = folder.appendingPathComponent("output.nsgs")
            if status == 0, fm.fileExists(atPath: result.path) {
                jobs[i].state = .ready
                jobs[i].progress = 1000
            } else {
                jobs[i].state = .failed
                jobs[i].error = "Training failed (exit \(status)). Check the Farm log."
            }
        }
        do {
            try save()
            if jobs[i].state == .failed {
                // Keep the scan for reproduction until the user removes the job.
                try? fm.removeItem(at: folder.appendingPathComponent("output.nsgs"))
                return
            }
            try? fm.removeItem(at: folder.appendingPathComponent("input.nscap"))
            try? fm.removeItem(at: folder.appendingPathComponent("progress"))
            if jobs[i].state != .ready { try? fm.removeItem(at: folder) }
        } catch { print("Cannot persist Farm result:", error) }
    }

    func update(_ action: FarmCommand.Action, id: UUID) throws {
        guard let i = jobs.firstIndex(where: { $0.id == id }) else { throw FarmError("Unknown job.") }
        let previous = jobs
        let running = jobs[i].state == .training
        if action == .cancel && (running || jobs[i].state == .queued) {
            jobs[i].state = .cancelled
        } else if action == .remove && !running && jobs[i].state != .queued {
            jobs.remove(at: i)
        } else { throw FarmError("This job has already changed.") }
        do { try save() } catch { jobs = previous; throw error }
        if running { worker?.terminate() } else { try? fm.removeItem(at: dir(id)) }
    }

    func model(_ id: UUID) throws -> Data {
        guard jobs.contains(where: { $0.id == id && $0.state == .ready }) else {
            throw FarmError("This model is not available.")
        }
        let data = try Data(contentsOf: dir(id).appendingPathComponent("output.nsgs"), options: .mappedIfSafe)
        guard (72...FarmProtocol.maxModel).contains(data.count) else { throw FarmError("Invalid model size.") }
        return data
    }
}

func serve(_ link: FarmLink, store: FarmQueue) async throws {
    try await link.word(FarmProtocol.hello)
    let request = try await link.receiveJSON(FarmCommand.self, limit: 2048)
    switch request.action {
    case .list:
        try await link.sendJSON(FarmReply(jobs: store.list()))
    case .submit, .submitVoxel:
        guard let size = request.size, (8...FarmProtocol.maxCapture).contains(size), let name = request.name else {
            throw FarmError("Invalid submission.")
        }
        let data = try await link.read(size)
        let job = try await store.submit(data, name: name, detail: request.detail ?? false, voxel: request.action == .submitVoxel)
        try await link.sendJSON(FarmReply(jobs: [job]))
    case .cancel, .remove:
        guard let id = request.id else { throw FarmError("Missing job ID.") }
        try await store.update(request.action, id: id)
        try await link.sendJSON(FarmReply())
    case .claim:
        guard let id = request.id else { throw FarmError("Missing job ID.") }
        let model = try await store.model(id)
        try await link.sendJSON(FarmReply(size: model.count))
        // contentProcessed only confirms local buffering. Keep TLS open until
        // the client closes after reading the entire model (bounded by deadline).
        for start in stride(from: 0, to: model.count, by: 262144) {
            try await link.send(model.subdata(in: start..<min(start + 262144, model.count)))
        }
        _ = try? await link.read(1)
    }
}

let name = ProcessInfo.processInfo.environment["FARM_NAME"] ?? String(Host.current().localizedName?.prefix(40) ?? "Mac")
let listener = try NWListener(using: FarmProtocol.parameters(code), on: port)
listener.service = NWListener.Service(name: name, type: FarmProtocol.service)
let queue = DispatchQueue(label: "ns.cap.farm")
let root = URL.applicationSupportDirectory.appendingPathComponent("ns-cap/Train Farm")
let store = try FarmQueue(root: root, executable: trainer)
Task { await store.advance() }
listener.stateUpdateHandler = { state in
    switch state {
    case .ready:
        print("Train Farm · \(name) · port \(port)")
        if isatty(STDOUT_FILENO) != 0 { print("Pairing code: \(code)") }
        fflush(stdout)
    case .failed(let error): print(error); exit(1)
    default: break
    }
}
listener.newConnectionHandler = { connection in
    let link = FarmLink(connection)
    Task {
        defer { connection.cancel() }
        do { try await serve(link, store: store) }
        catch {
            print(error.localizedDescription)
            try? await link.sendJSON(FarmReply(error: error.localizedDescription))
        }
    }
}
listener.start(queue: queue)
dispatchMain()
