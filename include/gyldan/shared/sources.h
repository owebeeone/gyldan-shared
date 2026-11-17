// One source instance supplies model, journal and file identities. Copies of
// this adapter share its state, including scripted sources used in tests.
#pragma once
#include <memory>
#include <mutex>
#include <gyldan/base/uuid_source.h>
#include <gyldan/files/files.h>

namespace gyldan::shared {
using SystemBoot = files::SystemBoot;
using SystemProcess = files::SystemProcess;
using SystemUuidSource = files::SystemUuidSource;
using BootIdentity = files::BootIdentity;
using ProcessIdentity = files::ProcessIdentity;
using FixedBoot = files::FixedBoot;
using FixedProcess = files::FixedProcess;

template <base::UuidSource Source = SystemUuidSource> class SharedUuidSource {
    struct State {
        Source source;
        std::mutex mutex;

        explicit State(Source supplied) : source(std::move(supplied)) {}
    };

    std::shared_ptr<State> state_;

  public:
    SharedUuidSource()
        requires std::default_initializable<Source>
        : SharedUuidSource(Source{}) {}

    explicit SharedUuidSource(Source source) : state_(std::make_shared<State>(std::move(source))) {}

    base::Uuid next() {
        std::lock_guard guard(state_->mutex);
        return state_->source.next();
    }
};
} // namespace gyldan::shared
