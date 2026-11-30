#include "ControlProtocol.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <exception>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace Control {

namespace {

json rpc_result(const json& id, json result) { return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}; }

json rpc_error(const json& id, int code, const std::string& message)
{
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", json{{"code", code}, {"message", message}}}};
}

json tool_error_result(const std::string& message)
{
    return json{{"content", json::array({json{{"type", "text"}, {"text", message}}})}, {"isError", true}};
}

json tool_list(const ToolHost& host)
{
    json tools = json::array();
    for (const ToolSpec& spec : host.tools()) {
        json tool = json{{"name", spec.name}, {"description", spec.description}, {"inputSchema", spec.input_schema}};
        json annotations = json::object();
        annotations["readOnlyHint"] = spec.read_only;
        if (!spec.read_only)
            annotations["destructiveHint"] = spec.destructive;
        annotations["openWorldHint"] = false;
        tool["annotations"]          = annotations;
        tools.push_back(std::move(tool));
    }
    return json{{"tools", tools}};
}

json call_tool(const json& params, ToolHost& host)
{
    const std::string name      = params.value("name", std::string());
    json              arguments = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
    try {
        ToolResult result = host.call(name, arguments);
        json content = json::array();
        content.push_back(json{{"type", "text"}, {"text", result.data.dump(1)}});
        for (const ToolImage& image : result.images)
            content.push_back(json{{"type", "image"}, {"data", image.base64}, {"mimeType", image.mime_type}});
        return json{{"content", content}, {"isError", false}};
    } catch (const ToolError& err) {
        return tool_error_result(err.what());
    } catch (const json::exception& err) {
        return tool_error_result(std::string("Invalid argument: ") + err.what());
    } catch (const std::exception& err) {
        return tool_error_result(std::string("Internal error in OrcaSlicer: ") + err.what());
    } catch (...) {
        return tool_error_result("Internal error in OrcaSlicer");
    }
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

} // namespace

const std::vector<std::string>& supported_protocol_versions()
{
    static const std::vector<std::string> versions{"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
    return versions;
}

std::optional<json> handle_jsonrpc(const json& message, const ServerInfo& info, ToolHost& host)
{
    if (!message.is_object() || message.value("jsonrpc", std::string()) != "2.0" || !message.contains("method") ||
        !message["method"].is_string())
        return rpc_error(message.is_object() && message.contains("id") ? message["id"] : json(nullptr), -32600, "Invalid Request");

    const bool        is_notification = !message.contains("id");
    const json        id              = is_notification ? json(nullptr) : message["id"];
    const std::string method          = message["method"].get<std::string>();
    const json        params          = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();

    if (is_notification)
        return std::nullopt; // notifications/initialized, notifications/cancelled, ...

    if (method == "initialize") {
        const auto&       versions  = supported_protocol_versions();
        const std::string requested = params.value("protocolVersion", std::string());
        const std::string version   = std::find(versions.begin(), versions.end(), requested) != versions.end() ? requested : versions[1];
        json result = json{{"protocolVersion", version},
                           {"capabilities", json{{"tools", json{{"listChanged", false}}}}},
                           {"serverInfo", json{{"name", info.name}, {"version", info.version}}}};
        if (!info.instructions.empty())
            result["instructions"] = info.instructions;
        return rpc_result(id, result);
    }
    if (method == "ping")
        return rpc_result(id, json::object());
    if (method == "tools/list")
        return rpc_result(id, tool_list(host));
    if (method == "tools/call") {
        const std::string name  = params.value("name", std::string());
        const auto&       tools = host.tools();
        if (std::none_of(tools.begin(), tools.end(), [&name](const ToolSpec& spec) { return spec.name == name; }))
            return rpc_error(id, -32602, "Unknown tool: " + name);
        return rpc_result(id, call_tool(params, host));
    }
    if (method == "resources/list")
        return rpc_result(id, json{{"resources", json::array()}});
    if (method == "prompts/list")
        return rpc_result(id, json{{"prompts", json::array()}});
    return rpc_error(id, -32601, "Method not found: " + method);
}

std::string handle_jsonrpc_body(const std::string& body, const ServerInfo& info, ToolHost& host)
{
    json message;
    try {
        message = json::parse(body);
    } catch (const json::exception&) {
        return rpc_error(nullptr, -32700, "Parse error").dump();
    }
    if (message.is_array()) {
        if (message.empty())
            return rpc_error(nullptr, -32600, "Invalid Request").dump();
        json responses = json::array();
        for (const json& item : message)
            if (std::optional<json> response = handle_jsonrpc(item, info, host))
                responses.push_back(std::move(*response));
        return responses.empty() ? std::string() : responses.dump();
    }
    std::optional<json> response = handle_jsonrpc(message, info, host);
    return response ? response->dump() : std::string();
}

bool host_header_allowed(const std::string& host, unsigned short port)
{
    const std::string h      = lower(host);
    const std::string suffix = ":" + std::to_string(port);
    for (const char* name : {"127.0.0.1", "localhost", "[::1]"})
        if (h == std::string(name) + suffix)
            return true;
    return false;
}

bool authorization_matches(const std::string& authorization_header, const std::string& token)
{
    static const std::string prefix = "Bearer ";
    if (token.empty() || authorization_header.size() != prefix.size() + token.size() ||
        authorization_header.compare(0, prefix.size(), prefix) != 0)
        return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < token.size(); ++i)
        diff |= static_cast<unsigned char>(authorization_header[prefix.size() + i] ^ token[i]);
    return diff == 0;
}

bool glob_match(const std::string& pattern, const std::string& text, bool case_insensitive)
{
    auto eq = [case_insensitive](char a, char b) {
        return case_insensitive ? std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)) : a == b;
    };
    // Iterative matcher with backtracking to the last '*'.
    size_t p = 0, t = 0, star = std::string::npos, mark = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || (pattern[p] != '*' && eq(pattern[p], text[t])))) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            mark = t;
        } else if (star != std::string::npos) {
            p = star + 1;
            t = ++mark;
        } else
            return false;
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

std::string json_to_config_string(const json& value)
{
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_boolean())
        return value.get<bool>() ? "1" : "0";
    if (value.is_number_integer())
        return std::to_string(value.get<long long>());
    if (value.is_number()) {
        std::ostringstream ss;
        ss.imbue(std::locale::classic());
        ss.precision(10);
        ss << value.get<double>();
        return ss.str();
    }
    if (value.is_array()) {
        std::string out;
        for (const json& item : value) {
            if (!out.empty())
                out += ",";
            out += json_to_config_string(item);
        }
        return out;
    }
    throw ToolError("Setting values must be strings, numbers, booleans or arrays of those");
}

bool has_arg(const json& args, const char* key) { return args.is_object() && args.contains(key) && !args[key].is_null(); }

int arg_int(const json& args, const char* key, std::optional<int> fallback)
{
    if (!has_arg(args, key)) {
        if (fallback)
            return *fallback;
        throw ToolError(std::string("Missing argument '") + key + "'");
    }
    const json& v = args[key];
    if (v.is_number_integer())
        return v.get<int>();
    if (v.is_number_float() && std::floor(v.get<double>()) == v.get<double>())
        return int(v.get<double>());
    throw ToolError(std::string("'") + key + "' must be an integer");
}

double arg_double(const json& args, const char* key, std::optional<double> fallback)
{
    if (!has_arg(args, key)) {
        if (fallback)
            return *fallback;
        throw ToolError(std::string("Missing argument '") + key + "'");
    }
    const json& v = args[key];
    if (!v.is_number())
        throw ToolError(std::string("'") + key + "' must be a number");
    return v.get<double>();
}

bool arg_bool(const json& args, const char* key, std::optional<bool> fallback)
{
    if (!has_arg(args, key)) {
        if (fallback)
            return *fallback;
        throw ToolError(std::string("Missing argument '") + key + "'");
    }
    const json& v = args[key];
    if (!v.is_boolean())
        throw ToolError(std::string("'") + key + "' must be true or false");
    return v.get<bool>();
}

std::string arg_string(const json& args, const char* key, std::optional<std::string> fallback)
{
    if (!has_arg(args, key)) {
        if (fallback)
            return *fallback;
        throw ToolError(std::string("Missing argument '") + key + "'");
    }
    const json& v = args[key];
    if (!v.is_string())
        throw ToolError(std::string("'") + key + "' must be a string");
    return v.get<std::string>();
}

std::vector<double> arg_doubles(const json& args, const char* key, size_t expected_size)
{
    if (!has_arg(args, key))
        throw ToolError(std::string("Missing argument '") + key + "'");
    const json& v = args[key];
    if (!v.is_array() || v.size() != expected_size)
        throw ToolError(std::string("'") + key + "' must be an array of " + std::to_string(expected_size) + " numbers");
    std::vector<double> out;
    for (const json& item : v) {
        if (!item.is_number())
            throw ToolError(std::string("'") + key + "' must contain numbers only");
        out.push_back(item.get<double>());
    }
    return out;
}

std::string normalize_hex_color(const std::string& color)
{
    std::string c = color;
    if (!c.empty() && c.front() == '#')
        c.erase(0, 1);
    if (c.size() != 6 || !std::all_of(c.begin(), c.end(), [](unsigned char ch) { return std::isxdigit(ch) != 0; }))
        throw ToolError("Colors must be given as \"#RRGGBB\", got \"" + color + "\"");
    std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return char(std::toupper(ch)); });
    return "#" + c;
}

}} // namespace Slic3r::Control
