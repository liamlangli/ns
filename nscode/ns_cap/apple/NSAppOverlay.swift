// Shared by the iOS overlay and the macOS Farm executable.
import Foundation
import Network
import CryptoKit

enum FarmProtocol {
    static let service = "_nscapfarm._tcp"
    static let port: UInt16 = 9644
    static let hello: UInt32 = 0x4e534632 // NSF2
    static let maxCapture = 8 + 120 * (68 + 1024 * 1024 * 3 + 8192)
    static let maxModel = 76 + 262144 * 96 + 120 * 68

    static func parameters(_ code: String) -> NWParameters {
        let tls = NWProtocolTLS.Options()
        let options = tls.securityProtocolOptions
        let key = Data(SHA256.hash(data: Data(("ns-cap-farm-v1/" + code).utf8)))
        let identity = Data("ns-cap-v1".utf8)
        sec_protocol_options_add_pre_shared_key(options,
            key.withUnsafeBytes { DispatchData(bytes: $0) } as __DispatchData,
            identity.withUnsafeBytes { DispatchData(bytes: $0) } as __DispatchData)
        sec_protocol_options_append_tls_ciphersuite(options, tls_ciphersuite_t(rawValue: 0x00a8)!)
        let tcp = NWProtocolTCP.Options()
        tcp.connectionTimeout = 10
        return NWParameters(tls: tls, tcp: tcp)
    }
}

struct FarmDisconnect: LocalizedError {
    var errorDescription: String? { "Farm disconnected before the transfer finished." }
}

struct FarmError: LocalizedError {
    let message: String
    init(_ message: String) { self.message = message }
    var errorDescription: String? { message }
}

// All integers are big endian. Bound both the message size and each I/O wait.
// Network.framework serializes TLS records, including the server greeting.
final class FarmLink: Sendable {
    let connection: NWConnection
    init(_ connection: NWConnection) {
        self.connection = connection
        // Bonjour may briefly wait for a route. The I/O deadline bounds it.
        connection.start(queue: .global(qos: .userInitiated))
    }

    func deadline() -> DispatchWorkItem {
        let timer = DispatchWorkItem { [weak connection] in connection?.cancel() }
        DispatchQueue.global().asyncAfter(deadline: .now() + 30, execute: timer)
        return timer
    }

    func send(_ data: Data) async throws {
        try Task.checkCancellation()
        let timer = deadline()
        defer { timer.cancel() }
        try await withCheckedThrowingContinuation { (c: CheckedContinuation<Void, Error>) in
            connection.send(content: data, completion: .contentProcessed { error in
                if let error { c.resume(throwing: error) } else { c.resume() }
            })
        }
    }

    func word(_ value: UInt32) async throws {
        try await send(withUnsafeBytes(of: value.bigEndian) { Data($0) })
    }

    func read(_ size: Int) async throws -> Data {
        var result = Data()
        while result.count < size {
            try Task.checkCancellation()
            let timer = deadline()
            defer { timer.cancel() }
            let chunk: Data = try await withCheckedThrowingContinuation { c in
                connection.receive(minimumIncompleteLength: 1, maximumLength: min(size - result.count, 262144)) {
                    data, _, _, error in
                    if let data, !data.isEmpty { c.resume(returning: data) }
                    else if let error { c.resume(throwing: error) }
                    else { c.resume(throwing: FarmDisconnect()) }
                }
            }
            result.append(chunk)
        }
        return result
    }

    func nextWord() async throws -> UInt32 {
        try await read(4).withUnsafeBytes { UInt32(bigEndian: $0.loadUnaligned(as: UInt32.self)) }
    }

    func sendJSON<T: Encodable>(_ value: T) async throws {
        let data = try JSONEncoder().encode(value)
        try await word(UInt32(data.count))
        try await send(data)
    }

    func receiveJSON<T: Decodable>(_ type: T.Type, limit: Int) async throws -> T {
        let count = Int(try await nextWord())
        guard (1...limit).contains(count) else { throw FarmError("Invalid Farm message size.") }
        let data = try await read(count)
        return try JSONDecoder().decode(type, from: data)
    }

    func request(_ command: FarmCommand, upload: Data? = nil,
                 progress: @Sendable (Double) -> Void = { _ in }) async throws -> FarmReply {
        guard try await nextWord() == FarmProtocol.hello else {
            throw FarmError("Update the Mac Farm to use the job queue.")
        }
        try await sendJSON(command)
        if let upload {
            for i in stride(from: 0, to: upload.count, by: 524288) {
                let end = min(i + 524288, upload.count)
                try await send(upload.subdata(in: i..<end))
                progress(Double(end) / Double(upload.count))
            }
        }
        let reply = try await receiveJSON(FarmReply.self, limit: 2_000_000)
        if let error = reply.error { throw FarmError(error) }
        return reply
    }

    func download(_ job: FarmJob, progress: @Sendable (Double) -> Void) async throws -> Data {
        let reply = try await request(FarmCommand(action: .claim, id: job.id))
        guard let size = reply.size, (72...FarmProtocol.maxModel).contains(size) else {
            throw FarmError("Invalid model size.")
        }
        var data = Data()
        while data.count < size {
            data.append(try await read(min(size - data.count, 524288)))
            progress(Double(data.count) / Double(size))
        }
        return data
    }
}

struct FarmJob: Codable, Identifiable, Sendable {
    enum State: String, Codable { case queued, training, ready, failed, cancelled }
    let id: UUID
    let name: String
    let detail: Bool
    var voxel: Bool?
    let created: Date
    let digest: Data
    var state: State = .queued
    var progress = 0
    var error: String?
}

struct FarmCommand: Codable, Sendable {
    enum Action: String, Codable { case submit, submitVoxel, list, claim, cancel, remove }
    let action: Action
    var id: UUID?
    var name: String?
    var detail: Bool?
    var size: Int?
}

struct FarmReply: Codable, Sendable {
    var jobs: [FarmJob] = []
    var size: Int?
    var error: String?
}

#if os(iOS)
import CoreTransferable
import UniformTypeIdentifiers

// State and action values match main.ns.
private enum CaptureMode: Int32 {
    case idle, permission, scanning, capturePlaying, capturePaused, training
    case model, recordModel, recordCapturePlaying, recordCapturePaused, opening, singleFrame, retrainableModel, recordStill
}

private enum CaptureAction: Int32 {
    case scan = 1, open, train, detail, cancel, togglePlayback, showCapture, showModel
    case reset, libraryShow, libraryClose, librarySelect, camera, libraryRename, cameraChoice, farmDone, photo, liveScan, liveToggle
}

private enum RoomCameraChoice: Int32, CaseIterable {
    case ultraWide = 2, wide = 1, crop = 8, telephoto = 4

    var label: String {
        switch self {
        case .ultraWide: "0.5×"
        case .wide: "1×"
        case .crop: "2× Crop"
        case .telephoto: "Tele"
        }
    }

    var accessibilityTitle: String {
        switch self {
        case .ultraWide: "Ultra-wide camera"
        case .wide: "Main camera"
        case .crop: "2× crop of the main camera"
        case .telephoto: "Telephoto camera"
        }
    }
}

private struct StickGeometry: Equatable, Sendable {
    let center: CGPoint
    let base, thumb: CGFloat
    let offset: CGSize

    init?(_ payload: String) {
        guard payload.hasPrefix("stick,") else { return nil }
        let fields = payload.dropFirst(6).split(separator: ",").compactMap { Int($0) }
        guard fields.count == 6 else { return nil }
        let v = fields.map { CGFloat($0) / 10 }
        center = CGPoint(x: v[0], y: v[1])
        base = v[2]
        thumb = v[3]
        offset = CGSize(width: v[4], height: v[5])
    }
}

// Keep motion updates independent of the toolbar and its dialogs.
@MainActor
private final class StickDisplay: ObservableObject {
    static let shared = StickDisplay()
    @Published var geometry: StickGeometry?
}

private struct GlassStick: View {
    @ObservedObject private var display = StickDisplay.shared

    var body: some View {
        if let g = display.geometry {
            ZStack {
                if #available(iOS 26.0, *) {
                    Color.clear.frame(width: g.base, height: g.base)
                        .glassEffect(.clear, in: Circle())
                    Color.clear.frame(width: g.thumb, height: g.thumb)
                        .glassEffect(.regular.tint(.white.opacity(0.32)), in: Circle())
                        .offset(g.offset)
                } else {
                    Circle().fill(.ultraThinMaterial).frame(width: g.base, height: g.base)
                    Circle().fill(.white.opacity(0.55)).frame(width: g.thumb, height: g.thumb)
                        .offset(g.offset)
                }
            }
            .position(g.center)
            .allowsHitTesting(false)
            .accessibilityHidden(true)
        }
    }
}

import Security

private struct FarmRequest: Identifiable {
    let id = UUID()
    let capture: URL?
    let replacing: Bool
}

private enum FarmPairing {
    static let service = "ns.cap.train-farm"
    static func query(_ id: String) -> [String: Any] {
        [kSecClass as String: kSecClassGenericPassword, kSecAttrService as String: service,
         kSecAttrAccount as String: id]
    }
    static func load(_ id: String) -> String {
        var request = query(id)
        request[kSecReturnData as String] = true
        var object: CFTypeRef?
        guard SecItemCopyMatching(request as CFDictionary, &object) == errSecSuccess,
              let data = object as? Data else { return "" }
        return String(decoding: data, as: UTF8.self)
    }
    static func save(_ id: String, _ code: String) throws {
        let request = query(id)
        let values: [String: Any] = [kSecValueData as String: Data(code.utf8),
            kSecAttrAccessible as String: kSecAttrAccessibleWhenUnlockedThisDeviceOnly]
        var status = SecItemUpdate(request as CFDictionary, values as CFDictionary)
        if status == errSecItemNotFound {
            status = SecItemAdd(request.merging(values) { _, new in new } as CFDictionary, nil)
        }
        if status != errSecSuccess { throw FarmError("Could not save pairing to Keychain.") }
        UserDefaults.standard.set(id, forKey: "farm.destination")
    }

    // A development install can stage a pairing over the paired device cable.
    static func importPairing() {
        let file = URL.cachesDirectory.appendingPathComponent("ns-cap-pair.json")
        guard let data = try? Data(contentsOf: file),
              let config = try? JSONDecoder().decode([String: String].self, from: data),
              let name = config["name"], let code = config["code"], code.count == 16 else { return }
        do {
            try save("service:" + name, code)
            try FileManager.default.removeItem(at: file)
        } catch { return }
    }
}

@MainActor
private final class FarmBrowser: ObservableObject {
    @Published var names: [String] = []
    @Published var message = "Searching the local network…"
    private var browser: NWBrowser?

    func start() {
        stop()
        let browser = NWBrowser(for: .bonjour(type: FarmProtocol.service, domain: "local."), using: .tcp)
        self.browser = browser
        browser.browseResultsChangedHandler = { [weak self] results, _ in
            let names = Set(results.compactMap { item -> String? in
                if case let .service(name, _, _, _) = item.endpoint { return name }
                return nil
            })
            Task { @MainActor in self?.names = names.sorted() }
        }
        browser.stateUpdateHandler = { [weak self] state in
            let text: String
            switch state {
            case .waiting, .failed: text = "Discovery unavailable. Check Local Network access in Settings."
            default: text = "Searching the local network…"
            }
            Task { @MainActor in self?.message = text }
        }
        browser.start(queue: .main)
    }

    func stop() {
        browser?.cancel()
        browser = nil
    }
}

@MainActor
private struct FarmSheet: View {
    let request: FarmRequest
    let finish: (CaptureAction, String?) -> Void

    init(request: FarmRequest, finish: @escaping (CaptureAction, String?) -> Void) {
        self.request = request
        self.finish = finish
        let saved = UserDefaults.standard.string(forKey: "farm.destination") ?? ""
        let paired = !saved.isEmpty && FarmPairing.load(saved).count == 16
        _editing = State(initialValue: !paired)
        if paired, let data = UserDefaults.standard.data(forKey: "farm.jobs.\(saved)"),
           let cached = try? JSONDecoder().decode([FarmJob].self, from: data) {
            _jobs = State(initialValue: cached)
        }
    }

    @Environment(\.dismiss) private var dismiss
    @StateObject private var browser = FarmBrowser()
    private var multipleParts: Bool {
        guard let url = request.capture, url.lastPathComponent.hasSuffix("-live.nscap") else { return false }
        return FileManager.default.fileExists(atPath: url.deletingPathExtension().path + "-part2.nscap")
    }

    @State private var trainingMode = 2
    @State private var manual = false
    @State private var name = ""
    @State private var host = ""
    @State private var port = String(FarmProtocol.port)
    @State private var code = ""
    @State private var failure = ""
    @State private var listError = ""
    @State private var stage = ""
    @State private var fraction = 0.0
    @State private var transferTask: Task<Void, Never>?
    @State private var link: FarmLink?
    @State private var awakeBefore = false
    @State private var editing = false
    @State private var transferring = false
    @State private var jobs: [FarmJob] = []
    @State private var refreshed = false
    @State private var destructive: PendingFarmAction?

    private struct PendingFarmAction {
        let action: FarmCommand.Action
        let job: FarmJob
    }

    private static let relativeTime: RelativeDateTimeFormatter = {
        let formatter = RelativeDateTimeFormatter()
        formatter.unitsStyle = .abbreviated
        return formatter
    }()

    private var id: String {
        manual ? "host:\(host.trimmingCharacters(in: .whitespaces)):\(port)" : "service:" + name
    }
    private var savedID: String { UserDefaults.standard.string(forKey: "farm.destination") ?? "" }
    private var hasSaved: Bool { !savedID.isEmpty && FarmPairing.load(savedID).count == 16 }
    private var showsQueue: Bool { hasSaved && !editing }
    private var pollKey: String { showsQueue ? savedID : "" }
    private var farmLabel: String {
        if savedID.hasPrefix("service:") { return String(savedID.dropFirst(8)) }
        if savedID.hasPrefix("host:") { return String(savedID.dropFirst(5)) }
        return savedID
    }
    private var endpoint: NWEndpoint? {
        if manual {
            let address = host.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !address.isEmpty, let p = UInt16(port), p > 0 else { return nil }
            return .hostPort(host: NWEndpoint.Host(address), port: NWEndpoint.Port(rawValue: p)!)
        }
        return name.isEmpty ? nil : .service(name: name, type: FarmProtocol.service, domain: "local.", interface: nil)
    }

    private func endpoint(for saved: String) -> NWEndpoint? {
        if saved.hasPrefix("host:") {
            let body = saved.dropFirst(5)
            guard let split = body.lastIndex(of: ":") else { return nil }
            let address = String(body[..<split])
            guard !address.isEmpty, let p = UInt16(body[body.index(after: split)...]), p > 0 else { return nil }
            return .hostPort(host: NWEndpoint.Host(address), port: NWEndpoint.Port(rawValue: p)!)
        }
        guard saved.hasPrefix("service:") else { return nil }
        let service = String(saved.dropFirst(8))
        guard !service.isEmpty else { return nil }
        return .service(name: service, type: FarmProtocol.service, domain: "local.", interface: nil)
    }

    private func isSafeStem(_ stem: String) -> Bool {
        !stem.isEmpty && stem.utf8.count <= 255 && !stem.hasPrefix(".") && !stem.contains("/")
            && stem.rangeOfCharacter(from: .controlCharacters) == nil
    }

    private func describe(_ error: Error) -> String {
        if error is FarmError { return error.localizedDescription }
        return error.localizedDescription
    }

    var body: some View {
        NavigationStack {
            Form {
                if transferring {
                    Section {
                        Text(stage)
                        ProgressView(value: min(max(fraction, 0), 1))
                    } footer: {
                        Text("You can leave when this transfer finishes. Training keeps running on the Mac.")
                    }
                }
                if request.capture != nil {
                    Section("Training mode") {
                        Picker("Mode", selection: $trainingMode) {
                            Text("Standard").tag(0)
                            Text("Detail").tag(1)
                            Text("Voxel").tag(2)
                        }
                        .pickerStyle(.segmented)
                        .disabled(transferring)
                        if trainingMode == 2 {
                            Button {
                                finish(.train, nil)
                            } label: {
                                Label(request.replacing ? "Retrain on iPhone" : "Train on iPhone", systemImage: "iphone")
                            }
                            .disabled(transferring)
                            Text(multipleParts
                             ? "All numbered parts train together on iPhone. Keep the app open and the files together. The Farm accepts one recording at a time."
                             : "Uses this scan’s depth data. Keep the app open. A successful run replaces the matching model and keeps the scan.")
                                .font(.footnote)
                                .foregroundStyle(.secondary)
                        }
                    }
                }
                if editing || !hasSaved {
                    destinations
                    Section {
                        Button("Save Farm") { saveFarm() }
                            .disabled(transferring || endpoint == nil || normalizedCode.count != 16)
                        if hasSaved {
                            Button("Keep saved Farm") {
                                restoreSavedFields()
                                editing = false
                            }
                            .disabled(transferring)
                        }
                    }
                } else {
                    Section {
                        LabeledContent("Farm", value: farmLabel)
                        Button("Change") { editing = true }
                            .disabled(transferring)
                    }
                    if let capture = request.capture {
                        Section {
                            Button(request.replacing ? "Retrain on Mac" : "Train on Mac") {
                                sendScan(capture)
                            }
                            .disabled(transferring)
                        } footer: {
                            Text(request.replacing
                                 ? "The scan trains on the Mac. This iPhone's model changes only when you claim that task."
                                 : "The scan trains on the Mac. Leave whenever you want, then claim it here when it is ready.")
                        }
                    }
                    queueSection
                }
                if !failure.isEmpty {
                    Text(failure).foregroundStyle(.red)
                }
            }
            .navigationTitle(request.capture == nil ? "Train Farm" : (request.replacing ? "Retrain" : "Train"))
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") {
                        transferTask?.cancel()
                        link?.connection.cancel()
                        dismiss()
                    }
                }
                if showsQueue {
                    ToolbarItem(placement: .primaryAction) {
                        Button {
                            Task { await refresh() }
                        } label: {
                            Image(systemName: "arrow.clockwise")
                        }
                        .accessibilityLabel("Refresh")
                        .disabled(transferring)
                    }
                }
            }
        }
        .interactiveDismissDisabled(transferring)
        .onAppear {
            restoreSavedFields()
            editing = !hasSaved
            awakeBefore = UIApplication.shared.isIdleTimerDisabled
        }
        .onChange(of: id) { value in
            code = FarmPairing.load(value)
            failure = ""
        }
        .onDisappear {
            browser.stop()
            transferTask?.cancel()
            link?.connection.cancel()
            UIApplication.shared.isIdleTimerDisabled = awakeBefore
        }
        .task(id: pollKey) {
            guard !pollKey.isEmpty else { return }
            while !Task.isCancelled {
                if !transferring { await refresh() }
                try? await Task.sleep(nanoseconds: 2_000_000_000)
            }
        }
        .confirmationDialog(
            destructive?.action == .cancel ? "Cancel this task?" : "Remove this task from the Farm?",
            isPresented: Binding(get: { destructive != nil }, set: { if !$0 { destructive = nil } }),
            titleVisibility: .visible
        ) {
            Button(destructive?.action == .cancel ? "Cancel task" : "Remove", role: .destructive) {
                if let destructive { update(destructive.action, destructive.job) }
                destructive = nil
            }
            Button("Keep", role: .cancel) {}
        } message: {
            Text(destructive?.job.name ?? "")
        }
    }

    private var normalizedCode: String {
        code.uppercased().filter { !$0.isWhitespace && $0 != "-" }
    }

    @ViewBuilder private var queueSection: some View {
        Section {
            if jobs.isEmpty && !refreshed && listError.isEmpty {
                ProgressView("Loading queue…")
            } else if jobs.isEmpty {
                Text(listError.isEmpty ? "No tasks yet." : listError)
                    .foregroundStyle(listError.isEmpty ? Color.secondary : Color.red)
            } else {
                ForEach(jobs) { item in
                    queueRow(item)
                }
                if !listError.isEmpty {
                    Text(listError).font(.footnote).foregroundStyle(Color.red)
                }
            }
        } header: {
            Text("Queue")
        } footer: {
            if request.capture == nil {
                Text("Training runs on the Mac. Claim a ready task to save it on this iPhone.")
            }
        }
    }

    private func queueRow(_ item: FarmJob) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(item.name).lineLimit(1)
                    Text(queueCaption(item))
                        .font(.caption)
                        .foregroundStyle(item.state == .failed ? Color.red : Color.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                Spacer(minLength: 8)
                queueButtons(item)
            }
            if item.state == .training {
                ProgressView(value: Double(min(max(item.progress, 0), 1000)) / 1000)
                    .accessibilityLabel("Training progress")
            }
        }
        .padding(.vertical, 2)
    }

    @ViewBuilder private func queueButtons(_ item: FarmJob) -> some View {
        HStack(spacing: 10) {
            if item.state == .ready {
                Button("Claim") { claim(item) }
                    .buttonStyle(.borderedProminent)
                    .controlSize(.small)
                    .disabled(transferring)
                    .accessibilityLabel("Claim \(item.name)")
            } else if item.state == .queued || item.state == .training {
                Button("Cancel") { destructive = PendingFarmAction(action: .cancel, job: item) }
                    .buttonStyle(.borderless)
                    .disabled(transferring)
            }
            if item.state == .ready || item.state == .failed || item.state == .cancelled {
                Button("Remove", role: .destructive) {
                    destructive = PendingFarmAction(action: .remove, job: item)
                }
                .buttonStyle(.borderless)
                .disabled(transferring)
            }
        }
    }

    private func queueCaption(_ item: FarmJob) -> String {
        let quality = item.voxel == true ? "Voxel" : (item.detail ? "Detail" : "Standard")
        let when = Self.relativeTime.localizedString(for: item.created, relativeTo: Date())
        switch item.state {
        case .queued:
            return "\(quality) · Queued · \(when)"
        case .training:
            let progress = item.progress > 0 ? "Training \(item.progress / 10)%" : "Training"
            return "\(quality) · \(progress) · \(when)"
        case .ready:
            let saved = modelOnPhone(item) ? "Ready · On this iPhone" : "Ready"
            return "\(quality) · \(saved) · \(when)"
        case .failed:
            return "\(quality) · \(item.error ?? "Failed")"
        case .cancelled:
            return "\(quality) · Cancelled · \(when)"
        }
    }

    private func modelOnPhone(_ item: FarmJob) -> Bool {
        guard isSafeStem(item.name) else { return false }
        let url = CaptureLibraryEntry.directory.appendingPathComponent("\(item.name).nsgs")
        return FileManager.default.fileExists(atPath: url.path)
    }

    private func restoreSavedFields() {
        let saved = savedID
        manual = false
        host = ""
        port = String(FarmProtocol.port)
        name = ""
        if saved.hasPrefix("host:"), let split = saved.lastIndex(of: ":") {
            manual = true
            host = String(saved[..<split].dropFirst(5))
            port = String(saved[saved.index(after: split)...])
        } else if saved.hasPrefix("service:") {
            name = String(saved.dropFirst(8))
        }
        code = FarmPairing.load(saved)
    }

    private func loadCachedJobs() {
        let key = "farm.jobs.\(savedID)"
        guard hasSaved, let data = UserDefaults.standard.data(forKey: key),
              let saved = try? JSONDecoder().decode([FarmJob].self, from: data) else {
            jobs = []
            return
        }
        jobs = saved
    }

    private func storeCachedJobs() {
        guard hasSaved, let data = try? JSONEncoder().encode(jobs) else { return }
        UserDefaults.standard.set(data, forKey: "farm.jobs.\(savedID)")
    }

    private func openSaved() -> FarmLink? {
        let saved = savedID
        guard let target = endpoint(for: saved) else { return nil }
        let credential = FarmPairing.load(saved)
        guard credential.count == 16 else { return nil }
        return FarmLink(NWConnection(to: target, using: FarmProtocol.parameters(credential)))
    }

    private func refresh() async {
        guard let session = openSaved() else {
            listError = "Saved Farm is missing a host or pairing code."
            refreshed = true
            return
        }
        let saved = savedID
        await withTaskCancellationHandler {
            defer { session.connection.cancel() }
            do {
                let reply = try await session.request(FarmCommand(action: .list))
                try Task.checkCancellation()
                jobs = Array(reply.jobs.reversed())
                listError = ""
                if let data = try? JSONEncoder().encode(jobs) {
                    UserDefaults.standard.set(data, forKey: "farm.jobs.\(saved)")
                }
            } catch {
                if !Task.isCancelled { listError = describe(error) }
            }
            if !Task.isCancelled { refreshed = true }
        } onCancel: {
            session.connection.cancel()
        }
    }

    @ViewBuilder private var destinations: some View {
        Section("Train Farm") {
            Picker("Connection", selection: $manual) {
                Text("Nearby").tag(false)
                Text("Manual").tag(true)
            }.pickerStyle(.segmented)
            if manual {
                TextField("Host or IP address", text: $host)
                    .textInputAutocapitalization(.never).autocorrectionDisabled()
                TextField("Port", text: $port).keyboardType(.numberPad)
            } else {
                if browser.names.isEmpty { Text(browser.message).foregroundStyle(.secondary) }
                ForEach(browser.names, id: \.self) { item in
                    Button { name = item } label: {
                        HStack {
                            Label(item, systemImage: "desktopcomputer")
                            Spacer()
                            if name == item { Image(systemName: "checkmark") }
                        }
                    }
                }
                if !name.isEmpty && !browser.names.contains(name) {
                    Text("Saved: \(name) · Not visible").foregroundStyle(.secondary)
                }
            }
        }
        .onAppear { browser.start() }
        .onDisappear { browser.stop() }
        Section {
            SecureField("Pairing code", text: $code)
                .textInputAutocapitalization(.characters).autocorrectionDisabled()
        } footer: {
            Text("Use the 16-character code shown by the Mac. Only the selected scan is sent, over an encrypted connection.")
        }
    }

    private func saveFarm() {
        do {
            try FarmPairing.save(id, normalizedCode)
            editing = false
            failure = ""
            refreshed = false
            loadCachedJobs()
            Task { await refresh() }
        } catch {
            failure = error.localizedDescription
        }
    }

    private func beginTransfer(_ label: String, retries: Int = 0, _ work: @escaping @Sendable (FarmLink) async throws -> Void) {
        guard let session = openSaved() else {
            failure = "Save a Farm first."
            return
        }
        failure = ""
        stage = label
        fraction = 0
        transferring = true
        UIApplication.shared.isIdleTimerDisabled = true
        link = session
        transferTask = Task {
            await withTaskCancellationHandler {
                defer {
                    link?.connection.cancel()
                    transferring = false
                    UIApplication.shared.isIdleTimerDisabled = awakeBefore
                    transferTask = nil
                    link = nil
                }
                var current = session
                for attempt in 0...retries {
                    do {
                        try Task.checkCancellation()
                        try await work(current)
                        return
                    } catch {
                        current.connection.cancel()
                        guard !Task.isCancelled else { return }
                        guard attempt < retries, error is NWError || error is FarmDisconnect else {
                            failure = describe(error)
                            return
                        }
                        stage = "Reconnecting… (\(attempt + 1)/\(retries))"
                        fraction = 0
                        do { try await Task.sleep(nanoseconds: 600_000_000) } catch { return }
                        guard let next = openSaved() else {
                            failure = "Saved Farm is unavailable."
                            return
                        }
                        current = next
                        link = next
                    }
                }
            } onCancel: {
                session.connection.cancel()
            }
        }
    }

    private func sendScan(_ capture: URL) {
        if multipleParts {
            failure = "This scan spans multiple files. Choose Voxel and train on iPhone to include all parts."
            return
        }
        let stem = capture.deletingPathExtension().lastPathComponent
        guard isSafeStem(stem) else {
            failure = "This scan's name can't be sent to the Farm."
            return
        }
        let precise = trainingMode == 1
        let voxel = trainingMode == 2
        beginTransfer("Sending scan…") { session in
            let data = try await Task.detached(priority: .userInitiated) {
                try Data(contentsOf: capture, options: .mappedIfSafe)
            }.value
            let reply = try await session.request(
                FarmCommand(action: voxel ? .submitVoxel : .submit, name: stem, detail: precise, size: data.count),
                upload: data
            ) { value in
                Task { @MainActor in fraction = value }
            }
            guard let accepted = reply.jobs.first else { throw FarmError("Farm did not accept the scan.") }
            await MainActor.run {
                jobs.removeAll { $0.id == accepted.id }
                jobs.insert(accepted, at: 0)
                storeCachedJobs()
            }
            await refresh()
        }
    }

    private func claim(_ item: FarmJob) {
        guard isSafeStem(item.name) else {
            failure = "This task name can't be saved."
            return
        }
        let stem = item.name
        beginTransfer("Claiming \(stem)…", retries: 2) { session in
            let data = try await session.download(item) { value in
                Task { @MainActor in fraction = value }
            }
            try Task.checkCancellation()
            let temp = FileManager.default.temporaryDirectory.appendingPathComponent("farm-\(item.id.uuidString).nsgs")
            do {
                try data.write(to: temp, options: .atomic)
                _ = try InspectedFile.inspect(temp)
            } catch {
                try? FileManager.default.removeItem(at: temp)
                throw FarmError("Farm returned an invalid model.")
            }
            await MainActor.run { finish(.farmDone, "\(stem)\n\(temp.path)") }
        }
    }

    private func update(_ action: FarmCommand.Action, _ item: FarmJob) {
        failure = ""
        Task {
            guard let session = openSaved() else {
                failure = "Save a Farm first."
                return
            }
            await withTaskCancellationHandler {
                defer { session.connection.cancel() }
                do {
                    _ = try await session.request(FarmCommand(action: action, id: item.id))
                    await refresh()
                } catch {
                    if !Task.isCancelled { failure = describe(error) }
                }
            } onCancel: {
                session.connection.cancel()
            }
        }
    }
}

private struct CaptureSnapshot: Equatable, Sendable {
    let mode: Int32
    let status: String
    let badge: String
    let progress: Double
    let capturePath: String
    let cameraView: Int32
}

@MainActor
private final class CaptureControls: ObservableObject {
    static let shared = CaptureControls()
    @Published private(set) var snapshot = CaptureSnapshot(
        mode: CaptureMode.idle.rawValue, status: "", badge: "", progress: -1, capturePath: "", cameraView: 0
    )

    func receive(_ value: CaptureSnapshot) {
        if snapshot != value { snapshot = value }
    }
}

private func publishCaptureControls(
    _ mode: Int32, _ status: UnsafePointer<CChar>, _ badge: UnsafePointer<CChar>, _ progress: Double
) {
    let parts = String(cString: badge).split(separator: "\n", maxSplits: 1, omittingEmptySubsequences: false)
    let label = String(parts[0])
    let stick = StickGeometry(label)
    let snapshot = CaptureSnapshot(mode: mode, status: String(cString: status),
                                   badge: stick == nil ? label : "", progress: progress,
                                   capturePath: parts.count == 2 ? String(parts[1]) : "",
                                   cameraView: camera_tracking_room_view())
    DispatchQueue.main.async {
        CaptureControls.shared.receive(snapshot)
        if StickDisplay.shared.geometry != stick { StickDisplay.shared.geometry = stick }
    }
}

private struct NSAppOverlay: View {
    @ObservedObject private var controls = CaptureControls.shared
    @State private var liveScan = true
    @State private var voxelPreview = false
    @State private var showingLibrary = false
    @State private var farmRequest: FarmRequest?
    @State private var pendingAction = CaptureAction.libraryClose
    @State private var pendingValue: String?
    @State private var selectedFile: URL?

    private var snapshot: CaptureSnapshot { controls.snapshot }
    private var mode: CaptureMode { CaptureMode(rawValue: snapshot.mode) ?? .idle }
    private var isRecordModel: Bool { mode == .recordModel || mode == .retrainableModel }
    private var hasRecordSwitcher: Bool {
        isRecordModel || mode == .recordStill || mode == .recordCapturePlaying || mode == .recordCapturePaused
    }
    private var showsTopStatus: Bool { mode == .model || hasRecordSwitcher || mode == .training }
    private static let availableCameras: Int32 = {
        let choices = camera_tracking_room_views()
        let labels = RoomCameraChoice.allCases.filter { choices & $0.rawValue != 0 }.map(\.label)
        if !labels.isEmpty { print("Room camera options: \(labels.joined(separator: ", "))") }
        return choices
    }()

    var body: some View {
        VStack(spacing: 0) {
            VStack(spacing: 8) {
                if hasRecordSwitcher {
                    recordModePicker
                }
                if !snapshot.badge.isEmpty {
                    HStack(spacing: 7) {
                        if mode == .scanning {
                            Circle().fill(.red).frame(width: 8, height: 8)
                                .accessibilityHidden(true)
                        }
                        Text(snapshot.badge).font(.subheadline.weight(.semibold))
                            .monospacedDigit()
                    }
                    .padding(.horizontal, 14)
                    .padding(.vertical, 9)
                    .modifier(CaptureGlassPanel(shape: Capsule()))
                    .allowsHitTesting(false)
                }
                if showsTopStatus {
                    statusPanel
                }
            }

            Spacer(minLength: 8)

            controlStack
        }
        .padding(.horizontal, 20)
        .padding(.vertical, 8)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .overlay { GlassStick().allowsHitTesting(false) }
        .environment(\.colorScheme, .dark)
        .onAppear {
            _ = Self.availableCameras
            FarmPairing.importPairing()
            view_overlay_register(publishCaptureControls)
        }
        .sheet(item: $farmRequest, onDismiss: closeFarm) { request in
            FarmSheet(request: request) { action, value in
                pendingAction = action
                pendingValue = value
                farmRequest = nil
            }
        }
        .fullScreenCover(isPresented: $showingLibrary, onDismiss: closeLibrary) {
            CaptureLibraryView(open: { entry in
                selectedFile = entry
                showingLibrary = false
            }, renamed: libraryRecordRenamed)
        }
    }

    private var recordModePicker: some View {
        let inModel = isRecordModel
        return HStack(spacing: 4) {
            recordModeButton("Capture", "play.rectangle", active: !inModel, action: .showCapture)
            recordModeButton("Model", "cube", active: inModel, action: .showModel)
        }
        .padding(4)
        .modifier(CaptureGlassPanel(shape: Capsule()))
    }

    private func recordModeButton(_ title: String, _ symbol: String, active: Bool, action: CaptureAction) -> some View {
        Button {
            if !active { view_overlay_send_action(action.rawValue) }
        } label: {
            Label(title, systemImage: symbol)
                .font(.subheadline.weight(.semibold))
                .padding(.horizontal, 14)
                .padding(.vertical, 7)
                .foregroundStyle(active ? Color.black : Color.white)
                .background(active ? Color.white : Color.clear, in: Capsule())
        }
        .buttonStyle(.plain)
        .accessibilityAddTraits(active ? .isSelected : [])
    }

    @ViewBuilder
    private var controlStack: some View {
        if #available(iOS 26.0, *) {
            GlassEffectContainer(spacing: 10) { controlsContent }
        } else {
            controlsContent
        }
    }

    private var controlsContent: some View {
        VStack(spacing: 10) {
            if !showsTopStatus {
                statusPanel
            }
            if mode == .idle {
                Picker("Capture mode", selection: $liveScan) {
                    Text("Live").tag(true)
                    Text("Photo").tag(false)
                }
                .pickerStyle(.segmented)
                .frame(maxWidth: 240)
                .modifier(CaptureGlassPanel(shape: Capsule()))
            }
            cameraChoices
            actions
        }
    }

    @ViewBuilder
    private var statusPanel: some View {
        if !snapshot.status.isEmpty || snapshot.progress >= 0 {
            VStack(spacing: 8) {
                if !snapshot.status.isEmpty {
                    Text(snapshot.status).font(.footnote.weight(.medium))
                        .multilineTextAlignment(.center)
                        .fixedSize(horizontal: false, vertical: true)
                }
                if snapshot.progress >= 0 {
                    ProgressView(value: snapshot.progress)
                        .tint(.white)
                        .accessibilityLabel(mode == .training ? "Training progress" : "Video progress")
                }
            }
            .frame(maxWidth: 300)
            .padding(.horizontal, 16)
            .padding(.vertical, 11)
            .modifier(CaptureGlassPanel(shape: RoundedRectangle(cornerRadius: 23)))
            .allowsHitTesting(false)
        }
    }

    @ViewBuilder
    private var cameraChoices: some View {
        if let active = RoomCameraChoice(rawValue: snapshot.cameraView) {
            if mode == .scanning {
                Label(active.label, systemImage: "lock.fill")
                    .font(.footnote.weight(.semibold))
                    .padding(.horizontal, 12)
                    .padding(.vertical, 8)
                    .modifier(CaptureGlassPanel(shape: Capsule()))
                    .accessibilityLabel("\(active.accessibilityTitle), locked during scanning")
            } else if mode == .idle {
                HStack(spacing: 8) {
                    ForEach(RoomCameraChoice.allCases.filter { Self.availableCameras & $0.rawValue != 0 }, id: \.self) { choice in
                        Button {
                            String(choice.rawValue).withCString {
                                view_overlay_send_value(CaptureAction.cameraChoice.rawValue, $0)
                            }
                        } label: {
                            Text(choice.label).font(.subheadline.weight(.semibold))
                                .monospacedDigit()
                                .frame(minHeight: 24)
                        }
                        .modifier(CaptureGlassButton(prominent: choice == active))
                        .accessibilityLabel(choice.accessibilityTitle)
                        .accessibilityAddTraits(choice == active ? .isSelected : [])
                    }
                }
            }
        }
    }

    @ViewBuilder
    private var actions: some View {
        switch mode {
        case .permission:
            action("Cancel", "xmark", .scan)
        case .scanning:
            HStack(spacing: 16) {
                action("Stop", "stop.fill", .scan, tint: .red)
                if liveScan {
                    Button {
                        voxelPreview.toggle()
                        view_overlay_send_action(CaptureAction.liveToggle.rawValue)
                    } label: {
                        Label(voxelPreview ? "Camera" : "Voxel", systemImage: voxelPreview ? "camera" : "cube")
                            .font(.body.weight(.semibold)).frame(minHeight: 34)
                    }
                    .modifier(CaptureGlassButton(prominent: true))
                } else {
                    action("Photo", "camera.fill", .photo, prominent: true)
                }
            }
        case .training:
            action("Cancel training", "xmark", .cancel)
        case .capturePlaying, .capturePaused, .recordCapturePlaying, .recordCapturePaused,
             .retrainableModel, .recordModel, .model, .singleFrame, .recordStill:
            HStack(spacing: 6) {
                libraryButton
                farmButton("Train Farm", "desktopcomputer", settings: true)
                Spacer(minLength: 0)
                reviewActions
                Spacer(minLength: 0)
                icon("Camera", "camera", .camera)
            }
            .frame(maxWidth: 370)
        case .idle:
            HStack(spacing: 12) {
                libraryButton
                action(liveScan ? "Start live" : "Scan room", "viewfinder", liveScan ? .liveScan : .scan, prominent: true)
                    .onAppear { voxelPreview = false }
                farmButton("Train Farm", "desktopcomputer", settings: true)
            }
        case .opening:
            EmptyView()
        }
    }

    @ViewBuilder
    private var reviewActions: some View {
        if isRecordModel || mode == .model {
            if mode == .retrainableModel {
                farmButton("Retrain", "arrow.triangle.2.circlepath", replacing: true)
            }
            icon("Reset view", "arrow.counterclockwise", .reset)
        } else if mode != .singleFrame && mode != .recordStill {
            let playing = mode == .capturePlaying || mode == .recordCapturePlaying
            icon(playing ? "Pause" : "Play", playing ? "pause.fill" : "play.fill", .togglePlayback)
            if !hasRecordSwitcher {
                farmButton("Train", "sparkles")
            }
        }
    }

    private func farmButton(_ title: String, _ symbol: String, replacing: Bool = false, settings: Bool = false) -> some View {
        Button {
            guard settings || !snapshot.capturePath.isEmpty else { return }
            farmRequest = FarmRequest(capture: settings ? nil : URL(fileURLWithPath: snapshot.capturePath), replacing: replacing)
            view_overlay_send_action(CaptureAction.libraryShow.rawValue)
        } label: {
            Image(systemName: symbol).font(.title3.weight(.medium)).frame(width: 32, height: 34)
        }
        .accessibilityLabel(title)
        .modifier(CaptureGlassButton(prominent: !settings && !replacing, circular: true))
    }

    private func closeFarm() {
        if let value = pendingValue {
            value.withCString { view_overlay_send_value(CaptureAction.farmDone.rawValue, $0) }
        } else {
            view_overlay_send_action(pendingAction.rawValue)
        }
        pendingAction = .libraryClose
        pendingValue = nil
    }

    private var libraryButton: some View {
        Button {
            view_overlay_send_action(CaptureAction.libraryShow.rawValue)
            showingLibrary = true
        } label: {
            Image(systemName: "square.grid.2x2").font(.title3.weight(.medium))
                .frame(width: 32, height: 34)
        }
        .accessibilityLabel("Library")
        .modifier(CaptureGlassButton(prominent: false, circular: true))
    }

    private func closeLibrary() {
        if let selectedFile {
            selectedFile.lastPathComponent.withCString {
                view_overlay_send_value(CaptureAction.librarySelect.rawValue, $0)
            }
        } else {
            view_overlay_send_action(CaptureAction.libraryClose.rawValue)
        }
        selectedFile = nil
    }

    private func libraryRecordRenamed(from oldStem: String, to newStem: String) {
        // The new name cannot contain a newline. The receiver splits at the last one.
        let change = "\(oldStem)\n\(newStem)"
        change.withCString { view_overlay_send_value(CaptureAction.libraryRename.rawValue, $0) }
    }

    private func action(_ title: String, _ symbol: String, _ action: CaptureAction,
                        prominent: Bool = false, tint: Color = .accentColor) -> some View {
        Button {
            view_overlay_send_action(action.rawValue)
        } label: {
            Label(title, systemImage: symbol)
                .font(.body.weight(.semibold))
                .padding(.horizontal, 5)
                .frame(minHeight: 34)
        }
        .tint(tint)
        .modifier(CaptureGlassButton(prominent: prominent))
    }

    private func icon(_ title: String, _ symbol: String, _ action: CaptureAction, prominent: Bool = false) -> some View {
        Button {
            view_overlay_send_action(action.rawValue)
        } label: {
            Image(systemName: symbol).font(.title3.weight(.medium))
                .frame(width: 32, height: 34)
        }
        .accessibilityLabel(title)
        .modifier(CaptureGlassButton(prominent: prominent, circular: true))
    }
}

private struct CaptureGlassPanel<S: Shape>: ViewModifier {
    let shape: S

    func body(content: Content) -> some View {
        if #available(iOS 26.0, *) {
            content.glassEffect(.regular, in: shape)
        } else {
            content.background(.regularMaterial, in: shape)
        }
    }
}

private struct CaptureGlassButton: ViewModifier {
    let prominent: Bool
    var circular = false

    private var border: ButtonBorderShape {
        if #available(iOS 17.0, *), circular { return .circle }
        return .capsule
    }

    func body(content: Content) -> some View {
        if #available(iOS 26.0, *) {
            if prominent {
                content.buttonBorderShape(border).buttonStyle(.glassProminent).controlSize(.large)
            } else {
                content.buttonBorderShape(border).buttonStyle(.glass).controlSize(.large)
            }
        } else {
            if prominent {
                content.buttonBorderShape(border).buttonStyle(.borderedProminent).controlSize(.large)
            } else {
                content.buttonBorderShape(border).buttonStyle(.bordered).controlSize(.large)
            }
        }
    }
}

private struct InspectedFile: Sendable {
    enum Kind: Sendable {
        case scan(side: Int)
        case model(stride: Int, side: Int)
    }

    let url: URL
    let kind: Kind
    let count: Int
    let date: Date
    var stem: String { url.deletingPathExtension().lastPathComponent }

    static func inspect(_ url: URL) throws -> Self {
        let ext = url.pathExtension.lowercased()
        guard ext == "nscap" || ext == "nsgs" else { throw CaptureImportError.invalidFile }
        let resources = try url.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey, .contentModificationDateKey])
        guard resources.isRegularFile == true, let size = resources.fileSize, size >= 8 else {
            throw CaptureImportError.invalidFile
        }

        let file = try FileHandle(forReadingFrom: url)
        defer { try? file.close() }
        guard let header = try file.read(upToCount: 8), header.count == 8 else {
            throw CaptureImportError.invalidFile
        }
        let magic = String(decoding: header.prefix(4), as: UTF8.self)
        let count = header.withUnsafeBytes { Int(UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: 4, as: UInt32.self))) }
        let kind: Kind
        switch magic {
        case "CAP1", "CAP2", "CAP3", "CAP4", "CAP5":
            let side = magic == "CAP5" ? 1024 : (magic == "CAP4" ? 448 : (magic == "CAP1" ? 64 : 384))
            let room = magic == "CAP3" || magic == "CAP4" || magic == "CAP5"
            let frameBytes = 64 + side * side * 3 + (room ? 4 + 64 * 64 * 2 : 0)
            guard ext == "nscap", (1...(room ? 120 : 48)).contains(count),
                  size == 8 + count * frameBytes else { throw CaptureImportError.invalidFile }
            kind = .scan(side: side)
        case "NVX1", "NVX2", "NVX3", "NVX4":
            guard ext == "nsgs", (1...1_048_576).contains(count), size == 72 + 8 * count else {
                throw CaptureImportError.invalidFile
            }
            kind = .model(stride: 8, side: 384)
        case "NGS1", "NGS2", "NGS3", "NGS4":
            let stride = magic == "NGS1" || magic == "NGS2" ? 32 : 96
            guard ext == "nsgs", (1...262_144).contains(count) else { throw CaptureImportError.invalidFile }
            let end = 72 + stride * count
            if magic == "NGS4" {
                guard size >= end + 4 else { throw CaptureImportError.invalidFile }
                try file.seek(toOffset: UInt64(end))
                guard let tail = try file.read(upToCount: 4), tail.count == 4 else {
                    throw CaptureImportError.invalidFile
                }
                let poses = tail.withUnsafeBytes { Int(UInt32(littleEndian: $0.loadUnaligned(as: UInt32.self))) }
                guard (2...120).contains(poses), size == end + 4 + poses * 68 else {
                    throw CaptureImportError.invalidFile
                }
            } else {
                guard size == end else { throw CaptureImportError.invalidFile }
            }
            kind = .model(stride: stride, side: magic == "NGS1" ? 64 : 384)
        default:
            throw CaptureImportError.invalidFile
        }
        return Self(url: url, kind: kind, count: count, date: resources.contentModificationDate ?? .distantPast)
    }
}

private struct CaptureLibraryEntry: Identifiable, Sendable {
    let stem: String
    let captureURL: URL?
    let modelURL: URL?
    let captureSide: Int
    let captureFrames: Int
    let modelStride: Int
    let modelSide: Int
    let modelCount: Int
    let date: Date
    var id: String { stem }
    var name: String { stem }
    var hasCapture: Bool { captureURL != nil }
    var hasModel: Bool { modelURL != nil }
    var primaryURL: URL { modelURL ?? captureURL! }
    var allURLs: [URL] { [captureURL, modelURL].compactMap { $0 } }

    var accessibilityTitle: String {
        if hasCapture && hasModel { return "Capture and model, \(name)" }
        if hasCapture { return "Scan, \(name)" }
        return "Model, \(name)"
    }

    static var directory: URL { URL.documentsDirectory }

    func rename(to requestedName: String) throws -> String {
        var newStem = requestedName.trimmingCharacters(in: .whitespacesAndNewlines)
        for ext in [".nscap", ".nsgs"] {
            if newStem.lowercased().hasSuffix(ext) {
                newStem = String(newStem.dropLast(ext.count)).trimmingCharacters(in: .whitespacesAndNewlines)
                break
            }
        }
        guard !newStem.isEmpty, !newStem.hasPrefix("."), !newStem.contains("/"),
              newStem.rangeOfCharacter(from: .controlCharacters) == nil else {
            throw CaptureRenameError.invalidName
        }
        let sources = allURLs
        for file in sources {
            let folder = file.deletingLastPathComponent()
            guard folder.standardizedFileURL.path == Self.directory.standardizedFileURL.path else {
                throw CaptureRenameError.outsideLibrary
            }
            let filename = newStem + "." + file.pathExtension
            guard filename.utf8.count <= 255 else { throw CaptureRenameError.invalidName }
        }
        if newStem == stem { return stem }

        let fm = FileManager.default
        var moves = [(source: URL, destination: URL)]()
        for file in sources {
            let destination = Self.directory.appendingPathComponent(newStem + "." + file.pathExtension, isDirectory: false)
            if fm.fileExists(atPath: destination.path) {
                throw CaptureRenameError.nameInUse
            }
            moves.append((file, destination))
        }
        var completed = [(source: URL, destination: URL)]()
        do {
            for pair in moves {
                try fm.moveItem(at: pair.source, to: pair.destination)
                completed.append(pair)
            }
            return newStem
        } catch let error as CocoaError where error.code == .fileWriteFileExists {
            for pair in completed.reversed() { try? fm.moveItem(at: pair.destination, to: pair.source) }
            throw CaptureRenameError.nameInUse
        } catch {
            for pair in completed.reversed() { try? fm.moveItem(at: pair.destination, to: pair.source) }
            throw error
        }
    }

    static func entries() throws -> [Self] {
        let keys: Set<URLResourceKey> = [.fileSizeKey, .isRegularFileKey, .contentModificationDateKey]
        let urls = try FileManager.default.contentsOfDirectory(
            at: directory, includingPropertiesForKeys: Array(keys), options: .skipsHiddenFiles
        )
        var grouped = [String: (capture: InspectedFile?, model: InspectedFile?)]()
        for url in urls {
            guard let inspected = try? InspectedFile.inspect(url) else { continue }
            var bucket = grouped[inspected.stem] ?? (nil, nil)
            switch inspected.kind {
            case .scan: bucket.capture = inspected
            case .model: bucket.model = inspected
            }
            grouped[inspected.stem] = bucket
        }
        return grouped.compactMap { stem, pair in
            let capture = pair.capture
            let model = pair.model
            guard capture != nil || model != nil else { return nil }
            let captureSide: Int
            if case .scan(let side) = capture?.kind { captureSide = side } else { captureSide = 0 }
            let modelStride: Int
            let modelSide: Int
            if case .model(let stride, let side) = model?.kind {
                modelStride = stride
                modelSide = side
            } else {
                modelStride = 0
                modelSide = 0
            }
            let latest = max(capture?.date ?? .distantPast, model?.date ?? .distantPast)
            return Self(
                stem: stem,
                captureURL: capture?.url,
                modelURL: model?.url,
                captureSide: captureSide,
                captureFrames: capture?.count ?? 0,
                modelStride: modelStride,
                modelSide: modelSide,
                modelCount: model?.count ?? 0,
                date: latest
            )
        }
        .sorted { $0.date == $1.date ? $0.name > $1.name : $0.date > $1.date }
    }

    func thumbnail() -> CGImage? {
        if let captureURL {
            guard let file = try? FileHandle(forReadingFrom: captureURL) else { return nil }
            defer { try? file.close() }
            let length = captureSide * captureSide * 3
            do { try file.seek(toOffset: 72) }
            catch { return nil }
            guard let rgb = try? file.read(upToCount: length), rgb.count == length else { return nil }
            return Self.image(rgb, side: captureSide)
        }
        if let modelURL {
            return Self.modelThumbnail(url: modelURL, count: modelCount, stride: modelStride, sourceSide: modelSide)
        }
        return nil
    }

    private static func image(_ rgb: Data, side: Int) -> CGImage? {
        guard let provider = CGDataProvider(data: rgb as CFData) else { return nil }
        return CGImage(width: side, height: side, bitsPerComponent: 8, bitsPerPixel: 24,
                       bytesPerRow: side * 3, space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: [], provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    private static func modelThumbnail(url: URL, count: Int, stride: Int, sourceSide: Int) -> CGImage? {
        // Show a small projection of the stored points from the model's first camera.
        guard let data = try? Data(contentsOf: url, options: .mappedIfSafe),
              data.count >= 72 + count * stride else { return nil }
        let width = 144
        let scale = Float(width) / Float(sourceSide)
        var rgb = Data(repeating: 18, count: width * width * 3)
        var depths = [Float](repeating: .infinity, count: width * width)
        data.withUnsafeBytes { source in
            func float(_ offset: Int) -> Float {
                Float(bitPattern: UInt32(littleEndian: source.loadUnaligned(fromByteOffset: offset, as: UInt32.self)))
            }
            let camera = (0..<16).map { float(8 + $0 * 4) }
            func axis(_ i: Int) -> SIMD3<Float> { SIMD3(camera[i], camera[i + 1], camera[i + 2]) }
            let right = axis(0), up = axis(3), back = axis(6), eye = axis(9)
            func dot(_ a: SIMD3<Float>, _ b: SIMD3<Float>) -> Float {
                let products = a * b
                return products.x + products.y + products.z
            }
            for index in 0..<count {
                if Task.isCancelled { break }
                let at = 72 + index * stride
                let point: SIMD3<Float>
                if stride == 8 {
                    let key = UInt32(littleEndian: source.loadUnaligned(fromByteOffset: at, as: UInt32.self))
                    if source[3] != 49 { // NVX2–4
                        let level = source[3] == 52 ? min(Int(source[79] >> 1), 24) : 0
                        let cell: Float = source[3] == 50 ? 0.01 : 0.008 * Float(1 << level)
                        let address = UInt64(key) | (UInt64(source[at + 7] & 1) << 32)
                        func coord(_ shift: Int) -> Float { (Float((address >> shift) & 2047) - 1023.5) * cell }
                        point = SIMD3(coord(0), coord(11), coord(22))
                    } else {
                        func coord(_ shift: Int) -> Float { (Float((key >> shift) & 511) - 255.5) * 0.05 }
                        point = SIMD3(coord(0), coord(9), coord(18))
                    }
                } else {
                    point = SIMD3(float(at), float(at + 4), float(at + 8)) - eye
                }
                let depth = -dot(point, back)
                guard depth.isFinite, depth > 0.04 else { continue }
                let x = (camera[14] + camera[12] * dot(point, right) / depth) * scale
                let y = (camera[15] - camera[13] * dot(point, up) / depth) * scale
                guard x >= 0, x < Float(width), y >= 0, y < Float(width) else { continue }
                let color = at + (stride == 96 ? 48 : 20)
                let centerX = Int(x), centerY = Int(y)
                for row in max(0, centerY - 1)...min(width - 1, centerY + 1) {
                    for col in max(0, centerX - 1)...min(width - 1, centerX + 1) {
                        let pixel = row * width + col
                        guard depth < depths[pixel] else { continue }
                        depths[pixel] = depth
                        for channel in 0..<3 {
                            if stride == 8 {
                                rgb[pixel * 3 + channel] = source[at + 4 + channel]
                                continue
                            }
                            let value = float(color + 4 * channel)
                            if value.isFinite { rgb[pixel * 3 + channel] = UInt8(max(0, min(1, value)) * 255) }
                        }
                    }
                }
            }
        }
        return Self.image(rgb, side: width)
    }
}

private enum CaptureImportError: LocalizedError {
    case invalidFile

    var errorDescription: String? { "Choose a valid NS Capture scan (.nscap) or model (.nsgs)." }
}

private enum CaptureRenameError: LocalizedError {
    case invalidName, nameInUse, outsideLibrary

    var errorDescription: String? {
        switch self {
        case .invalidName: "Enter a shorter, valid record name without a leading period or slash."
        case .nameInUse: "A record already has that name."
        case .outsideLibrary: "The file is outside the library."
        }
    }
}

private struct CaptureLibraryExport: Transferable {
    let url: URL

    static var transferRepresentation: some TransferRepresentation {
        FileRepresentation(exportedContentType: .data) { item in
            SentTransferredFile(item.url)
        }
    }
}

private struct CaptureLibraryView: View {
    let open: (URL) -> Void
    let renamed: (String, String) -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var entries: [CaptureLibraryEntry] = []
    @State private var loading = true
    @State private var importing = false
    @State private var deleting = false
    @State private var showImporter = false
    @State private var selecting = false
    @State private var selected: Set<String> = []
    @State private var pendingDeletion: [CaptureLibraryEntry] = []
    @State private var showDeleteConfirmation = false
    @State private var pendingRename: CaptureLibraryEntry?
    @State private var showRename = false
    @State private var renameText = ""
    @State private var errorMessage: String?
    private let columns = [GridItem(.adaptive(minimum: 148), spacing: 12, alignment: .top)]

    private var busy: Bool { loading || importing || deleting }
    private var selectedEntries: [CaptureLibraryEntry] { entries.filter { selected.contains($0.id) } }

    var body: some View {
        NavigationStack {
            Group {
                if busy {
                    ProgressView(deleting ? "Deleting…" : importing ? "Importing…" : "Loading…")
                } else if entries.isEmpty {
                    VStack(spacing: 12) {
                        Image(systemName: "square.grid.2x2").font(.largeTitle)
                        Text("No scans or models yet").font(.headline)
                        Button("Import files") { showImporter = true }
                            .buttonStyle(.borderedProminent)
                    }
                } else {
                    ScrollView {
                        LazyVGrid(columns: columns, spacing: 14) {
                            ForEach(entries) { entry in
                                CaptureLibraryTile(
                                    entry: entry, selecting: selecting, selected: selected.contains(entry.id),
                                    activate: {
                                        if selecting {
                                            if !selected.insert(entry.id).inserted { selected.remove(entry.id) }
                                        } else {
                                            open(entry.primaryURL)
                                        }
                                    },
                                    select: {
                                        selecting = true
                                        selected = [entry.id]
                                    },
                                    rename: { promptForRename(entry) },
                                    delete: { confirmDeletion([entry]) }
                                )
                            }
                        }
                        .padding(16)
                    }
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .background(Color(uiColor: .systemBackground))
            .navigationTitle("Library")
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    if selecting {
                        Button("Cancel") { endSelection() }.disabled(busy)
                    } else {
                        Button("Done") { dismiss() }.disabled(busy)
                    }
                }
                ToolbarItemGroup(placement: .primaryAction) {
                    if selecting {
                        Button(selected.count == entries.count ? "Deselect All" : "Select All") {
                            if selected.count == entries.count {
                                selected.removeAll()
                            } else {
                                selected = Set(entries.map(\.id))
                            }
                        }
                        .disabled(busy || entries.isEmpty)
                    } else {
                        if !entries.isEmpty {
                            Button("Select") { selecting = true }.disabled(busy)
                        }
                        Button { showImporter = true } label: {
                            Label("Import", systemImage: "square.and.arrow.down")
                        }
                        .disabled(busy)
                    }
                }
                if selecting {
                    ToolbarItemGroup(placement: .bottomBar) {
                        Text("\(selected.count) selected").font(.subheadline.monospacedDigit())
                        Spacer()
                        if !selected.isEmpty {
                            ShareLink(items: selectedEntries.flatMap(\.allURLs).map { CaptureLibraryExport(url: $0) },
                                      preview: { SharePreview($0.url.lastPathComponent) }) {
                                Label("Export selected", systemImage: "square.and.arrow.up")
                            }
                            .disabled(busy)
                            Button(role: .destructive) { confirmDeletion(selectedEntries) } label: {
                                Label("Delete selected", systemImage: "trash")
                            }
                            .disabled(busy)
                        }
                    }
                }
            }
        }
        .task { await reload() }
        .confirmationDialog(
            pendingDeletion.count == 1 ? "Delete this record?" : "Delete \(pendingDeletion.count) records?",
            isPresented: $showDeleteConfirmation, titleVisibility: .visible
        ) {
            Button("Delete", role: .destructive) { deleteFiles(pendingDeletion) }
            Button("Cancel", role: .cancel) { pendingDeletion = [] }
        } message: {
            Text("Deleted records are permanently removed from the library.")
        }
        .alert("Rename record", isPresented: $showRename) {
            TextField("Name", text: $renameText)
            Button("Cancel", role: .cancel) { pendingRename = nil }
            Button("Rename") { renameRecord() }
                .disabled(renameText.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
        } message: {
            Text("Both the scan and model in this record will be renamed.")
        }
        .fileImporter(isPresented: $showImporter, allowedContentTypes: [.data], allowsMultipleSelection: true) { result in
            switch result {
            case .success(let urls): importFiles(urls)
            case .failure(let error): errorMessage = error.localizedDescription
            }
        }
        .alert("Library", isPresented: Binding(get: { errorMessage != nil }, set: { if !$0 { errorMessage = nil } })) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(errorMessage ?? "")
        }
    }

    private func reload() async {
        do {
            entries = try await Task.detached(priority: .userInitiated) { try CaptureLibraryEntry.entries() }.value
            selected.formIntersection(entries.map(\.id))
        } catch {
            errorMessage = error.localizedDescription
        }
        loading = false
    }

    private func endSelection() {
        selecting = false
        selected.removeAll()
    }

    private func promptForRename(_ entry: CaptureLibraryEntry) {
        pendingRename = entry
        renameText = entry.name
        showRename = true
    }

    private func renameRecord() {
        guard let entry = pendingRename else { return }
        pendingRename = nil
        do {
            let newStem = try entry.rename(to: renameText)
            if newStem != entry.stem {
                renamed(entry.stem, newStem)
                Task { await reload() }
            }
        } catch {
            errorMessage = error.localizedDescription
        }
    }

    private func confirmDeletion(_ files: [CaptureLibraryEntry]) {
        guard !files.isEmpty else { return }
        pendingDeletion = files
        showDeleteConfirmation = true
    }

    private func deleteFiles(_ files: [CaptureLibraryEntry]) {
        pendingDeletion = []
        deleting = true
        Task {
            let failures = await Task.detached(priority: .userInitiated) {
                Self.removeLibraryFiles(files)
            }.value
            await reload()
            deleting = false
            if selected.isEmpty { endSelection() }
            if !failures.isEmpty { errorMessage = failures.joined(separator: "\n") }
        }
    }

    private nonisolated static func removeLibraryFiles(_ records: [CaptureLibraryEntry]) -> [String] {
        var failures = [String]()
        let directory = CaptureLibraryEntry.directory.standardizedFileURL.path
        for entry in records {
            for url in entry.allURLs {
                guard url.deletingLastPathComponent().standardizedFileURL.path == directory else {
                    failures.append("Couldn’t delete \(entry.name) from the library.")
                    continue
                }
                do {
                    try FileManager.default.removeItem(at: url)
                } catch let error as CocoaError where error.code == .fileNoSuchFile {
                    continue
                } catch {
                    failures.append("\(url.lastPathComponent): \(error.localizedDescription)")
                }
            }
        }
        return failures
    }

    private func importFiles(_ urls: [URL]) {
        importing = true
        Task {
            let failures = await Task.detached(priority: .userInitiated) {
                var failures = [String]()
                for url in urls {
                    do { try Self.copyIntoLibrary(url) }
                    catch { failures.append("\(url.lastPathComponent): \(error.localizedDescription)") }
                }
                return failures
            }.value
            await reload()
            importing = false
            if !failures.isEmpty { errorMessage = failures.joined(separator: "\n") }
        }
    }

    private nonisolated static func copyIntoLibrary(_ url: URL) throws {
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        let coordinator = NSFileCoordinator()
        var coordinationError: NSError?
        var copyError: Error?
        coordinator.coordinate(readingItemAt: url, options: [.withoutChanges], error: &coordinationError) { input in
            do {
                _ = try InspectedFile.inspect(input)
                let directory = CaptureLibraryEntry.directory
                let fm = FileManager.default
                let staged = directory.appendingPathComponent(".import-\(UUID().uuidString)")
                defer { try? fm.removeItem(at: staged) }
                try fm.copyItem(at: input, to: staged)
                let stem = url.deletingPathExtension().lastPathComponent
                let ext = url.pathExtension.lowercased()
                var destination = directory.appendingPathComponent(url.lastPathComponent)
                var suffix = 2
                while fm.fileExists(atPath: destination.path) {
                    destination = directory.appendingPathComponent("\(stem) \(suffix).\(ext)")
                    suffix += 1
                }
                try fm.moveItem(at: staged, to: destination)
            } catch {
                copyError = error
            }
        }
        if let coordinationError { throw coordinationError }
        if let copyError { throw copyError }
    }
}

private struct CaptureLibraryTile: View {
    let entry: CaptureLibraryEntry
    let selecting: Bool
    let selected: Bool
    let activate: () -> Void
    let select: () -> Void
    let rename: () -> Void
    let delete: () -> Void
    @State private var thumbnail: CGImage?

    var body: some View {
        Button(action: activate) {
            Rectangle()
                .fill(Color(uiColor: .tertiarySystemFill))
                .aspectRatio(1, contentMode: .fit)
                .overlay {
                    if let thumbnail {
                        Image(decorative: thumbnail, scale: 1)
                            .resizable().scaledToFill()
                    }
                }
                .clipShape(RoundedRectangle(cornerRadius: 16))
                .overlay {
                    if selected {
                        RoundedRectangle(cornerRadius: 16).strokeBorder(Color.accentColor, lineWidth: 3)
                    }
                }
        }
        .buttonStyle(.plain)
        .accessibilityLabel(entry.accessibilityTitle)
        .accessibilityValue(selecting ? (selected ? "Selected" : "Unselected") : "")
        .overlay(alignment: .topLeading) {
            HStack(spacing: 4) {
                if entry.hasCapture {
                    Image(systemName: entry.hasModel ? "play.rectangle.fill" : "viewfinder")
                        .font(.caption.weight(.semibold))
                }
                if entry.hasModel {
                    Image(systemName: "cube.fill")
                        .font(.caption.weight(.semibold))
                }
            }
            .padding(.horizontal, entry.hasCapture && entry.hasModel ? 9 : 0)
            .frame(minWidth: 31, minHeight: 31)
            .background(.regularMaterial, in: Capsule())
            .padding(9)
            .accessibilityHidden(true)
            .allowsHitTesting(false)
        }
        .overlay(alignment: .topTrailing) {
            if selecting {
                Image(systemName: selected ? "checkmark.circle.fill" : "circle")
                    .font(.title3.weight(.semibold))
                    .foregroundStyle(selected ? Color.accentColor : Color.primary)
                    .frame(width: 38, height: 38)
                    .background(.regularMaterial, in: Circle())
                    .padding(6)
                    .accessibilityHidden(true)
                    .allowsHitTesting(false)
            } else {
                Menu {
                    Button(action: rename) {
                        Label("Rename", systemImage: "pencil")
                    }
                    ShareLink(items: entry.allURLs.map { CaptureLibraryExport(url: $0) },
                              preview: { SharePreview($0.url.lastPathComponent) }) {
                        Label("Export", systemImage: "square.and.arrow.up")
                    }
                    Button(action: select) {
                        Label("Select", systemImage: "checkmark.circle")
                    }
                    Button(role: .destructive, action: delete) {
                        Label("Delete", systemImage: "trash")
                    }
                } label: {
                    Image(systemName: "ellipsis")
                        .font(.subheadline.weight(.semibold))
                        .frame(width: 34, height: 34)
                        .background(.regularMaterial, in: Circle())
                        .frame(width: 44, height: 44)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("Actions for \(entry.name)")
                .padding(4)
            }
        }
        .task(id: entry.id) {
            let item = entry
            let task = Task.detached(priority: .utility) { item.thumbnail() }
            thumbnail = await withTaskCancellationHandler { await task.value } onCancel: { task.cancel() }
        }
    }
}
#endif
