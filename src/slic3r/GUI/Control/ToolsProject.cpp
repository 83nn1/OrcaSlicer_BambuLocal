// Control tools for the project as a whole: status, files, undo, selection, screenshot and the
// print dialog.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include <boost/filesystem.hpp>
#include <boost/filesystem/operations.hpp>

#include <wx/base64.h>
#include <wx/defs.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/image.h>
#include <wx/mstream.h>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Format/ProjectStrategy.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r_version.h"

#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/Event.hpp"
#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GLToolbar.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "ControlCommon.hpp"
#include "ControlProtocol.hpp"
#include "ControlTools.hpp"

namespace Slic3r { namespace Control {

namespace {

void check_unsaved(GUI::Plater& p, const json& args)
{
    if (p.is_project_dirty() && !arg_bool(args, "discard_unsaved", false))
        throw ToolError("The current project has unsaved changes. Save it with save_project first, or pass discard_unsaved: true "
                        "after the user agreed to drop them.");
}

std::string undo_top(GUI::Plater& p, bool undo)
{
    std::string text;
    p.undo_redo_topmost_string_getter(undo, text);
    return text;
}

ToolResult get_status(const json&, ToolContext&)
{
    GUI::Plater&  p = plater();
    PresetBundle* b = GUI::wxGetApp().preset_bundle;
    json          out = json{{"app", std::string(SLIC3R_APP_NAME) + " " + SoftFever_VERSION + " (BambuLocal " + BambuLocal_VERSION + ")"},
                             {"project_name", GUI::into_u8(p.get_project_name())},
                             {"project_file", GUI::into_u8(p.get_project_filename(".3mf"))},
                             {"unsaved_changes", p.is_project_dirty()},
                             {"objects", p.model().objects.size()},
                             {"plates", p.get_partplate_list().get_plate_count()},
                             {"current_plate", p.get_partplate_list().get_curr_plate_index() + 1},
                             {"view", p.is_preview_shown() ? "preview" : "3d"},
                             {"slicing", p.is_background_process_slicing()},
                             {"undo", undo_top(p, true)},
                             {"redo", undo_top(p, false)}};
    if (b != nullptr) {
        out["printer_preset"]  = b->printers.get_edited_preset().name;
        out["process_preset"]  = b->prints.get_edited_preset().name;
        out["filament_slots"]  = b->filament_presets.size();
    }
    if (DeviceManager* dev = GUI::wxGetApp().getDeviceManager())
        if (MachineObject* obj = dev->get_selected_machine())
            out["connected_printer"] = obj->get_dev_name();
    ToolResult r;
    r.data = out;
    return r;
}

ToolResult open_project(const json& args, ToolContext&)
{
    GUI::Plater&      p    = editable_plater();
    const std::string path = arg_string(args, "path");
    if (!boost::filesystem::exists(path))
        throw ToolError("File not found: " + path);
    if (boost::filesystem::path(path).extension() != ".3mf")
        throw ToolError("open_project opens .3mf projects; add meshes with import_models");
    check_unsaved(p, args);
    if (p.is_project_dirty())
        p.new_project(true, true);
    p.load_project(GUI::from_u8(path));
    ToolResult r;
    r.data = json{{"opened", path}, {"objects", p.model().objects.size()}, {"plates", p.get_partplate_list().get_plate_count()}};
    return r;
}

ToolResult import_models(const json& args, ToolContext&)
{
    GUI::Plater& p = editable_plater();
    if (!has_arg(args, "paths") || !args["paths"].is_array() || args["paths"].empty())
        throw ToolError("'paths' must be a non-empty array of file paths");
    std::vector<boost::filesystem::path> paths;
    for (const json& item : args["paths"]) {
        if (!item.is_string())
            throw ToolError("'paths' must contain strings");
        const std::string path = item.get<std::string>();
        if (!boost::filesystem::exists(path))
            throw ToolError("File not found: " + path);
        paths.emplace_back(path);
    }
    const size_t              before = p.model().objects.size();
    const std::vector<size_t> loaded = p.load_files(paths, LoadStrategy::LoadModel);
    json                      added  = json::array();
    for (size_t i = before; i < p.model().objects.size() && added.size() < 100; ++i)
        added.push_back(object_summary(i, false));
    ToolResult r;
    r.data = json{{"objects_added", p.model().objects.size() - before}, {"objects", added}};
    (void) loaded;
    return r;
}

ToolResult save_project(const json& args, ToolContext&)
{
    GUI::Plater& p    = editable_plater();
    std::string  path = arg_string(args, "path", std::string());
    if (path.empty()) {
        path = GUI::into_u8(p.get_project_filename(".3mf"));
        if (path.empty())
            throw ToolError("The project has no file yet; give 'path' (an absolute path ending in .3mf)");
    } else {
        const boost::filesystem::path target(path);
        if (!target.is_absolute() || target.extension() != ".3mf")
            throw ToolError("'path' must be an absolute path ending in .3mf");
        if (!boost::filesystem::exists(target.parent_path()))
            throw ToolError("The folder does not exist: " + target.parent_path().string());
        if (boost::filesystem::exists(target) && !arg_bool(args, "overwrite", false) &&
            GUI::into_u8(p.get_project_filename(".3mf")) != path)
            throw ToolError("The file exists; pass overwrite: true to replace it");
        p.set_project_filename(GUI::from_u8(path));
    }
    if (p.save_project(false) != wxID_YES)
        throw ToolError("OrcaSlicer could not save the project to " + path);
    ToolResult r;
    r.data = json{{"saved", path}};
    return r;
}

ToolResult new_project(const json& args, ToolContext&)
{
    GUI::Plater& p = editable_plater();
    check_unsaved(p, args);
    p.new_project(true, false);
    ToolResult r;
    r.data = json{{"new_project", true}};
    return r;
}

ToolResult undo_redo(const json& args, bool undo)
{
    GUI::Plater& p     = editable_plater();
    const int    steps = std::clamp(arg_int(args, "steps", 1), 1, 50);
    json         done  = json::array();
    for (int i = 0; i < steps; ++i) {
        const std::string name = undo_top(p, undo);
        if (name.empty())
            break;
        undo ? p.undo() : p.redo();
        done.push_back(name);
    }
    ToolResult r;
    r.data = json{{undo ? "undone" : "redone", done}, {"next_undo", undo_top(p, true)}, {"next_redo", undo_top(p, false)}};
    return r;
}

ToolResult select(const json& args, ToolContext&)
{
    GUI::Plater&     p      = plater();
    GUI::GLCanvas3D* canvas = p.get_view3D_canvas3D();
    if (canvas == nullptr)
        throw ToolError("The 3D view is not available");
    GUI::Selection& selection = canvas->get_selection();
    selection.clear();
    size_t count = 0;
    if (has_arg(args, "objects"))
        for (size_t idx : select_objects(args["objects"])) {
            selection.add_object((unsigned int) idx, false);
            ++count;
        }
    if (GUI::ObjectList* list = GUI::wxGetApp().obj_list())
        list->update_selections();
    if (count > 0 && arg_bool(args, "zoom", false))
        canvas->zoom_to_selection();
    canvas->set_as_dirty();
    ToolResult r;
    r.data = json{{"selected", count}};
    return r;
}

// Encodes the captured frame (RGBA, rows bottom-up) as a PNG no larger than max_size. A region
// (x0, y0, x1, y1 in frame pixels, origin top left) is cut out and scaled up to max_size.
std::string frame_to_png_base64(const std::vector<unsigned char>& rgba, unsigned int w, unsigned int h, int max_size, const wxRect& region)
{
    wxImage        image(int(w), int(h), false);
    unsigned char* rgb = image.GetData();
    for (unsigned int y = 0; y < h; ++y) {
        const unsigned char* src = rgba.data() + size_t(h - 1 - y) * w * 4;
        unsigned char*       dst = rgb + size_t(y) * w * 3;
        for (unsigned int x = 0; x < w; ++x) {
            dst[3 * x]     = src[4 * x];
            dst[3 * x + 1] = src[4 * x + 1];
            dst[3 * x + 2] = src[4 * x + 2];
        }
    }
    if (!region.IsEmpty()) {
        image = image.GetSubImage(region);
        // Enlarge a small region to max_size, at most 8 times, so details become readable.
        const int    longest = std::max(region.width, region.height);
        const double f       = std::min(double(max_size) / longest, 8.);
        image.Rescale(std::max(1, int(region.width * f)), std::max(1, int(region.height * f)), wxIMAGE_QUALITY_HIGH);
    } else if (const int longest = int(std::max(w, h)); longest > max_size) {
        const double f = double(max_size) / longest;
        image.Rescale(std::max(1, int(w * f)), std::max(1, int(h * f)), wxIMAGE_QUALITY_HIGH);
    }
    wxMemoryOutputStream out;
    if (!image.SaveFile(out, wxBITMAP_TYPE_PNG))
        throw ToolError("Cannot encode the screenshot as PNG");
    std::vector<char> bytes(out.GetSize());
    out.CopyTo(bytes.data(), bytes.size());
    return std::string(wxBase64Encode(bytes.data(), bytes.size()).ToUTF8().data());
}

ToolResult screenshot(const json& args, ToolContext& ctx)
{
    const std::string view   = arg_string(args, "view", std::string());
    const std::string camera = arg_string(args, "camera", std::string());
    const std::string zoom   = arg_string(args, "zoom", std::string());
    const int         max_size = std::clamp(arg_int(args, "max_size", 1280), 200, 2400);
    const bool        hide_overlays = arg_bool(args, "hide_overlays", false);
    std::vector<double> region;
    if (has_arg(args, "region")) {
        region = arg_doubles(args, "region", 4);
        if (region[2] <= region[0] || region[3] <= region[1])
            throw ToolError("'region' must be [x0, y0, x1, y1] with x1 > x0 and y1 > y0, in pixels of the full frame");
    }
    static const std::vector<std::string> cameras = {"iso", "top", "bottom", "front", "rear", "left", "right", "topfront"};
    if (!camera.empty() && std::find(cameras.begin(), cameras.end(), camera) == cameras.end())
        throw ToolError("Unknown camera \"" + camera + "\"; use iso, top, bottom, front, rear, left, right or topfront");
    if (!view.empty() && view != "3d" && view != "preview")
        throw ToolError("'view' must be 3d or preview");

    ctx.gui([&]() {
        GUI::Plater& p = plater();
        if (has_arg(args, "plate")) {
            const int plate = arg_int(args, "plate");
            if (plate < 1 || plate > p.get_partplate_list().get_plate_count())
                throw ToolError("Plate " + std::to_string(plate) + " does not exist");
            p.select_plate(plate - 1);
        }
        if (view == "preview")
            GUI::wxGetApp().mainframe->select_tab(wxString(TAB_ID_PREVIEW));
        else if (view == "3d")
            GUI::wxGetApp().mainframe->select_tab(wxString(TAB_ID_PREPARE));
    });
    // Let the tab switch lay out the canvas before it is drawn.
    ctx.sleep_ms(400);

    std::vector<unsigned char> rgba;
    unsigned int               w = 0, h = 0;
    json                       info;
    ctx.gui([&]() {
        GUI::Plater&     p      = plater();
        GUI::GLCanvas3D* canvas = p.get_current_canvas3D();
        if (canvas == nullptr)
            throw ToolError("No 3D view is shown");
        if (!camera.empty())
            p.select_view(camera);
        if (zoom == "plate")
            canvas->zoom_to_plate(-1);
        else if (zoom == "objects") {
            // The preview draws the toolpaths, not the model volumes: frame those when there are any.
            if (p.is_preview_shown() && canvas->get_gcode_viewer().get_paths_bounding_box().defined)
                canvas->zoom_to_gcode();
            else
                canvas->zoom_to_volumes();
        }
        else if (zoom == "selection")
            canvas->zoom_to_selection();
        else if (!zoom.empty() && zoom != "keep")
            throw ToolError("'zoom' must be plate, objects, selection or keep");
        if (!canvas->render_and_capture(rgba, w, h, !hide_overlays))
            throw ToolError("The 3D view could not be captured (is the OrcaSlicer window minimized?)");
        info = json{{"view", p.is_preview_shown() ? "preview" : "3d"},
                    {"plate", p.get_partplate_list().get_curr_plate_index() + 1},
                    {"frame_size", {w, h}}};
        if (p.is_preview_shown())
            info.update(preview_summary());
    });
    wxRect crop;
    if (!region.empty()) {
        const int x0 = std::clamp(int(std::floor(region[0])), 0, int(w) - 1);
        const int y0 = std::clamp(int(std::floor(region[1])), 0, int(h) - 1);
        const int x1 = std::clamp(int(std::ceil(region[2])), x0 + 1, int(w));
        const int y1 = std::clamp(int(std::ceil(region[3])), y0 + 1, int(h));
        crop         = wxRect(x0, y0, x1 - x0, y1 - y0);
        info["region"] = {x0, y0, x1, y1};
    }
    ToolResult r;
    r.images.push_back(ToolImage{"image/png", frame_to_png_base64(rgba, w, h, max_size, crop)});
    r.data = info;
    return r;
}

ToolResult open_print_dialog(const json& args, ToolContext&)
{
    GUI::Plater& p = editable_plater();
    if (has_arg(args, "plate")) {
        const int plate = arg_int(args, "plate");
        if (plate < 1 || plate > p.get_partplate_list().get_plate_count())
            throw ToolError("Plate " + std::to_string(plate) + " does not exist");
        p.select_plate(plate - 1);
    }
    GUI::PartPlate* plate = p.get_partplate_list().get_curr_plate();
    if (plate == nullptr || !plate->is_slice_result_ready_for_print())
        throw ToolError("The plate is not sliced or cannot be printed; run slice first");
    p.apply_background_progress();
    PresetBundle* b = GUI::wxGetApp().preset_bundle;
    // As the print shortcut does: the print dialog for Bambu printers and printer agents, the send
    // dialog otherwise. The user chooses the printer and starts the print there.
    if ((b != nullptr && b->use_bbl_network()) || GUI::wxGetApp().app_config->get_bool("use_printer_agents"))
        wxPostEvent(&p, GUI::SimpleEvent(GUI::EVT_GLTOOLBAR_PRINT_PLATE));
    else
        wxPostEvent(&p, GUI::SimpleEvent(GUI::EVT_GLTOOLBAR_SEND_GCODE));
    ToolResult r;
    r.data = json{{"opened", true},
                  {"plate", p.get_partplate_list().get_curr_plate_index() + 1},
                  {"note", "The dialog is open in OrcaSlicer; the user checks the settings and starts the print there."}};
    return r;
}

} // namespace

void register_project_tools(ToolRegistry& reg)
{
    reg.add(make_tool("get_status",
                      "Overview of OrcaSlicer: version, project name and file, unsaved changes, object and plate count, current "
                      "plate and view, selected presets, connected printer, slicing state, next undo/redo step.",
                      json::object(), {}, true),
            RunOn::Gui, get_status);
    reg.add(make_tool("open_project",
                      "Opens a .3mf project. Refuses when the current project has unsaved changes unless discard_unsaved is true (ask "
                      "the user first). OrcaSlicer may show its own questions while loading.",
                      {{"path", {{"type", "string"}}}, {"discard_unsaved", {{"type", "boolean"}}}}, {"path"}, false, true),
            RunOn::Gui, open_project);
    reg.add(make_tool("import_models", "Adds model files (STL, OBJ, 3MF, STEP, ...) to the project as new objects.",
                      {{"paths", {{"type", "array"}, {"items", {{"type", "string"}}}}}}, {"paths"}),
            RunOn::Gui, import_models);
    reg.add(make_tool("save_project",
                      "Saves the project as .3mf, to its current file or to `path` (absolute; overwrite: true to replace another "
                      "file).",
                      {{"path", {{"type", "string"}}}, {"overwrite", {{"type", "boolean"}}}}),
            RunOn::Gui, save_project);
    reg.add(make_tool("new_project",
                      "Starts an empty project. Refuses when there are unsaved changes unless discard_unsaved is true (ask the user "
                      "first).",
                      {{"discard_unsaved", {{"type", "boolean"}}}}, {}, false, true),
            RunOn::Gui, new_project);
    reg.add(make_tool("undo", "Undoes the last steps (default 1), including steps made in the window.",
                      {{"steps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 50}}}}),
            RunOn::Gui, [](const json& args, ToolContext&) { return undo_redo(args, true); });
    reg.add(make_tool("redo", "Redoes undone steps (default 1).", {{"steps", {{"type", "integer"}, {"minimum", 1}, {"maximum", 50}}}}),
            RunOn::Gui, [](const json& args, ToolContext&) { return undo_redo(args, false); });
    reg.add(make_tool("select",
                      "Selects objects in the window so the user sees which ones are meant (without objects: clears the selection); "
                      "zoom: true frames them.",
                      {{"objects", object_selector_schema("Objects to select")}, {"zoom", {{"type", "boolean"}}}}),
            RunOn::Gui, select);
    reg.add(make_tool("screenshot",
                      "Returns a PNG of the 3D view or the sliced preview as the user would see it. Optional: view (3d, preview), "
                      "camera (iso, top, bottom, front, rear, left, right, topfront), zoom (plate, objects, selection, keep), plate, "
                      "max_size in pixels (default 1280), hide_overlays (true leaves the legend, sliders, notifications, toolbars "
                      "and the active gizmo out of the image; the window keeps them), region [x0, y0, x1, y1] (a part of the frame "
                      "in pixels, origin top left, scaled up to max_size; the result's frame_size gives the full frame). In the "
                      "preview the result adds the shown layer range and view_type. Changing the camera also changes it in the "
                      "window; nothing else in the window changes.",
                      {{"view", {{"type", "string"}, {"enum", {"3d", "preview"}}}},
                       {"camera", {{"type", "string"}}},
                       {"zoom", {{"type", "string"}}},
                       {"plate", {{"type", "integer"}, {"minimum", 1}}},
                       {"max_size", {{"type", "integer"}}},
                       {"hide_overlays", {{"type", "boolean"}}},
                       {"region", {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 4}, {"maxItems", 4}}}},
                      {}, true),
            RunOn::Worker, screenshot);
    reg.add(make_tool("open_print_dialog",
                      "Opens OrcaSlicer's print (or send) dialog for a sliced plate. It never starts a print: the user checks the "
                      "printer and settings there and presses Print. Only call it when the user asked for it.",
                      {{"plate", {{"type", "integer"}, {"minimum", 1}}}}),
            RunOn::Gui, open_print_dialog);
}

}} // namespace Slic3r::Control
