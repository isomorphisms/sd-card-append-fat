import Darwin
import Foundation

/// The arena's flock serializes file access across callers. The session lock
/// also covers the interval between that lock being released by the bridge
/// and our recording an unresolved commit. No FSKit callback runs under it.
final class AppendFATSession {
    private enum State { case active, uncertain, unloaded }
    private let lock = NSLock()
    private var state = State.active
    private let directory: URL
    private let arenaPath: String
    private let backing: Backing

    private struct Identity: Equatable {
        let device: dev_t
        let inode: ino_t

        init?(_ path: String, directory: Bool = false) {
            var info = stat()
            guard lstat(path, &info) == 0,
                  info.st_uid == geteuid(), info.st_mode & 0o022 == 0,
                  info.st_mode & mode_t(S_IFMT) == mode_t(directory ? S_IFDIR : S_IFREG),
                  directory || info.st_nlink == 1 else { return nil }
            device = info.st_dev
            inode = info.st_ino
        }
    }

    private struct Backing: Equatable {
        let directoryID: Identity
        let arenaID: Identity
        let lockID: Identity

        init?(_ directory: URL, _ arena: String) {
            // This preflight detects existing aliases and replacements between
            // calls. It cannot eliminate a rename racing a path-based open.
            guard directory.resolvingSymlinksInPath().path == directory.path,
                  let root = Identity(directory.path, directory: true),
                  let data = Identity(arena),
                  let lock = Identity(arena + ".lock"),
                  let used = Identity(arena + ".used"),
                  data.device == root.device, lock.device == root.device,
                  used.device == root.device else { return nil }
            directoryID = root
            arenaID = data
            lockID = lock
            // Publishing a new length legitimately replaces the .used inode.
        }
    }

    init?(directory: URL) {
        guard directory.isFileURL, (directory.host ?? "").isEmpty,
              directory.path.hasPrefix("/"), directory.path != "/",
              !directory.path.utf8.contains(0),
              directory.path != FileManager.default.homeDirectoryForCurrentUser.path
        else { return nil }
        let arena = directory.appendingPathComponent("append.arena", isDirectory: false).path
        guard let identity = Backing(directory, arena) else { return nil }
        self.directory = directory
        arenaPath = arena
        backing = identity
    }

    func access(_ operation: (String) -> Int32) -> Int32 {
        lock.lock()
        defer { lock.unlock() }
        switch state {
        case .unloaded: return ENXIO
        case .uncertain: return EIO
        case .active: break
        }
        guard Backing(directory, arenaPath) == backing else {
            state = .uncertain
            return EIO
        }
        return operation(arenaPath)
    }

    func append(at offset: UInt64, length: Int,
                _ operation: (String, inout UInt64, inout Int32) -> Int32) -> Int32 {
        access { path in
            guard length >= 0, offset <= UInt64(Int64.max),
                  UInt64(length) <= UInt64(Int64.max) - offset else { return EOVERFLOW }
            var committed = UInt64.max
            var indeterminate: Int32 = 0
            let code = operation(path, &committed, &indeterminate)
            if indeterminate != 0 || (code == 0 && committed != offset + UInt64(length)) {
                // A new status lookup could see the renamed length even if
                // its directory sync failed. Do not authorize a blind retry.
                state = .uncertain
                return EIO
            }
            return code
        }
    }

    func invalidate() {
        lock.lock()
        state = .unloaded
        lock.unlock()
    }
}
