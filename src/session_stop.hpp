#pragma once

#include "flock/t3.hpp"
#include "flock/types.hpp"

#include <string>
#include <vector>

namespace flockv0 {
enum class SessionExit { removed, left };
struct SessionStop {
    struct Queued {
        Id participant;
        SessionTarget target;
        std::string run;
    };
    Id participation = 0, cutoff = 0, stoppedChildSessions = 0;
    // Messages the stopped Bots queued in their Sessions, cancelled once after the stop commits.
    std::vector<Queued> queued;
};
}
