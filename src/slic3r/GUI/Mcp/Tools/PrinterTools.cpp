// The place Printers and prints. printer_list_models, printer_install and printer_uninstall: what the Printer
// Selection dialog lists and its Confirm installs, on the operations of GUI/Operations/InstallOps.hpp. The printing
// commands: print_start and printer_send open the dialog the Print button's Print and Send open for the selected
// printer, and printer_test_host asks the printer's print host whether it answers, as the Test button of its
// connection dialog does. What is printed or sent is left to the dialog, which a client answers with the dialog
// tools. printer_status reads what the Device tab shows of the printer it is connected to, and print_pause,
// print_resume and print_stop send that printer the tab's job commands. printer_list_slots and printer_upload are the
// upload dialog's work without the dialog, for the print hosts that feed several filaments (a Flashforge IFS, an
// Elegoo CANVAS): the slots read from the printer, and an upload with the mapping and options given as arguments.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/NativeCommandMenuItems.hpp"
#include "slic3r/GUI/NativeCommands.hpp"
#include "slic3r/GUI/Operations/InstallOps.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/Operations/PrinterOps.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PrintHostDialogs.hpp"
#include "slic3r/Utils/ElegooCc2Protocol.hpp"
#include "slic3r/Utils/Flashforge.hpp"
#include "slic3r/Utils/PrintHostJob.hpp"
#include "slic3r/Utils/PrintHostSlots.hpp"

#include "libslic3r/ProjectTask.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstddef>
#include <chrono>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// Runs `load` on a thread of its own with a flag that turns true once the call is cancelled (job_cancel, a stop of
// the replay or script it runs in, the app closing), which the load of the vendors reads between vendors.
template<class Result> Result cancellable(ToolContext& ctx, const std::function<Result(const std::atomic<bool>*)>& load)
{
    std::atomic<bool>   cancel{false};
    std::future<Result> result = std::async(std::launch::async, [&load, &cancel] { return load(&cancel); });
    while (result.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready)
        if (ctx.cancelled())
            cancel = true;
    return result.get();
}

// What the install commands reply when an operation refuses: the names a refusal carries under the key that says
// what they are, and the preset tools' hint where the presets have unsaved changes.
ToolFailure install_refused(const Ops::Refusal& refusal)
{
    const std::string code = refusal.code;
    if (code == "no_such_vendor" || code == "no_such_model")
        return refused(refusal, "printer_list_models lists them.", "similar");
    if (code == "ambiguous_model" || code == "vendors_not_loaded")
        return refused(refusal, "", "vendors");
    if (code == "no_such_nozzle")
        return refused(refusal, "", "nozzles");
    return preset_refused(refusal);
}

// Every printer model the app ships or has installed, which a call's names are checked against. On the call's thread,
// as the first read after a profile update loads every vendor.
std::vector<Ops::PrinterModel> known_models(ToolContext& ctx)
{
    using Known = Ops::Outcome<std::vector<Ops::PrinterModel>>;
    const Known known = cancellable<Known>(ctx, [](const std::atomic<bool>* cancel) {
        Ops::PrinterModelsArgs all;
        all.cancel = cancel;
        return Ops::printer_models(all);
    });
    if (!known)
        throw install_refused(known.refusal());
    return known.value();
}

json models_json(const std::vector<Ops::ModelNozzles>& models)
{
    json out = json::array();
    for (const Ops::ModelNozzles& model : models)
        out.push_back({{"vendor", model.vendor}, {"model", model.model}, {"nozzles", model.nozzles}});
    return out;
}

// printer_install's and printer_uninstall's function: the models a call names, applied on the UI thread.
CommandFn change_printers(bool install)
{
    return [install](const json& args, ToolContext& ctx) {
        Ops::InstallPrintersArgs op;
        for (const json& item : args.at("models")) {
            Ops::ModelNozzles model{arg_string(item, "vendor"), arg_string(item, "model"), {}};
            if (const auto nozzles = item.find("nozzles"); nozzles != item.end())
                for (const json& nozzle : *nozzles)
                    model.nozzles.push_back(nozzle.get<std::string>());
            op.models.push_back(std::move(model));
        }
        op.changes = preset_changes_answer(args);
        op.known   = known_models(ctx);
        json reply = ctx.run_ui([&] {
            ui_plater();
            const json                                 before = unsaved_changes();
            const Ops::Outcome<Ops::InstalledPrinters> done   = install ? Ops::install_printers(op) : Ops::uninstall_printers(op);
            if (!done)
                throw install_refused(done.refusal());
            const Ops::InstalledPrinters& printers = done.value();
            json out{{"models", models_json(printers.models)}, {"selected", printers.selected}};
            out[install ? "added" : "removed"] = install ? printers.added : printers.removed;
            if (!(install ? printers.removed : printers.added).empty())
                out[install ? "removed" : "added"] = install ? printers.removed : printers.added;
            if (!printers.missing.empty())
                out[install ? "not_offered" : "still_offered"] = models_json(printers.missing);
            if (!printers.filaments_installed.empty())
                out["filaments_installed"] = printers.filaments_installed;
            if (!printers.filaments_uninstalled.empty())
                out["filaments_uninstalled"] = printers.filaments_uninstalled;
            out.update(unsaved_changes_outcome(before));
            return out;
        });
        settle(ctx);
        return ToolResult::ok(reply);
    };
}

json temperature(const Ops::Temperature& t)
{
    return {{"current", t.current ? json(*t.current) : json()}, {"target", t.target ? json(*t.target) : json()}};
}

// print_pause, print_resume or print_stop: `command` sent to the connected printer.
NativeCommand job_command(const char* name, const char* title, Ops::JobCommand command, const std::string& description,
                          const char* examples, bool destructive)
{
    NativeCommand job = mutate_tool(
        name, title,
        description + " The printer's new state arrives when it reports: read it with `printer_status`. Reply: printer (its "
                      "name), state (the state it was in) and sent. A printer no agent reports for whose print host reads "
                      "the job (a Flashforge with its serial number and check code, an Elegoo Centauri Carbon 2) is "
                      "commanded through its print host, its job read first: the reply adds source `print_host` and state is "
                      "its `job_state`, and the command is refused `printer_state` where the job's state does not allow it, "
                      "`not_sent` where the printer did not take it, `no_credentials`, or a failed read (`unreachable`, "
                      "`auth_failed`, `no_serial`, `bad_reply`). A printer connected through the stub agent with a print host that "
                      "reads no job is refused `printer_not_reporting`. A replay sends the command again.",
        object_schema({}),
        [command](const json&, ToolContext& ctx) {
            // The Device tab's printer where an agent reports it, else the selected printer's print host, asked on this thread.
            std::optional<Ops::HostJobTarget> host;
            json                              reply = ctx.run_ui([command, &host] {
                MachineObject* printer = Ops::connected_printer();
                if (!Ops::printer_reports(printer)) {
                    Ops::Outcome<Ops::HostJobTarget> target = Ops::host_job_target();
                    if (target) {
                        host = target.value();
                        return json();
                    }
                    if (target.refusal().code == std::string("no_credentials"))
                        throw refused(target.refusal());
                    if (printer != nullptr)
                        throw refused(Ops::printer_not_reporting());
                }
                const Ops::Outcome<Ops::JobCommandSent> sent = Ops::send_job_command(printer, command);
                if (!sent)
                    throw refused(sent.refusal());
                return json{{"printer", sent.value().printer}, {"state", sent.value().state}, {"sent", true}};
            });
            if (host) {
                const Ops::Outcome<Ops::JobCommandSent> sent = Ops::send_host_job_command(*host, command);
                if (!sent)
                    throw refused(sent.refusal());
                reply = {{"printer", sent.value().printer}, {"state", sent.value().state}, {"sent", true}, {"source", "print_host"}};
            }
            return ToolResult::ok(std::move(reply));
        },
        destructive);
    // It sends the printer a command.
    job.open_world = true;
    job.examples   = json::parse(examples);
    return reaching({"send_job_command", "host_job_target", "send_host_job_command"}, std::move(job));
}

json plates_prop(const char* all)
{
    return {{"type", {"string", "integer"}},
            {"description", std::string("\"current\" (default), a plate index, which is selected first, or \"all\" for ") + all +
                                ", where the Print button offers it."}};
}

const char* slots_kind_name(Ops::HostSlotsKind kind)
{
    switch (kind) {
    case Ops::HostSlotsKind::FlashforgeIfs: return "flashforge_ifs";
    case Ops::HostSlotsKind::ElegooCanvas: return "elegoo_canvas";
    case Ops::HostSlotsKind::None: break;
    }
    return "none";
}

// A mapping as the tools write it: filament and slot both from 1, as the upload dialog numbers them. A CANVAS tray's
// slot is its place in the slots printer_list_slots lists.
json mapping_json(Ops::HostSlotsKind kind, const std::vector<SlotAssignment>& mapping)
{
    json out = json::array();
    for (const SlotAssignment& entry : mapping)
        out.push_back({{"filament", entry.tool + 1}, {"slot", kind == Ops::HostSlotsKind::ElegooCanvas ? entry.slot + 1 : entry.slot}});
    return out;
}

json slots_json(const Ops::HostSlots& slots)
{
    json out = json::array();
    if (slots.kind == Ops::HostSlotsKind::FlashforgeIfs)
        for (const FlashforgeMaterialSlot& slot : slots.flashforge)
            out.push_back({{"slot", slot.slot_id}, {"loaded", slot.has_filament}, {"material", slot.material_name}, {"color", slot.material_color}});
    else
        for (size_t i = 0; i < slots.canvas.size(); ++i) {
            const ElegooCanvasTray& tray = slots.canvas[i];
            out.push_back({{"slot", i + 1},
                           {"canvas", tray.canvas_id},
                           {"tray", tray.tray_id + 1},
                           {"loaded", tray.status != 0},
                           {"active", tray.status == 2},
                           {"connected", tray.connected},
                           {"material", tray.filament_type},
                           {"name", tray.filament_name},
                           {"brand", tray.brand},
                           {"color", tray.filament_color}});
        }
    return out;
}

// The upload queue's row `row` as app_state.uploads lists it, or null while the queue has no such row. UI thread.
json upload_row(size_t row)
{
    const PrintHostQueueDialog* queue = wxGetApp().mainframe->printhost_queue_dlg();
    if (queue == nullptr || row >= queue->job_count())
        return json();
    const PrintHostQueueDialog::JobInfo job = queue->job_info(row);
    json out{{"id", row + 1}, {"state", job.state}, {"progress", job.progress}, {"host", job.host}, {"filename", job.filename}};
    if (!job.error.empty())
        out["error"] = job.error;
    return out;
}

std::optional<bool> arg_flag(const json& args, const char* key)
{
    const auto it = args.find(key);
    return it != args.end() ? std::optional<bool>(it->get<bool>()) : std::nullopt;
}

} // namespace

json printer_status_reply(const std::optional<Ops::PrinterStatus>& status)
{
    if (!status)
        return {{"connected", false}};
    json nozzles = json::array();
    for (const Ops::Temperature& nozzle : status->nozzles)
        nozzles.push_back(temperature(nozzle));
    return {{"connected", true},
            {"name", status->name},
            {"model", status->model.empty() ? json() : json(status->model)},
            {"printer_type", status->printer_type},
            {"online", status->online},
            {"state", status->state},
            {"stage", status->stage},
            {"percent", status->percent},
            {"remaining_seconds", status->remaining_seconds},
            {"layer", status->layer},
            {"total_layers", status->total_layers},
            {"file", status->file},
            {"error_code", status->error_code},
            {"temperatures",
             {{"nozzles", std::move(nozzles)}, {"bed", temperature(status->bed)}, {"chamber", temperature(status->chamber)}}}};
}

json host_temperature(const PrintHostJobTemperature& t)
{
    return {{"current", t.current ? json(*t.current) : json()}, {"target", t.target ? json(*t.target) : json()}};
}

template<class T> json optional_json(const std::optional<T>& value) { return value ? json(*value) : json(); }

// printer_status for a printer read through its print host: the Device tab's keys where the host has the value.
json host_status_reply(const Ops::HostJobTarget& target, const PrintHostJobStatus& status)
{
    return {{"connected", true},
            {"source", "print_host"},
            {"host", target.kind},
            {"name", target.name},
            {"model", target.model.empty() ? json() : json(target.model)},
            {"online", true},
            {"state", print_host_job_state_device_name(status.state)},
            {"job_state", print_host_job_state_id(status.state)},
            {"printer_state", status.printer_state},
            {"percent", optional_json(status.percent)},
            {"elapsed_seconds", optional_json(status.elapsed_seconds)},
            {"remaining_seconds", optional_json(status.remaining_seconds)},
            {"layer", optional_json(status.layer)},
            {"total_layers", optional_json(status.total_layers)},
            {"file", status.file},
            {"active_slot", optional_json(status.active_slot)},
            {"errors", status.errors},
            {"temperatures",
             {{"nozzles", json::array({host_temperature(status.nozzle)})},
              {"bed", host_temperature(status.bed)},
              {"chamber", host_temperature(status.chamber)}}}};
}

std::string read_print_plates(const json& args, std::optional<int>& plate, bool& all)
{
    plate.reset();
    all = false;
    if (!args.contains("plates"))
        return {};
    const json& plates = args.at("plates");
    if (plates.is_number_integer()) {
        plate = plates.get<int>();
        return {};
    }
    if (plates.is_string() && plates.get<std::string>() == "all")
        all = true;
    else if (!plates.is_string() || plates.get<std::string>() != "current")
        return "plates is \"current\", \"all\" or a plate index";
    return {};
}

void register_printer_tools(CommandCatalog& catalog)
{
    const json models_prop = {
        {"type", "array"},
        {"minItems", 1},
        {"items", object_schema({{"model", prop("string", "The model, as `printer_list_models` lists it (\"Bambu Lab X1 Carbon\").")},
                                 {"vendor", prop("string", "Its vendor (\"BBL\"), needed where several vendors have a model of that "
                                                           "name.")},
                                 {"nozzles", {{"type", "array"},
                                              {"minItems", 1},
                                              {"items", {{"type", "string"}}},
                                              {"description", "Its nozzles, as `printer_list_models` lists them (\"0.4\"). Default: "
                                                              "all of them, as the dialog's tick of a model."}}}},
                                {"model"})},
        {"description", "The printer models, each with its nozzles."}};
    const json preset_changes_prop = enum_prop({"transfer", "discard"},
                                               "The presets' unsaved changes, which reloading the presets drops: move them to the "
                                               "presets selected after it, or drop them, as the Transfer and Discard of the question "
                                               "the dialog's Confirm asks. Needed while presets have unsaved changes; without it the "
                                               "call is refused.");
    const std::string reload = "Reloading the presets drops their unsaved changes, so while there are some `preset_changes` says what "
                               "becomes of them; without it the call is refused. A call that changes nothing reloads nothing. The "
                               "reload installs a printer's default filaments where no installed filament fits it, as the dialog "
                               "does, and where a vendor's profile lists default filaments of its own, which none of the shipped "
                               "profiles does, swaps a @System filament for the vendor's: those are under `filaments_installed` and "
                               "`filaments_uninstalled`. Two errors come after a change and say what it was: `vendors_not_installed`, "
                               "where a vendor's profiles cannot be installed (the installed printers are as they were, the "
                               "unsaved changes discarded if `preset_changes` said so, and the profiles copied before it stay in "
                               "the configuration folder), and `presets_not_reloaded` (the installed printers were written, the "
                               "presets not reloaded). Not in the undo history.";

    NativeCommand list = NativeCommands::long_command(
        "printer_list_models", L("List printer models"), {},
        object_schema({{"vendor", prop("string", "A vendor's models only (\"BBL\", \"Prusa\"), in any case.")},
                       {"query", prop("string", "Models whose name holds this, in any case.")},
                       {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 500}, {"description", "Default 100."}}},
                       {"offset", {{"type", "integer"}, {"minimum", 0}}}}),
        [](const json& args, ToolContext& ctx) {
            Ops::PrinterModelsArgs op;
            op.vendor = arg_string(args, "vendor");
            op.query  = arg_string(args, "query");
            ctx.run_ui([&op] {
                ui_plater();
                op.installed = Ops::installed_set();
                return json();
            });
            using Models        = Ops::Outcome<std::vector<Ops::PrinterModel>>;
            const Models models = cancellable<Models>(ctx, [&op](const std::atomic<bool>* cancel) {
                Ops::PrinterModelsArgs run = op;
                run.cancel                 = cancel;
                return Ops::printer_models(run);
            });
            if (!models)
                throw install_refused(models.refusal());
            json items = json::array();
            for (const Ops::PrinterModel& model : models.value())
                items.push_back({{"vendor", model.vendor},
                                 {"model", model.model},
                                 {"nozzles", model.nozzles},
                                 {"installed_nozzles", model.installed_nozzles}});
            return ToolResult::ok(page(items, args, 100));
        });
    list.description = "Every printer model OrcaSlicer ships or has installed, of every vendor, as the Printer Selection dialog "
                       "lists them: each with its vendor (the vendor's id, \"BBL\"), model, nozzles and `installed_nozzles`, the "
                       "nozzles whose printer presets the printer selector offers. vendor keeps one vendor's models, and query "
                       "those whose name holds it. The first call after the shipped profiles change reads every vendor, which "
                       "takes a while and can reply with a job to wait for; later calls read the result kept in the configuration "
                       "folder. `printer_install` and `printer_uninstall` change what is installed.";
    list.listed      = true;
    list.read_only   = true;
    list.idempotent  = true;
    list.guard       = GuardClass::Inspect;
    list.journal     = false;
    list.cancellable = true;
    list.operations  = {"printer_models"};
    list.examples    = json::parse(R"json([
        {"title": "Find a printer model and its nozzles", "calls": [
            {"tool": "printer_list_models", "args": {"query": "X1 Carbon"}}]},
        {"title": "List one vendor's printer models", "calls": [
            {"tool": "printer_list_models", "args": {"vendor": "Prusa"}}]}])json");
    catalog.add(std::move(list));

    NativeCommand install = reaching(
        {"install_printers"},
        mutate_tool("printer_install", L("Install printer models"),
                    "Install printer models, for good, as ticking them in the Printer Selection dialog and pressing Confirm "
                    "does: a vendor's profiles are installed from the ones OrcaSlicer ships, the presets reloaded, and a printer "
                    "newly added selected. The other installed models are kept, and the installed filaments but for what the "
                    "reload changes. A name no model has, a vendor or a nozzle a model lacks, is refused with the closest "
                    "names. " +
                        reload +
                        " Reply: models (what was named, resolved), added (the printer presets the printer selector offers "
                        "that it did not before the call), selected, `not_offered` (named nozzles whose presets it still does "
                        "not offer), and discarded/modified as `preset_select`'s.",
                    object_schema({{"models", models_prop}, {"preset_changes", preset_changes_prop}}, {"models"}),
                    change_printers(true)));
    install.examples = json::parse(R"json([
        {"title": "Install a printer model with one of its nozzles", "calls": [
            {"tool": "printer_list_models", "args": {"query": "Velo"}},
            {"tool": "printer_install", "args": {"models": [{"vendor": "Goofoo", "model": "Goofoo Velo+", "nozzles": ["0.4"]}]}}]},
        {"title": "Install every nozzle of a model, dropping the presets' unsaved changes", "calls": [
            {"tool": "printer_install", "args": {"models": [{"model": "Bambu Lab X1 Carbon"}], "preset_changes": "discard"}}]}])json");
    catalog.add(std::move(install));

    NativeCommand uninstall = reaching(
        {"uninstall_printers"},
        mutate_tool("printer_uninstall", L("Uninstall printer models"),
                    "Uninstall printer models, for good, as unticking them in the Printer Selection dialog and pressing "
                    "Confirm does: the printer selector no longer offers their printer presets, and the vendor's profiles stay "
                    "on disk. Without nozzles a model goes whole. A printer removed while selected is replaced by another "
                    "installed one. Removing the last installed printer model is refused, and so are names as `printer_install` "
                    "refuses them. " +
                        reload +
                        " Reply: models, removed (the printer presets the printer selector no longer offers), selected, "
                        "`still_offered` (named nozzles whose presets it still offers), and discarded/modified as `preset_select`'s.",
                    object_schema({{"models", models_prop}, {"preset_changes", preset_changes_prop}}, {"models"}),
                    change_printers(false)));
    uninstall.examples = json::parse(R"json([
        {"title": "Uninstall a printer model", "calls": [
            {"tool": "printer_uninstall", "args": {"models": [{"vendor": "Goofoo", "model": "Goofoo Velo+"}]}}]}])json");
    catalog.add(std::move(uninstall));

    NativeCommand print = mutate_tool(
        "print_start", L("Print plate"),
        "Open the dialog the Print button's Print plate opens for the selected printer, for the current plate or the plate "
        "plates names, or with plates \"all\" Print all's. For a printer on the Bambu network or with printer agents it is the "
        "Print dialog, which leaves the printer, bed levelling, flow calibration, timelapse, the AMS mapping and the button "
        "that prints to it; for a printer with a print host (OctoPrint, Moonraker, PrusaLink, Duet...) it is the host's Send "
        "G-code to printer host dialog, with Upload and Upload and Print. As the button does, it first applies the slicing "
        "result, and it is refused (`not_sliced`) where the button would be disabled, as for a plate not sliced: slice with "
        "`plate_slice` first. The call replies `blocked_by_dialog` while the dialog is open: read and set its fields with "
        "`widget_list` and `widget_set_value`, and press its buttons with `dialog_answer`. Nothing prints until its button is "
        "pressed. Refused: `all_plates_not_offered` for plates \"all\" where the button offers no Print all, `no_print_host` for "
        "a printer with no print host address.",
        object_schema({{"plates", plates_prop("Print all")}}), [](const json& args, ToolContext& ctx) {
            Ops::OpenPrintDialogArgs op;
            if (const std::string err = read_print_plates(args, op.plate, op.all); !err.empty())
                throw ToolFailure(err);
            ctx.run_ui([&] {
                if (const Ops::Outcome<Ops::Done> opened = Ops::open_print_dialog(op); !opened)
                    throw refused(opened.refusal());
                return json();
            });
            settle(ctx);
            return ToolResult::ok();
        });
    // Its dialog prints on a printer.
    print.open_world = true;
    print.examples   = json::parse(R"json([
        {"title": "Open the Print dialog for the current plate", "calls": [{"tool": "print_start", "args": {}}]},
        {"title": "Print the second plate after slicing it", "calls": [
            {"tool": "plate_slice", "args": {"plates": 1}}, {"tool": "print_start", "args": {"plates": 1}}]}])json");
    catalog.add(reaching({"open_print_dialog"}, std::move(print)));

    const std::string send =
        "Open the dialog the Print button's Send opens for the selected printer, for the current plate or the plate plates "
        "names. For a printer on the Bambu network or with printer agents it is the dialog that sends the sliced plate to the "
        "printer's storage (with plates \"all\", Send all's), which leaves the printer, the file name, the storage and the "
        "button that sends to it, and is refused (`not_sliced`) for a plate not sliced. For a printer with a print host "
        "(OctoPrint, Moonraker, PrusaLink, Duet...) it is the Send G-code to printer host dialog: set the file name with "
        "`widget_set_value` and press Upload or Upload and Print with `dialog_answer`; the plate is sliced if needed, then "
        "uploaded in the background: `app_state.uploads` shows the row's state, and a failed upload also opens an error "
        "dialog. The call replies `blocked_by_dialog` while the dialog is open. A replay sends again. Refused: "
        "`all_plates_not_offered` for plates \"all\" where the button offers no Send all, `no_print_host` for a printer with no "
        "print host address.";
    const json    send_action  = NativeCommands::action("send_gcode", L("Send G-code to printer host"), L("Slice & Export"), "printer",
                                                        json::object(), send);
    NativeCommand printer_send = reaching({"open_print_dialog"},
                                          menu_command("printer_send", L("Send G-code to printer host"), send,
                                                       object_schema({{"plates", plates_prop("Send all")}}), json::array({send_action}),
                                                       [](const json& args) { return MenuItems::send_gcode(args); }));
    // It uploads to the printer's print host, or sends to the printer.
    printer_send.open_world = true;
    catalog.add(std::move(printer_send));

    NativeCommand test_host = mutate_tool(
        "printer_test_host", L("Test the print host"),
        "Ask the selected printer's print host whether it answers, as the Test button of the printer's connection dialog "
        "does, with its connection settings as they stand. Reply: ok, whether the host answered, and message, the button's "
        "message in the app's language; branch on ok. A cloud host that wants a login is a failed test with the host's "
        "message: logging in stays in the printer's connection dialog. The window does not redraw while the host is asked. "
        "Refused: `no_print_host` for a printer with no print host address, `host_cannot_be_tested` for a kind of host that has "
        "no test.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            json reply = ctx.run_ui([] {
                const Ops::Outcome<Ops::HostTested> tested = Ops::test_print_host();
                if (!tested)
                    throw refused(tested.refusal());
                return json{{"ok", tested.value().ok}, {"message", tested.value().message}};
            });
            return ToolResult::ok(std::move(reply));
        });
    // It asks the host over the network.
    test_host.open_world = true;
    test_host.examples   = json::parse(R"json([
        {"title": "Check the print host after setting its address", "calls": [
            {"tool": "settings_set", "args": {"type": "printer", "values": {"host_type": "octoprint", "print_host": "192.168.1.20"}}},
            {"tool": "printer_test_host", "args": {}}]}])json");
    catalog.add(reaching({"test_print_host"}, std::move(test_host)));

    NativeCommand status = inspect_tool(
        "printer_status", L("Printer status"),
        "Read what the Device tab shows of the printer it is connected to, without sending it anything. Reply: connected; "
        "with a printer, name, model (null where the tab would say Unknown), `printer_type` (the model's id), online, state "
        "(IDLE, PREPARE, RUNNING, PAUSE, FINISH, FAILED...), stage (a number), percent, `remaining_seconds`, layer, "
        "`total_layers`, file (the job's name), `error_code`, and temperatures: nozzles (one `{current, target}` each), bed and "
        "chamber, null where the tab shows none. With no printer connected the reply is `{\"connected\": false}`, which is no "
        "error. The values are what the printer last reported; with `reports` false, the printer is connected through the stub "
        "agent, which reports nothing, and they are not the printer's. A printer no agent reports for (the Device tab connected through "
        "the stub agent, or not at all) whose print host reads the job itself, a Flashforge with its serial number and check "
        "code or an Elegoo Centauri Carbon 2, is asked over the network instead; the reply then has source `print_host`, host "
        "(`flashforge` or `elegoo_cc2`), name (the printer preset), model, online, state in the tab's words (IDLE, PREPARE, "
        "RUNNING, PAUSE, FINISH, FAILED, and BUSY for the printer's own work), `job_state` (idle, preparing, printing, pausing, "
        "paused, resuming, stopping, stopped, finished, busy, error, unknown), `printer_state` (the printer's own), percent, "
        "`elapsed_seconds`, `remaining_seconds`, layer, `total_layers`, file, `active_slot` (the slot feeding the nozzle, as "
        "printer_list_slots numbers it), errors and temperatures, null where the printer reports none. Refused then: "
        "`no_credentials`, and a read that failed: `unreachable`, `auth_failed`, `no_serial` or `bad_reply`.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            std::optional<Ops::HostJobTarget> host;
            json                              reply = ctx.run_ui([&host] {
                MachineObject* printer = Ops::connected_printer();
                if (!Ops::printer_reports(printer)) {
                    Ops::Outcome<Ops::HostJobTarget> target = Ops::host_job_target();
                    if (target) {
                        host = target.value();
                        return json();
                    }
                    if (target.refusal().code == std::string("no_credentials"))
                        throw refused(target.refusal());
                }
                json out = printer_status_reply(Ops::printer_status(printer));
                // A printer connected through the stub agent: nothing it shows was reported.
                if (printer != nullptr && !Ops::printer_reports(printer))
                    out["reports"] = false;
                return out;
            });
            if (host) {
                const Ops::Outcome<PrintHostJobStatus> read = Ops::read_host_job(*host);
                if (!read)
                    throw refused(read.refusal());
                reply = host_status_reply(*host, read.value());
            }
            return ToolResult::ok(std::move(reply));
        });
    // It may ask the printer over the network.
    status.open_world = true;
    status.examples = json::parse(R"json([
        {"title": "Read the connected printer's state and temperatures", "calls": [{"tool": "printer_status", "args": {}}]}])json");
    catalog.add(reaching({"host_job_target", "read_host_job"}, std::move(status)));

    NativeCommand filaments = inspect_tool(
        "printer_list_slots", L("Printer filament slots"),
        "Read the filament slots of the selected printer's print host, asking the printer, as its upload dialog reads them: a "
        "Flashforge printer's IFS material station (with its serial number and check code set, which the local API needs) or "
        "an Elegoo Centauri Carbon 2's CANVAS. Reply: kind (`flashforge_ifs` or `elegoo_canvas`), `material_station` (the "
        "Flashforge reports an IFS), slots, each with slot (the number `printer_upload`'s mapping takes, from 1), loaded, "
        "material and color, and for a CANVAS tray canvas, tray (from 1), active, connected, name and brand; and the current "
        "plate's filaments once it is sliced, each with filament (from 1, as the upload dialog numbers them), type, color and "
        "suggested_slot, the slot the upload dialog picks for it (null where none fits). The window does not redraw while the "
        "printer is asked. Refused: `no_print_host`, `no_credentials` (a Flashforge without its serial number and check code), "
        "`slots_not_offered` (a print host with no slots), and a read that failed: `unreachable`, `auth_failed` (the printer "
        "refused the access code or check code), `no_serial` (a CC2 whose serial number could not be read) or `bad_reply`, "
        "each with the host's message.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] {
                const Ops::Outcome<Ops::HostSlots> read = Ops::read_host_slots();
                if (!read)
                    throw refused(read.refusal());
                const Ops::HostSlots&           slots     = read.value();
                const std::vector<FilamentInfo> filaments = wxGetApp().plater()->plate_send_filaments(-1);
                json                            plate     = json::array();
                for (const FilamentInfo& filament : filaments) {
                    json suggested;
                    if (slots.kind == Ops::HostSlotsKind::FlashforgeIfs) {
                        if (const std::optional<int> slot = flashforge_auto_slot(slots.flashforge, filament))
                            suggested = *slot;
                    } else if (const int tray = cc2_auto_tray(slots.canvas, filament); tray >= 0)
                        suggested = tray + 1;
                    plate.push_back({{"filament", filament.id + 1}, {"type", filament.type}, {"color", filament.color}, {"suggested_slot", suggested}});
                }
                json out{{"kind", slots_kind_name(slots.kind)}, {"slots", slots_json(slots)}, {"filaments", std::move(plate)}};
                if (slots.kind == Ops::HostSlotsKind::FlashforgeIfs)
                    out["material_station"] = slots.material_station;
                return out;
            }));
        });
    // It asks the printer over the network.
    filaments.open_world = true;
    filaments.examples   = json::parse(R"json([
        {"title": "Read the printer's slots and the slots the plate's filaments would take", "calls": [
            {"tool": "plate_slice", "args": {}}, {"tool": "printer_list_slots", "args": {}}]}])json");
    catalog.add(reaching({"read_host_slots"}, std::move(filaments)));

    const json mapping_prop = {
        {"type", "array"},
        {"items", object_schema({{"filament", {{"type", "integer"}, {"minimum", 1}, {"description", "The plate's filament, from 1."}}},
                                 {"slot", {{"type", "integer"}, {"minimum", 1}, {"description", "The slot, as printer_list_slots numbers it."}}}},
                                {"filament", "slot"})},
        {"description", "The plate's filaments onto the printer's slots. Default: the slots the upload dialog picks "
                        "(printer_list_slots' suggested_slot). On a Flashforge with the IFS in use every filament the plate uses "
                        "needs a loaded slot of its material; on a CANVAS a filament left out is the printer's to choose."}};
    NativeCommand upload = mutate_tool(
        "printer_upload", L("Upload to the print host"),
        "Upload a sliced plate to the selected printer's print host without its upload dialog, as the dialog's Upload, or "
        "Upload and Print with start_print, does with the answers given here: for a Flashforge printer with its serial number "
        "and check code (local API) or an ElegooLink printer. The slots are read from the printer and the mapping checked as "
        "the dialog checks it, then the upload is queued and followed to its end: it is a row of `app_state.uploads`, as a "
        "person's upload is, and the call waits until the row reads completed, error or cancelled (or the call is "
        "cancelled). A failed upload also opens the upload queue's error dialog, which `dialog_answer` closes. With start_print "
        "the printer starts printing once it has the file: make sure its plate is clear. Options, each defaulting as the "
        "dialog does on its first use: Flashforge leveling (true), time_lapse (false), use_ifs (true where the printer has an IFS "
        "and the printer preset has no manual filament change), flow_calibration (false); ElegooLink time_lapse (false) and "
        "leveling (heated bed leveling, false). Reply: upload (the row: id, state, progress, host, filename, error), mapping (the "
        "mapping sent, filament and slot from 1), `start_print`. Refused: `no_print_host`, `host_not_supported` (another kind of "
        "host: use `printer_send`), `no_such_plate`, `not_sliced`, the read failures `printer_list_slots` names, "
        "`no_material_station`, `mapping_not_offered` (a mapping for a host with no slots, or with the IFS off), "
        "`unmapped_filament`, `no_such_filament`, `no_such_slot`, `empty_slot`, `material_mismatch` (the slot's material does "
        "not take the filament's type), `upload_not_queued`.",
        object_schema({{"plates", {{"type", {"string", "integer"}},
                                   {"description", "\"current\" (default) or a plate index, which is selected first."}}},
                       {"filename", prop("string", "The file name on the printer. Default: the name the upload dialog offers.")},
                       {"start_print", prop("boolean", "Start printing once the printer has the file, as Upload and Print. Default false.")},
                       {"mapping", mapping_prop},
                       {"leveling", prop("boolean", "Flashforge: Leveling before print; ElegooLink: Heated Bed Leveling.")},
                       {"time_lapse", prop("boolean", "Record a time-lapse.")},
                       {"use_ifs", prop("boolean", "Flashforge: print from the IFS material station.")},
                       {"flow_calibration", prop("boolean", "Flashforge: flow calibration before printing.")}}),
        [](const json& args, ToolContext& ctx) {
            Ops::HostUploadArgs op;
            if (const auto plates = args.find("plates"); plates != args.end()) {
                if (plates->is_number_integer())
                    op.plate = plates->get<int>();
                else if (!plates->is_string() || plates->get<std::string>() != "current")
                    throw ToolFailure("plates is \"current\" or a plate index");
            }
            op.filename         = arg_string(args, "filename");
            op.start_print      = arg_flag(args, "start_print").value_or(false);
            op.leveling         = arg_flag(args, "leveling");
            op.time_lapse       = arg_flag(args, "time_lapse");
            op.use_material_station = arg_flag(args, "use_ifs");
            op.flow_calibration = arg_flag(args, "flow_calibration");
            std::vector<std::pair<int, int>> named; // filament and slot from 1, as the call gives them
            if (const auto mapping = args.find("mapping"); mapping != args.end())
                for (const json& entry : *mapping)
                    named.emplace_back(entry.at("filament").get<int>(), entry.at("slot").get<int>());
            const bool has_mapping = args.contains("mapping");

            json queued = ctx.run_ui([&] {
                Ops::HostUploadArgs run = op;
                if (has_mapping) {
                    std::vector<SlotAssignment> mapping;
                    for (const auto& [filament, slot] : named)
                        mapping.push_back({filament - 1, slot});
                    run.mapping = std::move(mapping);
                }
                Ops::Outcome<Ops::HostUploadQueued> done = Ops::upload_to_host(run);
                if (!done)
                    throw refused(done.refusal());
                return json{{"row", done.value().queue_row},
                            {"mapping", mapping_json(done.value().kind, done.value().mapping)}};
            });
            const size_t row   = queued.at("row").get<size_t>();
            const json   ended = poll_until(
                ctx,
                [row] {
                    json r = upload_row(row);
                    if (r.is_null())
                        return json();
                    const std::string state = r.at("state").get<std::string>();
                    return state == "completed" || state == "error" || state == "cancelled" ? r : json();
                },
                std::chrono::minutes(30), std::chrono::milliseconds(250));
            json upload = ended.is_null() ? ctx.observe_ui([row] { return upload_row(row); }) : ended;
            return ToolResult::ok({{"upload", std::move(upload)}, {"mapping", queued.at("mapping")}, {"start_print", op.start_print}});
        });
    // It uploads to the printer, and with start_print starts a print.
    upload.open_world = true;
    upload.examples   = json::parse(R"json([
        {"title": "Upload the sliced plate to the printer without printing", "calls": [
            {"tool": "plate_slice", "args": {}}, {"tool": "printer_upload", "args": {}}]},
        {"title": "Print filament 1 from slot 3, without leveling", "calls": [
            {"tool": "printer_list_slots", "args": {}},
            {"tool": "printer_upload", "args": {"start_print": true, "leveling": false, "mapping": [{"filament": 1, "slot": 3}]}}]}])json");
    catalog.add(reaching({"upload_to_host"}, std::move(upload)));

    catalog.add(job_command(
        "print_pause", L("Pause the print"), Ops::JobCommand::Pause,
        "Pause the print running on the printer the Device tab is connected to, as the tab's Pause button does. Refused: "
        "`no_printer_connected` with no printer connected, `printer_state`, naming the state, unless it is RUNNING.",
        R"json([{"title": "Pause the print once printer_status reads RUNNING", "calls": [
            {"tool": "printer_status", "args": {}}, {"tool": "print_pause", "args": {}}]}])json",
        false));
    catalog.add(job_command(
        "print_resume", L("Resume the print"), Ops::JobCommand::Resume,
        "Resume the paused print on the printer the Device tab is connected to, as the tab's Resume button does. Refused: "
        "`no_printer_connected` with no printer connected, `printer_state`, naming the state, unless it is PAUSE, and "
        "`resume_at_printer`, in the app's own sentence, for a job (such as laser processing) that resumes only at the printer.",
        R"json([{"title": "Resume the print once printer_status reads PAUSE", "calls": [
            {"tool": "printer_status", "args": {}}, {"tool": "print_resume", "args": {}}]}])json",
        false));
    catalog.add(job_command(
        "print_stop", L("Stop the print"), Ops::JobCommand::Stop,
        "Stop the print on the printer the Device tab is connected to, as the tab's Stop button does, but without its "
        "question \"Are you sure you want to stop this print?\": it asks nothing, and a stopped print cannot be resumed. "
        "Refused: `no_printer_connected` with no printer connected, `printer_state`, naming the state, unless it is RUNNING, "
        "PAUSE, PREPARE or SLICING.",
        R"json([{"title": "Stop the print", "calls": [{"tool": "print_stop", "args": {}}]}])json",
        true));
}

}}} // namespace Slic3r::GUI::Mcp
