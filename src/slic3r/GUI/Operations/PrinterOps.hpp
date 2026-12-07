#pragma once

#include "Outcome.hpp"

#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/Utils/ElegooCc2Protocol.hpp"
#include "slic3r/Utils/Flashforge.hpp"
#include "slic3r/Utils/PrintHostJob.hpp"
#include "slic3r/Utils/PrintHostSlots.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {
class MachineObject;
class PresetBundle;
class PrintHost;
}

// Printing and the printer: the dialogs the Print button opens, the print host's connection test, and the job and status
// of the printer the Device tab is connected to. Each does what the button, the connection dialog's Test button, or the
// Device tab's controls do for a person, for the printer selected as it stands.
namespace Slic3r { namespace GUI { namespace Ops {

// The dialog a print or send call opens: the Print dialog of a printer on the Bambu network or with printer agents
// (SelectMachineDialog), the dialog that sends to such a printer's storage (SendToPrinterDialog), or the print host's
// upload dialog (Send G-code to printer host).
enum class PrintDialog { Print, Storage, HostUpload };

struct PrintRoute
{
    PrintDialog dialog = PrintDialog::HostUpload;
    // The Print button's action the call stands for, whose rule (MainFrame::print_action_enabled()) must hold before
    // the dialog opens; none for a send to a print host, whose upload slices the plate itself.
    std::optional<MainFrame::PrintSelectType> action;
};

// The route of a print call (`send` false: print_start) or a send call (printer_send), for the current plate or with
// `all` every plate, from `offered`, the actions the Print button offers for the selected printer
// (MainFrame::available_print_actions()), so that a call is what the button's action of that name does. `has_print_host`:
// the printer's print_host address is not empty, whether or not the project has objects.
// Refuses: all_plates_not_offered (the button offers no such action for every plate), no_print_host (a route through a
// print host and no address).
Outcome<PrintRoute> print_route(bool send, bool all, const std::vector<MainFrame::PrintSelectType>& offered, bool has_print_host);

struct OpenPrintDialogArgs
{
    bool               send = false;
    std::optional<int> plate; // made the current plate first; none: the current plate
    bool               all = false;
};
// Opens the dialog of the call's route, as the Print button's action does: it applies the slicing result and asks the
// button's rule for the action, then runs the button's own handler. A refusal after the named plate was selected makes
// the plate that was current before current again. The dialog is modal, so this returns once it closes; what is printed
// or sent is what the person, or a client's dialog_answer, chooses there. UI thread.
// Refuses: what print_route() gives, no_such_plate, plate_not_selected, not_sliced (the button would be disabled for
// the action).
Outcome<Done> open_print_dialog(const OpenPrintDialogArgs& args);

// Why the print host `host`, at the address `address`, cannot be tested, or none: no_print_host (no host of that type,
// or an empty address), host_cannot_be_tested (its kind has no test, can_test() false).
std::optional<Refusal> host_test_refusal(const PrintHost* host, const std::string& address);

struct HostTested
{
    bool        ok = false;
    std::string message; // the Test button's message, in the app's language
};
// Asks the selected printer's print host, as its connection settings stand, whether it answers, as the Test button of
// the printer's connection dialog does. It opens no dialog: where the button goes on to a cloud host's login, this
// stops at the failed test, with the host's message. The UI waits while the host is asked. UI thread.
// Refuses: what host_test_refusal() gives.
Outcome<HostTested> test_print_host();

// The kind of filament slots a print host feeds: none, a Flashforge printer's IFS material station (through the
// local API, which needs the printer's serial number and check code), or an Elegoo Centauri Carbon 2's CANVAS.
enum class HostSlotsKind { None, FlashforgeIfs, ElegooCanvas };

struct HostSlots
{
    HostSlotsKind                       kind = HostSlotsKind::None;
    bool                                material_station = false; // Flashforge: the printer reports an IFS
    std::vector<FlashforgeMaterialSlot> flashforge;               // FlashforgeIfs
    std::vector<ElegooCanvasTray>       canvas;                   // ElegooCanvas
};
// Reads the filament slots of the selected printer's print host, as its upload dialog reads them, asking the printer.
// The UI waits while it is asked. UI thread.
// Refuses: no_print_host, slots_not_offered (a host with no slots: neither a Flashforge with its serial number and check
// code nor a CC2), and a failed read under its print_host_slots_failure_code() (no_credentials, unreachable,
// auth_failed, no_serial, bad_reply) with the host's message.
Outcome<HostSlots> read_host_slots();

struct HostUploadArgs
{
    std::optional<int> plate; // made the current plate first; none: the current plate
    std::string        filename; // empty: the name the upload dialog offers
    bool               start_print = false;
    // The plate's filaments (SlotAssignment::tool from 0) onto the slots: a Flashforge slot's id, or a CANVAS tray's
    // place in HostSlots::canvas from 1. None: the dialog's automatic mapping.
    std::optional<std::vector<SlotAssignment>> mapping;
    // The host's options; none: the dialog's default. Flashforge: leveling, time_lapse, use_material_station,
    // flow_calibration. ElegooLink: time_lapse, leveling (heated bed leveling).
    std::optional<bool> leveling, time_lapse, use_material_station, flow_calibration;
};
struct HostUploadQueued
{
    HostSlotsKind               kind = HostSlotsKind::None;
    std::vector<SlotAssignment> mapping;       // the mapping sent, a CANVAS tray as its place in the list from 0
    size_t                      queue_row = 0; // the upload queue's row the upload takes, from 0
};
// Uploads the plate to the selected printer's print host with no dialog, as its upload dialog's Upload, or Upload and
// Print with start_print, does with the answers given: the slots read and the mapping checked as the dialog checks it,
// then the upload queued (Plater::send_gcode_legacy() with answers), which runs in the background as a row of the
// upload queue. A refusal after the named plate was selected makes the plate that was current before current again.
// UI thread.
// Refuses: no_print_host, host_not_supported (a host other than a Flashforge with local API credentials or an
// ElegooLink host), no_such_plate, plate_not_selected, not_sliced, what read_host_slots() gives for a failed read,
// no_material_station (use_material_station on a printer without one), a mapping that does not fit under its
// SlotMappingProblem code (unmapped_filament, no_such_filament, no_such_slot, empty_slot, material_mismatch),
// mapping_not_offered (a mapping for a host with no slots), upload_not_queued.
Outcome<HostUploadQueued> upload_to_host(const HostUploadArgs& args);

// The printer the Device tab is connected to (DeviceManager::get_selected_machine()), or null with none. UI thread.
MachineObject* connected_printer();

// The Device tab's job buttons.
enum class JobCommand { Pause, Resume, Stop };

// Why `command` is not sent to `printer`, or none: no_printer_connected (null), printer_state (its state, print_status,
// does not allow the command: can_pause(), can_resume() or can_abort()), resume_at_printer (a job that resumes only at
// the printer, in the sentence the Device tab's Resume shows for it).
std::optional<Refusal> job_command_refusal(MachineObject* printer, JobCommand command);

struct JobCommandSent
{
    std::string printer; // its name
    std::string state;   // the state it was in when the command was sent
};
// Sends `command` to `printer` as the Device tab's button does, without the tab's question before a stop. The printer's
// new state arrives when it reports. UI thread.
// Refuses: what job_command_refusal() gives, what job_command_failure() gives for a command not sent.
Outcome<JobCommandSent> send_job_command(MachineObject* printer, JobCommand command);

// What a non-zero return of MachineObject::publish_json() means: command_not_supported for a command the printer's agent
// has no translation for, or a capability the printer lacks (for which publish_json() has shown the app's notice, as for
// a person's click), else not_sent with the code.
Refusal job_command_failure(int published);

// The printer's model as the Device tab names it, untranslated, or empty where the tab would say "Unknown". The vendors'
// models are read only through a `bundle` that is not null.
std::string printer_model_name(const MachineObject& printer, const PresetBundle* bundle);

// A temperature the Device tab shows, and its target; none where the tab shows a blank.
struct Temperature
{
    std::optional<float> current, target;
};

// Whether `printer` (connected_printer()) is one a printer agent reports for: not null, and not connected through the
// stub agent (OrcaPrinterAgent) that a printer with no agent of its own connects through, which reports nothing.
bool printer_reports(const MachineObject* printer);
// The refusal of a job command to a printer connected through the stub agent, which would take it and send nothing.
Refusal printer_not_reporting();

// The selected printer's print host where it reads the printer's job itself: a Flashforge printer with its serial number
// and check code (the local API), an Elegoo Centauri Carbon 2 (its MQTT broker). printer_status and the job commands use
// it for a printer no agent reports for (printer_reports()).
struct HostJobTarget
{
    std::string                         name;  // the printer preset's name
    std::string                         model; // its printer_model
    std::string                         kind;  // "flashforge" or "elegoo_cc2"
    std::shared_ptr<DynamicPrintConfig> config;
    std::shared_ptr<PrintHost>          host; // made from `config`
};
// The selected printer's HostJobTarget. UI thread.
// Refuses: no_print_host, no_credentials (a Flashforge without its serial number or check code), host_not_supported.
Outcome<HostJobTarget> host_job_target();
// The job the printer reports, asked over the network: on the calling thread, which should not be the UI thread.
// Refuses: unreachable, auth_failed, no_serial (a CC2 whose serial number could not be read), bad_reply.
Outcome<PrintHostJobStatus> read_host_job(const HostJobTarget& target);
// Sends `command` to the printer's job, read first as read_host_job() reads it, where the job's state allows it
// (print_host_job_allows()). The calling thread, which should not be the UI thread.
// Refuses: what read_host_job() gives, printer_state (naming the job's state), not_sent (the printer did not take it).
Outcome<JobCommandSent> send_host_job_command(const HostJobTarget& target, JobCommand command);

// What the Device tab's status shows for the connected printer.
struct PrinterStatus
{
    std::string              name;
    std::string              model;        // printer_model_name(); empty: unknown
    std::string              printer_type; // the model's id, as the printer reports it
    bool                     online = false;
    std::string              state; // print_status: IDLE, PREPARE, RUNNING, PAUSE, FINISH, FAILED...
    int                      stage = 0; // mc_print_stage, a number: its name is translated
    int                      percent = 0;
    int                      remaining_seconds = 0;
    int                      layer = 0, total_layers = 0;
    std::string              file; // the job's name (subtask_name)
    int                      error_code = 0;
    std::vector<Temperature> nozzles; // one per nozzle
    Temperature              bed, chamber;
};
// What `printer` holds for the Device tab, read without publishing anything; none with no printer. The serial number is
// not in it. UI thread.
std::optional<PrinterStatus> printer_status(MachineObject* printer);

}}} // namespace Slic3r::GUI::Ops
