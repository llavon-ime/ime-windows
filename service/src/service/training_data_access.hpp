#pragma once

#include <cstddef>
#include <mutex>

namespace llavon::service {

// A counter rather than a mutex held by the caller: training starts on one
// thread and finishes on another. Leases may safely cross that boundary.
struct TrainingDataActivity {
    std::mutex mutex;
    std::size_t training_readers = 0;
};

}  // namespace llavon::service
