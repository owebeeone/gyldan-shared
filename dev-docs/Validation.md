# Shared validation

18 November 2026. **Archived Shared E and its standalone provider matrix are
fully audited and passing.** Shared: 24 fresh XML reports / 1,104 tests.
Providers: 88 reports / 5,918 tests. Later workspace logging/dependency changes
are not qualified by these archives. No GitHub Actions were run or checked.

## Shared E GCI result

Captured source E passed all thirteen profiles: eleven normal Debug/Release
profiles and both WSL GCC/Clang ASan/UBSan profiles. The independent audit
accepted **24 fresh JUnit files, 1,104 tests, zero failures, errors or skips**:
46 tests in every configuration. Fresh XML names/counts/hashes, matching CTest
commands and controller outcomes were verified; cached reports were not
counted as new executions. On Pi only XFS performed primary compilation;
ext4/Btrfs executed actual complete CTest from verified identical artifacts.

| Profile | Compiler / target | Test filesystem | Debug | Release | ASan/UBSan |
| --- | --- | --- | ---: | ---: | ---: |
| `win11-x64-ntfs` | MSVC 19.44.35228.0 / x86-64 | NTFS | 46 | 46 | — |
| `win11-x64-refs` | MSVC 19.44.35228.0 / x86-64 | ReFS | 46 | 46 | — |
| `win10-x64-ntfs` | MSVC 19.33.31630.0 / x86-64 | NTFS | 46 | 46 | — |
| `win10-x64-refs` | MSVC 19.33.31630.0 / x86-64 | ReFS | 46 | 46 | — |
| `wsl-gcc` | GCC 14.3.0 / x86-64 | ext4 | 46 | 46 | — |
| `wsl-clang` | Clang 18.1.8 / x86-64 | ext4 | 46 | 46 | — |
| `macos-arm` | Apple Clang 21.0.0.21000099 / ARM64 | macOS native temporary folder | 46 | 46 | — |
| `macos-x86` | Apple Clang 21.0.0.21000099 / x86-64 through Rosetta | macOS native temporary folder | 46 | 46 | — |
| `rpi-xfs` | GCC 14.2.0 / ARM64 | XFS; primary build | 46 | 46 | — |
| `rpi` | GCC 14.2.0 / ARM64 | ext4; primary artifacts reused | 46 | 46 | — |
| `rpi-btrfs` | GCC 14.2.0 / ARM64 | Btrfs; primary artifacts reused | 46 | 46 | — |
| `wsl-gcc-shared-sanitize` | GCC 14.3.0 / x86-64 | ext4 | — | — | 46 |
| `wsl-clang-shared-sanitize` | Clang 18.1.8 / x86-64 | ext4 | — | — | 46 |

The non-Pi portion contributes 18 XML / 828 tests; Pi contributes 6 XML /
276 tests. Pi fixtures use the actual selected filesystem, with source rules
and both consumers executed in every phase. Consumer tests retain their normal
nested configure/build/test operations. Only `TMPDIR` and the expected-filesystem
variable differ; source, inherited compiler/runtime environment, compiler/flags,
test inventory, primary artifacts and installed-file provenance are verified
before/after. These are runtime filesystem qualifications, not independent
primary compilations on ext4/Btrfs. Exact E source derivation is recorded below.

The x86 Mac result executes through Rosetta on Apple Silicon, not separate
Intel hardware. Mac workers use a private process-only 4,096-descriptor Python
launcher; the SSH default is 256. Diagnostic sampling showed descriptors
released on reopen. No global OS limit or history/oracle check was changed.

The normal build includes isolated public headers. CTest covers source rules,
source and installed-package consumers, all 16 exported Core conformance cases
including the 1,000-step independent oracle, and the composed public native
factory/model/query/history suites. The same suite covers:

- Real native writer exclusion, independent unit writers, live/fixed views,
  process exits and POSIX fork inheritance where available.
- Journal-authoritative catch-up/rebuild, bounded saved-native-position proofs,
  fixed captures, ancestry preflight and parent-only recovery without unrelated
  child journals.
- Certified sealed-prefix restart, damaged/truncated target-only repair,
  preserved healthy members, interrupted retirement/activation and later writes.
- Definite staging I/O followed by same-session retries and journal-only replay;
  confirmed/unknown failure retention, released authority and fresh recovery.
- Ordinary-heap working-set binding through the same controller and Engine,
  background seal completion/retry, and a deterministic ready/replay/ready
  capture race using real mapped publications.
- Shared-only public error aliases, including compound Files observations and
  the Catalog replacement refusal, through both public consumers.

These are functional native and controlled-fault results. They do not establish
physical power-cut survival for every device/controller.

## Standalone provider GCI

Files, Catalog, Journal and Mapped passed Debug and Release on **all eleven
normal profiles**. The independent final audit accepted **88 fresh JUnit files,
5,918 tests, zero failures, errors or skips**. Each cell is actual Debug / Release
execution count; it does not imply independent primary compilation on each Pi
filesystem.

| Profile | Files | Catalog | Journal | Mapped |
| --- | ---: | ---: | ---: | ---: |
| `win11-x64-ntfs` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `win11-x64-refs` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `win10-x64-ntfs` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `win10-x64-refs` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `wsl-gcc` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `wsl-clang` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `macos-arm` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `macos-x86` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `rpi-xfs` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `rpi` (ext4 fixtures) | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |
| `rpi-btrfs` | 67 / 67 | 53 / 53 | 68 / 68 | 81 / 81 |

Each provider has 22 accepted XML files: Files 1,474 tests, Catalog 1,166,
Journal 1,496 and Mapped 1,782. The non-Pi portion has 64 XML / 4,304 tests;
the Pi portion has 24 XML / 1,614 tests. Providers ran sequentially with one
build/test job per profile. On Pi, primary Debug and Release builds ran once
on XFS; verified primary artifacts then ran **complete unfiltered CTest on real
ext4 and Btrfs fixtures**, with fresh XML for every configuration. Source rules
and both consumers execute in every phase; consumers perform their ordinary
nested configure/build/test checks. Ext4/Btrfs are explicit runtime filesystem
qualifications, not additional primary compilations.

The reuse proof checks the immutable source manifest, compiler executable and
flags, test inventory, primary binaries and generated inputs before/after,
installed-file provenance and fresh nested consumer execution. Pinned fetched
public files are matched by exact installed-relative path and actual Git blob,
not omitted by extension. Only fixture `TMPDIR` and expected filesystem differ
between Pi environments; actual mounts are verified. Debug retains assertions
with `-g1`, no-pipe compilation and compiler temporary files/build caches on
XFS. One compiler/test job runs at a time. The process-only descriptor setting
is recorded as soft 4096 / hard 524288; no global configuration changed.

Evidence: `~/.gci/runs/providers-non-pi-akd661_k/` and
`~/.gci/runs/providers-pi-reuse-20261117-233713-_m_b9jvb/`. The independent final
audit is `build/private.gci/audits/providers-BFDF-final-01/qualification.json`.
The Pi configuration SHA is
`708f2142d9a469ac6ebb3e3801ff2609178f82095fd0c5071563ece1e6f63e48`,
private toolchain SHA
`2cdcbd014362a63ddc4a1cf04d7d0a88f8c63e1cb69857cf2e52423bf7889958`,
and sent phase-worker SHA
`807b3c61e8db8ea2491c9e16a06e77ddd3c8775653dcca5faff1998bfe5819aa`.
Actual Files tests assert NTFS, ReFS, ext4, XFS and Btrfs expectations. The Mac
profiles do not assert a filesystem type; x86-64 Mac uses Rosetta. No current
standalone provider sanitizer result is claimed. These archives do **not**
qualify the later unrelated workspace logging/dependency changes.

## Source and evidence identity

The provider, Shared D and derived Shared E source capsules each contain
697 files from the same 18 workspace members:
Shared, Engine, Core, Base, Bigint, Query, Key Encoding, Store, Radix Map,
Object Table, B+ Tree, Grow List, Generations, Files, Catalog, Journal, Mapped
and Testing.

| Evidence | Capture / report | Full manifest SHA-256 |
| --- | --- | --- |
| Shared D | `20261117-202145-o1yxyiqe` | `5430156ec23af3e7425fe4255b316b1338cacc9c034cfd91e6bbb281153d04ce` |
| Shared E (fully audited) | `build/private.gci/capsules/E-7ffc53f1-20261117` | `7ffc53f1f9a3066492e9cdb301e34d27cdfeb4add3616b86b93668e57e291a86` |
| Standalone provider source | `20261117-192820-i3ens2ni` | `bfdf2b78bf05ebbffd1ba30e2c9b8b59fcc452be6136c0425558627db8f5366a` |

The provider and D full hashes differ in exactly four Shared paths: `storage.h`,
`tests/consumer/other.cpp`, `tests/engine_recovery_test.cpp` and
`tests/native_factory_test.cpp`. The changes add public error aliases and
portable test/consumer qualification. **All 615 entries across the other 17
members are byte-for-byte and mode-for-mode identical**, including every
standalone provider/dependency source, CMake file and test. Their canonical
manifest projection SHA-256 is
`5eb7fa127b45b33e48cbb4f8709adb0e70de0d1af4f68bf29bf3eac8e1fa3272`.
Shared E replaces only D's `tests/native_open_test.cpp`; all other 696 entries
retain D's bytes and modes. Its reviewed test SHA is
`ba50d0f248d82ed99b189221fd5112e2289c7153f21b1727e88bceb9a4793c9d`.
The same 615-entry non-Shared projection therefore also matches E.
This establishes provider-input equivalence; it does not make the complete
bundle hashes equal. These documentation updates follow capture and do not
modify any archived source.

Private evidence retained by the controller:

- `~/.gci/runs/20261117-202145-o1yxyiqe/junit-audit/`: audit summary and 18 actual
  XML files. Private configuration SHA-256:
  `66ebb7499e7a706591c66c8146fb99c75d72709d30f58143467a7a2a91e61cf9`.
- `~/.gci/shared-final-D-junit-summary.json`: 10 accepted profiles, 18
  configurations, 828 tests. This was the earlier non-Pi summary, before
  subsequent D Pi attempts; it is not final E acceptance.
- `~/.gci/runs/providers-non-pi-akd661_k/`: per-provider summaries,
  per-profile logs/results, 64 actual XML files, `qualification.json` and
  `provider-input-projection.json`.
- `~/.gci/runs/providers-pi-reuse-20261117-233713-_m_b9jvb/`: 24 actual Pi XML
  files, per-phase proofs, compiler/artifact/installed-origin hashes and logs.
- `build/private.gci/audits/providers-BFDF-final-01/qualification.json`: final
  independent provider audit, 88 XML / 5,918 tests.
- Final E runs: `~/.gci/runs/shared-E-non-pi-7ffc53f1-01` and
  `~/.gci/runs/gyldan-shared-E-pi-reuse-20261117-235743-g9qkm8fo`: actual logs,
  XML and source/compiler/environment/artifact/installed-origin proofs.
- Final Shared E independent audit: `build/private.gci/audits/shared-E-final-01/qualification.json`: complete,
  24 XML / 1,104 tests, zero failures/errors/skips.

The source archives, transport payloads, compiler metadata and XML hashes
remain with those reports. Private login/configuration contents are not stored
in the repository. No commit, push or tag change was made by these runs.

## Retained initial failures and final Pi qualification

Initial attempts are retained separately, not relabelled as passes. They found
an explicit Files sibling dependency-root requirement, MSVC 19.33's object
section limit on the large Journal test, moved-from `std::function` ownership
assumptions on libc++, and old MSVC Release `/WX` unreachable-code warnings in
always-throwing fixtures. The fixes supply the sibling root, use `/bigobj`,
release fixture-owned callbacks explicitly and keep injected exceptions behind
opaque callbacks. No oracle iterations, fault cases or warning policy were
removed. The Mac descriptor-limit adjustment is described above.

The first full attempt used `211d36d1a6c4825f6dd8544295730923c632222cb4ceebc69163a1b6769ab9ed`;
its provider reports are under `providers-non-pi-xybo00e7`. Earlier component
snapshot `83191d6b58dc6eae8e9b3ea443bd97dc0341f30e4ad4a4cef5d578eaad86a7be`
(`20261117-145742-kn_hhep9`) and the immutable `gyldan-alpha-0.0.0` tag predate
the later integration. Their Pi passes do not qualify D, and the tag is not
moved retroactively.

Overlapping heavy Pi compiler profiles were followed by host/SSH unavailability
and a power cycle. RAM/swap pressure is suspected; the cause is **unconfirmed**.
Btrfs device error counters were zero and a 3.83 GiB scrub completed without
errors. This neither identifies the reset cause nor qualifies database
power-loss recovery. The kernel reported an experimental 4 KiB-sector /
16 KiB-page Btrfs warning, which remains an environment caveat.

The first serial full-debug/`-pipe` retry was intentionally aborted before
tests when the single NativeOpen compiler drove swap use to about 1.64 of
2 GiB. The host recovered without another reboot. That attempt is incomplete
and supplies no passing Pi XML.

The lower-memory D attempt passed XFS Debug/Release. After cancelling the
redundant full-build queue, the verified primary build executed actual full
ext4 and Btrfs CTest. Ext4 passed; Btrfs Debug executed 46 cases and failed only
`shared.native_open` (45 passed). Btrfs Release did not run after that failure.
The failed run is retained under
`~/.gci/runs/gyldan-shared-pi-reuse-20261117-230924-yr802wne`; it is not a pass.

The assertion compared raw directory vectors even though Files leaves listing
order unspecified. The interrupted hook can perform sealed physical-control
recovery, which legitimately replaces the control at the same logical name.
E changes only that test: exact filename multiplicities are compared without
ordering, with added/removed diagnostics and stable logical RootIdentity;
original byte/refusal/rebuilt/payload checks remain. Reversed-enumeration and
changed-membership/identity regressions run in the same case. Physical/head/
lineage/action changes are recorded without imposing the other recovery
family's contract. An isolated D-plus-test MSVC Debug focused run passed 1/1
in 74.56s and recorded physical retiring-to-ready recovery. Final E then
passed the complete Btrfs Debug and Release suites with this exact membership
and logical-identity regression in place; no production fix or skipped case
was used to obtain that result.

Final E uses one profile/compiler/test job at a time on Pi with live
kernel/vmstat monitoring. Debug uses `-g1` with assertions retained, no-pipe
compilation and a pinned inherited private toolchain. Compiler intermediates
and caches use XFS, off the nearly-full SD filesystem; fixtures still use real
ext4/XFS/Btrfs. A fresh ordinary E XFS Debug/Release build/test precedes actual
full filesystem CTest reuse. Process-only FD limits, compiler/environment,
source and artifact identities are attested. The private Pi configuration SHA
is `708f2142d9a469ac6ebb3e3801ff2609178f82095fd0c5071563ece1e6f63e48`.
All E cells were accepted from their own actual tests and complete audit,
not from D results or compilation progress. The archived D non-Pi audit
(18 XML / 828 tests) and partial Pi results remain historical evidence only.

## Qualification scope and native limits

Functional matrix qualification is complete for archived Shared E and the
provider BFDF inputs with their verified identical 17-member projection. It
does not qualify later workspace logging/dependency changes or prove physical
device power-cut survival. Connectivity losses, interrupted compilers, failed
or missing XML and skipped tests remain failed/incomplete attempts. Controlled
process-exit/fault coverage is separate from device-level acceptance.

The archived inputs above predate Files' qualified local NTFS directory barrier.
Their precreated native fixtures qualify operations inside existing directories,
not SHR-19 fresh creation. New, separately scoped
[Windows fresh-creation evidence](../../gyldan-shared-py/dev-docs/WINDOWS_CREATION_VALIDATION.md)
covers the production path on local NTFS; ReFS and unqualified Windows routes
still propagate the named unsupported failure. The new evidence does not
retroactively extend the archived results or certify physical power-cut survival.

See [API](API.md), [requirements](REQUIREMENTS.md), and
[implementation decisions](IMPLEMENTATION_DECISIONS.md).

## Historical focused results

The following initial component/local results retain their original scope.
The complete E matrix and provider results above supersede their former
matrix-pending wording; no historical result is used to infer an E pass.


The following were compiled and run directly in the Shared CMake project with
Visual Studio 17 2022, MSVC 19.44.35228.0, Windows x86-64, Debug, C++23,
`/W4 /WX /permissive- /Zc:__cplusplus`:

| Test | Observed result | Evidence |
| --- | --- | --- |
| `shared.discovery` | Passed | Real Files MemoryFolder, Catalog and Journal: fresh scans on every selector, list diagnostics, exact root entrypoint, dependency-scoped journal validation, damaged child isolation, pinned observation lifetime, duplicate identity refusal and no mutation on refusal. |
| `shared.authority` | Passed | Real Files MemoryLock: nonwaiting same-unit exclusion, independent units, stable borrowed proof, ordered all-or-release, shared/exclusive database locks and downgrade, fork refusal and inherited cleanup. The same proof is consumed by actual GenerationStore and JournalWriter. |
| `shared.outcome` | Passed | Real native Journal framing over Files MemoryFolder: numbered and lifecycle commits, parent-journal child creation, explicit abort, live unfinished attempts, captured-end/suffix absence, torn suffix, wrong owner, invalid Core records, duplicate attempt commits, unsupported record encoding, native damage, read-I/O preservation, copied-folder locality, missing history and fork refusal. Lookup tests refuse all write/lock operations and check unchanged bytes/names. |
| `shared.native_replay` | Passed | Actual Journal/Core frames decoded to owning Engine changes one transaction at a time: native prior/end identities across an intervening abort, child creation in the parent journal, opaque mark encoding, owned generated fields, fixed EOF across rescans/growth, suffix boundary/preceding-UUID proof, copied-folder locality, unsupported encoding, wrong owner, malformed record/commit, per-document decode limits and original read-I/O errors. Public Engine validation rejects contradictory effect decisions; public apply rejects a changed native prior mark before prepare and can consume its owning plan after the source is gone. The receiver in this check is a protocol observer, not another model. No writer or file mutation is used by the stream. |
| `shared.engine_recovery` | Passed | Actual Disk NativeFactory, Journal and Engine: replay root lifecycle, ordinary bootstrap, user change and parent-owned child creation into an empty mapped candidate; adopt that root and catch up exactly one newer change; keep the caller's one proof held across publications; no model UUID draws or journal writes; healthy checkpoint uses zero record captures/barriers. Default adoption-only replay preserves the parent child registry and opens the parent with no unrelated child files/journal. Missing external ancestry refuses before any mapped model generation advances. A native post-visibility failure preserves the owner's publication; a child-initial return failure does not falsely publish/adopt its parent's attempt. |
| `shared.native_replay_plan` | Passed | Actual MemoryFolder Journal/Core source forests: root-only preflight ignores missing/damaged unrelated child journals; explicitly selected empty descendants require committed parent birth proof; full replay dependencies causally interleave child changes before parent merges; adoption-only resolved merge policy omits unnecessary child sources. Root/requested sources validate full tails; dependency-only sources stop at maximum required change/birth, ignoring later malformed logical records, unknown child closure and protected native truncation. Required-prefix corruption still refuses. Closure growth extends the same capture; post-capture growth is not admitted. Duplicate IDs, unavailable/cyclic dependencies and original read errors refuse. Native cut/prefix/end evidence is explicit; replay discards outcome indices and performs no repair, writes or locks. |

Discovery and Authority were run together with CTest, **2/2 passed**. Outcome
was run separately after its CMake registration, **1/1 passed**. Native Replay
compiled and passed its focused CTest run; after public Engine validation/apply
integration it passed together with SourceRules, **2/2**. Engine Recovery built
and its focused run with SourceRules passed **2/2** (about 20 seconds), including
the native publication-failure cases. The build directory was
`build/discovery-agent`; its generated files are private build
artifacts, not source or portable evidence for another toolchain.

After Engine's child replay policy became explicit, Native Replay Plan,
Engine Recovery and SourceRules passed together **3/3** (about 16 seconds).
The plan's dependency callback was tested against Engine's actual instance
policy, including parent-only resolved merge replay without a child journal.
The additional actual Disk parent-only recovery/open case then passed with
the full Engine Recovery executable (**1/1**, about 17 seconds).

The historical-prefix extension then passed its focused MSVC Native Replay
Plan run (**1/1**), including the public Journal historical-prefix API and
normal full-tail refusal for an explicitly selected damaged source.

Seeded Native Replay Plan and SourceRules passed together on MSVC Debug,
**2/2** (about 0.3 seconds). A Files wrapper rejects reads of every earlier
native Root transaction frame while allowing header and bounded saved-position
proofs; seeded scans and repeated scheduling succeed through that fence.
Tests also preserve fixed EOF, refuse incorrect checkpoint counters and native
preceding identities, classify torn suffixes without repair, reject damaged
required suffixes, distinguish deterministic genesis from an existing root
zero state, and use lazy checkpoint UnitDefinition authority for pre-cut child
births and child-zero states without unrelated child journals. A selected
child starts at its own seed while required parent ancestry remains a bounded
historical input. Dependency closure growth cannot adopt frames appended after
its capture. The same seeded/unseeded executable and SourceRules then passed
on local WSL GCC 14 Debug, **2/2** (about 0.3 seconds). These focused results do
not replace the final platform/filesystem GCI matrix.

After the normal checks were wired, `shared_headers_test` compiled every
standalone public header successfully under the same MSVC Debug toolchain,
including Outcome and the working-set policy header. The normal CTest
`SourceRules` check also passed (**1/1**). Installed consumers have not been
claimed from these focused runs.

The integrating agent separately reported the existing eight Shared component
tests passing MSVC Debug before Outcome was registered. Those cover Journal
adaptation/routing, recovery/replacement sequencing, session guards, native
indexed storage and unit creation as their sources are integrated. This is
reported integration evidence, not a claim that the full public factory suite
or all platform jobs passed.

The Journal owner also reported **48/48 Journal tests passed** with MSVC Debug,
including its Disk world and both installed consumers. That is dependency
evidence; it does not replace Shared's own composed recovery and crash tests.

## Reproducing checks

Use the normal Debug, Release and Linux sanitizer presets with the private GCI
configuration and the complete 18-repository collection. The [GCI collection
instructions](../../gyldan-gci/README.md#a-collection-of-repositories) describe
`--repo` and `--project`. Source/header checks, both consumers and full Core
conformance belong to the normal build; a filtered local run is not a substitute.
Coordinate physical hosts: parallel profiles on independent hosts are useful,
but the Pi filesystem profiles and provider projects run serially with one
compiler job. Record exact snapshot, compiler, configuration and fresh XML for
each run. No GitHub Actions are required or checked.
