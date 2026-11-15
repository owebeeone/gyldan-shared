# gyldan-shared design

Status: 16 November 2026. Proposed implementation design, not an implementation
or a claim that runtime tests have passed. [REQUIREMENTS.md](REQUIREMENTS.md)
is authoritative. The explicit requirement conflicts in
[integration decisions](#integration-decisions-and-remaining-gates) prevent
claiming complete first-build compliance until resolved.

## Responsibility and scope

This repository assembles the shared-file database from the unchanged engine,
mapped segment space, journal, catalog and OS services. It owns unit lifecycle,
writer exclusion, durability ordering, recovery, rebuild, physical replacement
and the adaptation of those capabilities to the engine's model interface.
It does not implement model operations a second time.

Production dependencies are exactly gyldan-engine, gyldan-core, gyldan-mapped,
gyldan-journal, gyldan-catalog, gyldan-files and gyldan-base. They provide the
contracts below; access to their implementation dependencies does not authorize
a new direct production dependency. Tests additionally use GoogleTest,
gyldan-testing and the exported core conformance suite. Python binding and YIDL
behavior belongs to gyldan-python, which consumes this factory through core.

An implementation agent may add this member's headers, tests, local build
metadata and documents when implementation is authorized. This task changes
documentation only. External repositories, dependency APIs, workspace layout
and existing requirements are reference-only until separately coordinated.
Reclamation, journal truncation by snapshot files, distributed machines,
replication and migration/index features deferred by the model are not added.

## Provider contracts

Provider definitions are authoritative; the names in this document are
proposed handshakes, not a second definition of their bytes.

| Provider | Contract consumed here |
| --- | --- |
| [Core](../../gyldan-core/dev-docs/DESIGN.md) | Abstract storage/handle values, typed model operations and errors, complete versioned logical records, immutable read-version tokens and conformance. |
| [Engine](../../gyldan-engine/dev-docs/DESIGN.md) | Read/build/apply and facade templates; deterministic application of a frozen record; no-op detection; injected exclusion, view, child-preparation, durability and publication callbacks. |
| [Mapped](../../gyldan-mapped/dev-docs/DESIGN.md) | Per-unit segment space and control publication, trust/seal checks, replacement notification, testable segment protocol and lazy mapping preparation. |
| [Journal](../../gyldan-journal/dev-docs/DESIGN.md) | Opaque records/chunks, prepare/commit-prepared ticket, validated durable positions, committed iteration, torn-tail repair under writer exclusion, named unknown outcomes. |
| [Catalog](../../gyldan-catalog/dev-docs/DESIGN.md) | Common headers, role/owner identities, exact file names, staged creation, per-unit lock names, folder discovery and diagnostics. |
| [Files](../../gyldan-files/dev-docs/DESIGN.md) | RAII nonwaiting lock, physical identity, folder/file operations, durable synchronization, OS entropy/boot identity; disk and fault-injected memory bindings. |
| [Base](../../gyldan-base/dev-docs/DESIGN.md) | Semantic quantities, canonical UUID, bytes, checksums, stored-field admissibility and named damage errors. |

Shared never calls an OS API directly, parses a journal frame, restates a common
header, or chooses an engine key/index layout. It translates failures at its
assembly boundary without destroying their named reason and context.

## Internal modules and ownership

All orchestration is header templates over one traits binding; the disk
configuration chooses existing provider types. No conditional compilation is
needed here. Proposed modules are:

| Module | Ownership |
| --- | --- |
| `database.h` | Create/open/list factories, access mode and returned open disposition. |
| `session.h` | Folder/open identity, retained provider handles, health state and unit registry. |
| `unit.h` | One logical unit's catalog roles, journal, mapped space, publication and lock lease. |
| `journal_adapter.h` | Engine durability seam, frozen journal tickets and opaque replay progress. |
| `recovery.h` | Trust assessment, catch-up/replay, outcome resolution and failure classification. |
| `replacement.h` | Prepared working-copy incarnation, old-root supersession and restartable activation. |
| `handle_lifecycle.h` | Child preparation and ordered multi-unit exclusion for merge. |
| `test_world.h` | Test-only provider binding and named crash points; no production OS substitution. |

`Session` owns the folder capability and a distinct open identity. Handles and
cursors retain the session and their snapshot mappings by value, so destroying
the original factory result cannot dangle a view. Closing a logical handle
prevents further writes through that handle; its fixed reads remain valid
unless physical replacement is detected. Explicit session close releases
resources only after local leases finish; callers get a named closed-session
error rather than a dangling mapping. Unknown-commit poisoning forbids changes
through that storage session until a new open. Other sessions writing unrelated
units need not stop.

The factory also exposes an assembly-owned lifecycle capability to the native
wrapper, so Python need not include files or know lock internals. Its proposed
`discard_after_fork()` operation invalidates the child copy of every retained
session/handle token and performs only the provider's fork-safe detach path.
It does not commit, roll back, unlock, log, allocate or run normal close/destructor
logic against an inherited lock. Files' child hook closes inherited lock
descriptors without unlocking their shared open description; the parent keeps
its lock. Detached child owners have harmless destruction and cannot become
valid through reopen: a new open creates a new session. Hook ordering and
idempotence are tested with gyldan-python's fork invalidation protocol.

A `UnitId` is the model handle's UUID, adapted to the catalog's opaque owner
identifier. File UUIDs and replacement incarnation IDs are distinct. Each unit
has its own journal, writer lock, allocation namespace, publication and replay
mark. Segment numbers are local to its tier space; an open may aggregate many
such spaces, and runtime pointers retain the owning space identity. No global
allocation counter or database-wide transaction lock is introduced.

The catalog-generated lock name is derived from database and unit identities,
not from a replaceable root-file UUID. A folder/open namespace is part of all
runtime identity comparisons; independent copies in different folders are not
combined even when their immutable files retain UUIDs.

## States and durable authority

The session states are `opening`, `healthy`, `outcome_unknown`, `replaced` and
`closed`. Each unit can additionally be `needs_catch_up`, `needs_rebuild` or
`repairing`. These are process-side states, not new model values.

The journal is the authority for model history. A mapped generation is a
derived application of a validated journal prefix. Its immutable engine roots
include a journal-owned opaque position and the record/application format
version needed to interpret them. Journal bytes contain logical model values,
assigned identities and creation/merge order; they contain no segment numbers,
allocation offsets, seal state or mapped roots.

The current publication word and its mutable boot/replacement state are outside
segments. A valid body seal establishes durable body integrity only after its
checksum is checked; a catalog header merely declaring a digest does not do
that check. Boot identity permits a same-boot working-copy trust policy but
does not prove absence of arbitrary I/O corruption or same-boot storage loss.
Observed corruption always invalidates the affected copy.

Persistent journal marks use a journal-owned logical stream identity, not the
replaceable physical FileId of its common header. An independent copied folder
retains that stream identity and validated history prefix while mutable files
receive new FileIds. Runtime tickets/readers also carry folder/open and physical
provenance. Rebinding a stored mark validates local owner/role, stream, format,
offset and matching committed prefix identity/digest; the journal's cumulative
frame-prefix digest includes canonical frame padding and is seeded by stream
identity and format. Validation may scan when no already-verified checkpoint
proves that prefix. This is not an unchecked
old-FileId alias. After copies diverge, a mismatching prefix mark is refused.
The journal kind-owner copy callback rewrites mutable physical metadata while
preserving records and stream identity. Closed segment bodies need no edits.
This provider proposal closes a contradiction between immutable copied roots
and physical journal reidentification; exact codec spelling belongs to journal.

Every successful changed commit advances one unit's local change sequence.
Read-version identity is the complete immutable ancestry vector defined by
core. Neither a scalar change number nor a physical file UUID is a substitute
for that vector.

## Create, discover and open

### Creating a database or root unit

The create factory installs the initial root named `main`. The agreed core
`get_handle` operation is lookup-only and raises for an unknown name; it never
silently creates a journal as a side effect of a read.

1. Validate options and obtain database/unit/file UUIDs through the injected
   source. Prepare catalog-owned roles and filenames; never accept arbitrary
   user paths for internal journals.
2. Acquire the catalog-designated creation/root-unit lock without waiting.
   Staged no-replace installation remains the final protection against two
   simultaneous creators.
3. Prepare the journal's common/kind headers and engine bootstrap record. Build
   bootstrap state using the ordinary engine apply path in unpublished space.
4. Make bootstrap history durable before exposing its generation. Install
   complete catalog files and root/control anchor in restartable order; a root
   anchor is installed last. An interrupted preparation is either absent or
   diagnosed incomplete, never an apparently healthy empty database.
5. Publish the fully prepared bootstrap generation and return a healthy core
   storage. Failed preparation retains no usable caller handle. Leftovers are
   classified by catalog and cleaned by shared through files, not by catalog
   silently deleting evidence.

Exact bootstrap record spelling comes from core/engine. There is no separate
shared-only schema bootstrap or convenience record encoding.

### Discovery and the bounded fast path

`list(folder)` performs full catalog discovery. Folder-only `open` uses that
discovery to distinguish none, one and several databases. Explicit
`open(folder, DatabaseId)` still needs a validated root locator if it is to
avoid listing every file. Full discovery is necessarily proportional to folder
entries and cannot satisfy a literal constant-time SHR-13.

The proposed fast path is `open_known(folder, locator, access)`, with an opaque
catalog-provided locator for a known database/root role. A catalog-owned,
nonauthoritative hint may supply the same locator for `DatabaseId` lookup.
Validate database, role, file identity, format and current incarnation every
time. Stale or missing hints fall back to discovery; hints never define
membership and do not make a damaged/missing journal acceptable. This is a
proposed extension to the signatures, and the SHR-13 interpretation remains
an explicit gate below.

### Opening one requested unit

1. Resolve catalog identity and relationships. Unknown format, wrong database,
   ambiguous role, duplicate mutable identity or a missing required journal
   is a named refusal. Catalog diagnoses headers; journal/mapped own bodies.
2. Open the unit's journal and control metadata through their providers. Read
   the current boot identity and acquire the publication descriptor once.
3. Validate the working copy's identity, format/configuration, replacement
   marker, generation bounds and recorded journal position. Check sealed
   bodies on first use after restart. Prepare any cold mappings before the
   store's allocation-free hot read operation.
4. If a trusted copy covers the validated journal prefix, return `as_found`.
   A direct known-unit fast open reads bounded metadata, not every historical
   frame or every segment body. This claim assumes already established prefix
   trust; it is not a full integrity audit.
5. If the copy is sound but behind, a writable opener takes the unit lock,
   reassesses state, and applies missing committed transactions before return;
   return `brought_up_to_date`. If untrusted, prepare and activate a rebuild;
   return `rebuilt`.

Recovery affects only units required for the requested operation and their
actually referenced ancestors. An unused sibling does not delay a unit's
recovery. An explicit database audit visits all units and finds missing child
journals by comparing model child relationships with catalog roles; it is not
the bounded open path. This targeted-open interpretation of SHR-11 must be
confirmed alongside SHR-13 and SHR-61.

### Read-only opening when repair is needed

A read-only session never acquires a writer/repair lock, modifies a control
file, truncates a torn tail or repairs mappings. The proposed behavior is a
named `recovery_required` refusal when no current trustworthy view can be
opened without repair. A writable opener performs recovery, after which the
read-only caller retries. This preserves SHR-50 but requires clarifying the
unqualified automatic-recovery wording of SHR-40; it is not silently claimed
as compliance with both.

An alternative is private heap replay by a read-only session, with a coherent
unlocked journal-snapshot/follow protocol. That route has not been demonstrated
by the current provider contracts and is not made a hidden prerequisite.

## Writer transaction and publication

### Begin and refresh

1. Refuse a fixed/closed/read-only/replaced/poisoned handle before mutation.
2. Obtain the target unit's RAII writer lock nonblockingly. Translate lock busy
   to `core::WriterBusy`; release any partial resources on refusal.
3. Recheck unit incarnation and publication after acquiring the lock. A stale
   open is refused; it never writes through a replaced mapping.
4. Compare the generation's recorded journal end with physical length/validated
   provider position. In the shared profile only one transaction is active in
   this unit's journal. Equality on a healthy trusted journal needs no record
   read. A mismatch, interrupted-tail marker or poison indication invokes
   journal validation and catch-up before beginning new model work.
5. Capture the complete read-version vector used by this transaction and let
   the engine create its private builder. Parent overlay units may advance
   independently; this builder continues to use its captured view. The unit
   lock protects this unit, not every ancestor.

There is no journal scan merely because another unrelated unit published.
The general journal supports interleaved transactions; this assembly deliberately
uses its simpler one-active-transaction-per-unit profile without narrowing the
library's public contract.

### Changed commit

1. Engine normalizes writes into a complete deterministic record, including
   resolved no-op decisions and creation order. If no effective change remains,
   release the builder/lock, return the previous local change number, and
   allocate, journal and publish nothing.
2. Under the same journal writer lease, prepare a frozen journal ticket. It
   fixes frame sequence, payload bytes and predicted final opaque position.
   No other journal append is permitted while the ticket is outstanding.
3. Apply that exact logical record through the engine into one unpublished
   generation. Any allocation or apply failure abandons the entire generation,
   including unreachable preparation allocations. Retrying from the published
   mark therefore cannot retain unjournaled holes.
4. Finish engine roots and the descriptor, including the predicted journal
   mark. Perform all allocations, validation, mapping preparation and work
   that could throw before the durability boundary. Revoke mutable leases and
   freeze the candidate using the conditional sealing lifecycle below.
5. Invoke the journal ticket's durable commit. Journal writes final chunks and
   its commit marker, validates its own sequence, performs the required sync,
   and returns the same position reserved by the ticket. A mismatch is a
   provider contract fault and prevents publication.
6. Publish through the existing generation release-store operation. This step
   and construction of the already-prepared success result must not allocate,
   run callbacks or fail. Only then return the new change and release the lock.

The engine owns this ordering; shared supplies the callbacks and provider
bindings. It does not insert an independent second commit pipeline. A process
killed after journal sync but before publication leaves committed records for
the next writer to apply. A reader cannot observe a generation whose record
has not passed the durable boundary.

### Rollback and failures

Rollback discards the private builder and unpublished allocation region and
releases the unit lock. If journal chunks were emitted, the journal's rollback
protocol runs under the same lock. A failed write or unknown sync outcome
stops the writer; shared never turns it into a retryable successful rollback.

Before either normal publication or abandonment releases exclusion, mapped
revokes every temporary writable body view. If revocation fails, invalidate
all mutable leases and quarantine the session/exclusion until safe teardown
has removed those views. A destructor must not unlock while exposing valid
writable access. This failure occurs before durability where possible. If a
contract/platform failure occurs after a known durable result, preserve that
known committed outcome and require recovery; do not reuse allocation space or
report an ordinary rollback of a transaction already present in the journal.

| Point / result | Publication | Session and recovery behavior |
| --- | --- | --- |
| Validation or allocation before journal output | Unchanged | Abandon candidate; caller receives the original named error; a later fresh transaction may proceed. |
| Journal append failure, possibly partial | Unchanged | Stop journal writer and poison write capability; reopen validates/truncates according to journal rules. |
| Commit sync fails | Unchanged | Journal reports unknown, attempts its required truncate-and-sync while lock is held; shared still returns `CommitOutcomeUnknown` and poisons session even if cleanup succeeds. |
| Process dies before durable commit is established | Unchanged or lost candidate bytes | Reopen accepts only complete validated committed transactions; incomplete tail is ignored/repaired by journal policy. |
| Journal durable, process dies before publication | Old publication | Next writable recovery applies that exact committed record once. |
| Publication completed | New complete generation | Journal mark and state agree; returned success is durable. |
| Unexpected failure after known durable result | May remain old | Preserve transaction identity and known committed outcome, quarantine session and recover before reuse. No automatic retry or rollback; this is an invariant/activation failure, distinct from unknown sync outcome. |
| Sealer fails after publication | New complete generation remains valid in current boot | Mark seal incomplete; keep journal as authority; report background failure without rewriting history. Restart may replay the unsealed suffix. |
| Rebuild supersedes this incarnation | Old views retained physically | Next checked operation reports `files_replaced`; no invisible remap. |

No later successful sync is treated as proof of a previously failed commit.
Recovery queries transaction outcomes through the journal's UUID-aware reader;
shared does not retain an unbounded process-side UUID history.

## Recovery, replay and replacement

### Catch-up of a sound copy

With the unit lock held, journal validation produces committed transactions
strictly after the generation's mark. Decode them with core, apply through the
same engine path without generating new UUIDs, and publish complete recovered
generations in commit order. A replay durability callback validates the already
durable input; it never appends the record again. Ignore optimization hints.

The generation mark makes recovery idempotent. If killed after applying bytes
but before publishing, the next recovery starts from the old published mark
and discards the unpublished suffix. If killed after publishing, it starts
after the recovered record. A bad committed payload is damage, not an excuse
to skip to a later commit.

### Rebuild a unit

1. Acquire affected unit writer locks in stable identity order, then those
   units' shared seal-job/maintenance leases in the same order. These are the
   exact locks the seal workers use; two differently named independent locks
   would not exclude the race. All acquisition
   is nonwaiting; release the entire set if any is busy, before mutation. A
   seal worker takes only its seal-job lock and never a writer lock. Ordinary
   commits take no seal-job lock. This prevents a sealer from updating a header
   while rebuild removes/replaces its file. Validate the source journal and
   record its fixed
   committed end for this attempt. Missing/damaged source history is a refusal;
   missing/damaged derived segments are recoverable.
2. Choose a trusted replay start. An immutable descriptor, its exact allocation
   mark, root set, format configuration and journal cursor are all needed.
   A seal merely identifies an intact body; it does not alone supply engine
   restart state. If no complete restart state is available, replay from
   bootstrap rather than guessing from a segment number.
3. Build candidate files beside the active set under catalog staging/role rules.
   Reuse intact sealed bodies only after checksums and identity are verified.
   Replay the required source records with the original layout configuration.
4. Validate candidate roots, referenced segment identities, journal mark and
   canonical body checksums. Prepare the replacement root/control incarnation
   completely before altering the old active incarnation.
5. Mark the old control as superseded before activating the replacement. Make
   replacement intent/activation metadata crash-detectable using the mapped
   root-kind protocol below, not a second ad hoc manifest of membership.
6. Install candidate members and activate the new root incarnation. A crash
   between supersession and activation leaves a named incomplete replacement;
   the next writable opener repeats recovery from the journal. No half-built
   candidate is selected merely because its filename exists.

Staging tickets and activation metadata require a provider handshake with
catalog/files/mapped. Shared owns the state machine and decides cleanup; catalog
owns headers/names and files owns installation/removal primitives. Existing
catalog `create_file` spelling alone does not constitute an atomic multi-file
replacement protocol.

The coordinated mapped root-kind proposal uses validated redundant activation
slots containing unit identity, monotone incarnation number, predecessor root
FileId, `prepared`/`active`/`replaced` state and the checksum of the candidate
publication/replay mark. Prepare and sync the new root as `prepared`; mark and
sync the old root `replaced`; only then write/sync the new root `active`.
Prepared files cannot win selection merely by being newer. A surviving active
replacement must have a validated predecessor chain; selection never sorts
random UUIDs to guess which is current. The publication word subsequently
advances normally inside that active incarnation.

Catalog reports overlapping roles and header identities without decoding root
bodies. Shared/mapped resolve a recognized activation chain. Old-active plus
new-prepared keeps the old incarnation authoritative; old-replaced plus
new-prepared requires writable recovery; valid new-active selects the new
incarnation. A failed supersession sync does not proceed to activation. Invalid
or branching chains are named ambiguity requiring recovery, not silently
chosen. A catalog root hint accelerates locating the chain but is never its
authority. Retries under maintenance exclusion clean or reuse only recognized
unadopted candidates. Copy adoption uses the same writer-then-sealer exclusion
on the source view so late closure metadata cannot race the copy.

Old mappings remain retained by existing local leases, but their replaced flag
causes future operations to refuse. No shared reader table, reader heartbeat,
reference count or wait for reader departure is required. Obsolete files may
remain as diagnosed replacement artifacts in the first build; reclamation is
not a prerequisite for activating a healthy copy.

### Rebuilding one damaged sealed segment

Reconstruct its deterministic logical segment coordinates and bytes using the
same records/configuration. A transaction crossing the segment boundary may
need replay from its preceding complete generation, and temporary private replay
state may cover more than the damaged segment. SHR-48 can mean that only the
damaged persistent segment is replaced; it cannot by itself promise only that
segment's worth of computation.

Retain the repaired immutable file's logical FileId and expected digest where
later immutable dependency headers name them. Prepare the repaired bytes,
supersede the old root, remove the damaged canonical name through files using
catalog's validated name, and install the prepared same-identity repair without
overwriting an existing name. Another creator winning installation must be
verified, not blindly accepted. A crash in the missing-name interval is safe
because a missing derived segment causes rebuild. Mutable root/control files
receive new FileIds; logical unit and segment identities remain stable.

### Deterministic comparison boundary

Compare complete canonical segment content: object bytes, serialized references,
descriptor/root bytes, alignment gaps and zero padding at the same logical
coordinates. Record application order, allocation sizes, segment/body layout
and format version are fixed. Wall time, scheduling, hash iteration, virtual
addresses, replay hints and OS entropy do not influence this content.

Boot/replacement state, mapping bases, OS locks, physical FileIds for newly
created mutable containers, and asynchronous seal/closure progress are external
control metadata. They must be compared by their own identity/protocol rules,
not used to excuse unequal engine bodies. This interpretation of SHR-45 is
explicit: requiring every physical byte including a new boot identity to match
would contradict recording a different boot.

## Sealing lifecycle and recovery bound

The conditional design baseline follows
[S-01 in dependency contracts](../../dev-docs/DEPENDENCY_CONTRACTS.md#s-01-allocation-rollover-mutation-and-sealing):

- Allocation rollover closes a segment to new allocations, but transaction-owned
  objects remain mutable until candidate finalization. Published bytes never
  change. A failed unpublished transaction can restore its prior allocation mark.
- Finalization freezes completed bodies. Mapped owns the two-sync durable seal
  protocol and read-only protection; a separate sealer may finish durable seals
  after publication. The sealer uses the same files lock primitive for its own
  job exclusion, never holds up the unit writer lock during durable sync, and
  cannot mutate engine bytes.
- Durable seals form a verified retained prefix; unsealed/frozen bodies and
  interrupted seals require replay after reboot. A failed or slow sealer can
  leave several bodies unsealed. A transaction may itself span several segments.

Precreated files do not require final immutable dependency digests at creation.
Catalog fixes identity and header lengths while reserving checked dependency
banks; mapped finalizes the selected bank before closure, once the predecessor
dependencies are closed. A closure receipt binds that bank's digest. Reserved
capacity and the complete dependency graph remain subject to
[S-05](../../dev-docs/DEPENDENCY_CONTRACTS.md#s-05-same-transaction-forward-references-and-the-file-dag):
same-transaction forward references can invalidate a predecessor-only DAG.
Provider designs own that resolution; shared must not infer full body-reference
integrity from catalog's header-only completeness result.

The seal worker therefore freezes the body, finalizes required dependency
identities/digests, durably syncs body and dependency receipt, writes the kind
seal plus common closure, and syncs again. A precreated successor may name a
still-written predecessor without a final digest; it cannot be treated as
closed and reusable until its final checked dependency bank and closure are
valid. Crash tests cover each transition and prove later immutable consumers
do not require header rewrites. File identities, bank byte layout and checksum
domains stay defined once in catalog/mapped.

This does not satisfy the literal immediate-seal interpretation of GEN-90/91,
nor prove SHR-47's one-segment recovery bound. The proposed requirement wording
is: “On restart retain every verified sealed segment and reconstruct the
unsealed suffix from the earliest complete replay point needed for that suffix;
the work is proportional to that suffix and any crossing transaction.” To keep
the one-segment bound instead requires a demonstrated protocol or permission
for backpressure/synchronous sealing that changes MAP-26. No arbitrary maximum
transaction size is imposed by this design.

MAP-20 also needs an explicit capacity policy: background preparation of the
next file is useful but cannot ensure an unbounded fast writer never outruns
the preparer. Before claiming commits never wait for file creation, mapped and
shared must choose a validated reservation/backpressure behavior and report
resource exhaustion separately. That is not solved by an invented fixed-size
transaction cap.

## Child handles and merges

Administrative create-child, close and merge operations require no active
caller transaction and own their atomic commits. Closing is idempotent. A
closed child remains readable and may be merged into a writable parent; this
does not reopen it for new writes. These semantics are owned by core/engine.

### Child creation

The parent unit lock protects creation. The engine allocates child identity and
prepares an immutable seed view; shared prepares the child's catalog roles,
empty journal/bootstrap history and initial working copy durably before the
parent creation record can commit. The parent record contains logical child
identity, mode and pinned ancestry provenance; it contains no physical filenames
or segment layout.

Parent journal durability is the authority adopting the child. A crash before
that point may leave an unadopted prepared child, which shared diagnoses and
may later clean; it does not appear in `children()`. A crash after it must find
the prepared child journal, or refuse `journal_missing`. The child can rebuild
its working copy independently. Publishing the parent makes the child visible
through the normal engine relationship state. An existing child journal with
matching UUID but wrong database/role/seed is not accepted as a retry.

For a COW child the seed view is fixed forever. An overlay resolves its parent
live when capturing a read view, while keeping the underlying generation link
immutable. Parent data needed by the child must remain retainable and trusted;
any rule requiring parent seal completion is coordinated with the sealing gate,
not smuggled in as a global writer lock.

### Merge

Resolve source/parent identities, reject invalid ancestry, then acquire both
unit locks in lexicographic `(database identity, unit UUID)` order. Acquisition
never waits; if either is busy, release acquired locks and return `WriterBusy`.
Recheck incarnation, bring required units current, and capture the source and
parent view after exclusions are held.

Engine computes the full or selected merge, including resolved creations,
removals and ordering. Record those effects in one parent commit; replay does
not query the source child. No child state needs publication for a merge, so
there is no distributed two-journal commit protocol. A repeated user request is
a new logical request, not silently deduplicated by a process-wide UUID table.
Close behavior and optional selection semantics follow core/engine conformance.

## Reader behavior and lifetime

Live operations acquire an immutable published view. For overlays, core's
validated double-collection protocol captures all mutable ancestors and retries
if any monotone publication identity changed. COW edges use their recorded
fixed state. The accepted vector existed during a common stable interval;
readers write no shared state and acquire no file lock. This is lock-free
coordination, not a promise of wait-free completion under perpetual writes.

Each cursor and fixed handle retains its captured vector and mappings. An
iterator does not resample the latest state on each element. A live operation
checks replacement around view acquisition/use and reports `files_replaced`
before returning data from an incarnation known to be superseded. Old buffers
already returned by value remain ordinary caller-owned values. A fixed view's
logical historical guarantee does not override the explicit replacement signal.

A query started inside a transaction additionally retains the engine's immutable
copy of pending logical edits, schema and creations at that transaction revision.
Its cursor exposes the matching read-only result view, so Python result objects
read the state that selected them even after later edits, commit or rollback.
The transaction UUID/revision token is session-local and cannot be reopened as
durable history. `fixed()` still captures committed state only. Python flushes
dirty object edits before starting this query; shared performs no object-layer
filtering or second query evaluation.

Read-only opens map all bodies read-only. Mutable mapping access is scoped to
an active writer/finalization or provider-owned seal metadata update; sealed
body pages are never writable. No dying reader leaves a slot to clean up, and
no writer waits for readers. Cold attachment and first checksum verification
are explicitly separate from the warmed allocation-free store resolve path.

## Tests and requirement coverage

Shared owns the assembly/failure tests below. The main fast world uses real
catalog/journal/engine logic with MemoryFolder, MemoryLock, fixed boot/UUID
sources and mapped's exported `SegmentProtocol` byte-array test binding.
Mapping is deliberately not implemented by files in memory. The test binding
captures volatile/durable images and runs the same seal/trust protocol; actual
virtual mapping/protection behavior is tested separately on disk.

| Requirements | Design coverage | Acceptance to implement |
| --- | --- | --- |
| SHR-1, SHR-2 | Provider composition | Run unchanged core conformance and random model traces on shared and memory, including fixed views, keys, no-op commits, overlays and merges. Audit that shared has no duplicate model logic. |
| SHR-3 | Provider boundaries and test world | Recovery/creation scenarios run without OS calls; source/include checks show every file name/header from catalog and OS capability from files. |
| SHR-10, SHR-12 | Create/discover/open | Empty, single and several-database folders; explicit ID; all access modes; refused writes through read-only handles; interrupted creation at every stage. |
| SHR-11 | Source validation | Missing/corrupt required journal refuses by name; damaged/missing derived file rebuilds; wrong unit role and stale locators refuse. Include explicit full-audit versus targeted-open gate. |
| SHR-13 | Bounded fast path | Count metadata reads for a known trusted unit as history and unrelated segment count grow. Separately measure full discovery and first-use checksum work; do not label them constant. Literal cold-open requirement remains gated. |
| SHR-20, SHR-21 | Begin/exclusion | Same-process and separate-process contention refuses immediately; release on rollback, commit, exception and killed writer. |
| SHR-22, SHR-23 | Refresh/catch-up | Healthy begin reads zero journal record bytes; stale mark replays only needed committed suffix; same unit current before new builder; unrelated units trigger no scans. |
| SHR-30, SHR-31 | Commit pipeline | Record exact prepare/apply/freeze/sync/publish ordering. Reader never sees candidate before durable callback success; successful return survives simulated power loss. |
| SHR-32 | Failure matrix | Failed commit sync poisons session even after successful cleanup; new open resolves committed/aborted outcome; other sessions on independent units proceed. |
| SHR-40, SHR-41 | Recovery | Crash after every write/sync/publication edge with durable bytes retained; vary possible unsynced page survival and tear order. Reopen yields exactly validated committed logical history, with readonly recovery gate explicit. |
| SHR-42 | Catch-up | Writer killed after durable journal but before publication; next writer applies once; repeated interruption leaves no duplicate history. |
| SHR-43, SHR-44 | Replacement | Interrupt preparation, old-root supersession, each install and activation; readers are named stale; every state is either usable or rebuildable from source history. |
| SHR-45 | Canonical comparison | Replay random frozen records into differently addressed spaces, varying failure/retry/hints/sealer timing; compare all canonical bodies and zero padding, not only query answers. |
| SHR-46 | Open disposition | Assert `as_found`, `brought_up_to_date` and `rebuilt` accurately; mixed requested-unit work returns the strongest action performed and per-unit details if exposed. |
| SHR-47 | Sealing/restart | Simulate changed boot, slow/failed sealer, multiple-segment transaction and crossing descriptor; retain only verified sealed bodies. One-segment bound is an explicit unsatisfied gate pending decision. |
| SHR-48 | Targeted repair | Damage each sealed body alone; reconstruct exact bytes/identity and retain healthy persistent bodies; crash in missing-name interval; replay span may exceed target body. |
| SHR-50, SHR-51, SHR-52 | Reader protocol | Assert no shared writes/locks; multiple processes see whole generations; fixed/iterator views stay stable; overlay parent changes require new read token. |
| SHR-53, SHR-54 | Replacement/lifetimes | Replace under live and fixed readers, name reopen on next operation; kill reader with held cursor and prove writer has no cleanup dependency. |
| SHR-60, SHR-61, SHR-62 | Unit isolation | Two roots/children commit in parallel processes; one unit damaged/idle does not block unrelated unit; allocations/journals/publication independent. |
| SHR-63 | Merge | Opposite-direction lock attempts never deadlock; either busy returns immediately; selection and full merge are one parent change; replay does not need live child. |
| SHR-64 | Child adoption | Kill before/after child prepare and parent durability; orphan child invisible; adopted missing journal refused; child history survives parent reopen. |
| SHR-70 | Record boundary | Decode journal using only journal/core; assert no derived segment/seal/pointer fields in model payload; rebuild with changed physical file placement. |

Disk/process tests run on macOS, Linux and Windows: writer kill at named
durability points, same/open-close/fork lock behavior as supported by each OS,
read-only fault checks, concurrent independent units, mapped publication and
rebuild under readers. A successful host run does not establish other platforms.
No such tests have run as part of documentation authoring.

The Python integration fixture also forks while a parent transaction holds its
lock: all inherited child handles refuse use, child cleanup never unlocks the
parent, and a fresh child session observes normal writer contention.

Pause a seal worker immediately before its header write, attempt replacement,
and assert the maintenance operation returns busy without mutation. Resume the
worker and retry; test the reciprocal interleaving too. Independent-copy tests
rebind retained immutable journal marks to new physical journal identities,
reject source-session runtime tickets, and detect subsequently divergent
history rather than treating shared stream identity as proof of equal contents.
Precreate segment S+1 while S is still written, create actual permitted
references, then close them in provider dependency order. Verify final
dependency receipts/closure digests, crash at each bank/seal sync, and show
that already closed consumer headers never need rewriting.

Use syntax-aware checks for all project sources, including inactive platform
test adapters, to enforce braced control-flow bodies and explicit platform
boundaries. Shared itself introduces no platform `#if` sections. Fault tests
include transaction and file-size exhaustion through narrow test quantities,
not only happy-path elapsed time.

## Implementation sequence and completion

1. Close the listed semantic gates with provider owners and user requirement
   decisions. Freeze opaque unit/locator/position/activation handshakes and
   deterministic-byte comparison rules; preserve existing scope boundaries.
2. Build traits bindings and the in-memory assembly world. Create one root,
   commit a simple record and pass core conformance against the unchanged
   engine before adding recovery optimizations.
3. Implement the journal prepare/durable/publish adapter and exhaustive commit
   failure matrix. Demonstrate apply-failure abandonment and poison/reopen.
4. Implement per-unit opening/catch-up, child adoption and ordered merge.
   Exercise independent unit concurrency and full read-version capture.
5. Implement staged rebuild/activation and targeted repair using the explicit
   provider state machine. Crash-test every transition before optimizing trust.
6. Add seal-aware restart and validated locator fast paths after their gates
   are resolved. Count reads/allocations and compare full canonical bodies.
7. Run real process tests on all three systems, then Python conformance over
   the shared factory and YIDL object smoke scenarios in gyldan-python.

Completion requires all nondeferred SHR requirements to have accepted
interpretations and passing tests, canonical replay equality, working process
failure recovery and the native Python path. A complete design document is not
evidence that unresolved requirements or implementation tests have passed.

## Integration decisions and remaining gates

| Question | Proposed decision and exact limit | Owner / closing evidence |
| --- | --- | --- |
| Immediate sealing vs transaction reuse | Allow transaction-owned mutation in allocation-closed segments until finalization, then freeze. Clarify GEN-90/91 rather than silently overriding them. | Generations/store/mapped/shared; copy A, rollover, change A again, abort and retry. |
| One-segment recovery vs asynchronous seal | Replace SHR-47's strict bound with verified-prefix plus unsealed-suffix/crossing-transaction work, or explicitly authorize a proven bounded sealing/backpressure protocol. | User requirement decision with mapped/shared; slow sealer and large transaction crash fixtures. |
| Bounded open vs exhaustive discovery/integrity | “Opening a known trusted unit through a validated locator is bounded, excluding full discovery/audit, cold mapping and checksum verification.” Full folder-only discovery remains proportional. This qualifies SHR-13 and the scope of SHR-11. | Catalog/journal/shared; read counters with cold and warm cases separated. |
| Readonly open requiring repair | Propose named `recovery_required` and writable recovery then retry. Alternatively develop and prove private lock-free replay; no current claim that both unconditional SHR-40 and SHR-50 hold. | Core/shared/Python; readonly reboot/torn-tail fixtures. |
| Journal checkpoint certainty | Consume only positions the journal validates; end-slot checksum alone is not proof of all transaction chunks. Cost is checkpoint suffix work, not automatically constant. | Journal/files/shared; reordered surviving writes and damaged-slot equivalence to full scan. |
| Staged replacement primitive | Catalog/files must expose prepared file tickets and mapped activation metadata with recoverable supersession ordering. No source implementation is assumed from illustrative signatures. | Catalog/files/mapped/shared; every activation crash point and same-identity sealed repair. |
| First-use lazy mapping | Cold provider attachment may allocate/map; hot store reads must not. Agree explicit prepare boundary so GEN/STORE cost promises are not falsely universal. | Generations/mapped/engine/shared; first other-process read test. |
| Background preparation capacity | MAP-20 cannot guarantee unlimited commits never wait with finite prepared capacity. Choose an explicit reservation/resource policy without arbitrary transaction cap. | Mapped/shared; exhausted precreation queue and failed allocation. |

These are documented integration findings, not permission to edit dependencies
or requirements. API names can be negotiated during implementation; unresolved
semantic contradictions cannot be hidden behind provisional names.

## Design rationale

Immutable publication separates private construction from reader visibility.
The journal becomes durable before that publication, so the same committed
record can recover a process that dies between the two steps. Per-unit locks,
journals and publication words allow unrelated units to advance independently;
ordered multiple-unit exclusion supplies the stronger coordination a merge
requires.

An opaque journal position limits refresh to the prefix not yet represented
by the working copy. Complete logical records include creation order so replay
does not depend on current process state. A captured ancestry vector makes
multi-call and overlay reads coherent; sampling a new generation on every
individual property access cannot provide that guarantee.

OS-backed UUID generation, handle-owned locks, checksummed seals and explicit
boot trust are distinct provider contracts. None substitutes for another, and
their composition must pass the crash, process and platform tests above. The
[shared design rationale](../../dev-docs/DESIGN_RATIONALE.md) states these
invariants across the repository boundaries.

The first build retains complete journals; snapshot-file truncation remains
deferred.
