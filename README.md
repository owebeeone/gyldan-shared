# gyldan-shared

C++23 assembly of the common Gyldan Engine over native mapped segments,
Catalog discovery, Files capabilities and per-unit journals.

```cpp
#include <gyldan/shared/shared.h>

auto database = gyldan::shared::create(
    "./data", gyldan::shared::DatabaseStem::from_text("example"));
auto root = database.storage->get_handle("main");
root.start_transaction();
root.set_store("message", gyldan::core::Key::none(),
               gyldan::core::Value::string("hello"));
root.commit();

auto reader = gyldan::shared::open("./data", gyldan::shared::Access::read_only);
auto value = reader.storage->get_handle("main").try_get_store("message");
```

Pass `Options` to create or open to set the per-workspace streamed scratch
threshold. Each session chooses its own value. For example, to use 64 MiB,

```cpp
gyldan::shared::Options options;
options.transaction_memory_bytes = gyldan::shared::ByteCount::mebibytes(64);
auto db = gyldan::shared::open("./data", gyldan::shared::Access::read_write, options);
```

The default is 64 MiB. Zero spills immediately. Admission reserves the smaller
of this allowance and the scratch quota, then allocates pages on demand.
The threshold includes private indexes. Writable native recovery uses it
for each pinned replay plan's slot checks, creation lookup and ordered
journal locations. Pages are allocated on demand and spill to an unnamed
temporary file in the database folder. Temporary space must be available
for overflow. Read-only opens do not create scratch. Recovery may hold a
plan per source unit. The encoding 5 commit decoder, model receiver, live
writer and durable journal writes have separate storage requirements.

Creation makes `.gyldan` beneath the supplied path and requires Files' durable
recursive-directory capability. Files now supports this path on local Windows
NTFS with ordinary directory write permissions. ReFS and unqualified Windows
routes retain an explicit unsupported directory-barrier error. Fresh creation
and reopen evidence is recorded in
[Windows creation validation](../gyldan-shared-py/dev-docs/WINDOWS_CREATION_VALIDATION.md).
Opening and listing create no directories.

Normal writer preparation retries retain their original unit-writer proof and
seed independent Mapped contexts from validated bindings. Unchanged namespace
names avoid rescanning unrelated catalog headers; changed names require full
discovery and the previously admitted physical/header identities must still
match. Retry replay still verifies intern IDs, preserves operation order and
starts with fresh mappings and allocation/holder indexes. This reuse does not
cross a writer authority boundary or replace the private-rebuild protocol.

`OpenedDatabase` owns the Core facade and reports its logical database identity
and open disposition. `storage->opened()` reports units admitted so far.
`storage->as_core()` borrows the ordinary Core storage; moving the wrapper into
`into_core()` transfers an owning Core value while retaining native session
services. Root bootstrap is ordinary journalled change 1; the first changing
caller commit is 2.

For a hierarchy view, call `storage->handle_relationships()`. Main is first
and has no parents. Each other row gives a UUID and its ordered parent UUIDs.
The first parent owns the registration. Catalog headers identify potential
parents, whose committed registries supply the links. Listing skips deleted
children and does not open leaf handles or fetch their versions. The result
is a navigation hint. It holds no leases on the listed children and can
change between discovery and opening a handle.

## Delete a child handle

**Deletion is permanent.** It removes the handle's journal and segments, and
changes that were not merged elsewhere are lost.

```cpp
auto session = gyldan::shared::open("./data");
auto result = session.storage->delete_handle(child_uuid);
if (result.state == gyldan::shared::HandleState::waiting) {
    // A reader or writer still has the handle open. Its files go when it closes.
}
```

- The request is recorded in Main's journal first. From then on every session
  and process refuses new work on the handle with `handle_deleted`. A
  transaction already admitted may finish.
- Files are removed when nobody has the handle open. `delete_handle` tries at
  once. After that, any writable session finishes the work in the background,
  including one opened after a crash.
- Call `delete_handle` again at any time. It returns the original operation ID
  and the current state.
- Values already merged into other handles stay there with their history.
- Main is refused with `main_handle`. A handle with children raises
  `HandleHasChildren`, which lists them. Delete those first.
- `handle_state(uuid)` returns `active`, `waiting`, `deleted` or `unknown`.
  `pending_deletions()` lists handles whose files remain. `unused_handles()`
  lists handles without children that nobody has open, and needs a writable
  session. It is a hint, not a reservation.
- Lock files stay on disk. So does a small record in Main's journal, which
  keeps the UUID from being used again.

If `DeletionUncertain` is raised, storage failed before the request was
confirmed. Retry on the same catalog.

## Build and consume

Native database logging is explicitly enabled per opened storage:

```cpp
auto logfile = gyldan::shared::enable_logging(*database.storage, gyldan::log::Level::debug);
auto logger = database.storage->logger(root, "shared");
GYLDAN_LOG_INFO(logger, "application.ready", "label", root.label());
gyldan::shared::set_log_level(*database.storage, gyldan::log::Level::warning, "files");
gyldan::shared::disable_logging(*database.storage);
```

The default is `.gyldan/logs/<full-root-journal-filename>.log` beneath the open
path. `enable_logging_in(storage, FolderPath, level)` selects a different
directory; both forms create missing directories and append to existing output.
Entries carry database and process identity automatically. Bound handle views
and Mapped unit/file contexts add handle identity on the producer. Native
delivery writes to the file in the background, without invoking Python.

For recovery logs, set `Sources<Traits>::logging` before calling the templated
`Database<Traits>::open`/`create`; logging starts after root-journal selection.
Pre-selection failures still return their normal errors. The initial creation
bootstrap precedes that selection. Logging failures have independent counters
and evidence through `storage.logging().statistics()` and `.last_failure()`.
`disable_logging` drains accepted entries without requesting disk durability.
Python-native bindings are not implemented by this change.

The `logging-debug` and `logging-release` presets run the focused logging and
multi-process native append tests. The ordinary presets retain the full suite.

The public templates are provided by `gyldan::shared`. Native Files operations
and Core's generated foundation remain compiled dependencies.

```cmake
find_package(gyldan-shared CONFIG REQUIRED)
target_link_libraries(application PRIVATE gyldan::shared)
```

The source tree uses conventional `include/`, `cmake/`, `tests/` and `dev-docs/`
directories. Sibling workspace dependencies, `GYLDAN_DEPENDENCY_ROOT`, and
installed CMake packages are supported.

```console
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

The `release-unchecked` preset runs the same tests with the test-only
`GYLDAN_TEST_UNCHECKED` option, which selects unchecked default storage
policies for faster routine runs; see the gyldan-store README.

Debug, Release and Linux sanitizer presets use the same tests as GCI. Tests
include exported Core conformance on real native storage, public factory and
recovery integration, an ordinary-heap segment binding, source rules, isolated
headers, and source/installed package consumers. GCI snapshots all working
dependencies and runs hosts in parallel; heavy profiles sharing one Pi must
run serially, with one compiler job, to avoid exhausting its resources.

## Implementation state

18 November 2026. Archived Shared **E (`7ffc53f1…`) passed all 13 configured
profiles: 24 fresh JUnit reports, 1,104 tests, zero failures, errors or skips**.
This includes eleven normal Debug/Release profiles and GCC/Clang ASan/UBSan on
WSL: Windows 10/11 NTFS/ReFS, WSL GCC/Clang, native ARM64 Mac, x86-64 Mac through
Rosetta, and native ARM64 Pi with ext4/XFS/Btrfs fixtures. The four standalone
providers passed **88 reports / 5,918 tests** on the eleven normal profiles.

E derives from immutable D by replacing only `tests/native_open_test.cpp`
(`ba50d0f2…`). The correction compares exact directory membership independent
of enumeration order, retains logical identity and original recovery/payload
checks, and tests reversed listings and changed membership/identity. It fixes
the earlier D Btrfs assertion without changing production behavior. All 615
entries in the other 17 members match the providers' BFDF capsule exactly.
Later workspace logging/dependency changes, including the logging surface
described above, are **not qualified by these archived results**.

Pi primary Debug/Release builds ran on XFS; the verified same artifacts then
executed complete CTest on real ext4/Btrfs fixtures with fresh XML, source rules
and consumer checks. Those filesystem runs are not separate primary builds.
One job, Debug `-g1` with assertions, no-pipe compilation, XFS compiler temps
and process-only FD 4096 settings kept resource usage bounded. Rosetta is not
separate Intel hardware. Those archived Windows results predate the local NTFS
creation fix described above, and controlled fault/process tests do not prove every device's power-cut
behavior. Exact hashes, audit paths and environment limits are in
[validation](dev-docs/Validation.md). No GitHub Actions were run or checked.

See [API](dev-docs/API.md), [requirements](dev-docs/REQUIREMENTS.md),
[decisions](dev-docs/IMPLEMENTATION_DECISIONS.md), and
[validation evidence](dev-docs/Validation.md).
