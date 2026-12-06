#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <nlohmann/json.hpp>

#include "slic3r/GUI/Control/ControlProtocol.hpp"

using namespace Slic3r::Control;

namespace {

// Tool table with one tool per way a call can end.
class FakeHost : public ToolHost
{
public:
    FakeHost()
    {
        ToolSpec echo;
        echo.name      = "echo";
        echo.read_only = true;
        m_tools.push_back(echo);

        ToolSpec fail;
        fail.name        = "fail";
        fail.destructive = true;
        m_tools.push_back(fail);

        ToolSpec crash;
        crash.name = "crash";
        m_tools.push_back(crash);

        ToolSpec picture;
        picture.name = "picture";
        m_tools.push_back(picture);
    }

    const std::vector<ToolSpec>& tools() const override { return m_tools; }

    ToolResult call(const std::string& name, const json& arguments) override
    {
        ++calls;
        if (name == "fail")
            throw ToolError("Nothing is selected");
        if (name == "crash")
            throw std::runtime_error("boom");
        ToolResult result;
        result.data = json{{"arguments", arguments}};
        if (name == "picture")
            result.images.push_back(ToolImage{"image/png", "iVBORw0KGgo="});
        return result;
    }

    int calls = 0;

private:
    std::vector<ToolSpec> m_tools;
};

ServerInfo test_info() { return ServerInfo{"orcaslicer-test", "1.2.3", "Test instructions"}; }

json request(const std::string& method, json params = json::object(), json id = 1)
{
    return json{{"jsonrpc", "2.0"}, {"id", std::move(id)}, {"method", method}, {"params", std::move(params)}};
}

json call(FakeHost& host, const json& message)
{
    std::optional<json> response = handle_jsonrpc(message, test_info(), host);
    REQUIRE(response.has_value());
    return *response;
}

} // namespace

TEST_CASE("Initialize answers with the requested protocol version and the server info", "[ControlInterface]")
{
    FakeHost   host;
    const json response = call(host, request("initialize", json{{"protocolVersion", "2025-03-26"}}));

    CHECK(response["id"] == 1);
    CHECK(response["result"]["protocolVersion"] == "2025-03-26");
    CHECK(response["result"]["serverInfo"]["name"] == "orcaslicer-test");
    CHECK(response["result"]["serverInfo"]["version"] == "1.2.3");
    CHECK(response["result"]["instructions"] == "Test instructions");
    CHECK(response["result"]["capabilities"].contains("tools"));
}

TEST_CASE("Initialize falls back to a supported protocol version for an unknown one", "[ControlInterface]")
{
    FakeHost          host;
    const json        response = call(host, request("initialize", json{{"protocolVersion", "1999-01-01"}}));
    const std::string version  = response["result"]["protocolVersion"].get<std::string>();
    const auto&       versions = supported_protocol_versions();

    CHECK(std::find(versions.begin(), versions.end(), version) != versions.end());
}

TEST_CASE("Tools list carries every tool with its annotations", "[ControlInterface]")
{
    FakeHost   host;
    const json tools = call(host, request("tools/list"))["result"]["tools"];

    REQUIRE(tools.size() == host.tools().size());
    CHECK(tools[0]["name"] == "echo");
    CHECK(tools[0]["inputSchema"]["type"] == "object");
    CHECK(tools[0]["annotations"]["readOnlyHint"] == true);
    CHECK(tools[1]["annotations"]["destructiveHint"] == true);
}

TEST_CASE("A tool call returns the tool's data as text content", "[ControlInterface]")
{
    FakeHost   host;
    const json result = call(host, request("tools/call", json{{"name", "echo"}, {"arguments", {{"plate", 2}}}}))["result"];

    CHECK(result["isError"] == false);
    REQUIRE(result["content"].size() == 1);
    CHECK(result["content"][0]["type"] == "text");
    CHECK(json::parse(result["content"][0]["text"].get<std::string>())["arguments"]["plate"] == 2);
}

TEST_CASE("A tool call adds images after the text content", "[ControlInterface]")
{
    FakeHost   host;
    const json content = call(host, request("tools/call", json{{"name", "picture"}}))["result"]["content"];

    REQUIRE(content.size() == 2);
    CHECK(content[1]["type"] == "image");
    CHECK(content[1]["mimeType"] == "image/png");
    CHECK(content[1]["data"] == "iVBORw0KGgo=");
}

TEST_CASE("A failing tool is reported as a tool error, not a protocol error", "[ControlInterface]")
{
    FakeHost          host;
    const std::string tool = GENERATE("fail", "crash");
    const json        response = call(host, request("tools/call", json{{"name", tool}}));

    CHECK_FALSE(response.contains("error"));
    CHECK(response["result"]["isError"] == true);
    const std::string text = response["result"]["content"][0]["text"].get<std::string>();
    if (tool == "fail")
        CHECK(text == "Nothing is selected");
    else
        CHECK(text.find("boom") != std::string::npos);
}

TEST_CASE("An unknown tool is rejected without calling the host", "[ControlInterface]")
{
    FakeHost   host;
    const json response = call(host, request("tools/call", json{{"name", "print_now"}}));

    CHECK(response["error"]["code"] == -32602);
    CHECK(host.calls == 0);
}

TEST_CASE("An unknown method is answered with method not found", "[ControlInterface]")
{
    FakeHost host;
    CHECK(call(host, request("sampling/createMessage"))["error"]["code"] == -32601);
}

TEST_CASE("Notifications get no answer", "[ControlInterface]")
{
    FakeHost host;
    json     notification = json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}};

    CHECK_FALSE(handle_jsonrpc(notification, test_info(), host).has_value());
    CHECK(handle_jsonrpc_body(notification.dump(), test_info(), host).empty());
}

TEST_CASE("A body that is not JSON is answered with a parse error", "[ControlInterface]")
{
    FakeHost   host;
    const json response = json::parse(handle_jsonrpc_body("{not json", test_info(), host));

    CHECK(response["error"]["code"] == -32700);
    CHECK(response["id"].is_null());
}

TEST_CASE("A message without jsonrpc 2.0 is an invalid request", "[ControlInterface]")
{
    FakeHost   host;
    const json response = call(host, json{{"id", 7}, {"method", "ping"}});

    CHECK(response["error"]["code"] == -32600);
    CHECK(response["id"] == 7);
}

TEST_CASE("A batch is answered with one response per request and none per notification", "[ControlInterface]")
{
    FakeHost   host;
    const json batch    = json::array({request("ping", json::object(), 1), json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}},
                                       request("tools/list", json::object(), 2)});
    const json response = json::parse(handle_jsonrpc_body(batch.dump(), test_info(), host));

    REQUIRE(response.is_array());
    REQUIRE(response.size() == 2);
    CHECK(response[0]["id"] == 1);
    CHECK(response[1]["id"] == 2);
}

TEST_CASE("Only loopback host headers with our port are allowed", "[ControlInterface]")
{
    CHECK(host_header_allowed("127.0.0.1:13619", 13619));
    CHECK(host_header_allowed("localhost:13619", 13619));
    CHECK(host_header_allowed("LOCALHOST:13619", 13619));
    CHECK(host_header_allowed("[::1]:13619", 13619));
    CHECK_FALSE(host_header_allowed("127.0.0.1:8080", 13619));
    CHECK_FALSE(host_header_allowed("evil.example:13619", 13619));
    CHECK_FALSE(host_header_allowed("127.0.0.1", 13619));
    CHECK_FALSE(host_header_allowed("", 13619));
}

TEST_CASE("The bearer token must match exactly", "[ControlInterface]")
{
    CHECK(authorization_matches("Bearer abc123", "abc123"));
    CHECK_FALSE(authorization_matches("Bearer abc124", "abc123"));
    CHECK_FALSE(authorization_matches("Bearer abc1234", "abc123"));
    CHECK_FALSE(authorization_matches("bearer abc123", "abc123"));
    CHECK_FALSE(authorization_matches("abc123", "abc123"));
    CHECK_FALSE(authorization_matches("Bearer ", ""));
}

TEST_CASE("Wildcard patterns match object names", "[ControlInterface]")
{
    CHECK(glob_match("Bolt*", "bolt_M3_12"));
    CHECK(glob_match("*_M?_*", "bolt_M3_12"));
    CHECK(glob_match("*", ""));
    CHECK(glob_match("a*b*c", "aXXbYYc"));
    CHECK_FALSE(glob_match("a*b*c", "aXXbYY"));
    CHECK_FALSE(glob_match("Bolt*", "bolt_M3", false));
    CHECK_FALSE(glob_match("?", ""));
}

TEST_CASE("JSON values convert to the config deserializer's text form", "[ControlInterface]")
{
    CHECK(json_to_config_string(json("0.2")) == "0.2");
    CHECK(json_to_config_string(json(true)) == "1");
    CHECK(json_to_config_string(json(false)) == "0");
    CHECK(json_to_config_string(json(15)) == "15");
    CHECK(json_to_config_string(json(0.25)) == "0.25");
    CHECK(json_to_config_string(json::array({220, 225})) == "220,225");
    CHECK_THROWS_AS(json_to_config_string(json::object()), ToolError);
}

TEST_CASE("Argument helpers read typed values and report missing or wrong ones", "[ControlInterface]")
{
    const json args = json{{"plate", 2}, {"ratio", 0.5}, {"whole", 3.0}, {"flag", true}, {"name", "Bracket"}, {"move", {1, 2, 3}}};

    CHECK(arg_int(args, "plate") == 2);
    CHECK(arg_int(args, "whole") == 3);
    CHECK(arg_int(args, "missing", 7) == 7);
    CHECK_THAT(arg_double(args, "ratio"), Catch::Matchers::WithinAbs(0.5, 1e-12));
    CHECK(arg_bool(args, "flag"));
    CHECK(arg_string(args, "name") == "Bracket");
    CHECK(arg_doubles(args, "move", 3).size() == 3);
    CHECK(has_arg(args, "plate"));
    CHECK_FALSE(has_arg(json{{"plate", nullptr}}, "plate"));

    CHECK_THROWS_AS(arg_int(args, "ratio"), ToolError);
    CHECK_THROWS_AS(arg_int(args, "missing"), ToolError);
    CHECK_THROWS_AS(arg_bool(args, "name"), ToolError);
    CHECK_THROWS_AS(arg_doubles(args, "move", 2), ToolError);
}

TEST_CASE("Hex colours are normalized to upper case with a hash", "[ControlInterface]")
{
    CHECK(normalize_hex_color("#ff8800") == "#FF8800");
    CHECK(normalize_hex_color("00aaFF") == "#00AAFF");
    CHECK_THROWS_AS(normalize_hex_color("#fff"), ToolError);
    CHECK_THROWS_AS(normalize_hex_color("red"), ToolError);
}
