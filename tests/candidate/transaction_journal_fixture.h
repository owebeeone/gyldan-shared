#pragma once
#include "transaction_ranges.h"

namespace gyldan::shared::candidate::test {
namespace j = journal;
namespace f = files;
namespace c = catalog;
using Count = base::ByteCount;

template <class Folder> struct Fixture {
    using File = typename Folder::file;
    using Lock = typename Folder::lock;
    using Reopen = j::FileReopener<Folder>;
    using Traits = j::JournalTraits<File, Lock, f::FixedProcess, Reopen>;
    Folder &folder;
    f::SystemUuidSource ids;
    f::FixedProcess process = f::FixedProcess::identified_by(ids.next());
    c::CommonHeader header{c::FileKind::journal(),
                           j::format_version,
                           c::CommonVersion::current(),
                           c::DatabaseId::from_uuid(ids.next()),
                           c::FileId::from_uuid(ids.next()),
                           c::UnitId::from_uuid(ids.next()),
                           c::FileRole::root_journal,
                           c::Coordinates::none(),
                           {},
                           {}};
    c::Catalog<c::CatalogTraits<Folder>> catalog{folder, j::kind_readers()};
    Lock held{typename Lock::name_type{
        folder, f::FileName::from_native(
                    std::string(c::lock_file_of(header.database, header.unit).text()))}};
    c::NamingContext context{c::DatabaseStem::from_text("stream"),
                             {header.database, header.unit, {}}};
    f::FileName name;

    explicit Fixture(Folder &dir, j::RecordEncoding encoding = j::RecordEncoding::of(1))
        : folder(dir), name(j::create_journal(catalog, context, header, [&] {
              j::JournalHeader format;
              format.records = encoding;
              return format;
          }()).name) {}

    auto writer(Count buffer) {
        return j::JournalWriter<Traits>::open(folder.open(name), held, process,
                                              Reopen{&folder, name},
                                              j::WriterOptions{buffer, range_limits});
    }

    auto file() {
        return folder.open(name);
    }

    auto temp() {
        return private_scratch(folder, {Count::mebibytes(128), Count::kibibytes(4)});
    }
};

} // namespace gyldan::shared::candidate::test
