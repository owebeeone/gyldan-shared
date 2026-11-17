# Shared validation

Evidence recorded on 17 November 2026 during initial implementation. Full
cross-platform GCI and complete public-provider qualification remain pending.
No GitHub Actions were run or checked for this work.

## Integrated native evidence

The public `Database` factory and `NativeOpen` controller now compose the
unchanged Engine with actual Disk Files, Catalog, Mapped and Journal
collaborators. These later local checks extend the initial component evidence
below; they are not a final all-platform pass.

| Check | Result and scope |
| --- | --- |
| Exported Core conformance | All 16 cases passed on MSVC Debug with actual native storage, including the 1,000-step independent-map oracle and fresh Engine owners on reopen. |
| Public Shared API | Passed native read-only model/query/history and journal outcome lookup; independently opened writer exclusion; busy-open published snapshots; live refresh with fixed snapshots; read-only physical aliases; renamed mapped members; missing unrelated child journal; copied-location isolation; original mapping-I/O propagation. |
| Ordinary-heap binding | Passed Engine storage and full private replacement replay on heap segments, exact retained seal extents/checksums, changed boot trust, failed-candidate isolation and retained old snapshots. Actual Catalog/Journal MemoryFolder crash-image replay preserves model version/value; injected journal-sync failure prevents any heap model publication. This uses no OS mapping and is not a claim that every public native controller path has an ordinary-heap equivalent. |
| Real native processes | MSVC Debug on Windows and GCC 14.3 Debug on WSL passed same-root writer exclusion, published read-only/busy opens, independent child commit while another process holds the root writer, and writer reacquisition after process exit. The WSL run also executed real POSIX fork: inherited read/rollback refuse, destroying inherited objects preserves the parent's lock, a fresh child session still observes WriterBusy, and the parent can roll back afterward. |
| Composed durable failure | MSVC Debug passed a real confirmed-Journal observer failure through the public Shared facade: precise phase/durability/cause, retained uncached root/child pending reads and fixed views, permanent old-session write/new-handle refusal, all native authority released with old handles alive, fresh recovery and later write without reviving the stale session. |
| Asynchronous sealing | MSVC Debug passed per-candidate completion gating across independent units, seal-job exclusion, retired-context discard, retained I/O retry and exact background diagnostics. Composed native rollover/restart qualification remains required. |
| Isolated headers and source rules | Passed on the integrated MSVC Debug tree. Required component test sources are registered explicitly so a missing source cannot silently remove its check. |

Native controller checks cover healthy read/write and read-only opens, busy
writer behavior, journal-only full reconstruction and native saved-boundary
replay. Additional selected-child, interrupted-activation, historical-prefix,
multi-process and fault cases are being integrated; their final results belong
to the completion evidence once run.

The first GCI component snapshot was `83191d6b58dc6eae8e9b3ea443bd97dc0341f30e4ad4a4cef5d578eaad86a7be`,
report `20261117-145742-kn_hhep9`. Debug and Release passed on `rpi`, `rpi-xfs`,
`rpi-btrfs`, `macos-arm`, `macos-x86`, `wsl-gcc` and `wsl-clang`. Windows found
a nested consumer path-length failure and an optimized always-throwing test
warning; both were fixed afterward. This snapshot predates the later public
provider and recovery work and is not their qualification. The final matrix
must cover all eleven canonical platform/filesystem profiles, installed
consumers and the Linux sanitizer checks from one coherent source snapshot.

## Focused results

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

## Reproducing focused checks

From the workspace root, with CMake on PATH and a matching installed compiler:

```powershell
cmake -S gyldan-shared -B gyldan-shared/build/local -G "Visual Studio 17 2022" -A x64 -DGYLDAN_SHARED_INSTALL=OFF
cmake --build gyldan-shared/build/local --config Debug --target shared_discovery_test shared_authority_test shared_outcome_test shared_native_replay_test shared_native_replay_plan_test shared_engine_recovery_test --parallel
ctest --test-dir gyldan-shared/build/local -C Debug -R 'shared\.(discovery|authority|outcome|native_replay|native_replay_plan|engine_recovery)$' --output-on-failure
```

The repository's normal Debug, Release and sanitizer presets are the intended
entrypoints for the complete suite. Standalone header checks, source rules and
build-tree/installed consumers belong to the normal build. Focused checks
must not be reported as substitutes for those checks or for GCI.

## Remaining completion evidence

The final matrix must rerun the ordinary Engine/Core model suites through the
native binding and the composed public factory checks, including
create/open/reopen, rollback, retained snapshots, ancestry/history,
schema/reference validation, merges, journal equivalence and read-only
behavior. The baseline follows current Core:
ordinary recorded root bootstrap change 1, first caller change 2, no child
rebootstrap, no additional baseline-version marker.

The focused Engine Recovery suite uses real Journal and Mapped collaborators
with the unchanged Engine receiver. Complete controller/rebuild qualification
must retain evidence for native saved-boundary validation,
fixed input capture and durability-before-apply, dependency refusal before
mutation, represented-own-attempt verification, correct published-prefix
retention and publication-return failure handling. Replacement needs durable
predecessor/activation evidence and sticky unavailable candidates at all
restart points. Read-only alias selection and complete required-unit capture
remain explicit integration cases in the final matrix.

SHR-47 and SHR-48 additionally require sealed-prefix restart without rewriting
valid sealed segments and exact isolated repair of a damaged sealed segment.
Generations checkpoint and Mapped two-origin certificate/overlay/repair APIs
are being implemented for these cases. Full-journal replacement is a useful
baseline but does not satisfy either requirement.

Session tests currently prove the health guard transitions. Composed fault
tests must additionally prove that commit I/O or an unknown outcome retains
safe published-plus-pending logical reads after abandoned allocations can be
reused, releases writable capabilities, permits a fresh session to recover,
and never revives the old stale session. Unrelated read I/O must preserve
normal error reporting without staling the session. Unrelated unit replacement
must not invalidate otherwise usable required-unit captures.

Native multi-process tests must prove independent unit writers, same-unit
exclusion, shared/exclusive open locks, downgrade gaps, real fork inheritance
where supported, and retained mapping lifetimes. Native restart/crash-cut tests
must exercise journal append and both durability barriers, alternating Mapped
publication heads, candidate activation and exact seal-job replay. In-memory
fault controls and precreated folders do not establish disk crash durability.

Run the normal suite, header/source checks, installed consumer checks, Debug
and Release, and Linux sanitizer jobs using GCI in parallel on every configured
development platform. The local `~/.gci/config.yml` supplies actual hosts and
compiler versions. Record platform/compiler/configuration and result for each
job when it has run. At this snapshot no such full Shared GCI matrix result is
claimed.

Files currently documents unsupported durable recursive native directory
creation on Windows. Shared must propagate that named failure. Native tests
that create their directory with test scaffolding validate the operations
inside it, not the complete SHR-19 directory-creation guarantee.

See [API](API.md), [requirements](REQUIREMENTS.md), and
[implementation decisions](IMPLEMENTATION_DECISIONS.md).
