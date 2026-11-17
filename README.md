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

Creation makes `.gyldan` beneath the supplied path and requires Files' durable
recursive-directory capability. Windows currently returns an explicit unsupported
directory-barrier error; native tests with an existing directory do not claim
that complete creation guarantee. Opening and listing create no directories.

`OpenedDatabase` owns the Core facade and reports its logical database identity
and open disposition. `storage->opened()` reports units admitted so far.
`storage->as_core()` borrows the ordinary Core storage; moving the wrapper into
`into_core()` transfers an owning Core value while retaining native session
services. Root bootstrap is ordinary journalled change 1; the first changing
caller commit is 2.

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

Debug, Release and Linux sanitizer presets use the same tests as GCI. Tests
include exported Core conformance on real native storage, public factory and
recovery integration, an ordinary-heap segment binding, source rules, isolated
headers, and source/installed package consumers. GCI snapshots all working
dependencies and runs hosts in parallel; heavy profiles sharing one Pi must
be staggered to avoid exhausting its compiler resources.

## Implementation state

The native Core conformance suite and composed public API have passed local
MSVC tests. Provider integration and final all-platform qualification continue.
The native controller now uses the coordinated checkpoint, private-overlay and
physical-replacement interfaces for certified sealed restart and individual
segment repair. Composed local tests cover roots and children, damaged and
truncated bodies, retained healthy members and later canonical writes. Final
cross-platform and recovery-boundary qualification remains in progress.
No GitHub Actions are run or checked for this work.

See [API](dev-docs/API.md), [requirements](dev-docs/REQUIREMENTS.md),
[decisions](dev-docs/IMPLEMENTATION_DECISIONS.md), and
[validation evidence](dev-docs/Validation.md).
