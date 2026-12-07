typedef struct {
  GtkWidget *root;
  GtkWidget *entry;
  GtkWidget *message;
  GtkWidget *group_button;
  GFile *directory;
  GPtrArray *files;
  GPtrArray *history;
  char *history_draft;
  gint history_index;
  gboolean history_navigating;
} trout_group_dialog;

static void
trout_group_history_destroy(gpointer user_data)
{
  g_ptr_array_unref(user_data);
}

static GPtrArray *
trout_group_recent_names(GtkApplication *application)
{
  GPtrArray *history;
  history = g_object_get_data(G_OBJECT(application), "trout_group_recent_names");
  if (history == 0) {
    history = g_ptr_array_sized_new(5);
    g_ptr_array_set_free_func(history, g_free);
    g_object_set_data_full(G_OBJECT(application), "trout_group_recent_names", history, trout_group_history_destroy);
  }
  return history;
}

static void
trout_group_history_add(GPtrArray *history, const char *name)
{
  guint index;
  index = 0;
  while (index < history->len) {
    if (g_str_equal(g_ptr_array_index(history, index), name)) g_ptr_array_remove_index(history, index);
    else index += 1;
  }
  if (history->len == 5) g_ptr_array_remove_index(history, 4);
  g_ptr_array_insert(history, 0, g_strdup(name));
}

static void
trout_group_files(GPtrArray *files, GFile *directory, const char *name, GString *messages)
{
  GFile *destination;
  GFile *source;
  GFile *target;
  GFileInfo *info;
  GError *error;
  char *basename;
  char *source_name;
  guint index;
  error = 0;
  destination = g_file_get_child_for_display_name(directory, name, &error);
  if (destination == 0) {
    g_string_append_printf(messages, "%s\n", error->message);
    g_error_free(error);
    return;
  }
  if (!g_file_make_directory(destination, 0, &error)) {
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
      g_clear_error(&error);
      info = g_file_query_info(destination, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, 0, &error);
      if (info != 0) {
        if (g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY)
          g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY, "Destination is not a directory");
        g_object_unref(info);
      }
    }
    if (error != 0) {
      g_string_append_printf(messages, "%s\n", error->message);
      g_error_free(error);
      g_object_unref(destination);
      return;
    }
  }
  for (index = 0; index < files->len; index += 1) {
    source = g_ptr_array_index(files, index);
    basename = g_file_get_basename(source);
    target = g_file_get_child(destination, basename);
    error = 0;
    if (!g_file_move(source, target, G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE, 0, 0, 0, &error)) {
      source_name = g_file_get_parse_name(source);
      g_string_append_printf(messages, "%s: %s\n", source_name, error->message);
      g_free(source_name);
      g_error_free(error);
    }
    g_free(basename);
    g_object_unref(target);
  }
  g_object_unref(destination);
}

static void
trout_group_dialog_destroy(gpointer user_data)
{
  trout_group_dialog *dialog;
  dialog = user_data;
  g_object_unref(dialog->root);
  g_object_unref(dialog->directory);
  g_ptr_array_unref(dialog->files);
  g_ptr_array_unref(dialog->history);
  g_free(dialog->history_draft);
  g_free(dialog);
}

static void
trout_group_dialog_changed(GtkEditable *editable, gpointer user_data)
{
  trout_group_dialog *dialog;
  dialog = user_data;
  if (!dialog->history_navigating) {
    dialog->history_index = -1;
    g_free(dialog->history_draft);
    dialog->history_draft = g_strdup(gtk_editable_get_text(editable));
  }
  gtk_widget_set_sensitive(dialog->group_button, trout_tab_create_name_is_valid((char *)gtk_editable_get_text(editable)));
}

static gboolean
trout_group_dialog_key_pressed(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
  trout_group_dialog *dialog;
  const char *name;
  dialog = user_data;
  if (dialog->history->len == 0 ||
      (keyval != GDK_KEY_Up && keyval != GDK_KEY_Down && keyval != GDK_KEY_KP_Up && keyval != GDK_KEY_KP_Down)) return FALSE;
  if (keyval == GDK_KEY_Up || keyval == GDK_KEY_KP_Up) {
    if (dialog->history_index < 0) dialog->history_index = 0;
    else if ((guint)dialog->history_index + 1 < dialog->history->len) dialog->history_index += 1;
    name = g_ptr_array_index(dialog->history, dialog->history_index);
  } else if (dialog->history_index > 0) {
    dialog->history_index -= 1;
    name = g_ptr_array_index(dialog->history, dialog->history_index);
  } else if (dialog->history_index == 0 && dialog->history_draft != 0) {
    dialog->history_index = -1;
    name = dialog->history_draft;
  } else return TRUE;
  dialog->history_navigating = TRUE;
  gtk_editable_set_text(GTK_EDITABLE(dialog->entry), name);
  dialog->history_navigating = FALSE;
  (void)controller;
  (void)keycode;
  (void)state;
  return TRUE;
}

static void
trout_group_dialog_cancel(GtkButton *button, gpointer user_data)
{
  gtk_window_destroy(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button))));
  (void)user_data;
}

static void
trout_group_dialog_accept(GtkWidget *widget, gpointer user_data)
{
  trout_group_dialog *dialog;
  GtkWidget *root;
  GString *messages;
  const char *name;
  dialog = user_data;
  name = gtk_editable_get_text(GTK_EDITABLE(dialog->entry));
  if (!trout_tab_create_name_is_valid((char *)name)) return;
  trout_group_history_add(dialog->history, name);
  messages = g_string_new(0);
  trout_group_files(dialog->files, dialog->directory, name, messages);
  root = g_object_ref(dialog->root);
  gtk_window_destroy(GTK_WINDOW(gtk_widget_get_root(widget)));
  if (messages->len > 0 && gtk_widget_get_root(root) != 0) trout_tab_show_message(root, messages->str);
  g_object_unref(root);
  g_string_free(messages, TRUE);
}

static void
trout_tab_group_selection(trout_tab *tab)
{
  trout_group_dialog *dialog_data;
  GtkWidget *dialog;
  GtkWidget *content;
  GtkWidget *buttons;
  GtkWidget *cancel_button;
  GtkRoot *parent;
  GtkEventController *key_controller;
  dialog = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dialog), "Group");
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);
  parent = gtk_widget_get_root(tab->root);
  if (parent != 0 && GTK_IS_WINDOW(parent)) {
    gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(parent));
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
  }
  gtk_window_set_default_size(GTK_WINDOW(dialog), 360, -1);
  dialog_data = g_new0(trout_group_dialog, 1);
  dialog_data->root = g_object_ref(tab->root);
  dialog_data->directory = g_object_ref(tab->directory);
  dialog_data->files = trout_tab_selection_files(tab);
  dialog_data->history = g_ptr_array_ref(trout_group_recent_names(tab->window->application));
  dialog_data->history_index = dialog_data->history->len > 0 ? 0 : -1;
  g_object_set_data_full(G_OBJECT(dialog), "trout_group_dialog", dialog_data, trout_group_dialog_destroy);
  content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start(content, 12);
  gtk_widget_set_margin_end(content, 12);
  gtk_widget_set_margin_top(content, 12);
  gtk_widget_set_margin_bottom(content, 12);
  dialog_data->entry = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(dialog_data->entry), "Directory name");
  if (dialog_data->history->len > 0)
    gtk_editable_set_text(GTK_EDITABLE(dialog_data->entry), g_ptr_array_index(dialog_data->history, 0));
  gtk_box_append(GTK_BOX(content), dialog_data->entry);
  dialog_data->message = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(dialog_data->message), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(dialog_data->message), TRUE);
  gtk_box_append(GTK_BOX(content), dialog_data->message);
  buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(buttons, GTK_ALIGN_END);
  cancel_button = gtk_button_new_with_label("Cancel");
  dialog_data->group_button = gtk_button_new_with_label("Group");
  gtk_widget_set_sensitive(dialog_data->group_button,
      dialog_data->history->len > 0 && trout_tab_create_name_is_valid((char *)gtk_editable_get_text(GTK_EDITABLE(dialog_data->entry))));
  g_signal_connect(cancel_button, "clicked", G_CALLBACK(trout_group_dialog_cancel), dialog_data);
  g_signal_connect(dialog_data->group_button, "clicked", G_CALLBACK(trout_group_dialog_accept), dialog_data);
  g_signal_connect(dialog_data->entry, "activate", G_CALLBACK(trout_group_dialog_accept), dialog_data);
  g_signal_connect(dialog_data->entry, "changed", G_CALLBACK(trout_group_dialog_changed), dialog_data);
  key_controller = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(key_controller, GTK_PHASE_CAPTURE);
  g_signal_connect(key_controller, "key-pressed", G_CALLBACK(trout_group_dialog_key_pressed), dialog_data);
  gtk_widget_add_controller(dialog_data->entry, key_controller);
  gtk_box_append(GTK_BOX(buttons), cancel_button);
  gtk_box_append(GTK_BOX(buttons), dialog_data->group_button);
  gtk_box_append(GTK_BOX(content), buttons);
  gtk_window_set_child(GTK_WINDOW(dialog), content);
  gtk_window_set_default_widget(GTK_WINDOW(dialog), dialog_data->group_button);
  gtk_window_set_focus(GTK_WINDOW(dialog), dialog_data->entry);
  gtk_window_present(GTK_WINDOW(dialog));
  gtk_widget_grab_focus(dialog_data->entry);
}
