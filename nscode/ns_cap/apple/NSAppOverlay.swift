import CoreTransferable
import UniformTypeIdentifiers

// State and action values match main.ns.
private enum CaptureMode: Int32 {
    case idle, permission, scanning, capturePlaying, capturePaused, training
    case model, recordModel, recordCapturePlaying, recordCapturePaused, opening, singleFrame
}

private enum CaptureAction: Int32 {
    case scan = 1, open, train, detail, cancel, togglePlayback, showCapture, showModel
    case reset, libraryShow, libraryClose, librarySelect, camera, libraryRename, cameraChoice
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

private struct CaptureSnapshot: Equatable, Sendable {
    let mode: Int32
    let status: String
    let badge: String
    let progress: Double
    let cameraView: Int32
}

@MainActor
private final class CaptureControls: ObservableObject {
    static let shared = CaptureControls()
    @Published private(set) var snapshot = CaptureSnapshot(
        mode: CaptureMode.idle.rawValue, status: "", badge: "", progress: -1, cameraView: 0
    )

    func receive(_ value: CaptureSnapshot) {
        if snapshot != value { snapshot = value }
    }
}

private func publishCaptureControls(
    _ mode: Int32, _ status: UnsafePointer<CChar>, _ badge: UnsafePointer<CChar>, _ progress: Double
) {
    let snapshot = CaptureSnapshot(mode: mode, status: String(cString: status),
                                   badge: String(cString: badge), progress: progress,
                                   cameraView: camera_tracking_room_view())
    DispatchQueue.main.async { CaptureControls.shared.receive(snapshot) }
}

private struct NSAppOverlay: View {
    @ObservedObject private var controls = CaptureControls.shared
    @State private var showingLibrary = false
    @State private var selectedFile: URL?

    private var snapshot: CaptureSnapshot { controls.snapshot }
    private var mode: CaptureMode { CaptureMode(rawValue: snapshot.mode) ?? .idle }
    private var hasRecordSwitcher: Bool {
        mode == .recordModel || mode == .recordCapturePlaying || mode == .recordCapturePaused
    }
    private var showsTopStatus: Bool { mode == .model || mode == .recordModel || mode == .training }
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
        .environment(\.colorScheme, .dark)
        .onAppear {
            _ = Self.availableCameras
            view_overlay_register(publishCaptureControls)
        }
        .fullScreenCover(isPresented: $showingLibrary, onDismiss: closeLibrary) {
            CaptureLibraryView(open: { entry in
                selectedFile = entry
                showingLibrary = false
            }, renamed: libraryRecordRenamed)
        }
    }

    private var recordModePicker: some View {
        let inModel = mode == .recordModel
        return HStack(spacing: 4) {
            recordModeButton("Capture", "play.rectangle", active: !inModel, action: .showCapture)
            recordModeButton("Model", "cube", active: inModel, action: .showModel)
        }
        .padding(4)
        .modifier(CaptureGlassPanel(shape: Capsule()))
    }

    private func recordModeButton(_ title: String, _ symbol: String, active: Bool, action: CaptureAction) -> some View {
        Button {
            view_overlay_send_action(action.rawValue)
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
            action("Stop", "stop.fill", .scan, prominent: true, tint: .red)
        case .capturePlaying, .capturePaused:
            HStack(spacing: 10) {
                libraryButton
                icon(mode == .capturePlaying ? "Pause" : "Play",
                     mode == .capturePlaying ? "pause.fill" : "play.fill", .togglePlayback)
                action("Train", "cube", .train, prominent: true)
                icon("Train detail", "sparkles", .detail)
                icon("Camera", "camera", .camera)
            }
        case .training:
            action("Cancel training", "xmark", .cancel)
        case .recordCapturePlaying, .recordCapturePaused:
            HStack(spacing: 12) {
                libraryButton
                action(mode == .recordCapturePlaying ? "Pause" : "Play",
                       mode == .recordCapturePlaying ? "pause.fill" : "play.fill",
                       .togglePlayback, prominent: true)
                icon("Camera", "camera", .camera)
            }
        case .recordModel, .model:
            HStack(spacing: 12) {
                libraryButton
                action("Camera", "camera", .camera, prominent: true)
                icon("Reset view", "arrow.counterclockwise", .reset)
            }
        case .singleFrame:
            HStack(spacing: 12) {
                libraryButton
                action("Camera", "camera", .camera, prominent: true)
            }
        case .idle:
            HStack(spacing: 12) {
                libraryButton
                action("Scan room", "viewfinder", .scan, prominent: true)
            }
        case .opening:
            EmptyView()
        }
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

    private func icon(_ title: String, _ symbol: String, _ action: CaptureAction) -> some View {
        Button {
            view_overlay_send_action(action.rawValue)
        } label: {
            Image(systemName: symbol).font(.title3.weight(.medium))
                .frame(width: 32, height: 34)
        }
        .accessibilityLabel(title)
        .modifier(CaptureGlassButton(prominent: false, circular: true))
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

    func body(content: Content) -> some View {
        if #available(iOS 26.0, *) {
            let border: ButtonBorderShape = circular ? .circle : .capsule
            if prominent {
                content.buttonBorderShape(border).buttonStyle(.glassProminent).controlSize(.large)
            } else {
                content.buttonBorderShape(border).buttonStyle(.glass).controlSize(.large)
            }
        } else {
            if prominent {
                content.buttonBorderShape(.capsule).buttonStyle(.borderedProminent).controlSize(.large)
            } else {
                content.buttonBorderShape(.capsule).buttonStyle(.bordered).controlSize(.large)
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
        case "CAP1", "CAP2", "CAP3":
            let side = magic == "CAP1" ? 64 : 384
            let room = magic == "CAP3"
            let frameBytes = 64 + side * side * 3 + (room ? 4 + 64 * 64 * 2 : 0)
            guard ext == "nscap", (1...(room ? 120 : 48)).contains(count),
                  size == 8 + count * frameBytes else { throw CaptureImportError.invalidFile }
            kind = .scan(side: side)
        case "NGS1", "NGS2", "NGS3", "NGS4":
            let stride = magic == "NGS1" || magic == "NGS2" ? 32 : 96
            guard ext == "nsgs", (1...131_072).contains(count) else { throw CaptureImportError.invalidFile }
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
                let point = SIMD3(float(at), float(at + 4), float(at + 8)) - eye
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
