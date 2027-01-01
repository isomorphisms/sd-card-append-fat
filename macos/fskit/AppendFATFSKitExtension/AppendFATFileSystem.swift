import Darwin
import Foundation
import FSKit

/// Path-backed FSKit resource. The path is an explicit scratch directory
/// containing an EXISTING append.arena and its .used/.lock sidecars.
/// Never mount the host's root directory or create backing files at mount.
final class AppendFATFileSystem: FSUnaryFileSystem, FSUnaryFileSystemOperations {
    private static let containerUUID = UUID(uuidString: "E5358821-2897-4AC4-A740-8A25542CE8FA")!
    private let stateLock = NSLock()
    private var volume: AppendFATVolume?
    private var scopedURL: URL?

    func probeResource(resource: FSResource,
                       replyHandler: @escaping (FSProbeResult?, (any Error)?) -> Void) {
        guard let path = resource as? FSPathURLResource,
              path.url.isFileURL, path.url.startAccessingSecurityScopedResource() else {
            return replyHandler(.notRecognized, nil)
        }
        let session = AppendFATSession(directory: path.url)
        let recognized = session?.status().code == 0
        path.url.stopAccessingSecurityScopedResource()
        guard recognized else {
            return replyHandler(.notRecognized, nil)
        }
        replyHandler(.usable(name: "AppendFAT",
                             containerID: FSContainerIdentifier(uuid: Self.containerUUID)), nil)
    }

    func loadResource(resource: FSResource, options: FSTaskOptions,
                      replyHandler: @escaping (FSVolume?, (any Error)?) -> Void) {
        guard let path = resource as? FSPathURLResource, path.url.isFileURL,
              path.url.path.hasPrefix("/"), path.isWritable else {
            return replyHandler(nil, POSIXError(.EINVAL))
        }
        if options.taskOptions.contains(where: { $0 == "-f" || $0.hasPrefix("-f ") }) {
            return replyHandler(nil, POSIXError(.ENOTSUP))
        }

        do {
            let loaded = try load(path.url)
            replyHandler(loaded, nil)
        } catch {
            replyHandler(nil, error)
        }
    }

    // Return to FSKit only after releasing the state lock. A completion may
    // immediately initiate another operation, including an unload.
    private func load(_ directory: URL) throws -> AppendFATVolume {
        stateLock.lock()
        defer { stateLock.unlock() }
        guard volume == nil else { throw POSIXError(.EBUSY) }

        // Scope is held until unload; FSKit's sandbox cannot inspect an
        // arbitrary path unless the security-scoped resource grants access.
        guard directory.startAccessingSecurityScopedResource() else {
            throw POSIXError(.EACCES)
        }
        guard let session = AppendFATSession(directory: directory) else {
            directory.stopAccessingSecurityScopedResource()
            throw POSIXError(.EINVAL)
        }
        let code = session.status().code
        guard code == 0 else {
            directory.stopAccessingSecurityScopedResource()
            throw Self.posix(code)
        }
        let loaded = AppendFATVolume(session: session)
        volume = loaded
        scopedURL = directory
        containerStatus = .ready
        return loaded
    }

    func unloadResource(resource: FSResource, options: FSTaskOptions,
                        replyHandler: @escaping ((any Error)?) -> Void) {
        stateLock.lock()
        guard let path = resource as? FSPathURLResource,
              let previousScope = scopedURL, path.url.path == previousScope.path,
              let loaded = volume else {
            stateLock.unlock()
            return replyHandler(POSIXError(.EINVAL))
        }
        // Drain in-flight I/O and reject stale callbacks before losing scope.
        loaded.invalidate()
        scopedURL = nil
        volume = nil
        previousScope.stopAccessingSecurityScopedResource()
        stateLock.unlock()
        replyHandler(nil)
    }

    private static func posix(_ code: Int32) -> POSIXError {
        POSIXError(POSIXError.Code(rawValue: code) ?? .EIO)
    }
}
