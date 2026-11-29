#include "crdtcxx/doc.h"

#include <random>

namespace crdt {

struct doc::impl {
    std::uint64_t actor_id = 0;
    std::uint64_t clock = 0;
};

namespace {
std::uint64_t random_actor_id() {
    std::random_device rd;
    std::mt19937_64 rng(rd());
    std::uint64_t id = 0;
    while (id == 0) {
        id = rng();
    }
    return id;
}
}  // namespace

doc::doc() : impl_(new impl()) { impl_->actor_id = random_actor_id(); }

doc::doc(std::uint64_t actor_id) : impl_(new impl()) {
    // Actor id 0 is reserved (it is the root node's id component).
    impl_->actor_id = actor_id == 0 ? 1 : actor_id;
}

doc::doc(doc&&) noexcept = default;
doc& doc::operator=(doc&&) noexcept = default;
doc::~doc() = default;

std::uint64_t doc::actor_id() const noexcept { return impl_->actor_id; }
std::uint64_t doc::clock() const noexcept { return impl_->clock; }
std::size_t doc::op_count() const noexcept { return 0; }
std::size_t doc::pending_count() const noexcept { return 0; }

}  // namespace crdt
