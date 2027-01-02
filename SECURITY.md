# Security policy and security model

emuxfs is storage software.  Its primary security goal is **silent
corruption is worse than an explicit failure**: an operation must either
succeed with verified data or fail loudly.  This is a correctness/integrity
goal, not a confidentiality goal.

## Reporting a vulnerability

Do not report suspected security vulnerabilities in public issues, pull
requests, discussions, commit comments, or CI logs.  Use GitHub Private
Vulnerability Reporting, which is enabled for this repository:

<https://github.com/daviduhden/emuxfs/security/advisories/new>

The report and any discussion remain private between the reporter and the
maintainer until a security advisory is published.  Use the form's structured
fields to provide a summary, affected revision, environment, vulnerability
details, reproduction steps, and impact.  Please also include:

* the earliest affected commit or revision and any known fixed revision;
* the exact OpenBSD release, architecture, clang version, and non-default
  build options used;
* the expected and observed behavior, including which checksum or sandbox
  guarantee was violated;
* whether you intend to disclose the issue publicly and any credit
  preference.

Use disposable test arrays or a disposable OpenBSD VM for every proof of
concept.  Do not include live credentials, personal data, or production
filesystem contents.  Redact paths and logs that identify real systems.

There is no response-time guarantee, disclosure deadline, bounty, or
compensation program.  The maintainer will coordinate a fix and disclosure
with the reporter on a best-effort basis.

## Supported versions

The project does not currently publish tagged releases or maintain release
branches.  The `main` branch is the supported development line and receives
security fixes.  There is no promise of backports to older revisions.  When
versioned releases are introduced, this section must list the versions and
branches that receive security updates.

## Scope

In scope are the emuxfs source code, build files, OpenBSD pledge/unveil
sandbox policy, and repository automation scripts.  The threat model below
defines what emuxfs intends to defend against and what it explicitly does not
defend against.

Build inputs are the OpenBSD base system (`clang`, base `libfuse`, and `zlib`)
and two SHA-pinned GitHub Actions used only by workflows.  There are no
third-party package-manager dependencies or vendored runtime libraries; the
only in-repository compatibility header is `compat/stdckdint.h`.  Vulnerabilities
that exist solely in OpenBSD base-system components or outside tools should be
reported to their upstream projects.  A report about how emuxfs uses those
components is in scope here.

## Coordinated disclosure and security advisories

1. Submit the report privately through GitHub Private Vulnerability Reporting.
   If that feature is unavailable, open a minimal public issue asking for a
   private contact without describing the vulnerability.
2. The maintainer reviews the report, confirms the affected scope, and asks
   for any missing details through the private advisory discussion.
3. Prepare and validate the fix privately, for example in a draft GitHub
   Security Advisory and temporary private fork.  Run validation only in a
   disposable OpenBSD environment; do not place vulnerability details,
   exploit input, credentials, or sensitive logs in public issues, pull
   requests, commit messages, CI logs, or public documentation.
4. Before publication, record the affected and fixed revisions, the fixed
   version when one exists, and the impact and workarounds.  Request a CVE
   identifier through the GitHub Security Advisory workflow when it is
   appropriate and explicitly approved by the maintainer; do not request or
   publish a CVE automatically.
5. Publish the GitHub Security Advisory and the fix, update `CHANGES.md` with a
   security entry that points to the advisory, and coordinate the public
   details with the reporter.  Published advisories are listed at:

   <https://github.com/daviduhden/emuxfs/security/advisories>

Published advisories are the public record of affected and corrected versions.
Do not link embargoed advisory details from public issues or commits before
the advisory is published.  There is no fixed embargo period; publication
occurs when a fix is ready or as otherwise coordinated with the reporter.

## Dependencies and workflow security

Dependabot version updates are configured for GitHub Actions in
`.github/dependabot.yml`.  External actions are pinned to full commit SHAs with
a version comment, and workflows declare minimal `GITHUB_TOKEN` permissions.
The repository's dependency graph can see workflow action references, but C
build dependencies are supplied by the OpenBSD base system and are not
represented by a supported package manifest or lockfile.  Review OpenBSD
errata and base-system updates manually; do not add artificial manifests or
incomplete dependency submissions merely to populate GitHub's graph.

Dependabot alerts, Dependabot security updates, CodeQL default setup, Secret
Scanning, Push Protection, and Private Vulnerability Reporting are managed in
the repository's GitHub settings.  Do not add an advanced CodeQL workflow while
default setup remains enabled.

## Secrets and credentials

Never commit credentials, API tokens, private keys, session material, or
environment files containing secrets.  Local test configuration belongs in the
untracked `test.conf`; do not commit it.  Automation must not embed secrets in
workflow files or scripts: use GitHub Actions Secrets and protected
environments when a future workflow genuinely needs credentials.

If a credential is exposed, revoke and replace it through the issuing service
immediately.  Removing the commit is not sufficient, and history must not be
rewritten without maintainer coordination.  Secret Scanning alerts identify the
affected repository location; do not reproduce secret values in issues,
advisories, or logs.  Push Protection blocks recognized secrets before they
reach the repository.

## Threat model

In scope:

* Accidental corruption of a device (bit rot, interrupted writes, a device
  that went offline, external tools modifying a device by mistake).
* A device that is partially written, stale, or missing.
* A local user of the mounted filesystem manipulating names or paths to make
  the filesystem touch something it should not (`.muxfs`, `..`, symlinks).
* Bugs in the filesystem itself producing inconsistent on-disk state; these
  must be detectable and recoverable.

Out of scope:

* An attacker who can already write to the `.muxfs` databases or to a device
  with root privileges.  Such an attacker can forge checksums.
* Cryptographic authentication.  CRC32, MD5 and SHA-1 detect accidental
  corruption only; MD5 and SHA-1 are not collision resistant.
* Confidentiality.  emuxfs does not encrypt anything.
* Denial of service by a user who can fill a device.

### Threat classes

These are deliberately not conflated:

* **Accidental corruption** (bit rot, interrupted writes): detected by
  checksums and repaired when an agreeing source exists.
* **Hardware I/O failure**: reported as an I/O error and the device is marked
  degraded; it is not reported as checksum corruption until the data can
  actually be read.
* **A malicious backing-directory owner or local root** who can rewrite both
  data and the `.muxfs` databases: *not* defended against.  CRC32, MD5 and
  SHA-1 are integrity checks against accident, not authentication; such an
  attacker can forge them.  Likewise a device that is modified coherently (data
  and metadata together) is indistinguishable from a legitimate older or newer
  history; emuxfs refuses to choose in ambiguous repair situations rather than
  pretend to authenticate.  One thing that *is* defended against is
  redirection: the private directory and each private object are opened with
  `O_NOFOLLOW`, so replacing `.muxfs` (or a database) with a symlink causes a
  loud failure rather than a read or write to an attacker-chosen object.
* **An untrusted user of the mounted filesystem**: constrained by path
  sanitisation, `*at` operations relative to directory descriptors,
  `O_NOFOLLOW`, and the empty/`.`/`..`/`.muxfs` component checks.

## Privilege model

emuxfs runs as root.  It needs root to:

* `chown(2)` and `chmod(2)` nodes while formatting, restoring and applying
  `chown`/`chmod` operations;
* access the mirror directories regardless of their ownership.

FUSE callbacks do **not** run with root's effective identity.  The callbacks
switch the effective uid/gid to the requesting user (`emuxfs_eids_set`) around
each operation that touches the underlying filesystem, so the ordinary
permission checks of the mirror filesystem are enforced for that user.  The
daemon also drops root's supplementary groups before lowering its effective
uid (it keeps none of its own: its privileged work runs with euid 0), so a
callback cannot pass a group check that the requesting user's own credentials
would fail.  The requesting user's *supplementary* group list is not
reconstructed, so a group shared through a supplementary group may be
conservatively denied; this is deliberate (deny rather than over-grant) and
does not require reading `/etc/group` inside the sandbox.  This is otherwise
the same model as the original Multiplexed File System.

Before staging a rename through the daemon's private directory, the callback
checks parent traversal, write and search access, directory write access,
sticky ownership and replacement rules for the caller on each mirror.
The staging moves require daemon privileges. The interval between the checks
and those moves requires exclusive control of the backing directories.

FUSE callbacks are executed serially: the native libfuse event loop
(`fuse_loop(3)`) is used, not `fuse_loop_mt(3)`, so no two callbacks can race
while the process's effective credentials are lowered, and no callback can
observe another callback's identity.  `fuse_setup(3)` is invoked with a null
multithreaded flag, which selects the single-threaded loop.

No privilege separation (privsep) was added.  A split would require passing
open directory descriptors, paths and results between privileged and
unprivileged processes, which is a large increase in the attack surface and
the code that must be audited.  For a storage daemon, the single-process model
with a tight pledge/unveil policy was judged to be the smaller risk.  This may
be revisited; the format is frozen at version 1, so it would not require a
format change.

## pledge(2) policy

The promise strings live in `sandbox.h` and the calls in `sandbox.c`; nothing
else in the program calls `pledge(2)`.  The promises are derived from the
system calls actually reachable after the pledge point:

| command        | promises                                                    |
|----------------|-------------------------------------------------------------|
| `version`      | `stdio`                                                     |
| `format`       | `stdio rpath wpath cpath fattr chown`                       |
| `audit`/`heal` | `stdio rpath wpath cpath fattr chown unix`                  |
| `sync`         | `stdio rpath wpath cpath fattr chown unix`                  |
| `mount`        | `stdio rpath wpath cpath fattr chown id unix`               |

Rationale:

* `stdio` — descriptor I/O (`read`/`write`/`pread`/`pwrite`), `fsync`,
  `ftruncate`, `mmap`, `getdents`, `gettimeofday`, `getentropy`,
  `kqueue`/`kevent`, `sysconf`.
* `rpath` — `openat` for read, `fstatat`, `fstatfs`/`fstatvfs`,
  `faccessat`, `readlinkat`.
* `wpath` — `openat` for write.
* `cpath` — `mkdirat`, `unlinkat`, `renameat`, `symlinkat`.
* `fattr` — `fchmod`, `fchmodat`, `utimensat`.
* `chown` — `fchownat` with an arbitrary owner, used by `format`, restore and
  the `chown` operation.
* `id` — `seteuid`/`setegid`/`setgroups`, used by the FUSE callbacks.
* `unix` — `syslog(3)`, which uses an `AF_UNIX` socket.

`mount(2)` and `unmount(2)` are privileged and are not covered by any
promise.  The FUSE lifecycle therefore performs `fuse_setup()` (which mounts
the filesystem) **before** the process is pledged.  Teardown does not call
`unmount(2)`: `fuse_destroy()` invokes the destroy callback, which flushes
buffered data and persists the array, and the kernel detaches the filesystem
when the process closes the FUSE device on exit.  This avoids a pledge
violation during shutdown.  The high-level API uses the same descriptor
syscalls (`read`/`write`/`poll`/`sigaction`) as before, so the promise table
above is unchanged.

The promise set is deliberately a little broader than strictly necessary
(for example `wpath` is present for commands that mostly read) because the
cost of an over-tight promise in storage software is a killed process and
possible loss of a pending operation.  Each promise above is still tied to a
concrete operation.

## unveil(2) policy

Before any operation, each array directory is unveiled with `rwc`.  After the
last one, `unveil(NULL, NULL)` locks the policy.  The result:

* Only the specified devices are visible; no other path can be opened,
  created, renamed or removed.
* Nothing else is unveiled.  The FUSE device and the mount point are opened
  by `fuse_setup()` before the lock, so they do not need to remain visible.
* `mount` and `sync` canonicalise the array directories with `realpath(3)`
  before sandbox setup. Mount also resolves the mount point. Sync compares
  directory identities before opening the array and rechecks the pinned
  roots before recovery. `format`, `audit` and `heal` unveil paths as given.
  A topology in which the mount point
  and a mirror directory contain one another, or in which two mirror
  directories contain one another, is refused (see below): otherwise the
  serving process could traverse the mount it is serving and deadlock, and
  the mounted filesystem would become part of its own backing storage.

`mount` unveils the device directories after `fuse_setup()` has mounted the
filesystem, but before serving any request.  `format`, `audit`, `heal` and
`sync` unveil before they touch the devices.

`mount` refuses a self-referential topology: if the canonical mount point is
equal to, contains, or is contained in any canonical array directory, it
exits with an explicit diagnostic instead of mounting.  This is a
configuration error, not an untrusted-user attack; it is rejected because the
resulting deadlock or recursion would be silent and hard to diagnose.

## Path handling

* Every path from FUSE goes through `emuxfs_path_sanitize`, which strips
  leading slashes and rejects any path containing a `.`, `..`, empty or
  `.muxfs` component.  A path that reaches `.muxfs` is a bug or an attack,
  and is failed rather than resolved.
* Operations are relative to an already-open directory descriptor
  (`openat`/`fstatat`/`mkdirat`/`unlinkat`/`renameat`/`symlinkat`/
  `readlinkat`/`faccessat`), which removes most path-based TOCTOU windows.
* The private directory `.muxfs` is opened once with
  `O_RDONLY|O_DIRECTORY|O_NOFOLLOW`, and `muxfs.conf`, `state.db`, `meta.db`,
  `assign.db` and `lfile/` are then opened relative to that descriptor with
  `O_NOFOLLOW`.  A symlink planted at `.muxfs` itself (for example by an
  external tool or a mistakenly modified device) therefore cannot redirect a
  metadata read or write: the descriptor is pinned to the directory that was
  checked.  Long-lived descriptors use `O_CLOEXEC`.
* A user-visible open with `O_TRUNC` is turned into the normal truncate
  operation before the file is opened, so the truncation updates `meta.db` and
  the content checksum.  `opendir` does not accept write flags.
* Restoring a regular file refuses to follow a symlink (`O_NOFOLLOW`) and
  removes a pre-existing node of the wrong type first. An existing regular
  destination must match its pinned descriptor. New files use exclusive
  creation. Restore applies mode zero before truncating and copying, then
  installs the source owner and final mode in that order. This relies on
  exclusive access to the backing directories, including open descriptors.
  Reads and large-file
  checksum-tree opens also use `O_NOFOLLOW`.

## Logging

Diagnostics go to `syslog(3)` under the `user` facility, using
`openlog_r`/`vsyslog_r` with per-instance state.  Messages name the device
index and the operation, and distinguish detection from repair.  They may
include file paths, which can be sensitive; restrict the permissions of the
log file as described in emuxfs(1).  Logging is never used as a substitute for
propagating an error to the caller.

## Known gaps

* No cryptographic integrity: a malicious writer with device access can forge
  checksums.
* Automatic healing refuses to repair a node when two or more mounted devices
  (including the destination) hold internally valid but *different* copies of
  it: a checksum proves a copy matches its own metadata, not that it is the
  newest or the authoritative one, so emuxfs does not pick a "first valid"
  source.  `sync`, where the operator designates the source, is the explicit
  override; see RECOVERY.md.
  A single internally valid copy is still used even if it might be stale,
  because no metadata distinguishes "stale but coherent" from "current".
* No encryption, no quotas, no file locking (the FUSE `.lock` callback
  returns `EOPNOTSUPP`; whether `flock(2)` reaches it depends on libfuse) and
  no hard links.
* Timestamps are not checksummed, so timestamp corruption is not detected.

## Open fallback and remaining path-resolution boundary

Data writes and truncation use the effective caller identity. Before
an unprivileged data change the daemon removes set-ID bits through the
verified file descriptor and records the resulting mode in metadata.
An interrupted mode change counts as a mutation for recovery.
OpenBSD masks set-ID and sticky bits during pledged chmod calls. The
mount rejects attempts to install these bits. Regular file restore refuses
a source requiring them before changing the destination file.

`open` and `opendir` check access with the caller's effective credentials and
validate metadata and the inode assignment with shallow readback as root.
They try another mirror for missing entries or storage/structural errors;
permission denials stop immediately. A valid copy is required before queuing
repairs. Shallow validation avoids reading file content for write-only opens
and avoids hashing a large file twice; content is checked by the read path.

`O_NOFOLLOW` constrains the final path component. Paths relative to pinned
roots can still resolve intermediate symlinks; the textual sanitizer alone
does not prevent that. `unveil` bounds visibility to the array directories.
Direct concurrent modification of backing directories is unsupported; the
single-threaded FUSE loop does not serialize external tools. Tests inject
corruption only in disposable arrays.
A component-by-component resolver would need OpenBSD regression evidence and
careful integration with restore before claiming stronger confinement.
