#include "Printers.hpp"

#include <cstdint>
#include <ios>
#include <random>
#include <sstream>
#include <string>
#include <utility>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/system/error_code.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"

namespace Slic3r { namespace GUI { namespace Mcp { namespace Printers {

using nlohmann::json;

namespace {

bool pref(const char* key)
{
    const AppConfig* config = wxGetApp().app_config;
    return config != nullptr && config->get_bool(key);
}

[[noreturn]] void refuse(const char* key, const std::string& what, const std::string& label)
{
    fail("printer_access_disabled",
         "The user has not allowed AI agents to " + what + ". This is off by default and only the user can switch it on.",
         "Ask the user to switch on \"" + label + "\" in Preferences, AI features, if they want this. No tool can change it.",
         {{"preference", key}});
}

// 64-bit FNV-1a. Not a cryptographic hash: the salt is what keeps the serial number out of reach.
uint64_t fnv1a(const std::string& text)
{
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

const std::string& salt()
{
    static std::string value;
    if (!value.empty())
        return value;
    namespace fs        = boost::filesystem;
    const fs::path dir  = fs::path(data_dir()) / "mcp";
    const fs::path file = dir / "printer_salt";
    {
        boost::nowide::ifstream in(file.string());
        std::string             line;
        if (in && std::getline(in, line) && line.size() >= 16)
            value = line;
    }
    if (value.empty()) {
        std::random_device rd;
        std::ostringstream ss;
        ss << std::hex;
        for (int i = 0; i < 4; ++i)
            ss << static_cast<uint32_t>(rd());
        value = ss.str();
        boost::system::error_code ec;
        fs::create_directories(dir, ec);
        boost::nowide::ofstream out(file.string(), std::ios::trunc);
        if (out)
            out << value << "\n";
        else
            BOOST_LOG_TRIVIAL(warning) << "MCP: cannot store the printer id salt; printer ids change on restart";
    }
    return value;
}

} // namespace

bool read_allowed() { return pref(kPrefRead); }
bool send_allowed() { return pref(kPrefSend); }
bool send_unattended() { return send_allowed() && pref(kPrefSendUnattended); }

void require_read()
{
    if (!read_allowed())
        refuse(kPrefRead, "read printer status", "Allow AI agents to read printer status");
}

void require_send()
{
    if (!send_allowed())
        refuse(kPrefSend, "send print jobs or control printers", "Allow AI agents to send print jobs");
}

void fail(const std::string& code, const std::string& message, const std::string& hint, json details)
{
    json out = json::object();
    if (details.is_object())
        out = std::move(details);
    else if (!details.is_null())
        out["details"] = std::move(details);
    out["code"] = code;
    if (!hint.empty())
        out["hint"] = hint;
    throw ToolFailure(message, std::move(out));
}

std::string make_id(const std::string& prefix, const std::string& key)
{
    const uint64_t     h = fnv1a(salt() + "|" + prefix + "|" + key);
    std::ostringstream ss;
    ss << std::hex;
    ss.width(16);
    ss.fill('0');
    ss << h;
    return prefix + "_" + ss.str().substr(0, 10);
}

}}}} // namespace Slic3r::GUI::Mcp::Printers
