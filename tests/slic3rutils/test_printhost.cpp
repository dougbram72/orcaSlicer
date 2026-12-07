#include <catch2/catch_all.hpp>

#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <wx/string.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "libslic3r/Config.hpp"
#include "libslic3r/LifecycleEvents.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/Operations/PrinterOps.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "slic3r/Utils/Flashforge.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/ElegooCc2Protocol.hpp"
#include "slic3r/Utils/PrintHostJob.hpp"
#include "slic3r/Utils/PrintHostSlots.hpp"
#include "libslic3r/ProjectTask.hpp"

using namespace Slic3r;

namespace {

class TestPrintHost : public PrintHost
{
public:
    using PrintHost::format_error;

    const char* get_name() const override { return "Test"; }
    bool test(wxString&) const override { return true; }
    wxString get_test_ok_msg() const override { return {}; }
    wxString get_test_failed_msg(wxString&) const override { return {}; }
    bool upload(PrintHostUpload, ProgressFn, ErrorFn, InfoFn) const override { return true; }
    bool has_auto_discovery() const override { return false; }
    bool can_test() const override { return false; }
    PrintHostPostUploadActions get_post_upload_actions() const override { return {}; }
    std::string get_host() const override { return {}; }
};

class ThrowingPrintHost : public TestPrintHost
{
public:
    bool upload(PrintHostUpload, ProgressFn, ErrorFn, InfoFn) const override { throw std::runtime_error("reply could not be read"); }
};

struct UploadEvents
{
    std::vector<LifecycleEvent>   events;
    std::vector<LifecycleEvtCode> codes;
    std::vector<std::string>      errors;
    bool                          uploaded{false};

    explicit UploadEvents(std::unique_ptr<PrintHost> host)
    {
        set_lifecycle_hook_fn([this](LifecycleEvent event, const LifecycleEventContext& ctx) {
            events.push_back(event);
            codes.push_back(ctx.code);
        });

        PrintHostJob job;
        job.printhost               = std::move(host);
        job.upload_data.source_path = "plate.gcode";
        try {
            uploaded = PrintHostJobQueue::upload_job(job, [](Http::Progress, bool&) {},
                                                     [this](wxString error) { errors.push_back(error.ToStdString()); },
                                                     [](wxString, wxString) {});
        } catch (...) {
            set_lifecycle_hook_fn(nullptr);
            throw;
        }
        set_lifecycle_hook_fn(nullptr);
    }
};

std::string format_error(const std::string& body, const std::string& error, unsigned status)
{
    return TestPrintHost().format_error(body, error, status).ToStdString();
}

std::string envelope(int code, const std::string& message, const std::string& traceback)
{
    return nlohmann::json{{"error", {{"code", code}, {"message", message}, {"traceback", traceback}}}}.dump();
}

std::string moonraker_error(int code, const std::string& message, const std::string& detail = {})
{
    std::string line = "tornado.web.HTTPError: HTTP " + std::to_string(code) + ": " + message;
    if (!detail.empty())
        line += " (" + detail + ")";
    return envelope(code, message, "Traceback (most recent call last):\n  ...\n" + line + "\n");
}

// A real Moonraker body for uploading a file that is being printed.
constexpr const char* k_busy_file_403 =
    R"JSON({"error": {"code": 403, "message": "Forbidden", "traceback": "Traceback (most recent call last):\n\n  File \"/home/lava/moonraker/moonraker/components/file_manager/file_manager.py\", line 1017, in _finish_gcode_upload\n    can_start = self._handle_operation_check(check_path)\n                ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^\n\nmoonraker.utils.exceptions.ServerError: File currently in use\n\nDuring handling of the above exception, another exception occurred:\n\nTraceback (most recent call last):\n\n  File \"/home/lava/moonraker/moonraker/components/application.py\", line 1069, in post\n    raise tornado.web.HTTPError(\ntornado.web.HTTPError: HTTP 403: Forbidden (File is loaded, upload not permitted)\n"}})JSON";

// Replies a print host can send instead of JSON: a proxy or login page, nothing, a cut-off body.
const std::vector<std::string> non_json_replies = {
    "<html><body>proxy login required</body></html>",
    "",
    "{\"err\":",
    "{\"detail\":{\"matlStationInfo\":{\"slotInfos\":[{\"slotId\":1,",
};

} // namespace

TEST_CASE("A Klipper upload error shows its reason instead of a Python traceback", "[PrintHost][Regression]")
{
    const std::string msg = format_error(k_busy_file_403, "", 403);
    INFO("actual: " << msg);

    CHECK(msg == "HTTP 403: Forbidden (File is loaded, upload not permitted)");
    CHECK_THAT(msg, !Catch::Matchers::ContainsSubstring("Traceback"));
    CHECK_THAT(msg, !Catch::Matchers::ContainsSubstring("file_manager.py"));
}

TEST_CASE("The specific cause is recovered from a file endpoint's traceback", "[PrintHost]")
{
    SECTION("a plain detail")
    {
        const std::string body = moonraker_error(403, "Forbidden", "File is loaded, upload not permitted");
        CHECK(format_error(body, "", 403) == "HTTP 403: Forbidden (File is loaded, upload not permitted)");
    }

    SECTION("a detail whose own parentheses nest (a filename)")
    {
        const std::string detail = "Directory does not exist (/home/pi/gcodes/plate (1).gcode)";
        const std::string body   = moonraker_error(400, "Bad Request", detail);
        CHECK(format_error(body, "", 400) == "HTTP 400: Bad Request (" + detail + ")");
    }

    SECTION("a detail that contains the reason phrase")
    {
        const std::string body = moonraker_error(403, "Forbidden", "Forbidden zone: access denied");
        CHECK(format_error(body, "", 403) == "HTTP 403: Forbidden (Forbidden zone: access denied)");
    }

    SECTION("a detail that spans lines")
    {
        const std::string detail = "Move out of range\nX=250.000 Y=10.000";
        const std::string body   = moonraker_error(400, "Bad Request", detail);
        CHECK(format_error(body, "", 400) == "HTTP 400: Bad Request (" + detail + ")");
    }

    SECTION("a detail that only repeats the reason phrase is dropped")
    {
        const std::string body = moonraker_error(401, "Unauthorized", "Unauthorized");
        CHECK(format_error(body, "", 401) == "HTTP 401: Unauthorized");
    }
}

TEST_CASE("An unhandled exception shows its type and message", "[PrintHost]")
{
    const std::string frame = "Traceback (most recent call last):\n"
                              "  File \"/home/pi/moonraker/moonraker/components/file_manager/file_manager.py\", line 1, in write\n"
                              "    self._write(data)\n";

    SECTION("a one-line message")
    {
        const std::string body = envelope(500, "Internal Server Error", frame + "OSError: [Errno 28] No space left on device\n");
        CHECK(format_error(body, "", 500) == "HTTP 500: Internal Server Error (OSError: [Errno 28] No space left on device)");
    }

    SECTION("a message that spans lines")
    {
        const std::string body = envelope(500, "Internal Server Error", frame + "ServerError: Klippy request failed\n  see klippy.log\n");
        CHECK(format_error(body, "", 500) == "HTTP 500: Internal Server Error (ServerError: Klippy request failed\n  see klippy.log)");
    }

    SECTION("raised while handling an HTTPError with the same code")
    {
        const std::string traceback = frame + "tornado.web.HTTPError: HTTP 500: Internal Server Error (Database locked)\n\n"
                                              "During handling of the above exception, another exception occurred:\n\n" +
                                      frame + "OSError: [Errno 5] Input/output error\n";
        const std::string body      = envelope(500, "Internal Server Error", traceback);
        CHECK(format_error(body, "", 500) == "HTTP 500: Internal Server Error (OSError: [Errno 5] Input/output error)");
    }

    SECTION("a traceback with no header")
    {
        const std::string body = envelope(500, "Internal Server Error", "OSError: [Errno 5] Input/output error");
        CHECK(format_error(body, "", 500) == "HTTP 500: Internal Server Error (OSError: [Errno 5] Input/output error)");
    }
}

TEST_CASE("A reason already complete in message is shown unchanged", "[PrintHost]")
{
    SECTION("message is the whole reason, no trailing detail")
    {
        const std::string body = moonraker_error(503, "Klippy is not ready");
        CHECK(format_error(body, "", 503) == "HTTP 503: Klippy is not ready");
    }

    SECTION("a message that itself contains parentheses is not duplicated")
    {
        const std::string reason = "Requested blocks (0-5) are unavailable";
        const std::string body   = moonraker_error(400, reason);
        CHECK(format_error(body, "", 400) == "HTTP 400: " + reason);
    }
}

TEST_CASE("A Moonraker error with no usable detail shows just the reason phrase", "[PrintHost]")
{
    struct Case
    {
        const char* name;
        const char* body;
        unsigned status;
        const char* expected;
    };

    const auto c = GENERATE(
        Case{"an empty traceback", R"JSON({"error": {"code": 500, "message": "Internal Server Error", "traceback": ""}})JSON", 500,
             "HTTP 500: Internal Server Error"},
        Case{"a traceback of only whitespace", R"JSON({"error": {"code": 500, "message": "Internal Server Error", "traceback": "\n \n"}})JSON",
             500, "HTTP 500: Internal Server Error"});

    DYNAMIC_SECTION(c.name) { CHECK(format_error(c.body, "", c.status) == c.expected); }
}

TEST_CASE("A percent sign in the reason is not a format specifier", "[PrintHost]")
{
    const std::string body = moonraker_error(507, "Insufficient Storage", "disk 100% full");
    CHECK(format_error(body, "", 507) == "HTTP 507: Insufficient Storage (disk 100% full)");
}

TEST_CASE("Error bodies that are not a Moonraker envelope are left unchanged", "[PrintHost]")
{
    SECTION("OctoPrint's string-valued error member")
    {
        const std::string body = R"JSON({"error": "File not found"})JSON";
        CHECK(format_error(body, "", 404) == "HTTP 404: " + body);
    }

    SECTION("PrusaLink's top-level message, not under error")
    {
        const std::string body = R"JSON({"title": "Conflict", "message": "Printer is printing"})JSON";
        CHECK(format_error(body, "", 409) == "HTTP 409: " + body);
    }

    SECTION("a body that is not JSON")
    {
        const std::string html = "<html><head><title>502 Bad Gateway</title></head></html>";
        CHECK(format_error(html, "", 502) == "HTTP 502: " + html);
    }

    SECTION("an error object with no traceback")
    {
        const std::string body = R"JSON({"error": {"code": 500, "message": "Internal Server Error"}})JSON";
        CHECK(format_error(body, "", 500) == "HTTP 500: " + body);
    }

    SECTION("an error object whose traceback is null")
    {
        const std::string body = R"JSON({"error": {"code": 500, "message": "Internal Server Error", "traceback": null}})JSON";
        CHECK(format_error(body, "", 500) == "HTTP 500: " + body);
    }

    SECTION("an envelope whose reason phrase is empty")
    {
        const std::string body = envelope(403, "", "Traceback (most recent call last):\nOSError: denied\n");
        CHECK(format_error(body, "", 403) == "HTTP 403: " + body);
    }

    SECTION("a transport error with no HTTP status")
    {
        CHECK(format_error("", "curl:Could not connect", 0) == "curl:Could not connect");
    }
}

TEST_CASE("Print host error code is read from a JSON reply", "[PrintHost]")
{
    CHECK(PrintHost::get_err_code_from_body(R"({"err":0})") == 0);
    CHECK(PrintHost::get_err_code_from_body(R"({"err":2})") == 2);
    CHECK(PrintHost::get_err_code_from_body(R"({"status":"ok"})") == 0);
}

TEST_CASE("Print host error code reports a reply that is not JSON as an error", "[PrintHost]")
{
    const std::string body = GENERATE(from_range(non_json_replies));
    int err = 0;
    REQUIRE_NOTHROW(err = PrintHost::get_err_code_from_body(body));
    CHECK(err != 0);
}

TEST_CASE("Print host error code tolerates a wrongly typed err field", "[PrintHost]")
{
    const std::string body = GENERATE(as<std::string>{}, R"({"err":"busy"})", R"({"err":{"code":1}})", R"([1,2])");
    CHECK_NOTHROW(PrintHost::get_err_code_from_body(body));
}

TEST_CASE("Flashforge material slots are read from a well-formed reply", "[PrintHost][Flashforge]")
{
    const std::string body = R"({"code":0,"detail":{"hasMatlStation":true,"matlStationInfo":{"slotCnt":2,"slotInfos":[
        {"slotId":1,"hasFilament":true,"materialName":"PLA","materialColor":"#FFFFFF"},
        {"slotId":2,"hasFilament":false,"materialName":"","materialColor":""}]}}})";

    std::vector<FlashforgeMaterialSlot> slots;
    bool supports_station = false;
    REQUIRE(Flashforge::parse_material_slots(body, slots, &supports_station));
    CHECK(supports_station);
    REQUIRE(slots.size() == 2);
    CHECK(slots[0].slot_id == 1);
    CHECK(slots[0].has_filament);
    CHECK(slots[0].material_name == "PLA");
    CHECK(slots[0].material_color == "#FFFFFF");
    CHECK(slots[1].slot_id == 2);
    CHECK_FALSE(slots[1].has_filament);
}

TEST_CASE("Flashforge material slots accept numbers as strings and flags as numbers", "[PrintHost][Flashforge]")
{
    const std::string body = R"({"detail":{"matlStationInfo":{"slotInfos":[
        {"slotId":"3","hasFilament":1,"materialName":null,"materialColor":7}]}}})";

    std::vector<FlashforgeMaterialSlot> slots;
    REQUIRE_NOTHROW(Flashforge::parse_material_slots(body, slots, nullptr));
    REQUIRE(slots.size() == 1);
    CHECK(slots[0].slot_id == 3);
    CHECK(slots[0].has_filament);
    CHECK(slots[0].material_name.empty());
    CHECK(slots[0].material_color.empty());
}

TEST_CASE("Flashforge material slots skip entries that are not objects", "[PrintHost][Flashforge]")
{
    const std::string body = R"({"detail":{"matlStationInfo":{"slotInfos":[5,"slot",null,[],
        {"slotId":4,"hasFilament":true,"materialName":"PETG"}]}}})";

    std::vector<FlashforgeMaterialSlot> slots;
    REQUIRE_NOTHROW(Flashforge::parse_material_slots(body, slots, nullptr));
    REQUIRE(slots.size() == 1);
    CHECK(slots[0].slot_id == 4);
    CHECK(slots[0].material_name == "PETG");
}

TEST_CASE("Flashforge material slots tolerate slot info that is not a list", "[PrintHost][Flashforge]")
{
    const std::string body = GENERATE(as<std::string>{},
                                      R"({"detail":{"matlStationInfo":{"slotInfos":5}}})",
                                      R"({"detail":{"matlStationInfo":{"slotInfos":"none"}}})",
                                      R"({"detail":{"matlStationInfo":7}})",
                                      R"({"detail":"offline"})");

    std::vector<FlashforgeMaterialSlot> slots;
    bool ok = false;
    REQUIRE_NOTHROW(ok = Flashforge::parse_material_slots(body, slots, nullptr));
    CHECK(ok);
    CHECK(slots.empty());
}

TEST_CASE("Flashforge material slots reject a reply that is not JSON", "[PrintHost][Flashforge]")
{
    const std::string body = GENERATE(from_range(non_json_replies));
    std::vector<FlashforgeMaterialSlot> slots;
    bool ok = true;
    REQUIRE_NOTHROW(ok = Flashforge::parse_material_slots(body, slots, nullptr));
    CHECK_FALSE(ok);
    CHECK(slots.empty());
}

TEST_CASE("An upload that throws still finishes with an error", "[PrintHost][LifecycleEvents]")
{
    UploadEvents run(std::make_unique<ThrowingPrintHost>());

    CHECK_FALSE(run.uploaded);
    CHECK(run.errors == std::vector<std::string>{"reply could not be read"});
    CHECK(run.events == std::vector<LifecycleEvent>{LifecycleEvent::UploadStarted, LifecycleEvent::UploadFinished});
    CHECK(run.codes == std::vector<LifecycleEvtCode>{LifecycleEvtCode::Ok, LifecycleEvtCode::Error});
}

TEST_CASE("A successful upload finishes without an error", "[PrintHost][LifecycleEvents]")
{
    UploadEvents run(std::make_unique<TestPrintHost>());

    CHECK(run.uploaded);
    CHECK(run.errors.empty());
    CHECK(run.events == std::vector<LifecycleEvent>{LifecycleEvent::UploadStarted, LifecycleEvent::UploadFinished});
    CHECK(run.codes == std::vector<LifecycleEvtCode>{LifecycleEvtCode::Ok, LifecycleEvtCode::Ok});
}

TEST_CASE("A print host is tested only with an address and a test of its kind", "[PrintHost]")
{
    const auto code = [](const PrintHost* host, const std::string& address) {
        const std::optional<GUI::Ops::Refusal> refusal = GUI::Ops::host_test_refusal(host, address);
        return refusal ? std::string(refusal->code) : std::string();
    };
    // No host of the printer's kind.
    CHECK(code(nullptr, "192.168.1.20") == "no_print_host");

    // The connection settings a host reads, at their defaults: an OctoPrint host with no address.
    const std::unique_ptr<DynamicPrintConfig> config(DynamicPrintConfig::new_from_defaults_keys(
        {"host_type", "print_host", "printhost_apikey", "printhost_cafile", "printhost_ssl_ignore_revoke"}));
    config->set_key_value("host_type", new ConfigOptionEnum<PrintHostType>(htOctoPrint));
    const std::unique_ptr<PrintHost> octoprint(PrintHost::get_print_host(config.get()));
    REQUIRE(octoprint);
    CHECK(code(octoprint.get(), "") == "no_print_host");
    CHECK(code(octoprint.get(), "192.168.1.20").empty());

    // A cloud host gets its own address from the connection dialog, so one without is refused too.
    config->set_key_value("host_type", new ConfigOptionEnum<PrintHostType>(htSimplyPrint));
    const std::unique_ptr<PrintHost> simplyprint(PrintHost::get_print_host(config.get()));
    REQUIRE(simplyprint);
    CHECK(simplyprint->is_cloud());
    CHECK(code(simplyprint.get(), "") == "no_print_host");

    // A kind of host with no test.
    const TestPrintHost untestable;
    CHECK(code(&untestable, "192.168.1.20") == "host_cannot_be_tested");
}

namespace {

FilamentInfo plate_filament(int tool, std::string type, std::string color)
{
    FilamentInfo filament;
    filament.id    = tool;
    filament.type  = std::move(type);
    filament.color = std::move(color);
    return filament;
}

FlashforgeMaterialSlot ifs_slot(int id, bool loaded, std::string material, std::string color)
{
    FlashforgeMaterialSlot slot;
    slot.slot_id        = id;
    slot.has_filament   = loaded;
    slot.material_name  = std::move(material);
    slot.material_color = std::move(color);
    return slot;
}

ElegooCanvasTray canvas_tray(int canvas, int tray, int status, std::string type, std::string color)
{
    ElegooCanvasTray out;
    out.canvas_id      = canvas;
    out.tray_id        = tray;
    out.status         = status;
    out.filament_type  = std::move(type);
    out.filament_color = std::move(color);
    return out;
}

// The AD5X's four IFS slots as the printer reported them: black PLA, white PLA, orange PETG, and an empty one.
std::vector<FlashforgeMaterialSlot> ad5x_slots()
{
    return {ifs_slot(1, true, "PLA", "#000000"), ifs_slot(2, true, "PLA", "#FFFFFF"), ifs_slot(3, true, "PETG", "#F88D36"),
            ifs_slot(4, false, "", "")};
}

} // namespace

TEST_CASE("Slot materials are matched by family", "[PrintHost][SlotMapping]")
{
    CHECK(normalize_slot_material("PLA+") == "PLA");
    CHECK(normalize_slot_material("pla silk") == "SILK");
    CHECK(normalize_slot_material("PLA-CF") == "PLACF");
    CHECK(normalize_slot_material("ASA") == "ABS");
    CHECK(normalize_slot_material("TPU 95A") == "TPU");
    CHECK(normalize_slot_material("").empty());
    CHECK(slot_material_fits("PLA", "PLA+"));
    CHECK_FALSE(slot_material_fits("PLA", "PETG"));
    CHECK_FALSE(slot_material_fits("", ""));
}

TEST_CASE("Slot colours are read with or without a hash, an alpha byte or a 0x prefix", "[PrintHost][SlotMapping]")
{
    CHECK(parse_slot_colour("#F88D36") == std::vector<int>{0xF8, 0x8D, 0x36});
    CHECK(parse_slot_colour("f88d36ff") == std::vector<int>{0xF8, 0x8D, 0x36});
    CHECK(parse_slot_colour("0x000000") == std::vector<int>{0, 0, 0});
    CHECK_FALSE(parse_slot_colour("red").has_value());
    CHECK_FALSE(parse_slot_colour("#12345").has_value());
}

TEST_CASE("The IFS automatic mapping picks the nearest colour among slots of the filament's material", "[PrintHost][SlotMapping]")
{
    const std::vector<FlashforgeMaterialSlot> slots = ad5x_slots();
    // A near-white PLA takes the white PLA slot, not the black one.
    CHECK(flashforge_auto_slot(slots, plate_filament(0, "PLA", "#F0F0F0")) == 2);
    // A PETG of any colour takes the only PETG slot.
    CHECK(flashforge_auto_slot(slots, plate_filament(0, "PETG", "#0000FF")) == 3);
    // No slot holds ABS.
    CHECK_FALSE(flashforge_auto_slot(slots, plate_filament(0, "ABS", "#000000")).has_value());

    const std::vector<FilamentInfo>   filaments{plate_filament(0, "PLA", "#000000"), plate_filament(1, "ABS", "#000000")};
    const std::vector<SlotAssignment> mapping = flashforge_auto_mapping(slots, filaments);
    REQUIRE(mapping.size() == 1);
    CHECK(mapping[0].tool == 0);
    CHECK(mapping[0].slot == 1);
}

TEST_CASE("An IFS mapping is refused for what the send dialog refuses", "[PrintHost][SlotMapping]")
{
    const std::vector<FlashforgeMaterialSlot> slots = ad5x_slots();
    const std::vector<FilamentInfo>           filaments{plate_filament(0, "PLA", "#000000"), plate_filament(1, "PETG", "#F88D36")};

    CHECK_FALSE(check_flashforge_mapping(filaments, slots, {{0, 1}, {1, 3}}).has_value());

    struct Case
    {
        std::vector<SlotAssignment> mapping;
        std::string                 code;
        int                         tool;
    };
    const Case c = GENERATE(Case{{{0, 1}}, "unmapped_filament", 1}, Case{{{0, 1}, {1, 3}, {2, 2}}, "no_such_filament", 2},
                            Case{{{0, 9}, {1, 3}}, "no_such_slot", 0}, Case{{{0, 4}, {1, 3}}, "empty_slot", 0},
                            Case{{{0, 3}, {1, 3}}, "material_mismatch", 0});
    const std::optional<SlotMappingProblem> problem = check_flashforge_mapping(filaments, slots, c.mapping);
    REQUIRE(problem.has_value());
    CHECK(std::string(problem->code) == c.code);
    CHECK(problem->tool == c.tool);
}

TEST_CASE("The IFS upload info carries the options and the mapping the host reads", "[PrintHost][SlotMapping]")
{
    const std::vector<FlashforgeMaterialSlot> slots = ad5x_slots();
    const std::vector<FilamentInfo>           filaments{plate_filament(0, "PLA", "#111111")};

    const auto info = flashforge_upload_info({true, false, true, false}, filaments, slots, {{0, 1}, {5, 2}});
    CHECK(info.at("levelingBeforePrint") == "1");
    CHECK(info.at("timeLapseVideo") == "0");
    CHECK(info.at("useMatlStation") == "1");
    CHECK(info.at("flowCalibration") == "0");
    // The assignment of a tool the plate does not use is left out.
    CHECK(info.at("gcodeToolCnt") == "1");
    const nlohmann::json mappings = nlohmann::json::parse(info.at("materialMappings"));
    REQUIRE(mappings.size() == 1);
    CHECK(mappings[0]["toolId"] == 0);
    CHECK(mappings[0]["slotId"] == 1);
    CHECK(mappings[0]["materialName"] == "PLA");
    CHECK(mappings[0]["toolMaterialColor"] == "#111111");
    CHECK(mappings[0]["slotMaterialColor"] == "#000000");

    // Without the material station the mapping is not sent.
    const auto direct = flashforge_upload_info({true, false, false, false}, filaments, slots, {{0, 1}});
    CHECK(direct.at("useMatlStation") == "0");
    CHECK(direct.at("gcodeToolCnt") == "0");
    CHECK(direct.at("materialMappings") == "[]");
}

TEST_CASE("The CANVAS automatic mapping prefers a tray of the same colour, then the tool's tray, then the first loaded", "[PrintHost][SlotMapping]")
{
    // The CC2's four trays as the printer reported them, the first one empty here.
    const std::vector<ElegooCanvasTray> trays{canvas_tray(0, 0, 0, "PETG", "#F88D36"), canvas_tray(0, 1, 1, "PETG", "#000000"),
                                              canvas_tray(0, 2, 1, "PLA", "#A03BF7"), canvas_tray(0, 3, 1, "PLA", "#FFFFFF")};
    CHECK(cc2_auto_tray(trays, plate_filament(0, "PLA", "#ffffff")) == 3);
    // No colour matches: tool 2 takes tray 2 of CANVAS 0.
    CHECK(cc2_auto_tray(trays, plate_filament(2, "PLA", "#123456")) == 2);
    // No colour and no loaded tray of its number (tray 0 is empty): the first loaded tray.
    CHECK(cc2_auto_tray(trays, plate_filament(0, "PLA", "#123456")) == 1);
    CHECK(cc2_auto_tray({}, plate_filament(0, "PLA", "#123456")) == -1);
}

TEST_CASE("A CANVAS mapping is refused for a tray that is not there or is empty", "[PrintHost][SlotMapping]")
{
    const std::vector<ElegooCanvasTray> trays{canvas_tray(0, 0, 0, "", ""), canvas_tray(0, 1, 1, "PLA", "#FFFFFF")};
    const std::vector<FilamentInfo>     filaments{plate_filament(0, "PLA", "#FFFFFF"), plate_filament(1, "PLA", "#000000")};

    // A filament left out is the printer's to choose.
    CHECK_FALSE(check_cc2_mapping(filaments, trays, {{0, 1}}).has_value());
    const auto empty = check_cc2_mapping(filaments, trays, {{0, 0}});
    REQUIRE(empty.has_value());
    CHECK(std::string(empty->code) == "empty_slot");
    const auto missing = check_cc2_mapping(filaments, trays, {{0, 2}});
    REQUIRE(missing.has_value());
    CHECK(std::string(missing->code) == "no_such_slot");
    const auto unused = check_cc2_mapping(filaments, trays, {{5, 1}});
    REQUIRE(unused.has_value());
    CHECK(std::string(unused->code) == "no_such_filament");
}

TEST_CASE("The ElegooLink upload info carries the CANVAS slot map only for a CC2", "[PrintHost][SlotMapping]")
{
    const std::vector<ElegooCanvasTray> trays{canvas_tray(0, 0, 1, "PLA", "#FFFFFF"), canvas_tray(1, 2, 1, "PLA", "#000000")};

    const auto cc2 = elegoo_upload_info({1, true, false}, true, trays, {{0, 1}});
    CHECK(cc2.at("bedType") == "1");
    CHECK(cc2.at("timeLapse") == "1");
    CHECK(cc2.at("heatedBedLeveling") == "0");
    std::vector<ElegooSlotMapEntry> entries;
    std::string                     error;
    REQUIRE(canvas_slot_map_from_json(cc2.at("canvas_slot_map"), entries, error));
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].t == 0);
    CHECK(entries[0].canvas_id == 1);
    CHECK(entries[0].tray_id == 2);

    const auto other = elegoo_upload_info({1, false, true}, false, trays, {{0, 1}});
    CHECK(other.count("canvas_slot_map") == 0);
    CHECK(other.at("heatedBedLeveling") == "1");
}

TEST_CASE("Slot read failures have stable ids", "[PrintHost][SlotMapping]")
{
    CHECK(std::string(print_host_slots_failure_code(PrintHostSlotsFailure::AuthFailed)) == "auth_failed");
    CHECK(std::string(print_host_slots_failure_code(PrintHostSlotsFailure::Unreachable)) == "unreachable");
    CHECK(std::string(print_host_slots_failure_code(PrintHostSlotsFailure::NoCredentials)) == "no_credentials");
    CHECK(std::string(print_host_slots_failure_code(PrintHostSlotsFailure::NoSerial)) == "no_serial");
    CHECK(std::string(print_host_slots_failure_code(PrintHostSlotsFailure::BadReply)) == "bad_reply");
    CHECK(std::string(print_host_slots_failure_code(PrintHostSlotsFailure::None)).empty());
}

// ---- Print host jobs ----

TEST_CASE("A Flashforge job is read from the local API's detail", "[PrintHost][PrintHostJob]")
{
    const std::string body = R"({"code":0,"message":"Success","detail":{
        "status":"printing","printFileName":"cube.gcode","printProgress":0.425,"printLayer":12,"targetPrintLayer":40,
        "printDuration":615,"estimatedTime":830.4,"rightTemp":219.5,"rightTargetTemp":220,"platTemp":59.8,"platTargetTemp":60,
        "chamberTemp":0,"chamberTargetTemp":0,"errorCode":"","hasMatlStation":true,
        "matlStationInfo":{"currentSlot":3,"slotCnt":4,"slotInfos":[]}}})";
    PrintHostJobStatus status;
    REQUIRE(Flashforge::parse_job_status(body, status));
    CHECK(status.state == PrintHostJobState::Printing);
    CHECK(status.printer_state == "printing");
    CHECK(status.file == "cube.gcode");
    CHECK(status.percent == 43);
    CHECK((status.layer == 12 && status.total_layers == 40));
    CHECK((status.elapsed_seconds == 615 && status.remaining_seconds == 830));
    CHECK((status.nozzle.current == 219.5f && status.nozzle.target == 220.f));
    CHECK((status.bed.current == 59.8f && status.bed.target == 60.f));
    // A chamber reported at 0 is a printer without one.
    CHECK((!status.chamber.current && !status.chamber.target));
    CHECK(status.active_slot == 3);
    CHECK(status.errors.empty());
}

TEST_CASE("A Flashforge job state is one of the shared states", "[PrintHost][PrintHostJob]")
{
    const auto [printer, state] = GENERATE(table<std::string, PrintHostJobState>({{"ready", PrintHostJobState::Idle},
                                                                                {"heating", PrintHostJobState::Preparing},
                                                                                {"pausing", PrintHostJobState::Pausing},
                                                                                {"paused", PrintHostJobState::Paused},
                                                                                {"cancel", PrintHostJobState::Stopped},
                                                                                {"completed", PrintHostJobState::Finished},
                                                                                {"busy", PrintHostJobState::Busy},
                                                                                {"error", PrintHostJobState::Error},
                                                                                {"warming up", PrintHostJobState::Unknown}}));
    PrintHostJobStatus status;
    REQUIRE(Flashforge::parse_job_status(R"({"code":0,"detail":{"status":")" + printer + R"(","errorCode":"E0011"}})", status));
    INFO(printer);
    CHECK(status.state == state);
    CHECK(status.errors == std::vector<std::string>{"E0011"});
    // Nothing reported is nothing read: no material station, no slot.
    CHECK(!status.active_slot);
    CHECK(!status.percent);
}

TEST_CASE("A Flashforge job command is the local API's jobCtl_cmd", "[PrintHost][PrintHostJob]")
{
    const auto [command, action] = GENERATE(table<PrintHostJobCommand, std::string>(
        {{PrintHostJobCommand::Pause, "pause"}, {PrintHostJobCommand::Resume, "continue"}, {PrintHostJobCommand::Stop, "cancel"}}));
    const nlohmann::json body = nlohmann::json::parse(Flashforge::job_command_body("SN1", "code", command));
    CHECK(body["serialNumber"] == "SN1");
    CHECK(body["checkCode"] == "code");
    CHECK(body["payload"]["cmd"] == "jobCtl_cmd");
    CHECK(body["payload"]["args"]["action"] == action);
    CHECK(body["payload"]["args"]["jobID"] == "");
}

TEST_CASE("A CC2 job is read from its status reply", "[PrintHost][PrintHostJob]")
{
    const std::string payload = R"({"id":1,"method":1002,"result":{"error_code":0,
        "extruder":{"target":220,"temperature":218},"heater_bed":{"target":60,"temperature":59},
        "machine_status":{"exception_status":[],"progress":37,"status":2,"sub_status":2075},
        "print_status":{"current_layer":9,"filename":"cube.gcode","print_duration":300,"remaining_time_sec":520,"state":"printing"}}})";
    PrintHostJobStatus status;
    std::string        error;
    REQUIRE(parse_cc2_job_status(payload, status, error));
    CHECK(status.state == PrintHostJobState::Printing);
    CHECK(status.printer_state == "2/2075");
    CHECK(status.file == "cube.gcode");
    CHECK(status.percent == 37);
    CHECK(status.layer == 9);
    // The CC2 does not report its layer count.
    CHECK(!status.total_layers);
    CHECK((status.elapsed_seconds == 300 && status.remaining_seconds == 520));
    CHECK((status.nozzle.current == 218.f && status.nozzle.target == 220.f));
    CHECK((status.bed.current == 59.f && status.bed.target == 60.f));
    CHECK(!status.chamber.current);
    CHECK(status.errors.empty());
}

TEST_CASE("A CC2 job state is read from its status and sub-status", "[PrintHost][PrintHostJob]")
{
    const auto [machine, sub, state] = GENERATE(table<int, int, PrintHostJobState>({{1, 0, PrintHostJobState::Idle},
                                                                                     {2, 1045, PrintHostJobState::Preparing},
                                                                                     {2, 2501, PrintHostJobState::Pausing},
                                                                                     {2, 2502, PrintHostJobState::Paused},
                                                                                     {2, 2401, PrintHostJobState::Resuming},
                                                                                     {2, 2503, PrintHostJobState::Stopping},
                                                                                     {2, 2504, PrintHostJobState::Stopped},
                                                                                     {2, 2077, PrintHostJobState::Finished},
                                                                                     {5, 0, PrintHostJobState::Busy},
                                                                                     {14, 0, PrintHostJobState::Error}}));
    const std::string payload = R"({"result":{"machine_status":{"status":)" + std::to_string(machine) + R"(,"sub_status":)" +
                                std::to_string(sub) + R"(,"exception_status":[101]}}})";
    PrintHostJobStatus status;
    std::string        error;
    INFO(machine << "/" << sub);
    REQUIRE(parse_cc2_job_status(payload, status, error));
    CHECK(status.state == state);
    CHECK(status.errors == std::vector<std::string>{"101"});

    CHECK_FALSE(parse_cc2_job_status(R"({"result":{"error_code":0}})", status, error));
    CHECK_FALSE(parse_cc2_job_status("not json", status, error));
}

TEST_CASE("A CC2 job command is its method with no parameters", "[PrintHost][PrintHostJob]")
{
    const auto [command, method] = GENERATE(table<PrintHostJobCommand, int>(
        {{PrintHostJobCommand::Pause, 1021}, {PrintHostJobCommand::Resume, 1023}, {PrintHostJobCommand::Stop, 1022}}));
    const nlohmann::json request = nlohmann::json::parse(build_cc2_job_command(7, command));
    CHECK(request["id"] == 7);
    CHECK(request["method"] == method);
    CHECK(request["params"] == nlohmann::json::object());
    CHECK(nlohmann::json::parse(build_cc2_get_status(3))["method"] == 1002);
}

TEST_CASE("The CANVAS tray feeding the nozzle is its place in the list", "[PrintHost][PrintHostJob]")
{
    std::vector<ElegooCanvasTray> trays(4);
    for (ElegooCanvasTray& tray : trays)
        tray.status = 1;
    CHECK(!cc2_active_slot(trays));
    trays[2].status = 2;
    CHECK(cc2_active_slot(trays) == 3);
}

TEST_CASE("A job command is taken only in the states the printer takes it in", "[PrintHost][PrintHostJob]")
{
    using S = PrintHostJobState;
    using C = PrintHostJobCommand;
    for (S state : {S::Unknown, S::Idle, S::Preparing, S::Printing, S::Pausing, S::Paused, S::Resuming, S::Stopping, S::Stopped,
                    S::Finished, S::Busy, S::Error}) {
        INFO(print_host_job_state_id(state));
        CHECK(print_host_job_allows(state, C::Pause) == (state == S::Printing));
        CHECK(print_host_job_allows(state, C::Resume) == (state == S::Paused));
        CHECK(print_host_job_allows(state, C::Stop) ==
              (state == S::Preparing || state == S::Printing || state == S::Pausing || state == S::Paused || state == S::Resuming));
    }
    CHECK(std::string(print_host_job_state_device_name(S::Printing)) == "RUNNING");
    CHECK(std::string(print_host_job_state_device_name(S::Paused)) == "PAUSE");
    CHECK(std::string(print_host_job_state_device_name(S::Stopped)) == "FAILED");
}
