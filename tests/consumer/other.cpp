#include <gyldan/shared/journal_adapter.h>
#include <gyldan/shared/native_store.h>
bool other() { return gyldan::mapped::SegmentSize::allows(gyldan::shared::ByteCount::kibibytes(64)); }
