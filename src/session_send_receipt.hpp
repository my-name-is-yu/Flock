#pragma once

#include "flock/run_ref.hpp"
#include "flock/session_ref.hpp"
#include "flock/types.hpp"
#include <string>

namespace flockv0 {
struct SessionSendOutcome {
    enum class Status { Started, Queued, Unsent, NotAccepted, Unknown } status = Status::Unknown;
    RunRef run;
    std::string detail;
};

struct SessionSendReceipt {
    std::string bot;
    SessionTarget target;
    std::string title;
    SessionSendOutcome outcome;
    int step = -1;
    std::string requestId;
    bool notify = true;
    bool hasAttachments = false;
    // False when the message only shares information: the Bot wakes for a question from its Run, not for the Run's end.
    bool wakeOnEnd = true;
    // The send launched a new Session for the Bot.
    bool launched = false;
};
}
