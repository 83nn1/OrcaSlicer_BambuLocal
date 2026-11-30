// Control tools for slicing, slicing results and per-layer changes (colour change, pause, ...).

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include <wx/event.h>

#include "libslic3r/Config.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/GCodeStatistics.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"

#include "slic3r/GUI/Event.hpp"
#include "slic3r/GUI/GLToolbar.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "ControlCommon.hpp"
#include "ControlProtocol.hpp"
#include "ControlTools.hpp"

namespace Slic3r { namespace Control {

namespace {

int plate_index_arg(const json& args)
{
    GUI::PartPlateList& plates = plater().get_partplate_list();
    if (!has_arg(args, "plate"))
        return plates.get_curr_plate_index();
    const int plate = arg_int(args, "plate");
    if (plate < 1 || plate > plates.get_plate_count())
        throw ToolError("Plate " + std::to_string(plate) + " does not exist; the project has " + std::to_string(plates.get_plate_count()) +
                        " plates (numbered from 1)");
    return plate - 1;
}

json notification_texts()
{
    json list = json::array();
    if (GUI::NotificationManager* n = plater().get_notification_manager())
        for (const auto& [level, text] : n->get_warning_and_error_texts())
            list.push_back(json{{"level", level}, {"text", text}});
    return list;
}

json statistics_of(GUI::PartPlate& plate)
{
    GCodeProcessorResult* result = plate.get_slice_result();
    if (!plate.is_slice_result_valid() || result == nullptr)
        throw ToolError("Plate " + std::to_string(plate.get_index() + 1) + " is not sliced, or its result is outdated; run slice first");
    return json::parse(gcode_statistics_json(*result));
}

json slice_result(int plate_index, bool with_layers, bool with_objects)
{
    GUI::PartPlate&       plate  = *plater().get_partplate_list().get_plate(plate_index);
    const json            stats  = statistics_of(plate);
    GCodeProcessorResult* result = plate.get_slice_result();

    json out = json{{"plate", plate_index + 1}, {"units", stats.value("units", json())}, {"summary", stats.value("summary", json())}};
    out["ready_for_print"] = plate.is_slice_result_ready_for_print();
    const json& layers = stats.value("layers", json::array());
    if (!layers.empty())
        out["height"] = layers.back().value("z", 0.);
    if (with_objects) {
        json objects = json::array();
        for (const json& o : stats.value("objects", json::array()))
            if (objects.size() < 500)
                objects.push_back(o);
        out["objects"] = objects;
    }
    if (with_layers) {
        json list = json::array();
        for (const json& l : layers)
            list.push_back(json{{"z", l.value("z", 0.)}, {"time", l.value("time", 0.)}, {"weight", l.value("weight", 0.)}});
        out["layers"] = list;
    }

    json warnings = json::array();
    for (const auto& w : result->warnings)
        warnings.push_back(json{{"level", w.level == 2 ? "error" : w.level == 1 ? "warning" : "info"}, {"message", w.msg},
                                {"code", w.error_code}, {"details", w.params}});
    if (result->conflict_result)
        warnings.push_back(json{{"level", "error"},
                                {"message", "Toolpaths of two objects collide"},
                                {"details", json::array({result->conflict_result->_objName1, result->conflict_result->_objName2,
                                                         result->conflict_result->_height})}});
    if (result->toolpath_outside)
        warnings.push_back(json{{"level", "error"}, {"message", "Toolpaths reach outside the printable area"}});
    out["warnings"]      = warnings;
    out["notifications"] = notification_texts();
    return out;
}

ToolResult slice(const json& args, ToolContext& ctx)
{
    const int  timeout_s = std::clamp(arg_int(args, "timeout_s", 900), 10, 3600);
    const bool preview   = arg_bool(args, "show_preview", true);
    int        index     = 0;
    ctx.gui([&]() {
        GUI::Plater& p = editable_plater();
        index          = plate_index_arg(args);
        if (index != p.get_partplate_list().get_curr_plate_index())
            p.select_plate(index);
        GUI::PartPlate* plate = p.get_partplate_list().get_plate(index);
        if (plate->empty())
            throw ToolError("Plate " + std::to_string(index + 1) + " holds no object");
        // As the slice shortcut does.
        p.update(true, true);
        wxPostEvent(&p, GUI::SimpleEvent(GUI::EVT_GLTOOLBAR_SLICE_PLATE));
        if (preview)
            GUI::wxGetApp().mainframe->select_tab(wxString(TAB_ID_PREVIEW));
    });

    const auto start = std::chrono::steady_clock::now();
    bool       seen_slicing = false;
    for (;;) {
        ctx.sleep_ms(300);
        if (ctx.stopping())
            throw ToolError("OrcaSlicer is closing");
        bool valid = false, slicing = false;
        json errors;
        ctx.gui(
            [&]() {
                GUI::Plater&    p     = plater();
                GUI::PartPlate* plate = p.get_partplate_list().get_plate(index);
                slicing               = p.is_background_process_slicing();
                valid                 = plate != nullptr && plate->is_slice_result_valid();
                errors                = json::array();
                for (const json& n : notification_texts())
                    if (n["level"] == "error")
                        errors.push_back(n["text"]);
            },
            10000);
        seen_slicing |= slicing;
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (valid && !slicing)
            break;
        if (!slicing && !errors.empty() && (seen_slicing || elapsed > 3.))
            throw ToolError("Slicing failed: " + errors.dump());
        if (!slicing && !seen_slicing && elapsed > 15.)
            throw ToolError("Slicing did not start. OrcaSlicer shows: " + notification_texts().dump());
        if (elapsed > timeout_s)
            throw ToolError("Slicing is still running after " + std::to_string(timeout_s) + " s; call get_slice_result later");
    }
    ToolResult r;
    ctx.gui([&]() { r.data = slice_result(index, false, arg_bool(args, "with_objects", false)); });
    return r;
}

ToolResult get_slice_result(const json& args, ToolContext&)
{
    ToolResult r;
    r.data = slice_result(plate_index_arg(args), arg_bool(args, "with_layers", false), arg_bool(args, "with_objects", true));
    return r;
}

const char* type_name(CustomGCode::Type type)
{
    switch (type) {
    case CustomGCode::ColorChange: return "color_change";
    case CustomGCode::PausePrint: return "pause";
    case CustomGCode::ToolChange: return "filament_change";
    case CustomGCode::Template: return "template";
    case CustomGCode::Custom: return "custom";
    default: return "unknown";
    }
}

ToolResult get_layer_changes(const json& args, ToolContext&)
{
    const int index = plate_index_arg(args);
    Model&    m     = model();
    json      list  = json::array();
    auto      it    = m.plates_custom_gcodes.find(index);
    if (it != m.plates_custom_gcodes.end())
        for (const CustomGCode::Item& item : it->second.gcodes) {
            json entry = json{{"z", item.print_z}, {"type", type_name(item.type)}};
            if (item.type == CustomGCode::ColorChange || item.type == CustomGCode::ToolChange)
                entry["filament"] = item.extruder;
            if (!item.color.empty())
                entry["color"] = item.color;
            if (!item.extra.empty())
                entry[item.type == CustomGCode::PausePrint ? "message" : "gcode"] = item.extra;
            list.push_back(entry);
        }
    ToolResult r;
    r.data = json{{"plate", index + 1}, {"changes", list}};
    return r;
}

ToolResult set_layer_changes(const json& args, ToolContext&)
{
    GUI::Plater& p     = editable_plater();
    const int    index = plate_index_arg(args);
    if (!has_arg(args, "changes") || !args["changes"].is_array())
        throw ToolError("'changes' must be an array (empty to remove every change)");
    const bool       add    = arg_string(args, "mode", std::string("replace")) == "add";
    GUI::PartPlate&  plate  = *p.get_partplate_list().get_plate(index);
    PresetBundle&    bundle = *GUI::wxGetApp().preset_bundle;

    // Layer tops of the sliced plate, to snap each z onto.
    std::vector<double> tops;
    if (plate.is_slice_result_valid() && plate.get_slice_result() != nullptr)
        for (const json& l : statistics_of(plate).value("layers", json::array()))
            tops.push_back(l.value("z", 0.));

    CustomGCode::Info info;
    if (add) {
        auto it = p.model().plates_custom_gcodes.find(index);
        if (it != p.model().plates_custom_gcodes.end())
            info = it->second;
    }
    const std::vector<int> used = plate.get_extruders();
    if (filament_count() <= 1)
        info.mode = CustomGCode::SingleExtruder;
    else
        info.mode = used.size() <= 1 ? CustomGCode::MultiAsSingle : CustomGCode::MultiExtruder;

    auto filament_color = [&bundle](int filament) {
        const ConfigOptionStrings* colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
        return colors != nullptr && filament >= 1 && size_t(filament) <= colors->values.size() ? colors->values[size_t(filament - 1)] :
                                                                                              std::string();
    };

    json snapped = json::array();
    for (const json& c : args["changes"]) {
        double z = arg_double(c, "z");
        if (!tops.empty()) {
            auto best = std::min_element(tops.begin(), tops.end(), [z](double a, double b) { return std::abs(a - z) < std::abs(b - z); });
            z         = *best;
        }
        const std::string type = arg_string(c, "type");
        CustomGCode::Item item{z, CustomGCode::Unknown, 0, std::string(), std::string()};
        if (type == "pause") {
            item.type  = CustomGCode::PausePrint;
            item.extra = arg_string(c, "message", std::string());
        } else if (type == "color_change" || type == "filament_change") {
            const int filament = arg_int(c, "filament", used.size() == 1 ? used.front() : 1);
            if (filament < 1 || filament > filament_count())
                throw ToolError("Filament " + std::to_string(filament) + " does not exist");
            item.type     = type == "color_change" ? CustomGCode::ColorChange : CustomGCode::ToolChange;
            item.extruder = filament;
            item.color    = has_arg(c, "color") ? normalize_hex_color(arg_string(c, "color")) : filament_color(filament);
            if (item.type == CustomGCode::ToolChange && info.mode == CustomGCode::SingleExtruder)
                throw ToolError("A filament change needs at least two filament slots; use color_change (M600) with one slot");
        } else if (type == "custom") {
            item.type  = CustomGCode::Custom;
            item.extra = arg_string(c, "gcode");
            if (item.extra.empty())
                throw ToolError("A custom change needs 'gcode'");
        } else
            throw ToolError("Unknown change type \"" + type + "\"; use pause, color_change, filament_change or custom");
        info.gcodes.erase(std::remove_if(info.gcodes.begin(), info.gcodes.end(),
                                         [&item](const CustomGCode::Item& o) { return std::abs(o.print_z - item.print_z) < 1e-6 && o.type == item.type; }),
                          info.gcodes.end());
        info.gcodes.push_back(item);
        snapped.push_back(json{{"z", z}, {"type", type}});
    }
    std::sort(info.gcodes.begin(), info.gcodes.end());

    take_snapshot("Layer changes");
    p.model().plates_custom_gcodes[index] = info;
    plate.update_slice_result_valid_state(false);
    p.set_plater_dirty(true);
    p.update();
    ToolResult r;
    r.data = json{{"plate", index + 1}, {"changes", snapped}, {"total_changes", info.gcodes.size()},
                  {"snapped_to_layers", !tops.empty()},
                  {"note", tops.empty() ? "The plate was not sliced, so z was not snapped to a layer; slice to apply." :
                                          "Slice again to apply the changes."}};
    return r;
}

} // namespace

void register_slice_tools(ToolRegistry& reg)
{
    const json plate = json{{"type", "integer"}, {"minimum", 1}, {"description", "Plate, 1-based; default the current plate"}};
    reg.add(make_tool("slice",
                      "Slices a plate (default: the current one) and waits for the result: print time (s), filament use and weight "
                      "(g) per filament, cost, layer count, height, warnings and errors. Shows the preview unless show_preview is "
                      "false.",
                      {{"plate", plate},
                       {"timeout_s", {{"type", "integer"}}},
                       {"show_preview", {{"type", "boolean"}}},
                       {"with_objects", {{"type", "boolean"}, {"description", "Add material per object"}}}}),
            RunOn::Worker, slice);
    reg.add(make_tool("get_slice_result",
                      "The result of the last slicing of a plate (see slice), with material per object and, with with_layers, time "
                      "and weight per layer.",
                      {{"plate", plate}, {"with_layers", {{"type", "boolean"}}}, {"with_objects", {{"type", "boolean"}}}}, {}, true),
            RunOn::Gui, get_slice_result);
    reg.add(make_tool("get_layer_changes", "Lists the per-layer changes of a plate (pause, colour change, filament change, custom G-code).",
                      {{"plate", plate}}, {}, true),
            RunOn::Gui, get_layer_changes);
    reg.add(make_tool("set_layer_changes",
                      "Sets per-layer changes of a plate, as the layer slider in the preview does: pause (message), color_change (M600, "
                      "filament, color), filament_change (switch to filament at that height), custom (gcode). z in mm is snapped to "
                      "the nearest layer when the plate is sliced. mode replace (default) replaces all changes, add keeps the others. "
                      "Slice again afterwards.",
                      {{"plate", plate},
                       {"mode", {{"type", "string"}, {"enum", {"replace", "add"}}}},
                       {"changes",
                        {{"type", "array"},
                         {"items",
                          {{"type", "object"},
                           {"properties",
                            {{"z", {{"type", "number"}}},
                             {"type", {{"type", "string"}, {"enum", {"pause", "color_change", "filament_change", "custom"}}}},
                             {"filament", {{"type", "integer"}, {"minimum", 1}}},
                             {"color", {{"type", "string"}}},
                             {"message", {{"type", "string"}}},
                             {"gcode", {{"type", "string"}}}}},
                           {"required", {"z", "type"}}}}}}},
                      {"changes"}),
            RunOn::Gui, set_layer_changes);
}

}} // namespace Slic3r::Control
