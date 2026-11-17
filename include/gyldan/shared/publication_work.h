// Pre-admitted background work is completed per candidate, never globally.
#pragma once

namespace gyldan::shared {
class PublicationWork {
  public:
    virtual ~PublicationWork() = default;
    // Native writer cleanup precedes this notification on success and failure.
    // It only changes ticket state and wakes its executor: no I/O, allocation,
    // locks held by the publisher, or reclassification of the commit result.
    virtual void finished() noexcept = 0;
};
} // namespace gyldan::shared
