// Control tools for the sliced preview: which layers, moves and line types it shows, and how it
// colours them. They change only the view, through the same sliders and legend checkboxes the
// user clicks, so nothing lands in the project or on the undo stack.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <wx/string.h>

#include <libvgcode/include/Types.hpp>

#include "libslic3r/ExtrusionEntity.hpp"

#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/IMSlider.hpp"
#include "slic3r/GUI/LibVGCode/LibVGCodeWrapper.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "ControlCommon.hpp"
#include "ControlProtocol.hpp"
#include "ControlTools.hpp"

namespace Slic3r { namespace Control {

namespace {

using libvgcode::EGCodeExtrusionRole;
using libvgcode::EOptionType;

struct RoleToken
{
    EGCodeExtrusionRole role;
    const char*         token;
};

// Every line type of the legend's "Line Type" view, in its order.
const std::vector<RoleToken>& role_tokens()
{
    static const std::vector<RoleToken> tokens = {
        {EGCodeExtrusionRole::Perimeter, "inner_wall"},
        {EGCodeExtrusionRole::ExternalPerimeter, "outer_wall"},
        {EGCodeExtrusionRole::OverhangPerimeter, "overhang_wall"},
        {EGCodeExtrusionRole::InternalInfill, "sparse_infill"},
        {EGCodeExtrusionRole::SolidInfill, "internal_solid_infill"},
        {EGCodeExtrusionRole::TopSolidInfill, "top_surface"},
        {EGCodeExtrusionRole::BottomSurface, "bottom_surface"},
        {EGCodeExtrusionRole::Ironing, "ironing"},
        {EGCodeExtrusionRole::BridgeInfill, "bridge"},
        {EGCodeExtrusionRole::InternalBridgeInfill, "internal_bridge"},
        {EGCodeExtrusionRole::GapFill, "gap_infill"},
        {EGCodeExtrusionRole::Skirt, "skirt"},
        {EGCodeExtrusionRole::Brim, "brim"},
        {EGCodeExtrusionRole::SupportMaterial, "support"},
        {EGCodeExtrusionRole::SupportMaterialInterface, "support_interface"},
        {EGCodeExtrusionRole::SupportTransition, "support_transition"},
        {EGCodeExtrusionRole::WipeTower, "prime_tower"},
        {EGCodeExtrusionRole::Custom, "custom"},
        {EGCodeExtrusionRole::Mixed, "mixed"},
    };
    return tokens;
}

const char* role_token(EGCodeExtrusionRole role)
{
    for (const RoleToken& t : role_tokens())
        if (t.role == role)
            return t.token;
    return nullptr;
}

std::string valid_role_tokens()
{
    std::string list = "all";
    for (const RoleToken& t : role_tokens())
        list += std::string(", ") + t.token;
    return list;
}

// The show_* switches and the legend option each one sets.
struct OptionSwitch
{
    const char* arg;
    const char* state_key;
    EOptionType type;
};

const std::vector<OptionSwitch>& option_switches()
{
    static const std::vector<OptionSwitch> switches = {
        {"show_travel", "travel", EOptionType::Travels},
        {"show_retractions", "retractions", EOptionType::Retractions},
        {"show_unretractions", "unretractions", EOptionType::Unretractions},
        {"show_wipes", "wipes", EOptionType::Wipes},
        {"show_seams", "seams", EOptionType::Seams},
    };
    return switches;
}

GUI::GLCanvas3D& preview_canvas()
{
    GUI::GLCanvas3D* canvas = plater().get_preview_canvas3D();
    if (canvas == nullptr)
        throw ToolError("The preview is not available");
    return *canvas;
}

// The preview's viewer, holding the toolpaths of a sliced plate.
GUI::GCodeViewer& loaded_viewer()
{
    GUI::GCodeViewer& viewer = preview_canvas().get_gcode_viewer();
    if (!viewer.has_data())
        throw ToolError("The preview shows no toolpaths. Slice the plate, or show its preview with set_preview_layers or "
                        "screenshot(view=preview).");
    return viewer;
}

std::string view_type_name(libvgcode::EViewType type)
{
    if (type == libvgcode::EViewType::Tool)
        return "tool";
    return GUI::GCodeViewer::view_type_to_config_name(type);
}

// View types the preview's combo box offers, by their API name.
std::vector<std::string> view_type_names(const GUI::GCodeViewer& viewer)
{
    std::vector<std::string> names;
    for (libvgcode::EViewType type : viewer.get_view_type_items()) {
        const std::string name = GUI::GCodeViewer::view_type_to_config_name(type);
        if (!name.empty())
            names.push_back(name);
    }
    return names;
}

std::string join(const std::vector<std::string>& items)
{
    std::string out;
    for (const std::string& item : items)
        out += (out.empty() ? "" : ", ") + item;
    return out;
}

json moves_state(GUI::GCodeViewer& viewer)
{
    GUI::IMSlider* moves = viewer.get_moves_slider();
    json           out   = json{{"position", moves->GetHigherValue() + 1}, {"count", moves->GetMaxValue() + 1}};
    // The slider's values are vertex ids + 1; the vertex names the G-code line it comes from.
    const double vertex = moves->GetHigherValueD() - 1.;
    if (vertex >= 0. && size_t(vertex) < viewer.get_vertices_count())
        out["gcode_line"] = viewer.get_gcode_vertex_at(size_t(vertex)).gcode_id;
    return out;
}

json layers_state(GUI::GCodeViewer& viewer)
{
    GUI::IMSlider* layers = viewer.get_layers_slider();
    return json{{"layer_count", layers->GetMaxValue() + 1},
                {"layer_low", layers->GetLowerValue() + 1},
                {"layer_high", layers->GetHigherValue() + 1},
                {"z_low", layers->GetLowerValueD()},
                {"z_high", layers->GetHigherValueD()},
                {"one_layer_mode", layers->is_one_layer()}};
}

void redraw_preview()
{
    GUI::GLCanvas3D& canvas = preview_canvas();
    canvas.set_as_dirty();
    canvas.request_extra_frame();
}

ToolResult get_preview_state(const json&, ToolContext&)
{
    GUI::Plater&      p      = plater();
    GUI::GCodeViewer& viewer = preview_canvas().get_gcode_viewer();
    GUI::PartPlate*   plate  = p.get_partplate_list().get_curr_plate();

    json out = json{{"view", p.is_preview_shown() ? "preview" : "3d"},
                    {"plate", p.get_partplate_list().get_curr_plate_index() + 1},
                    {"plate_sliced", plate != nullptr && plate->is_slice_result_valid() && plate->get_slice_result() != nullptr},
                    {"legend_visible", viewer.is_legend_visible()},
                    {"preview_loaded", viewer.has_data()}};
    if (!viewer.has_data()) {
        out["note"] = "The preview shows no toolpaths; slice the plate first.";
        ToolResult r;
        r.data = out;
        return r;
    }

    out["view_type"]  = view_type_name(viewer.get_view_type());
    out["view_types"] = view_type_names(viewer);
    out.update(layers_state(viewer));
    out["moves"] = moves_state(viewer);

    json features = json::array();
    json visible  = json::array();
    for (EGCodeExtrusionRole role : viewer.get_extrusion_roles()) {
        const char* token = role_token(role);
        if (token == nullptr)
            continue;
        const bool shown = viewer.is_extrusion_role_visible(role);
        features.push_back(json{{"token", token}, {"name", ExtrusionEntity::role_to_string(libvgcode::convert(role))}, {"visible", shown}});
        if (shown)
            visible.push_back(token);
    }
    out["features"]         = features;
    out["visible_features"] = visible;

    json options = json::object();
    for (const OptionSwitch& s : option_switches())
        options[s.state_key] = viewer.is_option_visible(s.type);
    out["options"] = options;

    json used = json::array(), shown = json::array();
    for (uint8_t id : viewer.get_used_extruders_ids()) {
        used.push_back(int(id) + 1);
        if (viewer.is_extruder_visible(id))
            shown.push_back(int(id) + 1);
    }
    out["filaments_used"]    = used;
    out["filaments_visible"] = shown;

    ToolResult r;
    r.data = out;
    return r;
}

// Layer index (0-based) of a 1-based layer argument or a height argument, clamped to the layers.
int layer_index_arg(const json& args, const char* layer_key, const char* z_key, const std::vector<double>& zs, int fallback)
{
    if (has_arg(args, layer_key) && has_arg(args, z_key))
        throw ToolError(std::string("Give either '") + layer_key + "' or '" + z_key + "', not both");
    const int last = int(zs.size()) - 1;
    if (has_arg(args, layer_key))
        return std::clamp(arg_int(args, layer_key) - 1, 0, last);
    if (has_arg(args, z_key)) {
        const double z    = arg_double(args, z_key);
        auto         best = std::min_element(zs.begin(), zs.end(), [z](double a, double b) { return std::abs(a - z) < std::abs(b - z); });
        return int(std::distance(zs.begin(), best));
    }
    return fallback;
}

ToolResult set_preview_layers(const json& args, ToolContext& ctx)
{
    bool switched = false;
    ctx.gui([&]() {
        GUI::Plater&        p      = plater();
        GUI::PartPlateList& plates = p.get_partplate_list();
        int                 index  = plates.get_curr_plate_index();
        if (has_arg(args, "plate")) {
            index = arg_int(args, "plate") - 1;
            if (index < 0 || index >= plates.get_plate_count())
                throw ToolError("Plate " + std::to_string(index + 1) + " does not exist; the project has " +
                                std::to_string(plates.get_plate_count()) + " plates (numbered from 1)");
        }
        GUI::PartPlate* plate = plates.get_plate(index);
        if (!plate->is_slice_result_valid() || plate->get_slice_result() == nullptr)
            throw ToolError("Plate " + std::to_string(index + 1) + " is not sliced, or its result is outdated; run slice first");
        if (index != plates.get_curr_plate_index()) {
            p.select_plate(index);
            switched = true;
        }
        if (!p.is_preview_shown()) {
            GUI::wxGetApp().mainframe->select_tab(wxString(TAB_ID_PREVIEW));
            switched = true;
        }
    });

    // Switching plate or tab loads the plate's toolpaths into the preview; give it the time the
    // screenshot gives a tab switch before checking.
    if (switched)
        ctx.sleep_ms(400);
    for (int waited = 0; switched; waited += 200) {
        bool ready = false;
        ctx.gui([&]() { ready = plater().is_preview_loaded() && preview_canvas().get_gcode_viewer().has_data(); }, 10000);
        if (ready)
            break;
        if (waited > 10000)
            throw ToolError("The preview did not load the plate's toolpaths in time");
        ctx.sleep_ms(200);
    }

    ToolResult r;
    ctx.gui([&]() {
        GUI::GLCanvas3D&          canvas = preview_canvas();
        GUI::GCodeViewer&         viewer = loaded_viewer();
        GUI::IMSlider*            layers = viewer.get_layers_slider();
        const std::vector<double> zs     = canvas.get_gcode_layers_zs();
        if (zs.empty() || int(zs.size()) != layers->GetMaxValue() + 1)
            throw ToolError("The preview's layers are not ready yet; try again");

        int low  = layer_index_arg(args, "low_layer", "low_z", zs, 0);
        int high = layer_index_arg(args, "high_layer", "high_z", zs, int(zs.size()) - 1);
        if (low > high)
            throw ToolError("The low end (layer " + std::to_string(low + 1) + ") lies above the high end (layer " +
                            std::to_string(high + 1) + ")");
        layers->SetSelectionSpan(low, high);
        canvas.apply_gcode_sliders();

        // The moves slider keeps its start position when the layers change while it sits at the
        // start, so put it at the end unless a move is asked for.
        GUI::IMSlider* moves = viewer.get_moves_slider();
        const json     value = has_arg(args, "moves") ? args["moves"] : json("end");
        if (value.is_string() && value.get<std::string>() == "end")
            moves->SetHigherValue(moves->GetMaxValue());
        else if (value.is_number())
            moves->SetHigherValue(std::clamp(arg_int(args, "moves") - 1, moves->GetMinValue(), moves->GetMaxValue()));
        else
            throw ToolError("'moves' must be \"end\" or a move number (1-based)");
        canvas.apply_gcode_sliders();
        redraw_preview();

        r.data          = layers_state(viewer);
        r.data["plate"] = plater().get_partplate_list().get_curr_plate_index() + 1;
        r.data["moves"] = moves_state(viewer);
    });
    return r;
}

ToolResult set_preview_options(const json& args, ToolContext& ctx)
{
    GUI::GCodeViewer& viewer = loaded_viewer();

    // Check every argument before changing anything.
    libvgcode::EViewType view_type = viewer.get_view_type();
    const bool           set_view  = has_arg(args, "view_type");
    if (set_view) {
        std::string name = arg_string(args, "view_type");
        if (name == "filament")
            name = "color_print";
        const std::vector<std::string> names = view_type_names(viewer);
        if (std::find(names.begin(), names.end(), name) == names.end() || !GUI::GCodeViewer::view_type_from_config_name(name, view_type))
            throw ToolError("Unknown view_type \"" + name + "\"; valid: " + join(names) + " (filament = color_print)");
    }

    std::vector<EGCodeExtrusionRole> roles;
    const bool                       set_roles = has_arg(args, "visible_features");
    if (set_roles) {
        if (!args["visible_features"].is_array())
            throw ToolError("'visible_features' must be an array of line types; valid: " + valid_role_tokens());
        for (const json& item : args["visible_features"]) {
            const std::string token = item.is_string() ? item.get<std::string>() : item.dump();
            if (token == "all") {
                for (const RoleToken& t : role_tokens())
                    roles.push_back(t.role);
                continue;
            }
            auto it = std::find_if(role_tokens().begin(), role_tokens().end(), [&token](const RoleToken& t) { return token == t.token; });
            if (it == role_tokens().end())
                throw ToolError("Unknown line type \"" + token + "\"; valid: " + valid_role_tokens());
            roles.push_back(it->role);
        }
    }

    std::vector<int> filaments;
    const bool       set_filaments = has_arg(args, "filament_visibility");
    if (set_filaments) {
        if (!args["filament_visibility"].is_array())
            throw ToolError("'filament_visibility' must be an array of filament slots (1-based); [] shows every filament");
        for (const json& item : args["filament_visibility"]) {
            if (!item.is_number_integer() || item.get<int>() < 1 || item.get<int>() > std::min(filament_count(), 256))
                throw ToolError("'filament_visibility' holds " + item.dump() + "; valid slots are 1 to " + std::to_string(filament_count()));
            filaments.push_back(item.get<int>());
        }
    }

    std::vector<std::pair<EOptionType, bool>> options;
    for (const OptionSwitch& s : option_switches())
        if (has_arg(args, s.arg))
            options.emplace_back(s.type, arg_bool(args, s.arg));
    const bool set_legend = has_arg(args, "show_legend");
    const bool legend     = arg_bool(args, "show_legend", true);

    // Apply, as the legend's combo box and checkboxes do.
    if (set_view && view_type != viewer.get_view_type()) {
        viewer.select_view_type(view_type);
        viewer.update_moves_slider();
    }
    if (set_roles)
        for (const RoleToken& t : role_tokens())
            viewer.set_extrusion_role_visible(t.role, std::find(roles.begin(), roles.end(), t.role) != roles.end());
    for (const auto& [type, visible] : options)
        viewer.set_option_visible(type, visible);
    if (set_filaments)
        for (int slot = 1; slot <= std::min(filament_count(), 256); ++slot)
            viewer.set_extruder_visible(uint8_t(slot - 1),
                                        filaments.empty() || std::find(filaments.begin(), filaments.end(), slot) != filaments.end());
    if (set_legend)
        viewer.show_legend(legend);
    redraw_preview();
    return get_preview_state(json::object(), ctx);
}

} // namespace

json preview_summary()
{
    GUI::GCodeViewer& viewer = preview_canvas().get_gcode_viewer();
    if (!viewer.has_data())
        return json::object();
    json out         = layers_state(viewer);
    out["view_type"] = view_type_name(viewer.get_view_type());
    return out;
}

void register_preview_tools(ToolRegistry& reg)
{
    const json plate = json{{"type", "integer"}, {"minimum", 1}, {"description", "Plate, 1-based; default the current plate"}};
    reg.add(make_tool("get_preview_state",
                      "What the sliced preview shows: view (3d or preview), plate, view_type and the view types available, "
                      "layer_count, the shown layer range (layer_low/layer_high, 1-based, and z_low/z_high in mm), the moves slider "
                      "(position and count, 1-based, and the G-code line), every line type of the result with its token, name and "
                      "visibility, whether travel, retractions, unretractions, wipes and seams are shown, the filaments used and "
                      "shown, and whether the legend is shown.",
                      json::object(), {}, true),
            RunOn::Gui, get_preview_state);
    reg.add(make_tool("set_preview_layers",
                      "Sets both ends of the preview's vertical layer slider, as dragging them does, and shows the preview of the "
                      "plate (switching plate and tab if needed). Ends: low_layer/high_layer (1-based) or low_z/high_z in mm "
                      "(nearest layer); a missing low end means the first layer, a missing high end the top layer; values are "
                      "clamped to the layers. moves: \"end\" (default) or a move number (1-based) for the horizontal moves slider, "
                      "which covers the top shown layer. Changes only the view (slider positions), not the project. Fails when the plate "
                      "is not sliced or its result is outdated. Returns layer_low, layer_high, z_low, z_high, layer_count and moves.",
                      {{"plate", plate},
                       {"low_layer", {{"type", "integer"}, {"minimum", 1}}},
                       {"high_layer", {{"type", "integer"}, {"minimum", 1}}},
                       {"low_z", {{"type", "number"}}},
                       {"high_z", {{"type", "number"}}},
                       {"moves", {{"description", "\"end\" or a move number, 1-based"}}}}),
            RunOn::Worker, set_preview_layers);
    reg.add(make_tool("set_preview_options",
                      "Changes how the loaded preview shows the toolpaths, as the legend does; all arguments are optional and only "
                      "the given ones change. view_type: the legend's colour scheme (feature_type = line type, color_print or "
                      "filament, speed, height, width, ...; see get_preview_state view_types). visible_features: the line types to "
                      "show, every other one is hidden (tokens inner_wall, outer_wall, overhang_wall, sparse_infill, "
                      "internal_solid_infill, top_surface, bottom_surface, ironing, bridge, internal_bridge, gap_infill, skirt, "
                      "brim, support, support_interface, support_transition, prime_tower, custom, mixed, or all). show_travel, "
                      "show_retractions, show_unretractions, show_wipes, show_seams: the legend's option checkboxes. show_legend: "
                      "the legend window. filament_visibility: the filament slots (1-based) whose toolpaths are shown, [] shows "
                      "all. Unknown tokens fail with the valid list. Changes only the view, not the project; the settings stay until "
                      "changed again (also by the user in the legend). Returns the new state as get_preview_state.",
                      {{"view_type", {{"type", "string"}}},
                       {"visible_features", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                       {"show_travel", {{"type", "boolean"}}},
                       {"show_retractions", {{"type", "boolean"}}},
                       {"show_unretractions", {{"type", "boolean"}}},
                       {"show_wipes", {{"type", "boolean"}}},
                       {"show_seams", {{"type", "boolean"}}},
                       {"show_legend", {{"type", "boolean"}}},
                       {"filament_visibility", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}}}}}}),
            RunOn::Gui, set_preview_options);
}

}} // namespace Slic3r::Control
