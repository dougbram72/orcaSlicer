#include "PrintHostSlots.hpp"

#include "ElegooCc2Protocol.hpp"
#include "Flashforge.hpp"

#include "libslic3r/ProjectTask.hpp"

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

const char* print_host_slots_failure_code(PrintHostSlotsFailure failure)
{
    switch (failure) {
    case PrintHostSlotsFailure::None: return "";
    case PrintHostSlotsFailure::NoCredentials: return "no_credentials";
    case PrintHostSlotsFailure::Unreachable: return "unreachable";
    case PrintHostSlotsFailure::AuthFailed: return "auth_failed";
    case PrintHostSlotsFailure::NoSerial: return "no_serial";
    case PrintHostSlotsFailure::BadReply: return "bad_reply";
    }
    return "";
}

std::string normalize_slot_material(const std::string& material)
{
    std::string normalized = boost::to_upper_copy(material);
    normalized.erase(std::remove_if(normalized.begin(), normalized.end(), [](unsigned char ch) { return !std::isalnum(ch); }),
                     normalized.end());
    if (normalized.empty())
        return {};
    const auto has = [&normalized](const char* part) { return normalized.find(part) != std::string::npos; };
    if (has("SILK"))
        return "SILK";
    if (has("PLA") && has("CF"))
        return "PLACF";
    if (has("PETG") && has("CF"))
        return "PETGCF";
    if (has("PLA"))
        return "PLA";
    if (has("ABS") || has("ASA"))
        return "ABS";
    if (has("PETG"))
        return "PETG";
    if (has("TPU") || has("TPE") || has("FLEX"))
        return "TPU";
    return normalized;
}

bool slot_material_fits(const std::string& slot_material, const std::string& filament_type)
{
    const std::string slot     = normalize_slot_material(slot_material);
    const std::string filament = normalize_slot_material(filament_type);
    return !slot.empty() && slot == filament;
}

std::optional<std::vector<int>> parse_slot_colour(const std::string& colour)
{
    std::string hex = boost::trim_copy(colour);
    if (boost::istarts_with(hex, "0x"))
        hex = hex.substr(2);
    if (!hex.empty() && hex.front() == '#')
        hex.erase(hex.begin());
    if (hex.size() != 6 && hex.size() != 8)
        return std::nullopt;
    std::vector<int> rgb;
    for (size_t i = 0; i < 6; i += 2) {
        int byte = 0;
        for (size_t j = i; j < i + 2; ++j) {
            const char c = hex[j];
            const int  v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (v < 0)
                return std::nullopt;
            byte = byte * 16 + v;
        }
        rgb.push_back(byte);
    }
    return rgb;
}

std::string normalize_hex_colour(std::string colour)
{
    if (!colour.empty() && colour.front() == '#')
        colour.erase(colour.begin());
    for (char& ch : colour)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return colour;
}

const FilamentInfo* find_filament(const std::vector<FilamentInfo>& filaments, int tool)
{
    const auto it = std::find_if(filaments.begin(), filaments.end(), [tool](const FilamentInfo& f) { return f.id == tool; });
    return it == filaments.end() ? nullptr : &*it;
}

namespace {

// The type the IFS matching reads off a plate filament: its type, else the name the device page shows for it.
std::string filament_type(const FilamentInfo& filament)
{
    return !filament.type.empty() ? filament.type : filament.get_display_filament_type();
}

// A colour the send dialog draws for an unreadable one.
const std::vector<int> unreadable_colour{0x99, 0x99, 0x99};

long long colour_distance_sq(const std::string& lhs, const std::string& rhs)
{
    const std::vector<int> a = parse_slot_colour(lhs).value_or(unreadable_colour);
    const std::vector<int> b = parse_slot_colour(rhs).value_or(unreadable_colour);
    long long              d = 0;
    for (size_t i = 0; i < 3; ++i)
        d += static_cast<long long>(a[i] - b[i]) * (a[i] - b[i]);
    return d;
}

const FlashforgeMaterialSlot* find_slot(const std::vector<FlashforgeMaterialSlot>& slots, int slot_id)
{
    const auto it = std::find_if(slots.begin(), slots.end(), [slot_id](const FlashforgeMaterialSlot& s) { return s.slot_id == slot_id; });
    return it == slots.end() ? nullptr : &*it;
}

} // namespace

std::optional<int> flashforge_auto_slot(const std::vector<FlashforgeMaterialSlot>& slots, const FilamentInfo& filament)
{
    std::optional<int> best;
    long long          best_distance = std::numeric_limits<long long>::max();
    for (const FlashforgeMaterialSlot& slot : slots) {
        if (!slot.has_filament || !slot_material_fits(slot.material_name, filament_type(filament)))
            continue;
        const long long distance = colour_distance_sq(filament.color, slot.material_color);
        if (!best || distance < best_distance) {
            best          = slot.slot_id;
            best_distance = distance;
        }
    }
    return best;
}

std::vector<SlotAssignment> flashforge_auto_mapping(const std::vector<FlashforgeMaterialSlot>& slots, const std::vector<FilamentInfo>& filaments)
{
    std::vector<SlotAssignment> mapping;
    for (const FilamentInfo& filament : filaments)
        if (const std::optional<int> slot = flashforge_auto_slot(slots, filament))
            mapping.push_back({filament.id, *slot});
    return mapping;
}

std::optional<SlotMappingProblem> check_flashforge_mapping(const std::vector<FilamentInfo>&           filaments,
                                                           const std::vector<FlashforgeMaterialSlot>& slots,
                                                           const std::vector<SlotAssignment>&         mapping)
{
    for (const SlotAssignment& entry : mapping) {
        const FilamentInfo* filament = find_filament(filaments, entry.tool);
        if (filament == nullptr)
            return SlotMappingProblem{"no_such_filament", entry.tool, entry.slot};
        const FlashforgeMaterialSlot* slot = find_slot(slots, entry.slot);
        if (slot == nullptr)
            return SlotMappingProblem{"no_such_slot", entry.tool, entry.slot};
        if (!slot->has_filament)
            return SlotMappingProblem{"empty_slot", entry.tool, entry.slot};
        if (!slot_material_fits(slot->material_name, filament_type(*filament)))
            return SlotMappingProblem{"material_mismatch", entry.tool, entry.slot};
    }
    for (const FilamentInfo& filament : filaments)
        if (std::none_of(mapping.begin(), mapping.end(), [&filament](const SlotAssignment& e) { return e.tool == filament.id; }))
            return SlotMappingProblem{"unmapped_filament", filament.id, -1};
    return std::nullopt;
}

std::map<std::string, std::string> flashforge_upload_info(const FlashforgeUploadOptions&             options,
                                                          const std::vector<FilamentInfo>&           filaments,
                                                          const std::vector<FlashforgeMaterialSlot>& slots,
                                                          const std::vector<SlotAssignment>&         mapping)
{
    nlohmann::json mappings = nlohmann::json::array();
    if (options.use_material_station)
        for (const SlotAssignment& entry : mapping) {
            const FilamentInfo*           filament = find_filament(filaments, entry.tool);
            const FlashforgeMaterialSlot* slot     = find_slot(slots, entry.slot);
            if (filament == nullptr || slot == nullptr)
                continue;
            mappings.push_back({{"toolId", filament->id},
                                {"slotId", slot->slot_id},
                                {"materialName", slot->material_name},
                                {"toolMaterialColor", filament->color},
                                {"slotMaterialColor", slot->material_color}});
        }
    return {{"levelingBeforePrint", options.leveling_before_print ? "1" : "0"},
            {"timeLapseVideo", options.time_lapse_video ? "1" : "0"},
            {"useMatlStation", options.use_material_station ? "1" : "0"},
            {"flowCalibration", options.flow_calibration ? "1" : "0"},
            {"gcodeToolCnt", std::to_string(mappings.size())},
            {"materialMappings", mappings.dump()}};
}

int cc2_auto_tray(const std::vector<ElegooCanvasTray>& trays, const FilamentInfo& filament)
{
    const std::string want         = normalize_hex_colour(filament.color);
    int               colour_match = -1;
    int               id_match     = -1;
    int               first_loaded = -1;
    for (size_t i = 0; i < trays.size(); ++i) {
        const ElegooCanvasTray& tray = trays[i];
        if (tray.status == 0)
            continue;
        if (first_loaded < 0)
            first_loaded = static_cast<int>(i);
        if (colour_match < 0 && !want.empty() && normalize_hex_colour(tray.filament_color) == want)
            colour_match = static_cast<int>(i);
        if (id_match < 0 && tray.canvas_id == 0 && tray.tray_id == filament.id)
            id_match = static_cast<int>(i);
    }
    if (trays.empty())
        return -1;
    return colour_match >= 0 ? colour_match : id_match >= 0 ? id_match : first_loaded >= 0 ? first_loaded : 0;
}

std::vector<SlotAssignment> cc2_auto_mapping(const std::vector<ElegooCanvasTray>& trays, const std::vector<FilamentInfo>& filaments)
{
    std::vector<SlotAssignment> mapping;
    for (const FilamentInfo& filament : filaments)
        if (const int tray = cc2_auto_tray(trays, filament); tray >= 0)
            mapping.push_back({filament.id, tray});
    return mapping;
}

std::optional<SlotMappingProblem> check_cc2_mapping(const std::vector<FilamentInfo>&      filaments,
                                                    const std::vector<ElegooCanvasTray>& trays,
                                                    const std::vector<SlotAssignment>&   mapping)
{
    for (const SlotAssignment& entry : mapping) {
        if (find_filament(filaments, entry.tool) == nullptr)
            return SlotMappingProblem{"no_such_filament", entry.tool, entry.slot};
        if (entry.slot < 0 || static_cast<size_t>(entry.slot) >= trays.size())
            return SlotMappingProblem{"no_such_slot", entry.tool, entry.slot};
        if (trays[static_cast<size_t>(entry.slot)].status == 0)
            return SlotMappingProblem{"empty_slot", entry.tool, entry.slot};
    }
    return std::nullopt;
}

std::map<std::string, std::string> elegoo_upload_info(const ElegooUploadOptions&           options,
                                                      bool                                 cc2,
                                                      const std::vector<ElegooCanvasTray>& trays,
                                                      const std::vector<SlotAssignment>&   mapping)
{
    std::map<std::string, std::string> info{{"bedType", std::to_string(options.bed_type)},
                                            {"timeLapse", std::to_string(options.time_lapse ? 1 : 0)},
                                            {"heatedBedLeveling", std::to_string(options.heated_bed_leveling ? 1 : 0)}};
    if (!cc2)
        return info;
    std::vector<ElegooSlotMapEntry> entries;
    for (const SlotAssignment& entry : mapping) {
        if (entry.slot < 0 || static_cast<size_t>(entry.slot) >= trays.size())
            continue;
        const ElegooCanvasTray& tray = trays[static_cast<size_t>(entry.slot)];
        entries.push_back(ElegooSlotMapEntry{entry.tool, tray.canvas_id, tray.tray_id});
    }
    info["canvas_slot_map"] = canvas_slot_map_to_json(entries);
    return info;
}

} // namespace Slic3r
