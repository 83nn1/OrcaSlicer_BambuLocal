#pragma once

// Tool table of the local control interface (see docs/HLSD/control-interface.md).
//
// Every tool is a JSON-in/JSON-out function. Most of them run entirely on the GUI thread, through
// the same Plater/ObjectList/Tab paths a click in the window takes, so every change shows up live
// and lands on the undo stack. Tools that wait for something (slicing, arrange) run on the
// server's worker thread and touch the GUI in short steps through ToolContext::gui().

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "ControlProtocol.hpp"

namespace Slic3r { namespace Control {

// Services a tool may use while it runs.
class ToolContext
{
public:
    virtual ~ToolContext() = default;
    // Runs fn on the GUI thread and waits for it. Throws ToolError when OrcaSlicer is closing, when
    // a previous command still holds the GUI thread, or when fn does not finish in time.
    virtual void gui(const std::function<void()>& fn, int timeout_ms = 120000) = 0;
    // True once OrcaSlicer is shutting down; long waits must give up then.
    virtual bool stopping() const = 0;
    // Sleeps for up to ms milliseconds, returning early when stopping.
    virtual void sleep_ms(int ms) = 0;
};

enum class RunOn {
    Gui,    // the whole tool runs on the GUI thread
    Worker, // the tool runs on the server's worker thread and calls ToolContext::gui() itself
};

using ToolFunction = std::function<ToolResult(const json& args, ToolContext& ctx)>;

class ToolRegistry : public ToolHost
{
public:
    explicit ToolRegistry(ToolContext& ctx) : m_ctx(ctx) {}

    void add(ToolSpec spec, RunOn run_on, ToolFunction fn);

    const std::vector<ToolSpec>& tools() const override { return m_specs; }
    ToolResult                   call(const std::string& name, const json& arguments) override;

private:
    struct Entry
    {
        RunOn        run_on;
        ToolFunction fn;
    };
    ToolContext&                 m_ctx;
    std::vector<ToolSpec>        m_specs;
    std::map<std::string, Entry> m_entries;
};

// A tool spec with an object input schema built from its properties.
ToolSpec make_tool(const std::string&              name,
                   const std::string&              description,
                   json                            properties,
                   const std::vector<std::string>& required    = {},
                   bool                            read_only   = false,
                   bool                            destructive = false);
// Schema of an object selector (see select_objects) and of a part selector (see select_parts).
json object_selector_schema(const std::string& description);
json part_selector_schema(const std::string& description);

// Waits on the worker thread until the plater's job (arrange, orient, ...) has finished. Throws
// ToolError when it runs longer than timeout_s or OrcaSlicer closes.
void wait_for_plater_jobs(ToolContext& ctx, int timeout_s = 600);

// The preview's shown layer range and view type, added to results that show the preview. An empty
// object when the preview holds no toolpaths. GUI thread only.
json preview_summary();

// Registration, one function per tool group.
void register_project_tools(ToolRegistry& registry);
void register_object_tools(ToolRegistry& registry);
void register_settings_tools(ToolRegistry& registry);
void register_mesh_tools(ToolRegistry& registry);
void register_slice_tools(ToolRegistry& registry);
void register_preview_tools(ToolRegistry& registry);

// Builds the full tool table.
void register_all_tools(ToolRegistry& registry);

// Text sent with the MCP initialize answer: the conventions every tool follows.
const char* control_instructions();

}} // namespace Slic3r::Control
