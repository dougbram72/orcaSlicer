#include "PrinterOps.hpp"

#include "Outcome.hpp"
#include "PlateOps.hpp"

#include "slic3r/GUI/DeviceCore/DevBed.h"
#include "slic3r/GUI/DeviceCore/DevConfig.h"
#include "slic3r/GUI/DeviceCore/DevConfigUtil.h"
#include "slic3r/GUI/DeviceCore/DevDefs.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/Event.hpp"
#include "slic3r/GUI/GLToolbar.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PrintHostDialogs.hpp"
#include "slic3r/Utils/ElegooCc2Protocol.hpp"
#include "slic3r/Utils/ElegooLink.hpp"
#include "slic3r/Utils/Flashforge.hpp"
#include "slic3r/Utils/IPrinterAgent.hpp"
#include "slic3r/Utils/NetworkAgentFactory.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "slic3r/Utils/PrintHostJob.hpp"
#include "slic3r/Utils/PrintHostSlots.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectTask.hpp"

#include <algorithm>
#include <cassert>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <wx/app.h>
#include <wx/busycursor.h>
#include <wx/string.h>
#include <wx/thread.h>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

Refusal no_print_host()
{
    return {RefusalKind::Precondition, "no_print_host",
            L("This printer has no print host. Set one in the printer's connection settings.")};
}

Refusal not_sliced(bool all)
{
    if (all)
        return {RefusalKind::Precondition, "not_sliced",
                L("Not every plate is sliced and ready to print. Slice all plates first.")};
    return {RefusalKind::Precondition, "not_sliced", L("The plate is not sliced and ready to print. Slice it first.")};
}

// The edited printer preset's print_host address, which the print host routes and the host test need.
std::string print_host_address(const DynamicPrintConfig& config)
{
    const auto* host = config.option<ConfigOptionString>("print_host");
    return host != nullptr ? host->value : std::string();
}

} // namespace

Outcome<PrintRoute> print_route(bool send, bool all, const std::vector<MainFrame::PrintSelectType>& offered, bool has_print_host)
{
    const auto has = [&](MainFrame::PrintSelectType action) { return std::find(offered.begin(), offered.end(), action) != offered.end(); };
    // A printer on the Bambu network or with printer agents is offered Send; one through a print host is not.
    const bool network = has(MainFrame::eSendToPrinter);
    PrintRoute route;
    if (send) {
        if (all) {
            if (!has(MainFrame::eSendToPrinterAll))
                return Refusal{RefusalKind::Precondition, "all_plates_not_offered",
                               L("For this printer the Print button offers no action on all plates. Name one plate.")};
            route = {PrintDialog::Storage, MainFrame::eSendToPrinterAll};
        } else if (network)
            route = {PrintDialog::Storage, MainFrame::eSendToPrinter};
        else
            route = {PrintDialog::HostUpload, std::nullopt};
    } else if (all) {
        if (!has(MainFrame::ePrintAll))
            return Refusal{RefusalKind::Precondition, "all_plates_not_offered",
                           L("For this printer the Print button offers no action on all plates. Name one plate.")};
        route = {network ? PrintDialog::Print : PrintDialog::HostUpload, MainFrame::ePrintAll};
    } else if (has(MainFrame::ePrintPlate))
        route = {network ? PrintDialog::Print : PrintDialog::HostUpload, MainFrame::ePrintPlate};
    else
        // Another vendor's printer: the button's Print is the host's upload.
        route = {PrintDialog::HostUpload, MainFrame::eSendGcode};
    if (route.dialog == PrintDialog::HostUpload && !has_print_host)
        return no_print_host();
    return route;
}

Outcome<Done> open_print_dialog(const OpenPrintDialogArgs& args)
{
    assert(wxThread::IsMain());
    MainFrame&                  frame  = *wxGetApp().mainframe;
    Plater&                     plater = *wxGetApp().plater();
    const std::string           host   = print_host_address(wxGetApp().preset_bundle->printers.get_edited_preset().config);
    const Outcome<PrintRoute>   route  = print_route(args.send, args.all, frame.available_print_actions(), !host.empty());
    if (!route)
        return route.refusal();

    const int previous = plater.get_partplate_list().get_curr_plate_index();
    if (args.plate)
        if (const Outcome<Done> selected = select_plate({*args.plate}); !selected)
            return selected.refusal();
    const std::optional<MainFrame::PrintSelectType> action = route.value().action;
    if (action) {
        // What the button's click does before it opens anything: the slicing result applied, then its rule asked.
        plater.apply_background_progress();
        if (!frame.print_action_enabled(*action)) {
            if (args.plate && *args.plate != previous)
                plater.select_plate(previous);
            return not_sliced(args.all);
        }
    }

    // The button's own call. Print plate and Print all go through the plater's handler of the button's event, which
    // opens the Print dialog or the host's upload as the printer has it.
    if (action == MainFrame::ePrintPlate || action == MainFrame::ePrintAll) {
        SimpleEvent event(action == MainFrame::ePrintAll ? EVT_GLTOOLBAR_PRINT_ALL : EVT_GLTOOLBAR_PRINT_PLATE);
        plater.GetEventHandler()->ProcessEvent(event);
    } else if (route.value().dialog == PrintDialog::Storage)
        plater.send_to_printer(args.all);
    else
        plater.send_gcode_legacy();
    return Done{};
}

std::optional<Refusal> host_test_refusal(const PrintHost* host, const std::string& address)
{
    // The connection dialog fills in a cloud host's own address, so an empty one is no print host for any kind.
    if (host == nullptr || address.empty())
        return no_print_host();
    if (!host->can_test())
        return Refusal{RefusalKind::Precondition, "host_cannot_be_tested",
                       L("This printer's kind of print host has no connection test.")};
    return std::nullopt;
}

Outcome<HostTested> test_print_host()
{
    assert(wxThread::IsMain());
    // A copy, as the connection dialog tests its own: nothing the host reads or keeps reaches the preset.
    DynamicPrintConfig               config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    const std::unique_ptr<PrintHost> host(PrintHost::get_print_host(&config));
    if (std::optional<Refusal> refusal = host_test_refusal(host.get(), print_host_address(config)))
        return *refusal;
    wxString message;
    bool     ok = false;
    {
        // The test blocks the UI, as the Test button's does.
        wxBusyCursor wait;
        ok = host->test(message);
    }
    return HostTested{ok, into_u8(ok ? host->get_test_ok_msg() : host->get_test_failed_msg(message))};
}

namespace {

// The selected printer's print host and the kind of slots it feeds; null for none.
struct SlotHost
{
    DynamicPrintConfig         config;
    std::unique_ptr<PrintHost> host;
    HostSlotsKind              kind = HostSlotsKind::None;
    bool                       flashforge_without_credentials = false;
};

SlotHost slot_host()
{
    SlotHost out;
    // A copy, as the upload dialog's host is made from one: nothing the host reads or keeps reaches the preset.
    out.config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    out.host.reset(PrintHost::get_print_host(&out.config));
    if (const auto* flashforge = dynamic_cast<const Flashforge*>(out.host.get())) {
        const auto* serial = out.config.option<ConfigOptionString>("flashforge_serial_number");
        const auto* code   = out.config.option<ConfigOptionString>("printhost_apikey");
        if (serial != nullptr && !serial->value.empty() && code != nullptr && !code->value.empty())
            out.kind = HostSlotsKind::FlashforgeIfs;
        else
            out.flashforge_without_credentials = true;
    } else if (const auto* elegoo = dynamic_cast<const ElegooLink*>(out.host.get()); elegoo != nullptr && elegoo->is_cc2())
        out.kind = HostSlotsKind::ElegooCanvas;
    return out;
}

Refusal slots_failure(PrintHostSlotsFailure failure, const wxString& message)
{
    const char* code = print_host_slots_failure_code(failure);
    return Refusal{RefusalKind::Precondition, *code != '\0' ? code : "bad_reply",
                   L("The printer's filament slots could not be read: %1%"), {into_u8(message)}};
}

Outcome<HostSlots> read_slots(const SlotHost& target)
{
    HostSlots slots;
    slots.kind = target.kind;
    wxString              message;
    PrintHostSlotsFailure failure = PrintHostSlotsFailure::BadReply;
    // The read blocks the UI, as the upload dialog's does.
    wxBusyCursor wait;
    if (target.kind == HostSlotsKind::FlashforgeIfs) {
        if (!static_cast<const Flashforge*>(target.host.get())->fetch_material_slots(slots.flashforge, &slots.material_station, message, &failure))
            return slots_failure(failure, message);
    } else if (target.kind == HostSlotsKind::ElegooCanvas) {
        if (!static_cast<const ElegooLink*>(target.host.get())->fetch_canvas_trays(slots.canvas, message, &failure))
            return slots_failure(failure, message);
    }
    return slots;
}

// A mapping problem in the numbers the upload dialog shows: filaments from 1, and a CANVAS tray from 1.
Refusal mapping_refusal(const SlotMappingProblem& problem, HostSlotsKind kind)
{
    const std::string              code = problem.code;
    const int                      slot = kind == HostSlotsKind::ElegooCanvas ? problem.slot + 1 : problem.slot;
    const std::vector<std::string> args{std::to_string(problem.tool + 1), std::to_string(slot)};
    if (code == "unmapped_filament")
        return {RefusalKind::Precondition, problem.code, L("Filament %1% of the plate has no slot. Map every filament the plate uses."), args};
    if (code == "no_such_filament")
        return {RefusalKind::Precondition, problem.code, L("The plate does not use filament %1%."), args};
    if (code == "no_such_slot")
        return {RefusalKind::Precondition, problem.code, L("The printer has no slot %2%, named for filament %1%."), args};
    if (code == "empty_slot")
        return {RefusalKind::Precondition, problem.code, L("Slot %2%, named for filament %1%, holds no filament."), args};
    return {RefusalKind::Precondition, problem.code, L("Slot %2% holds a material that filament %1% does not print with."), args};
}

} // namespace

Outcome<HostSlots> read_host_slots()
{
    assert(wxThread::IsMain());
    const SlotHost target = slot_host();
    if (target.host == nullptr || print_host_address(target.config).empty())
        return no_print_host();
    if (target.flashforge_without_credentials)
        return Refusal{RefusalKind::Precondition, "no_credentials",
                       L("This Flashforge printer has no serial number and check code, which reading its slots needs. Set them in "
                         "the printer's connection settings.")};
    if (target.kind == HostSlotsKind::None)
        return Refusal{RefusalKind::Precondition, "slots_not_offered", L("This printer's print host has no filament slots to read.")};
    return read_slots(target);
}

Outcome<HostUploadQueued> upload_to_host(const HostUploadArgs& args)
{
    assert(wxThread::IsMain());
    Plater&        plater = *wxGetApp().plater();
    const SlotHost target = slot_host();
    if (target.host == nullptr || print_host_address(target.config).empty())
        return no_print_host();
    const bool elegoo = dynamic_cast<const ElegooLink*>(target.host.get()) != nullptr;
    if (target.kind != HostSlotsKind::FlashforgeIfs && !elegoo)
        return Refusal{RefusalKind::Precondition, "host_not_supported",
                       L("Uploading without a dialog is offered for a Flashforge printer with its serial number and check code, and "
                         "for an ElegooLink printer. Use printer_send for this printer.")};
    if (args.mapping && target.kind == HostSlotsKind::None)
        return Refusal{RefusalKind::Precondition, "mapping_not_offered", L("This printer's print host has no filament slots to map.")};

    const int previous = plater.get_partplate_list().get_curr_plate_index();
    if (args.plate)
        if (const Outcome<Done> selected = select_plate({*args.plate}); !selected)
            return selected.refusal();
    const auto restore = [&](Refusal why) {
        if (args.plate && *args.plate != previous)
            plater.select_plate(previous);
        return why;
    };
    plater.apply_background_progress();
    PartPlate* plate = plater.get_partplate_list().get_curr_plate();
    if (plate == nullptr || !plate->is_slice_result_ready_for_print())
        return restore(not_sliced(false));

    const Outcome<HostSlots> slots = read_slots(target);
    if (!slots)
        return restore(slots.refusal());

    const std::vector<FilamentInfo> filaments = plater.plate_send_filaments(PLATE_CURRENT_IDX);
    HostUploadQueued                queued;
    queued.kind = target.kind;
    HostUploadAnswers answers;
    answers.filename    = args.filename;
    answers.start_print = args.start_print;
    if (target.kind == HostSlotsKind::FlashforgeIfs) {
        const bool manual = wxGetApp().preset_bundle->full_config().opt_bool("manual_filament_change");
        FlashforgeUploadOptions options;
        options.leveling_before_print = args.leveling.value_or(true);
        options.time_lapse_video      = args.time_lapse.value_or(false);
        options.flow_calibration      = args.flow_calibration.value_or(false);
        options.use_material_station  = args.use_material_station.value_or(slots.value().material_station && !manual);
        if (options.use_material_station && !slots.value().material_station)
            return restore(Refusal{RefusalKind::Precondition, "no_material_station", L("This printer reports no IFS material station.")});
        if (options.use_material_station) {
            queued.mapping = args.mapping ? *args.mapping : flashforge_auto_mapping(slots.value().flashforge, filaments);
            if (const auto problem = check_flashforge_mapping(filaments, slots.value().flashforge, queued.mapping))
                return restore(mapping_refusal(*problem, target.kind));
        } else if (args.mapping)
            return restore(Refusal{RefusalKind::Precondition, "mapping_not_offered",
                                   L("A mapping needs the IFS material station in use.")});
        answers.extended_info = flashforge_upload_info(options, filaments, slots.value().flashforge, queued.mapping);
    } else {
        ElegooUploadOptions options;
        options.bed_type            = static_cast<int>(BedType::btPTE);
        options.time_lapse          = args.time_lapse.value_or(false);
        options.heated_bed_leveling = args.leveling.value_or(false);
        if (target.kind == HostSlotsKind::ElegooCanvas) {
            if (args.mapping) {
                queued.mapping = *args.mapping;
                for (SlotAssignment& entry : queued.mapping)
                    --entry.slot;
            } else
                queued.mapping = cc2_auto_mapping(slots.value().canvas, filaments);
            if (const auto problem = check_cc2_mapping(filaments, slots.value().canvas, queued.mapping))
                return restore(mapping_refusal(*problem, target.kind));
        }
        answers.extended_info = elegoo_upload_info(options, target.kind == HostSlotsKind::ElegooCanvas, slots.value().canvas, queued.mapping);
    }

    const PrintHostQueueDialog* queue = wxGetApp().mainframe->printhost_queue_dlg();
    queued.queue_row                  = queue != nullptr ? queue->job_count() : 0;
    if (!plater.send_gcode_legacy(PLATE_CURRENT_IDX, nullptr, &answers))
        return restore(Refusal{RefusalKind::Precondition, "upload_not_queued", L("The upload could not be started.")});
    return queued;
}

MachineObject* connected_printer()
{
    assert(wxThread::IsMain());
    DeviceManager* devices = wxGetApp().getDeviceManager();
    return devices != nullptr ? devices->get_selected_machine() : nullptr;
}

std::optional<Refusal> job_command_refusal(MachineObject* printer, JobCommand command)
{
    if (printer == nullptr)
        return Refusal{RefusalKind::Precondition, "no_printer_connected",
                       L("No printer is connected. Connect one on the Device tab.")};
    // The state the Device tab's buttons are enabled in, each with its own sentence.
    switch (command) {
    case JobCommand::Pause:
        if (!printer->can_pause())
            return Refusal{RefusalKind::Precondition, "printer_state", L("The printer's state is %1%, in which its print cannot be paused."),
                           {printer->print_status}};
        break;
    case JobCommand::Resume:
        if (!printer->can_resume())
            return Refusal{RefusalKind::Precondition, "printer_state", L("The printer's state is %1%, in which no print is paused to resume."),
                           {printer->print_status}};
        if (printer->resume_only_at_printer())
            return Refusal{RefusalKind::Precondition, "resume_at_printer",
                           L("To ensure your safety, certain processing tasks (such as laser) can only be resumed on printer.")};
        break;
    case JobCommand::Stop:
        if (!printer->can_abort())
            return Refusal{RefusalKind::Precondition, "printer_state", L("The printer's state is %1%, in which no print runs to stop."),
                           {printer->print_status}};
        break;
    }
    return std::nullopt;
}

Refusal job_command_failure(int published)
{
    if (published == ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED || published == ORCA_NETWORK_ERR_CAP_NOT_AVAILABLE)
        return Refusal{RefusalKind::Failed, "command_not_supported", L("The printer does not support this command.")};
    return Refusal{RefusalKind::Failed, "not_sent", L("The command was not sent to the printer (error %1%)."), {std::to_string(published)}};
}

Outcome<JobCommandSent> send_job_command(MachineObject* printer, JobCommand command)
{
    if (std::optional<Refusal> refusal = job_command_refusal(printer, command))
        return *refusal;
    JobCommandSent sent{printer->get_dev_name(), printer->print_status};
    const int published = command == JobCommand::Pause  ? printer->command_task_pause() :
                          command == JobCommand::Resume ? printer->command_task_resume() :
                                                          printer->command_task_abort();
    if (published != 0)
        return job_command_failure(published);
    return sent;
}

bool printer_reports(const MachineObject* printer)
{
    return printer != nullptr && printer->printer_agent_id != ORCA_PRINTER_AGENT_ID;
}

Refusal printer_not_reporting()
{
    return {RefusalKind::Precondition, "printer_not_reporting",
            L("The Device tab's printer is connected through an agent that reports nothing and sends no commands, and its print "
              "host reports no job.")};
}

Outcome<HostJobTarget> host_job_target()
{
    assert(wxThread::IsMain());
    SlotHost found = slot_host();
    if (found.host == nullptr || print_host_address(found.config).empty())
        return no_print_host();
    if (found.flashforge_without_credentials)
        return Refusal{RefusalKind::Precondition, "no_credentials",
                       L("This Flashforge printer has no serial number and check code, which reading its job needs. Set them in "
                         "the printer's connection settings.")};
    if (found.kind == HostSlotsKind::None)
        return Refusal{RefusalKind::Precondition, "host_not_supported",
                       L("This printer's print host reports no job. Connect the printer on the Device tab to read it.")};
    HostJobTarget target;
    const Preset& preset = wxGetApp().preset_bundle->printers.get_edited_preset();
    target.name          = preset.name;
    target.model         = normalize_elegoo_printer_model(found.config.opt_string("printer_model"));
    target.kind          = found.kind == HostSlotsKind::FlashforgeIfs ? "flashforge" : "elegoo_cc2";
    target.config        = std::make_shared<DynamicPrintConfig>(std::move(found.config));
    // The host keeps what it read of the config it was made from, so it is made again from the copy it is kept with.
    target.host.reset(PrintHost::get_print_host(target.config.get()));
    return target;
}

namespace {

Refusal host_job_failure(PrintHostSlotsFailure failure, const wxString& message)
{
    const char* code = print_host_slots_failure_code(failure);
    return Refusal{RefusalKind::Precondition, *code != '\0' ? code : "bad_reply", L("The printer's job could not be read: %1%"),
                   {into_u8(message)}};
}

PrintHostJobCommand host_command(JobCommand command)
{
    return command == JobCommand::Pause ? PrintHostJobCommand::Pause : command == JobCommand::Resume ? PrintHostJobCommand::Resume : PrintHostJobCommand::Stop;
}

} // namespace

Outcome<PrintHostJobStatus> read_host_job(const HostJobTarget& target)
{
    PrintHostJobStatus    status;
    wxString              message;
    PrintHostSlotsFailure failure = PrintHostSlotsFailure::BadReply;
    const bool            read    = target.kind == "flashforge" ?
                                        static_cast<const Flashforge*>(target.host.get())->fetch_job_status(status, message, &failure) :
                                        static_cast<const ElegooLink*>(target.host.get())->fetch_job_status(status, message, &failure);
    if (!read)
        return host_job_failure(failure, message);
    return status;
}

Outcome<JobCommandSent> send_host_job_command(const HostJobTarget& target, JobCommand command)
{
    const Outcome<PrintHostJobStatus> status = read_host_job(target);
    if (!status)
        return status.refusal();
    const PrintHostJobState state = status.value().state;
    if (!print_host_job_allows(state, host_command(command))) {
        const char* why = command == JobCommand::Pause  ? L("The printer's state is %1%, in which its print cannot be paused.") :
                          command == JobCommand::Resume ? L("The printer's state is %1%, in which no print is paused to resume.") :
                                                          L("The printer's state is %1%, in which no print runs to stop.");
        return Refusal{RefusalKind::Precondition, "printer_state", why, {print_host_job_state_id(state)}};
    }
    wxString              message;
    PrintHostSlotsFailure failure = PrintHostSlotsFailure::BadReply;
    const bool            sent    = target.kind == "flashforge" ?
                                        static_cast<const Flashforge*>(target.host.get())->send_job_command(host_command(command), message, &failure) :
                                        static_cast<const ElegooLink*>(target.host.get())->send_job_command(host_command(command), message, &failure);
    if (!sent) {
        if (failure == PrintHostSlotsFailure::Unreachable)
            return host_job_failure(failure, message);
        return Refusal{RefusalKind::Precondition, "not_sent", L("The printer did not take the command: %1%"), {into_u8(message)}};
    }
    return JobCommandSent{target.name, print_host_job_state_id(state)};
}

std::string printer_model_name(const MachineObject& printer, const PresetBundle* bundle)
{
    // As MachineObject::get_printer_type_display_str() names it, without its translated "Unknown".
    std::string name = DevPrinterConfigUtil::get_printer_display_name(printer.printer_type);
    if (name.empty() && bundle != nullptr)
        for (const auto& [vendor_id, vendor] : bundle->vendors)
            for (const auto& model : vendor.models)
                if (model.model_id == printer.printer_type)
                    name = model.name;
    if (name.empty() && printer.printer_type == "orcasonar")
        name = "OrcaSonar Printer";
    return name;
}

std::optional<PrinterStatus> printer_status(MachineObject* printer)
{
    if (printer == nullptr)
        return std::nullopt;
    PrinterStatus status;
    status.name = printer->get_dev_name();
    // The app's preset bundle, which a unit test, with no app of OrcaSlicer's, has none of.
    const GUI_App* app       = dynamic_cast<const GUI_App*>(wxTheApp);
    status.model             = printer_model_name(*printer, app != nullptr ? app->preset_bundle : nullptr);
    status.printer_type      = printer->printer_type;
    status.online            = printer->is_online();
    status.state             = printer->print_status;
    status.stage             = printer->mc_print_stage;
    status.percent           = printer->mc_print_percent;
    status.remaining_seconds = printer->mc_left_time;
    status.layer             = printer->curr_layer;
    status.total_layers      = printer->total_layers;
    status.file              = printer->subtask_name;
    status.error_code        = printer->print_error;
    // The Device tab's temperature fields: a nozzle per extruder, the bed, and the chamber's current temperature on the
    // X1 series and its target where the printer lets it be set, blank otherwise.
    if (const DevExtderSystem* extruders = printer->GetExtderSystem())
        for (int id = 0; id < extruders->GetTotalExtderCount(); ++id)
            status.nozzles.push_back({float(extruders->GetNozzleTempCurrent(id)), float(extruders->GetNozzleTempTarget(id))});
    if (DevBed* bed = printer->GetBed())
        status.bed = {bed->GetBedTemp(), bed->GetBedTempTarget()};
    if (printer->get_printer_series() == PrinterSeries::SERIES_X1)
        status.chamber.current = printer->chamber_temp;
    if (const DevConfig* config = printer->GetConfig(); config != nullptr && config->SupportChamberEdit())
        status.chamber.target = printer->chamber_temp_target;
    return status;
}

}}} // namespace Slic3r::GUI::Ops
