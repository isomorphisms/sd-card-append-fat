# AppendFAT on a Mac's internal SSD — FSKit

**Experimental. Signed mount acceptance is outstanding.** This FSKit
extension exposes a logical log above an existing APFS file. It leaves
physical allocation to APFS and runs independently of the Linux driver.

## Platform

- macOS 26+: FSKit supports `FSPathURLResource`; mount a dedicated source
  directory on the Mac's existing APFS filesystem as an FSKit volume.
- macOS 15.4–15.x: FSKit exists but the path-resource strategy here requires
  newer APIs. A virtual disk-image/block-resource version is possible, but
  not implemented here.
- No raw SSD access, formatting, partition changes, root, or kernel extension.

## Actual first filesystem slice

```text
Finder / Terminal / IB
      ↓
~/AppendFAT-mounted/append.log         (logical visible file)
      ↓
FSKit app extension (Swift API shell)
      ↓
AppendFATBridge.c
      ↓
lib/appendfat_arena.{c,h}              (shared userspace arena)
      ↓
~/AppendFAT-source/append.arena         (physical APFS file)
~/AppendFAT-source/append.arena.used
~/AppendFAT-source/append.arena.lock
```

The mount exposes one file, `append.log`. Reads are permitted at any
offset. A write succeeds **only** when its offset equals the committed end;
the bridge takes the arena lock, appends, synchronizes data, and publishes the
new committed end. Stale-offset writes, arbitrary overwrite, truncate,
unlink, create, rename, and symlinks are refused. Metadata reports the
logical committed size, not the arena's trailing zero capacity.

APFS copy-on-write can allocate new blocks on rewrite. FSKit caching,
O_APPEND propagation, Finder behavior, extension activation and crash
recovery are still acceptance gates.

## Which writes can be retried

For a log containing A, append B at offset 1. The bridge keeps the arena
lock until it has classified the result. The Swift session serializes
each call together with the decision to allow or block subsequent I/O.

| Observation | Result | Next operation |
| --- | --- | --- |
| Data or temporary cursor sync fails before rename | A remains visible | Retry at offset 1 |
| Directory sync fails after rename and a fresh read finds AB at the expected end | Repeat all three syncs once, without appending B again | Report success only if republication succeeds |
| Length, file identity or tail differs, or the retry fails | Return EIO with an indeterminate outcome | Stop session I/O and preserve evidence |

A new session does not remember an uncertainty from the old one. Before
any manual retry, compare the original offset, length and bytes after
reopening and again after remounting. If they disagree, leave the source
untouched. A cached read alone cannot establish persistence.

The session requires an accessible security-scoped URL, stable owner-controlled
source directory, data file and lock, and a regular single-link cursor file.
It rechecks those identities before I/O and accepts replacement of the cursor
by atomic rename. These path checks cannot exclude concurrent path substitution
between validation and open. Keep other processes out of the scratch source.

## Local scratch experiment (only with the Mac owner's participation)

1. Record `sw_vers -productVersion`, `uname -m`, and `xcodebuild -version`.
   The path-backed extension requires macOS 26+ and a suitable Xcode SDK.
2. On a new disposable source directory, use an **ICK-qualified** build of
   the shared `appendfat_arena` CLI to create the physical arena.
   Stop if either directory already exists or any step fails.
   `mkdir -m 700 "$HOME/AppendFAT-source"`
   `appendfat_arena create "$HOME/AppendFAT-source/append.arena" 1048576`.
   All three backing paths must be absent beforehand; the CLI refuses to
   overwrite existing files. The macOS ICK build is not yet qualified.
3. Once the ICK Darwin core and link integration are qualified, open
   `macos/fskit/AppendFATFSKit.xcodeproj`, select scheme
   `AppendFATFSKit`, choose an appropriate signing team, build and launch
   the host app. Xcode must sign the extension with the
   `com.apple.developer.fskit.fsmodule` entitlement.
4. Enable AppendFATFSKitExtension at System Settings → General →
   Login Items & Extensions → File System Extensions.
5. Create a new, empty `~/AppendFAT-mounted` directory and run
   `/sbin/mount -F -t appendfat "$HOME/AppendFAT-source" "$HOME/AppendFAT-mounted"`.
   The `-F` switch is required for this FSKit mount route.
6. Inspect `ls -l "$HOME/AppendFAT-mounted"`. In the disposable mount
   only, try `printf test >> "$HOME/AppendFAT-mounted/append.log"`,
   `cat "$HOME/AppendFAT-mounted/append.log"`, then
   `umount "$HOME/AppendFAT-mounted"`. Reopen the same source to verify
   the committed prefix. Stop immediately if either path resolves outside
   the dedicated scratch directories.

Do not expose the owner's home directory as the FSKit source. Do not
attempt destructive power-cut tests on a production SSD.

## Tests

The Linux ICK job runs `tests/fskit-bridge.sh` against the storage code.
It injects faults at each sync, including a second fault after rename,
checks an incorrect cursor and a mismatch beyond byte 4096, and races
two processes presenting the same EOF. The library test also runs the
reopen checks after a writer exits at each sync.

On macOS, `tests/fskit-session.swift` runs the session with injected bridge
results and 16 competing callers. The SDK probe compiles the host and
extension for arm64 and x86_64 with the storage entry points disabled.

```sh
xcodebuild -project macos/fskit/AppendFATFSKit.xcodeproj \
  -scheme AppendFATFSKit -destination 'generic/platform=macOS' \
  ONLY_ACTIVE_ARCH=NO ARCHS="arm64 x86_64" CODE_SIGNING_ALLOWED=NO \
  OTHER_CFLAGS=-DAPPENDFAT_FSKIT_SDK_PROBE=1 build
```

The probe returns ENOTSUP from storage operations. The production path
still needs ICK-produced Darwin Mach-O objects for both architectures,
their link integration and independent qualification before merge.

## Required acceptance

- Flexible Pipes envelope → Kitchen/Ike → independent ai-ci receipts;
  draft GitHub code is not releasable by itself.
- ICK-qualified macOS arm64/x86_64 builds, ABI and code-signing evidence.
- Real FSKit signed-extension activation, mount, logical EOF, write/read,
  concurrency, full arena, stale offsets, source-path confinement.
- Safe restart and fault-injection results on new scratch files only.
- APFS commit/directory-sync behavior and explicit statement of COW limits.
- Extension entitlement, security scope, no symlink escapes or unexpected
  reads/writes outside the dedicated source.

Apple references: https://developer.apple.com/documentation/fskit/ and
https://developer.apple.com/documentation/fskit/building-a-passthrough-file-system
Shared arena history is recorded in [isomorphisms/sd-card-append-fat PR #26,
“Extract reusable userspace arena and compile its division with ICK”](https://github.com/isomorphisms/sd-card-append-fat/pull/26).
