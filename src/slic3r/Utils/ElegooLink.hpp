#ifndef slic3r_ElegooLink_hpp_
#define slic3r_ElegooLink_hpp_

#include <boost/optional/optional.hpp>
#include <cstddef>
#include <boost/filesystem/path.hpp>
#include <string>
#include <vector>
#include <wx/string.h>
#include <boost/optional.hpp>
#include <boost/asio/ip/address.hpp>

#include "PrintHost.hpp"
#include "OctoPrint.hpp"
#include "ElegooCc2Protocol.hpp"
#include "PrintHostJob.hpp"
#include "PrintHostSlots.hpp"

class WebSocketClient;
namespace boost { template <class T> class optional; }
namespace Slic3r {

class DynamicPrintConfig;
class Http;

class ElegooLink : public OctoPrint
{
public:
    ElegooLink(DynamicPrintConfig *config);
    ~ElegooLink() override = default;
    static std::string get_print_host_webui(DynamicPrintConfig *config);
    const char* get_name() const override;
    virtual bool test(wxString &curl_msg) const override;
    wxString get_test_ok_msg() const override;
    wxString get_test_failed_msg(wxString& msg) const override;
    bool upload(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn) const override;
    std::string get_sn() const override;
    bool has_auto_discovery() const override { return false; }
    bool can_test() const override { return true; }
    PrintHostPostUploadActions get_post_upload_actions() const override;
    bool is_cc2() const;
    // Reads a CC2's CANVAS trays. On failure `failure`, where given, says why.
    bool fetch_canvas_trays(std::vector<ElegooCanvasTray>& trays, wxString& error, PrintHostSlotsFailure* failure = nullptr) const;
    // Reads a CC2's job. On failure `failure`, where given, says why.
    bool fetch_job_status(PrintHostJobStatus& status, wxString& error, PrintHostSlotsFailure* failure = nullptr) const;
    // Sends a CC2's job `command`, whatever state the job is in. On failure `failure`, where given, says why.
    bool send_job_command(PrintHostJobCommand command, wxString& error, PrintHostSlotsFailure* failure = nullptr) const;
private:
    // A CC2's MQTT address and serial number, read from the printer where it was not known; false where neither was found.
    bool cc2_session_target(std::string& host, std::string& serial, PrintHostSlotsFailure* failure) const;
protected:
#ifdef WIN32
    virtual bool upload_inner_with_resolved_ip(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn, const boost::asio::ip::address& resolved_addr) const override;
#endif
    virtual bool validate_version_text(const boost::optional<std::string> &version_text) const override;
    virtual bool upload_inner_with_host(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn) const override;

#ifdef WIN32
    bool elegoo_test_with_resolved_ip(wxString& curl_msg) const;
#endif
private:
    bool elegoo_test(wxString& curl_msg) const;
    bool elegoo_cc2_test(wxString& curl_msg) const;
    bool print(WebSocketClient&  client,
               std::string       timeLapse,
               std::string       heatedBedLeveling,
               std::string       bedType,
               const std::string filename, ErrorFn error_fn) const;
    bool checkResult(WebSocketClient&  client,
               ErrorFn           error_fn) const;

    bool loopUpload(std::string url, PrintHostUpload upload_data,
                    ProgressFn        prorgess_fn,
                    ErrorFn           error_fn,
                    InfoFn            info_fn) const;
    bool loopUploadCC2(std::string url,
                       const std::string& host_header,
                       PrintHostUpload    upload_data,
                       ProgressFn         prorgess_fn,
                       ErrorFn            error_fn,
                       InfoFn             info_fn) const;

    bool uploadPart(Http &http,
                    std::string       md5,
                    std::string       uuid,
                    std::string       path,
                    std::string       filename,
                    size_t            filesize,
                    size_t            offset,
                    size_t            length,
                    ProgressFn        prorgess_fn,
                    ErrorFn           error_fn,
                    InfoFn            info_fn) const;
    bool uploadPartCC2(Http&                           http,
                       const std::string&             host_header,
                       const std::string&             token,
                       const std::string&             md5,
                       const boost::filesystem::path& path,
                       const std::string&             filename,
                       size_t                         filesize,
                       size_t                         offset,
                       size_t                         length,
                       ProgressFn                     prorgess_fn,
                       ErrorFn                        error_fn) const;

    std::string cc2_token() const;
    void start_cc2_print(const std::string& mqtt_host, const std::string& filename, const PrintHostUpload& upload_data, ErrorFn error_fn) const;
    std::string make_cc2_info_url() const;
    std::string make_cc2_upload_url() const;
#ifdef WIN32
    bool elegoo_cc2_test_with_resolved_ip(wxString& curl_msg) const;
#endif

    std::string m_printerModel;
};
}

#endif
