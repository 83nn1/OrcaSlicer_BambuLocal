# Control interface for Claude — High Level Design

## Purpose and scope

The control interface lets Claude, running in Claude Desktop on the same computer, drive the open
OrcaSlicer window. Claude can do the following through it:

- list and edit objects and parts, including giving filaments to thousands of objects at once
- read and change process, filament and printer settings, globally or locally for an object, a
  part or a height range
- manage plates and filament slots
- paint, cut, split, combine, repair and simplify meshes, and add text
- load and save projects
- slice and read the result
- take screenshots, and choose the layers and line types the preview shows
- open the send dialog

It is the same work a user does with the mouse, so every change shows up in the window and is one
undo step.

The interface never starts a print. `open_print_dialog` only opens the dialog, and the user starts
the print. Calibration tests, the Device tab (except reading the AMS) and Orca's own app preferences
are left out on purpose.

It is off by default. "Allow control by Claude" in Preferences > Online turns it on, and the button
"Install in Claude Desktop" next to it sets up Claude Desktop.

## Pieces

```
Claude Desktop ──stdio──> extension (Node, resources/claude_desktop) ──HTTP──> OrcaSlicer
                          reads claude_control.json for port + token        127.0.0.1:13619/mcp
```

- **OrcaSlicer** (`src/slic3r/GUI/Control/`) runs a small HTTP server that speaks the Model Context
  Protocol (MCP), which is JSON-RPC 2.0, on `POST /mcp`. Only requests and their answers are
  supported; the server never sends anything on its own, so there is no event stream.
- **The extension** is an MCP Bundle (`.mcpb`): a manifest and one JavaScript file with no
  dependencies. It runs on the Node.js that ships with Claude Desktop.
  - It turns the stdio transport, the only one Claude Desktop starts extensions with, into HTTP
    requests to OrcaSlicer.
  - It reads the port and token from the control file for every request, so OrcaSlicer can be
    started, closed or restarted while Claude Desktop keeps running.
  - It answers `initialize` itself. When OrcaSlicer is closed, it answers `tools/list` from a cached
    copy of the tool list, and answers tool calls with an error that says to start OrcaSlicer and
    turn on the setting. That way Claude Desktop can load the extension at any time.

The install button packs `resources/claude_desktop` into `orcaslicer-bambulocal.mcpb` in the temp
folder and stamps the fork's version into the manifest. When an app is registered for `.mcpb` files,
OrcaSlicer opens the file with it, which makes Claude Desktop show its install dialog. Claude Desktop
registers one on macOS, but the Microsoft Store build for Windows does not, and opening the file
there would only bring up the Windows app picker. So where no app is registered, OrcaSlicer opens the
folder with the file selected and says to drag it into Claude Desktop or pick it in its extension
settings. Either way this is the only setup step, the same as for other Claude Desktop extensions.

## Control files

While the server runs, OrcaSlicer writes two files to the *default* data folder:

- `claude_control.json` holds the port, the access token, the process id and the version. It is
  written with owner-only permissions and removed when the server stops.
- `claude_control_tools.json` holds the tool list and the instructions for the extension's offline
  answers.

The default data folder is `%APPDATA%\OrcaSlicer`, `~/Library/Application Support/OrcaSlicer` or
`~/.config/OrcaSlicer`. The files go there even when OrcaSlicer runs portable or with `--datadir`,
because the extension has no other way to find them. `ORCASLICER_CONTROL_DIR` overrides the folder
the extension looks in.

## Security

Anything on the computer that can reach the port could otherwise drive OrcaSlicer, so every request
has to pass these checks:

- The socket is bound to `127.0.0.1` only.
- A random 256-bit token is created at each start. Every request must carry it as
  `Authorization: Bearer <token>`, and it is compared in constant time. Only the current user can
  read the control file, so the token keeps out other users and anything that cannot read that
  user's files.
- The `Host` header must name the loopback address with the port. This blocks DNS rebinding, where
  a web page makes its own host name resolve to 127.0.0.1.
- Requests that carry an `Origin` header are refused. Browsers send one on cross-site requests;
  local MCP clients do not.
- The request body is limited to 32 MB.

The port is `claude_control_port` in the app config, 13619 by default. If the port is taken, the
server does not start and OrcaSlicer shows an error.

## Threads

The server runs on two threads of its own:

- An **io thread** runs Boost.Asio and Beast. It accepts connections, parses HTTP and checks each
  request.
- A **worker thread** runs one tool call at a time, in the order the calls arrive. One worker keeps
  calls from overlapping, so a model edit never runs while a slice is being read.

Tools touch the model, the plater and the canvas, which belong to the GUI thread. A tool therefore
runs in one of two ways (`RunOn` in `ControlTools.hpp`):

- **Gui**: most tools. The whole tool body is marshalled to the GUI thread with `CallAfter`, and the
  worker waits for it.
- **Worker**: tools that wait for something the GUI thread has to do first, namely `slice`,
  `screenshot`, `set_preview_layers`, `arrange` and `auto_orient`. They run on the worker and make short GUI calls between
  sleeps, so the window stays responsive and the slicing progress is drawn.

A marshalled call that has not started within its timeout is dropped and reported as an error,
which happens for example when a modal dialog blocks the event loop. A call that has started is
always waited for, because it may be waiting for the user in a dialog it opened. When the main
window closes, `shutdown_server()` runs before the plater is torn down: it stops accepting work,
drops calls that have not started yet and joins both threads. A marshalled call that only reaches
the GUI thread once the app is closing fails instead of touching the plater.

## Protocol layer

`ControlProtocol.{hpp,cpp}` is free of wxWidgets. It contains:

- JSON-RPC dispatch, including batches and notifications
- the MCP methods `initialize`, `ping`, `tools/list` and `tools/call` (plus empty answers to
  `resources/list` and `prompts/list`)
- the request checks
- the argument helpers the tools share

A tool reports a failure the caller can fix by throwing `ToolError`. The failure becomes a tool
result with `isError` set, so the model reads the message and can retry. Any other exception is
reported the same way, prefixed as an internal error. Results are JSON text, and screenshots are
added as PNG image content. `tests/slic3rutils/test_control_interface.cpp` covers this layer.

## Tools

The tools are grouped by file. `control_instructions()` in `ControlTools.cpp` gives the model the
conventions:

- slots and plates are numbered from 1
- object ids stay the same for the session, while indices change
- lengths are in mm in world coordinates, angles in degrees, times in seconds and weights in grams
- work in large batches
- check settings keys with `describe_settings`
- never print

| File | Tools |
|------|-------|
| `ToolsProject.cpp` | `get_status`, `open_project`, `new_project`, `import_models`, `save_project`, `undo`, `redo`, `select`, `screenshot`, `open_print_dialog` |
| `ToolsObjects.cpp` | `list_objects`, `get_object_details`, `assign_filaments`, `rename`, `delete_objects`, `remove_parts`, `transform_objects`, `lay_flat`, `auto_orient`, `arrange`, `add_part`, `set_height_range`, `remove_height_ranges`, `list_plates`, `edit_plate`, `move_to_plate`, `export_stl` |
| `ToolsSettings.cpp` | `describe_settings`, `get_settings`, `set_settings`, `list_presets`, `select_preset`, `save_preset`, `list_filaments`, `edit_filament_slots`, `get_ams` |
| `ToolsMesh.cpp` | `paint`, `cut`, `split`, `boolean`, `repair`, `simplify`, `add_text` |
| `ToolsSlice.cpp` | `slice`, `get_slice_result`, `get_layer_changes`, `set_layer_changes` |
| `ToolsPreview.cpp` | `get_preview_state`, `set_preview_layers`, `set_preview_options` |

### Selectors

Tools that act on objects or parts take a selector instead of a single id. An object selector
combines these fields, and every field given must match:

- `ids`, `indices` or `names`
- `name_pattern` (wildcards) or `name_regex`
- `plate` or `filament`
- `all`

A part selector adds part ids, indices, names, a pattern or part types. This lets one call, such as
"filament 3 for every object named `Bolt*` on plate 2", replace thousands of single edits.

### Changes and undo

Each tool that changes something takes one undo snapshot named `Claude: <what>` before it starts.
It ends with the same refresh the GUI does after an edit, which reloads the object list, invalidates
the slice and marks the project dirty. `open_project` and `new_project` refuse to discard unsaved
changes unless asked to.

### Settings

`set_settings` handles the two kinds of setting differently:

- **Preset settings** (process, filament slot, printer) go through the settings tab, as if typed
  into the field. They stay unsaved preset edits until `save_preset` stores them as a user preset.
  System presets are never overwritten.
- **Local settings** (object, part, height range) are stored in the project. Only keys that the
  scope accepts are allowed. Every key and value is checked before anything changes, so a call
  either changes everything it names or nothing.

### Slicing and results

`slice` starts slicing the plate the same way the Slice button does and waits until it ends. It
returns the print time, filament use and weight, plus the warnings and errors that slicing raised
(the notifications the user sees). `get_slice_result` reads the same data again, broken down per
filament and with the layer heights. `set_layer_changes` edits the per-plate list of pauses, colour
changes and custom G-code, snapping each height to a layer top.

### Screenshots

`screenshot` switches to the 3D view or the preview, sets the camera if asked, and renders one
frame. `GLCanvas3D::render_and_capture()` reads that frame from the back buffer just before the
buffer swap, so the image is exactly what the window shows. It is encoded as PNG.

With `hide_overlays` the captured frame leaves out what is drawn over the scene: the ImGui windows
(legend, sliders, notifications, gizmo panels), the toolbars and the active gizmo. The overlay is
still built for that frame, so slider changes keep reaching the toolpaths, and the window is
redrawn with everything right after, so nothing has to be hidden and restored. `region` cuts a
part out of the frame and scales it up for detail.

### Preview

The preview tools change only the view, never the project: no undo step, no dirty flag. They go
through the controls the user clicks:

- `set_preview_layers` sets both ends of the vertical layer slider (and optionally the moves
  slider) and applies them at once with `GLCanvas3D::apply_gcode_sliders()`, the step a frame takes
  after the user drags a slider, so the result can be read back in the same call.
- `set_preview_options` changes the legend's colour scheme and its checkboxes for line types and
  options (travel, retractions, seams, ...) through `GCodeViewer`, and shows or hides the legend.
- Hiding single filaments has no control in the legend. libvgcode filters the toolpaths by
  extruder the same way it filters them by line type (`Viewer::set_extruder_visible()`); every
  extruder is shown unless a tool hides it.

The settings live in the viewer, like the user's legend clicks, so they stay until changed again.
