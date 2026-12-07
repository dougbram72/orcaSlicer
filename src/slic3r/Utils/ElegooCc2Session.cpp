#include "ElegooCc2Protocol.hpp"
#include "PrintHostJob.hpp"
#include "PrintHostSlots.hpp"

#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <nlohmann/json.hpp>

#include "AsioUtils.hpp"

namespace Slic3r {
namespace {

constexpr const char* kMqttUsername    = "elegoo";
constexpr const char* kDefaultPassword = "123456";
constexpr int         kInboxLimit      = 32;

std::string bare_host(std::string host)
{
    const auto scheme = host.find("://");
    if (scheme != std::string::npos)
        host.erase(0, scheme + 3);
    const auto slash = host.find('/');
    if (slash != std::string::npos)
        host.erase(slash);
    while (!host.empty() && std::isspace(static_cast<unsigned char>(host.front())))
        host.erase(host.begin());
    while (!host.empty() && std::isspace(static_cast<unsigned char>(host.back())))
        host.pop_back();
    if (!host.empty() && host.front() == '[') {
        const auto end = host.find(']');
        if (end != std::string::npos)
            return host.substr(1, end - 1);
    }
    const auto colon = host.rfind(':');
    if (colon != std::string::npos && host.find(':') == colon)
        host.erase(colon);
    return host;
}

std::string password_or_default(std::string password)
{
    return password.empty() ? kDefaultPassword : std::move(password);
}

class Cc2MqttSession
{
public:
    explicit Cc2MqttSession(std::chrono::milliseconds timeout)
        : m_timeout(timeout), m_stream(m_ioc)
    {}

    bool open(const std::string& host_in, const std::string& serial, const std::string& password_in, std::string& error)
    {
        const std::string host = bare_host(host_in);
        if (host.empty()) {
            error = "The printer address is empty.";
            return false;
        }
        if (serial.empty()) {
            error = "The printer serial number is empty.";
            return false;
        }
        const std::string password = password_or_default(password_in);

        boost::system::error_code rec;
        boost::asio::ip::tcp::resolver resolver(m_ioc);
        const auto endpoints = resolver.resolve(host, "1883", rec);
        if (rec) {
            error = "Could not resolve " + host + ": " + rec.message();
            m_failure = PrintHostSlotsFailure::Unreachable;
            return false;
        }
        const auto connect_ec = connect_until_done(m_ioc, m_stream, endpoints, m_timeout);
        if (connect_ec) {
            error = "Could not open MQTT on port 1883: " + connect_ec.message();
            m_failure = PrintHostSlotsFailure::Unreachable;
            return false;
        }

        m_client_id  = make_cc2_client_id();
        m_request_id = make_cc2_request_id();
        const auto packet = mqtt_encode_connect(m_client_id, kMqttUsername, password, 60);
        if (!write_packet(packet, error))
            return false;

        MqttDecoded connack;
        if (!wait_for([](const MqttDecoded& packet) { return packet.kind == MqttDecodedKind::Connack; }, connack, error))
            return false;
        if (connack.connack_code != 0) {
            if (connack.connack_code == 4 || connack.connack_code == 5) {
                error     = "The printer rejected the access code.";
                m_failure = PrintHostSlotsFailure::AuthFailed;
            } else
                error = "MQTT connection was refused (" + std::to_string(connack.connack_code) + ").";
            return false;
        }

        const std::string register_response = "elegoo/" + serial + "/" + m_request_id + "/register_response";
        const std::string register_request  = "elegoo/" + serial + "/api_register";
        if (!subscribe(register_response, error))
            return false;
        if (!write_packet(mqtt_encode_publish(register_request, build_cc2_register(m_client_id, m_request_id)), error))
            return false;

        MqttDecoded registered;
        if (!wait_for([](const MqttDecoded& packet) { return packet.kind == MqttDecodedKind::Publish; }, registered, error))
            return false;
        if (!parse_cc2_register_response(registered.publish.payload, error))
            return false;

        m_api_request = "elegoo/" + serial + "/" + m_client_id + "/api_request";
        const std::string api_response = "elegoo/" + serial + "/" + m_client_id + "/api_response";
        if (!subscribe(api_response, error))
            return false;
        return write_packet(mqtt_encode_publish(m_api_request, "{\"type\":\"PING\"}"), error);
    }

    bool command(const std::string& payload, int expect_id, std::string& response, std::string& error)
    {
        if (m_api_request.empty()) {
            error = "MQTT session is not registered.";
            return false;
        }
        if (!write_packet(mqtt_encode_publish(m_api_request, payload), error))
            return false;
        MqttDecoded reply;
        const bool found = wait_for(
            [expect_id](const MqttDecoded& packet) {
                if (packet.kind != MqttDecodedKind::Publish)
                    return false;
                const json root = json::parse(packet.publish.payload, nullptr, false);
                return !root.is_discarded() && root.is_object() && root.value("id", -1) == expect_id;
            },
            reply, error);
        if (!found)
            return false;
        response = std::move(reply.publish.payload);
        return true;
    }

    // Why open() or command() failed: unreachable, auth_failed, else bad_reply.
    PrintHostSlotsFailure failure() const { return m_failure; }

private:
    using json = nlohmann::json;

    bool write_packet(const std::vector<unsigned char>& packet, std::string& error)
    {
        if (packet.empty()) {
            error = "MQTT packet was empty.";
            return false;
        }
        m_stream.expires_after(m_timeout);
        const auto ec = run_until_done(m_ioc, [&](auto&& handler) {
            boost::asio::async_write(m_stream, boost::asio::buffer(packet), std::forward<decltype(handler)>(handler));
        });
        if (ec) {
            error = "MQTT write failed: " + ec.message();
            return false;
        }
        return true;
    }

    bool subscribe(const std::string& topic, std::string& error)
    {
        const std::uint16_t packet_id = m_packet_id++;
        if (!write_packet(mqtt_encode_subscribe(packet_id, topic, 0), error))
            return false;
        MqttDecoded ack;
        if (!wait_for(
                [packet_id](const MqttDecoded& packet) {
                    return packet.kind == MqttDecodedKind::Suback && packet.packet_id == packet_id;
                },
                ack, error))
            return false;
        if (ack.suback_code == 0x80) {
            error = "The printer rejected an MQTT subscription.";
            return false;
        }
        return true;
    }

    template<typename Pred>
    bool wait_for(Pred pred, MqttDecoded& found, std::string& error)
    {
        const auto deadline = std::chrono::steady_clock::now() + m_timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (m_decoder.failed()) {
                error = m_decoder.error();
                return false;
            }
            if (take_match(pred, found))
                return true;

            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0)
                break;
            std::array<unsigned char, 8192> tmp{};
            std::size_t                     got = 0;
            m_stream.expires_after(remaining);
            const auto ec = run_until_done(m_ioc, [&](auto&& handler) {
                m_stream.async_read_some(boost::asio::buffer(tmp),
                                         [handler = std::forward<decltype(handler)>(handler), &got](boost::beast::error_code rec, std::size_t n) mutable {
                                             if (!rec)
                                                 got = n;
                                             handler(rec);
                                         });
            });
            if (ec) {
                error = "The printer did not answer in time (" + ec.message() + ").";
                return false;
            }
            if (got == 0) {
                error = "The printer closed the MQTT connection.";
                return false;
            }
            auto packets = m_decoder.feed(tmp.data(), got);
            for (auto& packet : packets) {
                m_inbox.push_back(std::move(packet));
                if (m_inbox.size() > kInboxLimit)
                    m_inbox.pop_front();
            }
        }
        error = "The printer did not answer in time.";
        return false;
    }

    template<typename Pred>
    bool take_match(Pred pred, MqttDecoded& found)
    {
        for (auto it = m_inbox.begin(); it != m_inbox.end(); ++it) {
            if (!pred(*it))
                continue;
            found = std::move(*it);
            m_inbox.erase(it);
            return true;
        }
        return false;
    }

    std::chrono::milliseconds  m_timeout;
    PrintHostSlotsFailure      m_failure{PrintHostSlotsFailure::BadReply};
    boost::asio::io_context    m_ioc;
    boost::beast::tcp_stream   m_stream;
    MqttPacketDecoder          m_decoder;
    std::deque<MqttDecoded>    m_inbox;
    std::uint16_t              m_packet_id{1};
    std::string                m_client_id;
    std::string                m_request_id;
    std::string                m_api_request;
};

} // namespace

bool elegoo_cc2_discover_serial(const std::string& host_in, std::string& serial, std::string& error)
{
    serial.clear();
    const std::string host = bare_host(host_in);
    if (host.empty()) {
        error = "The printer address is empty.";
        return false;
    }

    boost::asio::io_context        ioc;
    boost::asio::ip::udp::resolver resolver(ioc);
    boost::system::error_code      rec;
    const auto                     endpoints = resolver.resolve(host, "52700", rec);
    if (rec || endpoints.begin() == endpoints.end()) {
        error = "Could not resolve the printer for discovery.";
        return false;
    }

    const auto                     endpoint = endpoints.begin()->endpoint();
    boost::asio::ip::udp::socket   socket(ioc);
    socket.open(endpoint.protocol(), rec);
    if (rec) {
        error = "Could not open a discovery socket.";
        return false;
    }
    const std::string request = "{\"id\":0,\"method\":7000}";
    socket.send_to(boost::asio::buffer(request), endpoint, 0, rec);
    if (rec) {
        error = "Discovery send failed: " + rec.message();
        return false;
    }

    std::array<char, 2048>         buf{};
    boost::asio::ip::udp::endpoint sender;
    std::size_t                    got       = 0;
    bool                           timed_out = false;
    boost::asio::steady_timer      timer(ioc);
    timer.expires_after(std::chrono::seconds(3));
    timer.async_wait([&](const boost::system::error_code& tec) {
        if (!tec) {
            timed_out = true;
            boost::system::error_code ignored;
            socket.close(ignored);
        }
    });
    socket.async_receive_from(boost::asio::buffer(buf), sender, [&](const boost::system::error_code& ec, std::size_t n) {
        rec = ec;
        got = n;
        timer.cancel();
    });
    ioc.restart();
    ioc.run();
    if (timed_out || rec || got == 0) {
        error = "The printer did not answer discovery on UDP port 52700.";
        return false;
    }
    return parse_discovery_serial(std::string(buf.data(), got), serial, error);
}

bool elegoo_cc2_fetch_canvas(const std::string&             host,
                             const std::string&             serial,
                             const std::string&             password,
                             std::vector<ElegooCanvasTray>& trays,
                             std::string&                   error,
                             PrintHostSlotsFailure*         failure)
{
    trays.clear();
    Cc2MqttSession session(std::chrono::seconds(6));
    std::string    response;
    if (!session.open(host, serial, password, error) || !session.command(build_cc2_get_canvas(1), 1, response, error)) {
        if (failure != nullptr)
            *failure = session.failure();
        return false;
    }
    if (!parse_canvas_status(response, trays, error)) {
        if (failure != nullptr)
            *failure = PrintHostSlotsFailure::BadReply;
        return false;
    }
    return true;
}

bool elegoo_cc2_fetch_job_status(const std::string&     host,
                                 const std::string&     serial,
                                 const std::string&     password,
                                 PrintHostJobStatus&    status,
                                 std::string&           error,
                                 PrintHostSlotsFailure* failure)
{
    status = {};
    Cc2MqttSession session(std::chrono::seconds(6));
    std::string    response;
    if (!session.open(host, serial, password, error) || !session.command(build_cc2_get_status(1), 1, response, error)) {
        if (failure != nullptr)
            *failure = session.failure();
        return false;
    }
    if (!parse_cc2_job_status(response, status, error)) {
        if (failure != nullptr)
            *failure = PrintHostSlotsFailure::BadReply;
        return false;
    }
    // The tray feeding the nozzle is in the CANVAS status, not the printer's; a status without it is still the status.
    std::string                   canvas, canvas_error;
    std::vector<ElegooCanvasTray> trays;
    std::string                   ignored;
    if (session.command(build_cc2_get_canvas(2), 2, canvas, canvas_error) && parse_canvas_status(canvas, trays, ignored))
        status.active_slot = cc2_active_slot(trays);
    return true;
}

bool elegoo_cc2_send_job_command(const std::string&     host,
                                 const std::string&     serial,
                                 const std::string&     password,
                                 PrintHostJobCommand    command,
                                 std::string&           error,
                                 PrintHostSlotsFailure* failure)
{
    Cc2MqttSession session(std::chrono::seconds(8));
    std::string    response;
    if (!session.open(host, serial, password, error) || !session.command(build_cc2_job_command(1, command), 1, response, error)) {
        if (failure != nullptr)
            *failure = session.failure();
        return false;
    }
    ElegooCc2CommandResult result;
    if (!parse_cc2_command_result(response, result) || !result.ok) {
        error = result.error.empty() ? "The printer rejected the command." : result.error;
        if (failure != nullptr)
            *failure = PrintHostSlotsFailure::BadReply;
        return false;
    }
    return true;
}

bool elegoo_cc2_start_print(const std::string&          host,
                            const std::string&          serial,
                            const std::string&          password,
                            const ElegooCc2StartConfig& config,
                            std::string&                error)
{
    Cc2MqttSession session(std::chrono::seconds(8));
    if (!session.open(host, serial, password, error))
        return false;
    std::string response;
    if (!session.command(build_cc2_start_print(1, config), 1, response, error))
        return false;
    ElegooCc2CommandResult result;
    if (!parse_cc2_command_result(response, result) || !result.ok) {
        error = result.error.empty() ? "The printer rejected the print." : result.error;
        return false;
    }
    return true;
}

} // namespace Slic3r
