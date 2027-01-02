# The Enhanced Multiplexed File System (emuxfs)

emuxfs is a mirroring, checksumming and self-healing filesystem layer for
OpenBSD.  It mirrors a filesystem tree across a series of directories and uses
checksum databases to validate and restore files automatically.

> The on-disk format is frozen at version 1. The validation workflow targets
> OpenBSD 8.0 on amd64 and arm64; see the checks and evidence criteria below.
> A mirror is not a backup: keep an independent copy of irreplaceable data.
> See [`RECOVERY.md`](RECOVERY.md) for operational guidance.

## Identity and provenance

* Project name: **The Enhanced Multiplexed File System**, short name
  **emuxfs**.
* Author: **David Uhden Collado** <daviduhden@gmail.com>.
* The executable is `emuxfs`; the manual page is `emuxfs(1)`; the on-disk
  directory is `.muxfs`; internal symbols use the `emuxfs_` prefix.

emuxfs began as a fork of the original Multiplexed File System written by
Stephen D. Adams <stephen@sdadams.org>, whose copyright notices are retained
in every file.  See [`NOTICE.md`](NOTICE.md) for provenance and the list of
files that come from the original project.

## Stability levels

Stability is described in terms of evidence rather than aspiration:

* **Experimental**: builds, but no automated evidence of correct behaviour.
* **Tested**: builds cleanly and passes the unit, integration and FUSE suites
  in CI on a real OpenBSD amd64 VM, with no known correctness
  defects.
* **Hardened**: additionally, the sandboxed FUSE suites (the daemon runs
  under `pledge(2)`/`unveil(2)`), the parallel-load stress test, the
  fault-injection suite (recovery from an interrupted create, update, delete,
  heal and sync), repeated mount/unmount cycles and a bounded parser fuzz run
  pass, and the on-disk format is frozen.

The core evidence is one command, `make stability`: strict-warning build,
headless unit tests, the FUSE integration suite, the parallel-load stress test,
the fault-injection suite and a bounded parser fuzz run (libFuzzer where
available, otherwise the standalone mutation driver).
`.github/workflows/ci.yml` runs that sequence, plus installation, manual-page
linting, linkage checks, a fallback-allocator rebuild and a final clean
rebuild, on OpenBSD 8.0 amd64. Select `arm64` when dispatching CI to run the
same checks on arm64 as well. A stability claim is never made from static
analysis alone.

The workflow configuration defines intended validation, rather than proving a
particular revision passed. Assess stability using a completed CI run for the
revision and architecture being deployed, including runtime FUSE results.
Skipped checks do not establish a stability level. Crash injection verifies
process interruption; it does not establish power-loss safety.

## Installation

```sh
make
make install
```

Build requirements: OpenBSD, `clang`, C23 and zlib.  The FUSE
implementation is the one shipped in the OpenBSD base system (FUSE 2.6
high-level API); there is no external FUSE dependency.  `make` builds one
translation unit per `.c` file; `make check` rebuilds with the project's strict
Clang warning set; `make faultbuild` builds the fault-injection variant from the
same modules.

The persistent `.muxfs` directory and `muxfs.conf` keep their historical
names so that arrays created by the original muxfs remain usable; only the
program-facing names are `emuxfs`.

## Usage

```sh
emuxfs format [-a checksum_algorithm] directory ...
emuxfs mount [-f] mount_point directory ...
emuxfs audit directory ...
emuxfs heal directory ...
emuxfs sync destination source ...
emuxfs version
```

Refer to the [emuxfs(1)](emuxfs.1) manual page for details.

## Documentation

| file | contents |
|------|----------|
| [`README.md`](README.md) | this file |
| [`ARCHITECTURE.md`](ARCHITECTURE.md) | internal structure and layering |
| [`ON_DISK_FORMAT.md`](ON_DISK_FORMAT.md) | the persistent format of the `.muxfs` directory |
| [`RECOVERY.md`](RECOVERY.md) | expected state after failures and how to recover |
| [`SECURITY.md`](SECURITY.md) | vulnerability reporting, coordinated disclosure, threat model, sandbox policy |
| [`TESTING.md`](TESTING.md) | unit, integration, crash and fuzz tests |
| [`COMPATIBILITY.md`](COMPATIBILITY.md) | OpenBSD 8.0, FUSE and format compatibility |
| [`NOTICE.md`](NOTICE.md) | provenance and licensing |
| [`CHANGES.md`](CHANGES.md) | change log |
| [`AGENTS.md`](AGENTS.md) | instructions for coding agents |
| [`.agents/skills/`](.agents/skills/) | task-specific agent skills |

## Contributing

Bug reports, usability reports and patches are welcome; please use the project
repository.  Report suspected security vulnerabilities privately through
[GitHub Private Vulnerability Reporting](https://github.com/daviduhden/emuxfs/security/advisories/new),
not in public issues.  See [`SECURITY.md`](SECURITY.md) and
[`CONTRIBUTING.md`](CONTRIBUTING.md) for the disclosure process and secret
handling rules.

If you want to read the code then start with [`GLOSSARY.md`](GLOSSARY.md), then
[`emuxfs.h`](emuxfs.h), then [`ARCHITECTURE.md`](ARCHITECTURE.md).  Coding
agents must read [`AGENTS.md`](AGENTS.md) first and load the skill that
matches the change.

## Authors

* The Enhanced Multiplexed File System (emuxfs):
  David Uhden Collado <daviduhden@gmail.com>
* Original Multiplexed File System:
  Stephen D. Adams <stephen@sdadams.org>
