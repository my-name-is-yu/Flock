#pragma once
#include "flock/json.hpp"
#include "flock/types.hpp"

namespace flockv0 {
class Store;
class Database;

// Per-request inference, tool, and T3 usage read from the existing records. A request is a conversation message
// together with the wake and invitation turns that bill to the same model budget. The report holds only counts,
// times, and identifiers, never message text or credentials.
class UsageReport {
public:
    explicit UsageReport(Store&);
    Json report(Seconds since = 0) const;
private:
    Database& database_;
};
}
