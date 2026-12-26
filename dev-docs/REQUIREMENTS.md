# gyldan-shared: requirements

Status: 17 November 2026. Requirements, with proposed interfaces. A signature
marked *proposed* is a starting point, not a decision.

The authorized implementation and coordinated provider contracts are recorded
in [IMPLEMENTATION_DECISIONS.md](IMPLEMENTATION_DECISIONS.md).

## Purpose

gyldan-shared is the database on files that several processes use at once. It
joins the engine to segment files and to the journals, and it owns everything
that only exists because there are files and other processes: opening a
folder, the writer's lock, making a change durable, recovering after a crash,
rebuilding after a power loss, and readers that follow a writer.

The journals are the truth. The segment files are a working copy that can
always be made again from them.

## Where it sits

- **Uses:** gyldan-engine, gyldan-core, gyldan-generations, gyldan-mapped,
  gyldan-journal, gyldan-catalog, gyldan-files and gyldan-base.
- **Used by:** [gyldan-python](../../gyldan-python/dev-docs/REQUIREMENTS.md).
  See [the repository map](../../dev-docs/repo-map.md).
- **Rules for the code:**
  [C++ coding standards](../../dev-docs/CPP_CODING_STANDARDS.md).

## Requirements

### General

- **SHR-1.** It implements the abstract interface of gyldan-core and passes
  its conformance suite.
- **SHR-2.** It is the engine of gyldan-engine, unchanged, on the segment
  files of gyldan-mapped. No part of the model is implemented again here.
  Its storage and its handles are the classes gyldan-engine supplies over
  engines. gyldan-shared gives them each unit's store and journal when a
  child is made or a unit is first used (SHR-65), and takes a unit's
  writer's lock and gives it up when they ask (SHR-29).
- **SHR-3.** Every file it touches is found, created and named through
  gyldan-catalog, and every operating-system call is gyldan-files'. A journal
  is made with gyldan-journal's creation through the catalogue (JRN-16
  there). So everything it does with journals and with the catalogue runs on
  a folder in memory. It supplies each catalogue instance with the journal,
  segment and root header readers from gyldan-journal and gyldan-mapped
  (CAT-23); it does not interpret those private formats itself.
- **SHR-4.** The segment space is a collaborator that a test replaces. In
  production it is the segment files of gyldan-mapped. In a test it can be a
  segment space in ordinary memory, so that opening, recovery and rebuilding
  are tested with nothing mapped and nothing on disk. What is asked of a
  segment space is SHR-6.
- **SHR-5.** On a segment space in ordinary memory, a rebuild is made in a
  new space, which takes the place of the old one only when it is complete.
  A rebuild that fails preserves the old space's payload and published
  generation; its availability remains governed by SHR-102, so preserving
  those bytes does not expose an incomplete or untrusted state. A power loss is
  simulated there by keeping only the durable bytes of each journal and
  giving the database either an empty space or the old space under another
  boot identity.
- **SHR-6.** What it asks of a segment space is stated once, here, as a
  concept: everything the engine's store asks of its segment space, and
  besides that whether the space is to be trusted (SHR-43), recording the
  current boot (SHR-34), the replaced mark (SHR-43, SHR-53), checking a
  segment against its seal (SHR-47, SHR-48), the number a seal holds
  (SHR-47), refreshing logical and durable seal state (SHR-96), and observing
  and publishing rebuild availability (SHR-102). The
  segment files of gyldan-mapped meet it. For its tests gyldan-shared has a
  segment space of its own that meets it in ordinary memory: its segments
  are heap segments, and its boot record, its replaced mark and what its
  seals are checked against are values a test can read and set.
- **SHR-7.** A program creates, opens and lists databases on disk by giving a
  path, and names nothing beneath gyldan-shared to do so: the folders, the
  catalogue, the locks, the segment files and the system's sources are
  gyldan-shared's to supply. Every type in those calls and every error they
  raise has a name in gyldan-shared's namespace. A failure of the operating
  system reaches the caller as the I/O error of gyldan-files under such a
  name, with the operation that failed, the system's error code and the name
  of the file or folder (FILES-8 there).

  A first-demand segment attachment may allocate resources, map a file and
  fail, in checked and unchecked pointer access alike (GEN-22, GEN-23 and
  GEN-29; MAP-15 and MAP-71). Its I/O failure propagates through this same
  storage boundary to the caller, including the Python wrapper, preserving
  operation and cause. It is not translated into a missing value, an empty
  result, a successful commit or a rollback. Once mapping and all required
  first-use validation are complete, access keeps generations' fast-path
  guarantees. A physical mapping alone does not establish that state: the
  provider performs any required body-checksum validation before exposing
  its body pointer (MAP-41). Checksum damage retains MAP-70's named failure,
  distinct from MAP-71's I/O error, in checked and unchecked access alike.
  A handle's initial load maps its existing
  segments as SHR-65 requires; demand attachment covers later growth seen by
  a session already open. A read or read-only mapping failure alone does not make the
  session stale under SHR-100; failures during commit follow its separate
  rules.
- **SHR-8.** The journals are the authority. Nothing in a working copy is
  believed against its journal, and no journal is ever changed to agree with
  a working copy. With every file of a working copy removed, the next open
  to read and write makes it again from the journals alone, to the same
  state.
- **SHR-9.** For tests, a collaborator is called at each named point of a
  commit, of a change made outside a transaction, of the creation of a
  database, of the bringing up to date of a working copy and of a rebuild,
  and is told which unit it concerns. The points are named values (see the
  interface). In production the collaborator does nothing. A test uses it to
  stop or kill its process exactly there, and a test of a layer above
  reaches it, with the boot source and the process source, through
  gyldan-shared's own names (SHR-7).

### Opening and creating

- **SHR-10.** A database is created at a place the caller names and opened
  from it. Its files are in the folder named `.gyldan` there (CAT-36 of
  gyldan-catalog). That folder may hold several databases. A database's
  symbolic name is the filename stem of its root handle's journal. An open
  given only the directory selects its sole database, refuses if there is
  none, and requires an explicit root-journal filename or stem if there are
  several; it never chooses an arbitrary first database. Selection counts
  root-handle journals, not every unit's journal or mapped root file. The
  catalogue identifies the root-handle role from the common header. Two root
  journals claiming the same database are a conflict, not two databases to
  choose between. Selection by database UUID may also be offered.
- **SHR-98.** Creating a database takes its symbolic stem and gives it to
  the catalogue. Every newly created related file carries that same stem,
  including files made later for child units or during a rebuild. The
  catalogue supplies distinguishing suffixes and type extensions; shared
  neither constructs them nor interprets a filename as proof of membership.
  The headers and UUID relationships remain authoritative. The complete
  filename grammar is not fixed here. Listing reports the symbolic stem,
  root-journal filename and stored database UUID so a caller can select one.
- **SHR-11.** Every database open first asks the catalogue to scan all files
  in the database directory and build an inventory from their header
  metadata. This applies to directory-only opening and to an explicit stem,
  root-journal filename or database UUID. The inventory identifies each
  recognised file's UUID, database and owning unit/handle, and reports the
  catalogue's problems. Temporary names, unrelated files, damaged headers,
  I/O failures and files changed during the scan follow the catalogue's
  existing rules. A journal that is missing or damaged refuses, by name,
  the use of its own unit and of every unit that reads through it. It does
  not refuse a unit that does not
  depend on it (SHR-61). A missing or damaged segment file is not a reason to
  refuse; see SHR-40.
- **SHR-12.** A database can be opened to read and write, or to read only.
- **SHR-13.** Opening always pays for the directory inventory of SHR-11,
  even when the selected database and its working copy are already known
  and trusted. That work grows with directory entries and the header
  metadata read. A supplied selector, a cached inventory, a locator or a
  manifest does not replace the scan. After it, known files may be looked
  up directly in the inventory. The scan reads common headers and the
  bounded kind-header metadata interpreted by their owners (CAT-23); the
  inventory reads no journal records or segment bodies. Journal
  validation, recovery, replay and required segment-content checks keep
  their separate rules and costs. Loading a handle additionally maps all
  existing segments of its selected active working set (SHR-65); this is
  separate from the database-wide header inventory and does not require a
  blanket body checksum audit or journal replay.
  Consecutive root transactions in a session may reuse its writable mappings
  and journal file. Under freshly acquired writer authority, the session must
  verify the working copy is still current and ready, its published head is
  unchanged, and the protected journal ends at the last successful commit.
  A failed check takes ordinary admission and recovery. Only a completed
  publication renews the cached resources. This shortcut assumes the
  database's files are managed by Gyldan while its sessions are open.
- **SHR-14.** Creating a database, interrupted at any instant, leaves either
  nothing that is listed as a database or a database that opens empty. The
  journal exists and is durable before any other file of the database is
  made, so a working copy never exists without its journal.
- **SHR-15.** An open that runs while another process is creating the same
  database is refused by name or opens the finished database. It never opens,
  repairs or rebuilds a database whose creation is still in progress. A
  read-only open made at that moment may be refused as not trusted, and
  succeeds when made again after the creation has returned.
- **SHR-16.** Listing a folder, or trying to open one that holds no database,
  changes nothing in the folder. In particular it makes no lock file. The
  open is refused by name.
- **SHR-17.** An open that is refused leaves the folder as it found it: no
  journal's bytes are changed, nothing of the working copy is replaced or
  removed, and no file is made. What can be checked without applying a change
  is checked before any change is applied. The one thing a refused open may
  leave behind is committed changes of a journal applied to the working copy,
  ahead of a record that cannot be applied (SHR-81).
- **SHR-18.** If the identity of the current boot cannot be read, creating a
  database fails before any file or folder is made, and opening fails by name
  without trusting or replacing the working copy.
- **SHR-19.** Creating a database makes the `.gyldan` folder, with every
  ancestor that is missing, by the durable folder making of gyldan-files
  (FILES-25 and FILES-26 there), before any file is made in it. Opening and
  listing never make a folder: a place with no `.gyldan` folder holds no
  database (SHR-16).
  An explicit creation option permits Files' local ReFS best effort route.
  Shared completes the second directory flush after the initial database files
  are published and before acknowledging creation. The result carries the
  directory durability warning only when that route was used. If the second
  flush fails, return the underlying I/O failure and the published database
  ID so the caller can inspect the catalog before retrying.
- **SHR-97.** A configured segment size that no segment may have, given to
  a create or to an open to read and write, is refused with gyldan-core's
  value error before anything is made or changed. Leaving the size out
  gives the default. The sizes allowed and the default are those of
  gyldan-generations (GEN-102 and GEN-103 there); gyldan-shared adds no
  limit of its own. A read-only open makes no segment, and a size given to
  it means nothing.
  In the first build every segment of a unit uses that unit's fixed
  configured size. An allocation too large to fit is refused by generations
  before it changes allocator state or creates a segment file; shared does
  not request a dedicated larger segment. Oversized-object support is
  deferred, as recorded in [Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).

### One writer

- **SHR-20.** One process writes a unit at a time (SHR-60). The writer's lock
  is taken when a transaction starts and given up when it ends, so several
  processes can have the database open to write and take turns.
- **SHR-21.** A transaction that cannot take the lock is refused at once, with
  the named error of gyldan-core.
- **SHR-22.** When a writer takes a unit's lock it checks whether the unit's
  journal holds changes the unit's working copy lacks. It compares what the
  published state recorded, which is where the journal stood before the
  state's own record and the identity of that record (ENG-33 and ENG-36 of
  gyldan-engine), with what the journal says of its own end: where its
  durable changes end and which transaction was the last of them. Normally
  the last transaction is the state's own record, nothing is missing, and
  the check reads no record of the journal.
- **SHR-23.** If the journal does hold more, the writer applies what is
  missing before it starts its own transaction.
- **SHR-24.** A change made outside a transaction (making the root, making a
  child, closing a handle, a merge) takes the writer's lock of each unit
  whose journal records it, for the length of the call; the making of a
  child takes the new unit's lock as well (SHR-69), and a merge takes the
  child's as well (SHR-63). It makes the check of SHR-22 first. If a lock is
  held it is refused at once with the error of SHR-21, and nothing is
  changed. Each such change is a transaction of its own in the journal that
  records it, durable there before it is visible (SHR-31).
- **SHR-25.** Two opens of one database in the same process exclude each
  other as writers and take turns exactly as two processes do. The second is
  refused at once with the same named error.
- **SHR-26.** A change refused because one of its locks is held leaves no
  lock held and nothing recorded as seen. The next attempt makes the check of
  SHR-22 afresh.
- **SHR-27.** An open to read and write does not fail because a writer in
  another process holds the unit's lock. When the working copy is to be
  trusted and ready it succeeds and gives the state last published. A
  rebuild is different: SHR-28 and SHR-102 require refusal while its
  affected state is unavailable. Anything the
  journal holds beyond that state is applied when this open first takes the
  lock (SHR-22, SHR-23).
- **SHR-28.** A rebuild replaces a unit's working copy only while it holds
  that unit's writer's lock. An open that needs a rebuild while another
  writer holds the lock is refused at once by name and leaves every file as
  it was. A rebuild also never replaces a working copy under another open to
  read and write that holds no writer's lock, in this process or another: an
  open that needs a rebuild while another such open exists is refused in the
  same way, and with no other such open the next open rebuilds. For this,
  every open to read and write holds the lock of the database's opens
  (CAT-67 of gyldan-catalog) shared while it retains writing capability
  (FILES-39 of gyldan-files), a rebuild takes that lock alone, and an open
  that took it alone makes it shared only after complete publication
  (FILES-72). This exclusion includes healthy idle writable opens. A stale
  session releases that capability as SHR-100 requires. No additional
  database-global writer lock is introduced. For a rebuild caused by an
  incompatible mapped format, Shared also takes the database's format lock
  alone before changing a derived file or journal. A live read-only session
  holds that lock shared. If either exclusive lock is unavailable, opening
  returns `busy` and the journal and working copies stay intact.
- **SHR-29.** A unit's writer's lock is taken once, by gyldan-shared: the
  lock of gyldan-files, on the lock file gyldan-catalog names for the unit
  (CAT-61 there). That one held lock serves everything that writes the unit.
  The journal is opened to write only by its holder, and the journal's
  writer is made from it (JRN-36 of gyldan-journal); the store's writer
  writes under it as a lock its caller already holds. Nothing beneath takes
  a second lock for the unit.
- **SHR-96.** Each time it takes a unit's writer's lock, and before it
  writes, gyldan-shared gives the unit's segment space the current ready
  publication's allocation mark and asks it to refresh seal state (MAP-86
  of gyldan-mapped). A segment below that published allocation frontier is
  logically sealed even when its durable seal is still pending or invalid;
  it must not remain mapped for writing or be reused. The provider reads
  mutable seal metadata through the file handle and separately validates
  durable seal state. Neither the frontier nor filesystem read-only
  protection proves the body checksum or a durable seal.

### Durability

- **SHR-30.** A commit returns only when its record is durable in the journal.
- **SHR-31.** The record is made durable after the new state is fully built
  and before it is visible. A reader never sees a change that a power loss
  could take away. This holds for every change: a commit, a merge, and the
  making of the root, the making of a child and the closing of a handle.
- **SHR-32.** If the outcome of a commit is not known, the storage refuses
  further changes, in every unit and not only in the one the commit was made
  in, and becomes stale under SHR-100. The error carries the UUID of the
  handle whose journal records the attempt and the UUID of that transaction,
  as gyldan-core defines. The caller reopens the same database location and
  asks for that attempt's outcome through SHR-99. Ordinary opening performs its required recovery;
  it does not promise that every attempt's outcome can be established.
  Outcome evidence comes from the journal's reader (JRN-45), never from
  asking a writer.
- **SHR-100.** A commit that fails with an I/O error, or whose outcome is
  unknown, leaves the existing storage session and its handles stale. They
  retain the backing state needed to read existing objects and views under
  gyldan-core's retention contract (CORE-143). Such reads do not establish
  that pending edits were published or durable, and do not promise a current
  view of the reopened database. Readability is not limited to values already
  cached by a wrapper.

  Through that stale session or any of its handles, opening another handle,
  starting a transaction or making a change is refused with gyldan-core's
  state error and the named reason `stale_after_io_failure`. A fresh open
  produces a separate usable session after its normal validation and
  recovery; it never revives the old session, handles or objects. Retaining
  stale views does not change the rules for an explicit close.

  Once journal failure cleanup and writable-lease obligations are complete,
  the stale session releases its writer locks and its shared database-open
  lock. It retains only the ownership required by its read views and
  mappings. It is permanently nonwriting for SHR-28: keeping old objects
  readable must not prevent a fresh session from recovering or rebuilding.
  Those reads use retained snapshots rather than resolving a new root or
  publication; rebuilding the live files does not revoke their retained
  state. The stale session never repairs or reactivates itself.

  This transition applies to commit I/O failure and unknown commit outcome.
  A non-I/O refusal whose outcome is known follows the ordinary transaction
  and rollback rules. An unrelated read I/O error keeps its normal reporting
  and does not by itself make the session stale.
- **SHR-99.** An opened storage implements gyldan-core's read-only
  `transaction_outcome(handle, transaction)` lookup (CORE-140 through
  CORE-142). It selects that handle's journal in the opened database
  instance, then asks about the transaction UUID. The result is committed,
  known not committed, or unknown. A committed numbered change includes its
  handle-local change number; a committed lifecycle operation without a
  change number has none. Other results have no change number.

  Known not committed requires sufficient evidence. A partial read, a
  damaged or unavailable history, a transaction absent from the reader's
  span, or a still-live unfinished transaction must not be reported as
  known not committed. The lookup may read the whole handle's journal;
  there is no bounded-time promise. It writes, replays and retries nothing.
  An explicit lookup may read journal records after a read-only open; the
  open itself reads journal headers for the inventory, but no records
  (SHR-56).

  Matching stored UUIDs in another copied folder do not resolve the attempt
  in this database instance. The caller must reopen the same location where
  it made the attempt. A retry is a fresh transaction with a new UUID. It can
  receive the same local change number only if the original is confirmed
  not committed and no intervening numbered change on that handle consumed
  the number (CORE-142). A no-change transaction or unnumbered lifecycle
  operation consumes none. The lookup neither reserves a number nor starts
  that retry.
- **SHR-33.** Before the first commit after a create or an open returns, the
  names of the journals it writes, of the database's folder and of every
  folder the create made are durable. That includes a name that an earlier
  create left not yet durable when it was interrupted.
- **SHR-34.** The boot of the system is recorded in a unit's working copy by
  the holder of the unit's lock, in the step before a new state is made
  visible, whenever the boot recorded there differs from the current one
  (MAP-44 of gyldan-mapped). It is also recorded, with nothing published,
  when a unit's working copy has just been made or made again. A working
  copy is trusted only in the boot it records (SHR-43).

### Recovery

- **SHR-40.** Whatever state the working copy is in, an open to read and
  write that takes the unit's lock either is refused by name (SHR-80 to
  SHR-83) or gives exactly the changes the journal holds as committed: every
  one of them, and nothing else. An open that does not take the lock (SHR-27,
  SHR-56) gives the state last published only when the required units are
  ready; it never exposes an affected rebuilding state (SHR-102).
- **SHR-41.** A writer killed at any instant leaves a database that opens to
  that state.
- **SHR-42.** If the working copy is sound and only behind, the missing
  changes are applied to it.
- **SHR-43.** If the working copy is not to be trusted, or is missing or
  damaged, it is made again from the journal. A rebuild is prepared beside
  the old files and put in place only when complete, and the old files are
  marked as replaced first. A rebuild never removes, renames or replaces a
  lock file (CAT-66 of gyldan-catalog).
- **SHR-102.** Before rebuilding an affected unit's state, shared makes
  that state observably unavailable through the segment space's control
  metadata. A replacement candidate remains unavailable throughout replay,
  including intermediate internal publications. Normal/live reads, new
  handle opens and transaction starts that require an unavailable unit
  refuse by name as `rebuilding`; they never use a partial replay result
  or an intermediate candidate change number. If no valid control exists,
  the existing missing/damaged/not-trusted refusal applies.

  Availability is checked around capture of the required units' publication
  and incarnation state, and again after a writer lock is taken. Read-only
  callers inspect it without locks or writes. A read that captured a ready,
  immutable view before rebuilding began can finish that view; later live
  captures refuse. This adds no reader tracking or cancellation.

  The candidate becomes ready only after replay and validation finish, its
  final handle-local change number is established, and the complete state
  is atomically published. A failed or interrupted rebuild leaves it
  unavailable for normal use. A later writable opener can rebuild again.
  Retained stale snapshots of SHR-100 remain readable as their captured
  known state, not as the current rebuilding state. Unaffected units remain
  independent; an operation that needs a rebuilding ancestor is affected
  too. The database-open exclusion of SHR-28 still applies as written.
- **SHR-44.** A rebuild interrupted at any instant leaves a database that
  still opens, by rebuilding again.
- **SHR-45.** A working copy made by replaying the journal, at the same
  configured segment size, has the same logical segment capacities and is
  byte for byte the same through each segment's used extent, including its
  required padding. First-build segment files keep their full configured
  physical capacity, including after sealing.
- **SHR-46.** Opening says, for each unit it opens, which of these it did:
  opened as found, brought up to date, or rebuilt. An open that did not take
  the lock says instead that it opened what was last published, without
  reading journal records. Its directory inventory still reads journal
  header metadata (SHR-11).
- **SHR-47.** After a restart of the system, a unit's sealed segments are
  kept, each trusted by its seal, and only what follows them is made again.
  Filesystem read-only protection does not replace seal validation or the
  required content check; it is an additional guard, not a validation cache.
  Each seal records the number of the published transaction that sealed its
  segment; gyldan-generations gives that number with the request to seal and
  the segment space records it. The rebuild of what follows the sealed
  segments resumes at the transaction the unit's newest seal records: the
  unit's unsealed segments are made again from the unit's journal from there
  on. What that transaction itself allocated in the segments it sealed is
  already there, and the rebuild does not write it again (GEN-92 and GEN-96
  of gyldan-generations). The replay work of a restart is bounded, for each
  unit, by what its journal holds since its newest seal; the directory
  inventory of SHR-11 has its separate cost.
- **SHR-48.** A sealed segment found damaged is made again alone, at its
  original logical capacity, and its used contents come out byte for byte
  as they were (SHR-45), since later segments point into it. The repaired
  file has its full configured physical capacity; a shorter sealed-file
  representation is not supported in the first build.
- **SHR-103.** **Deferred.** Sealed-segment EOF truncation is outside the first
  build. Segment files retain their full physical capacity after sealing;
  no trim scheduling or mapping-exclusion mechanism is required here. Future
  work is recorded in [Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).
- **SHR-49.** Before a working copy is brought up to date or rebuilt from a
  journal, everything read from that journal is made durable: a commit whose
  writer died before its sync can be in the file and not on the device. If
  the journal cannot be made durable, the open fails with nothing applied and
  nothing replaced.

### Replay

- **SHR-90.** Replaying a journal applies every transaction that has a
  commit, in the order of the commits, and nothing of a transaction that was
  aborted or has no commit (JRN-40 and JRN-41 of gyldan-journal). This holds
  for bringing a working copy up to date and for a rebuild alike.
- **SHR-91.** Replay decides nothing for itself. It applies each record
  through the engine as its commit says: a write the commit names as having
  changed nothing is not applied, each change takes the change number its
  commit carries, and no value is compared to find either out.
  For map order, the commit also supplies finalized activation rows. Values,
  placement metadata and the high-water updates recover in one Engine root.

### Readers

- **SHR-50.** A read-only session holds the existing database format lock
  shared for its lifetime. It opens the lock file read-only. If the lock file
  is absent, the open is refused as not trusted and creates nothing; it
  succeeds once a creation or an open to read and write has made the file.
  Individual reads take no lock and ordinary writes and same-format recovery
  can proceed while the session is open. Only an incompatible-format rebuild
  requires exclusive format authority.
- **SHR-51.** A reader sees a change as soon as it is published. So does an
  open to read and write, in its reads outside a transaction. Retained stale
  views under SHR-100 keep their captured state instead. Normal/live
  capture refuses while any required unit is rebuilding (SHR-102).
- **SHR-52.** Each read sees one published state of each unit it reads
  through, from the handle's unit to the root's. A transaction, a query and a
  handle fixed at a change take those states when they start. A handle fixed
  at a change sees them for as long as it is held, whatever is published
  meanwhile. Stale-session reads under SHR-100 use the captured base and
  pending delta of CORE-143, without treating pending values as published.
- **SHR-53.** A reader whose files have been replaced by a rebuild is told so,
  by name, and opens the database again. It is never left reading the old
  files as if they were current. This does not revoke the retained stale
  snapshots of SHR-100, which do not claim to be current.
- **SHR-54.** A reader that ends, however it ends, leaves nothing behind that
  a writer has to clean up.
- **SHR-55.** A read-only open never rebuilds a working copy and never brings
  one up to date. If the working copy is missing, damaged or not to be
  trusted, the open is refused by a name of its own. It succeeds once an open
  to read and write has made the working copy again.
- **SHR-56.** A read-only open reads journal header metadata for the
  directory inventory, but reads no journal records and replays none. It
  gives the state last published, which may lack a change that a writer made
  durable and did not publish. That change appears to readers when the next writer, or the next
  open to read and write, publishes it.
- **SHR-57.** Every change asked of a database opened to read only (starting
  a transaction, making the root or a child, closing a handle, a merge) is
  refused with gyldan-core's state error and its reason `read_only` (CORE-18
  there). It is refused before any lock is taken, and nothing is written.
- **SHR-58.** A read through a handle fixed before the files were replaced
  either gives the state the handle was fixed at or is refused as replaced.
  It never returns bytes of the new files. From the replacement on, every
  read through a handle that is not fixed, and every new fixing of a handle,
  is refused as replaced. A stale handle's existing retained reads instead
  follow SHR-100; it cannot create a new handle or fixed view.
- **SHR-59.** A read-only open that meets a rebuild in progress, or files
  that a rebuild has marked as replaced, is refused by the corresponding
  named reason: `rebuilding`, not trusted, or replaced. It never opens a
  mixture of old and new files, and takes no lock to learn availability
  beyond the shared format lock of SHR-50.

### Handles

- **SHR-60.** Each handle that is written independently is a unit of its own.
  It has its own journal, its own writer's lock and its own published state.
  A child handle's changes are journaled in its own journal and survive as
  the root handle's do. Every handle that can be written is written
  independently: the root, and each child of either mode. A handle fixed at a
  change is not a unit; it reads the unit of the handle it was fixed from. A
  unit is named by the UUID of its handle (CORE-25 of gyldan-core): that
  UUID is the unit in the common header of each of its files (CAT-17 of
  gyldan-catalog) and names its lock file (CAT-61). The root's unit is made
  with the database, so the root handle's UUID is fixed then and may be the
  database UUID itself. Otherwise gyldan-shared draws a handle's UUID from
  its UUID source before the handle is made,
  because the UUID names the unit's journal and lock file first, and gives
  it to the engine, whose calls that make a handle take it and draw none
  (ENG-87 of gyldan-engine).
- **SHR-101.** Shared supplies the same immutable logical ancestry to
  every file owned by a handle: its logical database UUID, owning
  handle/unit UUID and list of direct parent handle UUIDs. The root's list
  is empty. A child's ordered, nonempty list starts with its owner.
  Distinct direct links carry their own mode and birth capture in the owner's journal.
  Every parent belongs to the same logical database. Self-parenting and
  indirect cycles are refused.

  Common headers, the root/child creation records and the engine's handle
  ancestry must agree before the affected state is used. Rebuilds reproduce
  the same ancestry in replacement files. This is a relationship among
  logical handles, not a file-pointer dependency graph: same-tier stored
  pointers may refer in either direction without adding common-header
  edges or waiting for another file's checksum. The catalogue owns the
  header format and header consistency checks; shared checks their
  agreement with committed creation history.
- **SHR-61.** A unit recovers and rebuilds on its own. A handle nobody is
  using does not hold back the recovery of one that is. Normal/live
  operations requiring a rebuilding unit or ancestor refuse under SHR-102;
  the healthy writable-open exclusion of SHR-28 remains in force.
- **SHR-62.** Writers in different units can commit at the same time, in
  different processes. Within one unit there is one writer at a time.
- **SHR-63.** A merge of a child into its parent takes both units' locks,
  always in the same order, and is one change in the parent, at the parent's
  next change number (SHR-68). It is recorded in the parent's journal alone,
  as a transaction of its own that carries what the merge wrote there.
  Nothing is written to the child's journal.
- **SHR-64.** Only the first parent adopts a child. The owner's unnumbered
  creation record names the child, ordered links, modes and exact birth captures.
  Its committed registry assigns the ordinal and lists the child. A secondary
  link creates no registry entry. A single-parent birth holds the owner and
  new child leases. A multi-parent birth also reserves every unit on an
  overlay-only path from a live link, acquiring the existing unit leases in
  UUID order. A busy lease reports the unit. Structural and migration
  publications hold affected receiver leases through final recheck and commit.
  Replay and checkpoint reconstruction retain every referenced revision and
  check each branch against its committed definition, including frozen subtrees.
- **SHR-65.** Opening a database opens the root's unit. A child's unit is
  opened by the first call through a handle of it. Everything said here of an
  open holds for a unit when it is opened, and a refusal of a child's unit is
  raised by that call. Loading a handle captures its selected active working
  set's current segment membership and maps every existing segment in that
  set before returning a usable handle. Availability and incarnation are
  rechecked before exposure; files appearing after that capture use the
  later-growth path. It does
  not map unrelated handles or other databases; required ancestor access
  retains its existing rules. Initial mapping need not perform every body
  checksum check: the existing required first-use validation still precedes
  body access under SHR-7, without a blanket verification scan at opening.

  If initial attachment fails, the call raises the I/O error or named
  refusal and exposes no usable partial handle. It safely releases mappings
  and file capabilities acquired only for that attempt, without invalidating
  existing views or other handles. Later segments created by another open
  or process attach dynamically when an already-open session needs them.
  Attachment preserves the captured incarnation, generation bounds and
  read-view identity; it does not advance a fixed or historical view.
- **SHR-66.** A child made by one process is listed, read and written by
  every other process that has the database open, without that process
  opening the database again.

  A live child lookup refreshes the parent's published child list. The
  opening inventory can help locate the child's files. If the lookup misses
  or a required file disappears between discovery and attachment, Shared
  obtains one fresh Catalog scan and refreshes the parent's published state
  before retrying. Catalog treats a file that disappears during its scan as
  absent (CAT-38). The retry uses the same admission checks as the first
  attempt.

  If the refreshed parent does not list the child, an explicit lookup
  returns the normal unknown-handle error. If the parent still lists it
  and the required files are missing, Shared returns the applicable
  missing-file refusal. Damage and other I/O failures keep their existing
  reporting. This discovery is on demand. It requires no file watcher or
  background polling and adds no guarantee for external edits to database
  files.

  When a rescan covers files an existing live session is using, a required
  published journal or segment that remains missing is a storage error.
  A different physical file claiming the same file UUID is refused as
  `files_replaced`. For an unexpected loss or replacement, refuse the
  operation and make the session stale under the lifecycle rules of SHR-100.
  Do not switch the session to a replacement file or write an abort record
  to it. If an in-progress commit's outcome cannot be established, apply
  SHR-32. Coordinated rebuilds retain their existing rules (SHR-53, SHR-58).
- **SHR-67.** A child's journal exists and is durable, under a durable name,
  before the record of its making is written in the parent's journal. A
  prepared journal whose child has no committed creation record is not an
  adopted unit, even though its header already names its owner and parent.
  Opening goes on without adopting it merely from its header.
- **SHR-68.** Each unit numbers its own changes, independently of every other
  unit: change 7 of a child and change 7 of its parent are unrelated, and
  writers in different units share no counter. Where a record of one unit
  refers to a state of another (the state of its parent a child was made at,
  the base a change of a child recorded for its parents, the state of the
  child a merge copied), it names that state by pairs of handle UUID and
  change number, as gyldan-core defines them.
- **SHR-69.** The files that bring a unit into being, its journal and the
  first files of its working copy, are made by a holder of that unit's
  writer's lock. So a holder of the lock that finds a leftover of the unit
  knows that no creation of it is still running, and a creation that is
  still running never loses its temporary file to another process.

### What is not kept

- **SHR-70.** Nothing is written to a journal about segments, and nothing in a
  segment is needed to read a journal.

### What the journals hold

- **SHR-71.** Root creation is an unnumbered lifecycle operation. It is
  followed by an ordinary recorded transaction creating Core's built-in
  concepts and definitions under their fixed UUIDs. That bootstrap commits
  as root change 1; the first changing caller transaction commits as change 2.
  The first root request exposes no partially initialized root and returns
  only after bootstrap succeeds. Replay and rebuild create the baseline from
  those recorded operations. A child inherits the baseline and performs no
  separate bootstrap. No additional baseline-version marker is required.
- **SHR-72.** History is kept for good, except that of a child handle which
  the operator deletes. Once its deletion is durable in Main's journal, that
  child's journal and segments are removed as whole files. Otherwise
  gyldan-shared never deletes, cuts
  short, compacts or rewrites a journal that holds a frame, and nothing
  takes the place of a journal's history. The only bytes ever cut off a
  journal are those gyldan-journal proves safe to cut: a torn suffix, or the
  cleanup after a failed data sync before its end-slot update began
  (JRN-6, JRN-35 there). A failed slot write or second sync preserves frames.
- **SHR-73.** The version of the record encoding (CORE-62 of gyldan-core) is
  kept once in each journal, beside its records and in none of them (JRN-18
  of gyldan-journal). gyldan-shared gives it when the journal is made and
  reads it before any record is decoded. A journal whose records are of a
  version this code does not know is refused as an unsupported format, with
  nothing applied. Warm open checks the application encoding even when a
  working root is available, and rebuild checks it before writes. The map
  order alpha advances application encoding and Engine model storage together.
- **SHR-74.** It supplies the journal the engine writes to (`ChangeJournal`
  of gyldan-engine), over the journals of gyldan-journal, one for each unit.
  A record goes to its unit's journal when the call that made it is made,
  and is written as the journal's buffer fills, without waiting for a sync
  (JRN-30). A commit ends the journal's transaction using its ordered data
  and end-record syncs; success is reported only after both (JRN-31, JRN-32).
  A rollback, and a transaction that changed nothing, end it as a rollback
  (JRN-33). The identity the engine asks for before a change's record is
  written (ENG-36) is the identity of the journal's transaction: the UUID
  gyldan-core gives each recorded unit (CORE-74 there).
- **SHR-75.** It tells the engine one of three things about a change it was
  asked to make durable (ENG-37 of gyldan-engine): durable, when the
  journal's commit returned; known not durable, only when gyldan-journal
  says that nothing of the change can ever be read back as committed
  (JRN-80 and JRN-81 there); and not known in every other case, a failed
  sync among them (JRN-35).

### Problems in the files

- **SHR-80.** For each problem the catalogue reports, opening does one of
  three things: it refuses by name, it makes the working copy again, or it
  goes on.
  - A journal that is named and is not there, or whose header is cut short or
    fails its checksum: refused, as SHR-11 says.
  - A segment or a root file in either of those states: the working copy of
    its unit is made again (SHR-43).
  - A unit's declared parent is absent, is in another logical database, or
    disagrees across its files or with committed creation history: the use
    of the affected unit is refused by a named lineage error.
  - Two files with the same file UUID: refused.
  - Two files of one unit that claim a role only one file may have: if they
    are journals, the use of that unit is refused, as SHR-11 says; if they
    are files of the working copy, neither is used and the working copy is
    made again.
  - A handle names itself as parent, or the logical parent graph returns to
    a handle: refused as a lineage cycle.
  - A file that is still written and has a second name, other than the
    leftover of its own creation: an open to read and write is refused.
  - Files of a prepared child whose creation was not committed, or proved
    leftovers of an interrupted operation: opening does not adopt them
    (SHR-67, SHR-84). A file is not an orphan merely because no other file
    names its UUID.
  - A name that does not match its header: opening goes on, believing the
    header.
  - A file of a kind this code does not know: opening goes on without it.
  - A journal, a segment or a root file of a major version this code does
    not know: refused as an unsupported format.
- **SHR-81.** A journal that reads whole but holds a record that cannot be
  decoded, or cannot be applied to the state before it, refuses the open by a
  name of its own, saying which journal and where. Examples are a record that
  names a handle that does not exist, the root made twice, a transaction with
  no records, and a transaction that starts with a record of the wrong kind.
- **SHR-82.** A working copy is brought up to date from a journal only if the
  journal bears out what the working copy recorded (SHR-22). The journal
  must hold, ending at the recorded mark, the transaction the mark names as
  the last before the state's own, if there was one, and next after the mark
  the state's own record. Each is matched by its identity, never by a change
  number or a position alone. If the journal ends before either, holds
  another transaction in either place, or follows them with a change number
  the working copy has already used, the open is refused by name and the
  working copy is left as it was. It is never brought up to date from that
  journal.
- **SHR-83.** If one unit's journal depends on a change of another unit (the
  making of the child, the state of its parent a child was made at, the base
  a change of the child recorded for its parents, a merge) that the other
  unit's journal does not hold, the use of the dependent unit is refused by
  name before anything is applied to it. This holds for bringing up to date
  and for a rebuild alike.
- **SHR-84.** What an interrupted creation or an interrupted rebuild left for
  a unit, and any file of the unit that a completed rebuild replaced, is
  removed by a holder of that unit's writer's lock and by nobody else. An
  open to read and write that takes the lock removes them once it has
  succeeded; one that did not take the lock (SHR-27) removes them when it
  first takes it. Nothing is removed that cannot be proved to be such a
  leftover of that unit: never a journal that holds a frame, a file whose
  lock is held, a lock file, or a file that a committed record or another
  file's header names. An open that is refused removes nothing, and neither
  does a read-only open.

### After a fork

- **SHR-95.** A storage opened before a `fork` is unusable in the child. It
  records the process identity of gyldan-files (FILES-53 there) when it is
  opened, and that value tells the child from its parent. In the child every
  call on the storage, on its handles and on their transactions is refused
  with gyldan-core's state error and its reason `forked` (CORE-139 there).
  Letting go of the storage there writes nothing at all: no abort in any
  journal (JRN-90 and JRN-91 of gyldan-journal) and no change to any file,
  and it releases no lock of the parent's. The parent's storage, and a
  transaction open on it at the fork, go on working. The child opens the
  database for itself.

## Interface (proposed)

Namespace `gyldan::shared`.

```cpp
// SHR-7: named here, so that a caller names nothing beneath this namespace.
using DatabaseId      = catalog::DatabaseId;
using DatabaseStem    = catalog::DatabaseStem;
using DatabaseSelector = catalog::DatabaseSelector; // explicit stem or root-journal filename
using DatabaseInfo    = catalog::DatabaseInfo;      // UUID, stem and root-journal filename; retains problems
using UnitId          = catalog::UnitId;          // a unit is named by its handle's UUID (SHR-60)
using FileId          = catalog::FileId;
using JournalPosition = journal::JournalPosition;
using ByteCount       = base::ByteCount;
using IoError         = files::IoError;
using Uuid            = base::Uuid;
using ChangeNumber    = core::ChangeNumber;
using TransactionStatus = core::TransactionStatus;
using TransactionOutcome = core::TransactionOutcome;

enum class Access   { read_write, read_only };
enum class Opened   { as_found, brought_up_to_date, rebuilt, as_published };   // SHR-46

struct Options {
    ByteCount segment_size;                                                 // the configured size of a segment
};

struct UnitOpened { UnitId unit; Opened opened; };                          // SHR-46: one for each unit

class Storage : public core::Storage {                                      // what create and open give
public:
    std::vector<UnitOpened> opened() const;                                 // every unit opened so far (SHR-65)
    TransactionOutcome transaction_outcome(const Uuid& handle, const Uuid& transaction) const override; // SHR-99; read-only
};

struct OpenedDatabase {
    std::unique_ptr<Storage> storage;
    Opened opened;                                                          // what the open did for the root's unit
    DatabaseId database;
};

// SHR-7: for a program, on disk, with the production collaborators. `at` is
// the place that holds the `.gyldan` folder (SHR-10); create makes it (SHR-19).
OpenedDatabase create(const std::filesystem::path& at, DatabaseStem name, Options = {});
OpenedDatabase open(const std::filesystem::path& at, Access = Access::read_write, Options = {});
OpenedDatabase open(const std::filesystem::path& at, DatabaseSelector, Access = Access::read_write, Options = {});
OpenedDatabase open(const std::filesystem::path& at, DatabaseId, Access = Access::read_write, Options = {});
std::vector<DatabaseInfo> list(const std::filesystem::path& at);           // names, UUIDs and problems; changes nothing (SHR-16)

// SHR-6: what is asked of a segment space, beyond what the engine's store asks of it.
template<class Space>
concept UnitSpace = requires(Space& space, const Space& observed,
                             generations::AllocationMark published_mark) {
    { observed.trust() } -> std::same_as<mapped::Trust>;                    // SHR-43
    space.record_boot();                                                    // SHR-34
    { observed.standing() } -> std::same_as<mapped::Standing>;              // SHR-53
    space.mark_replaced();                                                  // SHR-43
    space.refresh_seals(published_mark);                                    // SHR-96: logical frontier and durable seal state
    { observed.availability() } -> std::same_as<mapped::Availability>;       // SHR-102: ready or rebuilding
    space.mark_rebuilding();                                                // under writer authority, before replay
    space.publish_ready();                                                 // prepared final publication and boot only
    // and, for a segment, named as the space names them: check_seal, which says matches, differs or
    // not_sealed (SHR-47, SHR-48), and sealed_by, the number its seal holds (SHR-47)
};

// SHR-9: the named points a test is called at.
enum class Point {
    state_built, record_durable, state_visible,              // a commit, and a change outside a transaction
    journal_made, working_copy_made,                         // the creation of a database
    applying_change,                                         // before each change applied from a journal
    rebuild_started, old_files_marked, new_files_in_place,   // a rebuild
};
template<class W>
concept Watch = requires(W& watch, Point point, UnitId unit) { watch.reached(point, unit); };
struct NoWatch { void reached(Point, UnitId) noexcept {} };                 // production: does nothing

// The collaborators a test replaces, each with a production default.
template<class Traits>
concept DatabaseTraits = requires {
    typename Traits::folders;        // meets files::Folders
    typename Traits::space;          // meets UnitSpace (SHR-4, SHR-6)
    typename Traits::boot;           // meets files::BootSource (SHR-18)
    typename Traits::process;        // meets files::ProcessSource (SHR-95)
    typename Traits::uuid_source;    // meets base::UuidSource
    typename Traits::watch;          // meets Watch (SHR-9)
};
struct DiskTraits;                   // files::DiskFolders, mapped::SegmentFiles, files::SystemBoot,
                                     // files::SystemProcess, files::SystemUuidSource, NoWatch

template<DatabaseTraits Traits = DiskTraits>
class Database {
public:
    static OpenedDatabase create(typename Traits::folders&, const files::FolderPath& at,
                                 DatabaseStem name, Options = {});
    static OpenedDatabase open(typename Traits::folders&, const files::FolderPath& at,
                               Access = Access::read_write, Options = {});
    static OpenedDatabase open(typename Traits::folders&, const files::FolderPath& at, DatabaseSelector,
                               Access = Access::read_write, Options = {});
    static OpenedDatabase open(typename Traits::folders&, const files::FolderPath& at, DatabaseId,
                               Access = Access::read_write, Options = {});

    // What the place holds, without opening anything and without changing anything (SHR-16).
    static std::vector<DatabaseInfo> list(typename Traits::folders&, const files::FolderPath& at);
};

enum class Refusal {
    no_database, several_databases,         // SHR-10, SHR-16
    busy,                                   // SHR-15, SHR-28
    rebuilding,                            // SHR-102: affected state is not ready
    journal_missing, journal_damaged,       // SHR-11
    journal_invalid,                        // SHR-81
    journal_mismatch,                       // SHR-82, SHR-83
    not_trusted,                            // SHR-50, SHR-55, SHR-59
    files_replaced,                         // SHR-53, SHR-58
    duplicate_file, second_name,            // SHR-80
    role_conflict, lineage_mismatch, lineage_cycle, // SHR-80, SHR-101
    unsupported_format,                     // SHR-73, SHR-80
    boot_unknown,                           // SHR-18
};
class DatabaseRefused : public std::runtime_error {                         // an open, or a later call, refused
public:
    Refusal refusal() const noexcept;
    std::optional<UnitId> unit() const noexcept;                            // the unit it is about, if one
    std::optional<FileId> file() const noexcept;                            // the file it is about, if one
    std::optional<JournalPosition> position() const noexcept;               // where in a journal (SHR-81)
};
```

`core::WriterBusy` and `core::CommitOutcomeUnknown` are raised as gyldan-core
defines them. `CommitOutcomeUnknown` exposes `handle_uuid()` and
`transaction_uuid()` for the handle-scoped attempt. `transaction_outcome`
returns core's `TransactionOutcome`, with `TransactionStatus` and an optional
local change number; shared defines no second outcome vocabulary. A change
asked of a database opened to read only raises
`core::StateError` (SHR-57), and so does a call on a storage in a child of
`fork` (SHR-95). A stale session refuses new handle opening, transactions and
mutation with that error and reason `stale_after_io_failure` (SHR-100), while
retained objects and views remain readable under the retention contract.
A journal that cannot be made durable at an open (SHR-49),
and every other failure of the operating system, raises `IoError`.

A child is made with `create_handle` of gyldan-core, in either mode, and is
always a unit (SHR-60). There is no second call for a child with a journal of
its own.

The collaborators a test replaces are the types of a traits class with
production defaults: the folders, the segment space, the boot source, the
process source and the UUID source of gyldan-files, and the watch. A segment
space in ordinary memory is in no folder, so a test whose traits name one
gives the space itself to `create` and `open`. The calls that take a path are
also offered with the boot source, the process source and the watch given by
the caller, for the tests of a layer above (SHR-9).

## Tests required

With the journals in a folder in memory and the segments in a segment space
in ordinary memory (SHR-4, SHR-5), unless marked. That segment space is the
test space of SHR-6, over the heap segments gyldan-generations supplies; only
the tests use it.

- The conformance suite of gyldan-core.
- SHR-40 and SHR-41: a power loss simulated at every write and every sync of a
  long run, by keeping only the bytes that were made durable. Each time the
  database opens to exactly the committed changes.
- SHR-42: the bringing up to date of a working copy interrupted at every
  step. The next open gives exactly the committed changes.
- SHR-43 and SHR-44: a rebuild interrupted at every step. No lock file is
  removed, renamed or replaced by any of them.
- SHR-28 and SHR-102: pause before replay, after intermediate candidate
  publications, and before final readiness. Affected live reads, fresh
  opens and new transactions refuse by name; none observes an intermediate
  candidate change number. Read-only checks take no lock or shared write.
  A read that captured a ready immutable view earlier can finish, and
  retained stale views remain readable throughout. Only complete final
  publication makes the new incarnation ready. Check the incarnation on
  both sides of capture, including replacement between observations.
  Healthy idle writable opens exclude rebuild; stale read ownership does
  not. Unrelated units retain their independence subject to SHR-28.
- After each recovery and each rebuild in these tests: a further commit
  succeeds; the next open says it opened the database as found (SHR-46); and
  a rebuild from the journals alone gives the same state.
- SHR-8: every file of a working copy removed, then an open to read and
  write: the same state, the built-in concepts and definitions included
  (SHR-71), and no journal's bytes changed.
- SHR-45: for a long random run, the segments made by replaying the journal
  into an empty folder have the same logical capacities and byte-for-byte
  used contents as the live ones, including required padding. Every segment
  retains its full configured physical capacity after sealing and replay.
- SHR-47 and SHR-48: after a simulated restart the sealed segments are not
  made again, the rebuild resumes at the transaction the newest seal
  records, and the unsealed segments come out as they were. A sealed segment
  that is then damaged is made again alone, byte for byte.
- SHR-34: the boot is recorded before a state is visible when it differs,
  and after a create and after a rebuild with nothing published. The next
  open in the same boot trusts the working copy.
- SHR-22: a count showing that a transaction start reads no record of a
  journal when nothing is missing.
- SHR-29: a count showing that each change takes each unit's lock once, and
  that the journal's writer and the store's writer work under that one lock.
- SHR-96: publish a rollover while delaying the seal worker before its
  header write and before its final sync. A later writer uses the published
  allocation mark to protect completed segments before any write, even
  without a valid durable seal. Mutable header reads go through the file
  handle. Filesystem read-only protection neither authorizes reuse nor
  skips seal/content validation. A permission-step failure after a valid
  durable seal leaves that seal valid and the commit acknowledged; that
  background failure alone does not make the session stale. A writable
  database can reopen finished protected segments using read capabilities.
- SHR-11 and SHR-13: count directory entries and common/kind-header bytes
  for directory-only, stem, root-journal filename and UUID opens, including
  trusted opens and an immediate reopen with an inventory already cached.
  Every open scans the whole directory, including other databases' files;
  a selector, cache, locator or manifest cannot bypass it. Check file UUIDs
  and owning unit/handle IDs in the inventory, with catalogue handling of
  temporary and unrelated files, damaged headers, I/O errors and concurrent
  creation/removal. Separate those reads from journal records, replay work
  and first-use body verification; the inventory alone reads no bodies.
  Read-only opening performs the same header scan without journal-record
  reads, replay, repair or new writer locks.
- SHR-14: a creation interrupted at every step. The folder then lists no
  database, or lists one that opens empty.
- SHR-10 and SHR-98: no database, one database with many child journals,
  and several databases in one directory. Directory-only open selects only
  the sole database and never a first entry from several. A stem and its
  root-journal filename select the same database; UUID selection agrees.
  A duplicate root journal for one database is a conflict. Listing retains
  damaged or incomplete sets and their problems rather than hiding them;
  their stem or root-journal filename can be absent when not established.
  Creation, later child units and rebuilds give the catalogue the same stem
  for every related file, with distinguishing suffixes and type extensions.
- SHR-19: a create at a place whose folders do not exist makes them, durably;
  an open and a listing of such a place make nothing.
- SHR-97: an allocation too large for the unit's configured segment size
  is refused before allocator or segment-file mutation. No dedicated larger
  segment is created, and ordinary failure/rollback handling remains intact.
- SHR-7 and SHR-65: opening a handle maps all existing segments in its
  selected active working set while unrelated units/databases remain
  unloaded. Fail each initial attachment in turn: expose no partial handle,
  release only attempt-owned resources and preserve existing views. Then
  create a later segment through another session/process and fail its first
  demand attachment in checked and unchecked access. Preserve the I/O
  operation, system code and file through shared and the wrapper; report
  no empty result or transaction outcome instead. A read-only/read failure
  leaves the session usable, and a later successful attachment can retry.
  After restart, an initially mapped segment may still require its first-use
  checksum check; perform it before returning a body pointer, in checked and
  unchecked access. Checksum damage is not translated into an I/O error, and
  mapping the handle does not force a checksum scan of every body. Reads of
  mapped, sufficiently validated segments retain their fast-path guarantees. Live views
  attach later growth under their normal capture rules; fixed historical
  views neither advance nor silently select another incarnation.
- SHR-33: a creation interrupted before its names are durable, then an open.
  The order of the folders' syncs shows that every name is durable before the
  first commit returns.
- SHR-16 and SHR-17: after every refused open in these tests, the folder's
  entries and the journals' bytes are as they were and the database still
  opens with its own journals. A refused open of an empty folder leaves it
  empty.
- SHR-18: a boot source that cannot say its boot. A create makes nothing, and
  an open is refused by name.
- SHR-49: a journal whose sync fails stops an open before anything is applied
  or rebuilt.
- SHR-32: the sync of a commit failed in each unit in turn. Nothing is
  published; the original error carries that handle UUID and transaction
  UUID. Every later change in every unit is refused as stale. A successful reopen
  applies confirmed commits; missing evidence does not become a claim that
  the attempt was not committed.
- SHR-100: after commit I/O failure or unknown outcome, retained objects and
  views remain readable, including a value not previously cached by a
  wrapper. New handle opening, starting a transaction and mutation through
  every affected session handle refuse as `stale_after_io_failure`. A fresh
  open is usable after recovery, while the old objects remain stale and
  readable; it never rebinds or revives them. Pending edits are not presented
  as proof of committed state. Keep those objects alive while a fresh session
  takes the writer and database-open locks needed for recovery or rebuild;
  the stale session retains no such lock after required cleanup, and its
  retained reads still work after the rebuild. Explicit
  close, a known non-I/O refusal and
  an unrelated read I/O error retain their existing behavior.
- SHR-99: after reopening the same location, look up committed numbered
  changes, committed unnumbered lifecycle operations, attempts proved not
  committed and attempts whose outcome is unknown. Query the wrong handle,
  a partial reader span and a still-live unfinished transaction without
  fabricating absence. Divergent copied folders with identical stored UUIDs
  give results from their own journals, with no cross-folder search; callers
  must query the original location to resolve its attempt. The query leaves
  every byte and published state unchanged, performs no replay or retry, and
  may scan a complete journal. A fresh retry has another UUID; it can receive
  the same local change number only after confirmed noncommit with no intervening
  numbered change on that handle consuming it. No-change transactions and
  unnumbered lifecycle operations consume no change number.
- SHR-75: each answer the journal can give for a change reaches the engine
  as durable, known not durable or not known, and never as a better answer
  than the journal gave.
- SHR-72: across all of these tests, no journal is ever shorter than its
  last returned commit, and no byte before that point changes.
- SHR-73: a journal whose record encoding is of an unknown version is
  refused as an unsupported format with nothing applied.
- SHR-90 and SHR-91: a journal holding committed, aborted and unfinished
  transactions, and commits that name writes as having changed nothing.
  Replay applies exactly the committed ones, in commit order, drops exactly
  the named writes, and gives each change its recorded number.
- SHR-71: the first transaction that touches an instance in the root's
  journal creates the built-in concepts and definitions.
- SHR-80: each problem the catalogue reports, set up, with the outcome SHR-80
  gives it and no other. Among them two journals of one unit, two root files
  of one unit, a missing or foreign parent, inconsistent parent lists, and
  logical handle ancestry that leads back to where it started.
- SHR-101: a root with an empty parent list, including one whose handle
  UUID equals the database UUID; children with ordered live and frozen links; and
  identical ancestry in all the unit's files, copied files, replacement
  files and committed creation records. Refuse self-parenting, indirect
  cycles and foreign parents. Same-tier stored references in either
  direction add no common-header edges or checksum dependencies.
- SHR-81 to SHR-83: a journal with a record that cannot be applied; a journal
  that ends before the working copy's mark; a journal that holds the mark's
  transaction and not the state's own record; a copy of a journal that went
  on separately and holds another transaction at the mark; a parent's
  journal from an older copy beside its child's journal as it is now, once
  for the making of the child and once for the base of a change of the
  child. Each is refused by its name.
- SHR-84: leftovers of an interrupted creation and of an interrupted rebuild
  are removed by the next successful open to read and write; an open that
  did not take the lock removes them when it first takes it; a file that
  only looks like one and holds a frame, or has its lock held, is kept; a
  refused open removes nothing.
- SHR-55 and SHR-56: a read-only open of a working copy that is missing,
  damaged or not trusted is refused by name and writes nothing, and succeeds
  after an open to read and write. A change made durable and not published
  is not seen by a read-only open until a writer publishes it.
- SHR-57: each change asked of a read-only database is refused with the state
  error, and a count shows that no lock was taken.
- SHR-58: a fixed handle held while the working copy is marked as replaced
  goes on reading its own state or is refused as replaced; every other read
  is refused as replaced.
- SHR-25 and SHR-26: two opens in one process take turns, the second refused
  while the first holds the lock; a change refused after it took some of its
  locks holds none afterwards, and the next attempt takes in what another
  writer committed meanwhile.
- SHR-9: each named point is reached, in order, in a commit, a change outside
  a transaction, a creation, a bringing up to date and a rebuild, with the
  unit it concerns.
- SHR-95: with the process source changed to stand for a fork while a
  transaction is open, every call on the storage, its handles and the
  transaction is refused by name, and letting go of the storage leaves every
  journal's bytes, every file and every lock as they were.
- Units, SHR-60 to SHR-69:
  - a child of each mode, whose changes are found only in its own journal and
    whose making and merges are found in the parent's;
  - parent and child opened again to the same state, and both written again;
  - one unit brought up to date, and one rebuilt, without the other;
  - a child's journal missing or damaged refuses that child and not its
    parent (SHR-11);
  - a merge refused when either lock is held;
  - a journal that no committed record names is passed over;
  - a parent and a child committed in turn: each numbers its own changes
    from its own count, and a merge takes the parent's next number (SHR-63,
    SHR-68);
  - a read through a child while its parent commits sees one state of each
    unit, and a transaction on the child keeps the states it started with
    (SHR-52).
- The tests gyldan-engine supplies for any store (ENG-140 there), which are
  each structure's model test (BPT-60, GROW-70, RADIX-50 and TABLE-70 of
  the structures' repositories) and the random run of all the structures
  together, run in a world this repository supplies for the store over
  segment files: in one process, and with a writer and readers in separate
  processes, each reader mapping the same files at addresses of its own.
- On disk, with real processes:
  - a writer killed outright at each named point of a commit (SHR-9), and at
    random instants;
  - a creation killed at random instants (SHR-14);
  - an open killed while it brings a working copy up to date and while it
    rebuilds (SHR-42, SHR-44);
  - several writers taking turns, and one refused while another holds the
    lock, for a transaction and for a change outside one (SHR-24);
  - an open to read and write made while another process holds the lock: it
    succeeds and reads what was last published (SHR-27);
  - a writer killed after its commit is durable and before it is published:
    another process, open all along, does not see the change until its own
    next transaction starts, which applies it and then commits after it
    (SHR-23);
  - two processes committing in different units at the same time (SHR-62);
  - a child made by one process, then listed and written by another that was
    open before the child was made (SHR-66);
  - a child lookup missing from the opening inventory, and a required file
    disappearing between discovery and attachment. Verify a single rescan,
    successful attachment when the published child is available, and the
    appropriate refusal when the child or its required file remains absent
    (SHR-66);
  - a rescan finding a required file of a live session missing or finding
    the same file UUID on a different physical file. Verify the storage
    refusal, stale-session transition and no writes to a replacement
    (SHR-66, SHR-100);
  - readers in other processes following a writer, each read whole;
  - readers reading as fast as they can while a writer commits: each lock can
    still be taken, the writer and a rebuild are not made to wait, and
    readers killed at random instants, their open included, leave nothing in
    the folder (SHR-50, SHR-54);
  - a rebuild under a reader, which is told the files were replaced;
  - a reader opening again and again while another process rebuilds, refused
    as rebuilding, not trusted or replaced as its observed state requires
    (SHR-59, SHR-102), never given an intermediate candidate;
  - a rebuild needed while another process holds the unit's lock, and one
    needed while another process has the database open to read and write and
    holds no lock: each open is refused and every file is as it was, and
    with no other open the next open rebuilds (SHR-28);
  - a process forked with a storage open and a transaction open on it: the
    child is refused every call and lets go of the storage, the journals and
    the parent's locks are as they were, and the parent then commits
    (SHR-95), on the systems that have `fork`;
  - the calls that take a path: a database created with a symbolic stem,
    listed with names and UUIDs, opened by directory alone when sole and by
    explicit selector when several, and a failure of the operating system raised under
    gyldan-shared's name with its operation, code and file (SHR-7);
  - a restart of the system simulated by a different boot identity.

## Out of scope

- The model's operations:
  [gyldan-engine](../../gyldan-engine/dev-docs/REQUIREMENTS.md).
- The journal's format and the common header.
- Reclaiming used space in segments. Sealed-file EOF truncation is deferred
  (SHR-103). Space within a journal is never reclaimed
  (SHR-72). Deleting a child handle removes its whole journal.
- Sharing a database between machines.

## Deferred

Not in the first build. Each is an addition that can be made later without
undoing what is built first.

- **A snapshot file:** a copy of the working state at one change, from which
  a rebuild could start in place of replaying a journal from its beginning.
  It would only shorten a rebuild. The journal is kept whole with it or
  without it (SHR-72).
- **Oversized objects/larger-segment creation and sealed-file EOF
  truncation.** The first build uses fixed configured segment sizes and
  retains full physical file capacity. These features and their future
  design work are recorded in
  [Deferred storage features](../../dev-docs/DEFERRED_STORAGE_FEATURES.md).

## Open decisions

Decision 1 is settled by SHR-32 and SHR-99: the error identifies the handle
and transaction, and core's diagnostic lookup reports the evidence after
reopening the same database location. Remaining numbering is kept stable.

Decision 2 is settled by SHR-28 and SHR-102. Healthy writable opens exclude a
rebuild even while idle. A rebuilding affected state is unavailable for live
reads and new transactions until complete final publication. Already captured
immutable views and retained stale snapshots keep their specified read
semantics. No open requirement decision remains in this repository.
