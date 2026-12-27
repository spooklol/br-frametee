#include "keybinds.h"
#include "timeline/timeline_commands.h"
#include "timeline/timeline_interaction.h"
#include "timeline/timeline_model.h"
#include "user_interface.h"
#include <GLFW/glfw3.h>
#include <engine/int_math.h>
#include <frametee/icons.h>
#include <limits.h>
#include <logger/logger.h>
#include <renderer/graphics_backend.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <system/config.h>
#include <system/include_cimgui.h>
#include <system/input.h>
#include <plugins/api_impl.h>

static int wheel_direction(ImGuiKey key) {
  if (key == INPUT_KEY_WHEEL_UP) return 1;
  if (key == INPUT_KEY_WHEEL_DOWN) return -1;
  return 0;
}

// Whether imgui scrolls a panel with the wheel this frame, worked out the way its UpdateMouseWheel()
// picks one: the window still locked from recent wheeling, else the hovered window or its first
// parent that can scroll. Ctrl keeps imgui from scrolling at all and Shift turns it sideways.
static bool wheel_scrolls_panel(void) {
  ImGuiContext *g = igGetCurrentContext();
  if ((g->IO.ConfigFlags & ImGuiConfigFlags_NoMouse) || g->IO.KeyCtrl) return false;
  const bool sideways = g->IO.MouseWheelRequestAxisSwap;
  ImGuiWindow *window = g->WheelingWindow ? g->WheelingWindow : g->HoveredWindow;
  if (!window || window->Collapsed) return false;
  if (!g->WheelingWindow) {
    while (window->Flags & ImGuiWindowFlags_ChildWindow) {
      const bool can_scroll = (sideways ? window->ScrollMax.x : window->ScrollMax.y) != 0.f;
      const bool refuses = (window->Flags & ImGuiWindowFlags_NoScrollWithMouse) && !(window->Flags & ImGuiWindowFlags_NoMouseInputs);
      if (can_scroll && !refuses) break;
      window = window->ParentWindow;
    }
  }
  if (window->Flags & (ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoMouseInputs)) return false;
  return (sideways ? window->ScrollMax.x : window->ScrollMax.y) != 0.f;
}

// Binds read GLFW directly. Imgui trickles its event queue, holding back every mouse position
// queued behind a key or wheel event, which put input several frames behind the hardware at high
// polling rates. Imgui is still asked whether a text field is focused so typing cannot fire binds.
static bool combo_blocked_by_ui(const key_combo_t *combo) {
  // A wheel bind gives way to a panel the wheel scrolls, or scrolling the Controls window would
  // fire it. The viewport never scrolls, so there the wheel always goes to the binds.
  if (wheel_direction(combo->key)) return wheel_scrolls_panel();

  // Mouse binds are left ungated: the viewport is itself an imgui window, so WantCaptureMouse is
  // true whenever the cursor is over it and gating on it would stop mouse-bound game controls.
  if (input_glfw_button_from_imgui(combo->key) != -1 || input_is_pad_key(combo->key)) return false;

  // Only typing blocks keyboard binds. Deliberately not WantCaptureKeyboard, which is also true
  // whenever any widget is merely active, e.g. while dragging a snippet or scrubbing the ruler.
  return igGetIO_Nil()->WantTextInput;
}

static bool key_is_ctrl(ImGuiKey key) { return key == ImGuiKey_LeftCtrl || key == ImGuiKey_RightCtrl; }
static bool key_is_shift(ImGuiKey key) { return key == ImGuiKey_LeftShift || key == ImGuiKey_RightShift; }
static bool key_is_alt(ImGuiKey key) { return key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt; }

static bool combo_modifiers_match(const key_combo_t *combo) {
  // A bind whose key is itself a modifier implies that modifier is held: asking
  // for Shift and then rejecting the match because Shift is down is how a
  // modifier-only bind ends up never firing.
  const bool ctrl = combo->ctrl || key_is_ctrl(combo->key);
  const bool shift = combo->shift || key_is_shift(combo->key);
  const bool alt = combo->alt || key_is_alt(combo->key);
  return ctrl == input_ctrl_down() && alt == input_alt_down() && shift == input_shift_down();
}

// check if a key combination is pressed for single-press actions
bool is_key_combo_pressed(const key_combo_t *combo, bool repeat) {
  if (combo->key == ImGuiKey_None) return false;
  if (!combo_modifiers_match(combo) || combo_blocked_by_ui(combo)) return false;

  // A notch is a press, never a repeat.
  const int wheel = wheel_direction(combo->key);
  if (wheel) return input_wheel_notch() == wheel;

  int button = input_glfw_button_from_imgui(combo->key);
  if (button != -1) return input_mouse_pressed(button, repeat);
  if (input_is_pad_key(combo->key)) return input_pad_pressed(combo->key, repeat);

  return input_key_pressed(input_glfw_key_from_imgui(combo->key), repeat);
}

// Held, ignoring modifiers the bind did not ask for. Exact matching is right
// for a discrete shortcut, where Ctrl+S must not also fire S, but wrong for
// anything held continuously: a freecam's forward key has to keep working while
// sprint or descend, themselves modifiers, are held down.
static bool combo_modifiers_satisfied(const key_combo_t *combo) {
  if ((combo->ctrl || key_is_ctrl(combo->key)) && !input_ctrl_down()) return false;
  if ((combo->shift || key_is_shift(combo->key)) && !input_shift_down()) return false;
  if ((combo->alt || key_is_alt(combo->key)) && !input_alt_down()) return false;
  return true;
}

// The combo's own key, button or wheel notch, whatever modifiers are held.
static bool combo_key_down(const key_combo_t *combo) {
  if (combo->key == ImGuiKey_None || combo_blocked_by_ui(combo)) return false;

  // The wheel is held for the one frame of its notch.
  const int wheel = wheel_direction(combo->key);
  if (wheel) return input_wheel_notch() == wheel;

  int button = input_glfw_button_from_imgui(combo->key);
  if (button != -1) return input_mouse_down(button);
  if (input_is_pad_key(combo->key)) return input_pad_down(combo->key);

  return input_key_down(input_glfw_key_from_imgui(combo->key));
}

bool is_key_combo_held(const key_combo_t *combo) { return combo_modifiers_satisfied(combo) && combo_key_down(combo); }

// check if a key combination is held down
bool is_key_combo_down(const key_combo_t *combo) { return combo_modifiers_match(combo) && combo_key_down(combo); }

// The name a key is shown and saved under.
static const char *key_name(ImGuiKey key) {
  if (key == INPUT_KEY_WHEEL_UP) return "WheelUp";
  if (key == INPUT_KEY_WHEEL_DOWN) return "WheelDown";
  return igGetKeyName(key);
}

// This buffer is used by keybind_get_combo_string to avoid repeated allocations.
static char combo_string_buffer[128];
const char *keybind_get_combo_string(const key_combo_t *combo) {
  if (combo->key == ImGuiKey_None) {
    return "Not Bound";
  }

  combo_string_buffer[0] = '\0';
  if (combo->ctrl) strcat(combo_string_buffer, "Ctrl+");
  if (combo->alt) strcat(combo_string_buffer, "Alt+");
  if (combo->shift) strcat(combo_string_buffer, "Shift+");

  const char *name = key_name(combo->key);
  if (name) {
    strcat(combo_string_buffer, name);
  } else {
    strcat(combo_string_buffer, "Unknown");
  }
  return combo_string_buffer;
}

// Helper Functions

void keybinds_add(keybind_manager_t *kb, action_t action, key_combo_t combo) {
  if (kb->bind_count >= kb->bind_capacity) {
    kb->bind_capacity = kb->bind_capacity == 0 ? 16 : kb->bind_capacity * 2;
    kb->bindings = realloc(kb->bindings, sizeof(keybind_entry_t) * kb->bind_capacity);
  }
  kb->bindings[kb->bind_count].action_id = action;
  kb->bindings[kb->bind_count].combo = combo;
  kb->bindings[kb->bind_count].down_frame = INT_MIN;
  kb->bind_count++;
}

void keybinds_remove(keybind_manager_t *kb, int index) {
  if (index < 0 || index >= kb->bind_count) return;
  if (index < kb->bind_count - 1) {
    memmove(&kb->bindings[index], &kb->bindings[index + 1], (kb->bind_count - index - 1) * sizeof(keybind_entry_t));
  }
  kb->bind_count--;
}

void keybinds_clear_action(keybind_manager_t *kb, action_t action) {
  for (int i = kb->bind_count - 1; i >= 0; i--) {
    if (kb->bindings[i].action_id == action) {
      keybinds_remove(kb, i);
    }
  }
}

control_scheme_t keybinds_scheme(const keybind_manager_t *kb) { return kb->has_schemes ? kb->scheme : CONTROLS_NUDGE; }

// The action of the scheme in use that does the same as `action`, or `action` itself.
static action_t scheme_action(const keybind_manager_t *kb, action_t action) {
  static const struct {
    control_scheme_t scheme;
    action_t action, twin;
  } twins[] = {
      {CONTROLS_KEYBOARD, ACTION_PREV_FRAME, ACTION_KEYS_PREV_FRAME},
      {CONTROLS_KEYBOARD, ACTION_NEXT_FRAME, ACTION_KEYS_NEXT_FRAME},
      {CONTROLS_CONTROLLER, ACTION_PLAY_PAUSE, ACTION_PAD_PLAY_PAUSE},
      {CONTROLS_CONTROLLER, ACTION_REWIND_HOLD, ACTION_PAD_REWIND_HOLD},
      {CONTROLS_CONTROLLER, ACTION_PREV_FRAME, ACTION_PAD_PREV_FRAME},
      {CONTROLS_CONTROLLER, ACTION_NEXT_FRAME, ACTION_PAD_NEXT_FRAME},
      {CONTROLS_CONTROLLER, ACTION_SAVESTATE_SAVE, ACTION_PAD_SAVESTATE_SAVE},
      {CONTROLS_CONTROLLER, ACTION_SAVESTATE_LOAD, ACTION_PAD_SAVESTATE_LOAD},
      {CONTROLS_CONTROLLER, ACTION_INC_TPS, ACTION_PAD_INC_TPS},
      {CONTROLS_CONTROLLER, ACTION_DEC_TPS, ACTION_PAD_DEC_TPS},
  };
  static const struct {
    const char *suffix; // of the game control's identifier
    action_t twin;
  } game[] = {{"_throttle", ACTION_PAD_THROTTLE},
              {"_brake", ACTION_PAD_BRAKE},
              {"_ability_toggle", ACTION_PAD_ABILITY},
              {"_ability2_toggle", ACTION_PAD_ABILITY2}};
  const control_scheme_t scheme = keybinds_scheme(kb);
  if (scheme == CONTROLS_NUDGE) return action;
  for (size_t i = 0; i < sizeof(twins) / sizeof(twins[0]); ++i)
    if (twins[i].scheme == scheme && twins[i].action == action) return twins[i].twin;
  if (scheme != CONTROLS_CONTROLLER || action < ACTION_GAME_FIRST || (int)action >= ACTION_GAME_FIRST + kb->game_action_count) return action;
  const char *id = kb->action_infos[action].identifier;
  const size_t length = strlen(id);
  for (size_t i = 0; i < sizeof(game) / sizeof(game[0]); ++i) {
    const size_t n = strlen(game[i].suffix);
    if (length > n && strcmp(id + length - n, game[i].suffix) == 0) return game[i].twin;
  }
  return action;
}

bool keybinds_is_action_pressed(keybind_manager_t *kb, action_t action, bool repeat) {
  const action_t twin = scheme_action(kb, action);
  for (int i = 0; i < kb->bind_count; i++) {
    if (kb->bindings[i].action_id == action || kb->bindings[i].action_id == twin) {
      if (api_viewport_key_claimed((int)kb->bindings[i].combo.key)) continue; /* a plugin's, over the viewport */
      if (is_key_combo_pressed(&kb->bindings[i].combo, repeat)) return true;
    }
  }
  return false;
}

bool keybinds_is_action_held(keybind_manager_t *kb, action_t action) {
  for (int i = 0; i < kb->bind_count; i++) {
    if (kb->bindings[i].action_id == action) {
      if (is_key_combo_held(&kb->bindings[i].combo)) return true;
    }
  }
  return false;
}

bool keybinds_is_action_down(keybind_manager_t *kb, action_t action) {
  // A bind goes down with exactly its modifiers and then stays down for as long as its key is held,
  // whatever modifiers join: holding D to walk while pressing Alt+1 to switch tracks must not stop
  // the walk. That takes asking every frame; a bind not asked for a frame has to go down afresh.
  const int frame = igGetFrameCount();
  const action_t twin = scheme_action(kb, action);
  bool down = false;
  for (int i = 0; i < kb->bind_count; i++) {
    keybind_entry_t *bind = &kb->bindings[i];
    if (bind->action_id != action && bind->action_id != twin) continue;
    const bool was_down = bind->down_frame == frame || bind->down_frame == frame - 1;
    if (is_key_combo_down(&bind->combo) || (was_down && combo_key_down(&bind->combo))) {
      bind->down_frame = frame;
      down = true;
    }
  }
  return down;
}

bool keybinds_is_view_action_pressed(keybind_manager_t *kb, action_t action, bool repeat, bool hovered) {
  const bool widget_active = igIsAnyItemActive();
  for (int i = 0; i < kb->bind_count; i++) {
    const keybind_entry_t *bind = &kb->bindings[i];
    if (bind->action_id != action) continue;
    if (wheel_direction(bind->combo.key) ? !hovered : widget_active) continue;
    if (is_key_combo_pressed(&bind->combo, repeat)) return true;
  }
  return false;
}

double keybinds_free_scroll_y(ui_handler_t *ui) {
  const double scroll = input_scroll_y();
  if (scroll == 0.0) return 0.0;
  const keybind_manager_t *kb = &ui->keybinds;
  const ImGuiKey key = scroll > 0.0 ? INPUT_KEY_WHEEL_UP : INPUT_KEY_WHEEL_DOWN;
  for (int i = 0; i < kb->bind_count; i++) {
    const keybind_entry_t *bind = &kb->bindings[i];
    // Game controls are only read while recording, so otherwise they leave the wheel alone.
    if (bind->action_id >= ACTION_GAME_FIRST && !ui->timeline.recording) continue;
    if (bind->combo.key == key && combo_modifiers_match(&bind->combo) && !combo_blocked_by_ui(&bind->combo)) return 0.0;
  }
  return scroll;
}

int keybinds_get_count_for_action(keybind_manager_t *kb, action_t action) {
  int count = 0;
  for (int i = 0; i < kb->bind_count; i++) {
    if (kb->bindings[i].action_id == action) count++;
  }
  return count;
}

keybind_entry_t *keybinds_get_binding_for_action(keybind_manager_t *kb, action_t action, int n) {
  int count = 0;
  for (int i = 0; i < kb->bind_count; i++) {
    if (kb->bindings[i].action_id == action) {
      if (count == n) return &kb->bindings[i];
      count++;
    }
  }
  return NULL;
}

int keybinds_get_global_index_for_action(keybind_manager_t *kb, action_t action, int n) {
  int count = 0;
  for (int i = 0; i < kb->bind_count; i++) {
    if (kb->bindings[i].action_id == action) {
      if (count == n) return i;
      count++;
    }
  }
  return -1;
}

static void set_action_info(keybind_manager_t *kb, action_t action, const char *id, const char *name, const char *cat) {
  snprintf(kb->action_infos[action].identifier, sizeof(kb->action_infos[action].identifier), "%s", id ? id : "");
  snprintf(kb->action_infos[action].name, sizeof(kb->action_infos[action].name), "%s", name ? name : "");
  snprintf(kb->action_infos[action].category, sizeof(kb->action_infos[action].category), "%s", cat ? cat : "");
}

void keybinds_init(keybind_manager_t *manager) {
  memset(manager, 0, sizeof(keybind_manager_t));
  manager->action_count = ACTION_ENGINE_COUNT;
  manager->scheme = CONTROLS_KEYBOARD;

  // Initialize Action Infos
  set_action_info(manager, ACTION_PLAY_PAUSE, "play_pause", "Play/Pause", "Playback");
  set_action_info(manager, ACTION_REWIND_HOLD, "rewind_hold", "Rewind (Hold)", "Playback");
  set_action_info(manager, ACTION_PREV_FRAME, "prev_frame", "Previous Frame", "Playback");
  set_action_info(manager, ACTION_NEXT_FRAME, "next_frame", "Next Frame", "Playback");
  set_action_info(manager, ACTION_INC_TPS, "inc_tps", "Increase TPS", "Playback");
  set_action_info(manager, ACTION_DEC_TPS, "dec_tps", "Decrease TPS", "Playback");

  set_action_info(manager, ACTION_SELECT_ALL, "select_all", "Select all Snippets", "Timeline");
  set_action_info(manager, ACTION_DELETE_SNIPPET, "delete_snippet", "Delete Snippet", "Timeline");
  set_action_info(manager, ACTION_SPLIT_SNIPPET, "split_snippet", "Split Snippet", "Timeline");
  set_action_info(manager, ACTION_MERGE_SNIPPETS, "merge_snippets", "Merge Snippets", "Timeline");
  set_action_info(manager, ACTION_TOGGLE_SNIPPET_ACTIVE, "toggle_snippet_active", "Toggle Snippet Active", "Timeline");

  set_action_info(manager, ACTION_TOGGLE_FULLSCREEN, "toggle_fullscreen", "Toggle Fullscreen", "General");
  set_action_info(manager, ACTION_UNDO, "undo", "Undo", "General");
  set_action_info(manager, ACTION_REDO, "redo", "Redo", "General");
  set_action_info(manager, ACTION_SAVE_PROJECT, "save_project", "Quick Save Project", "General");
  set_action_info(manager, ACTION_OPEN_PROJECT, "open_project", "Open Project", "General");
  set_action_info(manager, ACTION_SAVE_PROJECT_AS, "save_project_as", "Save Project As", "General");
  set_action_info(manager, ACTION_OPEN_CONTROLS, "open_controls", "Open Controls", "General");

  set_action_info(manager, ACTION_TRIM_SNIPPET, "trim_snippet", "Trim Recording", "Recording");
  set_action_info(manager, ACTION_TRIM_CONTROLLED, "trim_controlled", "Trim Controlled Player's Recording", "Recording");
  set_action_info(manager, ACTION_CANCEL_RECORDING, "cancel_recording", "Cancel Recording", "Recording");
  // Listed with the game's linked inputs by keybinds_bind_game, and not at all for a game without
  // them, where it does nothing.
  set_action_info(manager, ACTION_TOGGLE_LINKED_COPY, "toggle_linked_copy", "Toggle Linked Input Copy", "");
  set_action_info(manager, ACTION_ENABLE_LINKED_COPY, "enable_linked_copy", "Enable Linked Input Copy", "");
  set_action_info(manager, ACTION_DISABLE_LINKED_COPY, "disable_linked_copy", "Disable Linked Input Copy", "");
  set_action_info(manager, ACTION_RELEASE_LINKED_KEYS, "reset_linked_inputs", "Reset Linked Inputs", "");
  // Listed under Recording by keybinds_bind_game for a game with savestates, and not at all otherwise.
  set_action_info(manager, ACTION_SAVESTATE_SAVE, "savestate_save", "Savestate", "");
  set_action_info(manager, ACTION_SAVESTATE_LOAD, "savestate_load", "Load Savestate", "");
  set_action_info(manager, ACTION_ZOOM_IN, "zoom_in", "Zoom in", "Camera");
  set_action_info(manager, ACTION_ZOOM_OUT, "zoom_out", "Zoom out", "Camera");
  set_action_info(manager, ACTION_CYCLE_CAMERA_MODE, "cycle_camera_mode", "Cycle Camera Mode", "Camera");
  set_action_info(manager, ACTION_FREECAM_FORWARD, "freecam_forward", "Freecam forward", "Camera");
  set_action_info(manager, ACTION_FREECAM_BACK, "freecam_back", "Freecam back", "Camera");
  set_action_info(manager, ACTION_FREECAM_LEFT, "freecam_left", "Freecam left", "Camera");
  set_action_info(manager, ACTION_FREECAM_RIGHT, "freecam_right", "Freecam right", "Camera");
  set_action_info(manager, ACTION_FREECAM_UP, "freecam_up", "Freecam up", "Camera");
  set_action_info(manager, ACTION_FREECAM_DOWN, "freecam_down", "Freecam down", "Camera");
  set_action_info(manager, ACTION_FREECAM_FAST, "freecam_fast", "Freecam sprint", "Camera");
  set_action_info(manager, ACTION_CAMERA_INSERT_KEY, "camera_insert_key", "Key current view", "Camera Timeline");
  set_action_info(manager, ACTION_CAMERA_DELETE_KEY, "camera_delete_key", "Delete key at playhead", "Camera Timeline");
  set_action_info(manager, ACTION_CAMERA_LOOK_THROUGH, "camera_look_through", "Look through camera", "Camera Timeline");
  set_action_info(manager, ACTION_CAMERA_PREV_KEY, "camera_prev_key", "Previous camera key", "Camera Timeline");
  set_action_info(manager, ACTION_CAMERA_NEXT_KEY, "camera_next_key", "Next camera key", "Camera Timeline");
  set_action_info(manager, ACTION_CAMERA_EASY_EASE, "camera_easy_ease", "Easy ease selected key", "Camera Timeline");

  set_action_info(manager, ACTION_SWITCH_TRACK_1, "switch_track_1", "Switch to Track 1", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_2, "switch_track_2", "Switch to Track 2", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_3, "switch_track_3", "Switch to Track 3", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_4, "switch_track_4", "Switch to Track 4", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_5, "switch_track_5", "Switch to Track 5", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_6, "switch_track_6", "Switch to Track 6", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_7, "switch_track_7", "Switch to Track 7", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_8, "switch_track_8", "Switch to Track 8", "Tracks");
  set_action_info(manager, ACTION_SWITCH_TRACK_9, "switch_track_9", "Switch to Track 9", "Tracks");
  set_action_info(manager, ACTION_CYCLE_TRACK_UP, "cycle_track_up", "Cycle Track Up", "Tracks");
  set_action_info(manager, ACTION_CYCLE_TRACK_DOWN, "cycle_track_down", "Cycle Track Down", "Tracks");

  // Listed by render_scheme_section() instead of in a section of their own.
  static const struct {
    action_t action;
    const char *id, *name;
    ImGuiKey key;
  } scheme_actions[] = {
      {ACTION_KEYS_TILT_LEFT, "keys_tilt_left", "Tilt left", ImGuiKey_LeftArrow},
      {ACTION_KEYS_TILT_RIGHT, "keys_tilt_right", "Tilt right", ImGuiKey_RightArrow},
      {ACTION_KEYS_PREV_FRAME, "keys_prev_frame", "Previous Frame", ImGuiKey_Comma},
      {ACTION_KEYS_NEXT_FRAME, "keys_next_frame", "Next Frame", ImGuiKey_Period},
      {ACTION_PAD_THROTTLE, "pad_throttle", "Throttle", ImGuiKey_GamepadR2},
      {ACTION_PAD_BRAKE, "pad_brake", "Brake", ImGuiKey_GamepadL2},
      {ACTION_PAD_PLAY_PAUSE, "pad_play_pause", "Play/Pause", ImGuiKey_GamepadFaceDown},
      {ACTION_PAD_REWIND_HOLD, "pad_rewind_hold", "Rewind (Hold)", ImGuiKey_GamepadFaceRight},
      {ACTION_PAD_PREV_FRAME, "pad_prev_frame", "Previous Frame", ImGuiKey_GamepadL1},
      {ACTION_PAD_NEXT_FRAME, "pad_next_frame", "Next Frame", ImGuiKey_GamepadR1},
      {ACTION_PAD_SAVESTATE_SAVE, "pad_savestate_save", "Savestate", ImGuiKey_GamepadFaceLeft},
      {ACTION_PAD_SAVESTATE_LOAD, "pad_savestate_load", "Load Savestate", ImGuiKey_GamepadFaceUp},
      {ACTION_PAD_INC_TPS, "pad_inc_tps", "Increase TPS", ImGuiKey_GamepadDpadUp},
      {ACTION_PAD_DEC_TPS, "pad_dec_tps", "Decrease TPS", ImGuiKey_GamepadDpadDown},
      {ACTION_PAD_RECORD, "pad_record", "Start/Stop Recording", ImGuiKey_GamepadStart},
      {ACTION_PAD_ABILITY, "pad_ability", "Ability toggle", ImGuiKey_GamepadDpadLeft},
      {ACTION_PAD_ABILITY2, "pad_ability2", "Ability 2 toggle", ImGuiKey_GamepadDpadRight},
  };
  for (size_t i = 0; i < sizeof(scheme_actions) / sizeof(scheme_actions[0]); ++i) {
    set_action_info(manager, scheme_actions[i].action, scheme_actions[i].id, scheme_actions[i].name, "");
    keybinds_add(manager, scheme_actions[i].action, (key_combo_t){scheme_actions[i].key, false, false, false});
  }

  // Default Bindings
  keybinds_add(manager, ACTION_PLAY_PAUSE, (key_combo_t){ImGuiKey_X, false, false, false});
  keybinds_add(manager, ACTION_REWIND_HOLD, (key_combo_t){ImGuiKey_C, false, false, false});
  keybinds_add(manager, ACTION_PREV_FRAME, (key_combo_t){ImGuiKey_MouseX1, false, false, false});
  keybinds_add(manager, ACTION_PREV_FRAME, (key_combo_t){ImGuiKey_LeftArrow, false, false, false});
  keybinds_add(manager, ACTION_NEXT_FRAME, (key_combo_t){ImGuiKey_MouseX2, false, false, false});
  keybinds_add(manager, ACTION_NEXT_FRAME, (key_combo_t){ImGuiKey_RightArrow, false, false, false});
  keybinds_add(manager, ACTION_INC_TPS, (key_combo_t){ImGuiKey_UpArrow, false, false, false});
  keybinds_add(manager, ACTION_DEC_TPS, (key_combo_t){ImGuiKey_DownArrow, false, false, false});

  keybinds_add(manager, ACTION_SELECT_ALL, (key_combo_t){ImGuiKey_A, true, false, false});
  keybinds_add(manager, ACTION_DELETE_SNIPPET, (key_combo_t){ImGuiKey_Delete, false, false, false});
  keybinds_add(manager, ACTION_SPLIT_SNIPPET, (key_combo_t){ImGuiKey_R, true, false, false});
  keybinds_add(manager, ACTION_MERGE_SNIPPETS, (key_combo_t){ImGuiKey_M, true, false, false});

  keybinds_add(manager, ACTION_TOGGLE_FULLSCREEN, (key_combo_t){ImGuiKey_F11, false, false, false});
  keybinds_add(manager, ACTION_UNDO, (key_combo_t){ImGuiKey_Z, true, false, false});
  keybinds_add(manager, ACTION_REDO, (key_combo_t){ImGuiKey_Y, true, false, false});
  keybinds_add(manager, ACTION_SAVE_PROJECT, (key_combo_t){ImGuiKey_S, true, false, false});
  keybinds_add(manager, ACTION_OPEN_PROJECT, (key_combo_t){ImGuiKey_O, true, false, false});
  keybinds_add(manager, ACTION_SAVE_PROJECT_AS, (key_combo_t){ImGuiKey_S, true, false, true});
  keybinds_add(manager, ACTION_OPEN_CONTROLS, (key_combo_t){ImGuiKey_Comma, true, false, false});

  keybinds_add(manager, ACTION_TRIM_SNIPPET, (key_combo_t){ImGuiKey_F, false, false, false});
  keybinds_add(manager, ACTION_TRIM_CONTROLLED, (key_combo_t){ImGuiKey_F, true, false, false});
  keybinds_add(manager, ACTION_CANCEL_RECORDING, (key_combo_t){ImGuiKey_F4, false, false, false});
  keybinds_add(manager, ACTION_TOGGLE_LINKED_COPY, (key_combo_t){ImGuiKey_R, false, false, false});
  keybinds_add(manager, ACTION_RELEASE_LINKED_KEYS, (key_combo_t){ImGuiKey_R, false, false, true});
  // The mouse's side buttons, which Previous/Next Frame also have by default: for a game with
  // savestates the savestate wins (see keybinds_process_inputs).
  keybinds_add(manager, ACTION_SAVESTATE_SAVE, (key_combo_t){ImGuiKey_MouseX2, false, false, false});
  keybinds_add(manager, ACTION_SAVESTATE_LOAD, (key_combo_t){ImGuiKey_MouseX1, false, false, false});
  keybinds_add(manager, ACTION_ZOOM_IN, (key_combo_t){ImGuiKey_Equal, false, false, false});
  keybinds_add(manager, ACTION_ZOOM_IN, (key_combo_t){INPUT_KEY_WHEEL_UP, false, false, false});
  keybinds_add(manager, ACTION_ZOOM_OUT, (key_combo_t){ImGuiKey_Minus, false, false, false});
  keybinds_add(manager, ACTION_ZOOM_OUT, (key_combo_t){INPUT_KEY_WHEEL_DOWN, false, false, false});
  keybinds_add(manager, ACTION_CYCLE_CAMERA_MODE, (key_combo_t){ImGuiKey_V, false, false, false});
  keybinds_add(manager, ACTION_FREECAM_FORWARD, (key_combo_t){ImGuiKey_W, false, false, false});
  keybinds_add(manager, ACTION_FREECAM_BACK, (key_combo_t){ImGuiKey_S, false, false, false});
  keybinds_add(manager, ACTION_FREECAM_LEFT, (key_combo_t){ImGuiKey_A, false, false, false});
  keybinds_add(manager, ACTION_FREECAM_RIGHT, (key_combo_t){ImGuiKey_D, false, false, false});
  // Two defaults each for up and down: the pair a flying camera usually uses,
  // and the pair a hand already on WASD can reach.
  keybinds_add(manager, ACTION_FREECAM_UP, (key_combo_t){ImGuiKey_Space, false, false, false});
  keybinds_add(manager, ACTION_FREECAM_DOWN, (key_combo_t){ImGuiKey_LeftShift, false, false, false});
  keybinds_add(manager, ACTION_FREECAM_FAST, (key_combo_t){ImGuiKey_LeftCtrl, false, false, false});
  keybinds_add(manager, ACTION_CAMERA_INSERT_KEY, (key_combo_t){ImGuiKey_I, false, false, false});
  keybinds_add(manager, ACTION_CAMERA_DELETE_KEY, (key_combo_t){ImGuiKey_I, false, true, false});
  keybinds_add(manager, ACTION_CAMERA_LOOK_THROUGH, (key_combo_t){ImGuiKey_Keypad0, false, false, false});
  keybinds_add(manager, ACTION_CAMERA_PREV_KEY, (key_combo_t){ImGuiKey_LeftArrow, false, false, true});
  keybinds_add(manager, ACTION_CAMERA_NEXT_KEY, (key_combo_t){ImGuiKey_RightArrow, false, false, true});
  keybinds_add(manager, ACTION_CAMERA_EASY_EASE, (key_combo_t){ImGuiKey_F9, false, false, false});

  for (int i = 0; i < 9; ++i) {
    keybinds_add(manager, ACTION_SWITCH_TRACK_1 + i, (key_combo_t){ImGuiKey_1 + i, false, true, false});
  }

  // default track cycling binds (both PageUp/Down and Alt+Up/Down)
  keybinds_add(manager, ACTION_CYCLE_TRACK_UP, (key_combo_t){ImGuiKey_PageUp, false, false, false});
  keybinds_add(manager, ACTION_CYCLE_TRACK_UP, (key_combo_t){ImGuiKey_UpArrow, false, true, false});
  keybinds_add(manager, ACTION_CYCLE_TRACK_DOWN, (key_combo_t){ImGuiKey_PageDown, false, false, false});
  keybinds_add(manager, ACTION_CYCLE_TRACK_DOWN, (key_combo_t){ImGuiKey_DownArrow, false, true, false});
}

bool keybinds_parse_combo(const char *text, key_combo_t *out) {
  if (!text || !out) return false;
  *out = (key_combo_t){.key = ImGuiKey_None};
  char buffer[128];
  snprintf(buffer, sizeof(buffer), "%s", text);
  for (char *part = strtok(buffer, "+"); part; part = strtok(NULL, "+")) {
    if (strcmp(part, "Ctrl") == 0) out->ctrl = true;
    else if (strcmp(part, "Alt") == 0) out->alt = true;
    else if (strcmp(part, "Shift") == 0) out->shift = true;
    else {
      // The wheel keys follow right after imgui's named keys.
      for (ImGuiKey key = ImGuiKey_NamedKey_BEGIN; key <= INPUT_KEY_WHEEL_DOWN; ++key) {
        const char *name = key_name(key);
        if (name && strcmp(name, part) == 0) {
          out->key = key;
          break;
        }
      }
    }
  }
  return out->key != ImGuiKey_None;
}

action_t keybinds_game_action(unsigned control_index) { return (action_t)(ACTION_GAME_FIRST + control_index); }
action_t keybinds_linked_game_action(unsigned control_index) { return (action_t)(ACTION_LINKED_GAME_FIRST + control_index); }
action_t keybinds_linked_extra_action(unsigned action_index) { return (action_t)(ACTION_LINKED_EXTRA_FIRST + action_index); }

static void add_default_bindings(keybind_manager_t *manager, action_t action, const char *defaults) {
  while (defaults && *defaults) {
    const char *separator = strchr(defaults, '|');
    size_t length = separator ? (size_t)(separator - defaults) : strlen(defaults);
    char text[128];
    if (length >= sizeof(text)) length = sizeof(text) - 1;
    memcpy(text, defaults, length);
    text[length] = '\0';

    key_combo_t combo;
    if (keybinds_parse_combo(text, &combo)) keybinds_add(manager, action, combo);
    if (!separator) break;
    defaults = separator + 1;
  }
}

void keybinds_bind_game(keybind_manager_t *manager, const game_host_t *host) {
  if (!manager) return;
  for (int action = ACTION_GAME_FIRST; action < ACTION_COUNT; ++action) {
    keybinds_clear_action(manager, (action_t)action);
    memset(&manager->action_infos[action], 0, sizeof(manager->action_infos[action]));
  }
  manager->game_action_count = 0;
  manager->has_schemes = false;
  manager->linked_action_count = 0;
  manager->action_count = ACTION_ENGINE_COUNT;
  static const action_t linked_engine_actions[] = {ACTION_TOGGLE_LINKED_COPY, ACTION_ENABLE_LINKED_COPY,
                                                   ACTION_DISABLE_LINKED_COPY, ACTION_RELEASE_LINKED_KEYS};
  for (size_t i = 0; i < sizeof(linked_engine_actions) / sizeof(linked_engine_actions[0]); ++i)
    manager->action_infos[linked_engine_actions[i]].category[0] = '\0';
  manager->action_infos[ACTION_SAVESTATE_SAVE].category[0] = '\0';
  manager->action_infos[ACTION_SAVESTATE_LOAD].category[0] = '\0';
  if (!host || !game_host_ready(host)) return;
  if (game_has_cap(host, FT_CAP_SAVESTATES)) {
    snprintf(manager->action_infos[ACTION_SAVESTATE_SAVE].category, sizeof(manager->action_infos[0].category), "Recording");
    snprintf(manager->action_infos[ACTION_SAVESTATE_LOAD].category, sizeof(manager->action_infos[0].category), "Recording");
  }

  const ft_input_schema *schema = game_input_schema(host);
  if (!schema || !schema->controls) return;
  for (uint32_t i = 0; i < schema->field_count; ++i)
    if (schema->fields[i].flags & FT_INPUT_FLAG_RECORDING_MOUSE_X) manager->has_schemes = true;
  unsigned count = schema->control_count;
  if (count > (unsigned)(ACTION_COUNT - ACTION_GAME_FIRST)) count = ACTION_COUNT - ACTION_GAME_FIRST;
  for (unsigned i = 0; i < count; ++i) {
    const ft_input_control *control = &schema->controls[i];
    action_t action = keybinds_game_action(i);
    char identifier[96];
    snprintf(identifier, sizeof(identifier), "game_%s_%s", game_host_settings_id(host), control->id);
    set_action_info(manager, action, identifier, control->display_name,
                    control->category && *control->category ? control->category : host->module->info.display_name);
    add_default_bindings(manager, action, control->default_binding);
  }
  manager->game_action_count = (int)count;
  manager->action_count = ACTION_GAME_FIRST + (int)count;

  if (!game_has_cap(host, FT_CAP_LINKED_INPUTS)) return;

  char category[64];
  snprintf(category, sizeof(category), "%s Linked Inputs", host->module->info.display_name);
  for (size_t i = 0; i < sizeof(linked_engine_actions) / sizeof(linked_engine_actions[0]); ++i)
    snprintf(manager->action_infos[linked_engine_actions[i]].category, sizeof(manager->action_infos[0].category), "%s", category);

  for (unsigned i = 0; i < count; ++i) {
    const ft_input_control *control = &schema->controls[i];
    const action_t action = keybinds_linked_game_action(i);
    char identifier[96];
    char name[64];
    snprintf(identifier, sizeof(identifier), "game_%s_linked_%s", game_host_settings_id(host), control->id);
    snprintf(name, sizeof(name), "Linked: %s", control->display_name);
    set_action_info(manager, action, identifier, name, category);
    add_default_bindings(manager, action, control->linked_default_binding);
  }

  unsigned linked_count = host->module->linked_action_count;
  if (linked_count > 64) linked_count = 64;
  for (unsigned i = 0; i < linked_count; ++i) {
    const ft_linked_action *desc = &host->module->linked_actions[i];
    const action_t action = keybinds_linked_extra_action(i);
    char identifier[96];
    snprintf(identifier, sizeof(identifier), "game_%s_linked_%s", game_host_settings_id(host), desc->id);
    set_action_info(manager, action, identifier, desc->display_name, category);
    add_default_bindings(manager, action, desc->default_binding);
  }
  manager->linked_action_count = (int)linked_count;
  manager->action_count = ACTION_LINKED_EXTRA_FIRST + (int)linked_count;
}

void keybinds_cleanup(keybind_manager_t *manager) {
  if (!manager) return;
  free(manager->bindings);
  manager->bindings = NULL;
  manager->bind_count = 0;
  manager->bind_capacity = 0;
}

static bool combo_bound_to(const keybind_manager_t *kb, const key_combo_t *combo, action_t action) {
  for (int i = 0; i < kb->bind_count; ++i) {
    const key_combo_t *other = &kb->bindings[i].combo;
    if (kb->bindings[i].action_id == action && other->key == combo->key && other->ctrl == combo->ctrl &&
        other->alt == combo->alt && other->shift == combo->shift)
      return true;
  }
  return false;
}

// Previous/Next Frame, but not through a combo a savestate also has (by default both have the
// mouse's side buttons): for a game with savestates the savestate wins. The same goes for the keys that
// tilt while recording.
static bool frame_step_pressed(ui_handler_t *ui, action_t action) {
  keybind_manager_t *kb = &ui->keybinds;
  const bool savestates = game_has_cap(&ui->gfx_handler->game_host, FT_CAP_SAVESTATES);
  const bool tilt_keys = ui->timeline.recording && keybinds_scheme(kb) == CONTROLS_KEYBOARD;
  const action_t twin = scheme_action(kb, action);
  for (int i = 0; i < kb->bind_count; ++i) {
    const keybind_entry_t *bind = &kb->bindings[i];
    if (bind->action_id != action && bind->action_id != twin) continue;
    if (tilt_keys && (combo_bound_to(kb, &bind->combo, ACTION_KEYS_TILT_LEFT) || combo_bound_to(kb, &bind->combo, ACTION_KEYS_TILT_RIGHT)))
      continue;
    if (savestates && (combo_bound_to(kb, &bind->combo, ACTION_SAVESTATE_SAVE) || combo_bound_to(kb, &bind->combo, ACTION_SAVESTATE_LOAD)))
      continue;
    if (is_key_combo_pressed(&bind->combo, true)) return true;
  }
  return false;
}

void keybinds_process_inputs(ui_handler_t *ui) {
  if (igIsAnyItemActive()) return;

  timeline_state_t *ts = &ui->timeline;
  keybind_manager_t *kb = &ui->keybinds;
  undo_command_t *cmd = NULL;

  // While the Camera tab owns the clock, the transport keys drive it instead.
  const bool camera_clock = camera_editor_process_keys(ui);

  if (!camera_clock && keybinds_is_action_pressed(kb, ACTION_PLAY_PAUSE, false)) {
    ts->is_playing ^= 1;
    if (ts->is_playing) {
      ts->last_update_time = igGetTime() - (1.f / ts->playback_speed);
    }
  }

  for (int i = 0; i < 9; i++) {
    if (keybinds_is_action_pressed(kb, ACTION_SWITCH_TRACK_1 + i, false)) {
      int new_index = imin(i, ts->player_track_count - 1);
      if (ts->recording && ts->selected_player_track_index != new_index) {
        timeline_switch_recording_target(ts, new_index);
      }
      interaction_select_track(ts, new_index);
      break;
    }
  }

  if (keybinds_is_action_pressed(kb, ACTION_CYCLE_TRACK_UP, false)) {
    if (ts->player_track_count > 0) {
      int cur = ts->selected_player_track_index;
      if (cur < 0) cur = 0;
      int new_index = cur - 1;
      if (new_index < 0) {
        new_index = ts->player_track_count - 1;
      }
      if (ts->recording && ts->selected_player_track_index != new_index) {
        timeline_switch_recording_target(ts, new_index);
      }
      interaction_select_track(ts, new_index);
    }
  }
  if (keybinds_is_action_pressed(kb, ACTION_CYCLE_TRACK_DOWN, false)) {
    if (ts->player_track_count > 0) {
      int cur = ts->selected_player_track_index;
      if (cur < 0) cur = 0;
      int new_index = cur + 1;
      if (new_index >= ts->player_track_count) {
        new_index = 0;
      }
      if (ts->recording && ts->selected_player_track_index != new_index) {
        timeline_switch_recording_target(ts, new_index);
      }
      interaction_select_track(ts, new_index);
    }
  }

  if (!camera_clock && frame_step_pressed(ui, ACTION_PREV_FRAME)) {
    ts->is_playing = false;
    interaction_update_mouse(ts);
    model_advance_tick(ts, -1);
  }
  if (!camera_clock && frame_step_pressed(ui, ACTION_NEXT_FRAME)) {
    ts->is_playing = false;
    interaction_apply_linked_inputs(ui);
    interaction_update_mouse(ts);
    model_advance_tick(ts, 1);
    // Pull the world for the new tick so the game gets a chance to run its
    // own per-tick effects before the frame is drawn.
    model_world_at_tick(ts, ts->current_tick);
  }
  // Recording runs off the same tick rate, so the speed keys stay live there too.
  if (keybinds_is_action_pressed(kb, ACTION_INC_TPS, true)) {
    ts->gui_playback_speed = imin(ts->gui_playback_speed + 1, model_max_playback_speed(ts));
  }
  if (keybinds_is_action_pressed(kb, ACTION_DEC_TPS, true)) {
    ts->gui_playback_speed = imax(ts->gui_playback_speed - 1, 1);
  }
  if (game_has_cap(&ui->gfx_handler->game_host, FT_CAP_LINKED_INPUTS)) {
    if (keybinds_is_action_pressed(kb, ACTION_TOGGLE_LINKED_COPY, false)) ts->linked_copy_input ^= 1;
    if (keybinds_is_action_pressed(kb, ACTION_ENABLE_LINKED_COPY, false)) ts->linked_copy_input = true;
    if (keybinds_is_action_pressed(kb, ACTION_DISABLE_LINKED_COPY, false)) ts->linked_copy_input = false;
  }
  if (keybinds_is_action_pressed(kb, ACTION_RELEASE_LINKED_KEYS, false)) interaction_release_linked_keys(ts);

  if (keybinds_is_action_pressed(kb, ACTION_CYCLE_CAMERA_MODE, false)) ui_cycle_camera_mode(ui);

  // Savestates work while recording too: loading one is how a run is retried from a point.
  if (!camera_clock && game_has_cap(&ui->gfx_handler->game_host, FT_CAP_SAVESTATES)) {
    if (keybinds_is_action_pressed(kb, ACTION_SAVESTATE_SAVE, false)) interaction_save_state(ts);
    if (keybinds_is_action_pressed(kb, ACTION_SAVESTATE_LOAD, false)) interaction_load_state(ts);
  }

  if (!camera_clock && keybinds_scheme(kb) == CONTROLS_CONTROLLER && keybinds_is_action_pressed(kb, ACTION_PAD_RECORD, false)) {
    if (ts->recording) ts->is_playing = false;
    interaction_toggle_recording(ts);
  }

  if (ts->recording) return;

  // The snippet editor reuses these keys for its own tick selection.
  const bool snippet_editor_keys = ui->snippet_editor_focused;
  if (!camera_clock && !snippet_editor_keys && keybinds_is_action_pressed(kb, ACTION_SELECT_ALL, false)) {
    interaction_clear_selection(ts);
    ts->active_snippet_id = -1;
    for (int i = 0; i < ts->player_track_count; i++) {
      for (int j = 0; j < ts->player_tracks[i].snippet_count; j++) {
        interaction_add_snippet_to_selection(ts, ts->player_tracks[i].snippets[j].id);
      }
    }
  }
  // Snippet edits act on a selection the Camera tab hides.
  if (!camera_clock) {
    if (!snippet_editor_keys && keybinds_is_action_pressed(kb, ACTION_DELETE_SNIPPET, false)) cmd = commands_create_delete_selected(ui);
    if (keybinds_is_action_pressed(kb, ACTION_SPLIT_SNIPPET, false)) cmd = commands_create_split_selected(ui);
    if (keybinds_is_action_pressed(kb, ACTION_MERGE_SNIPPETS, false)) cmd = commands_create_merge_selected(ui);
    if (keybinds_is_action_pressed(kb, ACTION_TOGGLE_SNIPPET_ACTIVE, false))
      cmd = commands_create_toggle_selected_snippets_active(ui);
  }

  if (keybinds_is_action_pressed(kb, ACTION_TOGGLE_FULLSCREEN, false)) {
    gfx_toggle_fullscreen(ui->gfx_handler);
  }

  if (keybinds_is_action_pressed(kb, ACTION_UNDO, false)) undo_manager_undo(&ui->undo_manager, ts);
  if (keybinds_is_action_pressed(kb, ACTION_REDO, false)) undo_manager_redo(&ui->undo_manager, ts);
  if (keybinds_is_action_pressed(kb, ACTION_SAVE_PROJECT, false)) ui_quick_save(ui);
  if (keybinds_is_action_pressed(kb, ACTION_SAVE_PROJECT_AS, false)) ui_save_project_as(ui);
  if (keybinds_is_action_pressed(kb, ACTION_OPEN_PROJECT, false)) ui_request_open_project(ui, NULL);
  // (with the interface, which Tab may have taken down)
  if (keybinds_is_action_pressed(kb, ACTION_OPEN_CONTROLS, false)) ui->keybinds.show_settings_window = ui->show_ui = true;

  if (cmd) {
    undo_manager_register_command(&ui->undo_manager, cmd);
  }
}

// Check for perfect duplicates
static bool has_perfect_duplicate(keybind_manager_t *kb, action_t action, key_combo_t combo) {
  for (int i = 0; i < kb->bind_count; i++) {
    if (kb->bindings[i].action_id == action) {
      key_combo_t *other = &kb->bindings[i].combo;
      if (other->key == combo.key && other->ctrl == combo.ctrl && other->alt == combo.alt && other->shift == combo.shift) {
        return true;
      }
    }
  }
  return false;
}

// Render logic for a single action in the settings window
static void render_keybind_entry(ui_handler_t *ui, keybind_manager_t *manager, action_t action_id) {
  int count = keybinds_get_count_for_action(manager, action_id);
  float dpi_scale = gfx_get_ui_scale();

  // Show all existing bindings
  for (int i = 0; i < count; i++) {
    int global_idx = keybinds_get_global_index_for_action(manager, action_id, i);
    keybind_entry_t *binding = &manager->bindings[global_idx];

    igPushID_Int(action_id * 1000 + i);

    const char *button_label;
    if (manager->is_waiting_for_input && manager->action_to_rebind == action_id && manager->rebind_index == global_idx) {
      button_label = "[ waiting ]";
    } else {
      button_label = input_is_pad_key(binding->combo.key) ? input_pad_key_name(binding->combo.key) : keybind_get_combo_string(&binding->combo);
    }

    if (igButton(button_label, (ImVec2){120.0f * dpi_scale, 0})) {
      manager->is_waiting_for_input = true;
      manager->action_to_rebind = action_id;
      manager->rebind_index = global_idx;
    }

    igSameLine(0, 6.0f * dpi_scale);
    if (ui_icon_button(ui, ICON_FA_TRASH, (ImVec2){30.f * dpi_scale, 0})) {
      keybinds_remove(manager, global_idx);
      config_save(ui);
      // We removed an item, so we must stop iterating since indices shifted
      igPopID();
      break;
    }
    if (igIsItemHovered(0)) igSetTooltip("Remove keybind");

    // Only put on same line if not the last one, wrapping handled by table or layout
    igSameLine(0, 6.0f * dpi_scale);
    igPopID();
  }

  // "Add" button
  igPushID_Int(action_id * 1000 + 999);
  if (manager->is_waiting_for_input && manager->action_to_rebind == action_id && manager->rebind_index == -1) {
    if (igButton("[ press key ]", (ImVec2){100.0f * dpi_scale, 0})) {
      // Cancel add
      manager->is_waiting_for_input = false;
      manager->rebind_index = -2;
    }
  } else {
    if (igButton("+", (ImVec2){30.0f * dpi_scale, 0})) {
      manager->is_waiting_for_input = true;
      manager->action_to_rebind = action_id;
      manager->rebind_index = -1; // New binding
    }
  }
  igPopID();
}

// Sections are listed in the order of their first action. The engine's actions filed with the
// game's linked inputs head that section's rows but leave it after the game's own controls.
// The engine's linked-input actions join the game's linked inputs section rather than opening one.
static bool opens_section(int action) {
  return action != ACTION_TOGGLE_LINKED_COPY && action != ACTION_ENABLE_LINKED_COPY && action != ACTION_DISABLE_LINKED_COPY &&
         action != ACTION_RELEASE_LINKED_KEYS;
}

static bool begin_keybinds_table(void) {
  if (!igBeginTable("KeybindsTable", 2, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg, (ImVec2){0, 0}, 0)) return false;
  igTableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 0.0f, 0);
  igTableSetupColumn("Bindings", ImGuiTableColumnFlags_WidthStretch, 0.0f, 0);
  return true;
}

static void keybind_row(ui_handler_t *ui, action_t action) {
  igTableNextRow(0, 0);
  igTableSetColumnIndex(0);
  igAlignTextToFramePadding();
  igTextUnformatted(ui->keybinds.action_infos[action].name, NULL);
  igTableSetColumnIndex(1);
  render_keybind_entry(ui, &ui->keybinds, action);
}

// The game's own controls, first in the window: arrows pick the scheme and only its controls are listed.
// Returns the category it stands in for, or NULL for a game without schemes.
static const char *render_scheme_section(ui_handler_t *ui) {
  keybind_manager_t *manager = &ui->keybinds;
  const ft_input_schema *schema = game_input_schema(&ui->gfx_handler->game_host);
  const int mouse_field = engine_input_mouse_x_field();
  if (!manager->has_schemes || !schema || mouse_field < 0 || manager->game_action_count == 0) return NULL;
  const char *category = manager->action_infos[ACTION_GAME_FIRST].category;
  if (!igCollapsingHeader_TreeNodeFlags(category, ImGuiTreeNodeFlags_DefaultOpen)) return category;

  static const char *const names[CONTROLS_COUNT] = {"Keyboard", "Nudge", "Controller"};
  static const char *const tips[CONTROLS_COUNT] = {
      "Hold a key to tilt all the way; let go and the tilt is 0. The mouse can tilt too.",
      "Each press adds to the tilt and it stays there. The mouse can tilt too.",
      "The left stick tilts. The keyboard still works for everything else.",
  };
  const float scale = gfx_get_ui_scale(), width = 120.f * scale;
  int step = 0;
  if (igArrowButton("##scheme_prev", ImGuiDir_Left)) step = -1;
  igSameLine(0.f, 0.f);
  const char *name = names[manager->scheme];
  const float start = igGetCursorPosX();
  igSetCursorPosX(start + (width - igCalcTextSize(name, NULL, false, -1.f).x) * 0.5f);
  igAlignTextToFramePadding();
  igTextUnformatted(name, NULL);
  if (igIsItemHovered(0)) igSetTooltip("%s", tips[manager->scheme]);
  igSameLine(0.f, 0.f);
  igSetCursorPosX(start + width);
  if (igArrowButton("##scheme_next", ImGuiDir_Right)) step = 1;
  if (manager->scheme == CONTROLS_CONTROLLER && !input_pad_connected()) {
    igSameLine(0.f, 12.f * scale);
    igTextDisabled("No controller found");
  }
  if (step) {
    manager->scheme = (control_scheme_t)((manager->scheme + step + CONTROLS_COUNT) % CONTROLS_COUNT);
    ui->mouse_axis_synced = false;
    config_save(ui);
  }
  const control_scheme_t scheme = manager->scheme;

  if (scheme != CONTROLS_CONTROLLER) {
    if (igCheckbox("Tilt with the mouse while recording", &ui->mouse_axis_enabled)) config_save(ui);
    if (igIsItemHovered(0))
      igSetTooltip("Moving the mouse left tilts one way and right the other, from what it is when recording\n"
                   "starts. The mouse is captured while recording (Esc stops recording).");
    igBeginDisabled(!ui->mouse_axis_enabled);
    igSetNextItemWidth(width);
    if (igDragFloat("Mouse sensitivity", &ui->mouse_axis_sens, 0.05f, 0.1f, 200.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) config_save(ui);
    if (igIsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) igSetTooltip("Degrees of tilt per 100 pixels of mouse movement.");
    igEndDisabled();
  }

  if (!begin_keybinds_table()) return category;
  if (scheme == CONTROLS_CONTROLLER) {
    igTableNextRow(0, 0);
    igTableSetColumnIndex(0);
    igAlignTextToFramePadding();
    igTextUnformatted("Tilt", NULL);
    igTableSetColumnIndex(1);
    igAlignTextToFramePadding();
    igTextUnformatted("Left stick", NULL);
    for (int action = ACTION_PAD_THROTTLE; action <= ACTION_PAD_ABILITY2; ++action) keybind_row(ui, (action_t)action);
  } else {
    bool tilt_listed = false;
    for (int i = 0; i < manager->game_action_count; ++i) {
      if (scheme == CONTROLS_NUDGE || schema->controls[i].field != (uint32_t)mouse_field) {
        keybind_row(ui, keybinds_game_action((unsigned)i));
      } else if (!tilt_listed) {
        // (the held keys, in place of the game's nudges)
        tilt_listed = true;
        for (int action = ACTION_KEYS_TILT_LEFT; action <= ACTION_KEYS_NEXT_FRAME; ++action) keybind_row(ui, (action_t)action);
      }
    }
  }
  igEndTable();
  return category;
}

void keybinds_render_settings_window(ui_handler_t *ui) {
  keybind_manager_t *manager = &ui->keybinds;
  if (!manager->show_settings_window) return;

  const float initial_scale = gfx_get_ui_scale();
  igSetNextWindowSize((ImVec2){600.f * initial_scale, 500.f * initial_scale}, ImGuiCond_FirstUseEver);
  if (!igBegin("Controls", &manager->show_settings_window, 0)) {
    igEnd();
    return;
  }

  igSetNextWindowPos((ImVec2){igGetIO_Nil()->DisplaySize.x * 0.5f, igGetIO_Nil()->DisplaySize.y * 0.5f}, ImGuiCond_Appearing, (ImVec2){0.5f, 0.5f});
  if (manager->is_waiting_for_input) igOpenPopup_Str("RebindKeyPopup", ImGuiPopupFlags_AnyPopupLevel);

  if (igBeginPopupModal("RebindKeyPopup", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
    if (manager->rebind_index == -1) igText("Press keys to add binding for '%s'", manager->action_infos[manager->action_to_rebind].name);
    else igText("Press keys to replace binding for '%s'", manager->action_infos[manager->action_to_rebind].name);

    igSeparator();
    igText("Press ESC to cancel.");

    // Capture through GLFW as well, so what gets bound is exactly what the binds will later read.
    if (input_key_pressed(GLFW_KEY_ESCAPE, false)) {
      manager->is_waiting_for_input = false;
      igCloseCurrentPopup();
    } else {
      ImGuiKey key = input_capture_pressed_key();
      {
        if (key != ImGuiKey_None) {
          key_combo_t new_combo;
          new_combo.key = key;
          new_combo.ctrl = input_ctrl_down();
          new_combo.alt = input_alt_down();
          new_combo.shift = input_shift_down();
          // Binding a modifier on its own records it as the key, not as the
          // key and its own flag, which would read back as "Shift+Shift".
          if (key_is_ctrl(key)) new_combo.ctrl = false;
          if (key_is_shift(key)) new_combo.shift = false;
          if (key_is_alt(key)) new_combo.alt = false;

          // Check for perfect duplicate
          if (has_perfect_duplicate(manager, manager->action_to_rebind, new_combo)) {
            log_warn("Keybinds", "Duplicate binding added.");
          }

          if (manager->rebind_index == -1) {
            // Add new
            keybinds_add(manager, manager->action_to_rebind, new_combo);
          } else {
            // Replace
            manager->bindings[manager->rebind_index].combo = new_combo;
          }
          config_save(ui);

          manager->is_waiting_for_input = false;
          igCloseCurrentPopup();
        }
      }
    }
    igEndPopup();
  }

  igText("Click '+' to add a binding. Click trash icon to remove.");
  igSeparator();

  if (engine_input_cursor_field() >= 0 && igCollapsingHeader_TreeNodeFlags("Aim Settings", ImGuiTreeNodeFlags_DefaultOpen)) {
    if (igDragFloat("Sensitivity", &ui->mouse_sens, 0.5f, 1.0f, 1000.0f, "%.1f", 0)) config_save(ui);
    if (igDragFloat("Max Distance", &ui->mouse_max_distance, 1.0f, 0.0f, 2000.0f, "%.1f", 0)) config_save(ui);
  }

  const char *scheme_category = render_scheme_section(ui);

  for (int cat_idx = 0; cat_idx < manager->action_count; ++cat_idx) {
    const char *current_category = manager->action_infos[cat_idx].category;
    if (!*current_category || !opens_section(cat_idx)) continue;
    if (scheme_category && strcmp(current_category, scheme_category) == 0) continue;
    bool already_rendered = false;
    for (int previous = 0; previous < cat_idx; ++previous) {
      if (opens_section(previous) && strcmp(manager->action_infos[previous].category, current_category) == 0) already_rendered = true;
    }
    if (already_rendered) continue;

    ImGuiTreeNodeFlags flags = (strcmp(current_category, "Tracks") == 0) ? 0 : ImGuiTreeNodeFlags_DefaultOpen;

    if (igCollapsingHeader_TreeNodeFlags(current_category, flags)) {
      if (begin_keybinds_table()) {
        for (int i = 0; i < manager->action_count; i++)
          if (strcmp(manager->action_infos[i].category, current_category) == 0) keybind_row(ui, (action_t)i);
        igEndTable();
      }
    }
  }
  igEnd();
}
