import Darwin
import Dispatch
import Foundation

// Run the extension's per-volume policy with injected bridge outcomes.
// The C tests separately exercise the real arena and publication faults.
@main
enum SessionChecks {
    private static func create(_ path: String) {
        let fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode_t(0o600))
        precondition(fd >= 0)
        precondition(close(fd) == 0)
    }

    private static func expectBlocked(_ session: AppendFATSession, _ code: Int32) {
        precondition(session.access { _ in
            fatalError("read or status entered a blocked session")
        } == code)
        precondition(session.append(at: 2, length: 1) { _, _, _ in
            fatalError("write entered a blocked session")
        } == code)
    }

    static func main() {
        let directory = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
            .appendingPathComponent(UUID().uuidString, isDirectory: true)
        precondition(mkdir(directory.path, 0o700) == 0)
        defer { precondition(rmdir(directory.path) == 0) }
        let arena = directory.appendingPathComponent("append.arena").path
        let used = arena + ".used"
        let lock = arena + ".lock"
        precondition(AppendFATSession(directory: directory) == nil)
        for path in [arena, used, lock] { create(path) }
        defer {
            for path in [arena, used, lock] { precondition(unlink(path) == 0) }
        }
        let alias = directory.appendingPathComponent("alias", isDirectory: true)
        precondition(symlink(directory.path, alias.path) == 0)
        precondition(AppendFATSession(directory: alias) == nil)
        precondition(unlink(alias.path) == 0)
        precondition(chmod(directory.path, 0o722) == 0)
        precondition(AppendFATSession(directory: directory) == nil)
        precondition(chmod(directory.path, 0o700) == 0)

        let writer = AppendFATSession(directory: directory)!
        precondition(writer.append(at: 1, length: 1) { path, _, _ in
            precondition(path == arena)
            return EIO // data sync failed before publication
        } == EIO)
        precondition(writer.append(at: 1, length: 1) { _, end, _ in
            create(used + ".new")
            precondition(rename(used + ".new", used) == 0)
            end = 2
            return 0
        } == 0)
        precondition(writer.access { _ in 0 } == 0)
        precondition(writer.append(at: UInt64(Int64.max), length: 1) { _, _, _ in
            fatalError("overflow reached the bridge")
        } == EOVERFLOW)
        precondition(writer.append(at: 1, length: 1) { _, _, _ in ESPIPE } == ESPIPE)
        writer.invalidate()
        expectBlocked(writer, ENXIO)

        // Every caller sees EIO. Only the first may enter the bridge, because
        // its length publication could not be reconciled under the file lock.
        let uncertain = AppendFATSession(directory: directory)!
        let entries = DispatchSemaphore(value: 1)
        DispatchQueue.concurrentPerform(iterations: 16) { _ in
            let code = uncertain.append(at: 2, length: 1) { _, _, indeterminate in
                precondition(entries.wait(timeout: .now()) == .success)
                indeterminate = 1
                return EIO
            }
            precondition(code == EIO)
        }
        precondition(entries.wait(timeout: .now()) == .timedOut)
        entries.signal()
        expectBlocked(uncertain, EIO)

        let mismatch = AppendFATSession(directory: directory)!
        precondition(mismatch.append(at: 2, length: 1) { _, end, _ in
            end = 2 // success without the requested length is unsafe
            return 0
        } == EIO)
        expectBlocked(mismatch, EIO)

        let replaced = AppendFATSession(directory: directory)!
        create(lock + ".new")
        precondition(rename(lock + ".new", lock) == 0)
        expectBlocked(replaced, EIO)
        precondition(link(arena, arena + ".alias") == 0)
        precondition(AppendFATSession(directory: directory) == nil)
        precondition(unlink(arena + ".alias") == 0)
        precondition(unlink(used) == 0)
        precondition(symlink(arena, used) == 0)
        precondition(AppendFATSession(directory: directory) == nil)
        print("PASS: Swift session checks (injected outcomes, no FSKit mount)")
    }
}
