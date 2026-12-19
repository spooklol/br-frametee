#ifndef API_IMPL_H
#define API_IMPL_H

#include "plugin_api.h"
#include <types.h>
#include <user_interface/user_interface.h>

tas_api_t api_init(ui_handler_t *ui_handler);
// A file dialog a plugin opened answers nobody: plugins are being unloaded.
void api_forget_file_dialog(void);
// Whether a plugin claimed `key` (an ImGuiKey) and the mouse is over the viewport: the editor's binds
// on it stay quiet then. See claim_viewport_keys.
bool api_viewport_key_claimed(int key);
// Gives back the keys `owner` (a plugin's library handle) claimed, when it unloads.
void api_release_viewport_keys(const void *owner);

#endif // API_IMPL_H
