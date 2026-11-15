# gyldan-shared: requirements

Status: 16 November 2026. Requirements, with proposed interfaces. A signature
marked *proposed* is a starting point for review, not a decision.

## Purpose

gyldan-shared is the database on files that several processes use at once. It
joins the engine to segment files and to the journal, and it owns everything
that only exists because there are files and other processes: opening a
folder, the writer's lock, making a change durable, recovering after a crash,
rebuilding after a power loss, and readers that follow a writer.

The journal is the truth. The segment files are a working copy that can
always be made again from it.

## Where it sits

- **Uses:** gyldan-engine, gyldan-core, gyldan-mapped, gyldan-journal,
  gyldan-catalog, gyldan-files and gyldan-base.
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
- **SHR-3.** Every file it touches is found, created and named through
  gyldan-catalog, and every operating-system call is gyldan-files'. So its
  logic runs on a folder in memory.

### Opening and creating

- **SHR-10.** A database is created in a folder and opened from one. A folder
  may hold several databases; opening names the one wanted unless there is
  only one.
- **SHR-11.** Opening asks the catalogue for the database's files and refuses
  to continue, by name, if a journal is missing or damaged. A missing or
  damaged segment file is not a reason to refuse; see SHR-40.
- **SHR-12.** A database can be opened to read and write, or to read only.
- **SHR-13.** When the working copy is to be trusted, opening costs time that
  does not grow with the size of the database or the length of its history.

### One writer

- **SHR-20.** One process writes a unit at a time (SHR-60). The writer's lock is taken when a
  transaction starts and given up when it ends, so several processes can have
  the database open to write and take turns.
- **SHR-21.** A transaction that cannot take the lock is refused at once, with
  the named error of gyldan-core.
- **SHR-22.** When a writer takes the lock it checks whether any journal holds
  changes the working copy lacks, by comparing the marks the working copy
  recorded with where each journal ends. Normally none does, and the check
  reads no journal.
- **SHR-23.** If a journal does hold more, the writer applies what is missing
  before it starts its own transaction.

### Durability

- **SHR-30.** A commit returns only when its record is durable in the journal.
- **SHR-31.** The record is made durable after the new state is fully built
  and before it is visible. A reader never sees a change that a power loss
  could take away.
- **SHR-32.** If the outcome of a commit is not known, the storage refuses
  further changes, and the next open settles it from the journal.

### Recovery

- **SHR-40.** Whatever state the working copy is in, opening a database gives
  exactly the changes the journal holds as committed: every one of them, and
  nothing else.
- **SHR-41.** A writer killed at any instant leaves a database that opens to
  that state.
- **SHR-42.** If the working copy is sound and only behind, the missing
  changes are applied to it.
- **SHR-43.** If the working copy is not to be trusted, or is missing or
  damaged, it is made again from the journal. A rebuild is prepared beside
  the old files and put in place only when complete, and the old files are
  marked as replaced first.
- **SHR-44.** A rebuild interrupted at any instant leaves a database that
  still opens, by rebuilding again.
- **SHR-45.** A working copy made by replaying the journal is byte for byte
  the one that committing the same changes made.
- **SHR-46.** Opening says which of these it did: opened as found, brought up
  to date, or rebuilt.
- **SHR-47.** After a restart of the system, sealed segments are kept and only
  the unsealed segment of each unit is made again, from that unit's journal
  since its last sealed segment. So the cost of a restart is bounded by one
  segment's worth of journal for each unit.
- **SHR-48.** A sealed segment found damaged is made again alone, and comes
  out byte for byte as it was (SHR-45), since later segments point into it.

### Readers

- **SHR-50.** A process that only reads takes no lock, writes nothing shared
  and never makes a writer wait.
- **SHR-51.** A reader sees a change as soon as it is published.
- **SHR-52.** Each read sees one published state. A handle fixed at a change
  sees that state for as long as it is held.
- **SHR-53.** A reader whose files have been replaced by a rebuild is told so,
  by name, and opens the database again. It is never left reading the old
  files as if they were current.
- **SHR-54.** A reader that ends, however it ends, leaves nothing behind that
  a writer has to clean up.

### Handles

- **SHR-60.** Each handle that is written independently is a unit of its own.
  It has its own journal, its own writer's lock and its own published state.
  A child handle's changes are journaled in its own journal and survive as
  the root handle's do.
- **SHR-61.** A unit recovers and rebuilds on its own. A handle nobody is
  using does not hold back the recovery of one that is.
- **SHR-62.** Writers in different units can commit at the same time, in
  different processes. Within one unit there is one writer at a time.
- **SHR-63.** A merge of a child into its parent takes both units' locks,
  always in the same order, and is one change in the parent.
- **SHR-64.** Making a child is a change in the parent's journal, so the
  parent's journal says which children it has.

### What is not kept

- **SHR-70.** Nothing is written to a journal about segments, and nothing in a
  segment is needed to read a journal.

## Interface (proposed)

Namespace `gyldan::shared`.

```cpp
enum class Access   { read_write, read_only };
enum class Opened   { as_found, brought_up_to_date, rebuilt };          // SHR-46

struct Options {
    base::ByteCount segment_size;
};

struct OpenedDatabase {
    std::unique_ptr<core::Storage> storage;
    Opened opened;
    catalog::DatabaseId database;
};

template<files::Folder Folder>
class Database {
public:
    static OpenedDatabase create(Folder&, Options = {});
    static OpenedDatabase open(Folder&, Access = Access::read_write, Options = {});
    static OpenedDatabase open(Folder&, catalog::DatabaseId, Access = Access::read_write, Options = {});

    // What the folder holds, without opening anything.
    static std::vector<catalog::DatabaseFiles> list(Folder&);
};

enum class Refusal {
    no_database, several_databases, journal_missing, journal_damaged, files_replaced,
    read_only, unsupported_format,
};
class DatabaseRefused : public std::runtime_error {
public:
    Refusal refusal() const noexcept;
};
```

`core::WriterBusy` and `core::CommitOutcomeUnknown` are raised as gyldan-core
defines them.

The collaborators a test replaces are template parameters with production
defaults: the folder, the boot source and the UUID source of gyldan-files.

## Tests required

On a folder in memory unless marked.

- The conformance suite of gyldan-core.
- SHR-40 and SHR-41: a power loss simulated at every write and every sync of a
  long run, by keeping only the bytes that were made durable. Each time the
  database opens to exactly the committed changes.
- SHR-43 and SHR-44: a rebuild interrupted at every step.
- SHR-45: for a long random run, the segments made by replaying the journal
  into an empty folder are byte for byte the live ones.
- SHR-22: a count showing that a transaction start reads no journal when
  nothing is missing.
- SHR-13: a count showing that opening reads a bounded number of bytes.
- On disk, with real processes:
  - a writer killed outright at each named point of a commit;
  - several writers taking turns, and one refused while another holds the
    lock;
  - readers in other processes following a writer, each read whole;
  - a rebuild under a reader, which is told the files were replaced;
  - a restart of the system simulated by a different boot identity.

## Out of scope

- The model's operations:
  [gyldan-engine](../../gyldan-engine/dev-docs/REQUIREMENTS.md).
- The journal's format and the common header.
- Reclaiming space in segments or in journals.
- Sharing a database between machines.

## Deferred

Not in the first build. Each is an addition that can be made later without
undoing what is built first.

- **A snapshot file:** a copy of the working state at one change, with the
  journal kept only from there on. In the first build a journal is kept
  whole.

## Open decisions

None.
