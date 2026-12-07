#ifndef slic3r_ElegooCc2Protocol_hpp_
#define slic3r_ElegooCc2Protocol_hpp_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "PrintHostJob.hpp"
#include "PrintHostSlots.hpp"

namespace Slic3r {

// Centauri 2 / Centauri Carbon 2 CANVAS messages and the MQTT 3.1.1 packets
// that carry them. This unit does not open a socket.

struct ElegooCanvasTray
{
    int         canvas_id{0};
    int         tray_id{0};
    std::string brand;
    std::string filament_type;
    std::string filament_name;
    std::string filament_color;
    int         status{0}; // 0 empty, 1 loaded, 2 active
    bool        connected{true};
};

struct ElegooSlotMapEntry
{
    int t{0};
    int canvas_id{0};
    int tray_id{0};
};

struct ElegooCc2StartConfig
{
    std::string                     filename;
    bool                            delay_video{false};
    bool                            printer_check{false};
    std::vector<ElegooSlotMapEntry> slot_map;
};

struct ElegooCc2CommandResult
{
    int         id{-1};
    int         method{-1};
    int         error_code{-1};
    std::string error;
    bool        ok{false};
};

std::string build_cc2_register(const std::string& client_id, const std::string& request_id);
std::string build_cc2_get_canvas(int id);
std::string build_cc2_start_print(int id, const ElegooCc2StartConfig& config);
// The printer's status (method 1002), and the command that pauses (1021), resumes (1023) or stops (1022) its job.
std::string build_cc2_get_status(int id);
std::string build_cc2_job_command(int id, PrintHostJobCommand command);
std::string canvas_slot_map_to_json(const std::vector<ElegooSlotMapEntry>& entries);
bool        canvas_slot_map_from_json(const std::string& text, std::vector<ElegooSlotMapEntry>& entries, std::string& error);

bool parse_canvas_status(const std::string& payload, std::vector<ElegooCanvasTray>& trays, std::string& error);
// The job in a status reply (method 1002, or the api_status push): machine_status, print_status and the temperatures.
bool parse_cc2_job_status(const std::string& payload, PrintHostJobStatus& status, std::string& error);
// The active tray's place in `trays`, from 1; none with no tray active.
std::optional<int> cc2_active_slot(const std::vector<ElegooCanvasTray>& trays);
bool parse_cc2_command_result(const std::string& payload, ElegooCc2CommandResult& result);
bool parse_cc2_register_response(const std::string& payload, std::string& error);
bool parse_discovery_serial(const std::string& payload, std::string& serial, std::string& error);

std::string make_cc2_client_id();
std::string make_cc2_request_id();

// "Create printer" stores the vendor in front of a model name that already
// starts with it, so the saved value is "Elegoo Elegoo Centauri Carbon 2".
// Drop that repeated token. Other names are returned unchanged.
std::string normalize_elegoo_printer_model(std::string printer_model);

std::vector<unsigned char> mqtt_encode_connect(const std::string& client_id,
                                               const std::string& username,
                                               const std::string& password,
                                               std::uint16_t      keepalive_s);
std::vector<unsigned char> mqtt_encode_subscribe(std::uint16_t packet_id, const std::string& topic, std::uint8_t qos);
std::vector<unsigned char> mqtt_encode_publish(const std::string& topic, const std::string& payload);

struct MqttPublish
{
    std::string topic;
    std::string payload;
};

enum class MqttDecodedKind
{
    None,
    Connack,
    Suback,
    Publish
};

struct MqttDecoded
{
    MqttDecodedKind kind{MqttDecodedKind::None};
    std::uint8_t    connack_code{0xFF};
    std::uint8_t    suback_code{0xFF};
    std::uint16_t   packet_id{0};
    MqttPublish     publish;
};

// Reassembles MQTT packets from a TCP byte stream.
class MqttPacketDecoder
{
public:
    std::vector<MqttDecoded> feed(const unsigned char* data, size_t len);
    bool                     failed() const { return m_failed; }
    const std::string&       error() const { return m_error; }

private:
    std::vector<unsigned char> m_buf;
    bool                       m_failed{false};
    std::string                m_error;
};

// Short LAN session: MQTT 3.1.1 on TCP 1883, then one command.
bool elegoo_cc2_discover_serial(const std::string& host, std::string& serial, std::string& error);
// On failure `failure`, where given, says why.
bool elegoo_cc2_fetch_canvas(const std::string&             host,
                             const std::string&             serial,
                             const std::string&             password,
                             std::vector<ElegooCanvasTray>& trays,
                             std::string&                   error,
                             PrintHostSlotsFailure*         failure = nullptr);
// The printer's job, with the CANVAS tray feeding it. On failure `failure`, where given, says why.
bool elegoo_cc2_fetch_job_status(const std::string&     host,
                                 const std::string&     serial,
                                 const std::string&     password,
                                 PrintHostJobStatus&    status,
                                 std::string&           error,
                                 PrintHostSlotsFailure* failure = nullptr);
// Sends the job `command`, whatever state the job is in. On failure `failure`, where given, says why.
bool elegoo_cc2_send_job_command(const std::string&     host,
                                 const std::string&     serial,
                                 const std::string&     password,
                                 PrintHostJobCommand    command,
                                 std::string&           error,
                                 PrintHostSlotsFailure* failure = nullptr);
bool elegoo_cc2_start_print(const std::string&          host,
                            const std::string&          serial,
                            const std::string&          password,
                            const ElegooCc2StartConfig& config,
                            std::string&                error);

} // namespace Slic3r

#endif
