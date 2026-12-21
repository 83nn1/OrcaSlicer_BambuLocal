#include "ControlTools.hpp"

#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "ControlCommon.hpp"
#include "ControlProtocol.hpp"

namespace Slic3r { namespace Control {

ToolSpec make_tool(const std::string&              name,
                   const std::string&              description,
                   json                            properties,
                   const std::vector<std::string>& required,
                   bool                            read_only,
                   bool                            destructive)
{
    ToolSpec spec;
    spec.name         = name;
    spec.description  = description;
    spec.input_schema = json{{"type", "object"}, {"properties", properties.is_null() ? json::object() : std::move(properties)}};
    if (!required.empty())
        spec.input_schema["required"] = required;
    spec.read_only   = read_only;
    spec.destructive = destructive;
    return spec;
}

json object_selector_schema(const std::string& description)
{
    const json ints = json{{"type", "array"}, {"items", {{"type", "integer"}}}};
    return json{{"type", "object"},
                {"description", description + ". Every given field must match: ids (stable), indices (0-based, change when objects "
                                              "are deleted), names (exact), name_pattern (wildcards * and ?), name_regex, plate "
                                              "(1-based), filament (1-based), all: true."},
                {"properties",
                 {{"ids", ints},
                  {"indices", ints},
                  {"names", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                  {"name_pattern", {{"type", "string"}}},
                  {"name_regex", {{"type", "string"}}},
                  {"plate", {{"type", "integer"}, {"minimum", 1}}},
                  {"filament", {{"type", "integer"}, {"minimum", 1}}},
                  {"all", {{"type", "boolean"}}}}}};
}

json part_selector_schema(const std::string& description)
{
    const json ints = json{{"type", "array"}, {"items", {{"type", "integer"}}}};
    return json{{"type", "object"},
                {"description", description + ". objects: object selector; then optionally part_ids, part_indices (0-based within "
                                              "the object), part_names, part_pattern, part_types (part, modifier, negative, "
                                              "support_enforcer, support_blocker)."},
                {"properties",
                 {{"objects", object_selector_schema("Objects whose parts are meant")},
                  {"part_ids", ints},
                  {"part_indices", ints},
                  {"part_names", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                  {"part_pattern", {{"type", "string"}}},
                  {"part_types", {{"type", "array"}, {"items", {{"type", "string"}}}}}}},
                {"required", {"objects"}}};
}

void wait_for_plater_jobs(ToolContext& ctx, int timeout_s)
{
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        ctx.sleep_ms(200);
        if (ctx.stopping())
            throw ToolError("OrcaSlicer is closing");
        bool idle = false;
        ctx.gui([&idle]() { idle = plater().get_ui_job_worker().is_idle(); }, 10000);
        if (idle)
            return;
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(timeout_s))
            throw ToolError("The job is still running after " + std::to_string(timeout_s) + " s");
    }
}

void register_all_tools(ToolRegistry& registry)
{
    register_project_tools(registry);
    register_object_tools(registry);
    register_settings_tools(registry);
    register_mesh_tools(registry);
    register_slice_tools(registry);
    register_preview_tools(registry);
}

const char* control_instructions()
{
    return "You are controlling OrcaSlicer (BambuLocal) on the user's computer. Every change shows up live in the open window and "
           "is one undo step, so the user can undo it with Ctrl+Z or the undo tool.\n"
           "Conventions: filament slots and plates are numbered from 1. Object ids are stable for the session, object indices "
           "change when objects are deleted. Lengths are mm in world coordinates (plate 1 starts at x=0, y=0; list_plates gives "
           "every plate's origin), angles are degrees, times seconds, weights grams.\n"
           "Work in large batches: one assign_filaments or set_settings call can change thousands of objects with selectors "
           "(name_pattern, name_regex, plate, filament). list_objects pages with offset/limit.\n"
           "Settings: find exact keys with describe_settings. Process, filament and printer edits stay unsaved preset edits "
           "until save_preset; object and part overrides belong to the project. Prefer local overrides (objects, parts, "
           "modifiers from add_part, height ranges) when only some objects need different settings.\n"
           "Check results: slice returns time, weight and warnings; screenshot shows the 3D view or the preview. To inspect "
           "single layers or line types (e.g. support interfaces), use set_preview_layers and set_preview_options, then "
           "screenshot(view=preview, hide_overlays=true); these change only the view, never the project.\n"
           "Never start a print. open_print_dialog only opens the dialog, and only when the user asked; the user starts the "
           "print. Ask before discarding unsaved work (open_project, new_project) or deleting objects the user did not name.";
}

}} // namespace Slic3r::Control
