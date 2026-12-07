#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <gtk/gtk.h>
#include <gio/gio.h>
#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <spawn.h>
#include <string.h>
#include <unistd.h>
#include "file_transfer.h"
#include "thumbnailer.h"

#define trout_window_width 1100
#define trout_window_height 760
#define trout_window_single_tab_count 1
#define trout_zoom_level_count 7
#define trout_zoom_level_last (trout_zoom_level_count - 1)
#define trout_zoom_level_initial 0
#define trout_zoom_level_step 1
#define trout_zoom_save_delay_milliseconds 5000
#define trout_directory_refresh_interval_milliseconds 1000
#define trout_action_appearance_context 1
#define trout_action_appearance_button 2
#define trout_action_type_directories 1
#define trout_action_type_files 2
#define trout_filename_max_width_chars 48
#define trout_icon_label_spacing 2
#define trout_icon_size_minimum 16
#define trout_typeahead_timeout_milliseconds 5000
#define trout_application_id "org.trout.file-manager"
#define trout_compact_css \
  "troutview { padding: 0; margin: 0; border: 0; }" \
  "troutview .trout_entry, troutview .trout_entry label { min-height: 0; min-width: 0; margin: 0; padding: 0; border-width: 0; }" \
  "troutview .trout_entry:selected { background-color: @theme_selected_bg_color; color: @theme_selected_fg_color; }" \
  "troutview .trout_focused { box-shadow: inset 0 0 0 1px @theme_selected_bg_color; }"

typedef struct trout_window trout_window;
typedef struct trout_tab trout_tab;
typedef struct trout_delete_confirmation trout_delete_confirmation;
typedef struct trout_clipboard_read trout_clipboard_read;
typedef struct trout_rename_dialog trout_rename_dialog;
typedef struct trout_preferences trout_preferences;
typedef struct trout_action trout_action;
typedef struct trout_transfer_request trout_transfer_request;
typedef struct trout_transfer_scheduler trout_transfer_scheduler;
typedef struct trout_transfer_prompt trout_transfer_prompt;
typedef struct trout_file_progress_update trout_file_progress_update;
typedef struct trout_directory_recovery trout_directory_recovery;
typedef struct trout_properties_result trout_properties_result;
typedef struct trout_properties_frame trout_properties_frame;
typedef struct trout_properties_request trout_properties_request;
typedef struct trout_create_dialog trout_create_dialog;
typedef struct trout_create_request trout_create_request;
typedef struct trout_free_space_query trout_free_space_query;

struct trout_preferences {
  guint zoom_level;
  guint sort_order;
  guint save_source_id;
  char *path;
  gboolean dirty;
};

struct trout_action {
  char *label;
  guint appearance;
  guint file_types;
  char **extensions;
  char **command;
  gboolean any_extension;
};

struct trout_window {
  GtkApplication *application;
  GtkWidget *window;
  GtkWidget *notebook;
  GtkWidget *location_box;
  GtkWidget *custom_action_box;
  guint custom_action_update_source_id;
  GtkWidget *hidden_button;
  GtkWidget *action_popover;
  GtkWidget *sort_buttons[trout_sort_order_count];
  gboolean updating_sort_menu;
  GtkWidget *transfer_dialog;
  GtkWidget *transfer_label;
  GtkWidget *transfer_error_label;
  GtkWidget *transfer_queue_scroller;
  GtkWidget *transfer_queue_list;
  GtkWidget *transfer_pause_button;
  GtkWidget *transfer_close_button;
  GQueue transfer_queue;
  gboolean transfer_queue_paused;
  gboolean transfer_had_failure;
  trout_transfer_scheduler *transfer_scheduler;
  GdkClipboard *clipboard;
  trout_thumbnailer *thumbnailer;
};

struct trout_tab {
  trout_window *window;
  GtkWidget *root;
  GFile *directory;
  GFileMonitor *directory_parent_monitor;
  GtkDirectoryList *directory_list;
  GListStore *display_list;
  GtkCustomFilter *filter;
  GtkFilterListModel *filtered_list;
  trout_directory_snapshot *directory_snapshot;
  GHashTable *selection_groups;
  GtkBitset *selection_summary_bits;
  GHashTable *applicable_actions;
  GtkMultiSelection *selection;
  GHashTable *directory_selection;
  GtkWidget *tab_label;
  GtkWidget *location_stack;
  GtkWidget *path_buttons;
  GtkWidget *location_entry;
  GFilenameCompleter *filename_completer;
  GtkWidget *scrolled_window;
  GtkWidget *grid;
  GtkWidget *status_label;
  GtkWidget *free_space_label;
  GtkWidget *properties_label;
  GtkWidget *context_popover;
  GFile *context_file;
  gboolean context_file_is_directory;
  guint zoom_level;
  guint icon_size;
  guint sort_order;
  double directory_scroll_horizontal;
  double directory_scroll_vertical;
  guint directory_refresh_source_id;
  gboolean directory_refresh_immediate;
  guint directory_generation;
  guint free_space_query_generation;
  guint properties_generation;
  GCancellable *properties_cancellable;
  guint typeahead_timeout_id;
  gboolean drag_started;
  gboolean selection_band_active;
  gboolean directory_recovery_pending;
  gboolean directory_dirty;
  gboolean directory_initialized;
  gboolean directory_transition;
  gboolean directory_scroll_pending;
  GString *typeahead_prefix;
  gboolean completion_has_suffix;
  gboolean completion_highlight;
  gboolean completion_suppressed;
  gint completion_suffix_start;
  guint completion_source_id;
};

struct trout_delete_confirmation {
  GtkWidget *owner_widget;
  GPtrArray *operations;
};

struct trout_transfer_prompt {
  GtkWidget *dialog;
  GFile *source;
  GFile *destination;
  GFile *source_root;
  GFile *destination_root;
  GFileType source_type;
  GFileType destination_type;
  goffset source_size;
  goffset destination_size;
  GMutex mutex;
  GCond condition;
  trout_file_collision_choice choice;
  trout_file_collision_choice apply_to_all;
  gboolean active;
  gboolean choice_ready;
};

struct trout_transfer_request {
  trout_window *window;
  trout_transfer_scheduler *scheduler;
  GtkWidget *window_widget;
  GPtrArray *operations;
  trout_file_transfer_access *access;
  trout_transfer_prompt collision;
  GCancellable *cancellable;
  GMutex pause_mutex;
  GCond pause_condition;
  trout_file_operation operation;
  gint references;
  GtkWidget *queue_row;
  GtkWidget *queue_label;
  GtkWidget *queue_progress;
  GtkWidget *queue_action_button;
  char *summary;
  gboolean paused;
  gboolean preparing;
  gboolean access_stale;
  gboolean queued;
  gboolean active;
  gboolean removed;
  char *current_name;
  double progress_fraction;
};

struct trout_transfer_scheduler {
  gint references;
  GQueue pending;
  GPtrArray *active;
  trout_transfer_request *collision_owner;
};

struct trout_file_progress_update {
  trout_transfer_request *request;
  char *name;
  goffset current_bytes;
  goffset total_bytes;
};

struct trout_clipboard_read {
  trout_window *window;
  GtkWidget *window_widget;
  GInputStream *stream;
  GByteArray *bytes;
  GFile *destination;
  GtkWidget *parent_widget;
};

struct trout_rename_dialog {
  GFile *source;
  GtkWidget *owner_widget;
  GtkWidget *entry;
};

struct trout_directory_recovery {
  GFile *directory;
  guint generation;
};

struct trout_properties_result {
  uint64_t size;
  gboolean incomplete;
};

struct trout_properties_frame {
  GFile *directory;
  GFileEnumerator *enumerator;
};

struct trout_properties_request {
  GPtrArray *files;
  guint selection_count;
  guint generation;
};

struct trout_create_dialog {
  trout_tab *tab;
  GFile *directory;
  GtkWidget *root;
  GtkWidget *entry;
  GtkWidget *message;
  GtkWidget *create_button;
  GtkWidget *cancel_button;
  gboolean create_directory;
  gboolean in_progress;
};

struct trout_create_request {
  GFile *target;
  gboolean create_directory;
};

struct trout_free_space_query {
  GtkWidget *root;
  GFile *directory;
  guint query_generation;
};

struct trout_action_process {
  GWeakRef root;
  guint directory_generation;
};

void trout_tab_activate_position(trout_tab *tab, guint position);
void trout_tab_update_location(trout_tab *tab);
void trout_tab_update_status(trout_tab *tab);
void trout_tab_update_free_space(trout_tab *tab);
void trout_tab_free_space_complete(GObject *source_object, GAsyncResult *result, gpointer user_data);
char *trout_format_size(uint64_t size, gboolean incomplete);
void trout_tab_clear_typeahead(trout_tab *tab);
void trout_tab_reset_typeahead_timeout(trout_tab *tab);
void trout_tab_select_typeahead_match(trout_tab *tab);
void trout_tab_set_directory(trout_tab *tab, GFile *directory);
void trout_tab_reload_directory(trout_tab *tab);
void trout_tab_update_directory_monitor(trout_tab *tab);
void trout_tab_directory_monitor_changed(GFileMonitor *monitor, GFile *file, GFile *other_file, GFileMonitorEvent event, gpointer user_data);
void trout_tab_recover_directory(trout_tab *tab);
void trout_tab_recover_directory_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable);
void trout_tab_recover_directory_done(GObject *source_object, GAsyncResult *result, gpointer user_data);
void trout_tab_edit_location(trout_tab *tab);
void trout_tab_complete_location(trout_tab *tab, gboolean highlight);
void trout_tab_schedule_location_completion(trout_tab *tab, gboolean highlight);
gboolean trout_tab_complete_location_idle(gpointer user_data);
void trout_tab_cancel_location_completion(trout_tab *tab);
void trout_window_update_custom_actions(trout_window *window);
void trout_window_apply_custom_actions(trout_window *window);
gboolean trout_window_update_custom_actions_idle(gpointer user_data);
void trout_window_destroy(gpointer user_data);
gboolean trout_action_matches_file(trout_action *action, GFileInfo *file_info);
gboolean trout_action_matches_selection(trout_action *action, trout_tab *tab);
void trout_action_activate(GtkButton *button, gpointer user_data);
void trout_action_child_exited(GPid process_id, gint wait_status, gpointer user_data);
GtkWidget *trout_action_make_button(trout_action *action, trout_window *window, GtkWidget *popover);
void trout_window_sort_toggled(GtkCheckButton *button, gpointer user_data);
void trout_window_update_sort_menu(trout_window *window, trout_tab *tab);
void trout_window_set_menu_item_label(GtkWidget *item, char *text);
void trout_tab_set_sort_order(trout_tab *tab, guint sort_order);
void trout_tab_save_directory_selection(trout_tab *tab);
void trout_tab_restore_directory_selection(trout_tab *tab);
void trout_tab_schedule_directory_refresh(trout_tab *tab);
void trout_tab_refresh_directory_after_rename(trout_tab *tab, GFile *source, GFile *destination);
void trout_tab_refresh_directory_now(trout_tab *tab);
gboolean trout_tab_refresh_directory_timeout(gpointer user_data);
void trout_window_add_tab(trout_window *window, GFile *directory);
GtkWidget *trout_window_create(GtkApplication *application, GFile *directory);
GtkWidget *trout_tab_create(trout_window *window, GFile *directory);
void trout_application_startup(GtkApplication *application, gpointer user_data);
void trout_application_shutdown(GApplication *application, gpointer user_data);
trout_preferences *trout_preferences_create(void);
void trout_preferences_destroy(gpointer user_data);
void trout_preferences_schedule_save(trout_preferences *preferences);
status_t trout_preferences_save(trout_preferences *preferences);
gboolean trout_preferences_save_timeout(gpointer user_data);
GPtrArray *trout_action_config_load(void);
GPtrArray *trout_action_config_parse(char *contents);
void trout_action_config_destroy(gpointer user_data);
void trout_action_destroy(gpointer user_data);
void trout_tab_on_path_clicked(GtkButton *button, gpointer user_data);
void trout_tab_on_edit_location(GtkButton *button, gpointer user_data);
void trout_tab_on_location_focus_leave(GtkEventControllerFocus *controller, gpointer user_data);
void trout_tab_on_location_changed(GtkEditable *editable, gpointer user_data);
void trout_tab_on_location_position_changed(GObject *object, GParamSpec *property, gpointer user_data);
void trout_tab_on_completion_data(GFilenameCompleter *completer, gpointer user_data);
void trout_tab_on_entry_context_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data);
void trout_tab_on_entry_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data);
void trout_tab_on_entry_released(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data);
void trout_tab_on_drag_begin(GtkDragSource *source, GdkDrag *drag, gpointer user_data);
GdkContentProvider *trout_tab_on_drag_prepare(GtkDragSource *source, double x, double y, gpointer user_data);
gboolean trout_tab_on_drop(GtkDropTarget *drop_target, GValue *value, double x, double y, gpointer user_data);
GdkDragAction trout_tab_on_drop_motion(GtkDropTarget *drop_target, double x, double y, gpointer user_data);
GFile *trout_tab_drop_destination(trout_tab *tab, double x, double y);
void trout_tab_context_action(GtkButton *button, gpointer user_data);
void trout_tab_show_properties(trout_tab *tab);
void trout_tab_properties_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable);
void trout_tab_properties_done(GObject *source_object, GAsyncResult *result, gpointer user_data);
void trout_tab_properties_add_size(trout_properties_result *result, goffset size);
void trout_tab_properties_frame_destroy(gpointer user_data);
void trout_tab_properties_request_destroy(gpointer user_data);
void trout_window_action_new_directory(GSimpleAction *action, GVariant *parameter, gpointer user_data);
void trout_window_action_new_file(GSimpleAction *action, GVariant *parameter, gpointer user_data);
void trout_tab_create_named_entry(trout_tab *tab, gboolean create_directory);
void trout_tab_create_dialog_destroy(gpointer user_data);
gboolean trout_tab_create_name_is_valid(char *name);
void trout_tab_create_dialog_changed(GtkEditable *editable, gpointer user_data);
void trout_tab_create_dialog_accept(GtkWidget *widget, gpointer user_data);
void trout_tab_create_dialog_cancel(GtkButton *button, gpointer user_data);
void trout_tab_create_request_destroy(gpointer user_data);
void trout_tab_create_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable);
void trout_tab_create_complete(GObject *source_object, GAsyncResult *result, gpointer user_data);
void trout_tab_context_closed(GtkPopover *popover, gpointer user_data);
void trout_tab_copy_selection(trout_tab *tab, gboolean cut);
void trout_tab_paste(trout_tab *tab, GFile *destination);
void trout_tab_enqueue_files(trout_tab *tab, GFile *destination, GSList *files, trout_file_operation operation);
void trout_tab_rename_context_file(trout_tab *tab);
void trout_tab_delete_selection(trout_tab *tab);
void trout_tab_show_error(GtkWidget *parent_widget, GError *error);
void trout_tab_show_message(GtkWidget *parent_widget, const char *message);
GPtrArray *trout_tab_selection_files(trout_tab *tab);
trout_transfer_scheduler *trout_transfer_scheduler_new(void);
void trout_transfer_scheduler_destroy(gpointer user_data);
trout_transfer_scheduler *trout_transfer_scheduler_ref(trout_transfer_scheduler *scheduler);
void trout_transfer_scheduler_schedule(trout_transfer_scheduler *scheduler);
void trout_transfer_scheduler_show_next_collision(trout_transfer_scheduler *scheduler);
void trout_transfer_request_prepare_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable);
void trout_transfer_request_prepared(GObject *source_object, GAsyncResult *result, gpointer user_data);
void trout_transfer_request_enqueue(trout_window *window, GPtrArray *operations, trout_file_operation operation);
void trout_transfer_request_finish(trout_transfer_request *request);
void trout_transfer_request_destroy(trout_transfer_request *request);
trout_transfer_request *trout_transfer_request_ref(trout_transfer_request *request);
void trout_transfer_request_release_pause(trout_transfer_request *request);
void trout_transfer_request_cancel(trout_transfer_request *request);
gboolean trout_transfer_request_show_collision(gpointer user_data);
void trout_transfer_request_resolve_collision(GtkButton *button, gpointer user_data);
void trout_transfer_request_update_label(trout_transfer_request *request);
void trout_transfer_request_update_queue(trout_window *window);
void trout_transfer_request_remove_queued(GtkButton *button, gpointer user_data);
void trout_transfer_request_add_queue_row(trout_transfer_request *request);
char *trout_transfer_request_summary(trout_transfer_request *request);
gboolean trout_transfer_request_wait(gpointer user_data);
trout_file_collision_choice trout_transfer_request_collision(GFile *source, GFile *destination, GFile *source_root, GFile *destination_root, GFileType source_type, GFileType destination_type, goffset source_size, goffset destination_size, gpointer user_data);
void trout_transfer_request_progress(GFile *source, goffset current_bytes, goffset total_bytes, gpointer user_data);
void trout_transfer_request_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable);
void trout_transfer_request_complete(GObject *source, GAsyncResult *result, gpointer user_data);
void trout_transfer_request_unref(gpointer user_data);
void trout_transfer_pause(GtkButton *button, gpointer user_data);
void trout_transfer_queue_close(GtkButton *button, gpointer user_data);
gboolean trout_file_operation_progress_update(gpointer user_data);
void trout_file_operation_progress_update_destroy(gpointer user_data);
void trout_tab_clipboard_read_start(GObject *source, GAsyncResult *result, gpointer user_data);
void trout_tab_clipboard_read_chunk(GObject *source, GAsyncResult *result, gpointer user_data);
void trout_tab_clipboard_read_destroy(trout_clipboard_read *read_data);
GtkWidget *trout_tab_make_context_button(char *label, char *action_name, trout_tab *tab, GtkWidget *popover);
void trout_tab_append_context_menu(trout_tab *tab, GtkWidget *popover, GtkWidget *menu_items, gboolean has_context_entry);
void trout_tab_rename_accept(GtkWidget *widget, gpointer user_data);
void trout_tab_rename_cancel(GtkButton *button, gpointer user_data);
void trout_tab_rename_dialog_destroy(gpointer user_data);
void trout_tab_on_background_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data);
void trout_tab_on_background_context_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data);
gboolean trout_window_on_key(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data);
gboolean trout_tab_on_scroll(GtkEventControllerScroll *controller, double delta_x, double delta_y, gpointer user_data);
guint trout_zoom_icon_size(guint zoom_level);
gboolean trout_tab_on_typeahead_timeout(gpointer user_data);

guint
trout_zoom_icon_size(guint zoom_level)
{
  return trout_icon_size_minimum << zoom_level;
}

trout_preferences *
trout_preferences_create(void)
{
  trout_preferences *preferences;
  GKeyFile *key_file;
  GError *error;
  gint zoom_level;
  gint sort_order;
  preferences = g_new0(trout_preferences, 1);
  preferences->zoom_level = trout_zoom_level_initial;
  preferences->sort_order = trout_sort_name_descending;
  preferences->path = g_build_filename(g_get_user_config_dir(), "trout", "settings.ini", (char *)0);
  key_file = g_key_file_new();
  error = 0;
  if (!g_key_file_load_from_file(key_file, preferences->path, G_KEY_FILE_NONE, &error)) {
    if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
      g_warning("Could not load Trout preferences: %s", error->message);
    }
    g_error_free(error);
    g_key_file_unref(key_file);
    return preferences;
  }
  error = 0;
  zoom_level = g_key_file_get_integer(key_file, "trout", "zoom-level", &error);
  if (error != 0) {
    g_warning("Could not read Trout zoom preference: %s", error->message);
    g_error_free(error);
  } else if (zoom_level >= trout_zoom_level_initial && zoom_level <= trout_zoom_level_last) {
    preferences->zoom_level = zoom_level;
  } else {
    g_warning("Ignoring invalid Trout zoom preference: %d", zoom_level);
  }
  error = 0;
  sort_order = g_key_file_get_integer(key_file, "trout", "sort-order", &error);
  if (error != 0) {
    if (!g_error_matches(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_KEY_NOT_FOUND) &&
        !g_error_matches(error, G_KEY_FILE_ERROR, G_KEY_FILE_ERROR_GROUP_NOT_FOUND)) {
      g_warning("Could not read Trout sort preference: %s", error->message);
    }
    g_error_free(error);
  } else if (sort_order >= trout_sort_name_descending && sort_order < trout_sort_order_count) {
    preferences->sort_order = sort_order;
  } else {
    g_warning("Ignoring invalid Trout sort preference: %d", sort_order);
  }
  g_key_file_unref(key_file);
  return preferences;
}

void
trout_preferences_destroy(gpointer user_data)
{
  trout_preferences *preferences;
  preferences = user_data;
  if (preferences->save_source_id != 0) g_source_remove(preferences->save_source_id);
  g_free(preferences->path);
  g_free(preferences);
}

status_t
trout_preferences_save(trout_preferences *preferences)
{
  GKeyFile *key_file;
  GError *error;
  char *directory;
  char *data;
  gsize length;
  gsize offset;
  ssize_t written;
  int file_descriptor;
  int error_number;
  if (!preferences->dirty) return trout_status_success;
  key_file = g_key_file_new();
  g_key_file_set_integer(key_file, "trout", "zoom-level", preferences->zoom_level);
  g_key_file_set_integer(key_file, "trout", "sort-order", preferences->sort_order);
  error = 0;
  data = g_key_file_to_data(key_file, &length, &error);
  if (data == 0) {
    g_warning("Could not serialize Trout preferences: %s", error->message);
    g_error_free(error);
    g_key_file_unref(key_file);
    return trout_status_error;
  }
  directory = g_path_get_dirname(preferences->path);
  if (g_mkdir_with_parents(directory, 0700) != 0) {
    g_warning("Could not create Trout preferences directory %s: %s", directory, g_strerror(errno));
    g_free(directory);
    g_free(data);
    g_key_file_unref(key_file);
    return trout_status_error;
  }
  file_descriptor = open(preferences->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  error_number = file_descriptor < 0 ? errno : 0;
  offset = 0;
  while (error_number == 0 && offset < length) {
    written = write(file_descriptor, data + offset, length - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) error_number = written == 0 ? EIO : errno;
    else offset += (gsize)written;
  }
  if (file_descriptor >= 0 && close(file_descriptor) != 0 && error_number == 0) error_number = errno;
  if (error_number != 0) {
    g_warning("Could not save Trout preferences: %s", g_strerror(error_number));
    g_free(directory);
    g_free(data);
    g_key_file_unref(key_file);
    return trout_status_error;
  }
  preferences->dirty = FALSE;
  g_free(directory);
  g_free(data);
  g_key_file_unref(key_file);
  return trout_status_success;
}

gboolean
trout_preferences_save_timeout(gpointer user_data)
{
  trout_preferences *preferences;
  preferences = user_data;
  preferences->save_source_id = 0;
  if (trout_preferences_save(preferences) != trout_status_success) {
    g_debug("Trout will retry saving its preferences on shutdown");
  }
  return G_SOURCE_REMOVE;
}

void
trout_preferences_schedule_save(trout_preferences *preferences)
{
  if (preferences->save_source_id != 0) g_source_remove(preferences->save_source_id);
  preferences->save_source_id = g_timeout_add(trout_zoom_save_delay_milliseconds, trout_preferences_save_timeout, preferences);
}

void
trout_action_destroy(gpointer user_data)
{
  trout_action *action;
  action = user_data;
  g_free(action->label);
  g_strfreev(action->extensions);
  g_strfreev(action->command);
  g_free(action);
}

GPtrArray *
trout_action_config_parse(char *contents)
{
  GPtrArray *actions;
  char **lines;
  char **line;
  char **fields;
  char **extension;
  trout_action *action;
  actions = g_ptr_array_new_with_free_func(trout_action_destroy);
  lines = g_strsplit(contents, "\n", -1);
  line = lines;
  while (*line != 0) {
    if ((*line)[0] != '\0') {
      fields = g_strsplit(*line, " ", -1);
      action = g_new0(trout_action, 1);
      action->label = g_strdup(fields[0]);
      if (g_strcmp0(fields[1], "c") == 0) action->appearance = trout_action_appearance_context;
      else if (g_strcmp0(fields[1], "b") == 0) action->appearance = trout_action_appearance_button;
      else action->appearance = trout_action_appearance_context | trout_action_appearance_button;
      if (g_strcmp0(fields[2], "d") == 0) action->file_types = trout_action_type_directories;
      else if (g_strcmp0(fields[2], "f") == 0) action->file_types = trout_action_type_files;
      else action->file_types = trout_action_type_directories | trout_action_type_files;
      action->extensions = g_strsplit(fields[3], ",", -1);
      extension = action->extensions;
      while (*extension != 0) {
        if (g_strcmp0(*extension, "*") == 0) {
          action->any_extension = TRUE;
          break;
        }
        extension += 1;
      }
      action->command = g_strdupv(fields + 4);
      g_ptr_array_add(actions, action);
      g_strfreev(fields);
    }
    line += 1;
  }
  g_strfreev(lines);
  return actions;
}

GPtrArray *
trout_action_config_load(void)
{
  GPtrArray *actions;
  GError *error;
  char *path;
  char *contents;
  path = g_build_filename(g_get_user_config_dir(), "trout", "actions", (char *)0);
  error = 0;
  if (!g_file_get_contents(path, &contents, 0, &error)) {
    if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
      g_warning("Could not read Trout custom actions: %s", error->message);
    }
    g_error_free(error);
    g_free(path);
    return g_ptr_array_new_with_free_func(trout_action_destroy);
  }
  actions = trout_action_config_parse(contents);
  g_free(contents);
  g_free(path);
  return actions;
}

void
trout_action_config_destroy(gpointer user_data)
{
  g_ptr_array_unref(user_data);
}

trout_tab *
trout_window_get_current_tab(trout_window *window)
{
  GtkWidget *page;
  page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(window->notebook), gtk_notebook_get_current_page(GTK_NOTEBOOK(window->notebook)));
  if (page == 0) return 0;
  return g_object_get_data(G_OBJECT(page), "trout_tab");
}

static const char *
trout_action_extension(const char *name)
{
  const char *extension = name != 0 ? strrchr(name, '.') : 0;
  return extension != 0 && extension != name && extension[1] != '\0' ? extension + 1 : "";
}

static gboolean
trout_action_matches_properties(trout_action *action, gboolean native, gboolean directory, const char *extension)
{
  if (!native || (action->file_types & (directory ? trout_action_type_directories : trout_action_type_files)) == 0) return FALSE;
  return action->any_extension || (extension[0] != '\0' && g_strv_contains((const gchar *const *)action->extensions, extension));
}

gboolean
trout_action_matches_file(trout_action *action, GFileInfo *file_info)
{
  return trout_action_matches_properties(action,
      g_file_is_native(G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"))),
      g_file_info_get_file_type(file_info) == G_FILE_TYPE_DIRECTORY,
      trout_action_extension(g_file_info_get_name(file_info)));
}

static gboolean
trout_action_matches_directory(trout_action *action, GFile *directory)
{
  char *name = g_file_get_basename(directory);
  gboolean matches = trout_action_matches_properties(action, g_file_is_native(directory), TRUE, trout_action_extension(name));
  g_free(name);
  return matches;
}

static void
trout_tab_reset_selection_summary(trout_tab *tab)
{
  g_clear_pointer(&tab->selection_groups, g_hash_table_unref);
  g_clear_pointer(&tab->selection_summary_bits, gtk_bitset_unref);
  g_clear_pointer(&tab->applicable_actions, g_hash_table_unref);
}

/* Cache the exact predicate group with the prepared entry. Only distinct
 * groups own keys in the selection aggregate; counts support deselection. */
static const char *
trout_action_entry_group(GFileInfo *info)
{
  char *group = g_object_get_data(G_OBJECT(info), "trout_action_group");
  GFile *file;
  if (group == 0) {
    file = G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
    group = g_strdup_printf("%c%c%s", g_file_is_native(file) ? '1' : '0',
        g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY ? 'd' : 'f',
        trout_action_extension(g_file_info_get_name(info)));
    g_object_set_data_full(G_OBJECT(info), "trout_action_group", group, g_free);
  }
  return group;
}

struct trout_action_selection_group {
  GFileInfo *representative;
  guint count;
};

static void
trout_action_selection_group_destroy(gpointer data)
{
  struct trout_action_selection_group *group = data;
  g_object_unref(group->representative);
  g_free(group);
}

static void
trout_tab_adjust_selection_groups(trout_tab *tab, GtkBitset *bits, gboolean adding)
{
  GtkBitsetIter iterator;
  GFileInfo *info;
  const char *group;
  struct trout_action_selection_group *selection_group;
  guint position;
  if (!gtk_bitset_iter_init_first(&iterator, bits, &position)) return;
  do {
    info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
    group = trout_action_entry_group(info);
    selection_group = g_hash_table_lookup(tab->selection_groups, group);
    if (selection_group != 0) {
      if (adding) selection_group->count += 1;
      else if (--selection_group->count == 0) g_hash_table_remove(tab->selection_groups, group);
    } else if (adding) {
      selection_group = g_new(struct trout_action_selection_group, 1);
      selection_group->representative = g_object_ref(info);
      selection_group->count = 1;
      g_hash_table_insert(tab->selection_groups, g_strdup(group), selection_group);
    }
    g_object_unref(info);
  } while (gtk_bitset_iter_next(&iterator, &position));
}

/* Compute selection differences at the existing debounced update (or a context
 * menu request). Never repeatedly walk the unchanged part of a large selection. */
static void
trout_tab_prepare_selection_actions(trout_tab *tab)
{
  GtkBitset *selected;
  GtkBitset *added;
  GtkBitset *removed;
  GPtrArray *actions;
  trout_action *action;
  GHashTableIter groups;
  gpointer value;
  gboolean matches;
  guint index;
  if (tab->applicable_actions != 0) return;
  if (tab->selection_groups == 0) tab->selection_groups = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, trout_action_selection_group_destroy);
  selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
  if (tab->selection_summary_bits != 0) {
    added = gtk_bitset_copy(selected);
    removed = gtk_bitset_copy(tab->selection_summary_bits);
    gtk_bitset_subtract(added, tab->selection_summary_bits);
    gtk_bitset_subtract(removed, selected);
    trout_tab_adjust_selection_groups(tab, removed, FALSE);
    trout_tab_adjust_selection_groups(tab, added, TRUE);
    gtk_bitset_unref(removed);
    gtk_bitset_unref(added);
    gtk_bitset_unref(tab->selection_summary_bits);
  } else trout_tab_adjust_selection_groups(tab, selected, TRUE);
  tab->selection_summary_bits = gtk_bitset_copy(selected);
  gtk_bitset_unref(selected);
  tab->applicable_actions = g_hash_table_new(g_direct_hash, g_direct_equal);
  if (g_hash_table_size(tab->selection_groups) == 0) return;
  actions = g_object_get_data(G_OBJECT(tab->window->application), "trout_actions");
  for (index = 0; index < actions->len; index += 1) {
    action = g_ptr_array_index(actions, index);
    matches = TRUE;
    g_hash_table_iter_init(&groups, tab->selection_groups);
    while (matches && g_hash_table_iter_next(&groups, 0, &value)) {
      struct trout_action_selection_group *group = value;
      matches = trout_action_matches_file(action, group->representative);
    }
    if (matches) g_hash_table_add(tab->applicable_actions, action);
  }
}

gboolean
trout_action_matches_selection(trout_action *action, trout_tab *tab)
{
  trout_tab_prepare_selection_actions(tab);
  return g_hash_table_contains(tab->applicable_actions, action);
}

GtkWidget *
trout_action_make_button(trout_action *action, trout_window *window, GtkWidget *popover)
{
  GtkWidget *button;
  GtkWidget *button_label;
  button = gtk_button_new_with_label(action->label);
  gtk_widget_set_halign(button, GTK_ALIGN_FILL);
  if (popover != 0) {
    button_label = gtk_button_get_child(GTK_BUTTON(button));
    gtk_widget_set_hexpand(button_label, TRUE);
    gtk_widget_set_halign(button_label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(button_label), 0.0f);
  }
  g_object_set_data(G_OBJECT(button), "trout_custom_action", action);
  if (popover != 0) g_object_set_data(G_OBJECT(button), "trout_custom_popover", popover);
  g_signal_connect(button, "clicked", G_CALLBACK(trout_action_activate), window);
  return button;
}

void
trout_window_update_custom_actions(trout_window *window)
{
  if (window->custom_action_update_source_id == 0)
    window->custom_action_update_source_id = g_idle_add(trout_window_update_custom_actions_idle, window);
}

gboolean
trout_window_update_custom_actions_idle(gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  window = user_data;
  window->custom_action_update_source_id = 0;
  tab = trout_window_get_current_tab(window);
  if (tab == 0 || !tab->selection_band_active) trout_window_apply_custom_actions(window);
  return FALSE;
}

void
trout_window_apply_custom_actions(trout_window *window)
{
  trout_tab *tab;
  trout_action *action;
  GtkWidget *button;
  tab = trout_window_get_current_tab(window);
  button = gtk_widget_get_first_child(window->custom_action_box);
  while (button != 0) {
    action = g_object_get_data(G_OBJECT(button), "trout_custom_action");
    gtk_widget_set_visible(button, tab != 0 && trout_action_matches_selection(action, tab));
    button = gtk_widget_get_next_sibling(button);
  }
}

void
trout_window_destroy(gpointer user_data)
{
  trout_window *window;
  window = user_data;
  if (window->custom_action_update_source_id != 0) g_source_remove(window->custom_action_update_source_id);
  g_free(window);
}

void
trout_action_activate(GtkButton *button, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  trout_action *action;
  GtkWidget *popover;
  GtkBitset *selected;
  GtkBitsetIter iterator;
  GFileInfo *file_info;
  GFile *file;
  GFile *context_directory;
  char **arguments;
  char **command_argument;
  char **environment;
  char *path;
  char *working_directory;
  guint command_count;
  guint selected_count;
  guint argument_index;
  guint position;
  pid_t process_id;
  posix_spawn_file_actions_t spawn_actions;
  int spawn_status;
  gboolean path_error;
  gboolean context_directory_action;
  window = user_data;
  tab = g_object_get_data(G_OBJECT(button), "trout_custom_tab");
  if (tab == 0) tab = trout_window_get_current_tab(window);
  action = g_object_get_data(G_OBJECT(button), "trout_custom_action");
  popover = g_object_get_data(G_OBJECT(button), "trout_custom_popover");
  context_directory = g_object_get_data(G_OBJECT(button), "trout_context_directory");
  context_directory_action = context_directory != 0;
  if (tab != 0 && (context_directory_action ? trout_action_matches_directory(action, context_directory) : trout_action_matches_selection(action, tab))) {
    working_directory = g_file_get_path(tab->directory);
    selected = 0;
    selected_count = 1;
    if (!context_directory_action) {
      selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
      selected_count = gtk_bitset_get_size(selected);
    }
    command_count = g_strv_length(action->command);
    arguments = g_new0(char *, command_count + selected_count + 1);
    argument_index = 0;
    command_argument = action->command;
    while (*command_argument != 0) {
      arguments[argument_index] = g_strdup(*command_argument);
      argument_index += 1;
      command_argument += 1;
    }
    path_error = FALSE;
    if (context_directory_action) {
      path = g_file_get_path(context_directory);
      if (path == 0) {
        trout_tab_show_message(tab->root, "Custom actions require local files");
        path_error = TRUE;
      } else {
        arguments[argument_index] = path;
        argument_index += 1;
      }
    } else {
      gtk_bitset_iter_init_first(&iterator, selected, &position);
      while (!path_error) {
        file_info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
        file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
        path = g_file_get_path(file);
        if (path == 0) {
          trout_tab_show_message(tab->root, "Custom actions require local files");
          path_error = TRUE;
        } else {
          arguments[argument_index] = path;
          argument_index += 1;
        }
        g_object_unref(file_info);
        if (!path_error && !gtk_bitset_iter_next(&iterator, &position)) break;
      }
    }
    if (!path_error) {
      environment = g_get_environ();
      spawn_status = posix_spawn_file_actions_init(&spawn_actions);
      if (spawn_status == 0) {
        spawn_status = posix_spawn_file_actions_addchdir_np(&spawn_actions, working_directory);
        if (spawn_status == 0) spawn_status = posix_spawnp(&process_id, arguments[0], &spawn_actions, 0, arguments, environment);
        posix_spawn_file_actions_destroy(&spawn_actions);
      }
      g_strfreev(environment);
      if (spawn_status != 0) {
        trout_tab_show_message(tab->root, g_strerror(spawn_status));
      } else {
        struct trout_action_process *process;
        process = g_new(struct trout_action_process, 1);
        g_weak_ref_init(&process->root, G_OBJECT(tab->root));
        process->directory_generation = tab->directory_generation;
        g_child_watch_add(process_id, trout_action_child_exited, process);
      }
    }
    g_free(working_directory);
    g_strfreev(arguments);
    if (selected != 0) gtk_bitset_unref(selected);
  }
  if (popover != 0) gtk_popover_popdown(GTK_POPOVER(popover));
}

void
trout_action_child_exited(GPid process_id, gint wait_status, gpointer user_data)
{
  struct trout_action_process *process;
  GtkWidget *root;
  trout_tab *tab;
  process = user_data;
  root = g_weak_ref_get(&process->root);
  if (root != 0) {
    tab = g_object_get_data(G_OBJECT(root), "trout_tab");
    if (tab != 0 && gtk_widget_get_root(root) != 0 && tab->directory_generation == process->directory_generation) {
      trout_tab_reload_directory(tab);
    }
    g_object_unref(root);
  }
  g_weak_ref_clear(&process->root);
  g_free(process);
  g_spawn_close_pid(process_id);
  (void)wait_status;
}

#include "packed_view.c"

#include "directory.c"

char *
trout_format_size(uint64_t size, gboolean incomplete)
{
  double value;
  char number[64];
  if (size < UINT64_C(10000000)) {
    value = (double)size / 1000.0;
    g_ascii_formatd(number, sizeof(number), "%.2f", value);
    return g_strdup_printf("%s%s kB", incomplete ? ">= " : "", number);
  }
  value = (double)size / 1000000000.0;
  g_ascii_formatd(number, sizeof(number), "%.2f", value);
  return g_strdup_printf("%s%s GB", incomplete ? ">= " : "", number);
}

void
trout_tab_update_free_space(trout_tab *tab)
{
  trout_free_space_query *query;
  gtk_label_set_text(GTK_LABEL(tab->free_space_label), "");
  tab->free_space_query_generation += 1;
  query = g_new(trout_free_space_query, 1);
  query->root = g_object_ref(tab->root);
  query->directory = g_object_ref(tab->directory);
  query->query_generation = tab->free_space_query_generation;
  g_file_query_filesystem_info_async(tab->directory, G_FILE_ATTRIBUTE_FILESYSTEM_FREE, G_PRIORITY_DEFAULT, 0, trout_tab_free_space_complete, query);
}

void
trout_tab_free_space_complete(GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  trout_free_space_query *query;
  trout_tab *tab;
  GFileInfo *info;
  GError *error;
  char *size_text;
  char *text;
  query = user_data;
  tab = g_object_get_data(G_OBJECT(query->root), "trout_tab");
  error = 0;
  info = g_file_query_filesystem_info_finish(G_FILE(source_object), result, &error);
  if (tab != 0 && query->query_generation == tab->free_space_query_generation && g_file_equal(query->directory, tab->directory)) {
    if (info != 0 && g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE)) {
      size_text = trout_format_size(g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE), FALSE);
      text = g_strdup_printf("Free: %s", size_text);
      gtk_label_set_text(GTK_LABEL(tab->free_space_label), text);
      g_free(text);
      g_free(size_text);
    } else gtk_label_set_text(GTK_LABEL(tab->free_space_label), "");
  }
  if (info != 0) g_object_unref(info);
  g_clear_error(&error);
  g_object_unref(query->directory);
  g_object_unref(query->root);
  g_free(query);
}

static void
trout_error_dialog_close(GtkButton *button, gpointer user_data)
{
  gtk_window_destroy(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button))));
  (void)user_data;
}

void
trout_tab_show_message(GtkWidget *parent_widget, const char *message)
{
  GtkRoot *parent;
  GtkWidget *dialog;
  GtkWidget *content;
  GtkWidget *label;
  GtkWidget *button;
  parent = gtk_widget_get_root(parent_widget);
  dialog = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dialog), "File Operation Failed");
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  if (parent != 0 && GTK_IS_WINDOW(parent)) {
    gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(parent));
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
  }
  content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start(content, 12);
  gtk_widget_set_margin_end(content, 12);
  gtk_widget_set_margin_top(content, 12);
  gtk_widget_set_margin_bottom(content, 12);
  label = gtk_label_new(message);
  gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(label), TRUE);
  gtk_label_set_selectable(GTK_LABEL(label), TRUE);
  button = gtk_button_new_with_label("Close");
  gtk_widget_set_halign(button, GTK_ALIGN_END);
  g_signal_connect(button, "clicked", G_CALLBACK(trout_error_dialog_close), 0);
  gtk_box_append(GTK_BOX(content), label);
  gtk_box_append(GTK_BOX(content), button);
  gtk_window_set_child(GTK_WINDOW(dialog), content);
  gtk_window_set_default_widget(GTK_WINDOW(dialog), button);
  gtk_window_present(GTK_WINDOW(dialog));
}

void
trout_tab_show_error(GtkWidget *parent_widget, GError *error)
{
  trout_tab_show_message(parent_widget, error->message);
}

#include "file_transfer_ui.c"

#include "group.c"

#include "splice.c"

#include "move_up.c"

#include "file_operations.c"

GtkWidget *
trout_tab_build_grid(trout_tab *tab)
{
  GtkWidget *grid;
  GtkGesture *click;
  GtkGesture *context_click;
  GtkEventController *scroll;
  GtkDropTarget *drop_target;
  grid = trout_packed_view_new(tab);
  gtk_scrollable_set_hscroll_policy(GTK_SCROLLABLE(grid), GTK_SCROLL_NATURAL);
  click = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
  g_signal_connect(click, "pressed", G_CALLBACK(trout_tab_on_background_pressed), tab);
  gtk_widget_add_controller(grid, GTK_EVENT_CONTROLLER(click));
  context_click = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(context_click), GDK_BUTTON_SECONDARY);
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(context_click), GTK_PHASE_CAPTURE);
  g_signal_connect(context_click, "pressed", G_CALLBACK(trout_tab_on_background_context_pressed), tab);
  gtk_widget_add_controller(grid, GTK_EVENT_CONTROLLER(context_click));
  drop_target = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY | GDK_ACTION_MOVE);
  g_signal_connect(drop_target, "drop", G_CALLBACK(trout_tab_on_drop), tab);
  g_signal_connect(drop_target, "motion", G_CALLBACK(trout_tab_on_drop_motion), tab);
  gtk_widget_add_controller(grid, GTK_EVENT_CONTROLLER(drop_target));
  scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE);
  g_signal_connect(scroll, "scroll", G_CALLBACK(trout_tab_on_scroll), tab);
  gtk_widget_add_controller(grid, scroll);
  return grid;
}

static void
trout_tab_enqueue_drop_files(trout_tab *tab, GFile *destination, GSList *files, trout_file_operation operation)
{
  GSList *file_node;
  GFile *file;
  GFile *target;
  char *name;
  GPtrArray *operations;
  operations = g_ptr_array_new_with_free_func(trout_file_transfer_pair_destroy);
  file_node = files;
  while (file_node != 0) {
    file = G_FILE(file_node->data);
    name = g_file_get_basename(file);
    if (name != 0) {
      target = g_file_get_child(destination, name);
      if (!g_file_equal(file, destination) && !g_file_equal(file, target))
        g_ptr_array_add(operations, trout_file_transfer_pair_new(file, target));
      g_object_unref(target);
      g_free(name);
    }
    file_node = file_node->next;
  }
  if (operations->len > 0) trout_transfer_request_enqueue(tab->window, operations, operation);
  else g_ptr_array_unref(operations);
}

gboolean
trout_tab_on_drop(GtkDropTarget *drop_target, GValue *value, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GdkDrop *drop;
  GFile *destination;
  GdkFileList *file_list;
  GSList *files;
  tab = user_data;
  drop = gtk_drop_target_get_current_drop(drop_target);
  if (drop == 0) return FALSE;
  destination = trout_tab_drop_destination(tab, x, y);
  if (destination == 0) return FALSE;
  file_list = g_value_get_boxed(value);
  files = gdk_file_list_get_files(file_list);
  trout_tab_enqueue_drop_files(tab, destination, files,
      gdk_drop_get_drag(drop) != 0 ? trout_file_operation_move : trout_file_operation_copy);
  g_slist_free(files);
  return TRUE;
}

GdkDragAction
trout_tab_on_drop_motion(GtkDropTarget *drop_target, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GdkDrop *drop;
  GdkDragAction actions;
  tab = user_data;
  drop = gtk_drop_target_get_current_drop(drop_target);
  if (drop != 0 && trout_tab_drop_destination(tab, x, y) != 0) {
    if (gdk_drop_get_drag(drop) != 0) return GDK_ACTION_MOVE;
    actions = gdk_drop_get_actions(drop);
    if ((actions & GDK_ACTION_COPY) != 0) return GDK_ACTION_COPY;
  }
  return GDK_ACTION_NONE;
}

GFile *
trout_tab_drop_destination(trout_tab *tab, double x, double y)
{
  TroutPackedView *view = trout_packed_view_for_tab(tab);
  guint position;
  GFileInfo *info;
  if (view->model_dirty || x < 0 || y < 0 || x >= view->viewport_width || y >= view->viewport_height) return 0;
  position = trout_packed_view_position_at(view, x, y);
  if (position == GTK_INVALID_LIST_POSITION) return tab->directory;
  info = g_ptr_array_index(view->files, position);
  if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
    return G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
  return 0;
}

void
trout_tab_on_background_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GdkModifierType state;
  tab = user_data;
  state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
  if (trout_packed_view_for_tab(tab)->model_dirty ||
      gtk_widget_pick(tab->grid, x, y, GTK_PICK_DEFAULT) != tab->grid ||
      trout_packed_view_position_at(trout_packed_view_for_tab(tab), x, y) != GTK_INVALID_LIST_POSITION) return;
  gtk_widget_grab_focus(tab->grid);
  if ((state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) != 0) return;
  gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(tab->selection));
  (void)press_count;
}

void
trout_tab_on_background_context_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GtkWidget *popover;
  GtkWidget *menu_items;
  GdkRectangle point;
  tab = user_data;
  if (trout_packed_view_for_tab(tab)->model_dirty ||
      gtk_widget_pick(tab->grid, x, y, GTK_PICK_DEFAULT) != tab->grid ||
      trout_packed_view_position_at(trout_packed_view_for_tab(tab), x, y) != GTK_INVALID_LIST_POSITION) return;
  if (tab->context_file != 0) g_object_unref(tab->context_file);
  tab->context_file = g_object_ref(tab->directory);
  tab->context_file_is_directory = TRUE;
  if (tab->context_popover != 0) {
    popover = tab->context_popover;
    tab->context_popover = 0;
    if (gtk_widget_get_parent(popover) != 0) gtk_widget_unparent(popover);
  }
  popover = gtk_popover_new();
  tab->context_popover = popover;
  menu_items = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  trout_tab_append_context_menu(tab, popover, menu_items, FALSE);
  gtk_popover_set_child(GTK_POPOVER(popover), menu_items);
  g_signal_connect(popover, "closed", G_CALLBACK(trout_tab_context_closed), tab);
  point.x = x;
  point.y = y;
  point.width = 1;
  point.height = 1;
  gtk_popover_set_pointing_to(GTK_POPOVER(popover), &point);
  gtk_widget_set_parent(popover, tab->grid);
  gtk_popover_popup(GTK_POPOVER(popover));
  gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  gtk_widget_grab_focus(tab->grid);
  (void)press_count;
}

void
trout_tab_on_entry_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GtkWidget *row;
  guint position;
  GdkModifierType state;
  gboolean selected;
  tab = user_data;
  row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
  position = trout_tab_row_position(tab, row);
  if (position == GTK_INVALID_LIST_POSITION) return;
  ((trout_packed_row *)g_object_get_data(G_OBJECT(row), "trout_packed_row"))->press_valid = TRUE;
  state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
  tab->drag_started = FALSE;
  gtk_widget_grab_focus(tab->grid);
  selected = gtk_selection_model_is_selected(GTK_SELECTION_MODEL(tab->selection), position);
  if (!selected || (state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) != 0) {
    trout_packed_view_select(trout_packed_view_for_tab(tab), position,
        (state & GDK_CONTROL_MASK) != 0, (state & GDK_SHIFT_MASK) != 0);
  }
  else {
    TroutPackedView *view = trout_packed_view_for_tab(tab);
    view->anchor_position = position;
    trout_packed_view_set_focus_position(view, position);
  }
  if (press_count == 2) trout_tab_activate_position(tab, position);
  (void)x;
  (void)y;
}

void
trout_tab_on_entry_released(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GtkWidget *row;
  GtkBitset *selection;
  trout_packed_row *packed_row;
  guint position;
  GdkModifierType state;
  tab = user_data;
  row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
  position = trout_tab_row_position(tab, row);
  packed_row = g_object_get_data(G_OBJECT(row), "trout_packed_row");
  if (position == GTK_INVALID_LIST_POSITION || packed_row == 0 || !packed_row->press_valid) return;
  packed_row->press_valid = FALSE;
  state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
  if (!tab->drag_started) {
    selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
    if ((state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) == 0 && gtk_bitset_get_size(selection) > 1 &&
        gtk_selection_model_is_selected(GTK_SELECTION_MODEL(tab->selection), position)) {
      trout_packed_view_select(trout_packed_view_for_tab(tab), position, FALSE, FALSE);
    }
    gtk_bitset_unref(selection);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  }
  tab->drag_started = FALSE;
  (void)press_count;
  (void)x;
  (void)y;
}

void
trout_tab_on_drag_begin(GtkDragSource *source, GdkDrag *drag, gpointer user_data)
{
  trout_tab *tab;
  tab = user_data;
  tab->drag_started = TRUE;
  (void)source;
  (void)drag;
}

gboolean
trout_tab_on_scroll(GtkEventControllerScroll *controller, double delta_x, double delta_y, gpointer user_data)
{
  trout_tab *tab;
  trout_preferences *preferences;
  GdkModifierType state;
  GtkAdjustment *adjustment;
  double scroll_delta;
  double scroll_position;
  tab = user_data;
  state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(controller));
  if ((state & GDK_CONTROL_MASK) != 0) {
    if (delta_y == 0.0) return FALSE;
    if (delta_y < 0.0) {
      if (tab->zoom_level == trout_zoom_level_last) return TRUE;
      tab->zoom_level += trout_zoom_level_step;
    } else {
      if (tab->zoom_level == trout_zoom_level_initial) return TRUE;
      tab->zoom_level -= trout_zoom_level_step;
    }
    tab->icon_size = trout_zoom_icon_size(tab->zoom_level);
    trout_packed_view_invalidate(tab);
    preferences = g_object_get_data(G_OBJECT(tab->window->application), "trout_preferences");
    preferences->zoom_level = tab->zoom_level;
    preferences->dirty = TRUE;
    trout_preferences_schedule_save(preferences);
    return TRUE;
  }
  scroll_delta = delta_x != 0.0 ? delta_x : delta_y;
  if (scroll_delta == 0.0) return FALSE;
  adjustment = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(tab->scrolled_window));
  scroll_position = gtk_adjustment_get_value(adjustment);
  scroll_position += scroll_delta * gtk_adjustment_get_step_increment(adjustment);
  gtk_adjustment_set_value(adjustment, scroll_position);
  return TRUE;
}

void
trout_tab_update_error(GtkDirectoryList *directory_list, GParamSpec *property, gpointer user_data)
{
  trout_tab *tab;
  GError *error;
  (void)property;
  tab = user_data;
  error = (GError *)gtk_directory_list_get_error(directory_list);
  if (error != 0 && (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY))) {
    trout_tab_recover_directory(tab);
  }
  trout_tab_update_status(tab);
}

void
trout_tab_destroy(gpointer user_data)
{
  trout_tab *tab;
  tab = user_data;
  if (tab->typeahead_timeout_id != 0) g_source_remove(tab->typeahead_timeout_id);
  if (tab->directory_refresh_source_id != 0) g_source_remove(tab->directory_refresh_source_id);
  if (tab->directory_parent_monitor != 0) {
    g_file_monitor_cancel(tab->directory_parent_monitor);
    g_object_unref(tab->directory_parent_monitor);
  }
  if (tab->properties_cancellable != 0) {
    g_cancellable_cancel(tab->properties_cancellable);
    g_object_unref(tab->properties_cancellable);
  }
  trout_tab_cancel_location_completion(tab);
  g_string_free(tab->typeahead_prefix, TRUE);
  if (tab->context_file != 0) g_object_unref(tab->context_file);
  g_object_unref(tab->filename_completer);
  g_object_unref(tab->directory_list);
  g_object_unref(tab->filter);
  g_object_unref(tab->selection);
  g_clear_pointer(&tab->directory_snapshot, trout_directory_snapshot_unref);
  trout_tab_reset_selection_summary(tab);
  g_object_unref(tab->filtered_list);
  g_object_unref(tab->display_list);
  if (tab->directory_selection != 0) g_hash_table_unref(tab->directory_selection);
  g_object_unref(tab->directory);
  g_free(tab);
}

GtkWidget *
trout_tab_create(trout_window *window, GFile *directory)
{
  trout_tab *tab;
  trout_tab *active_tab;
  trout_preferences *preferences;
  GtkWidget *root;
  GtkEventController *entry_keys;
  GtkEventController *entry_focus;
  GtkWidget *location_entry;
  GtkWidget *scrolled;
  GtkWidget *status;
  GtkWidget *status_bar;
  GtkWidget *free_space;
  tab = g_new0(trout_tab, 1);
  tab->window = window;
  tab->directory = g_object_ref(directory);
  tab->directory_generation = 1;
  preferences = g_object_get_data(G_OBJECT(window->application), "trout_preferences");
  tab->zoom_level = preferences->zoom_level;
  active_tab = gtk_notebook_get_n_pages(GTK_NOTEBOOK(window->notebook)) != 0 ? trout_window_get_current_tab(window) : 0;
  tab->sort_order = active_tab != 0 ? active_tab->sort_order : preferences->sort_order;
  tab->icon_size = trout_zoom_icon_size(tab->zoom_level);
  tab->typeahead_prefix = g_string_new(0);
  tab->filename_completer = g_filename_completer_new();
  g_signal_connect(tab->filename_completer, "got-completion-data", G_CALLBACK(trout_tab_on_completion_data), tab);
  tab->directory_list = gtk_directory_list_new(trout_directory_attributes, 0);
  gtk_directory_list_set_io_priority(tab->directory_list, G_PRIORITY_DEFAULT_IDLE);
  gtk_directory_list_set_monitored(tab->directory_list, TRUE);
  g_signal_connect(tab->directory_list, "items-changed", G_CALLBACK(trout_tab_on_directory_items_changed), tab);
  tab->display_list = g_list_store_new(G_TYPE_FILE_INFO);
  tab->filter = gtk_custom_filter_new(trout_filter_hidden, 0, 0);
  tab->filtered_list = gtk_filter_list_model_new(G_LIST_MODEL(g_object_ref(tab->display_list)), GTK_FILTER(g_object_ref(tab->filter)));
  tab->selection = gtk_multi_selection_new(G_LIST_MODEL(g_object_ref(tab->filtered_list)));
  root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  tab->root = root;
  g_object_set_data_full(G_OBJECT(root), "trout_tab", tab, trout_tab_destroy);
  tab->location_stack = gtk_stack_new();
  tab->path_buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand(tab->path_buttons, TRUE);
  gtk_stack_add_named(GTK_STACK(tab->location_stack), tab->path_buttons, "buttons");
  location_entry = gtk_entry_new();
  tab->location_entry = location_entry;
  g_signal_connect(location_entry, "changed", G_CALLBACK(trout_tab_on_location_changed), tab);
  g_signal_connect(location_entry, "notify::cursor-position", G_CALLBACK(trout_tab_on_location_position_changed), tab);
  g_signal_connect(location_entry, "notify::selection-bound", G_CALLBACK(trout_tab_on_location_position_changed), tab);
  gtk_widget_set_hexpand(location_entry, TRUE);
  gtk_stack_add_named(GTK_STACK(tab->location_stack), location_entry, "entry");
  entry_keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(entry_keys), GTK_PHASE_CAPTURE);
  g_signal_connect(entry_keys, "key-pressed", G_CALLBACK(trout_tab_on_location_key), tab);
  gtk_widget_add_controller(location_entry, entry_keys);
  entry_focus = gtk_event_controller_focus_new();
  g_signal_connect(entry_focus, "leave", G_CALLBACK(trout_tab_on_location_focus_leave), tab);
  gtk_widget_add_controller(location_entry, entry_focus);
  g_signal_connect(location_entry, "activate", G_CALLBACK(trout_tab_on_location_activate), tab);
  gtk_stack_add_child(GTK_STACK(window->location_box), tab->location_stack);
  scrolled = gtk_scrolled_window_new();
  tab->scrolled_window = scrolled;
  gtk_widget_set_vexpand(scrolled, TRUE);
  tab->grid = trout_tab_build_grid(tab);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), tab->grid);
  gtk_box_append(GTK_BOX(root), scrolled);
  status_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  status = gtk_label_new(0);
  tab->status_label = status;
  gtk_label_set_xalign(GTK_LABEL(status), 0.0f);
  tab->free_space_label = gtk_label_new("");
  free_space = tab->free_space_label;
  gtk_label_set_xalign(GTK_LABEL(free_space), 0.0f);
  tab->properties_label = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(tab->properties_label), 0.0f);
  gtk_box_append(GTK_BOX(status_bar), status);
  gtk_box_append(GTK_BOX(status_bar), free_space);
  gtk_box_append(GTK_BOX(status_bar), tab->properties_label);
  gtk_widget_set_margin_start(status_bar, 8);
  gtk_widget_set_margin_end(status_bar, 8);
  gtk_widget_set_margin_top(status_bar, 4);
  gtk_widget_set_margin_bottom(status_bar, 4);
  gtk_box_append(GTK_BOX(root), status_bar);
  g_signal_connect(tab->filtered_list, "notify::n-items", G_CALLBACK(trout_tab_item_count_changed), tab);
  g_signal_connect(tab->filtered_list, "items-changed", G_CALLBACK(trout_tab_filtered_items_changed), tab);
  g_signal_connect(tab->selection, "selection-changed", G_CALLBACK(trout_tab_selection_changed), tab);
  g_signal_connect(tab->directory_list, "notify::error", G_CALLBACK(trout_tab_update_error), tab);
  g_signal_connect(tab->directory_list, "notify::loading", G_CALLBACK(trout_tab_on_directory_loading_changed), tab);
  trout_tab_update_location(tab);
  trout_tab_update_directory_monitor(tab);
  trout_tab_load_cached_directory(tab);
  gtk_directory_list_set_file(tab->directory_list, tab->directory);
  trout_tab_update_free_space(tab);
  trout_tab_update_status(tab);
  return root;
}

void
trout_window_page_changed(GtkNotebook *notebook, GtkWidget *page, guint page_number, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  window = user_data;
  tab = g_object_get_data(G_OBJECT(page), "trout_tab");
  gtk_stack_set_visible_child(GTK_STACK(window->location_box), tab->location_stack);
  gtk_widget_grab_focus(tab->grid);
  trout_tab_clear_typeahead(tab);
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(window->hidden_button), gtk_filter_list_model_get_filter(tab->filtered_list) == 0);
  trout_window_update_sort_menu(window, tab);
  trout_window_update_custom_actions(window);
  (void)notebook;
  (void)page_number;
}

void
trout_window_page_added(GtkNotebook *notebook, GtkWidget *page, guint page_number, gpointer user_data)
{
  gtk_notebook_set_show_tabs(notebook, gtk_notebook_get_n_pages(notebook) > 1);
  (void)page;
  (void)page_number;
  (void)user_data;
}

void
trout_window_page_removed(GtkNotebook *notebook, GtkWidget *page, guint page_number, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  window = user_data;
  tab = g_object_get_data(G_OBJECT(page), "trout_tab");
  gtk_stack_remove(GTK_STACK(window->location_box), tab->location_stack);
  gtk_notebook_set_show_tabs(notebook, gtk_notebook_get_n_pages(notebook) > 1);
  (void)page_number;
}

void
trout_window_add_tab(trout_window *window, GFile *directory)
{
  GtkWidget *page;
  GtkWidget *label;
  char *name;
  page = trout_tab_create(window, directory);
  name = g_file_get_basename(directory);
  if (name == 0) name = g_file_get_parse_name(directory);
  label = gtk_label_new(name);
  gtk_notebook_append_page(GTK_NOTEBOOK(window->notebook), page, label);
  ((trout_tab *)g_object_get_data(G_OBJECT(page), "trout_tab"))->tab_label = label;
  gtk_notebook_set_current_page(GTK_NOTEBOOK(window->notebook), -1);
  g_free(name);
}

void
trout_window_action_new_tab(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  window = user_data;
  tab = trout_window_get_current_tab(window);
  if (tab != 0) trout_window_add_tab(window, tab->directory);
  (void)action;
  (void)parameter;
}

void
trout_window_action_new_window(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  GFile *directory;
  window = user_data;
  tab = trout_window_get_current_tab(window);
  directory = tab != 0 ? g_object_ref(tab->directory) : g_file_new_for_path(g_get_home_dir());
  trout_window_create(window->application, directory);
  g_object_unref(directory);
  (void)action;
  (void)parameter;
}

void
trout_window_action_toggle_hidden(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  gboolean show_hidden;
  window = user_data;
  tab = trout_window_get_current_tab(window);
  if (tab != 0) {
    show_hidden = gtk_filter_list_model_get_filter(tab->filtered_list) != 0;
    gtk_filter_list_model_set_filter(tab->filtered_list, show_hidden ? 0 : GTK_FILTER(tab->filter));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(window->hidden_button), show_hidden);
  }
  (void)action;
  (void)parameter;
}

void
trout_window_action_edit_location(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  trout_tab *tab;
  tab = trout_window_get_current_tab(user_data);
  if (tab != 0) trout_tab_edit_location(tab);
  (void)action;
  (void)parameter;
}

void
trout_window_add_action(trout_window *window, char *name, GCallback callback)
{
  GSimpleAction *action;
  action = g_simple_action_new(name, 0);
  g_signal_connect(action, "activate", callback, window);
  g_action_map_add_action(G_ACTION_MAP(window->window), G_ACTION(action));
  g_object_unref(action);
}

void
trout_window_action_button(GtkButton *button, gpointer user_data)
{
  char *action_name;
  GtkWidget *popover;
  action_name = g_object_get_data(G_OBJECT(button), "trout_action");
  gtk_widget_activate_action(GTK_WIDGET(user_data), action_name, 0);
  popover = g_object_get_data(G_OBJECT(button), "trout_popover");
  gtk_popover_popdown(GTK_POPOVER(popover));
}

GtkWidget *
trout_window_make_action_button(char *label, char *action_name, trout_window *window)
{
  GtkWidget *button;
  button = gtk_button_new();
  trout_window_set_menu_item_label(button, label);
  g_object_set_data(G_OBJECT(button), "trout_action", (gpointer)action_name);
  g_object_set_data(G_OBJECT(button), "trout_popover", window->action_popover);
  g_signal_connect(button, "clicked", G_CALLBACK(trout_window_action_button), window->window);
  return button;
}

void
trout_window_set_menu_item_label(GtkWidget *item, char *text)
{
  GtkWidget *label;
  label = gtk_label_new(text);
  gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
  gtk_widget_set_hexpand(label, TRUE);
  if (GTK_IS_CHECK_BUTTON(item)) gtk_check_button_set_child(GTK_CHECK_BUTTON(item), label);
  else gtk_button_set_child(GTK_BUTTON(item), label);
  gtk_widget_set_halign(item, GTK_ALIGN_FILL);
  gtk_widget_set_hexpand(item, TRUE);
}

void
trout_window_sort_toggled(GtkCheckButton *button, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  guint sort_order;
  window = user_data;
  if (!window->updating_sort_menu && gtk_check_button_get_active(button)) {
    tab = trout_window_get_current_tab(window);
    sort_order = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "trout_sort_order"));
    if (tab != 0) trout_tab_set_sort_order(tab, sort_order);
  }
}

void
trout_window_update_sort_menu(trout_window *window, trout_tab *tab)
{
  guint sort_index;
  window->updating_sort_menu = TRUE;
  sort_index = 0;
  while (sort_index < trout_sort_order_count) {
    gtk_check_button_set_active(GTK_CHECK_BUTTON(window->sort_buttons[sort_index]), tab->sort_order == sort_index);
    sort_index += 1;
  }
  window->updating_sort_menu = FALSE;
}

GtkWidget *
trout_window_create(GtkApplication *application, GFile *directory)
{
  trout_window *window;
  GtkWidget *header;
  GtkWidget *button;
  GtkWidget *menu_button;
  GtkWidget *popover;
  GtkWidget *menu_actions;
  GtkWidget *header_controls;
  GtkWidget *separator;
  GPtrArray *actions;
  trout_action *action;
  guint action_index;
  guint sort_index;
  GtkEventController *keys;
  char *sort_labels[trout_sort_order_count] = {
    "Sort by name descending",
    "Sort by name ascending",
    "Sort by modification time descending",
    "Sort by modification time ascending",
    "Sort by size descending",
    "Sort by size ascending"
  };
  window = g_new0(trout_window, 1);
  window->application = application;
  window->transfer_scheduler = g_object_get_data(G_OBJECT(application), "trout_transfer_scheduler");
  window->thumbnailer = g_object_get_data(G_OBJECT(application), "trout_thumbnailer");
  window->window = gtk_application_window_new(application);
  g_queue_init(&window->transfer_queue);
  window->clipboard = gdk_display_get_clipboard(gtk_widget_get_display(window->window));
  window->notebook = gtk_notebook_new();
  g_object_set_data_full(G_OBJECT(window->window), "trout_window", window, trout_window_destroy);
  gtk_window_set_title(GTK_WINDOW(window->window), "");
  gtk_window_set_default_size(GTK_WINDOW(window->window), trout_window_width, trout_window_height);
  header = gtk_header_bar_new();
  gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(header), FALSE);
  header_controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  window->location_box = gtk_stack_new();
  gtk_widget_set_hexpand(window->location_box, TRUE);
  gtk_box_append(GTK_BOX(header_controls), window->location_box);
  window->custom_action_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  actions = g_object_get_data(G_OBJECT(application), "trout_actions");
  action_index = 0;
  while (action_index < actions->len) {
    action = g_ptr_array_index(actions, action_index);
    if ((action->appearance & trout_action_appearance_button) != 0) {
      button = trout_action_make_button(action, window, 0);
      gtk_widget_set_visible(button, FALSE);
      gtk_box_append(GTK_BOX(window->custom_action_box), button);
    }
    action_index += 1;
  }
  gtk_box_append(GTK_BOX(header_controls), window->custom_action_box);
  gtk_header_bar_pack_start(GTK_HEADER_BAR(header), header_controls);
  menu_button = gtk_menu_button_new();
  gtk_menu_button_set_label(GTK_MENU_BUTTON(menu_button), "≡");
  popover = gtk_popover_new();
  window->action_popover = popover;
  menu_actions = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append(GTK_BOX(menu_actions), trout_window_make_action_button("New Tab", "win.new-tab", window));
  gtk_box_append(GTK_BOX(menu_actions), trout_window_make_action_button("New Window", "win.new-window", window));
  button = gtk_toggle_button_new();
  trout_window_set_menu_item_label(button, "Hidden");
  window->hidden_button = button;
  g_signal_connect(button, "clicked", G_CALLBACK(trout_window_action_button), window->window);
  g_object_set_data(G_OBJECT(button), "trout_action", (gpointer)"win.toggle-hidden");
  g_object_set_data(G_OBJECT(button), "trout_popover", popover);
  gtk_box_append(GTK_BOX(menu_actions), button);
  gtk_box_append(GTK_BOX(menu_actions), trout_window_make_action_button("New Directory", "win.new-directory", window));
  gtk_box_append(GTK_BOX(menu_actions), trout_window_make_action_button("New File", "win.new-file", window));
  separator = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
  gtk_box_append(GTK_BOX(menu_actions), separator);
  sort_index = 0;
  while (sort_index < trout_sort_order_count) {
    button = gtk_check_button_new();
    trout_window_set_menu_item_label(button, sort_labels[sort_index]);
    if (sort_index > 0) gtk_check_button_set_group(GTK_CHECK_BUTTON(button), GTK_CHECK_BUTTON(window->sort_buttons[0]));
    window->sort_buttons[sort_index] = button;
    g_object_set_data(G_OBJECT(button), "trout_sort_order", GUINT_TO_POINTER(sort_index));
    g_signal_connect(button, "toggled", G_CALLBACK(trout_window_sort_toggled), window);
    gtk_box_append(GTK_BOX(menu_actions), button);
    sort_index += 1;
  }
  gtk_popover_set_child(GTK_POPOVER(popover), menu_actions);
  gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu_button), popover);
  gtk_header_bar_pack_end(GTK_HEADER_BAR(header), menu_button);
  gtk_window_set_titlebar(GTK_WINDOW(window->window), header);
  gtk_notebook_set_scrollable(GTK_NOTEBOOK(window->notebook), TRUE);
  gtk_widget_set_vexpand(window->notebook, TRUE);
  gtk_window_set_child(GTK_WINDOW(window->window), window->notebook);
  g_signal_connect(window->notebook, "switch-page", G_CALLBACK(trout_window_page_changed), window);
  g_signal_connect(window->notebook, "page-added", G_CALLBACK(trout_window_page_added), window);
  g_signal_connect(window->notebook, "page-removed", G_CALLBACK(trout_window_page_removed), window);
  keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(keys), GTK_PHASE_CAPTURE);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(trout_window_on_key), window);
  gtk_widget_add_controller(window->window, keys);
  trout_window_add_action(window, "new-tab", G_CALLBACK(trout_window_action_new_tab));
  trout_window_add_action(window, "new-window", G_CALLBACK(trout_window_action_new_window));
  trout_window_add_action(window, "toggle-hidden", G_CALLBACK(trout_window_action_toggle_hidden));
  trout_window_add_action(window, "new-directory", G_CALLBACK(trout_window_action_new_directory));
  trout_window_add_action(window, "new-file", G_CALLBACK(trout_window_action_new_file));
  trout_window_add_action(window, "edit-location", G_CALLBACK(trout_window_action_edit_location));
  trout_window_add_tab(window, directory);
  gtk_window_present(GTK_WINDOW(window->window));
  gtk_widget_grab_focus(trout_window_get_current_tab(window)->grid);
  return window->window;
}

gboolean
trout_window_on_key(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  GtkNotebook *notebook;
  GtkWidget *focus;
  char *last_character;
  gunichar character;
  window = user_data;
  (void)controller;
  (void)keycode;
  if ((state & GDK_CONTROL_MASK) != 0) {
    keyval = gdk_keyval_to_lower(keyval);
    if (keyval == GDK_KEY_c || keyval == GDK_KEY_x || keyval == GDK_KEY_v) {
      tab = trout_window_get_current_tab(window);
      if (tab == 0) return FALSE;
      focus = gtk_root_get_focus(GTK_ROOT(window->window));
      if (focus != tab->grid && (focus == 0 || !gtk_widget_is_ancestor(focus, tab->grid))) return FALSE;
      if (keyval == GDK_KEY_v) trout_tab_paste(tab, tab->directory);
      else trout_tab_copy_selection(tab, keyval == GDK_KEY_x);
      return TRUE;
    }
    if (keyval == GDK_KEY_t) gtk_widget_activate_action(window->window, "win.new-tab", 0);
    else if (keyval == GDK_KEY_n) gtk_widget_activate_action(window->window, "win.new-window", 0);
    else if (keyval == GDK_KEY_h) gtk_widget_activate_action(window->window, "win.toggle-hidden", 0);
    else if (keyval == GDK_KEY_l) gtk_widget_activate_action(window->window, "win.edit-location", 0);
    else if (keyval == GDK_KEY_w) {
      notebook = GTK_NOTEBOOK(window->notebook);
      if (gtk_notebook_get_n_pages(notebook) > trout_window_single_tab_count) {
        gtk_notebook_remove_page(notebook, gtk_notebook_get_current_page(notebook));
      } else gtk_window_close(GTK_WINDOW(window->window));
    } else if (keyval == GDK_KEY_q) gtk_window_close(GTK_WINDOW(window->window));
    else return FALSE;
    return TRUE;
  }
  tab = trout_window_get_current_tab(window);
  if (tab == 0) return FALSE;
  focus = gtk_root_get_focus(GTK_ROOT(window->window));
  if (focus != tab->grid && (focus == 0 || !gtk_widget_is_ancestor(focus, tab->grid))) return FALSE;
  if ((state & GDK_MODIFIER_MASK & ~(GDK_SHIFT_MASK | GDK_LOCK_MASK)) != 0) return FALSE;
  if (keyval == GDK_KEY_Escape && tab->typeahead_prefix->len > 0) {
    trout_tab_clear_typeahead(tab);
    return TRUE;
  }
  if (keyval == GDK_KEY_BackSpace && tab->typeahead_prefix->len > 0) {
    last_character = g_utf8_prev_char(tab->typeahead_prefix->str + tab->typeahead_prefix->len);
    g_string_truncate(tab->typeahead_prefix, last_character - tab->typeahead_prefix->str);
    if (tab->typeahead_prefix->len > 0) {
      trout_tab_reset_typeahead_timeout(tab);
      trout_tab_select_typeahead_match(tab);
    } else trout_tab_clear_typeahead(tab);
    return TRUE;
  }
  character = gdk_keyval_to_unicode(keyval);
  if (!g_unichar_isprint(character)) return FALSE;
  g_string_append_unichar(tab->typeahead_prefix, character);
  trout_tab_reset_typeahead_timeout(tab);
  trout_tab_select_typeahead_match(tab);
  return TRUE;
}

void
trout_application_activate(GtkApplication *application, gpointer user_data)
{
  GFile *directory;
  directory = g_file_new_for_path(g_get_home_dir());
  trout_window_create(application, directory);
  g_object_unref(directory);
  (void)user_data;
}

void
trout_application_startup(GtkApplication *application, gpointer user_data)
{
  GtkCssProvider *provider;
  provider = gtk_css_provider_new();
  gtk_css_provider_load_from_string(provider, trout_compact_css);
  gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(provider);
  (void)application;
  (void)user_data;
}

void
trout_application_shutdown(GApplication *application, gpointer user_data)
{
  trout_preferences *preferences;
  trout_thumbnailer *thumbnailer;
  preferences = g_object_get_data(G_OBJECT(application), "trout_preferences");
  if (preferences->save_source_id != 0) {
    g_source_remove(preferences->save_source_id);
    preferences->save_source_id = 0;
  }
  if (trout_preferences_save(preferences) != trout_status_success) {
    g_warning("Trout could not persist its preferences");
  }
  thumbnailer = g_object_get_data(G_OBJECT(application), "trout_thumbnailer");
  if (trout_thumbnailer_stop(thumbnailer) != trout_status_success) {
    g_warning("Could not complete thumbnail shutdown");
  }
  (void)user_data;
}

void
trout_application_open(GApplication *application, GFile **files, gint file_count, char *hint, gpointer user_data)
{
  GFile *directory;
  if (file_count > 0) directory = files[0];
  else {
    directory = g_file_new_for_path(g_get_home_dir());
    trout_window_create(GTK_APPLICATION(application), directory);
    g_object_unref(directory);
    (void)hint;
    (void)user_data;
    return;
  }
  trout_window_create(GTK_APPLICATION(application), directory);
  (void)hint;
  (void)user_data;
}

#ifndef trout_test_build
int
main(int argument_count, char **argument_vector)
{
  GtkApplication *application;
  trout_preferences *preferences;
  GPtrArray *actions;
  trout_thumbnailer *thumbnailer;
  int result;
  application = gtk_application_new(trout_application_id, G_APPLICATION_HANDLES_OPEN);
  if (trout_thumbnailer_create(&thumbnailer) != trout_status_success) {
    g_object_unref(application);
    return trout_status_error;
  }
  preferences = trout_preferences_create();
  actions = trout_action_config_load();
  g_object_set_data_full(G_OBJECT(application), "trout_preferences", preferences, trout_preferences_destroy);
  g_object_set_data_full(G_OBJECT(application), "trout_actions", actions, trout_action_config_destroy);
  g_object_set_data_full(G_OBJECT(application), "trout_thumbnailer", thumbnailer, trout_thumbnailer_destroy);
  g_object_set_data_full(G_OBJECT(application), "trout_transfer_scheduler", trout_transfer_scheduler_new(), trout_transfer_scheduler_destroy);
  g_signal_connect(application, "startup", G_CALLBACK(trout_application_startup), 0);
  g_signal_connect(application, "activate", G_CALLBACK(trout_application_activate), 0);
  g_signal_connect(application, "open", G_CALLBACK(trout_application_open), 0);
  g_signal_connect(application, "shutdown", G_CALLBACK(trout_application_shutdown), 0);
  result = g_application_run(G_APPLICATION(application), argument_count, argument_vector);
  g_object_unref(application);
  return result;
}
#endif
