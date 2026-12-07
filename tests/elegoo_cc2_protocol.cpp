#include "ElegooCc2Protocol.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

int g_failures = 0;

void check(bool ok, int line, const char* text)
{
    if (ok)
        return;
    std::cerr << "FAIL " << line << ": " << text << "\n";
    ++g_failures;
}

#define CHECK(cond) check(static_cast<bool>(cond), __LINE__, #cond)

std::vector<unsigned char> bytes_of(std::initializer_list<unsigned int> values)
{
    std::vector<unsigned char> out;
    out.reserve(values.size());
    for (unsigned int value : values)
        out.push_back(static_cast<unsigned char>(value));
    return out;
}

} // namespace

int main()
{
    using Slic3r::ElegooCanvasTray;
    using Slic3r::ElegooCc2CommandResult;
    using Slic3r::ElegooCc2StartConfig;
    using Slic3r::ElegooSlotMapEntry;
    using Slic3r::MqttDecodedKind;
    using Slic3r::MqttPacketDecoder;

    const std::vector<unsigned char> connect = Slic3r::mqtt_encode_connect("1_PC_0042", "elegoo", "123456", 60);
    const std::vector<unsigned char> expect_connect =
        bytes_of({0x10, 0x25, 0x00, 0x04, 'M', 'Q', 'T', 'T', 0x04, 0xC2, 0x00, 0x3C, 0x00, 0x09, '1', '_', 'P', 'C',
                  '_', '0', '0', '4', '2', 0x00, 0x06, 'e', 'l', 'e', 'g', 'o', 'o', 0x00, 0x06, '1', '2', '3', '4', '5', '6'});
    CHECK(connect == expect_connect);

    const std::vector<unsigned char> publish = Slic3r::mqtt_encode_publish("a", "hi");
    CHECK(publish == bytes_of({0x30, 0x05, 0x00, 0x01, 'a', 'h', 'i'}));

    const std::vector<unsigned char> subscribe = Slic3r::mqtt_encode_subscribe(1, "a", 0);
    CHECK(subscribe == bytes_of({0x82, 0x06, 0x00, 0x01, 0x00, 0x01, 'a', 0x00}));

    std::string long_payload(200, 'x');
    const std::vector<unsigned char> long_publish = Slic3r::mqtt_encode_publish("a", long_payload);
    CHECK(long_publish.size() > 4);
    CHECK(long_publish[0] == 0x30);
    CHECK(long_publish[1] == 0xCB);
    CHECK(long_publish[2] == 0x01);

    MqttPacketDecoder split;
    std::vector<Slic3r::MqttDecoded> got;
    for (size_t i = 0; i + 1 < publish.size(); ++i) {
        got = split.feed(&publish[i], 1);
        CHECK(got.empty());
        CHECK(!split.failed());
    }
    got = split.feed(&publish.back(), 1);
    CHECK(got.size() == 1);
    CHECK(got[0].kind == MqttDecodedKind::Publish);
    CHECK(got[0].publish.topic == "a");
    CHECK(got[0].publish.payload == "hi");

    const std::vector<unsigned char> connack = bytes_of({0x20, 0x02, 0x00, 0x00});
    std::vector<unsigned char>       both    = connack;
    both.insert(both.end(), publish.begin(), publish.end());
    MqttPacketDecoder together;
    got = together.feed(both.data(), both.size());
    CHECK(got.size() == 2);
    CHECK(got[0].kind == MqttDecodedKind::Connack);
    CHECK(got[0].connack_code == 0);
    CHECK(got[1].kind == MqttDecodedKind::Publish);
    CHECK(got[1].publish.payload == "hi");

    const char* canvas = R"({
      "id": 1,
      "method": 2005,
      "result": {
        "error_code": 0,
        "canvas_info": {
          "canvas_list": [
            {
              "canvas_id": 0,
              "connected": 1,
              "tray_list": [
                {"tray_id": 0, "brand": "ELEGOO", "filament_type": "PLA", "filament_name": "PLA", "filament_color": "#2850DF", "status": 1},
                {"tray_id": 3, "brand": "ELEGOO", "filament_type": "PLA", "filament_name": "PLA", "filament_color": "#000000", "status": 2}
              ]
            }
          ]
        }
      }
    })";
    std::vector<ElegooCanvasTray> trays;
    std::string                   error;
    CHECK(Slic3r::parse_canvas_status(canvas, trays, error));
    CHECK(trays.size() == 2);
    CHECK(trays[0].tray_id == 0);
    CHECK(trays[0].filament_color == "#2850DF");
    CHECK(trays[0].status == 1);
    CHECK(trays[1].tray_id == 3);
    CHECK(trays[1].status == 2);
    CHECK(trays[1].connected);

    CHECK(!Slic3r::parse_canvas_status(R"({"result":{"error_code":7}})", trays, error));
    CHECK(trays.empty());

    std::vector<ElegooSlotMapEntry> entries{{0, 0, 2}, {1, 0, 0}};
    const std::string               map_json = Slic3r::canvas_slot_map_to_json(entries);
    std::vector<ElegooSlotMapEntry> roundtrip;
    CHECK(Slic3r::canvas_slot_map_from_json(map_json, roundtrip, error));
    CHECK(roundtrip.size() == 2);
    CHECK(roundtrip[0].t == 0);
    CHECK(roundtrip[0].canvas_id == 0);
    CHECK(roundtrip[0].tray_id == 2);
    CHECK(roundtrip[1].t == 1);
    CHECK(roundtrip[1].tray_id == 0);
    CHECK(Slic3r::canvas_slot_map_from_json("", roundtrip, error));
    CHECK(roundtrip.empty());
    CHECK(!Slic3r::canvas_slot_map_from_json("{", roundtrip, error));

    ElegooCc2StartConfig config;
    config.filename       = "benchy.gcode";
    config.delay_video    = true;
    config.printer_check  = false;
    config.slot_map       = {{0, 0, 2}};
    const auto start      = nlohmann::json::parse(Slic3r::build_cc2_start_print(7, config));
    CHECK(start["id"] == 7);
    CHECK(start["method"] == 1020);
    CHECK(start["params"]["storage_media"] == "local");
    CHECK(start["params"]["filename"] == "benchy.gcode");
    CHECK(start["params"]["config"]["delay_video"] == true);
    CHECK(start["params"]["config"]["printer_check"] == false);
    CHECK(start["params"]["config"]["slot_map"].size() == 1);
    CHECK(start["params"]["config"]["slot_map"][0]["t"] == 0);
    CHECK(start["params"]["config"]["slot_map"][0]["tray_id"] == 2);

    const auto canvas_cmd = nlohmann::json::parse(Slic3r::build_cc2_get_canvas(1));
    CHECK(canvas_cmd["method"] == 2005);
    CHECK(canvas_cmd["params"].empty());

    CHECK(Slic3r::parse_cc2_register_response(R"({"client_id":"1_PC_0042","error":"ok"})", error));
    CHECK(!Slic3r::parse_cc2_register_response(R"({"error":"too many clients"})", error));
    CHECK(error == "too many clients");

    ElegooCc2CommandResult result;
    CHECK(Slic3r::parse_cc2_command_result(R"({"id":1,"method":1020,"result":{"error_code":0}})", result));
    CHECK(result.ok);
    CHECK(result.method == 1020);
    CHECK(Slic3r::parse_cc2_command_result(R"({"id":1,"method":1020,"result":{"error_code":3}})", result));
    CHECK(!result.ok);

    std::string serial;
    CHECK(Slic3r::parse_discovery_serial(R"({"id":0,"result":{"sn":"CC2ABCD"}})", serial, error));
    CHECK(serial == "CC2ABCD");

    CHECK(Slic3r::normalize_elegoo_printer_model("Elegoo Elegoo Centauri Carbon 2") == "Elegoo Centauri Carbon 2");
    CHECK(Slic3r::normalize_elegoo_printer_model("Elegoo Centauri Carbon 2") == "Elegoo Centauri Carbon 2");
    CHECK(Slic3r::normalize_elegoo_printer_model("Elegoo Centauri Carbon") == "Elegoo Centauri Carbon");

    const std::string client_id = Slic3r::make_cc2_client_id();
    CHECK(client_id.rfind("1_PC_", 0) == 0);
    CHECK(client_id.size() == 9);
    CHECK(!Slic3r::make_cc2_request_id().empty());

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "elegoo cc2 protocol checks passed\n";
    return 0;
}
