# gyldan-shared design

Status: 17 November 2026. Proposed implementation design, not an implementation
or a claim that runtime tests have passed. [REQUIREMENTS.md](REQUIREMENTS.md)
is authoritative. [Integration handshakes](#integration-decisions-and-remaining-gates)
identify implementation evidence still needed; this document does not claim
that those protocols or their tests have been implemented.

[Implementation decisions](IMPLEMENTATION_DECISIONS.md) record the accepted
bootstrap change, native journal coordinates, alternating transaction heads,
and the coordinated Engine/Mapped boundaries. They supersede older alternatives
below while those sections are reconciled with the implemented public APIs.

## Responsibility and scope

This repository assembles the shared-file database from the unchanged engine,
mapped segment space, journal, catalog and OS services. It owns unit lifecycle,
writer exclusion, durability ordering, recovery, rebuild, physical replacement
and the adaptation of those capabilities to the engine's model interface.
It does not implement model operations a second time.

Production dependencies are exactly gyldan-engine, gyldan-core, gyldan-generations, gyldan-mapped,
gyldan-journal, gyldan-catalog, gyldan-files and gyldan-base. They provide the
contracts below; access to their implementation dependencies does not authorize
a new direct production dependency. Tests additionally use GoogleTest,
gyldan-testing and the exported core conformance suite. Python binding and YIDL
behavior belongs to gyldan-python, which consumes this factory through core.

An implementation agent may add this member's headers, tests, local build
metadata and documents; implementation is now authorized. Dependency API work
is coordinated with its owning Engine and Mapped agents. Workspace structural
changes remain managed by GWZ.
Reclamation of used segment space, journal truncation by snapshot files, distributed machines,
replication and migration/index features deferred by the model are not added.
Oversized objects/larger-segment creation and sealed-file EOF truncation are
also outside the first build; their future work is kept in
[Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).
The required model/API, query, durability and recovery behavior remains in scope.

## Provider contracts

Provider definitions are authoritative; the names in this document are
proposed handshakes, not a second definition of their bytes.

| Provider | Contract consumed here |
| --- | --- |
| [Core](../../gyldan-core/dev-docs/DESIGN.md) | Abstract storage/handle values, typed model operations and errors, complete versioned logical records, immutable read-version tokens and conformance. |
| [Engine](../../gyldan-engine/dev-docs/DESIGN.md) | Read/build/apply and facade templates; deterministic application of records and commit decisions; no-op detection; injected exclusion, view, child-preparation, durability and publication callbacks. |
| [Generations](../../gyldan-generations/dev-docs/REQUIREMENTS.md) | Segment-space concepts, deterministic allocation, publication-time sealing and seal generation numbers. |
| [Mapped](../../gyldan-mapped/dev-docs/DESIGN.md) | Per-unit segment space and control publication, trust/seal checks, replacement notification and fallible first-demand segment attachment before dereference. |
| [Journal](../../gyldan-journal/dev-docs/DESIGN.md) | Streaming opaque records and commit bodies, durable end positions and transaction UUIDs, committed iteration, torn-tail repair under caller-held writer exclusion, named unknown outcomes. |
| [Catalog](../../gyldan-catalog/dev-docs/DESIGN.md) | Common headers, role/owner identities, exact file names, staged creation, per-unit lock names, folder discovery and diagnostics. |
| [Files](../../gyldan-files/dev-docs/DESIGN.md) | RAII nonwaiting lock, physical identity, folder/file operations, durable synchronization, OS entropy/boot identity; disk and fault-injected memory bindings. |
| [Base](../../gyldan-base/dev-docs/DESIGN.md) | Semantic quantities, canonical UUID, bytes, checksums, stored-field admissibility and named damage errors. |

Shared never calls an OS API directly, parses a journal frame, restates a common
header, or chooses an engine key/index layout. It translates failures at its
assembly boundary without destroying their named reason and context.

Under SHR-3 and CAT-23, shared supplies each catalogue instance with the
journal-header reader from journal and the segment/root readers from mapped.
Catalogue uses their lifetime and recorded CRC-32C observations for reporting
and logical parent-handle checks. Shared wires these collaborators together; private
header interpretation and body verification stay in their owning libraries.
Each catalogue owns its reader configuration, with no global registry.

## Internal modules and ownership

All orchestration is header templates over one traits binding; the disk
configuration chooses existing provider types. No conditional compilation is
needed here. Proposed modules are:

| Module | Ownership |
| --- | --- |
| `database.h` | Create/open/list factories, access mode and returned open disposition. |
| `session.h` | Folder/open identity, retained provider handles, health state and unit registry. |
| `unit.h` | One logical unit's catalog roles, journal, mapped space, publication and lock lease. |
| `journal_adapter.h` | Engine streaming-record and durability seams, prior durable marks and own transaction identities. |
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
error rather than a dangling mapping. Commit I/O failure or unknown outcome
makes the session and its handles permanently stale. Existing objects and
views retain the backing memory, mappings and read state required by core's
retention contract; failure teardown must not leave a dangling retained view.
This supports reads beyond wrapper-cached values without claiming that pending
edits are published, durable or current in a later open.

After journal failure cleanup and writable-lease obligations finish, the
stale session releases its unit writer locks and the shared database-open
lock that would block a rebuild. Only read-view and mapping ownership remains.
Engine retains the captured base and pending delta under CORE-143; shared
keeps their backing storage alive without retaining writing capability.
Keeping old objects readable therefore does not obstruct a fresh session's
recovery. Stale reads resolve through those retained snapshots, not through
the root/publication that a fresh session may replace. They remain readable
after that rebuild without claiming to show the current database. The stale
session performs no repair or reactivation.

Opening another handle, starting a transaction and every mutation through the
stale session or its handles refuse with `StateError` reason
`stale_after_io_failure`. A fresh open creates a separate usable session; it
never revives or rebinds the old objects. Explicit close retains its existing
closed-session semantics. Other sessions writing unrelated units need not stop.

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

Every owned file carries the same immutable logical database UUID, handle/unit
UUID and list of direct parent handle UUIDs. The root has no parents and may
use the database UUID as its handle UUID. A first-build child has one parent;
multiple-parent inheritance is deferred without changing the list-shaped
header representation. Parents remain in the same logical database, and
self-parenting or indirect cycles are refused. Catalogue validates these
header relationships; shared also checks them against committed creation
records and the engine's immutable ancestry. Physical segment references do
not become common-header edges.

Catalogue names locks for the database and unit identities, with the database
stem supplied for new files; a replaceable root-file UUID does not determine
the lock's identity. A folder/open namespace is part of all
runtime identity comparisons; independent copies in different folders are not
combined even though all their persisted database, unit and file UUIDs are
unchanged. The runtime identity representation remains open; opening a copy
requires no persisted identity rewrite or adoption pass.

## States and durable authority

The session states are `opening`, `healthy`, `stale_after_io_failure`,
`replaced` and `closed`. A stale session retains readable views but cannot
return to healthy; only a separate fresh session can proceed after recovery.
Each unit can additionally be `needs_catch_up`, `needs_rebuild` or
`repairing`. The provider's observable `Availability {ready, rebuilding}`
guards capture of current state, independently of trust and the sticky
physical `Standing::replaced` state. These are storage states, not new model
values. A private replay candidate can publish internally while remaining
unavailable to normal opens and reads.

The journal is the authority for model history. A mapped generation is a
derived application of a validated journal prefix. Its immutable engine roots
include a journal-owned opaque position and the record/application format
version needed to interpret them. Journal bytes contain logical model values,
assigned identities and creation/merge order; they contain no segment numbers,
allocation offsets, seal state or mapped roots.

The current publication word and its mutable boot/replacement state are outside
segments. A valid body seal establishes durable body integrity only after its
checksum is checked; a catalog report merely declaring a CRC-32C does not do
that check. Boot identity permits a same-boot working-copy trust policy but
does not prove absence of arbitrary I/O corruption or same-boot storage loss.
Observed corruption always invalidates the affected copy.

Each published state representing a journaled change keeps the prior durable mark, including its
last committed transaction UUID, plus the UUID of this state's own journal
transaction (ENG-33/36). It does not predict or store its own future endpoint.
The adapter compares that identity pair with the journal's checked durable end
without reading records on the healthy path. Before catch-up it validates the
prior transaction at the mark and the state's own transaction immediately
after it (SHR-82); a changed number or byte offset alone is not identity.

An independent copied folder retains every persisted database, unit and file
UUID, including mutable files' FileIds and saved positions. Runtime readers
and writers bind to the opened location and its physical files. Matching
persisted UUIDs do not merge two runtime instances. A diverged journal that
does not bear out the state's recorded identities refuses; no cryptographic
prefix hash or historical UUID registry is introduced. An ordinary copy
needs normal validation and recovery, with no UUID rewrite, adoption pass or
old-to-new mapping. The opaque position codec belongs to journal; the runtime
instance token representation remains open.

Every successful changed commit advances one unit's local change sequence.
Read-version identity is the complete immutable ancestry vector defined by
core. Neither a scalar change number nor a physical file UUID is a substitute
for that vector.

## Create, discover and open

### Creating a database or root unit

The create factory reserves the root unit's UUID and files, but does not
choose its model label. The first `get_handle(name)` on the new database
creates and names the root through the engine (CORE-24, ENG-81); a later
different name refuses with a key error. The symbolic database stem names
files and is independent of that root label.

1. Read the current boot identity and validate the configured segment size
   before making anything; use generations' allowed sizes and default,
   adding no shared limit. Obtain database/unit/file UUIDs through the injected
   source. Take the caller's symbolic database stem and give it to the
   catalogue for the root-handle journal and every related file. Prepare
   catalogue-owned roles and filenames; shared does not build suffixes or
   type extensions. The symbolic database name is separate from the model's
   root-handle label. Exact filename grammar remains a catalogue decision.
2. Make the `.gyldan` folder and missing ancestors durably through files.
   Acquire the catalog-designated creation/root-unit lock without waiting.
   Staged no-replace installation remains the final protection against two
   simultaneous creators.
3. Create the root journal through catalogue and make it durable before
   creating any other database file. Give it core's record-encoding version
   once in its kind header. Then prepare the derived working copy under the
   root unit's lock, with empty logical ancestry in every header.
4. Prepare the empty initial working state and record the current boot even
   when no further state is published. Make journal names and required
   directories durable before returning the first commit. An interrupted
   creation lists no database or a database that opens empty; a concurrent
   opener refuses or sees the completed creation, never repairs a creation
   still running.
5. Return a healthy core
   storage. Failed preparation retains no usable caller handle. Leftovers are
   classified by catalog and cleaned by shared through files, not by catalog
   silently deleting evidence.

The later first root request takes the root unit lock, refreshes its journal,
and asks the engine to create the root using the UUID already reserved. The
root lifecycle record and the ordinary transaction creating built-in concepts
and definitions precede every user instance change, as ENG-80 requires.
They pass through the same build/durable/publish path; a read-only first root
request refuses before locking. Built-in transaction numbering remains core's
existing decision. Replay creates only what those records contain, with no
shared-only schema bootstrap or implicit additions from the current code.

### Directory inventory and database selection

Every database open first asks the catalogue to scan all files in the
database directory and build its inventory. This is required even for an
explicit symbolic stem, root-journal filename or database UUID, and even if
the working copy is trusted or an earlier open cached an inventory. The
inventory records recognised file UUIDs, database UUIDs, owning units/handles,
roles, relationships and catalogue diagnostics. A selector chooses from that
inventory; it does not reduce the required scan.

The catalogue handles temporary names, unrelated files, damaged headers,
I/O failures and changes during directory enumeration by its existing rules.
Common headers are interpreted there; shared supplies the kind owners' bounded
header readers. The scan performs neither journal-record replay nor a body
checksum audit. It takes no new writer lock and changes no files. Inventory
observations do not replace the existing creation/replacement checks when
shared uses the selected files under their normal concurrency rules.

`list(folder)` reports each database's symbolic stem, root-handle journal
filename and database UUID with its diagnostics. The common header identifies
the root-handle journal role; child journals and mapped root files do not
create extra database choices. Two root journals claiming one database are a
conflict rather than separate selectable entries.

Folder-only `open` selects the sole database, reports `no_database` for none,
and reports `several_databases` for several. It never chooses the first entry.
A symbolic selector supplies a root-journal filename or its stem; the
catalogue resolves it and validates the selected journal's header and role.
The existing explicit `DatabaseId` route may also be used. Names select a
database; headers and UUID relationships determine its files.

The symbolic selector is a proposed typed value so a caller need not supply
an internal journal implementation or construct a derived filename. Its
spelling and the precise suffix grammar remain proposed. After the mandatory
inventory, shared may use its validated file entries or locators for direct
lookup. Validate database, root-handle journal role, file identity, format and
current incarnation before use. Neither a direct filename nor a cache,
locator hint or manifest substitutes for the initial scan or makes a damaged
or missing journal acceptable.

Opening cost includes directory enumeration, header reads and catalogue
relationship checks, and therefore grows with the entries and metadata
examined. Loading a handle additionally maps every existing segment file in
its selected active working set. Those mappings, journal validation, replay
and body verification have separate costs; initial mapping does not imply
reading every body page, checking every body checksum or replaying unrelated
journals.

### Opening one requested unit

1. Read the boot identity and validate options before mutation. A read-only
   open ignores segment size; a writable open rejects an invalid size using
   core's value error. Use the required inventory to resolve catalogue
   identity and logical parent-handle relationships. Cross-check the trusted
   published creation state, and validate required committed creation history
   when journal recovery is performed. Read-only opening reads no records.
   Unknown supported-kind major format, wrong database, conflicting journal
   role, duplicate file UUID or missing required journal is a named refusal.
   Missing, damaged or conflicting derived roles require reconstruction as
   SHR-80 specifies. Catalog diagnoses headers; journal/mapped own bodies.
2. Open the unit's journal and control metadata through their providers. Read
   the current boot identity and acquire the publication descriptor once.
3. Validate the working copy's identity, format/configuration, replacement
   marker, generation bounds and recorded journal position. Check sealed
   bodies on first use after restart. Map all existing segment files in this
   unit's selected active working set before returning its usable handle.
   This does not map unrelated handles or databases and adds no broader
   ancestor-loading policy. Existing required ancestor access keeps its
   own rules. Initial mapping does not itself add a body audit or replay;
   a mapped body that still requires MAP-41 validation is checked before
   its pointer is exposed for use.
   A normal/live capture checks availability and incarnation before and after
   capturing every required unit's publication. If a required unit is
   rebuilding, refuse as `rebuilding`; missing or damaged control follows the
   existing named refusal. Never choose an intermediate candidate.
4. With writer authority, if the trusted copy and journal's checked durable
   end agree, return `as_found`. An open that takes no unit lock returns
   `as_published`, reads no journal records and exposes only trusted ready
   published state. This includes a healthy writable open while another
   writer holds that unit's lock.
   Compare admitted journal identities along the requested unit's lineage
   with the Catalog observations before accepting the working copy. The
   comparison uses inventoried headers and physical identities. During
   normal admission and catch-up, a missing observed name on reopen allows
   one fresh Catalog scan per admission. The retry requires the same name
   and physical file. Confirmed absence reports `journal_missing`, and an
   observed replacement reports `files_replaced`. Either refusal retires
   the session when the affected journal was already admitted (SHR-66).
   The directory/header scan has already completed. Established prefix trust
   may avoid rereading journal history, and the inventory does not require
   reading every segment body. Those separate trust rules do not exempt this
   open from its inventory cost.
5. If the copy is sound but behind, a writable opener takes the unit lock,
   reassesses state, and applies missing committed transactions before return;
   return `brought_up_to_date`. If untrusted, prepare and activate a rebuild;
   return `rebuilt`.

Opening the database opens its root unit. A child's unit opens lazily on the
first call through that child, and the same trust and recovery rules apply
then. Published parent relationships make a new child discoverable to other
open sessions without reopening the database. Open disposition is reported
for each opened unit; the factory's scalar result describes the root unit.
Initial admission captures the selected active working set's segment membership
and maps every existing member, then rechecks availability and incarnation
before exposing the handle. Files created after that capture follow the
later-growth path; loading does not chase concurrent append indefinitely or
advance a captured view to include newer segments.
This admission establishes the files and their mappings; required first-use
body checks can remain pending until access. It does not mean every mapped
body has already been verified.
An I/O or named admission failure returns no usable partial handle and safely
releases resources owned only by that attempt; existing views and mappings
held by other handles remain valid. Availability and incarnation validation
still guard the admitted working set during concurrent growth or replacement.
Segments created later by another open or process use the dynamic attachment
path when an already-open session needs them.
Listing and opening a missing directory create nothing. Validate all checks
possible without mutation first. A refused open removes or replaces nothing;
the only allowed retained progress is committed catch-up before a later
unapplicable record (SHR-17/81).

Recovery affects only units required for the requested operation and their
actually referenced ancestors. An unused sibling does not delay a unit's
recovery. Its file headers still appear in every open's directory inventory.
Comparing model child relationships with catalogue roles or verifying journal
records and segment bodies is separate from inventory construction; the scan
does not claim to prove those model/body facts. Required unit recovery and
the dependency rules of SHR-11 and SHR-61 remain unchanged.

Catalogue findings retain their required scope. A journal problem refuses its
unit and units that read through it, while damage confined to derived files
requests reconstruction. Duplicate file UUIDs, unsupported major formats and
invalid logical ancestry refuse. A second name for a still-writable file
refuses writable opening unless it is its own creation leftover. A name/header
mismatch uses the header; an unknown file kind is passed over. Prepared child
files are not adopted until committed parent history names that child. Neither
unrelated directory contents nor an unused sibling's journal failure expands
recovery into a database-wide replay. Refusals preserve the named reason and
relevant unit, file and journal position instead of parsing error text.

### Read-only opening when repair is needed

A read-only session retains the shared format lock through its native session.
It opens the existing lock file with read access; if the file is absent the
open refuses as `not_trusted` without creating it. It then performs the required
catalogue header inventory, including journal header metadata. Under SHR-55/56
it gives the last published state when
trusted, or refuses by the existing named reason when repair is needed.
A writable opener performs recovery before the read-only caller retries.
There is no private replay or repair inside the read-only open.

A live read uses the session's existing format lease and samples availability
and the monotone incarnation identity around view capture. A read that
successfully captured a ready immutable view before rebuilding began may
finish that view; subsequent current-state captures refuse. Retained stale
snapshots use their pinned state under SHR-100 and do not consult the
rebuilding current root. This provides a capture boundary without reader
tracking or retroactive cancellation.

## Writer transaction and publication

### Begin and refresh

1. Refuse a fixed/closed/read-only/replaced/stale handle before mutation.
   Also refuse if any unit required by this operation is rebuilding.
2. Obtain the target unit's RAII writer lock nonblockingly. Translate lock busy
   to `core::WriterBusy`; release any partial resources on refusal.
3. Recheck required-unit availability, incarnation and publication after
   acquiring the lock. A rebuilding state refuses as `rebuilding`; a stale
   open is refused and never writes through a replaced mapping.
4. Give the segment space the ready publication's allocation mark and ask it
   to refresh seals before any write (SHR-96). Completed segments below that
   frontier become read-only even if another process has not yet written a
   valid durable seal. The proposed `refresh_seals(published_mark)` reads
   mutable seal metadata through `File.read`; it does not infer durability
   from the frontier or file permissions. Compare the published
   state's prior durable mark and own transaction UUID with the journal's
   checked durable end. In this shared profile only one transaction is active
   in the unit journal. Agreement needs no journal-record read. A mismatch
   invokes validation under SHR-82 and catch-up before new model work;
   physical length alone does not establish agreement.
5. Capture the complete read-version vector used by this transaction and let
   the engine create its private builder. Parent overlay units may advance
   independently; this builder continues to use its captured view. The unit
   lock protects this unit, not every ancestor.

There is no journal scan merely because another unrelated unit published.
The general journal supports interleaved transactions; this assembly deliberately
uses its simpler one-active-transaction-per-unit profile without narrowing the
library's public contract.

### Reusing writable files between transactions

A public read-write session can keep idle writable files for the root and
one direct overlay of that root. When a different eligible overlay publishes,
its files replace the previous overlay's idle files. Rotation therefore bounds
the extra writer mappings independently of the number of historical handles.
The active transaction and writer lease end as usual. Engine captures the
parent view again for every transaction, so a warm overlay can see new parent
data while fixed snapshots keep their original versions.

After taking a fresh exclusive unit lease, Shared consumes the cached files
once. It checks the working set's standing, availability and publication head,
the journal length and the last framed commit against the replay anchor. For
an overlay, it also reopens both journal names read-only and verifies their
physical identities and headers. If validation fails, normal admission decides
whether to recover, refuse the write or retire the session. A rollback or
no-change commit leaves the next transaction cold. Readers keep their own
mapping ownership.

The overlay optimization applies only to ordinary writes on an adopted,
single-parent overlay of the public root. Private recovery, borrowed writers,
creation, copy-on-write children, deeper ancestry and mixed parents continue
to use their existing paths.

### Changed commit

1. Before the first record, obtain the journal transaction UUID. Each
   successful mutation call immediately passes its record to the journal
   adapter; refused calls pass none. Journal buffers and writes records as
   its buffer fills. Records remain whole under JRN-39; shared adds no
   fragmentation or historical UUID duplicate scan.
2. At commit, the engine resolves no-op writes and fixes the commit body and
   creation order. If the transaction changed nothing, end its journal
   transaction as rollback, discard the builder and return the prior local
   change number. It publishes nothing and leaves no committed record;
   already-streamed record bytes need not disappear.
3. Apply the records and commit decisions through the deterministic engine
   path into unpublished space. Store the journal's prior durable mark and
   the change's own UUID with the new state. Allocation or apply failure
   abandons all candidate allocations and rolls back the journal transaction;
   the next transaction reuses the published allocation mark.
4. Finish roots, descriptor, the mapping preparation needed to build and
   publish this change, and boot recording before visibility. Complete that
   fallible preparation before making the journal durable; it does not
   pre-map unrelated units or segments another process may create later.
   Ending candidate mutation does not seal segments: an abandoned transaction
   leaves its allocation region reusable under GEN-95.
5. Ask the journal to make this transaction durable. It writes final records
   and commit chunk, syncs data, writes the alternate end-record slot, and
   syncs again. Report durable only after both syncs succeed. Preserve known
   not-durable versus unknown and the I/O failure cause exactly as SHR-75
   requires; publish neither failure result.
6. Publish through generations' release-store operation. Record the current
   boot before that store when required. Only after the store does generations
   request seals for completed segments, with this generation's number.
   Durable sealing is asynchronous and does not hold up commit. Prepare the
   return value before durability; returning success exposes the new local
   change and releases the unit lock.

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

Before releasing writer exclusion, shared ends transaction-owned mutable
capabilities. Only segments in generations' current writable allocation region
may retain writable mappings for reuse; absence of a durable seal does not
make a segment below the published frontier writable. Such mappings do not
authorize writes without the unit lock. On the next writer acquisition,
refresh frontier and seal observations before using them. If teardown
cannot end an actual outstanding mutable capability, retain exclusion until
safe teardown rather than exposing an unlocked writer. A failure after a
known durable result preserves that known committed outcome and requires
recovery; it does not become a rollback or authorize reusing committed space.

| Point / result | Publication | Session and recovery behavior |
| --- | --- | --- |
| Validation or allocation before making durable | Unchanged | Abandon candidate and roll back any streamed records; a known non-I/O failure permits a later fresh transaction. |
| Journal append failure, possibly partial | Unchanged | Stop journal writer and poison write capability; reopen validates/truncates according to journal rules. |
| Commit sync fails | Unchanged | Journal reports unknown and applies its stage-specific failure rules; shared returns `CommitOutcomeUnknown` with the handle UUID and transaction UUID. The session and every handle become stale: retain reads, refuse new handles, transactions and mutation as `stale_after_io_failure`. Successful permitted cleanup proves neither success nor noncommit. |
| Process dies before durable commit is established | Unchanged or lost candidate bytes | Reopen accepts only complete validated committed transactions; incomplete tail is ignored/repaired by journal policy. |
| Journal durable, process dies before publication | Old publication | Next writable recovery applies that exact committed record once. |
| Publication completed | New complete generation | Journal mark and state agree; returned success is durable. |
| Unexpected failure after known durable result | May remain old | Preserve transaction identity and known committed outcome, quarantine session and recover before reuse. No automatic retry or rollback; this is an invariant/activation failure, distinct from unknown sync outcome. |
| Body sync, seal write or seal sync fails after publication | New complete generation remains valid in current boot | Durable seal completion is not established; keep the body immutable and mapping read-only, report the background failure, and retain the journal as authority. Restart validates available evidence and may replay the unsealed suffix. No commit rollback or allocation reuse. |
| Filesystem read-only protection fails after the seal is valid and durable | Publication and durable seal unchanged | Report the background protection failure separately. Preserve the valid seal and immutable mapped body; retry only the additional protection under existing worker authority. Do not mark the seal incomplete, discard it, replay solely for this failure or undo the acknowledged commit. This is not a commit I/O failure and does not itself trigger SHR-100's stale-session transition. |
| Rebuild supersedes this incarnation | Old views retained physically | New current captures refuse `files_replaced`; fixed views retain SHR-58's choice, and stale snapshots remain readable under SHR-100. No invisible remap. |

No later successful sync is treated as proof of a previously failed commit.
Shared preserves the handle UUID and transaction UUID in the core-owned
unknown-outcome error. The handle is the branch-like unit whose journal
records this attempt; an attempted transaction is not a separate handle.
The same stale-session transition applies to any commit I/O failure, including
one for which noncommit is known. A known non-I/O refusal follows ordinary
transaction and rollback rules. An unrelated read I/O error is reported in its
normal form and does not itself trigger this transition. This includes an
I/O error while attaching a previously unmapped segment during a read; it
does not become a commit outcome or roll back the caller's transaction.

### Looking up an uncertain attempt

After reopening the same database location, the caller uses core's proposed
`Storage::transaction_outcome(handle_uuid, transaction_uuid)`. Shared resolves
the handle's journal within that opened database instance, then reads evidence
for the particular transaction. Persisted UUIDs shared with another copied
folder do not make that folder evidence for the original attempt. The runtime
instance representation remains open; this diagnostic adds no persisted ID.

The core-owned `TransactionOutcome` has a `TransactionStatus` of `committed`,
`not_committed` or `unknown`, and an optional local `ChangeNumber`. A validated
commit gives `committed`; a numbered model change supplies the number decoded
from its committed record. A lifecycle operation that has no local change
number returns `committed` with no number. Neither other status carries one.

`not_committed` requires sufficient evidence for this attempt. JRN-45 reports
only what its reader has read: absence from a partial span, damaged or missing
history and a still-live unfinished transaction cannot prove noncommit. When
the evidence is insufficient, the outcome remains `unknown`. Actual I/O and
format errors keep their named error behavior; they are never translated into
`not_committed`. The diagnostic can require a complete journal scan, and
shared adds neither a constant-time promise nor an unbounded in-process UUID
history.

This is a read-only lookup. Ordinary reopening performs any required recovery
before the call; the lookup itself changes no file or publication, replays no
record and starts no retry. An explicit lookup may read a journal on read-only
storage without changing SHR-56's header-only journal reads during opening.
Retrying is a new transaction with a fresh UUID. It can receive the original local change
number only if the first attempt is confirmed not committed and no intervening
numbered change on that handle consumed the number (CORE-142). No-change
transactions and unnumbered lifecycle operations consume none; lookup reserves
nothing. The retry uses the fresh reopened session, never the stale one.

## Recovery, replay and replacement

### Capacity retry within a write attempt

The native writer reuses successfully resolved intern IDs for exact encoded keys
within its write attempt. Its memo owns one entry per distinct key, and the
first successful resolution of each key remains in the private operation log.
When capacity requires a new mapped candidate, the writer replays that log
and verifies the resolved IDs before serving another cached result. An ID
mismatch closes the writer and abandons the candidate. Closing or aborting
the writer releases the memo.

### Catch-up of a sound copy

With the unit lock held, validate the journal against the state's prior mark
and own transaction UUID before applying anything. The state's own transaction
must be present immediately after that mark; skip it after validating it,
then apply later committed transactions in commit order. A shorter journal,
wrong UUID at either boundary, or reused local number is `journal_mismatch`;
leave the working copy unchanged. Required ancestor changes must also exist
before applying the dependent unit (SHR-83).

Initial state needs no fictitious transaction. An empty database before its
first root request, or an adopted child before its first own journal change,
uses the providers' initial/empty-state representation with no own-record UUID.
Validate the empty journal and, for a child, the committed parent creation
record and seed provenance. Begin replay at that journal's first transaction;
the ordinary prior/own-record checks apply once the unit has journaled state.
The optional/sentinel spelling is an engine/journal handshake, not permission
to append an extra bootstrap transaction or refuse a valid empty database.

Make all journal input durable before applying or replacing state (SHR-49).
A readable commit whose writer died before syncing is not yet durable evidence.
If sync fails, apply and replace nothing. Decode the known record version
through core, apply with the engine, take no new UUIDs and use the commit's
recorded no-op decisions and local change number. Ignore aborted/unfinished
transactions and optimization hints. Replay never appends records or changes
their encoding; unsupported encoding or unapplicable records refuse by name.

The mark and own-record UUID make recovery idempotent. After a death before
publication, restart from the old state's evidence and discard the unpublished
suffix; after publication, validate and skip the newly represented transaction.
A bad committed payload is damage, not permission to skip a commit. A sound
ready copy may continue serving its last published state during catch-up under
SHR-27/40; reconstruction of an untrusted copy uses the separate rebuild gate.

### Rebuild a unit

1. Acquire the existing database-open lock exclusively. When a derived
   header has an incompatible format, also take the format lock exclusively.
   Then acquire affected unit writer locks in stable identity order and their seal-job/maintenance
   leases in the same order. Healthy writable opens hold the database-open
   lock shared even while idle, so they exclude this rebuild. Stale sessions
   have released writing capabilities under SHR-100. All acquisition is
   nonwaiting. Release any partial set before mutation if one is busy.
   A read-only session's format lease excludes only incompatible-format
   rebuilds. Shared's
   scheduler supplies the same maintenance leases to sealers, which never
   acquire locks themselves or request writer locks, and cannot race
   replacement of a file they are sealing.
2. Under that authority, validate source history, committed creation ancestry
   and the fixed committed end for this attempt, then make journal input
   durable before changing the working copy. Missing/damaged source history
   refuses without replacing or removing anything. Mark each affected
   existing control `rebuilding` before candidate replay begins. Missing or damaged control remains
   unavailable by its existing trust rules; no new global marker file is
   needed. Missing/damaged derived files are reconstructible.
3. Choose the restart point required by SHR-47: retain verified sealed
   segments, resume from the transaction named by the newest valid seal, and
   preserve bytes that transaction already allocated in retained segments.
   With no valid retained prefix, rebuild from bootstrap. Reconstruct the
   descriptor, allocation mark and roots through the normal engine records.
4. Build replacement files beside the old set, reproducing logical database,
   owning unit and parent-list metadata. Candidate controls start
   `rebuilding`. Replay the required records with the original layout;
   intermediate candidate publications and boot metadata never make the
   candidate available to normal opens, live reads or transaction starts.
5. Finish replay to the chosen committed end and establish the final local
   change number for each affected handle. Validate complete roots, segment
   identities, ancestry, journal marks and required body checks. Prepare the
   final publication and boot state, then mark the old incarnation replaced
   before activating the new one through the mapped root protocol.
6. Install the complete candidate and publish its final descriptor/change
   state. The provider's final release transition `publish_ready` makes this
   complete incarnation available atomically to readers. No intermediate
   replay number is exposed as current. Only then downgrade the database-open
   lock to shared for the returning writable session. An interrupted or
   failed rebuild leaves the affected state unavailable for normal use; a
   later writable opener resumes or repeats recovery.

Staging tickets and activation metadata require a provider handshake with
catalog/files/mapped. Shared owns the state machine and decides cleanup; catalog
owns headers/names and files owns installation/removal primitives. Existing
catalog `create_file` spelling alone does not constitute an atomic multi-file
replacement protocol.

The coordinated mapped root-kind proposal uses validated redundant activation
slots containing unit identity, monotone incarnation number, predecessor root
FileId, `prepared`/`active`/`replaced` state and the checksum of the candidate
publication/replay mark. Before replay, the old control's availability becomes
`rebuilding`; prepare the new root as `prepared` and also `rebuilding`.
Once reconstruction is complete, sync the candidate, mark and sync the old
root `replaced`, then activate the new root with its final publication and
release `ready`. Ordinary intermediate publication hooks cannot clear
candidate unavailability.
Prepared files cannot win selection merely by being newer. A surviving active
replacement must have a validated predecessor chain; selection never sorts
random UUIDs to guess which is current. The publication word subsequently
advances normally inside that active incarnation.

Catalog reports overlapping roles and header identities without decoding root
bodies. Shared/mapped resolve a recognized activation chain. An old control
marked `rebuilding` cannot supply current reads even while its replacement is
only prepared. Old-replaced plus new-prepared requires writable recovery;
only a complete new-active, ready incarnation supplies current state. A failed
supersession sync does not proceed to activation. Invalid
or branching chains are named ambiguity requiring recovery, not silently
chosen. A catalog root hint accelerates locating the chain but is never its
authority. Retries under maintenance exclusion clean or reuse only recognized
unadopted replacement candidates. This replacement protocol is not an adoption
requirement for an ordinary copied folder.

Old mappings remain retained by existing local leases. New normal/live captures
observe rebuilding or replacement and refuse; already captured immutable
views and retained stale snapshots can finish or remain readable as specified.
No shared reader table, reader heartbeat, reference count or wait for reader
departure is required. After a successful writable open, its unit-lock holder
removes proved leftovers and replaced derived files under SHR-84; an opener
without that lock defers cleanup until its first acquisition. Never remove a
journal holding a frame, a lock file, a file still named by committed history
or valid retained header relationships, or anything not proved disposable.
A refused or read-only open performs no cleanup. Retained local leases keep
already captured readable state valid while filesystem cleanup follows files'
platform rules.

### Rebuilding one damaged sealed segment

Reconstruct its deterministic logical segment coordinates and bytes using the
same records/configuration. A transaction crossing the segment boundary may
need replay from its preceding complete generation, and temporary private replay
state may cover more than the damaged segment. SHR-48 can mean that only the
damaged persistent segment is replaced; it cannot by itself promise only that
segment's worth of computation.

Retain the repaired file's logical coordinates and FileId, and check the
reconstructed contents against its recorded seal checksum when available.
Replay uses the unit's fixed configured capacity. An exact repair or copy
preserves that capacity, used bytes and required identity, and the resulting
segment file retains its full physical size. A shorter sealed-file form is
not part of the first-build format. Repair creates a separate replacement;
it does not resize the finished source.
This is kind-owned body verification, not a common-header file dependency.
Use the same affected-state availability gate while preparing the repaired bytes,
supersede the old root, remove the damaged canonical name through files using
catalog's validated name, and install the prepared same-identity repair without
overwriting an existing name. Another creator winning installation must be
verified, not blindly accepted. A crash in the missing-name interval is safe
because a missing derived segment causes rebuild. Mutable root/control files
receive new FileIds; logical unit and segment identities remain stable.

A finished segment's filesystem read-only protection does not require repair
in place. Shared prepares a separate replacement and delegates removal and
installation to files under the existing writer/maintenance authority.
Platform-required metadata handling for removal belongs to files; it never
authorizes an in-place body edit or a writable remapping of the finished
segment. If removal or installation fails, keep the affected state unavailable
and preserve its recovery evidence for another attempt.

### Deterministic comparison boundary

Compare canonical content through each used extent: object bytes, serialized
references, descriptor/root bytes, alignment gaps and required padding at the
same logical coordinates. Preserve the original logical segment capacity for
deterministic allocation and replay. Every first-build segment retains its
full configured physical capacity; the frozen used extent defines the content
checksum and the canonical used-byte comparison. Record application order, allocation sizes, segment/body layout
and format version are fixed. Wall time, scheduling, hash iteration, virtual
addresses, replay hints and OS entropy do not influence this content.

Boot/replacement state, mapping bases, OS locks, physical FileIds for newly
created mutable containers, and asynchronous seal progress are external
control metadata. They must be compared by their own identity/protocol rules,
not used to excuse unequal engine bodies. This interpretation of SHR-45 is
explicit: requiring every physical byte including a new boot identity to match
would contradict recording a different boot.

## Sealing lifecycle and restart

GEN-90 through GEN-96 fix the lifecycle. Allocation rollover does not seal a
segment: the open transaction may still update or rewind into the segments it
allocated. Abandonment leaves them reusable at the published allocation mark.
After the release store publishes a new descriptor, generations asks the
space to seal every completed segment below that descriptor's allocation
mark, supplying the publishing generation number. Published sealed bytes are
never written again; a failed publication seals nothing.

Mapped immediately reports a requested logical seal and makes the whole
mapping read-only. Its asynchronous worker retains the existing file handle
and completes this ordered protocol under the existing seal-job authority:

1. Keep the segment body immutable and make its contents durable through the
   mapping's body-sync operation.
2. Write the bounded kind-header seal through `File.write_at`, with the body's
   CRC-32C, the sealing generation and the seal record's own CRC-32C. Neither
   the common header nor the body is changed.
3. Call `File.sync` to make the seal durable.
4. Apply files' filesystem read-only protection as an additional guard and
   statement of intent.

No writable header alias or temporarily writable whole mapping is needed.
Mutable seal metadata is read through `File.read`, not through a retained
mapped C++ object while the worker may update it. Filesystem protection proves
neither checksum validity nor durability and does not cache validation.
Failure in the final permission step preserves an already valid durable seal;
it is distinct from failure to complete the seal itself.

### First-build segment capacity

Every segment of a unit uses its fixed configured size. An allocation that
cannot fit is refused by generations before allocator state or segment files
change; shared does not request a dedicated larger segment or invent a
fallback representation. Ordinary failure/rollback handling remains in force.
Sealed files retain their full physical capacity, with the frozen used extent
still determining the content checksum. No segment is resized while mapped.

Oversized objects/larger segments and sealed-file EOF truncation are deferred
in [Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).
The first build has no trim queue, trim exclusion proof or shorter sealed-file
representation to implement. Lock-free readers and retained views keep their
existing behavior. This does not defer journal recovery truncation, which
continues under the journal's existing acknowledged-commit protections.

### Asynchronous progress and restart

This work remains asynchronous and does not hold up commits. Shared retains
the existing worker/maintenance exclusion and lock order. On every new
writer-lock acquisition, it supplies the published allocation frontier so
mapped can protect all logically sealed segments, including those whose seal
records are pending. Cold attachment follows the same logical frontier.
After reboot, a lost or invalid seal provides no durable sealed prefix for
that segment; it does not authorize writing the old finished body in place.
Recovery rebuilds the required state, and header reporting alone never
substitutes for body verification.

On restart, validate and retain sealed segments and resume journal replay at
the transaction identified by the newest valid seal (SHR-47). Deterministic
allocation preserves the bytes that transaction already placed in retained
sealed segments without rewriting them, and reconstructs its unsealed suffix
and later transactions. The work follows the journal since that seal; it is
not restricted to one segment. A slow sealer or a transaction crossing several
segments can enlarge the suffix without changing the correctness rule.

Common headers contain immutable logical database, owner and parent-handle
identity, known when a file is created. Same-tier references may point in
either direction without adding physical-file edges or requiring another
file's later checksum. Kind-owned seals may subsequently report closed body
integrity without changing the common header. Logical ancestry checks,
body verification and kind-specific replacement chains remain separate.

Mapped owns advance preparation of the next segment under MAP-20. Shared
uses the unit's fixed configured size and generations' allocation rules.
A single allocation that cannot fit is refused before allocator/file mutation;
no dedicated larger segment is requested. Preparing enough fixed-size segments
remains an implementation handshake, not a new total transaction-size cap or
alternate layout. Publication-time sealing and SHR-47's restart contract
remain required.

## Child handles and merges

Administrative root/child creation, close and merge operations own their
atomic commits and use core/engine's state checks. Closing with an open
transaction refuses; repeated close is idempotent. A closed child remains
readable but cannot start a transaction, create a child or participate in a
merge in either direction (CORE-27, ENG-84). Whether child creation is allowed
while its parent has an open transaction remains core's existing decision;
shared does not settle it by adding a stricter blanket rule.

### Child creation

Shared obtains the child UUID before creating its files and passes it to the
engine; the engine draws no handle UUID. Hold both the parent and new child
unit locks, using stable identity order and releasing a partial set on any
busy refusal. Shared prepares the child's catalogue roles and immutable
single-parent list, makes its journal and name durable before writing its
creation record to the parent's journal, then prepares the child's initial
working state through the engine. The journal precedes any working-copy
file. The parent's lifecycle record contains the child UUID, mode, parent
list and pinned ancestry provenance; no physical filename or segment layout.

Shared retains the selected database's symbolic stem and supplies it to the
catalogue when later units or replacement files are created. Their names use
that same stem with catalogue-defined distinguishing suffixes and extensions.
The stem does not replace database or unit UUID validation.

Parent journal durability is the authority adopting the child. A crash before
that point may leave an unadopted prepared child, which shared diagnoses and
may later clean; it does not appear in `children()`. A crash after it must find
the prepared child journal, or refuse `journal_missing`. The child can rebuild
its working copy independently. Publishing the parent makes the child visible
through the normal engine relationship state. An existing child journal with
matching UUID but wrong database, role, parent list or seed is not accepted
as a retry. Header ownership alone never adopts an uncommitted prepared child.

For a COW child the seed view is fixed forever. An overlay resolves its parent
live when capturing a read view, while keeping the underlying generation link
immutable. Parent data needed by the child must remain retainable, trusted
and available for new captures; pinned snapshots retain their recorded state.
No additional parent seal-completion rule or global writer lock is introduced.

Root creation, child creation and closing each journal and publish their own
lifecycle transaction but consume no handle-local change number. Repeated
close publishes nothing. Numbered model commits and merges use the target
unit's next number; records naming ancestor state carry handle UUID/change
pairs, never a database-wide scalar.

### Merge

Resolve source/parent identities, reject invalid ancestry, then acquire both
unit locks in lexicographic `(database identity, unit UUID)` order. Acquisition
never waits; if either is busy, release acquired locks and return `WriterBusy`.
Recheck availability and incarnation, bring required units current, and capture the source and
parent view after exclusions are held.

Engine computes the full or selected merge, including resolved creations,
removals and ordering. Record those effects in one parent commit; replay does
not query the source child. No child state needs publication for a merge, so
there is no distributed two-journal commit protocol. A repeated user request is
a new logical request, not silently deduplicated by a process-wide UUID table.
Close behavior and optional selection semantics follow core/engine conformance.

## Reader behavior and lifetime

Live operations acquire an immutable published view only while all required
units are ready. Sample availability, standing and the same control incarnation
before and after capture; a replaced incarnation cannot become ready again
and a fresh incarnation cannot pass as the old one. A rebuilding observation
refuses by name instead of retrying into an intermediate candidate. For overlays, core's
validated double-collection protocol captures all mutable ancestors and retries
if any monotone publication identity changed. COW edges use their recorded
fixed state. The accepted vector existed during a common stable interval;
readers write no shared state and acquire no file lock. This is lock-free
coordination, not a promise of wait-free completion under perpetual writes.

Each cursor and fixed handle retains its captured vector and mappings. An
iterator does not resample the latest state on each element. A live operation
checks replacement around view acquisition/use and reports `files_replaced`
for a new current capture from an incarnation known to be superseded. A read
that captured a ready immutable view before rebuilding can finish at that
capture point. Retained stale views use their captured state without
recapturing the live control. Old buffers
already returned by value remain ordinary caller-owned values. A fixed view's
logical historical guarantee permits its original state or a named replacement
refusal under SHR-58; it never reads the replacement's bytes as its own state.

Normal native commit views share the unit's stable reader context. While the
writer still holds exclusion, Generations supplies the prepared candidate to
its pre-publication hook. Shared binds that candidate's checkpoint to the
same-incarnation reader and prepares the immutable Engine view before invoking
the journal durability hook. It exposes that view only after successful
publication. Retained history therefore pins its captured roots and the shared
reader, rather than a separate set of mapping tables and segment allocation
indexes for every committed writer. Reader preparation failure precedes
durability and visibility. Recovery-only private spaces retain their existing
checkpoint/provenance-specific view ownership.
If candidate preparation or its durability hook fails, retire that reader from
future live captures: its holder indexes may include unpublished allocations
whose bytes a later writer reuses differently. Already captured older views
retain their reader and immutable published prefix. The next live capture
opens a fresh reader; successful commits continue sharing the current reader.

A query started inside a transaction additionally retains the engine's immutable
copy of pending logical edits, schema and creations at that transaction revision.
Its cursor preserves matching state and supplies complete instance/concept and
schema metadata through CORE-122/146 and ENG-69. Matching and class-schema
views are explicit; transaction classes use their starting committed schema.
Python wraps results in the original ObjectHandle's canonical registry and
retains its normal later-read rules, without permanently rebinding objects to
a query snapshot. The transaction UUID/revision token is session-local and
cannot be reopened as durable history. `fixed()` captures committed state only. Python flushes
dirty object edits before starting this query; shared performs no object-layer
filtering or second query evaluation.

Read-only opens map all bodies read-only. Mutable mapping access is scoped to
an active writer's permitted allocation region. A logically sealed segment's
whole mapping stays read-only while its provider completes seal metadata
through the existing file handle. No dying reader leaves a slot to clean up, and
no writer waits for readers. Initial handle loading maps all existing segment
files in the selected active working set. A later segment created by another
open or process takes an explicit attachment path before raw dereference when
an already-open session needs it. That first demand may
allocate, map, validate and throw in checked and unchecked access alike.
Generations' fast-path guarantees apply after mapping and required first-use
validation are complete. Physical mapping alone does not suffice: an initial
mapping can await MAP-41's body-checksum validation after restart. The provider
completes that check before exposing a usable segment view or body pointer,
in checked and unchecked access alike. There is no blanket eager body scan
or signal-handler recovery. A mapped registry entry can retain pending
validation state; it cannot yield body access until admission is sufficient.
A failed local attachment leaves no usable partial entry and can be retried later.
Dynamic attachment obeys the view's captured incarnation and generation
bounds. It supplies memory for that view, never a newer logical state: live
operations obtain newer publications only by their normal capture protocol,
and a fixed historical view never advances merely because a segment appeared.

Shared propagates the provider's `IoError` with its operation, system code and
file context through its existing public error alias to the wrapper. It adds
no catch-all envelope and does not turn the failure into a missing value,
empty query, successful commit or rollback. MAP-70 checksum damage remains
distinct from MAP-71 I/O failure; named missing and replaced-state refusals
also retain their own meanings. Read/read-only attachment
failure alone does not stale the session; commit I/O failure remains governed
by SHR-100. First attachment and content validation have separate costs from
access to an already mapped, sufficiently validated segment.
A database opened to read and write still opens completed immutable segment
files with read capabilities. Write authority is needed only for its mutable
segments and the retained pending-seal handle; finished-file permissions must
not prevent a valid writable database open.
The seal route uses the existing bounded file-write and sync operations;
filesystem read-only protection is the separate files-owned guard. It changes
neither journal closure nor the journal's commit protocol.

## Tests and requirement coverage

Shared owns the assembly/failure tests below. The main fast world uses real
catalog/journal/engine logic with MemoryFolder, MemoryLock, fixed boot/UUID
sources and shared's own `UnitSpace` test collaborator over generations' heap
segments (SHR-4/6). Its boot, replacement, availability and seal observations
are directly controllable values. A rebuild constructs a new memory space and
swaps it in only when complete; failure leaves the old payload and publication
unchanged, with current-state availability governed by SHR-102. Simulated
power loss retains durable journal bytes and substitutes an empty space or a
different boot identity. Provider-specific seal durability and actual virtual
mapping/protection behavior are tested by mapped and in shared's disk tests;
shared does not require a new memory-mapping implementation from files.

| Requirements | Design coverage | Acceptance to implement |
| --- | --- | --- |
| SHR-1, SHR-2 | Provider composition | Run unchanged core conformance and random model traces on shared and memory, including fixed views, keys, no-op commits, overlays and merges. Audit that shared has no duplicate model logic. |
| SHR-3 | Provider boundaries and test world | Recovery/creation scenarios run without OS calls. Supply journal/mapped header readers to separate catalogue instances and check independent configuration, lifetime/checksum reporting and unchanged bytes. Source/include checks show common headers from catalog, private headers from their kind owners, OS capabilities from files, and no reverse catalogue dependency. |
| SHR-4, SHR-5, SHR-6, SHR-8 | Replaceable segment-space collaborator | Run opening, recovery and rebuild with heap segments and in-memory journals; control boot, seals, replacement and availability. Failed reconstruction retains old payload/publication. Removing every working-copy file rebuilds built-ins and user state solely from unchanged journals. |
| SHR-7, SHR-9 | Public assembly and fault seam | Path-only disk factories expose types and named I/O context through shared. Inject initial handle-mapping and later-growth attachment failures, preserving operation/code/file through the wrapper without false empty values or transaction outcomes; read failures alone do not stale the session, partial handles/entries are not exposed and safe retry works. First-use checks precede body pointer exposure even when physically mapped; MAP-70 checksum damage remains distinct from MAP-71 I/O failure in either policy. Fast guarantees start after mapping and required validation. Inject shared collaborators and verify every named lifecycle point and unit identity. |
| SHR-10, SHR-12, SHR-98 | Create/discover/open | Empty, single and several-database folders; sole database with many child journals; selection by stem, root-journal filename and UUID; never choose an arbitrary first entry; duplicate root journals refuse. Check all newly created related files retain the database stem and catalogue-supplied type distinctions. All access modes, refused writes through read-only handles and interrupted creation at every stage. |
| SHR-11 | Directory inventory and source validation | Every directory-only and explicitly selected open inventories the whole directory's headers, recording file UUIDs and owning units/handles. Preserve catalogue diagnostics, temporary/unrelated handling and concurrent changes. Missing/corrupt required journals refuse by name; damaged/missing derived files follow recovery rules; wrong roles and stale locators refuse. |
| SHR-13 | Opening cost | Count directory entries and common/kind-header bytes as files and unrelated databases grow. Repeat trusted and cached reopen cases; selectors, locators and manifests cannot bypass the scan. Measure journal validation, replay and first-use body checks separately; inventory reads no bodies. |
| SHR-14, SHR-15, SHR-16, SHR-17, SHR-18, SHR-19, SHR-97 | Creation and refusal preflight | Journal is durable before derived files exist; crash creation at every stage and race another creator/opener. Unknown boot and invalid writable segment size fail before mutation. A too-large single allocation refuses before allocator/file mutation, with no larger-segment fallback. Missing-folder open/list make nothing; create makes ancestors durably. Refused opens preserve files except permitted prior catch-up before an unapplicable record. Read-only ignores segment size. |
| SHR-20, SHR-21 | Begin/exclusion | Same-process and separate-process contention refuses immediately; release on rollback, commit, exception and killed writer. |
| SHR-22, SHR-23 | Refresh/catch-up | Healthy begin reads zero journal record bytes; stale mark replays only needed committed suffix; same unit current before new builder; unrelated units trigger no scans. |
| SHR-24, SHR-25, SHR-26, SHR-27, SHR-29, SHR-96 | One caller-owned exclusion path | Take each required unit lock once for its whole operation, including lifecycle changes. Same-process opens contend identically; partial lock refusal leaves none held and next attempt rechecks. Healthy ready writable open under another writer returns last publication. Refresh logical sealing from the published allocation frontier before writing, even while the durable seal is pending; read seal metadata through the file handle. Neither journal nor store acquires a second unit lock. |
| SHR-28, SHR-102 | Rebuild availability | Healthy idle writable opens exclude rebuild. Pause old-control marking, intermediate replay, final activation and release of ready: affected fresh/live captures and transaction starts refuse, never exposing a candidate number. Check same incarnation before/after capture without reader locks. Already captured ready views and retained stale views remain readable; stale ownership does not block recovery. |
| SHR-30, SHR-31, SHR-33, SHR-34 | Commit pipeline | Record build/data-sync/end-slot-sync/boot/publication ordering. Reader never sees candidate before durability; returned success survives power loss. Every first commit makes required journal/directory names durable, including names left by interrupted creation. Record changed boot before publication and also after creation/rebuild with no new publication. |
| SHR-32, SHR-99, SHR-100 | Failure matrix, stale views and diagnostic lookup | Commit I/O failure or unknown outcome leaves retained views readable, including uncached reads, while new handles, transactions and mutation refuse as stale. Keep old objects alive while a fresh session takes recovery/rebuild locks: stale sessions release writable capabilities after cleanup and never revive. The unknown-outcome error carries handle/transaction UUIDs; same-location lookup reports committed numbered or unnumbered attempts, proven noncommit or unknown. Partial spans and live unfinished attempts do not fabricate resolution; copied folders answer locally. Lookup writes/retries nothing. A fresh-UUID retry reuses the number only after confirmed noncommit with no intervening numbered change consuming it. |
| SHR-40, SHR-41 | Recovery | Crash after every write/sync/publication edge with durable bytes retained; vary possible unsynced page survival and tear order. Reopen yields exactly validated committed logical history, with readonly recovery gate explicit. |
| SHR-42 | Catch-up | Writer killed after durable journal but before publication; next writer applies once; repeated interruption leaves no duplicate history. |
| SHR-43, SHR-44 | Replacement | Interrupt preparation, old-root supersession, each install, activation and readiness. Unavailable state refuses normally until completed or rebuilt again; no lock file is removed, renamed or replaced. Retained captured views preserve their specified state. |
| SHR-45 | Canonical comparison | Replay random record sequences and commit bodies into differently addressed spaces, varying failure/retry/hints/sealer timing; compare configured capacities, required identities, used bodies and in-extent padding. Files retain full physical capacity after sealing; query answers alone are insufficient. |
| SHR-46 | Open disposition | Assert `as_found`, `brought_up_to_date`, `rebuilt` and lock-free `as_published` accurately for every opened unit. The factory result describes the root unit, with lazy child results available separately. |
| SHR-47 | Sealing/restart | Simulate changed boot, slow/failed sealer, multiple-segment transaction and crossing descriptor; retain verified sealed bodies, resume at the newest seal's transaction, and never rewrite its already-retained bytes. Check body sync, bounded file-header write, file sync and permission order with the whole mapping read-only. A permission failure retains valid durable seal/restart eligibility and does not stale the session; read-only permissions with an invalid seal do not establish validity. Recovery span follows the journal since the newest valid seal. |
| SHR-48 | Targeted repair | Damage each sealed body alone; reconstruct exact bytes/identity and retain healthy persistent bodies; crash in missing-name interval; replay span may exceed target body. Replace a filesystem-protected old segment through files without writable body remapping or in-place repair; inject removal/install failures. |
| SHR-103 | Deferred storage feature | No first-build trim implementation, scheduling, shorter-EOF support, exclusion proof or trim-specific tests. Preserve full-capacity files; future work is in the deferred storage document. |
| SHR-49 | Recovery durability | Let readable unsynced commits survive a killed writer; make source input durable before applying. A failing sync applies/replaces nothing. |
| SHR-50, SHR-51, SHR-52 | Reader protocol | Assert no shared writes/locks; multiple processes see whole generations; fixed/iterator views stay stable; overlay parent changes require new read token. |
| SHR-53, SHR-54 | Replacement/lifetimes | Replace under live and fixed readers, name reopen on next operation; kill reader with held cursor and prove writer has no cleanup dependency. |
| SHR-55, SHR-56, SHR-57, SHR-58, SHR-59 | Read-only and fixed views | Inventory headers without reading journal records; trust refusal performs no repair or lock. Durable but unpublished changes stay invisible. Every mutation refuses `read_only` before locking. Fixed views return their original state or named replacement refusal, never new bytes; later live captures refuse rebuilding/replaced. |
| SHR-60, SHR-61, SHR-62, SHR-68 | Unit isolation | Independent unit commits in parallel; local numbers and allocation/journal/publication namespaces stay separate. Unused sibling recovery is unnecessary, subject to existing database-open rebuild exclusion. Ancestor state is recorded by UUID/change pairs. |
| SHR-63 | Merge | Opposite-direction lock attempts never deadlock; either busy returns immediately; selection and full merge are one parent change; replay does not need live child. |
| SHR-64 | Child adoption | Kill before/after child prepare and parent durability; orphan child invisible; adopted missing journal refused; child history survives parent reopen. |
| SHR-65, SHR-66, SHR-67, SHR-69 | Lazy child units and initial mappings | Root opens first, child on first use. Each loaded handle maps every existing segment of its selected active working set, not unrelated units/databases. Failed initial attachment exposes no partial handle and preserves existing views during cleanup. Later process growth attaches dynamically without advancing fixed views. Existing sessions see new children without reopening. Both unit locks protect creation; child journal/name is durable before parent creation record. Prepared but unadopted child is ignored, and cleanup never races its creator. |
| SHR-70 | Record boundary | Decode journal using only journal/core; assert no derived segment/seal/pointer fields in model payload; rebuild with changed physical file placement. |
| SHR-71, SHR-72, SHR-73, SHR-74, SHR-75 | History and adapter | First root request chooses its name using the reserved UUID; different later name refuses. Root history contains the ordinary built-in records before user changes; replay invents none. Stream records at each successful call, write as buffer fills, and end rollback/no-change transactions without commits. Preserve ordered two-sync durability and all three outcomes. Keep record version once per journal; unknown version applies nothing. Never shorten acknowledged history or replace a journal holding frames. |
| SHR-80, SHR-81, SHR-82, SHR-83, SHR-84 | Diagnostics and cleanup | Exercise every catalogue problem and unapplicable record; mismatched prior/own UUID, divergent copy and missing ancestor change refuse by name. Valid initial empty roots and adopted children need no invented own-journal commit. Cleanup runs only after success under the unit lock, only for proved leftovers, preserving framed journals, referenced files and lock files. |
| SHR-90, SHR-91 | Replay decisions | Interleave committed, aborted and unfinished transactions; apply only complete commits in commit order with their recorded no-op choices and local numbers, never by fresh comparison. |
| SHR-95 | Fork lifecycle | Changed process identity refuses every inherited storage/handle/transaction call as `forked`; destruction writes no abort or other file change and never releases the parent's lock. A fresh child open is separate. |
| SHR-101 | Immutable logical ancestry | Empty root parents with distinct or equal database/handle UUID; one-parent children; copied/rebuilt files and creation records agree. Missing/foreign/inconsistent parents, self-parenting and cycles refuse. Same-tier forward/back references do not create file-header dependencies. |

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
open copied folders without adoption, assert every persisted database, unit
and file UUID is unchanged, and bind retained journal marks to the destination's
actual files. They reject source-session reader/writer capabilities and detect
subsequently divergent journal evidence instead of treating equal persisted
UUIDs as proof of equal contents.
Precreate segment S+1 while S is still written and introduce permitted
same-tier references in both directions. Check that the immutable logical
parent list is unchanged and no file dependency or future checksum is needed.
Separately, crash at body sync, bounded kind-header `write_at`, `File.sync`
and filesystem protection, and verify the catalogue's owner-supplied
observations without treating them as verification of the body. Keep the
whole mapping read-only throughout the worker. Exercise valid durable seal
with failed protection, and protection present with a missing or invalid
seal. Reopen a writable database using read handles for protected finished
segments. Neither permissions nor the logical frontier bypasses checksum
validation, and no permission failure rewrites committed history.

Use syntax-aware checks for all project sources, including inactive platform
test adapters, to enforce braced control-flow bodies and explicit platform
boundaries. Shared itself introduces no platform `#if` sections. Fault tests
include transaction and file-size exhaustion through narrow test quantities,
not only happy-path elapsed time.

## Implementation sequence and completion

1. Confirm provider spellings for the settled contracts and remaining
   implementation handshakes. Freeze opaque unit/locator/position/activation seams and
   deterministic-byte comparison rules; preserve existing scope boundaries.
2. Build traits bindings and the in-memory assembly world. Create one root,
   commit a simple record and pass core conformance against the unchanged
   engine before adding recovery optimizations.
3. Implement the streaming journal/durability/publication adapter and exhaustive commit
   failure matrix. Demonstrate apply-failure abandonment and poison/reopen.
4. Implement per-unit opening/catch-up, child adoption and ordered merge.
   Exercise independent unit concurrency and full read-version capture.
5. Implement staged rebuild/activation and targeted repair using the explicit
   provider state machine. Crash-test every transition before optimizing trust.
6. Add seal-aware restart and direct file lookup within the completed
   inventory. Count the mandatory header scan separately from recovery
   reads/allocations and compare full canonical bodies.
7. Run real process tests on all three systems, then Python conformance over
   the shared factory and YIDL object smoke scenarios in gyldan-python.

Completion requires all nondeferred SHR requirements to have accepted
interpretations and passing tests, canonical replay equality, working process
failure recovery and the native Python path. A complete design document is not
evidence that implementation tests have passed.

## Integration decisions and remaining gates

| Contract | Current decision and implementation limit | Owner / evidence |
| --- | --- | --- |
| Publication-time sealing | GEN-90 through GEN-96 settle rollover mutation, abandonment reuse and seal requests after the publication store. No immediate-rollover seal is permitted. | Generations/mapped/shared; modify after rollover, abort/retry, publish and observe seal generation. |
| Asynchronous seal completion | Keep the whole mapping read-only, sync the immutable body, write the bounded kind-header seal through the existing file handle, sync that file, then apply filesystem read-only protection. Permission failure preserves any valid durable seal; permissions provide no validation cache. | Mapped/files/shared; ordered operations, pending-seal writer refresh, independent permission/seal failures and protected-file replacement. |
| Restart after a seal | SHR-47 resumes at the newest valid seal's transaction, preserving its retained bytes and rebuilding the later suffix. No one-segment bound remains. | Mapped/shared; slow sealer, crossing transaction and restart fixtures. |
| Logical ancestry | Common headers carry database/owner/direct-parent UUIDs. They do not encode physical pointer dependencies. First-build handles have zero or one parent, with acyclic same-database ancestry. | Catalog/core/engine/shared; cross-file and creation-record consistency and invalid-parent cases. |
| Rebuild exclusion and visibility | Healthy writable opens retain SHR-28's database-open exclusion. SHR-102 blocks affected live capture and new transactions until final publication and ready release; captured views retain their read semantics. | Mapped/shared/core; pause every replay/activation transition and sample availability/incarnation without reader locks. |
| Directory inventory on every open | SHR-11/13 require all directory files' header inventory even for explicit selectors and trusted/cached opens. Replay and body verification retain separate costs; no manifest bypass. | Catalog/shared; entry/header counters, diagnostics and concurrent directory changes. |
| Read-only open requiring repair | SHR-40/55/56 give last published trusted ready state or named refusal. Inventory reads journal headers only, with no journal-record read, repair or writer lock. | Shared/Python; header counters and reboot/torn-tail fixtures. |
| Journal durable-end certainty | JRN-31/54/55 use ordered data sync, alternating end slot, then slot sync to protect acknowledged commits. An unverifiable boundary refuses safely; a full scan is not proof that truncation is safe. Healthy known-point opening retains JRN-50's journal-length-independent cost. | Journal/files/shared; damaged slots, surviving unsynced bytes and no loss of acknowledged commits. |
| Journal mark and record streaming | ENG-33/36 and SHR-22/74/82 use prior durable mark plus own transaction UUID. Records stream on mutation; a commit body resolves no-ops. No predicted future endpoint or frozen append ticket is required. | Engine/journal/shared; ordinary, no-change, lifecycle, failed build and divergent-journal cases. |
| Staged replacement primitive | Catalogue/files supply staging/installation and mapped supplies observable readiness and recoverable activation. The detailed activation-slot encoding is a proposal, not a second required common-header format. | Catalog/files/mapped/shared; activation crash matrix and same-identity sealed repair. |
| Handle loading and later growth | SHR-65 maps all existing segments of the selected handle's active working set before exposing it. Later growth may allocate/map/fail in checked and unchecked access. Required MAP-41 first-use validation still precedes body pointer exposure; mapping alone need not verify every body at opening. GEN-22/23/29 fast guarantees start after mapping and required validation. MAP-70 damage remains distinct from MAP-71 I/O through storage to Python. Partial loading is cleaned safely; views never advance implicitly. | Generations/mapped/shared/Python; initial-map counts, deferred first-use CRC, distinct error cases, later growth and fixed-view stability. |
| Background preparation capacity | MAP-20 still requires advance preparation of fixed configured-size segments. Too-large single allocations refuse before allocator/file mutation; larger-segment creation is deferred. Prove preparation capacity without changing allocation identity or inventing a total transaction cap. | Mapped/generations; exhausted preparation capacity and too-large-allocation refusal fixtures. |

These are settled requirements and implementation handshakes, not permission
to change dependency requirements. The catalogue scan, logical ancestry and
rebuild decisions are recorded in the workspace
[dependency contracts](../../dev-docs/DEPENDENCY_CONTRACTS.md). Remaining
provider spellings and implementation proof do not create new shared user
requirement decisions. Oversized objects/larger segments and sealed-file EOF
truncation are deferred features, not gates to completing the first build.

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
