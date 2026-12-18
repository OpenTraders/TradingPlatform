#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"

namespace tp::engine {

SubmitResult Engine::replay(const DuplicateKey &held) const {
  if (!held.same_params) {
    return refuse(domain::RejectCode::key_conflict,
                  "request key already used with other parameters");
  }
  return orders_.at(held.existing); // every recorded order is kept (recover_orders, submit)
}

} // namespace tp::engine
