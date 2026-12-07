#pragma once

#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

// The job a print host that reports one is running (a Flashforge printer over its local API, an Elegoo Centauri Carbon 2
// over its MQTT broker), read from the printer, and the commands that pause, resume and stop it. Each host's class reads
// and commands its printer; this is what they share, with no GUI and no network: what printer_status and the print_*
// job commands of the MCP server read and send for a printer that no printer agent reports for.

// The job's state, the same for every host.
enum class PrintHostJobState {
    Unknown,   // a state this code does not know
    Idle,      // no job
    Preparing, // a job that has not started printing: heating, levelling, downloading the file
    Printing,
    Pausing,
    Paused,
    Resuming,
    Stopping,
    Stopped,  // the job was stopped (cancelled)
    Finished, // the job printed to its end
    Busy,     // the printer is doing something other than a job: calibrating, loading filament, updating
    Error,
};
// The state's stable id ("printing"), and the Device tab's name for it where it has one (RUNNING), else in capitals.
const char* print_host_job_state_id(PrintHostJobState state);
const char* print_host_job_state_device_name(PrintHostJobState state);

enum class PrintHostJobCommand { Pause, Resume, Stop };
// Whether the printer takes `command` in `state`: pause a job printing, resume a paused one, stop one preparing, printing,
// pausing, paused or resuming.
bool print_host_job_allows(PrintHostJobState state, PrintHostJobCommand command);

struct PrintHostJobTemperature
{
    std::optional<float> current, target;
};

// What the printer reports of its job; none where it reports nothing of the kind.
struct PrintHostJobStatus
{
    PrintHostJobState        state = PrintHostJobState::Unknown;
    std::string              printer_state; // the state as the printer gives it: "printing", or "2/2075" (status/sub-status)
    std::string              file;          // the job's file, empty with none
    std::optional<int>       percent;       // 0 to 100
    std::optional<int>       layer, total_layers;
    std::optional<int>       elapsed_seconds, remaining_seconds;
    PrintHostJobTemperature  nozzle, bed, chamber;
    std::optional<int>       active_slot; // the slot feeding the nozzle, numbered as printer_list_slots numbers it, from 1
    std::vector<std::string> errors;      // the printer's error codes, empty with none
};

} // namespace Slic3r
