# Shared API

Implementation snapshot: 18 November 2026. Shared is a C++23 CMake interface
library with target `gyldan::shared`; its headers live under `gyldan/shared/`.
The public database factory, native working-set controller, journal adapters
and Engine recovery receiver are implemented, including certified sealed-prefix
restart and exact single-segment repair through the public provider APIs.
The archived E functional matrix is fully audited: 13 profiles, 24 fresh
JUnit reports, 1,104 tests, zero failures/errors/skips. E is D plus only the
reviewed native-open test correction (`ba50d0f2…`); later workspace logging
changes are not qualified by this matrix. See [validation](Validation.md) for
exact source hashes, provider equivalence and native capability limits.

## Public database entrypoints

Include `gyldan/shared/shared.h` and call `create(path, stem, options)`,
`open(path, selector, access, options)` or `list(path)`. `open` also accepts
directory-only and DatabaseId overloads. The native convenience overloads
construct all Files, Catalog, Mapped, Journal and system-source collaborators.
`Database<Traits>` exposes corresponding calls with explicit folders and
`Sources<Traits>` for controlled provider and source injection.

`create` makes the journal durable before the working files. `open` inventories
the directory on every call and validates the selected unit. Writable opens
retain database-open authority. Read-only opens hold byte 1 of
`.gyldan-<database-id>-open.lock` shared for the session. The result is an
`OpenedDatabase` with
the owning Core facade, database identity and `Opened` disposition. The
factory keeps database-open authority alive through extracted Core values
as well as through the Shared wrapper.

The exported Core conformance suite and public model/query/history tests run
over this native assembly. The archived E suite passed eleven normal
Debug/Release profiles, including actual Pi ext4/XFS/Btrfs tests, and two WSL
sanitizer profiles. Pi primary compilation occurred on XFS; verified artifacts
ran complete CTest on each fixture filesystem. Functional qualification and
device-level power-loss acceptance remain distinct; see the validation report.

## Vocabulary and location

`sources.h` reexports Files' system/fixed boot and process sources and supplies
`SharedUuidSource<Source>`. Copies share one serialized UUID source, so model,
journal and file creation do not accidentally restart independent scripted
sequences. `traits.h` defines the `UnitSpace` and `DatabaseTraits` concepts and
the native `DiskTraits` assembly using public Files Mapping/Reservation and
Mapped SegmentFiles collaborators.

`types.h` exposes Catalog's `DatabaseId`, `DatabaseStem`, `DatabaseInfo`,
`UnitId`, `FileId` and `WorkingSetId`, Journal's opaque `JournalPosition`,
Core's `TransactionOutcome`, `TransactionStatus` and `ChangeNumber`, Files'
`FolderPath`, `FileName` and I/O details, and Base's byte quantities. These are aliases, not replacement
wire formats or alternate identity domains.

`Access` distinguishes `read_write` and `read_only`. `Options::segment_size`
is an optional `ByteCount`; `segment_size(options)` in `location.h` validates
it against the public Generations segment-size contract before file creation.
`Options::tree_layout` supplies the sizes for creation. Each width is an
integer of at least 2, subject to the format's arithmetic limits and the
chosen segment's usable capacity. For read-write open,
`Options::default_tree_layout` optionally supplies a common layout for newly
rebuilt working copies. `Options::replay_tree_layouts` maps individual `UnitId`
values to overrides. Full journal replay selects the override, the common
layout, the readable predecessor's layout, or the built-in B+ size 14 and
radix size 32, in that order. Existing working copies and prepared copies
being activated keep the layout recorded in their version 4 root. Journal
headers remain version 1.0.

`Options::replay_decode_limits` controls the Core decode budget per record or
commit during open, recovery and outcome lookup. The defaults are 500,000 CBOR
tree items, 16 MiB per document, 8 MiB per string and 32 nesting levels.
Encoding 5 decision rows decode directly outside the general tree. The
array itself counts once. Older alpha readers including RC2 still count
every row and can refuse wider commits under their original defaults.
Update readers before writing wider transactions. New Shared
journal writes must meet these defaults before records are staged or a commit
becomes durable. A write that exceeds them raises
`core::ValueError(core::ValueFault::value_too_large)`. A larger read budget can
recover older alpha journals that exceed the default size or item budget. Use
the same read settings for each subsequent journal rebuild. The override does
not change the journal encoding or the native frame limit.

`Options::journal_pending_limits` configures the Journal transaction and
record-byte budgets used by the opened session's writers, journal replay,
recovery, and transaction outcome lookup. The default `journal::PendingLimits`
allows 1,000,000 pending transactions and 2 GiB of charged records per journal.
The record charge adds 64 bytes to each encoded record's size. A breached
budget raises `journal::JournalLimit` with the applicable resource as its fault.

`Opened` and `UnitOpened` describe how an opened unit was obtained.

A read-write open automatically rebuilds a working copy with incompatible
root or numbered-segment headers when its journal is supported. Recovery
runs when the affected handle opens. It takes
both the database-open and format locks exclusively before replay or file
changes. A live read-only session causes format recovery to return `busy`.
Close the other client and retry. Ordinary recovery uses the database-open
lock rules at byte 0 of the same file. A writable open provides the lock
file, and a read-only session opens it with read access. A read-only open
that finds no lock file is refused with `Refusal::not_trusted` and creates
none; it succeeds after a creation or a writable open has made the file.
Close sessions from earlier alpha builds before the first upgrade to the
advisory region protocol.

`Location<Folders, Boot>` receives public Files collaborators:

| Operation | Result and effect |
| --- | --- |
| `create(at, options)` | Validate options and known boot, then durably create `at/.gyldan` through Files. |
| `observe(at)` | Open the existing `at/.gyldan`, returning no folder if absent; create nothing. |
| `open(at)` | Require a known boot and an existing folder; otherwise throw `DatabaseRefused`. |

Files owns native directory-creation support and error reporting. In particular,
tests using a precreated native folder do not establish durable recursive
creation support on Windows.

## Discovery and diagnostics

`Discovery<Folder>` owns a Files folder and a Catalog observation scope.
`discovery_kind_readers()` registers the public Journal and Mapped kind
readers, including mapped root and segment metadata.

`scan()` returns the complete Catalog inventory. `list()` returns its
`DatabaseInfo` values, preserving their diagnostics. Neither operation takes
writer authority or repairs a file. `select(selector)` always scans afresh,
including when the selector supplies an explicit UUID or filename. Its
optional `Access` argument defaults to read-write and controls alias policy.

`DatabaseSelector` has four factories:

- `only_database()` selects the sole unambiguous database.
- `by_id(DatabaseId)` selects that database identity in this folder.
- `by_stem(DatabaseStem)` selects its naming stem.
- `by_root_journal(FileName)` selects that exact root journal filename.

The returned `DiscoverySelection<Folder>` owns the observed inventory and its
Catalog lifetime. `database()` and `root_journal()` expose the selected
metadata; `lookup(FileId)` reopens through Catalog and checks the observed
physical/common identity. `journal_chain(UnitId)` validates the requested
unit's journal and required ancestors, returning the unit first, then its
ancestors. It rejects missing/ambiguous journals, unsupported or damaged kind
headers, inconsistent ancestry and cycles. An unrelated child's damaged
journal does not prevent validation of its parent.

Distinct physical files claiming one FileId refuse selection. A read-only
selection may coalesce names only when Catalog proves the same physical file
and identical common identity; diagnostics remain in the inventory. Writable
selection refuses second names. `naming_stem()` preserves the selected
Catalog-derived stem, including explicit read-only journal aliases. Discovery
does not choose a replacement working set from a filename, UUID order or
readiness bit.

`DatabaseRefused` carries a `Refusal` accessible through `reason()` or
`refusal()`, plus optional `unit()`, `file()` and opaque Journal `position()`
context. Original Files failures retain their provider identity and details.

First-use mapped content/admission failures remain available as
`WorkingCopyError` and `WorkingCopyFault` in Shared's namespace. These aliases
preserve Mapped's named reason and segment context; body checksum damage stays
distinct from the original Files `IoError` raised by a failed attachment.

### Public failure names

`storage.h` reexports Core's `KeyError`, `ValueError`, `StateError`, their
`KeyFault`/`ValueFault`/`StateFault` reasons, `WriterBusy` and
`CommitOutcomeUnknown`. Journal failures are available as `JournalError`,
`JournalResult`, `Durability` and `JournalFailure`. `JournalErrorPhase` is the
phase returned by that error; the separate adapter diagnostic `JournalPhase`
retains its `preparing`, `staging`, `committing`, `rolling_back` and
`recovery_sync` vocabulary.

Files namespace operations can report more than a single `IoError`:

| Shared error alias | Preserved observation |
| --- | --- |
| `CreationFailed` | `CreationObservation`: attempted subject/identity and temporary/final entries. |
| `TemporaryFileFailed` | `TemporaryFileObservation`: attempted subject/identity and temporary entry. |
| `ReplacementFailed` | `ReplacementObservation`: expected and attempted identity, temporary/final entries. |
| `CleanupFailed` | Subject and `EntryObservation`, alongside the primary and cleanup failures. |

These are the original Files classes. `primary()` preserves the original
exception, `cleanup_failures()` exposes `IoFailure` values, and
`observation()` retains the namespace outcome. They are not subclasses of
`IoError`; catching only `IoError` does not catch a compound creation or cleanup
failure. `EntryObservation`, `EntryPresence`, `EntryDurability`, `PhysicalFile`,
`IoSubject`, `SubjectKind`, `SystemResource` and `IoFault` are also named in
Shared, so callers can inspect those payloads without naming Files.

Catalog replacement refusal is exposed as `CatalogReplacementRefused`, with
its original `CatalogLookupState` reason. No wrapper discards the original
reason, cause or physical-identity evidence. Source and installed public
consumers compile and inspect this vocabulary using Shared names.

## Authority and lifetime

`Authority<Folder, Process>` uses Catalog-generated names and Files locks.

| Operation | Capability |
| --- | --- |
| `unit(database, unit, purpose=writer)` | Nonwaiting exclusive writer, seal-job or maintenance lease. |
| `open(database, hold=shared)` | Shared/exclusive database-open lease. |
| `units_ordered(database, units)` | Deduplicate and sort UUIDs, then acquire nonwaiting; release every acquired lease if any acquisition fails. |

An occupied unit writer throws Core's `WriterBusy`. Other lock contention
throws `DatabaseRefused(Refusal::busy)`. One open unit does not occupy another
unit's writer slot.

`Lease` is move-only. `proof()` returns a lifetime-safe copy of its `Proof`;
`held_lock()` returns a stable borrowed object; `proof_handle()` additionally
pins that object for collaborators retaining a pointer. Both Generations and
Journal consume the same already-held proof. Releasing the lease invalidates
all copies, rather than leaving a detached usable native lock.

`Lease::make_shared()` applies only to database-open leases and preserves
Files' `DowngradeReport`. An already shared lease is unchanged. If Files reports
a non-atomic downgrade, the assembly must revalidate facts that could have
changed during the authority gap. `OrderedLeases::release()` releases in
reverse order; `proofs()` and `for_unit()` expose the held capabilities.

Proof access checks the captured process before any potentially inherited
mutex. Inherited release/destruction does not unlock the parent's authority
or run ordinary cleanup against it. New child-process use must reopen its own
session.

## Creating and accessing a working unit

`UnitFiles<Space, Folder, Boot, Uuids, Observer>::create(naming, proof,
options, availability)` requires the matching unit-writer proof. It creates
and durably names the Journal through Catalog/Journal before creating Mapped
files, records the current boot, and returns `PreparedUnit<Space>` containing
the Mapped `UnitSpec`, Journal creation result and segment space. Core's record
encoding version is written through its public numeric boundary.

`NativeUnitStorage<MappedTraits, Process>` binds the unchanged Engine
`UnitStorage` to `GenerationStore<SegmentFiles<...>, ...>`. `latest()` captures
a published view and retries if the publication changes across capture. This
also detects a complete unavailable/replay/ready interval that fits between
readiness checks, preventing an intermediate replay root from escaping.
`begin()` obtains a transaction-scoped unit lease;
`begin_with(Lease)` consumes an already acquired matching writer lease.

Its writer provides Engine's indexed-storage operations (`get`, `put`,
`erase`, prefix and lower-bound traversal, interning and logical `record`),
`commit(before_visible)` and `abort()`. `proof_handle()` exposes that writer's
proof for Journal routing. `active_proof()` refuses when there is no active
writer. Captured views retain their backing context after writer authority is
released.

Segment admission is explicit. A preparation-required refusal abandons the
private candidate, prepares the required segment, and reconstructs the private
storage operations deterministically. It does not rerun a durability hook
that has begun. `NativePublicationFailure` preserves the original error if
publication became visible before constructing the returned view failed;
that failure must not trigger ordinary rollback of the visible state.

## Journal attempts and replay input

`native_factory.h` supplies `NativeFactory<MappedTraits, Process, Observer>`,
the Engine storage-factory registry over those native units. Its `Context`
retains the folder/database/stem, shared process/session state, sources,
options and observer, plus explicit admission/before-write/retirement policy
hooks. `UnitAdmission` is a validated Mapped spec plus its selected Journal
metadata and opening disposition; inventory candidates alone do not grant
adoption. `prepare`/`make` create units through `UnitFiles`, `admit` registers
validated existing units, and `lookup_root`/`open` use Engine's committed
`UnitMetadata` and parent child-list ownership. `journal_binding` uses the
active storage proof. `borrow_writing` lends an already-held recovery proof;
it does not reacquire native authority. `opened()` reports admitted units.
The surrounding working-set controller remains responsible for deciding
trust, dependencies, recovery, rebuild and readiness.

`JournalAdapter<NativeTraits, FailureSink, ModelTraits>` implements Engine's
`ChangeJournal` over the public native Journal writer. `open(...)` borrows
the exclusive proof and process source, and retains its public reopener.
Those collaborators must outlive the adapter and its attempts.

`begin(unit, transaction)` prepares the journal before capturing the native
prior position and preceding committed UUID. Its move-only `Attempt` provides
`before()`, `previous_transaction()`, `publication_bytes()`, `add(record)`,
`add_batch(records)`, `make_durable(commit)` and nonthrowing `rollback()`.
Native Journal performs complete batch admission before the first append.

`JournalPublication` encodes the opaque native prior position plus its
optional preceding transaction UUID; the state's own attempt UUID remains
in the Engine publication. It never converts a native position to an ordinal
or reconstructs Journal's private coordinates.

Native commit uncertainty becomes Engine durability `unknown`, preserving
the original primary error, commit stage and cleanup evidence in
`JournalFault`. Streamed staging I/O becomes an Engine staging error;
ordinary preflight errors retain their ordinary behavior. `last_failure()`
exposes the full diagnostic. Engine owns the agreed known-uncommitted
staging-failure behavior: instance reads return to the pinned base, newly
staged instances disappear, and ending that transaction reports the recorded
failure. This differs from commit I/O or an unknown outcome, which retain
Core's published-plus-pending logical view and stale-session rules. A
nonthrowing sink owns the surrounding session transition and cleanup policy;
it must preserve the exact failure phase and durability evidence.

The later Core policy requires same-session recovery after known-uncommitted
staging I/O: other units remain usable, ending the failed transaction reports
its sticky error, and the next begin repairs only the proven uncommitted tail
and replaces the stopped native Journal writer before drawing a new attempt
identity. It does not globally stale or retire writing. This additional
Journal/Engine capability passes the actual native partial-append regression on
MSVC and WSL. Recovered unfinished native assemblies are finalized before the
next Core attempt identity; two subsequent commits and journal-only full replay
remain valid. Ordinary stopped Journal writers are never reused.

`JournalRouter<Lookup, FailureSink, Observer>` obtains a fresh adapter for
each Engine attempt. Lookup returns a `JournalBinding` owning the selected
folder, filename, active storage proof and process source. It does not acquire
a second writer lease. The attempt pins all borrowed collaborators, and a
stopped native writer is not reused after reacquisition. A `record_durable`
observer failure retains confirmed durability and retires writing capability;
it does not relabel that commit as an abort.

`ReplaySource<Adapter, ReaderFactory>` supplies `prepare()`,
`make_durable()`, `capture(optional prior_position)`,
`beginning_position()`, `verify_boundary(position, preceding_uuid)` and
`latest_transaction()`. Boundary verification is Journal-owned and does not
scan the healthy prefix to rediscover a saved boundary. Captures own a fixed
reader end. Recovery durability is an explicit barrier before apply, not an
assumption that readable frames already reached durable storage.

## Recovery and replacement protocols

`native_replay.h` supplies `NativeReplayTraits`, whose mark is
`JournalPublication`, and `NativeChangeRecords`, Engine's owning change
envelope under those traits. `decode_change(native_transaction, journal_unit,
before, decode_limits)` decodes through Core's bounded record/commit codecs,
validates the complete `RecordedUnit` and journal-owner/lifecycle envelope,
then delegates structural decisions/effect validation to the public Engine
`validate_change` seam and preserves all original documents and identities. It performs no model
operation. `NativeMarkEncoding` supplies the exact publication bytes to
Engine's `BasicReplayReceiver`.

`NativeReplayStream<File>::open(file, unit, optional_start, limits)` owns a
captured Journal reader. A supplied start contains the native position and
preceding transaction UUID; Journal validates that boundary before scanning
the corresponding suffix. Without a start, Journal supplies its initial
position. `for_each(visitor)` calls `visitor(owning_change, native_end)` one
committed unit at a time, threads each native end/UUID into the next prior
mark, and returns Journal's `JournalEnded`. Repeating the scan retains the
same original EOF even if the file grows. No complete-journal change vector
or transaction-outcome index is built: replay uses Journal's public
`OutcomeRetention::discard` scan. `for_each_prefix(visitor)` uses Journal's
explicit historical-prefix scan, which validates required frames without
depending on an unrelated later checkpoint/tail. A caller must stop at its
required commit; that method makes no latest/current-tail claim. The caller
must check the returned end, validate dependencies and
complete the durability barrier before applying effects; stream iteration
does not replace that recovery protocol.

`RecoveryAnchor` groups `before`, optional `previous`, and `own` native attempt
identity. `catch_up(source, represented_anchor, receiver)` is implemented
orchestration with a documented collaborator contract in `recovery.h`.
It verifies the represented state, validates all required dependencies and
pending input against one captured end, makes that input durable, then applies
and publishes one candidate per committed unit. It builds no complete
whole-history record vector. A logical apply failure can retain an already
published prefix. `PublishedRecoveryFailure` preserves an anchor and original
cause when a receiver confirms visibility before failing its return path.

`engine_recovery.h` implements `EngineRecoveryReceiver<Factory>` over the
public Engine `BasicReplayReceiver<NativeMarkEncoding>`. Its constructor
receives the Engine database, owner storage and exact captured storage view,
journal UnitId, initial `JournalPublication`, and explicit `fresh` or
`catch_up` Engine replay mode. `represented()` derives the own attempt and
native prior position from Engine's public publication metadata. Current and
represented checks compare that complete identity and the captured generation;
they do not infer identity from a change number alone.

The final optional child replay policy defaults to `adoption_only`. Replaying
a parent Child event then publishes the parent-owned adoption metadata without
opening or rebuilding that child's storage/journal. Explicit `full` mode is
available when physical child reconstruction is required. Engine's instance
`required_dependencies` follows this policy: resolved merge facts in a parent
do not automatically require reconstructing their provenance source.

The first pass decodes bounded owning plans through public
`validate_change`, then calls Engine's dependency preflight. A witness
recognizes only contiguous change-coordinate intervals established by
eligible earlier source units; it keeps one frontier per unit, not complete
transaction documents. Unavailable external ancestry refuses before applying
an otherwise eligible prefix. The second pass invokes public `apply_change`
through a publication-tracking proxy; Engine alone prepares, applies and
publishes model candidates. The caller retains its writer proof and
`NativeFactory::borrow_writing` scope across these publications.

Call `catch_up(source, receiver.represented(), receiver)`, then `finish()` only
after the complete captured input succeeds. The healthy represented-tail fast
path validates owner/publication metadata and Journal's bounded prior proof
without a record scan. A known native post-publication failure prevents
rollback and becomes `PublishedRecoveryFailure`. Child-initial visibility is
checked separately against the parent's publication; it cannot claim that the
parent-owned lifecycle attempt was published. The controller still supplies
Mapped trust/lineage/adoption evidence, complete required-journal selection,
rebuild activation and restart policy.

`native_replay_plan.h` supplies the read-only source-forest preflight used
before any Journal preparation or candidate-file creation:

```cpp
NativeReplayPlan plan(root_unit, requested_units, lookup, dependencies);
plan.validate();
const auto required_units = plan.units();
plan.for_each([&](const NativeReplayEffects& change, const JournalPosition& end) {
    // After required durability, select the owning journal via
    // change.header().journal_handle and call change.apply(receiver).
});
```

`lookup(unit)` returns `NativeReplayInput<File>{KnownFile journal, File file}`
using Catalog's observed physical/common identity and required ancestry at the
opened location. `dependencies(header)` delegates to the chosen Engine
receiver's instance `required_dependencies`; it does not duplicate model rules.
Without a checkpoint seed, full inputs are the root and explicitly requested units. Required parents and actual
numbered external dependencies add sources. A committed Child record grants
adoption authority but, by itself, never causes its child journal to be read.
This preserves parent-only reconstruction when an unrelated child journal is
missing or damaged. A child zero state is proved by its parent's creation.

An admitted checkpoint can supply an optional final `NativeReplaySeeds`
constructor argument. Its `units` contain `NativeReplaySeed{owner, before,
base, initial_root = false}`: the exact opaque native publication boundary and
the checkpoint model's complete Core version. Each selected seed opens its
reader directly at that boundary and initializes only its own change counter;
required external ancestry is still proved from its required journals. The
caller must first validate the physical/root identity, certificate, checkpoint
publication and durable Journal boundary. The plan does not turn arbitrary
caller metadata into that authority. It reads no earlier record frames to
rediscover the seed; Journal performs its bounded position/preceding-attempt
proof. Full selected suffixes retain their captured EOF and ordinary damaged
or torn-tail classification.

`initial_root = true` represents an independently admitted deterministic
genesis checkpoint whose restored Engine view is empty. It is valid only for
the root, a root-only zero-change version and an initial native boundary with
no preceding attempt. It allows the first Root record to create the logical
unit. An existing zero-change root keeps the default `false`; generation
numbers alone must not decide this distinction.

The optional `adopted(unit)` callback lazily returns an owning, committed
Engine `UnitDefinition` from that same admitted checkpoint model. Only needed
child definitions are requested. This authority can prove a pre-cut child
zero state without its journal, or a needed source's birth without scanning
the selected owner's earlier journal. It never fabricates the native Child
creation attempt or its prior bytes. `checkpoint_definition(unit)` exposes
this distinct proof; `child_proof(unit)` remains evidence from an actual
streamed Child record. Unrelated checkpoint-adopted children are neither
enumerated nor opened. The existing unseeded constructors retain their
ordinary source-discovery and birth-proof policy.

`validate()` checks each required fixed input, committed birth authority,
structural plans, per-unit progression, duplicate attempts and causal
eligibility without applying a model effect. It retains only adoption facts
and one next owning effect plan per required journal, and discards Journal's
transaction-outcome index. `units()` returns stable UUID order for
authority acquisition. `child_proof(unit)` exposes a required child's parent,
mode, captured birth view, creation attempt and prior position. `known_file`,
`database` expose typed source evidence.

`cut(unit)` distinguishes `full_tail` from `required_prefix`. The root and
explicitly requested units validate their full captured tail. With checkpoint
seeds, selected owners validate their full captured suffix, while an unseeded
parent needed only for recorded ancestry can remain a historical prefix. A dependency-only
unit is read only through its maximum required change and any required parent
birth events. `prefix(unit)` exposes the exact `NativeReplayPrefix`: native
prior publication, own transaction UUID, native end position and reached local
change. Requirement growth extends this prefix from the same captured reader;
it cannot admit frames appended after that capture. Later malformed logical
records, unrelated child definitions, and a damaged or truncated later native
tail do not spoil an already proved required prefix. Damage before the required
boundary still refuses. `journal_end(unit)` is available only when the scan
actually reached the input end; a deliberately bounded prefix never fabricates
that evidence.

The controller verifies the required native boundary and makes those input
bytes durable under its held authority. Historical dependencies use a raw
file barrier after proof, without a whole-tail Journal writer open/prepare or
repair. Full own inputs retain their normal Journal preparation policy. A torn
uncommitted suffix in a full input is reported without contributing a
transaction or being repaired by this plan; damaged required data or missing
dependencies refuse validation.

`for_each` repeats the same deterministic causal merge, preserving every
journal's order and captured EOF. The scheduler reads a run of eligible
transactions in one scan. It checks
the ordered set of candidate journals after each delivery, so a dependency
becoming available can preempt the current source immediately. The current
scan tracks transaction IDs for that journal only, including the skipped
prefix, and releases the set when the run ends. No whole-journal document
vector or global transaction index is built.

An uninterrupted run takes linear journal reads. Resuming a preempted
journal still scans its earlier prefix because the captured reader exposes
a visitor. Frequent alternation can therefore still cost quadratic reads.
Healthy checkpoint recovery continues to use its bounded shortcut.

`replace_unit(operations, watch)` in `replacement.h` sequences validated,
durable source input; sticky old-state unavailability; private rebuilding;
candidate validation and durable preparation; predecessor replacement; and
nonthrowing final activation. Activation preparation must produce a move-only
token. Failure quarantines the candidate rather than restoring the old live
state to ready. Concrete lineage and activation records belong to Mapped.

`working_set.h` defines `WorkingSetObservation` and
`select_working_set(observations, database, unit, access)`. This pure policy
consumes validated public Mapped evidence: control and member health,
incarnation, predecessor/successor links, exact final head/replay identity,
activation, trust and availability. It returns `use_current`,
`resume_activation` or `rebuild` with a named `WorkingNeed`; read-only access
refuses any result requiring recovery. It checks both link directions,
cycles, duplicate roots/sets, contradictory chains and exact activation
evidence. An unproven orphan or a larger UUID does not establish authority.
Constructing validated provider observations remains an explicit adapter
operation, rather than inference inside this pure policy function.

`working_set_mapped.h` supplies that public observation boundary:
`observation(RootSnapshot, members, boot, evidence)`,
`validate_mapped_lineage`, `mapped_replay_anchor`/`recovery_anchor`,
`verify_mapped_checkpoint`, `mapped_journal_state` and
`assemble_unit_admission`. It checks the complete public RootIdentity and
exact generation/anchor, rather than equating the working-set UUID to a root
file UUID. Readable bytes alone never establish durable activation intent;
`MappedEvidence::validated_durable` is an explicit caller proof requirement.
The healthy journal-tail fast path uses Journal's public boundary proof and
latest committed UUID without scanning records. Admission requires the chosen
current ready/trusted working set, matching Catalog metadata and its required
journal chain.

`replay_seal_requests(space, requests)` reissues the exact retained segment,
generation and used-end values. Capacity or a later allocator frontier is
not a substitute for a completed segment's durable seal job.

`SealExecutor<Space, Folder, Process>` retains ordinary publication contexts
through `admit(unit, space) -> shared_ptr<PublicationWork>`. This admission
allocates before the journal durability hook. `PublicationWork::finished()`
is nonthrowing and signals only its own candidate after native cleanup. The
executor performs public `seal_next` work on a separate thread under seal-job
authority, verifies current/ready/trusted state, and retries background I/O
without staling the session or changing the acknowledged outcome. Replacement
holds the same seal-job authority before retiring a working set. Forked
destruction does not join inherited threads or release parent authority.

`Storage::sealing_failures()` returns the latest observed failure for each
affected unit. `SealingFailure` preserves its original cause and distinguishes
body/seal work from additional filesystem protection. Successful later retry
does not rewrite the recorded failure into a commit failure.

`Storage::read_index()` returns the engine's process-private read index for
the open database (ENG-48): its switch and its counters. The index is built in
and on by default, and it never changes what a read returns. The accessor
applies the session's read check, and refuses with `no_provider` for a
`Storage` assembled without an engine index. A binding uses it to report the
counters and to switch the index off and on for measurement. The index and its
build flag are described in
[the engine's design](../../gyldan-engine/dev-docs/READ_INDEX_DESIGN.md).

## Session health and uncertain outcomes

`SessionControl<Process>` owns permanent `healthy`,
`stale_after_io_failure`, `replaced` or `closed` state. Current read guards,
new handles and writes refuse a stale/replaced state; previously retained
read guards remain usable until explicit close or fork. Read-only sessions
reject writing. `mark_stale()` does no I/O; the surrounding facade must retain
the correct published-plus-pending state and release writable capabilities
after cleanup. Unrelated read I/O must not call it.

`OutcomeResolver<Folder, Process>` implements the read-only evidence lookup
for `transaction_outcome(handle_uuid, transaction_uuid)`. Its constructor
owns a `DiscoverySelection`, a process source and an optional Core view guard.
It reopens the selected handle's observed journal through Catalog and captures
a native Journal reader. It never searches another folder for matching UUIDs,
takes writer authority, recovers, writes or retries.

`resolve_outcome(reader, owner_unit, attempt)` is also available for an already
captured native reader, including suffix readers:

- A native committed attempt must decode to a valid Core `RecordedUnit`,
  match its journal owner, and provide its optional local number. Child
  creation belongs to its parent's journal; lifecycle commits have no number.
- Only an explicit native abort in a clean, trusted captured scan proves
  `not_committed` with the current evidence policy.
- Absence, missing history, a suffix outside the attempt, unfinished/live
  work, or insufficient/torn abort evidence remains `unknown`.
- Damaged history, unsupported formats, malformed Core bytes, contradictory
  duplicate commits or replaced file identity preserve named errors. Original
  read I/O stays an `IoError`. None is translated into noncommit.

The lookup does not allocate a retry number or prove that a copied folder is
the original attempt's location. A retry is a separate fresh UUID operation.

## Integration boundary

`storage.h` exposes move-only Shared `Storage` with ordinary Core
`get_handle`, `transaction_outcome`, `opened`, `as_core` and rvalue
`into_core`. `Services` supplies session checks, unit-opening diagnostics and
outcome lookup. Its Core provider wrapper pins those services even when the
caller extracts the Core storage. `OpenedDatabase` carries the owning Shared
storage, opening disposition and DatabaseId.

Engine remains the sole model/query/history/merge implementation. The agreed
Core baseline is an ordinary journalled bootstrap at root change 1; caller
changes begin at 2, children inherit, and replay reuses recorded identities.
Shared introduces no baseline marker or separate migration policy.

`NativeOpen` composes these components into ordinary Core providers with
required-unit readiness checks, open-lock ownership, native tail catch-up,
private full replay and lazy selected-child recovery. It preflights captured
source dependencies before journal preparation or candidate creation and
retains one writer proof across replay publications. Prepared replacement
activation follows Mapped's durable predecessor and candidate evidence.

Full private replay reuses the writer mapping only after a successful
publication and only under the same exclusive unit proof. The private
controller has already admitted the unit under exclusive open authority.
It checks the proof and session on every transaction without rescanning
Main for deletions on each write. Ordinary opens and catch-up retain
their lifecycle checks. Aborts discard the candidate, and activation
releases the private writer cache. Historical views keep a separate reader.

Every birth and merge registers an intent in Main under Main's writer.
An operation that already excludes Main, as a live ancestor or for a schema
merge, passes those `OrderedLeases` to `StructuralRegistration`. The factory uses that proof and
acquires Main itself only when the operation holds none.

Lifecycle checks compare Main with the journal observed at open. A child read
refuses with `files_replaced` or `journal_missing` if Main has changed or
gone, including a fixed view, because deletion cannot be ruled out. Views
of Main remain readable. Write admission that meets the same loss also
retires the session and releases its other writers.

A deletion is one Main control record holding the handle, the operation ID
and the merge evidence that surviving receivers need for replay: the source
captures that their merges name. Replay reads this in place of the deleted
child's journal, so a merged child can be deleted and every survivor still
rebuilds from journals alone. A marked handle's files are garbage. Any of
them may be missing, and any found are removed. Removal holds the lifecycle
gate, exclusive access, Main's writer and the child's writer, reads the mark
from Main's protected journal prefix, then deletes segments before the
journal. No completion record is needed: `deleted` means marked with no files
left. Capture tools that hold both writer locks therefore exclude removal.

Seal work refers to a mapped context, which owns all its pending jobs.
Consecutive publications on one mapping share a queue entry. When a
capacity retry replaces a mapping, the controller drains the queue after
that publication succeeds, while holding seal exclusion. It drains any
remaining jobs before making the replacement durable.

The ordinary-heap test binding exercises Engine storage, seals and private
replacement without OS mappings. Required sealed-prefix restart and exact
individual-segment repair use additional checkpoint/overlay/certificate APIs
owned by Generations and Mapped; whole-journal replacement alone does not
satisfy them. The fully audited E GCI suite covers the composed native
protocols on all configured normal and sanitizer profiles, including the
actual Pi filesystems. Functional process/crash tests do not prove every
device's physical power-loss behavior. Those archived inputs predate Files'
qualified local NTFS directory-creation route. Fresh Shared/Python creation is
now tested separately; ReFS and remote/unqualified routes remain unsupported.
See [fresh-creation validation](../../gyldan-shared-py/dev-docs/WINDOWS_CREATION_VALIDATION.md).

Certified restart uses `NativeReplaySeeds` to begin at the newest seal's saved
checkpoint and native boundary. Seeded sources validate only required suffix
records; parent-owned `UnitMetadata::child_definition` supplies lazy pre-cut
child birth authority. A child with no own journalled change is initialized
from that exact definition, with no fabricated own attempt or root identity.
Dependency-only inputs remain bounded historical prefixes.

If native checkpoint slots need repair on this path, Journal's
`recovery_input_from(position, previous, visitor)` supplies the opaque clean
suffix proof after independent certificate admission. Shared does not fall
back to a whole-prefix scan just to reconstruct those slots. Required protected
suffix damage refuses before replay.

Mapped's `FrozenReplay` keeps frozen bodies read-only, verifies regenerated
bytes and used extents at their original boundary, and privately constructs
the suffix. Its repair path reconstructs only damaged certified members from
their allocation-opening checkpoints. Shared holds unit writer, maintenance,
seal-job and exclusive database-open authority; it makes the affected old gate
unavailable before model replay, installs verified suffix files and replaces
the physical control last. The final provider graph pins the actual staged
destination before visibility. Logical root/set/incarnation stay unchanged;
full journal-only rebuild uses the separate logical-successor protocol. See
[Mapped's sealed replay contract](../../gyldan-mapped/dev-docs/SEALED_REPLAY.md).

### Native catch-up input

EngineRecoveryReceiver and its observation wrapper select streamed
transactions for both passes. Each callback borrows the record enumerator.
Verify represented state and dependencies before the durability barrier.
During apply, decode again into owning replay effects before preparation.
A receiver without StreamRecords continues to receive owning transactions.
Checkpoint repair admission also validates logical records incrementally,
including records omitted from application. Pending charges and decode
limits still apply. Effective data and the commit body can grow with the
transaction.

When native files support pinning, effective replay plans retain the
source file and selected byte locations instead of decoded payloads.
Application reads through a private 64 KiB window or one larger document
and repeats decoding with the admitted limits. A plan may outlive the
stream. Keep the underlying journal range immutable until application
completes. A read or decode error during application aborts the private
candidate. Non-pinnable providers retain the decoded records.
