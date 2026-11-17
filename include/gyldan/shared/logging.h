#pragma once
#include <array>
#include <filesystem>
#include <mutex>
#include <optional>
#include <gyldan/files/append_file.h>
#include <gyldan/catalog/names.h>
#include <gyldan_log.h>

namespace gyldan::shared {
struct LoggingSettings {
    log::Level level = log::Level::warning;
    std::optional<files::FolderPath> directory;
};

// Per-database integration, separate from the generic logging library.
class DatabaseLogging {
    using Reporter = log::Reporter<files::AppendFile>;
    using Runtime = log::Runtime<log::DefaultBuild, Reporter>;

    class Output final : public log::Destination {
        std::string database_;
        std::uint64_t process_ = files::detail::NativeOperations::process_number();
        std::unique_ptr<Runtime> runtime_;
        std::array<Runtime::logger_type, 4> loggers_;

        const Runtime::logger_type &select(std::string_view category) const noexcept {
            if (category == "files") {
                return loggers_[0];
            }
            if (category == "mapped") {
                return loggers_[1];
            }
            if (category == "journal") {
                return loggers_[2];
            }
            return loggers_[3];
        }

      public:
        Output(files::AppendFile file, std::string database, log::Level threshold)
            : database_(std::move(database)),
              runtime_(std::make_unique<Runtime>(log::Settings{.default_threshold = threshold},
                                                 Reporter(std::move(file)))),
              loggers_{runtime_->logger("files"), runtime_->logger("mapped"),
                       runtime_->logger("journal"), runtime_->logger("shared")} {}

        ~Output() override {
            if (files::detail::NativeOperations::process_number() != process_) {
                // An inherited worker cannot be joined in a forked child.
                static_cast<void>(runtime_.release());
            }
        }

        auto log_context() const {
            return [this](log::RecordBuilder &entry) {
                entry.add("database", database_, "process", process_);
            };
        }

        bool enabled(std::string_view category, log::Level level) const noexcept override {
            return files::detail::NativeOperations::process_number() == process_ &&
                   select(category).enabled(level);
        }

        void submit(std::string_view category, log::Level level, std::source_location source,
                    std::string_view event, log::RecordBuilder fields) const override {
            log_context()(fields); // Producer only; the queue receives field snapshots.
            select(category).submit_fields(level, source, event, std::move(fields));
        }

        void capture_failed(std::exception_ptr cause,
                            std::source_location source) const noexcept override {
            loggers_[3].capture_failed(std::move(cause), source);
        }

        void set_level(log::Level level, std::string_view category) {
            if (category.empty()) {
                for (const auto &logger : loggers_) {
                    logger.set_threshold(level);
                }
            } else {
                select(category).set_threshold(level);
            }
        }

        void drain() {
            runtime_->stop_and_drain();
        }

        log::Statistics statistics() const {
            return runtime_->statistics();
        }

        std::optional<log::Failure> last_failure() const {
            return runtime_->last_failure();
        }
    };

    files::FolderPath shared_directory_;
    files::FileName root_;
    std::string database_;
    log::Channel route_ = log::Channel::create();
    mutable std::mutex mutex_;
    std::shared_ptr<Output> output_;
    std::filesystem::path path_;
    std::uint64_t process_ = files::detail::NativeOperations::process_number();

    void check_process() const {
        if (process_ != files::detail::NativeOperations::process_number()) {
            throw files::InvalidFileUse(files::FileUseFault::inherited);
        }
    }

  public:
    DatabaseLogging(files::FolderPath shared_directory, files::FileName root,
                    catalog::DatabaseId database)
        : shared_directory_(std::move(shared_directory)), root_(std::move(root)),
          database_(database.uuid().text()) {}

    std::string_view database_identity() const noexcept {
        return database_;
    }

    log::Channel logger(std::string_view category) const {
        return route_.category(category);
    }

    std::filesystem::path enable(log::Level level = log::Level::warning) {
        return enable_in(files::FolderPath::from_native(shared_directory_.native() / "logs"),
                         level);
    }

    std::filesystem::path enable_in(const files::FolderPath &directory,
                                    log::Level level = log::Level::warning) {
        check_process();
        if (level < log::Level::trace || level > log::Level::off) {
            throw std::invalid_argument("invalid logging level");
        }
        auto name = root_.native();
        name += ".log";
        auto file = files::AppendFile::open(directory, files::FileName::from_native(name));
        const auto actual = file.path();
        auto output = std::make_shared<Output>(std::move(file), database_, level);
        std::lock_guard held(mutex_);
        if (output_) {
            output_->drain();
        }
        output_ = std::move(output);
        path_ = actual;
        route_.connect(output_);
        return path_;
    }

    void disable() {
        check_process();
        std::lock_guard held(mutex_);
        route_.connect({});
        if (output_) {
            output_->drain();
        }
    }

    void set_level(log::Level level, std::string_view category = {}) {
        check_process();
        if (!category.empty() && category != "files" && category != "mapped" &&
            category != "journal" && category != "shared") {
            throw std::invalid_argument("unknown native logging category");
        }
        std::lock_guard held(mutex_);
        if (output_) {
            output_->set_level(level, category);
        }
    }

    log::Statistics statistics() const {
        check_process();
        std::lock_guard held(mutex_);
        return output_ ? output_->statistics()
                       : log::Statistics{log::EventCount{}, log::EventCount{}, log::EventCount{},
                                         log::EventCount{}};
    }

    std::optional<log::Failure> last_failure() const {
        check_process();
        std::lock_guard held(mutex_);
        return output_ ? output_->last_failure() : std::optional<log::Failure>{};
    }
};
} // namespace gyldan::shared
