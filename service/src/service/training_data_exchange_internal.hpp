#pragma once

#include "training_database.hpp"

namespace llavon::service::training_exchange {

void initialize_schema(training_database::Database& database);
bool has_training_references(training_database::Database& database, std::int64_t id);
// Caller owns a write transaction. Historical rows remain encrypted and linked.
void retire_or_delete(training_database::Database& database, std::int64_t id);

}  // namespace llavon::service::training_exchange
