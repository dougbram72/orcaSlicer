#include "ElegooCc2Protocol.hpp"
#include "PrintHostJob.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <random>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace {

using json = nlohmann::json;

constexpr size_t kMaxMqttPacket = 1024 * 1024;

void append_mqtt_string(std::vector<unsigned char>& out, const std::string& value)
{
    const size_t n = value.size();
    out.push_back(static_cast<unsigned char>((n >> 8) & 0xFF));
    out.push_back(static_cast<unsigned char>(n & 0xFF));
    out.insert(out.end(), value.begin(), value.end());
}

void append_remaining_length(std::vector<unsigned char>& out, size_t length)
{
    do {
        unsigned char encoded = static_cast<unsigned char>(length % 128);
        length /= 128;
        if (length > 0)
            encoded = static_cast<unsigned char>(encoded | 0x80);
        out.push_back(encoded);
    } while (length > 0);
}

std::vector<unsigned char> finish_packet(unsigned char header, const std::vector<unsigned char>& body)
{
    std::vector<unsigned char> out;
    out.reserve(body.size() + 5);
    out.push_back(header);
    append_remaining_length(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

bool mqtt_string_ok(const std::string& value) { return value.size() <= 65535; }

enum class RlStatus
{
    Ok,
    NeedMore,
    Malformed
};

RlStatus decode_remaining_length(const std::vector<unsigned char>& buf, size_t offset, size_t& value, size_t& nbytes)
{
    value      = 0;
    nbytes     = 0;
    size_t mul = 1;
    for (int i = 0; i < 4; ++i) {
        if (offset + static_cast<size_t>(i) >= buf.size())
            return RlStatus::NeedMore;
        const unsigned char byte = buf[offset + static_cast<size_t>(i)];
        value += static_cast<size_t>(byte & 0x7F) * mul;
        ++nbytes;
        if ((byte & 0x80) == 0)
            return RlStatus::Ok;
        mul *= 128;
    }
    return RlStatus::Malformed;
}

bool read_mqtt_string(const unsigned char* data, size_t len, size_t& offset, std::string& out)
{
    if (offset + 2 > len)
        return false;
    const size_t n = (static_cast<size_t>(data[offset]) << 8) | static_cast<size_t>(data[offset + 1]);
    offset += 2;
    if (offset + n > len)
        return false;
    out.assign(reinterpret_cast<const char*>(data + offset), n);
    offset += n;
    return true;
}

bool decode_one(unsigned char first, const unsigned char* body, size_t remaining, MqttDecoded& decoded, std::string& error)
{
    const unsigned type = first >> 4;
    decoded             = MqttDecoded{};
    if (type == 2) {
        if (remaining < 2) {
            error = "CONNACK is too short.";
            return false;
        }
        decoded.kind         = MqttDecodedKind::Connack;
        decoded.connack_code = body[1];
        return true;
    }
    if (type == 9) {
        if (remaining < 3) {
            error = "SUBACK is too short.";
            return false;
        }
        decoded.kind        = MqttDecodedKind::Suback;
        decoded.packet_id   = static_cast<std::uint16_t>((body[0] << 8) | body[1]);
        decoded.suback_code = body[2];
        return true;
    }
    if (type == 3) {
        size_t      offset = 0;
        std::string topic;
        if (!read_mqtt_string(body, remaining, offset, topic)) {
            error = "PUBLISH topic is truncated.";
            return false;
        }
        const unsigned qos = (first >> 1) & 0x03;
        if (qos == 3) {
            error = "PUBLISH QoS is invalid.";
            return false;
        }
        if (qos > 0) {
            if (offset + 2 > remaining) {
                error = "PUBLISH packet id is truncated.";
                return false;
            }
            decoded.packet_id = static_cast<std::uint16_t>((body[offset] << 8) | body[offset + 1]);
            offset += 2;
        }
        decoded.kind           = MqttDecodedKind::Publish;
        decoded.publish.topic  = std::move(topic);
        decoded.publish.payload.assign(reinterpret_cast<const char*>(body + offset), remaining - offset);
        return true;
    }
    decoded.kind = MqttDecodedKind::None;
    return true;
}

int json_int(const json& object, const char* key, int fallback)
{
    if (!object.is_object() || !object.contains(key) || !object[key].is_number())
        return fallback;
    return object[key].get<int>();
}

std::string json_string(const json& object, const char* key)
{
    if (!object.is_object() || !object.contains(key) || !object[key].is_string())
        return {};
    return object[key].get<std::string>();
}

void read_tray_list(const json& canvas, std::vector<ElegooCanvasTray>& trays)
{
    const int  canvas_id = json_int(canvas, "canvas_id", 0);
    const bool connected = json_int(canvas, "connected", 1) != 0;
    if (!canvas.contains("tray_list") || !canvas["tray_list"].is_array())
        return;
    for (const json& tray_json : canvas["tray_list"]) {
        if (!tray_json.is_object())
            continue;
        ElegooCanvasTray tray;
        tray.canvas_id     = canvas_id;
        tray.tray_id       = json_int(tray_json, "tray_id", 0);
        tray.brand         = json_string(tray_json, "brand");
        tray.filament_type = json_string(tray_json, "filament_type");
        tray.filament_name = json_string(tray_json, "filament_name");
        tray.filament_color = json_string(tray_json, "filament_color");
        tray.status        = json_int(tray_json, "status", 0);
        tray.connected     = connected;
        trays.push_back(std::move(tray));
    }
}

} // namespace

std::string build_cc2_register(const std::string& client_id, const std::string& request_id)
{
    return json{{"client_id", client_id}, {"request_id", request_id}}.dump();
}

std::string build_cc2_get_canvas(int id)
{
    return json{{"id", id}, {"method", 2005}, {"params", json::object()}}.dump();
}

std::string build_cc2_start_print(int id, const ElegooCc2StartConfig& config)
{
    json slots = json::array();
    for (const ElegooSlotMapEntry& entry : config.slot_map) {
        slots.push_back(json{{"t", entry.t}, {"canvas_id", entry.canvas_id}, {"tray_id", entry.tray_id}});
    }
    json body = json{{"delay_video", config.delay_video}, {"printer_check", config.printer_check}, {"slot_map", std::move(slots)}};
    return json{{"id", id},
                {"method", 1020},
                {"params", json{{"storage_media", "local"}, {"filename", config.filename}, {"config", std::move(body)}}}}
        .dump();
}

std::string build_cc2_get_status(int id)
{
    return json{{"id", id}, {"method", 1002}, {"params", json::object()}}.dump();
}

std::string build_cc2_job_command(int id, PrintHostJobCommand command)
{
    const int method = command == PrintHostJobCommand::Pause ? 1021 : command == PrintHostJobCommand::Resume ? 1023 : 1022;
    return json{{"id", id}, {"method", method}, {"params", json::object()}}.dump();
}

namespace {

// machine_status's status and sub_status. Status 2 is a job, which its sub-status tells the stage of; the others are
// the machine's own work (1 is idle, 14 an emergency stop, 15 the recovery after a power loss).
PrintHostJobState cc2_job_state(int status, int sub_status, const std::string& print_state)
{
    switch (status) {
    case 1: return PrintHostJobState::Idle;
    case 14: return PrintHostJobState::Error;
    case 2: break;
    default: return status >= 0 ? PrintHostJobState::Busy : PrintHostJobState::Unknown;
    }
    switch (sub_status) {
    case 2077: return PrintHostJobState::Finished;
    case 2401:
    case 2402: return PrintHostJobState::Resuming;
    case 2501: return PrintHostJobState::Pausing;
    case 2502:
    case 2505: return PrintHostJobState::Paused;
    case 2503: return PrintHostJobState::Stopping;
    case 2504: return PrintHostJobState::Stopped;
    case 1045:
    case 1096:
    case 1405:
    case 1906:
    case 1081:
    case 1082:
    case 1086: return PrintHostJobState::Preparing;
    case 2075: return PrintHostJobState::Printing;
    default: break;
    }
    if (print_state == "paused")
        return PrintHostJobState::Paused;
    if (print_state == "complete" || print_state == "completed")
        return PrintHostJobState::Finished;
    if (print_state == "cancelled" || print_state == "canceled")
        return PrintHostJobState::Stopped;
    return PrintHostJobState::Printing;
}

std::optional<float> json_temperature(const json& object, const char* section, const char* key)
{
    const auto part = object.find(section);
    if (part == object.end() || !part->is_object())
        return std::nullopt;
    const auto value = part->find(key);
    return value != part->end() && value->is_number() ? std::optional<float>(value->get<float>()) : std::nullopt;
}

} // namespace

bool parse_cc2_job_status(const std::string& payload, PrintHostJobStatus& status, std::string& error)
{
    status            = {};
    const json root   = json::parse(payload, nullptr, false);
    const json* body  = root.is_object() && root.contains("result") && root["result"].is_object() ? &root["result"] : &root;
    if (!body->is_object() || !body->contains("machine_status") || !(*body)["machine_status"].is_object()) {
        error = "The printer's status had no machine status.";
        return false;
    }
    const json& machine    = (*body)["machine_status"];
    const json  print      = body->contains("print_status") && (*body)["print_status"].is_object() ? (*body)["print_status"] : json::object();
    const int   state      = json_int(machine, "status", -1);
    const int   sub_status = json_int(machine, "sub_status", 0);
    status.printer_state   = std::to_string(state) + "/" + std::to_string(sub_status);
    status.state           = cc2_job_state(state, sub_status, json_string(print, "state"));
    status.file            = json_string(print, "filename");
    if (machine.contains("progress") && machine["progress"].is_number())
        status.percent = std::clamp(json_int(machine, "progress", 0), 0, 100);
    if (print.contains("current_layer") && print["current_layer"].is_number())
        status.layer = json_int(print, "current_layer", 0);
    if (print.contains("total_layer") && print["total_layer"].is_number())
        status.total_layers = json_int(print, "total_layer", 0);
    if (print.contains("print_duration") && print["print_duration"].is_number())
        status.elapsed_seconds = json_int(print, "print_duration", 0);
    if (print.contains("remaining_time_sec") && print["remaining_time_sec"].is_number())
        status.remaining_seconds = json_int(print, "remaining_time_sec", 0);
    status.nozzle  = {json_temperature(*body, "extruder", "temperature"), json_temperature(*body, "extruder", "target")};
    status.bed     = {json_temperature(*body, "heater_bed", "temperature"), json_temperature(*body, "heater_bed", "target")};
    status.chamber = {json_temperature(*body, "chamber_sensor", "temperature"), std::nullopt};
    if (machine.contains("exception_status") && machine["exception_status"].is_array())
        for (const json& code : machine["exception_status"])
            status.errors.push_back(code.is_string() ? code.get<std::string>() : code.dump());
    return true;
}

std::optional<int> cc2_active_slot(const std::vector<ElegooCanvasTray>& trays)
{
    for (size_t i = 0; i < trays.size(); ++i)
        if (trays[i].status == 2)
            return static_cast<int>(i) + 1;
    return std::nullopt;
}

std::string canvas_slot_map_to_json(const std::vector<ElegooSlotMapEntry>& entries)
{
    json slots = json::array();
    for (const ElegooSlotMapEntry& entry : entries)
        slots.push_back(json{{"t", entry.t}, {"canvas_id", entry.canvas_id}, {"tray_id", entry.tray_id}});
    return slots.dump();
}

bool canvas_slot_map_from_json(const std::string& text, std::vector<ElegooSlotMapEntry>& entries, std::string& error)
{
    entries.clear();
    if (text.empty())
        return true;
    try {
        const json root = json::parse(text);
        if (!root.is_array()) {
            error = "CANVAS slot map is not a list.";
            return false;
        }
        for (const json& item : root) {
            if (!item.is_object())
                continue;
            ElegooSlotMapEntry entry;
            entry.t         = json_int(item, "t", 0);
            entry.canvas_id = json_int(item, "canvas_id", 0);
            entry.tray_id   = json_int(item, "tray_id", 0);
            entries.push_back(entry);
        }
        return true;
    } catch (const std::exception&) {
        error = "CANVAS slot map is not valid JSON.";
        return false;
    }
}

bool parse_canvas_status(const std::string& payload, std::vector<ElegooCanvasTray>& trays, std::string& error)
{
    trays.clear();
    try {
        const json root = json::parse(payload);
        if (!root.is_object()) {
            error = "CANVAS status was not a JSON object.";
            return false;
        }
        const json result = root.contains("result") && root["result"].is_object() ? root["result"] : root;
        const int  code   = json_int(result, "error_code", 0);
        if (code != 0) {
            error = "CANVAS status failed (" + std::to_string(code) + ").";
            return false;
        }
        if (result.contains("canvas_info") && result["canvas_info"].is_object()) {
            const json& info = result["canvas_info"];
            if (info.contains("canvas_list") && info["canvas_list"].is_array()) {
                for (const json& canvas : info["canvas_list"]) {
                    if (canvas.is_object())
                        read_tray_list(canvas, trays);
                }
            }
        } else if (result.contains("canvas_list") && result["canvas_list"].is_array()) {
            for (const json& canvas : result["canvas_list"]) {
                if (canvas.is_object())
                    read_tray_list(canvas, trays);
            }
        }
        return true;
    } catch (const std::exception&) {
        error = "CANVAS status was not valid JSON.";
        return false;
    }
}

bool parse_cc2_command_result(const std::string& payload, ElegooCc2CommandResult& result)
{
    result = ElegooCc2CommandResult{};
    try {
        const json root = json::parse(payload);
        if (!root.is_object()) {
            result.error = "Printer response was not a JSON object.";
            return false;
        }
        result.id     = json_int(root, "id", -1);
        result.method = json_int(root, "method", -1);
        if (root.contains("result") && root["result"].is_object()) {
            const json& body = root["result"];
            result.error_code = json_int(body, "error_code", 0);
            result.error      = json_string(body, "message");
            result.ok         = result.error_code == 0;
            if (!result.ok && result.error.empty())
                result.error = "The printer rejected the command (" + std::to_string(result.error_code) + ").";
            return true;
        }
        if (root.contains("error") && root["error"].is_string()) {
            result.error = root["error"].get<std::string>();
            result.ok    = result.error == "ok";
            return true;
        }
        result.ok = true;
        return true;
    } catch (const std::exception&) {
        result.error = "Printer response was not valid JSON.";
        return false;
    }
}

bool parse_cc2_register_response(const std::string& payload, std::string& error)
{
    try {
        const json root = json::parse(payload);
        if (!root.is_object()) {
            error = "Registration response was not a JSON object.";
            return false;
        }
        const std::string status = json_string(root, "error");
        if (status == "ok")
            return true;
        error = status.empty() ? "Printer registration failed." : status;
        return false;
    } catch (const std::exception&) {
        error = "Registration response was not valid JSON.";
        return false;
    }
}

std::string normalize_elegoo_printer_model(std::string printer_model)
{
    const std::string prefix = "Elegoo ";
    while (printer_model.size() >= prefix.size() * 2 &&
           printer_model.compare(0, prefix.size(), prefix) == 0 &&
           printer_model.compare(prefix.size(), prefix.size(), prefix) == 0)
        printer_model.erase(0, prefix.size());
    return printer_model;
}

bool parse_discovery_serial(const std::string& payload, std::string& serial, std::string& error)
{
    serial.clear();
    try {
        const json root = json::parse(payload);
        if (!root.is_object()) {
            error = "Discovery response was not a JSON object.";
            return false;
        }
        if (root.contains("result") && root["result"].is_object())
            serial = json_string(root["result"], "sn");
        if (serial.empty())
            serial = json_string(root, "sn");
        if (serial.empty()) {
            error = "Discovery response did not include a serial number.";
            return false;
        }
        return true;
    } catch (const std::exception&) {
        error = "Discovery response was not valid JSON.";
        return false;
    }
}

std::string make_cc2_client_id()
{
    std::random_device                 rd;
    std::mt19937                       gen(rd());
    std::uniform_int_distribution<int> dist(0, 9999);
    std::ostringstream                 os;
    os << "1_PC_" << std::setw(4) << std::setfill('0') << dist(gen);
    return os.str();
}

std::string make_cc2_request_id()
{
    std::random_device                 rd;
    std::mt19937                       gen(rd());
    std::uniform_int_distribution<int> nibble(0, 15);
    std::string                        id;
    id.reserve(32);
    for (int i = 0; i < 16; ++i)
        id.push_back("0123456789abcdef"[nibble(gen)]);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::ostringstream os;
    os << std::hex << ms;
    id += os.str();
    return id;
}

std::vector<unsigned char> mqtt_encode_connect(const std::string& client_id,
                                               const std::string& username,
                                               const std::string& password,
                                               std::uint16_t      keepalive_s)
{
    if (!mqtt_string_ok(client_id) || !mqtt_string_ok(username) || !mqtt_string_ok(password))
        return {};
    std::vector<unsigned char> body;
    append_mqtt_string(body, "MQTT");
    body.push_back(0x04); // MQTT 3.1.1
    body.push_back(0xC2); // username + password + clean session
    body.push_back(static_cast<unsigned char>((keepalive_s >> 8) & 0xFF));
    body.push_back(static_cast<unsigned char>(keepalive_s & 0xFF));
    append_mqtt_string(body, client_id);
    append_mqtt_string(body, username);
    append_mqtt_string(body, password);
    return finish_packet(0x10, body);
}

std::vector<unsigned char> mqtt_encode_subscribe(std::uint16_t packet_id, const std::string& topic, std::uint8_t qos)
{
    if (packet_id == 0 || !mqtt_string_ok(topic))
        return {};
    std::vector<unsigned char> body;
    body.push_back(static_cast<unsigned char>((packet_id >> 8) & 0xFF));
    body.push_back(static_cast<unsigned char>(packet_id & 0xFF));
    append_mqtt_string(body, topic);
    body.push_back(static_cast<unsigned char>(qos & 0x03));
    return finish_packet(0x82, body);
}

std::vector<unsigned char> mqtt_encode_publish(const std::string& topic, const std::string& payload)
{
    if (!mqtt_string_ok(topic))
        return {};
    std::vector<unsigned char> body;
    append_mqtt_string(body, topic);
    body.insert(body.end(), payload.begin(), payload.end());
    return finish_packet(0x30, body);
}

std::vector<MqttDecoded> MqttPacketDecoder::feed(const unsigned char* data, size_t len)
{
    std::vector<MqttDecoded> out;
    if (m_failed || data == nullptr || len == 0)
        return out;
    m_buf.insert(m_buf.end(), data, data + len);
    while (!m_failed) {
        if (m_buf.size() < 2)
            break;
        size_t   remaining = 0;
        size_t   rl_bytes  = 0;
        const RlStatus rl  = decode_remaining_length(m_buf, 1, remaining, rl_bytes);
        if (rl == RlStatus::NeedMore)
            break;
        if (rl == RlStatus::Malformed) {
            m_failed = true;
            m_error  = "MQTT remaining length is malformed.";
            break;
        }
        if (remaining > kMaxMqttPacket) {
            m_failed = true;
            m_error  = "MQTT packet is too large.";
            break;
        }
        const size_t total = 1 + rl_bytes + remaining;
        if (m_buf.size() < total)
            break;
        MqttDecoded decoded;
        std::string decode_error;
        if (!decode_one(m_buf[0], m_buf.data() + 1 + rl_bytes, remaining, decoded, decode_error)) {
            m_failed = true;
            m_error  = decode_error;
            break;
        }
        if (decoded.kind != MqttDecodedKind::None)
            out.push_back(std::move(decoded));
        m_buf.erase(m_buf.begin(), m_buf.begin() + static_cast<std::ptrdiff_t>(total));
    }
    return out;
}

} // namespace Slic3r
