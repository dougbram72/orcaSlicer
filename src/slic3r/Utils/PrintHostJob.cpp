#include "PrintHostJob.hpp"

namespace Slic3r {

const char* print_host_job_state_id(PrintHostJobState state)
{
    switch (state) {
    case PrintHostJobState::Unknown: return "unknown";
    case PrintHostJobState::Idle: return "idle";
    case PrintHostJobState::Preparing: return "preparing";
    case PrintHostJobState::Printing: return "printing";
    case PrintHostJobState::Pausing: return "pausing";
    case PrintHostJobState::Paused: return "paused";
    case PrintHostJobState::Resuming: return "resuming";
    case PrintHostJobState::Stopping: return "stopping";
    case PrintHostJobState::Stopped: return "stopped";
    case PrintHostJobState::Finished: return "finished";
    case PrintHostJobState::Busy: return "busy";
    case PrintHostJobState::Error: return "error";
    }
    return "unknown";
}

const char* print_host_job_state_device_name(PrintHostJobState state)
{
    switch (state) {
    case PrintHostJobState::Idle: return "IDLE";
    case PrintHostJobState::Preparing: return "PREPARE";
    case PrintHostJobState::Printing:
    case PrintHostJobState::Pausing:
    case PrintHostJobState::Resuming:
    case PrintHostJobState::Stopping: return "RUNNING";
    case PrintHostJobState::Paused: return "PAUSE";
    case PrintHostJobState::Finished: return "FINISH";
    case PrintHostJobState::Stopped:
    case PrintHostJobState::Error: return "FAILED";
    case PrintHostJobState::Busy: return "BUSY";
    case PrintHostJobState::Unknown: break;
    }
    return "UNKNOWN";
}

bool print_host_job_allows(PrintHostJobState state, PrintHostJobCommand command)
{
    switch (command) {
    case PrintHostJobCommand::Pause: return state == PrintHostJobState::Printing;
    case PrintHostJobCommand::Resume: return state == PrintHostJobState::Paused;
    case PrintHostJobCommand::Stop:
        return state == PrintHostJobState::Preparing || state == PrintHostJobState::Printing || state == PrintHostJobState::Pausing ||
               state == PrintHostJobState::Paused || state == PrintHostJobState::Resuming;
    }
    return false;
}

} // namespace Slic3r
