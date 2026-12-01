#include "ControlServer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <ios>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include <boost/asio/dispatch.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/core/bind_handler.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/parser.hpp>
#include <boost/beast/http/status.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/verb.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/file_status.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>

#include <wx/stdpaths.h>
#include <wx/utils.h>

#ifdef _WIN32
#include <windows.h>
#include <shlwapi.h>
#pragma comment(lib, "shlwapi.lib")
#endif

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Zipper.hpp"
#include "libslic3r_version.h"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"

#include "ControlProtocol.hpp"
#include "ControlTools.hpp"

namespace Slic3r { namespace Control {

namespace beast = boost::beast;
namespace http  = beast::http;
namespace asio  = boost::asio;
using tcp       = asio::ip::tcp;
namespace fs    = boost::filesystem;

namespace {

using Request  = http::request<http::string_body>;
using Response = http::response<http::string_body>;

std::string random_token()
{
    std::random_device                      rd;
    std::uniform_int_distribution<unsigned> dist(0, 255);
    static const char*                      hex = "0123456789abcdef";
    std::string                             token;
    for (int i = 0; i < 32; ++i) {
        const unsigned byte = dist(rd);
        token += hex[byte >> 4];
        token += hex[byte & 15];
    }
    return token;
}

// The folder the Claude Desktop extension reads. It is the default data folder even when OrcaSlicer
// runs with another one (a portable data_dir, --datadir), so the extension always finds it.
fs::path control_dir()
{
#ifdef __linux__
    fs::path dir(default_data_dir());
#else
    fs::path dir(GUI::into_u8(wxStandardPaths::Get().GetUserDataDir()));
#endif
    boost::system::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}
fs::path state_file() { return control_dir() / "claude_control.json"; }
fs::path tools_file() { return control_dir() / "claude_control_tools.json"; }

void write_private_file(const fs::path& path, const std::string& content)
{
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp.string(), std::ios::binary | std::ios::trunc);
        out << content;
        if (!out)
            throw std::runtime_error("Cannot write " + tmp.string());
    }
    boost::system::error_code ec;
    // The token in this file is the whole access control: keep it readable by this user only.
    fs::permissions(tmp, fs::owner_read | fs::owner_write, ec);
    fs::rename(tmp, path);
}

Response make_response(const Request& req, http::status status, const std::string& body, const char* content_type = "application/json")
{
    Response res{status, req.version()};
    res.set(http::field::server, "OrcaSlicer-BambuLocal");
    res.set(http::field::cache_control, "no-store");
    if (!body.empty())
        res.set(http::field::content_type, content_type);
    res.keep_alive(req.keep_alive());
    res.body() = body;
    res.prepare_payload();
    return res;
}

class Server;

// ToolContext backed by the wx event loop.
class GuiContext : public ToolContext
{
public:
    explicit GuiContext(std::atomic<bool>& stopping) : m_stopping(stopping) {}

    void gui(const std::function<void()>& fn, int timeout_ms) override;
    bool stopping() const override { return m_stopping.load(); }
    void sleep_ms(int ms) override
    {
        for (int waited = 0; waited < ms && !stopping(); waited += 20)
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(20, ms - waited)));
    }

private:
    std::atomic<bool>& m_stopping;
};

struct GuiTask
{
    std::mutex              mutex;
    std::condition_variable cv;
    std::function<void()>   fn;
    bool                    started   = false;
    bool                    done      = false;
    bool                    abandoned = false;
    std::exception_ptr      error;
};

void GuiContext::gui(const std::function<void()>& fn, int timeout_ms)
{
    if (stopping())
        throw ToolError("OrcaSlicer is closing");

    auto task = std::make_shared<GuiTask>();
    task->fn  = fn;
    GUI::wxGetApp().CallAfter([task]() {
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            if (task->abandoned)
                return;
            task->started = true;
        }
        // The main frame may be closing after the call was queued: the plater is going away.
        if (GUI::wxGetApp().is_closing()) {
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                task->error = std::make_exception_ptr(ToolError("OrcaSlicer is closing"));
                task->done  = true;
            }
            task->cv.notify_all();
            return;
        }
        try {
            task->fn();
        } catch (...) {
            task->error = std::current_exception();
        }
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            task->done = true;
        }
        task->cv.notify_all();
    });

    std::unique_lock<std::mutex> lock(task->mutex);
    const auto                   deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!task->done) {
        task->cv.wait_for(lock, std::chrono::milliseconds(50));
        if (task->done)
            break;
        if (stopping() && !task->started) {
            task->abandoned = true;
            throw ToolError("OrcaSlicer is closing");
        }
        // Once started the task may wait for the user (a dialog it opened); fn refers to the
        // caller's stack, so it must be waited for. Only a task that never started can be dropped.
        if (!task->started && std::chrono::steady_clock::now() > deadline) {
            task->abandoned = true;
            throw ToolError("OrcaSlicer did not respond in time (a dialog may be open); the command was not run");
        }
    }
    if (task->error)
        std::rethrow_exception(task->error);
}

class Session;

class Server
{
public:
    Server() : m_ctx(m_stopping), m_registry(m_ctx)
    {
        register_all_tools(m_registry);
        m_info.name         = "orcaslicer-bambulocal";
        m_info.version      = std::string(SoftFever_VERSION) + "+bambulocal." + BambuLocal_VERSION;
        m_info.instructions = control_instructions();
    }

    ~Server() { stop(); }

    void start(unsigned short port)
    {
        m_token = random_token();
        m_port  = port;

        tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), port);
        m_acceptor = std::make_unique<tcp::acceptor>(m_io);
        m_acceptor->open(endpoint.protocol());
        // Not SO_REUSEADDR: on Windows it would let two processes bind the same port.
        m_acceptor->bind(endpoint);
        m_acceptor->listen(asio::socket_base::max_listen_connections);

        json state = json{{"port", port},
                          {"token", m_token},
                          {"pid", (long long) wxGetProcessId()},
                          {"version", m_info.version},
                          {"url", "http://127.0.0.1:" + std::to_string(port) + "/mcp"}};
        write_private_file(state_file(), state.dump(2));
        try {
            json tools = json::array();
            for (const ToolSpec& spec : m_registry.tools())
                tools.push_back(json{{"name", spec.name}, {"description", spec.description}, {"inputSchema", spec.input_schema}});
            write_private_file(tools_file(), json{{"version", m_info.version}, {"instructions", m_info.instructions}, {"tools", tools}}.dump());
        } catch (const std::exception& err) {
            BOOST_LOG_TRIVIAL(warning) << "Claude control: cannot write the tool list: " << err.what();
        }

        do_accept();
        m_io_thread = std::thread([this]() { m_io.run(); });
        m_worker    = std::thread([this]() { worker_loop(); });
        BOOST_LOG_TRIVIAL(info) << "Claude control: listening on 127.0.0.1:" << port;
    }

    void stop()
    {
        if (m_stopping.exchange(true))
            return;
        asio::post(m_io, [this]() {
            boost::system::error_code ec;
            if (m_acceptor)
                m_acceptor->close(ec);
        });
        m_io.stop();
        if (m_io_thread.joinable())
            m_io_thread.join();
        m_jobs_cv.notify_all();
        if (m_worker.joinable())
            m_worker.join();
        boost::system::error_code ec;
        fs::remove(state_file(), ec);
        BOOST_LOG_TRIVIAL(info) << "Claude control: stopped";
    }

    unsigned short port() const { return m_port; }

    // Called on the io thread for every complete request.
    void handle(Request&& req, std::function<void(Response&&)> respond);

private:
    void do_accept();

    void worker_loop()
    {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(m_jobs_mutex);
                m_jobs_cv.wait(lock, [this]() { return m_stopping.load() || !m_jobs.empty(); });
                if (m_stopping.load())
                    return;
                job = std::move(m_jobs.front());
                m_jobs.pop_front();
            }
            job();
        }
    }

    void enqueue(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> lock(m_jobs_mutex);
            m_jobs.push_back(std::move(job));
        }
        m_jobs_cv.notify_one();
    }

    asio::io_context               m_io{1};
    std::unique_ptr<tcp::acceptor> m_acceptor;
    std::thread                    m_io_thread;
    std::thread                    m_worker;
    std::atomic<bool>              m_stopping{false};

    std::mutex                        m_jobs_mutex;
    std::condition_variable           m_jobs_cv;
    std::deque<std::function<void()>> m_jobs;

    GuiContext     m_ctx;
    ToolRegistry   m_registry;
    ServerInfo     m_info;
    std::string    m_token;
    unsigned short m_port = 0;
};

class Session : public std::enable_shared_from_this<Session>
{
public:
    Session(tcp::socket&& socket, Server& server) : m_stream(std::move(socket)), m_server(server) {}

    void run() { asio::dispatch(m_stream.get_executor(), beast::bind_front_handler(&Session::do_read, shared_from_this())); }

private:
    void do_read()
    {
        m_parser.emplace();
        m_parser->body_limit(32 * 1024 * 1024);
        m_stream.expires_after(std::chrono::seconds(60));
        http::async_read(m_stream, m_buffer, *m_parser, beast::bind_front_handler(&Session::on_read, shared_from_this()));
    }

    void on_read(beast::error_code ec, std::size_t)
    {
        if (ec) {
            do_close();
            return;
        }
        // A tool may run for minutes (slicing); the client decides how long it waits.
        m_stream.expires_never();
        auto self = shared_from_this();
        m_server.handle(m_parser->release(), [self](Response&& res) {
            auto shared_res = std::make_shared<Response>(std::move(res));
            asio::post(self->m_stream.get_executor(), [self, shared_res]() { self->send(shared_res); });
        });
    }

    void send(const std::shared_ptr<Response>& res)
    {
        m_stream.expires_after(std::chrono::seconds(60));
        auto self = shared_from_this();
        http::async_write(m_stream, *res, [self, res](beast::error_code ec, std::size_t) {
            if (ec || res->need_eof()) {
                self->do_close();
                return;
            }
            self->do_read();
        });
    }

    void do_close()
    {
        beast::error_code ec;
        m_stream.socket().shutdown(tcp::socket::shutdown_send, ec);
    }

    beast::tcp_stream                           m_stream;
    beast::flat_buffer                          m_buffer;
    std::optional<http::request_parser<http::string_body>> m_parser;
    Server&                                     m_server;
};

void Server::do_accept()
{
    m_acceptor->async_accept(m_io, [this](beast::error_code ec, tcp::socket socket) {
        if (m_stopping.load())
            return;
        if (!ec)
            std::make_shared<Session>(std::move(socket), *this)->run();
        do_accept();
    });
}

void Server::handle(Request&& req, std::function<void(Response&&)> respond)
{
    const std::string target = std::string(req.target());
    const std::string host   = std::string(req[http::field::host]);

    if (!host_header_allowed(host, m_port)) {
        respond(make_response(req, http::status::forbidden, R"({"error":"forbidden host"})"));
        return;
    }
    // Browsers send Origin on cross-site requests; local tools do not. Refusing it keeps web pages out.
    if (req.find(http::field::origin) != req.end()) {
        respond(make_response(req, http::status::forbidden, R"({"error":"browser requests are not accepted"})"));
        return;
    }
    if (target == "/health" && req.method() == http::verb::get) {
        respond(make_response(req, http::status::ok, json{{"app", SLIC3R_APP_NAME}, {"version", m_info.version}}.dump()));
        return;
    }
    if (target != "/mcp") {
        respond(make_response(req, http::status::not_found, R"({"error":"not found"})"));
        return;
    }
    if (!authorization_matches(std::string(req[http::field::authorization]), m_token)) {
        respond(make_response(req, http::status::unauthorized, R"({"error":"missing or wrong token"})"));
        return;
    }
    if (req.method() != http::verb::post) {
        // No server-initiated stream: this server only answers requests.
        Response res = make_response(req, http::status::method_not_allowed, "");
        res.set(http::field::allow, "POST");
        respond(std::move(res));
        return;
    }

    auto shared_req = std::make_shared<Request>(std::move(req));
    enqueue([this, shared_req, respond]() {
        std::string body;
        try {
            body = handle_jsonrpc_body(shared_req->body(), m_info, m_registry);
        } catch (const std::exception& err) {
            body = json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", json{{"code", -32603}, {"message", err.what()}}}}.dump();
        }
        respond(body.empty() ? make_response(*shared_req, http::status::accepted, "") :
                               make_response(*shared_req, http::status::ok, body));
    });
}

std::unique_ptr<Server> g_server;
unsigned short          g_server_port = 0;

} // namespace

void ToolRegistry::add(ToolSpec spec, RunOn run_on, ToolFunction fn)
{
    m_entries[spec.name] = Entry{run_on, std::move(fn)};
    m_specs.push_back(std::move(spec));
}

ToolResult ToolRegistry::call(const std::string& name, const json& arguments)
{
    auto it = m_entries.find(name);
    if (it == m_entries.end())
        throw ToolError("Unknown tool: " + name);
    const Entry& entry = it->second;
    if (entry.run_on == RunOn::Worker)
        return entry.fn(arguments, m_ctx);
    ToolResult result;
    m_ctx.gui([&]() { result = entry.fn(arguments, m_ctx); });
    return result;
}

bool server_running() { return g_server != nullptr; }

void shutdown_server()
{
    if (g_server) {
        g_server->stop();
        g_server.reset();
    }
}

void apply_server_settings()
{
    AppConfig* config = GUI::wxGetApp().app_config;
    if (config == nullptr)
        return;
    const bool enabled = config->get_bool(CONFIG_ENABLED);
    int        port    = DEFAULT_PORT;
    try {
        if (const std::string s = config->get(CONFIG_PORT); !s.empty())
            port = std::stoi(s);
    } catch (...) {
    }
    if (port <= 0 || port > 65535)
        port = DEFAULT_PORT;

    if (!enabled) {
        shutdown_server();
        return;
    }
    if (g_server && g_server_port == port)
        return;
    shutdown_server();
    try {
        auto server = std::make_unique<Server>();
        server->start((unsigned short) port);
        g_server      = std::move(server);
        g_server_port = (unsigned short) port;
    } catch (const std::exception& err) {
        BOOST_LOG_TRIVIAL(error) << "Claude control: cannot start on port " << port << ": " << err.what();
        GUI::show_error(nullptr, GUI::format_wxstr(_L("The control interface for Claude could not be started on port %1%:\n%2%"), port,
                                                   GUI::from_u8(err.what())));
    }
}

namespace {

// Whether an app is registered to open .mcpb files. Claude Desktop registers one on macOS; on
// Windows the Microsoft Store build does not, and there is no Claude Desktop for Linux.
bool mcpb_handler_registered()
{
#if defined(_WIN32)
    DWORD size = 0;
    return AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_COMMAND, L".mcpb", L"open", nullptr, &size) == S_FALSE ||
           AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_APPID, L".mcpb", nullptr, nullptr, &size) == S_FALSE;
#elif defined(__APPLE__)
    return true;
#else
    return false;
#endif
}

} // namespace

ExtensionPackage install_claude_desktop_extension()
{
    const fs::path source = fs::path(resources_dir()) / "claude_desktop";
    const fs::path target = fs::temp_directory_path() / "OrcaSlicer-BambuLocal.mcpb";
    {
        Zipper zipper(target.string());
        for (const char* name : {"manifest.json", "server/index.js", "icon.png"}) {
            const fs::path file = source / name;
            if (!fs::exists(file)) {
                if (std::string(name) == "icon.png")
                    continue;
                throw std::runtime_error("Missing " + file.string());
            }
            std::ifstream      in(file.string(), std::ios::binary);
            std::ostringstream data;
            data << in.rdbuf();
            std::string bytes = data.str();
            if (std::string(name) == "manifest.json") {
                // The extension carries the version of the OrcaSlicer build it came with.
                json manifest       = json::parse(bytes);
                manifest["version"] = BambuLocal_VERSION;
                bytes               = manifest.dump(2);
            }
            zipper.add_entry(name, bytes.data(), bytes.size());
        }
        zipper.finalize();
    }
    ExtensionPackage package;
    package.path = target.string();
    // Opening the file without a registered app would only bring up the system's app picker.
    if (mcpb_handler_registered())
        package.opened = wxLaunchDefaultApplication(GUI::from_path(target));
    return package;
}

}} // namespace Slic3r::Control
