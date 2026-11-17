# Shared implementation decisions and integration contract

18 November 2026. This records the authorized Shared implementation and its
coordination with the Engine/Memory and Mapped owners. The archived E functional
matrix is fully audited; this does not claim physical power-cut acceptance for
every device or qualification of later workspace logging changes.

## Ownership and model reuse

Shared owns discovery, per-unit native capabilities, journal adaptation,
catch-up, rebuild/replacement orchestration, session health and the public
file-backed factory. Engine owns the model and the common Core provider.
Mapped owns segment/root bytes and their publication/activation codecs.
Shared does not implement a second object model or inspect private frames,
segment headers, allocation metadata or root fields.

The Engine/Memory owner is coordinating native journal coordinates and the
existing-unit/recovery provider seams. The Mapped owner is coordinating the
alternating-head and durable incarnation/activation interfaces, including
necessary Generations hooks. Shared consumes their public typed contracts.

## Core initialization and replay

The later human decision in the Core thread selected ordinary recorded
bootstrap as root change 1, after the unnumbered root-creation lifecycle event.
The first changing caller transaction commits as change 2. The ready root is
not exposed until the complete bootstrap succeeds. Child units inherit the
baseline and do not bootstrap again. Replay/rebuild uses its recorded ordinary
creation and write operations under the fixed identities.

This later decision supersedes this conversation's earlier direct,
unjournalled-baseline rule. It was verified against the Core thread's explicit
human approval and the updated CORE-77. No additional baseline-version marker,
fingerprint or migration scheme is introduced. A missing required UUID fails
ordinary validation. Migration-aware merges remain deferred. Ordinary merges
validate the complete planned result against the destination schema and fail
atomically when incompatible.

The other accepted Engine behavior, including creation order, captured ancestry,
instance-history traversal and transitive reference-target checks, is recorded
in [the Engine decision ledger](../../gyldan-engine/dev-docs/ENGINE_MEMORY_DECISIONS.md).

## Writer and journal authority

Each independently written unit has one writer lease. Shared acquires it
nonwaiting and supplies that already-held proof to both Journal and
Generations. The named-lock Generations constructor must not accidentally
hold native writer authority for the entire open session. Writable opens
separately retain the shared database-open lease; rebuild requires exclusive
database-open authority. Multi-unit leases are acquired in stable identity
order and released completely if any acquisition fails.

Journal preparation and recovery precede capture of the prior durable
position. A native recovery anchor preserves Journal's opaque position, the
preceding transaction identity where present, and the published state's own
attempt identity. These coordinates publish with the model roots. An ordinal
conversion or independently updated side file is not a substitute.

Journal owns bounded validation of a saved position and its preceding commit
identity, and supplies the initial position. Shared's recovery source uses
those public operations; it does not scan a whole healthy prefix merely to
recover a saved boundary. Record batches complete resource/encoding admission
before their first append. A provider failure during streaming stops the
attempt and cannot leave it eligible to commit.

The native factory now supplies contextual `make(UnitDefinition)`,
`lookup_root`, `open`, a root UUID independent of the database UUID, and explicit
session admission/retirement hooks. Engine loads committed child identities
lazily; merely opening a parent must not load a child's files or journal.
Creating a child while its parent has an open transaction is refused before
identity draws or provider effects, following the later accepted Core policy.

A normal writer takes one unit lease, runs catch-up under that proof, then
begins its own private writer. Recovery borrows the same proof across internal
publications. A separate, unexposed Engine owner avoids re-entering the calling
Engine's metadata mutex. When a commit failure stales the session, retirement
releases the shared database-open lease only after private unit writers have
been released. Known-uncommitted staging I/O follows the per-unit recovery rule
below and does not retire the whole session. Retained read ownership does not
retain writer authority.

## Publication and replacement

The agreed transaction-head layout reserves the first two 4 KiB blocks for
alternating validated heads. Catalog's stable identification bytes remain
immutable in the first block; the initial descriptor must lie beyond both
blocks. Sequence/address/integrity validation is required; alignment alone is
not a guarantee of atomic disk writes. Mapped owns this format and the
Generations adapter. The previous single-word root format does not satisfy
this decision.

Replacement selection requires durable evidence linking a prepared candidate
to its predecessor and identifying the complete active incarnation. A random
UUID, newer filename, readiness bit or replaced bit alone cannot select the
authoritative working set. Mapped supplies the typed root snapshot and
preparation/sync/replacement/activation operations; Shared selects and drives
the state machine. Candidate replay remains unavailable to current readers.

Complete fallible preparation precedes final visibility. Journal durability,
model visibility and background seal completion are distinct facts. A failure
after journal durability or model visibility must preserve the known committed
outcome; it must not become an ordinary rollback or permit allocation reuse.
The Generations publish-return path needs this boundary even when obtaining
the return snapshot itself can fail.

## Recovery and retained reads

Capture a fixed committed input boundary and make the input durable before
applying any recovered change. Verify the prior boundary and represented own
attempt before mutation. Catch-up skips only that verified represented
transaction. Required ancestor versions must exist. Replay uses recorded
identities, bases and decisions, draws no replacement model UUIDs and creates
no new model/logical records. Journal-owned preparation may append the native
abort frames described below.

Logical input and required ancestry are preflighted before any tail repair that
could modify a journal. The source plan keeps one pending owning transaction
per input and typed coordinate frontiers, rather than retaining the complete
journal. Parent-owned child records establish adoption and birth metadata; they
do not, on their own, require opening an unrelated child's journal. Requested
child history and recorded merge/source-version dependencies do require their
journal proofs (SHR-83). The adoption-only Engine replay policy may avoid loading
a source model while applying authoritative resolved effects; it does not
remove Shared's provenance/dependency validation.

Rebuild validates input before replacement; marks affected current state
unavailable; constructs and validates a private candidate; persists it; marks
the old incarnation replaced; and activates only the final complete state.
Captured immutable and stale views keep their original backing ownership.
Unrelated read I/O is not a commit failure. Commit I/O or unknown outcome
stales the entire session, retaining base-plus-pending logical reads while
releasing writing capabilities once cleanup permits.

The later human clarification distinguishes known-uncommitted staging I/O
from commit I/O. Engine restores instance visibility to the pinned pretransaction
base, removes newly staged instances from that view, and preserves the staging
failure for `endtransaction`. Shared preserves the exact journal phase and
durability evidence rather than treating this as an uncertain commit. The
later explicit Core decision requires the next transaction to work in the same
open session. Only that unit's failed transaction is marked; other units remain
usable. After the sticky end acknowledgement, the next begin replaces the
stopped Journal writer and repairs only its proven uncommitted tail under the
existing unit authority, before a fresh attempt UUID is drawn. Staging failure
does not globally stale or retire the session. Confirmed/unknown commit failures
keep their separate retention and stale-session contract.

Logical sealing follows the published allocation frontier. Exact durable seal
jobs retain their original generation and used-end coordinates; recovery must
not manufacture extents from capacity or a later allocation mark. Files remain
at configured physical capacity; truncation and automatic larger segments are
deferred.

Ordinary commits retain their actual writer-space contexts through
pre-admitted, per-candidate background tickets. Finishing one publication does
not release another unit's still-staged work. Completion notification occurs
after native writer cleanup on both success and failure; it performs no seal
I/O, allocation or durability barrier on the publisher. A separate executor
takes seal-job authority, checks current incarnation/readiness/trust and drains
the provider's exact queued requests. Replacement takes that same authority
before changing the old set. A failed/quarantined unpublished candidate is
discarded; retryable seal or filesystem-protection errors remain background
diagnostics, distinct from commit errors and stale-session transitions.

`Storage::sealing_failures()` exposes the latest observed background failure
per affected unit, preserving the original cause and whether body/seal work or
the additional filesystem guard failed. It does not change transaction outcome
evidence. Worker teardown checks process identity before mutexes or joins;
forked children cannot join inherited threads or release the parent's authority.

## Certified sealed-prefix restart and repair

SHR-47 and SHR-48 remain first-build requirements. The original extent/generation/
checksum seal interface was insufficient by itself. The implemented path uses
trusted snapshot checkpoints and frozen-prefix replay/adoption; complete replay
alone is not a substitute for either requirement.

The coordinated provider interfaces now carry explicit durable pre-boundary
checkpoints, private writable replay overlays preserving logical segment/offset
identities, retained sealed-byte/extent verification, and target-only physical
repair. Mapped's [sealed replay contract](../../gyldan-mapped/dev-docs/SEALED_REPLAY.md)
records their codecs and ordered installation. Shared never infers checkpoints
from capacity, reads private headers or constructs into original frozen bodies.

Certified restart preserves the logical root, set and incarnation. It installs
verified suffix files while the old current gate is unavailable, then replaces
the physical control file last. The return provider pins that actual staged
control before naming, so later writes and independent opens share the same
physical publication. Full logical rebuild keeps its separate successor protocol.

Engine persists each adopted child's exact definition and birth view in its
parent metadata. Checkpoint replay obtains a pre-cut child's authority lazily
from that metadata instead of rescanning old parent frames or opening unrelated
child files. Existing metadata remains readable; old child entries without a
saved definition do not acquire an invented proof. See
[child adoption metadata](../../gyldan-engine/dev-docs/CHILD_ADOPTION_METADATA.md).

Known staging-failure recovery also finalizes abandoned native record assemblies
before drawing the next Core attempt UUID. Otherwise an orphan's earlier resume
position can leak into a later committed native boundary. Journal appends native
abort frames only for recovered unfinished assemblies, preserving acknowledged
commits and intervening writers; it creates no model change or extra normal
commit barrier. The following two commits must remain fully replayable.

## Public failure vocabulary

Shared reexports the provider error classes without changing their behavior.
The public namespace includes Core reasons, Journal phase/durability/results,
and Files' compound creation, temporary-file, replacement and cleanup errors
with their complete observation/physical-identity payload types. Catalog's
replacement refusal and lookup reason have domain-prefixed Shared names.
The public source and installed consumers exercise these aliases. A compound
failure must not be flattened into `IoError` and lose cleanup or namespace
evidence. See [API](API.md#public-failure-names).

## Validation and current native limits

Run Shared's ordinary Core/model suites, public provider integration, independent
memory-folder recovery/crash cases, native multi-process cases, source/header
checks and installed consumers through GCI on all configured development
platforms. Do not run or check GitHub Actions.

Files now supplies a strict directory barrier on qualified local Windows NTFS.
ReFS and unqualified Windows routes retain the named unsupported failure.
Shared preserves these capabilities without OS-specific model behavior. A
test using a precreated folder does not claim SHR-19's complete native creation
guarantee; the new public fresh-creation test starts with missing ancestors.
See [Windows creation evidence](../../gyldan-shared-py/dev-docs/WINDOWS_CREATION_VALIDATION.md)
and the [Files rationale](../../gyldan-files/dev-docs/WINDOWS_DIRECTORY_DURABILITY.md).

The Mac SSH environment starts with an open-file soft limit of 256. The long
native history test can exceed it: Engine retains published storage views in
the current session, each with its mapped root/segment context. Diagnostic
sampling shows those descriptors being released on reopen, rather than old
sessions accumulating. GCI's private Python launcher uses a process-only soft
limit of 4096, inherited by its build and test children; no system-wide limit
changes. Applications must likewise budget descriptors for loaded segments and
retained views. Sharing more read backing between publications is a future
resource optimization, not a reason to weaken history or the 1,000-step test.

The final archived Shared E source passed eleven normal profiles in Debug
and Release and both WSL sanitizer profiles: **24 audited fresh JUnit reports,
1,104 tests, zero failures/errors/skips**. Standalone providers passed **88
reports / 5,918 tests**. E manifest is
`7ffc53f1f9a3066492e9cdb301e34d27cdfeb4add3616b86b93668e57e291a86`;
it derives from D by replacing only `tests/native_open_test.cpp`, SHA
`ba50d0f248d82ed99b189221fd5112e2289c7153f21b1727e88bceb9a4793c9d`.
The 615 entries in all 17 non-Shared members remain byte/mode-identical to
the provider BFDF capsule. Later workspace logging/dependency changes are
**not qualified by these results**. Full hashes and audit paths are in
[validation](Validation.md).

The initial attempts exposed portable fault-fixture assumptions, an explicit
Files sibling dependency-root requirement and old MSVC's test-object section
limit. Opaque callbacks, `/bigobj` and the sibling-root default preserve the
checks. D's Btrfs Debug run executed 46 cases and failed only the native-open
test's comparison of unsorted directory vectors; Release did not run afterward.
Files leaves enumeration order unspecified, and interrupted physical recovery
can replace a control at the same logical filename. E compares exact filename
multiplicities independent of order, retains full logical RootIdentity and the
original byte/refusal/rebuilt/payload checks, and tests reversed enumeration
plus changed membership/identity. Physical/head/lineage transitions are
diagnostic and follow the actual recovery family. No production behavior,
oracle iterations or fault cases were removed to obtain the passing E matrix.

The earlier overlapping Pi compiler runs were followed by SSH unavailability
and a power cycle; memory/swap pressure is suspected, but the cause is
unconfirmed. Btrfs device error counters were zero and a 3.83 GiB scrub reported
no errors. Neither observation establishes the reset's cause or database
power-loss durability. The kernel's experimental 4 KiB-sector/16 KiB-page
Btrfs warning remains an environment caveat. A serial full-debug/`-pipe`
attempt was intentionally aborted before tests at about 1.64 of 2 GiB swap;
the host recovered without another reboot. Preserve incomplete/failed attempts
as such, rather than relabelling them as successful qualifications.

Final Pi qualification compiled primary Debug/Release artifacts once on XFS,
then executed the complete unfiltered suite on actual ext4 and Btrfs fixtures
with fresh XML and normal source/consumer checks. Reuse validates source,
compiler/flags, primary artifacts, installed-file origins and inherited
environment before/after; only runtime fixture selection changes. Ext4/Btrfs
are runtime qualifications, not independent primary builds. One profile/job,
`-g1` Debug with assertions, no-pipe compilation and XFS compiler intermediates
avoid the earlier memory pressure. Actual process-only descriptor limits were
soft 4096 / hard 524288 on Pi, with no global setting change; Mac workers also
use a private 4096 launcher. No GitHub Actions were run or checked.

See [requirements](REQUIREMENTS.md), [design](DESIGN.md),
[Core bootstrap contract](../../gyldan-core/dev-docs/REQUIREMENTS.md),
[Journal API](../../gyldan-journal/dev-docs/API.md), and
[Mapped API](../../gyldan-mapped/dev-docs/API.md).
