#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

struct ElegooCanvasTray;
struct FilamentInfo;
struct FlashforgeMaterialSlot;

// The filament slots of a print host that feeds several filaments (a Flashforge printer's IFS material station, an
// Elegoo Centauri Carbon 2's CANVAS), the mapping of a plate's filaments onto them, and the upload options that carry
// that mapping to the host. The send dialogs (PrintHostDialogs.cpp) and the MCP server's printer_upload both build
// their uploads from here, so a person's send and an agent's send map and encode a plate the same way. No GUI and no
// network: the hosts' classes read the slots.

// Why a host's slots were not read.
enum class PrintHostSlotsFailure {
    None,
    NoCredentials, // the host needs a serial number and an access code, and lacks one
    Unreachable,   // nothing answered at the address
    AuthFailed,    // the printer refused the access code
    NoSerial,      // the printer's serial number could not be read
    BadReply,      // the printer answered something that could not be read
};
// The failure's stable id ("auth_failed"), empty for None.
const char* print_host_slots_failure_code(PrintHostSlotsFailure failure);

// A material name reduced to the family the IFS matches on: "PLA", "PETG", "PETGCF", "ABS" (ASA too), "TPU", "SILK"...
// Empty for an empty name.
std::string normalize_slot_material(const std::string& material);
// Whether a loaded slot of material `slot_material` takes a filament of type `filament_type`.
bool slot_material_fits(const std::string& slot_material, const std::string& filament_type);
// "#RRGGBB" or "#RRGGBBAA" (any case, with or without '#' or "0x") as {r, g, b}; none for anything else.
std::optional<std::vector<int>> parse_slot_colour(const std::string& colour);
// A colour without its '#', in lower case: how the CANVAS mapping compares colours.
std::string normalize_hex_colour(std::string colour);

// The plate filament a mapping row stands for: its tool (0-based, as FilamentInfo::id), type and colour.
const FilamentInfo* find_filament(const std::vector<FilamentInfo>& filaments, int tool);

// One filament's slot: `slot` is the Flashforge slot id, or a 0-based index into the CANVAS trays.
struct SlotAssignment
{
    int tool = 0;
    int slot = 0;
};

// A mapping that does not fit: code is a stable id, and tool and slot what it is about (-1 where it is about neither).
struct SlotMappingProblem
{
    const char* code = "";
    int         tool = -1;
    int         slot = -1;
};

// ---- Flashforge IFS ----

// The loaded slot whose material fits `filament` and whose colour is nearest to it, as the send dialog's automatic
// assignment picks; none where no loaded slot fits.
std::optional<int> flashforge_auto_slot(const std::vector<FlashforgeMaterialSlot>& slots, const FilamentInfo& filament);
// flashforge_auto_slot() for each of `filaments`, leaving out those no slot fits.
std::vector<SlotAssignment> flashforge_auto_mapping(const std::vector<FlashforgeMaterialSlot>& slots, const std::vector<FilamentInfo>& filaments);
// Why `mapping` cannot print `filaments` from `slots` with the IFS in use, or none, checked as the send dialog checks
// before it closes: unmapped_filament (a filament with no slot), no_such_filament (a tool the plate does not use),
// no_such_slot, empty_slot, material_mismatch (the slot's material does not take the filament's type).
std::optional<SlotMappingProblem> check_flashforge_mapping(const std::vector<FilamentInfo>&           filaments,
                                                           const std::vector<FlashforgeMaterialSlot>& slots,
                                                           const std::vector<SlotAssignment>&         mapping);

struct FlashforgeUploadOptions
{
    bool leveling_before_print = false;
    bool time_lapse_video      = false;
    bool use_material_station  = false;
    bool flow_calibration      = false;
};
// The upload's extended info the Flashforge host reads (Flashforge::upload_local_api()): the options and, with the
// material station in use, the mapping. Assignments naming a tool or slot that is not there are left out.
std::map<std::string, std::string> flashforge_upload_info(const FlashforgeUploadOptions&             options,
                                                          const std::vector<FilamentInfo>&           filaments,
                                                          const std::vector<FlashforgeMaterialSlot>& slots,
                                                          const std::vector<SlotAssignment>&         mapping);

// ---- Elegoo CANVAS ----

// The tray the CANVAS mapping offers first for `filament`: a loaded tray of the same colour, else the loaded tray of
// the first CANVAS whose number is the tool's, else the first loaded tray, else the first. -1 with no trays.
int cc2_auto_tray(const std::vector<ElegooCanvasTray>& trays, const FilamentInfo& filament);
// cc2_auto_tray() for each of `filaments`.
std::vector<SlotAssignment> cc2_auto_mapping(const std::vector<ElegooCanvasTray>& trays, const std::vector<FilamentInfo>& filaments);
// Why `mapping` does not fit `trays`, or none: no_such_filament, no_such_slot, empty_slot. A filament left unmapped
// is no problem: the printer chooses its tray.
std::optional<SlotMappingProblem> check_cc2_mapping(const std::vector<FilamentInfo>&      filaments,
                                                    const std::vector<ElegooCanvasTray>& trays,
                                                    const std::vector<SlotAssignment>&   mapping);

struct ElegooUploadOptions
{
    int  bed_type            = 0;
    bool time_lapse          = false;
    bool heated_bed_leveling = false;
};
// The upload's extended info the ElegooLink host reads: the options and, for a CC2, the CANVAS slot map. Assignments
// naming a tray that is not there are left out.
std::map<std::string, std::string> elegoo_upload_info(const ElegooUploadOptions&           options,
                                                      bool                                 cc2,
                                                      const std::vector<ElegooCanvasTray>& trays,
                                                      const std::vector<SlotAssignment>&   mapping);

} // namespace Slic3r
