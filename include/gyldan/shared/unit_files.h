// Catalog owns names and headers, Journal owns its creation image, and the
// supplied segment space owns every working-copy byte.
#pragma once
#include <limits>
#include <gyldan/core/record_codec.h>
#include <gyldan/journal/journal.h>
#include <gyldan/shared/authority.h>
#include <gyldan/shared/discovery.h>
#include <gyldan/shared/location.h>

namespace gyldan::shared {
inline journal::JournalHeader application_journal_header() {
    constexpr auto version = core::NumericCodec::to_external(core::record_encoding_version);
    static_assert(version <= std::numeric_limits<std::uint32_t>::max());
    journal::JournalHeader header;
    header.records = journal::RecordEncoding::of(static_cast<std::uint32_t>(version));
    return header;
}

inline bool is_previous_journal_encoding(const journal::JournalHeader &header) {
    const auto current = application_journal_header();
    return header.frames == current.frames && header.records != current.records &&
           (header.records == journal::RecordEncoding::of(1) ||
            header.records == journal::RecordEncoding::of(2) ||
            header.records == journal::RecordEncoding::of(3) ||
            header.records == journal::RecordEncoding::of(4));
}

class JournalUpgradeRequired : public DatabaseRefused {
    std::string message_;

  public:
    JournalUpgradeRequired(const journal::JournalHeader &format, const catalog::KnownFile &known)
        : DatabaseRefused(Refusal::journal_upgrade_required, known.header.unit, known.header.file),
          message_("Journal frames " + std::to_string(base::NumberAccess::raw(format.frames)) +
                   ", records " + std::to_string(base::NumberAccess::raw(format.records)) +
                   " require an upgrade. Run gyldan-journal-upgrade.") {}

    const char *what() const noexcept override {
        return message_.c_str();
    }
};

template <files::Folder Folder>
void verify_journal_header(Folder &folder, const catalog::KnownFile &known) {
    auto file = folder.open(known.name, {files::FileAccess::read_only});
    if (file.physical() != known.physical) {
        throw DatabaseRefused(Refusal::files_replaced, known.header.unit, known.header.file);
    }
    const auto [common, format] = journal::inspect_header(file);
    if (common != known.header) {
        throw DatabaseRefused(Refusal::journal_mismatch, known.header.unit, known.header.file);
    }
    if (is_previous_journal_encoding(format)) {
        throw JournalUpgradeRequired(format, known);
    }
    const auto current = application_journal_header();
    if (format.frames != current.frames || format.records != current.records) {
        throw DatabaseRefused(Refusal::unsupported_format, known.header.unit, known.header.file);
    }
}

template <class Space> struct PreparedUnit {
    mapped::UnitSpec spec;
    catalog::Created journal;
    Space space;
};

template <class Space, files::Folder Folder, files::BootSource Boot, base::UuidSource Uuids,
          Watch Observer = NoWatch>
class UnitFiles {
    Folder folder_;
    Boot boot_;
    Uuids uuids_;
    Observer watch_;

  public:
    UnitFiles(Folder folder, Boot boot, Uuids uuids, Observer observer = {})
        : folder_(std::move(folder)), boot_(std::move(boot)), uuids_(std::move(uuids)),
          watch_(std::move(observer)) {}

    template <class Proof>
    PreparedUnit<Space> create(catalog::NamingContext naming, const Proof &proof,
                               const Options &options = {},
                               mapped::Availability availability = mapped::Availability::ready,
                               journal::JournalHeader header = application_journal_header()) {
        const auto capacity = segment_size(options);
        const auto layout = tree_layout(options);
        if (boot_.current().is_none()) {
            throw DatabaseRefused(Refusal::boot_unknown);
        }
        proof.check_exclusive();
        if (proof.database() != naming.handle.database || proof.unit() != naming.handle.unit ||
            proof.purpose() != AuthorityPurpose::unit_writer) {
            throw AuthorityRefused(AuthorityFault::wrong_purpose);
        }
        catalog::Catalog<catalog::CatalogTraits<Folder>> catalog(folder_, discovery_kind_readers());
        const auto &owner = naming.handle;
        const catalog::CommonHeader common{
            catalog::FileKind::journal(),
            journal::format_version,
            catalog::CommonVersion::current(),
            owner.database,
            catalog::FileId::from_uuid(uuids_.next()),
            owner.unit,
            owner.parents.empty() ? catalog::FileRole::root_journal
                                  : catalog::FileRole::unit_journal,
            catalog::Coordinates::none(),
            owner.parents,
            {}};
        auto journal = journal::create_journal(catalog, naming, common, header);
        if (journal.outcome != files::Creation::created) {
            throw DatabaseRefused(Refusal::role_conflict, owner.unit);
        }
        // Catalog creation has made both journal contents and its name durable.
        // No mapped file exists until that operation succeeds.
        watch_.reached(Point::journal_made, owner.unit);
        mapped::UnitSpec spec{std::move(naming),
                              catalog::WorkingSetId::from_uuid(uuids_.next()),
                              generations::Tier::of(1),
                              capacity,
                              availability,
                              mapped::Incarnation::first(),
                              std::nullopt,
                              layout};
        auto space = Space::create_unit(folder_, spec, boot_, uuids_);
        space.record_boot();
        watch_.reached(Point::working_copy_made, spec.naming.handle.unit);
        return {std::move(spec), std::move(journal), std::move(space)};
    }
};
} // namespace gyldan::shared
