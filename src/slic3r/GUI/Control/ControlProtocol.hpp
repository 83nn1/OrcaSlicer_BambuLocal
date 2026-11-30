#pragma once

// Protocol layer of the local control interface (see docs/HLSD/control-interface.md).
//
// The control server speaks the Model Context Protocol (MCP) as JSON-RPC 2.0 over HTTP on the
// loopback interface. This header holds the parts that do not touch the GUI: request checks,
// JSON-RPC/MCP dispatch onto a tool table, and the small helpers the tools share for reading
// their arguments. Keeping them free of wxWidgets lets the unit tests exercise them directly.

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r { namespace Control {

using json = nlohmann::json;

// A tool failed in a way the caller can fix (bad argument, nothing selected, ...). It is reported
// as a tool result with isError set, so the model sees the message and can retry.
struct ToolError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct ToolImage
{
    std::string mime_type; // e.g. "image/png"
    std::string base64;
};

struct ToolResult
{
    json                   data = json::object();
    std::vector<ToolImage> images;
};

struct ToolSpec
{
    std::string name;
    std::string description;
    json        input_schema = json{{"type", "object"}, {"properties", json::object()}};
    // Hints passed through as MCP tool annotations.
    bool        read_only   = false;
    bool        destructive = false;
};

// What the protocol layer needs from the tool implementation.
class ToolHost
{
public:
    virtual ~ToolHost() = default;
    virtual const std::vector<ToolSpec>& tools() const = 0;
    // Runs a tool. Throws ToolError for a failure the caller should see as a tool error, any other
    // exception for an internal failure (also reported as a tool error, prefixed as internal).
    virtual ToolResult call(const std::string& name, const json& arguments) = 0;
};

struct ServerInfo
{
    std::string name;
    std::string version;
    std::string instructions;
};

// MCP protocol versions this server can answer, newest first.
const std::vector<std::string>& supported_protocol_versions();

// Handles one JSON-RPC message. Returns the response, or nothing for a notification.
std::optional<json> handle_jsonrpc(const json& message, const ServerInfo& info, ToolHost& host);

// Handles an HTTP request body that holds one JSON-RPC message or a batch. Returns the response
// body, or an empty string when nothing has to be answered (notifications only).
std::string handle_jsonrpc_body(const std::string& body, const ServerInfo& info, ToolHost& host);

// --- HTTP request checks -------------------------------------------------------------------

// The Host header must name the loopback address and our port. This blocks DNS rebinding, where a
// web page resolves its own host name to 127.0.0.1 to reach local services.
bool host_header_allowed(const std::string& host, unsigned short port);

// "Authorization: Bearer <token>", compared in constant time.
bool authorization_matches(const std::string& authorization_header, const std::string& token);

// --- Helpers shared by the tools ------------------------------------------------------------

// Shell-style wildcard match: '*' any run, '?' one character. Case-insensitive when asked.
bool glob_match(const std::string& pattern, const std::string& text, bool case_insensitive = true);

// Converts a JSON argument to the string form the config deserializer reads: numbers and booleans
// as their text ("1"/"0" for booleans), strings unchanged, arrays joined with commas (the form
// vector options use).
std::string json_to_config_string(const json& value);

// Typed argument access with readable errors ("'plate' must be an integer").
int                      arg_int(const json& args, const char* key, std::optional<int> fallback = std::nullopt);
double                   arg_double(const json& args, const char* key, std::optional<double> fallback = std::nullopt);
bool                     arg_bool(const json& args, const char* key, std::optional<bool> fallback = std::nullopt);
std::string              arg_string(const json& args, const char* key, std::optional<std::string> fallback = std::nullopt);
std::vector<double>      arg_doubles(const json& args, const char* key, size_t expected_size);
bool                     has_arg(const json& args, const char* key);

// Parses "#RRGGBB" (or "RRGGBB"); returns the canonical upper-case "#RRGGBB" or throws ToolError.
std::string normalize_hex_color(const std::string& color);

}} // namespace Slic3r::Control
