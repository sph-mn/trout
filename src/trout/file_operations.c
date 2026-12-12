GPtrArray *
trout_tab_selection_files(trout_tab *tab)
{
  GtkBitset *selection;
  GtkBitsetIter iterator;
  GFileInfo *info;
  GFile *file;
  GPtrArray *files;
  guint position;
  files = g_ptr_array_new_with_free_func(g_object_unref);
  selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
  if (gtk_bitset_iter_init_first(&iterator, selection, &position)) {
    do {
      info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
      file = G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
      g_ptr_array_add(files, g_object_ref(file));
      g_object_unref(info);
    } while (gtk_bitset_iter_next(&iterator, &position));
  }
  gtk_bitset_unref(selection);
  return files;
}

void
trout_tab_copy_selection(trout_tab *tab, gboolean cut)
{
  GtkBitset *selection;
  GtkBitsetIter iter;
  guint position;
  GFileInfo *file_info;
  GFile *file;
  char *uri;
  GString *copied_files;
  GString *uri_list;
  GBytes *copied_bytes;
  GBytes *uri_bytes;
  GdkContentProvider *providers[2];
  GdkContentProvider *provider;
  gboolean has_selection;
  selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
  has_selection = gtk_bitset_iter_init_first(&iter, selection, &position);
  if (!has_selection) {
    gtk_bitset_unref(selection);
    return;
  }
  copied_files = g_string_new(cut ? "cut\n" : "copy\n");
  uri_list = g_string_new(0);
  while (has_selection) {
    file_info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
    file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
    uri = g_file_get_uri(file);
    g_string_append(copied_files, uri);
    g_string_append_c(copied_files, '\n');
    g_string_append(uri_list, uri);
    g_string_append(uri_list, "\r\n");
    g_free(uri);
    g_object_unref(file_info);
    has_selection = gtk_bitset_iter_next(&iter, &position);
  }
  copied_bytes = g_bytes_new(copied_files->str, copied_files->len);
  uri_bytes = g_bytes_new(uri_list->str, uri_list->len);
  providers[0] = gdk_content_provider_new_for_bytes("x-special/gnome-copied-files", copied_bytes);
  providers[1] = gdk_content_provider_new_for_bytes("text/uri-list", uri_bytes);
  provider = gdk_content_provider_new_union(providers, 2);
  gdk_clipboard_set_content(tab->window->clipboard, provider);
  g_object_unref(provider);
  g_bytes_unref(copied_bytes);
  g_bytes_unref(uri_bytes);
  g_string_free(copied_files, TRUE);
  g_string_free(uri_list, TRUE);
  gtk_bitset_unref(selection);
}

void
trout_tab_enqueue_files(trout_tab *tab, GFile *destination, GSList *files, trout_file_operation operation)
{
  GSList *file_node;
  GFile *file;
  GFile *target;
  char *name;
  GPtrArray *operations;
  file_node = files;
  operations = g_ptr_array_new_with_free_func(trout_file_transfer_pair_destroy);
  while (file_node != 0) {
    file = G_FILE(file_node->data);
    name = g_file_get_basename(file);
    if (name != 0) {
      target = g_file_get_child(destination, name);
      g_ptr_array_add(operations, trout_file_transfer_pair_new(file, target));
      g_object_unref(target);
      g_free(name);
    }
    file_node = file_node->next;
  }
  trout_transfer_request_enqueue(tab->window, operations, operation);
}

GdkContentProvider *
trout_tab_on_drag_prepare(GtkDragSource *source, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GtkBitset *selection;
  GtkBitsetIter iter;
  guint position;
  guint dragged_position;
  GFileInfo *file_info;
  GFile *file;
  GtkWidget *row;
  GSList *files;
  gboolean has_selection;
  GdkFileList *file_list;
  GValue value = {0};
  GdkContentProvider *provider;
  tab = user_data;
  row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
  dragged_position = trout_tab_row_position(tab, row);
  if (dragged_position == GTK_INVALID_LIST_POSITION ||
      !((trout_packed_row *)g_object_get_data(G_OBJECT(row), "trout_packed_row"))->press_valid) return 0;
  selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
  if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(tab->selection), dragged_position)) {
    gtk_bitset_unref(selection);
    selection = gtk_bitset_new_empty();
    gtk_bitset_add(selection, dragged_position);
  }
  has_selection = gtk_bitset_iter_init_first(&iter, selection, &position);
  files = 0;
  while (has_selection) {
    file_info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
    file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
    files = g_slist_prepend(files, g_object_ref(file));
    g_object_unref(file_info);
    has_selection = gtk_bitset_iter_next(&iter, &position);
  }
  files = g_slist_reverse(files);
  file_list = gdk_file_list_new_from_list(files);
  g_slist_free_full(files, g_object_unref);
  g_value_init(&value, GDK_TYPE_FILE_LIST);
  g_value_set_boxed(&value, file_list);
  provider = gdk_content_provider_new_for_value(&value);
  g_value_unset(&value);
  g_boxed_free(GDK_TYPE_FILE_LIST, file_list);
  gtk_bitset_unref(selection);
  (void)x;
  (void)y;
  return provider;
}

void
trout_tab_clipboard_read_destroy(trout_clipboard_read *read_data)
{
  if (read_data->stream != 0) g_object_unref(read_data->stream);
  g_object_unref(read_data->window_widget);
  g_object_unref(read_data->destination);
  g_object_unref(read_data->parent_widget);
  if (read_data->bytes != 0) g_byte_array_unref(read_data->bytes);
  g_free(read_data);
}

void
trout_tab_paste(trout_tab *tab, GFile *destination)
{
  char *mime_types[3];
  trout_clipboard_read *read_data;
  mime_types[0] = "x-special/gnome-copied-files";
  mime_types[1] = "text/uri-list";
  mime_types[2] = 0;
  read_data = g_new0(trout_clipboard_read, 1);
  read_data->window = tab->window;
  read_data->window_widget = g_object_ref(tab->window->window);
  read_data->destination = g_object_ref(destination);
  read_data->parent_widget = g_object_ref(tab->root);
  gdk_clipboard_read_async(tab->window->clipboard, (gpointer)mime_types, G_PRIORITY_DEFAULT, 0, trout_tab_clipboard_read_start, read_data);
}

void
trout_tab_clipboard_read_start(GObject *source, GAsyncResult *result, gpointer user_data)
{
  trout_clipboard_read *read_data;
  GError *error;
  read_data = user_data;
  error = 0;
  read_data->stream = gdk_clipboard_read_finish(GDK_CLIPBOARD(source), result, 0, &error);
  if (read_data->stream == 0) {
    if (error != 0) {
      trout_tab_show_error(read_data->parent_widget, error);
      g_error_free(error);
    }
    trout_tab_clipboard_read_destroy(read_data);
    return;
  }
  read_data->bytes = g_byte_array_new();
  g_input_stream_read_bytes_async(read_data->stream, 8192, G_PRIORITY_DEFAULT, 0, trout_tab_clipboard_read_chunk, read_data);
}

void
trout_tab_clipboard_read_chunk(GObject *source, GAsyncResult *result, gpointer user_data)
{
  trout_clipboard_read *read_data;
  GBytes *chunk;
  gpointer chunk_data;
  gsize chunk_length;
  char *contents;
  char *uris_text;
  char **uris;
  char **uri;
  GFile *file;
  GFile *destination;
  char *name;
  GError *error;
  GPtrArray *operations;
  trout_file_transfer_pair *pair;
  trout_file_operation operation;
  read_data = user_data;
  error = 0;
  chunk = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
  if (chunk == 0) {
    if (error != 0) {
      trout_tab_show_error(read_data->parent_widget, error);
      g_error_free(error);
    }
    trout_tab_clipboard_read_destroy(read_data);
    return;
  }
  chunk_data = g_bytes_unref_to_data(chunk, &chunk_length);
  if (chunk_length > 0) {
    g_byte_array_append(read_data->bytes, chunk_data, chunk_length);
    g_free(chunk_data);
    g_input_stream_read_bytes_async(read_data->stream, 8192, G_PRIORITY_DEFAULT, 0, trout_tab_clipboard_read_chunk, read_data);
    return;
  }
  g_free(chunk_data);
  contents = g_strndup((char *)read_data->bytes->data, read_data->bytes->len);
  uris_text = contents;
  if (g_str_has_prefix(contents, "cut\n")) uris_text += 4;
  else if (g_str_has_prefix(contents, "copy\n")) uris_text += 5;
  uris = g_uri_list_extract_uris(uris_text);
  operations = g_ptr_array_new_with_free_func(trout_file_transfer_pair_destroy);
  operation = g_str_has_prefix(contents, "cut\n") ? trout_file_operation_move : trout_file_operation_copy;
  uri = uris;
  while (uri != 0 && *uri != 0) {
    file = g_file_new_for_uri(*uri);
    name = g_file_get_basename(file);
    if (name != 0) {
      destination = g_file_get_child(read_data->destination, name);
      pair = trout_file_transfer_pair_new(file, destination);
      g_ptr_array_add(operations, pair);
      g_object_unref(destination);
      g_free(name);
    }
    g_object_unref(file);
    uri += 1;
  }
  trout_transfer_request_enqueue(read_data->window, operations, operation);
  g_strfreev(uris);
  g_free(contents);
  trout_tab_clipboard_read_destroy(read_data);
}

static void
trout_delete_confirmation_destroy(gpointer user_data)
{
  trout_delete_confirmation *confirmation;
  confirmation = user_data;
  g_clear_object(&confirmation->owner_widget);
  if (confirmation->operations != 0) g_ptr_array_unref(confirmation->operations);
  g_free(confirmation);
}

static void
trout_delete_confirmation_cancel(GtkButton *button, gpointer user_data)
{
  GtkRoot *root;
  root = gtk_widget_get_root(GTK_WIDGET(button));
  gtk_window_destroy(GTK_WINDOW(root));
  (void)user_data;
}

static void
trout_delete_confirmation_accept(GtkButton *button, gpointer user_data)
{
  GtkRoot *dialog_root;
  GtkRoot *owner_root;
  trout_delete_confirmation *confirmation;
  trout_window *window;
  dialog_root = gtk_widget_get_root(GTK_WIDGET(button));
  confirmation = g_object_get_data(G_OBJECT(dialog_root), "trout_delete_confirmation");
  owner_root = gtk_widget_get_root(confirmation->owner_widget);
  window = owner_root != 0 ? g_object_get_data(G_OBJECT(owner_root), "trout_window") : 0;
  if (window != 0) {
    trout_transfer_request_enqueue(window, confirmation->operations, trout_file_operation_delete);
    confirmation->operations = 0;
  }
  gtk_window_destroy(GTK_WINDOW(dialog_root));
  (void)user_data;
}

void
trout_tab_delete_selection(trout_tab *tab)
{
  trout_delete_confirmation *confirmation;
  GtkRoot *parent;
  GtkWidget *dialog;
  GtkWidget *content;
  GtkWidget *message;
  GtkWidget *buttons;
  GtkWidget *cancel_button;
  GtkWidget *delete_button;
  GtkBitset *selection;
  GtkBitsetIter iter;
  guint position;
  GFileInfo *file_info;
  GFile *file;
  GPtrArray *operations;
  gboolean has_selection;
  operations = g_ptr_array_new_with_free_func(trout_file_transfer_pair_destroy);
  selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
  has_selection = gtk_bitset_iter_init_first(&iter, selection, &position);
  while (has_selection) {
    file_info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
    file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
    g_ptr_array_add(operations, trout_file_transfer_pair_new(file, file));
    g_object_unref(file_info);
    has_selection = gtk_bitset_iter_next(&iter, &position);
  }
  gtk_bitset_unref(selection);
  if (operations->len == 0) {
    g_ptr_array_unref(operations);
    return;
  }
  confirmation = g_new(trout_delete_confirmation, 1);
  confirmation->owner_widget = g_object_ref(tab->root);
  confirmation->operations = operations;
  dialog = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dialog), "Confirm Deletion");
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);
  parent = gtk_widget_get_root(tab->root);
  if (parent != 0 && GTK_IS_WINDOW(parent)) {
    gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(parent));
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
  }
  g_object_set_data_full(G_OBJECT(dialog), "trout_delete_confirmation", confirmation, trout_delete_confirmation_destroy);
  content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start(content, 12);
  gtk_widget_set_margin_end(content, 12);
  gtk_widget_set_margin_top(content, 12);
  gtk_widget_set_margin_bottom(content, 12);
  if (operations->len == 1) message = gtk_label_new("Permanently delete this item and its directory contents? This cannot be undone.");
  else {
    char *text = g_strdup_printf("Permanently delete %u selected items and their directory contents? This cannot be undone.", operations->len);
    message = gtk_label_new(text);
    g_free(text);
  }
  gtk_label_set_xalign(GTK_LABEL(message), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(message), TRUE);
  gtk_box_append(GTK_BOX(content), message);
  buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(buttons, GTK_ALIGN_END);
  cancel_button = gtk_button_new_with_label("Cancel");
  delete_button = gtk_button_new_with_label("Delete Permanently");
  gtk_widget_add_css_class(delete_button, "destructive-action");
  g_signal_connect(cancel_button, "clicked", G_CALLBACK(trout_delete_confirmation_cancel), 0);
  g_signal_connect(delete_button, "clicked", G_CALLBACK(trout_delete_confirmation_accept), 0);
  gtk_box_append(GTK_BOX(buttons), cancel_button);
  gtk_box_append(GTK_BOX(buttons), delete_button);
  gtk_box_append(GTK_BOX(content), buttons);
  gtk_window_set_child(GTK_WINDOW(dialog), content);
  gtk_window_set_default_widget(GTK_WINDOW(dialog), cancel_button);
  gtk_window_present(GTK_WINDOW(dialog));
}

void
trout_tab_rename_dialog_destroy(gpointer user_data)
{
  trout_rename_dialog *rename_data;
  rename_data = user_data;
  g_object_unref(rename_data->source);
  g_object_unref(rename_data->owner_widget);
  g_free(rename_data);
}

void
trout_tab_rename_accept(GtkWidget *widget, gpointer user_data)
{
  trout_rename_dialog *rename_data;
  GtkWidget *dialog;
  GtkWidget *page;
  GtkRoot *owner;
  trout_tab *tab;
  trout_window *window;
  GFile *destination;
  GError *error;
  char *name;
  int index;
  rename_data = user_data;
  dialog = GTK_WIDGET(gtk_widget_get_root(widget));
  name = g_strdup(gtk_editable_get_text(GTK_EDITABLE(rename_data->entry)));
  if (trout_tab_create_name_is_valid(name)) {
    owner = gtk_widget_get_root(rename_data->owner_widget);
    if (owner != 0) {
      window = g_object_get_data(G_OBJECT(owner), "trout_window");
      error = 0;
      destination = g_file_set_display_name(rename_data->source, name, 0, &error);
      if (destination == 0) {
        if (error != 0) {
          trout_tab_show_error(rename_data->owner_widget, error);
          g_error_free(error);
        }
      } else {
        index = 0;
        while (index < gtk_notebook_get_n_pages(GTK_NOTEBOOK(window->notebook))) {
          page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(window->notebook), index);
          tab = g_object_get_data(G_OBJECT(page), "trout_tab");
          trout_tab_refresh_directory_after_rename(tab, rename_data->source, destination);
          index += 1;
        }
        g_object_unref(destination);
        gtk_window_destroy(GTK_WINDOW(dialog));
      }
    }
  }
  g_free(name);
}

void
trout_tab_rename_cancel(GtkButton *button, gpointer user_data)
{
  gtk_window_destroy(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button))));
  (void)user_data;
}

void
trout_tab_create_dialog_destroy(gpointer user_data)
{
  trout_create_dialog *create_data;
  create_data = user_data;
  g_object_unref(create_data->directory);
  g_object_unref(create_data->root);
  g_free(create_data);
}

gboolean
trout_tab_create_name_is_valid(char *name)
{
  return name[0] != '\0' && strchr(name, '/') == 0 && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

void
trout_tab_create_dialog_changed(GtkEditable *editable, gpointer user_data)
{
  trout_create_dialog *create_data;
  char *name;
  create_data = user_data;
  name = (char *)gtk_editable_get_text(editable);
  gtk_widget_set_sensitive(create_data->create_button, !create_data->in_progress && trout_tab_create_name_is_valid(name));
}

void
trout_tab_create_request_destroy(gpointer user_data)
{
  trout_create_request *request;
  request = user_data;
  g_object_unref(request->target);
  g_free(request);
}

void
trout_tab_create_dialog_accept(GtkWidget *widget, gpointer user_data)
{
  trout_create_dialog *create_data;
  trout_create_request *request;
  GTask *task;
  GFile *target;
  char *name;
  create_data = user_data;
  name = (char *)gtk_editable_get_text(GTK_EDITABLE(create_data->entry));
  if (create_data->in_progress || !trout_tab_create_name_is_valid(name)) return;
  target = g_file_get_child(create_data->directory, name);
  request = g_new(trout_create_request, 1);
  request->target = target;
  request->create_directory = create_data->create_directory;
  create_data->in_progress = TRUE;
  gtk_widget_set_sensitive(create_data->entry, FALSE);
  gtk_widget_set_sensitive(create_data->create_button, FALSE);
  gtk_widget_set_sensitive(create_data->cancel_button, FALSE);
  gtk_label_set_text(GTK_LABEL(create_data->message), "Creating…");
  task = g_task_new(G_OBJECT(gtk_widget_get_root(widget)), 0, trout_tab_create_complete, 0);
  g_task_set_task_data(task, request, trout_tab_create_request_destroy);
  g_task_run_in_thread(task, trout_tab_create_worker);
  g_object_unref(task);
}

void
trout_tab_create_dialog_cancel(GtkButton *button, gpointer user_data)
{
  gtk_window_destroy(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button))));
  (void)user_data;
}

void
trout_tab_create_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
  trout_create_request *request;
  GFileOutputStream *stream;
  GError *error;
  gboolean succeeded;
  request = task_data;
  error = 0;
  if (request->create_directory) {
    succeeded = g_file_make_directory(request->target, cancellable, &error);
  } else {
    stream = g_file_create(request->target, G_FILE_CREATE_NONE, cancellable, &error);
    succeeded = stream != 0;
    if (stream != 0) {
      succeeded = g_output_stream_close(G_OUTPUT_STREAM(stream), cancellable, &error);
      g_object_unref(stream);
    }
  }
  if (succeeded) g_task_return_boolean(task, TRUE);
  else g_task_return_error(task, error);
  (void)source_object;
}

void
trout_tab_create_complete(GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  trout_create_dialog *create_data;
  GError *error;
  gboolean succeeded;
  char *name;
  create_data = g_object_get_data(source_object, "trout_create_data");
  error = 0;
  succeeded = g_task_propagate_boolean(G_TASK(result), &error);
  if (succeeded) {
    if (gtk_widget_get_root(create_data->root) != 0) trout_tab_reload_directory(create_data->tab);
    if (gtk_widget_get_visible(GTK_WIDGET(source_object))) gtk_window_destroy(GTK_WINDOW(source_object));
  } else {
    create_data->in_progress = FALSE;
    gtk_widget_set_sensitive(create_data->entry, TRUE);
    gtk_widget_set_sensitive(create_data->cancel_button, TRUE);
    name = (char *)gtk_editable_get_text(GTK_EDITABLE(create_data->entry));
    gtk_widget_set_sensitive(create_data->create_button, trout_tab_create_name_is_valid(name));
    gtk_label_set_text(GTK_LABEL(create_data->message), error->message);
    g_error_free(error);
  }
  (void)user_data;
}

void
trout_tab_create_named_entry(trout_tab *tab, gboolean create_directory)
{
  trout_create_dialog *create_data;
  GtkRoot *parent;
  GtkWidget *dialog;
  GtkWidget *content;
  GtkWidget *entry;
  GtkWidget *message;
  GtkWidget *buttons;
  GtkWidget *cancel_button;
  GtkWidget *create_button;
  dialog = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dialog), create_directory ? "New Directory" : "New File");
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  gtk_window_set_resizable(GTK_WINDOW(dialog), FALSE);
  parent = gtk_widget_get_root(tab->root);
  if (parent != 0 && GTK_IS_WINDOW(parent)) {
    gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(parent));
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
  }
  gtk_window_set_default_size(GTK_WINDOW(dialog), 360, -1);
  create_data = g_new0(trout_create_dialog, 1);
  create_data->tab = tab;
  create_data->directory = g_object_ref(tab->directory);
  create_data->root = g_object_ref(tab->root);
  create_data->create_directory = create_directory;
  g_object_set_data_full(G_OBJECT(dialog), "trout_create_data", create_data, trout_tab_create_dialog_destroy);
  content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start(content, 12);
  gtk_widget_set_margin_end(content, 12);
  gtk_widget_set_margin_top(content, 12);
  gtk_widget_set_margin_bottom(content, 12);
  entry = gtk_entry_new();
  create_data->entry = entry;
  gtk_box_append(GTK_BOX(content), entry);
  message = gtk_label_new("");
  create_data->message = message;
  gtk_label_set_xalign(GTK_LABEL(message), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(message), TRUE);
  gtk_box_append(GTK_BOX(content), message);
  buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(buttons, GTK_ALIGN_END);
  cancel_button = gtk_button_new_with_label("Cancel");
  create_data->cancel_button = cancel_button;
  create_button = gtk_button_new_with_label("Create");
  create_data->create_button = create_button;
  gtk_widget_set_sensitive(create_button, FALSE);
  g_signal_connect(cancel_button, "clicked", G_CALLBACK(trout_tab_create_dialog_cancel), create_data);
  g_signal_connect(create_button, "clicked", G_CALLBACK(trout_tab_create_dialog_accept), create_data);
  g_signal_connect(entry, "activate", G_CALLBACK(trout_tab_create_dialog_accept), create_data);
  g_signal_connect(entry, "changed", G_CALLBACK(trout_tab_create_dialog_changed), create_data);
  gtk_box_append(GTK_BOX(buttons), cancel_button);
  gtk_box_append(GTK_BOX(buttons), create_button);
  gtk_box_append(GTK_BOX(content), buttons);
  gtk_window_set_child(GTK_WINDOW(dialog), content);
  gtk_window_set_default_widget(GTK_WINDOW(dialog), create_button);
  gtk_window_present(GTK_WINDOW(dialog));
  gtk_widget_grab_focus(entry);
}

void
trout_window_action_new_directory(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  window = user_data;
  tab = trout_window_get_current_tab(window);
  if (tab != 0) trout_tab_create_named_entry(tab, TRUE);
  (void)action;
  (void)parameter;
}

void
trout_window_action_new_file(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
  trout_window *window;
  trout_tab *tab;
  window = user_data;
  tab = trout_window_get_current_tab(window);
  if (tab != 0) trout_tab_create_named_entry(tab, FALSE);
  (void)action;
  (void)parameter;
}

void
trout_tab_rename_context_file(trout_tab *tab)
{
  GtkWidget *dialog;
  GtkWidget *content;
  GtkWidget *entry;
  GtkWidget *buttons;
  GtkWidget *cancel_button;
  GtkWidget *rename_button;
  GtkRoot *root;
  trout_rename_dialog *rename_data;
  char *name;
  dialog = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(dialog), "Rename");
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  root = gtk_widget_get_root(tab->location_entry);
  if (root != 0) gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(root));
  gtk_window_set_default_size(GTK_WINDOW(dialog), 360, -1);
  rename_data = g_new0(trout_rename_dialog, 1);
  rename_data->source = g_object_ref(tab->context_file);
  rename_data->owner_widget = g_object_ref(tab->root);
  g_object_set_data_full(G_OBJECT(dialog), "trout_rename_data", rename_data, trout_tab_rename_dialog_destroy);
  content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_start(content, 12);
  gtk_widget_set_margin_end(content, 12);
  gtk_widget_set_margin_top(content, 12);
  gtk_widget_set_margin_bottom(content, 12);
  entry = gtk_entry_new();
  rename_data->entry = entry;
  name = g_file_get_basename(tab->context_file);
  if (name != 0) {
    char *display_name = g_file_is_native(tab->context_file) ? g_filename_display_name(name) : g_utf8_make_valid(name, -1);
    gtk_editable_set_text(GTK_EDITABLE(entry), display_name);
    g_free(display_name);
    g_free(name);
  }
  gtk_editable_select_region(GTK_EDITABLE(entry), 0, -1);
  gtk_box_append(GTK_BOX(content), entry);
  buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(buttons, GTK_ALIGN_END);
  cancel_button = gtk_button_new_with_label("Cancel");
  rename_button = gtk_button_new_with_label("Rename");
  g_signal_connect(cancel_button, "clicked", G_CALLBACK(trout_tab_rename_cancel), rename_data);
  g_signal_connect(rename_button, "clicked", G_CALLBACK(trout_tab_rename_accept), rename_data);
  g_signal_connect(entry, "activate", G_CALLBACK(trout_tab_rename_accept), rename_data);
  gtk_box_append(GTK_BOX(buttons), cancel_button);
  gtk_box_append(GTK_BOX(buttons), rename_button);
  gtk_box_append(GTK_BOX(content), buttons);
  gtk_window_set_child(GTK_WINDOW(dialog), content);
  gtk_window_set_default_widget(GTK_WINDOW(dialog), rename_button);
  gtk_window_set_focus(GTK_WINDOW(dialog), entry);
  gtk_window_present(GTK_WINDOW(dialog));
  gtk_widget_grab_focus(entry);
}

GtkWidget *
trout_tab_make_context_button(char *label, char *action_name, trout_tab *tab, GtkWidget *popover)
{
  GtkWidget *button;
  GtkWidget *button_label;
  button = gtk_button_new_with_label(label);
  gtk_widget_set_halign(button, GTK_ALIGN_FILL);
  button_label = gtk_button_get_child(GTK_BUTTON(button));
  gtk_widget_set_hexpand(button_label, TRUE);
  gtk_widget_set_halign(button_label, GTK_ALIGN_START);
  gtk_label_set_xalign(GTK_LABEL(button_label), 0.0f);
  g_object_set_data(G_OBJECT(button), "trout_context_action", action_name);
  g_object_set_data(G_OBJECT(button), "trout_context_popover", popover);
  g_signal_connect(button, "clicked", G_CALLBACK(trout_tab_context_action), tab);
  return button;
}

void
trout_tab_properties_frame_destroy(gpointer user_data)
{
  trout_properties_frame *frame;
  GError *error;
  frame = user_data;
  error = 0;
  g_file_enumerator_close(frame->enumerator, 0, &error);
  g_clear_error(&error);
  g_object_unref(frame->enumerator);
  g_object_unref(frame->directory);
  g_free(frame);
}

void
trout_tab_properties_add_size(trout_properties_result *result, goffset size)
{
  uint64_t value;
  if (size < 0) {
    result->incomplete = TRUE;
    return;
  }
  value = size;
  if (UINT64_MAX - result->size < value) {
    result->size = UINT64_MAX;
    result->incomplete = TRUE;
    return;
  }
  result->size += value;
}

void
trout_tab_properties_request_destroy(gpointer user_data)
{
  trout_properties_request *request;
  request = user_data;
  g_ptr_array_unref(request->files);
  g_free(request);
}

static GPtrArray *
trout_tab_properties_selection_files(trout_tab *tab, guint *selection_count)
{
  GtkBitset *selection;
  GtkBitsetIter iterator;
  GFileInfo *info;
  GFile *file;
  GPtrArray *files;
  guint position;
  files = g_ptr_array_new_with_free_func(g_object_unref);
  selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
  *selection_count = gtk_bitset_get_size(selection);
  if (*selection_count == 0) {
    file = tab->context_file_is_directory && tab->context_file != 0 ? tab->context_file : tab->directory;
    g_ptr_array_add(files, g_object_ref(file));
  } else if (gtk_bitset_iter_init_first(&iterator, selection, &position)) {
    do {
      info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
      file = G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
      g_ptr_array_add(files, g_object_ref(file));
      g_object_unref(info);
    } while (gtk_bitset_iter_next(&iterator, &position));
  }
  gtk_bitset_unref(selection);
  return files;
}

void
trout_tab_properties_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
  trout_properties_request *request;
  guint file_index;
  GFile *file;
  GFileInfo *info;
  GFileEnumerator *enumerator;
  GFile *child;
  GError *error;
  trout_properties_result *result;
  trout_properties_frame *frame;
  trout_properties_frame *child_frame;
  GPtrArray *frames;
  GFileType file_type;
  char *name;
  request = task_data;
  result = g_new0(trout_properties_result, 1);
  frames = g_ptr_array_new_with_free_func(trout_tab_properties_frame_destroy);
  for (file_index = 0; file_index < request->files->len && !g_cancellable_is_cancelled(cancellable); file_index += 1) {
    file = g_ptr_array_index(request->files, file_index);
    error = 0;
    info = g_file_query_info(file, "standard::type,standard::size", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &error);
    if (info == 0) {
      result->incomplete = TRUE;
      g_clear_error(&error);
    } else {
      file_type = g_file_info_get_file_type(info);
      if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_SIZE)) trout_tab_properties_add_size(result, g_file_info_get_size(info));
      else result->incomplete = TRUE;
      if (file_type == G_FILE_TYPE_DIRECTORY) {
        error = 0;
        enumerator = g_file_enumerate_children(file, "standard::name,standard::type,standard::size", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &error);
        if (enumerator == 0) {
          result->incomplete = TRUE;
          g_clear_error(&error);
        } else {
          frame = g_new(trout_properties_frame, 1);
          frame->directory = g_object_ref(file);
          frame->enumerator = enumerator;
          g_ptr_array_add(frames, frame);
        }
      }
      g_object_unref(info);
    }
    while (frames->len > 0 && !g_cancellable_is_cancelled(cancellable)) {
      frame = g_ptr_array_index(frames, frames->len - 1);
      error = 0;
      info = g_file_enumerator_next_file(frame->enumerator, cancellable, &error);
      if (error != 0) {
        result->incomplete = TRUE;
        g_clear_error(&error);
        g_ptr_array_remove_index(frames, frames->len - 1);
      } else if (info == 0) g_ptr_array_remove_index(frames, frames->len - 1);
      else {
        file_type = g_file_info_get_file_type(info);
        if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_SIZE)) trout_tab_properties_add_size(result, g_file_info_get_size(info));
        else result->incomplete = TRUE;
        if (file_type == G_FILE_TYPE_DIRECTORY) {
          name = (char *)g_file_info_get_name(info);
          if (name == 0) result->incomplete = TRUE;
          else {
            child = g_file_get_child(frame->directory, name);
            error = 0;
            enumerator = g_file_enumerate_children(child, "standard::name,standard::type,standard::size", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, &error);
            if (enumerator == 0) {
              result->incomplete = TRUE;
              g_clear_error(&error);
              g_object_unref(child);
            } else {
              child_frame = g_new(trout_properties_frame, 1);
              child_frame->directory = child;
              child_frame->enumerator = enumerator;
              g_ptr_array_add(frames, child_frame);
            }
          }
        }
        g_object_unref(info);
      }
    }
  }
  if (g_cancellable_is_cancelled(cancellable)) result->incomplete = TRUE;
  g_ptr_array_unref(frames);
  g_task_return_pointer(task, result, g_free);
  (void)source_object;
}

void
trout_tab_properties_done(GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  trout_tab *tab;
  trout_properties_request *request;
  trout_properties_result *properties;
  GError *error;
  char *size_text;
  char *text;
  request = g_task_get_task_data(G_TASK(result));
  tab = g_object_get_data(G_OBJECT(source_object), "trout_tab");
  error = 0;
  properties = g_task_propagate_pointer(G_TASK(result), &error);
  if (error != 0) g_error_free(error);
  if (tab != 0 && properties != 0 && request->generation == tab->properties_generation && gtk_widget_get_root(tab->root) != 0) {
    g_clear_object(&tab->properties_cancellable);
    size_text = trout_format_size(properties->size, properties->incomplete);
    text = g_strdup_printf("Size: %s", size_text);
    gtk_label_set_text(GTK_LABEL(tab->properties_label), text);
    g_free(size_text);
    g_free(text);
  }
  g_free(properties);
  (void)user_data;
}

void
trout_tab_show_properties(trout_tab *tab)
{
  trout_properties_request *request;
  GCancellable *cancellable;
  GTask *task;
  if (tab->properties_cancellable != 0) {
    g_cancellable_cancel(tab->properties_cancellable);
    g_clear_object(&tab->properties_cancellable);
  }
  request = g_new(trout_properties_request, 1);
  request->files = trout_tab_properties_selection_files(tab, &request->selection_count);
  request->generation = tab->properties_generation + 1;
  tab->properties_generation = request->generation;
  cancellable = g_cancellable_new();
  tab->properties_cancellable = g_object_ref(cancellable);
  gtk_label_set_text(GTK_LABEL(tab->properties_label), "Calculating…");
  task = g_task_new(G_OBJECT(tab->root), cancellable, trout_tab_properties_done, 0);
  g_task_set_task_data(task, request, trout_tab_properties_request_destroy);
  g_task_run_in_thread(task, trout_tab_properties_worker);
  g_object_unref(task);
  g_object_unref(cancellable);
}

void
trout_tab_append_context_menu(trout_tab *tab, GtkWidget *popover, GtkWidget *menu_items, gboolean has_context_entry)
{
  GtkBitset *selection;
  GtkWidget *button;
  GFile *parent_directory;
  GPtrArray *actions;
  trout_action *action;
  guint action_index;
  GtkBitsetIter iterator;
  guint position;
  GFileInfo *info;
  gboolean has_selection;
  gboolean directories_selected;
  gboolean has_custom_actions;
  gboolean action_matches;
  selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(tab->selection));
  has_selection = gtk_bitset_get_size(selection) > 0;
  directories_selected = has_selection;
  if (gtk_bitset_iter_init_first(&iterator, selection, &position)) {
    do {
      info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
      if (g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY || g_file_info_get_is_symlink(info)) directories_selected = FALSE;
      g_object_unref(info);
    } while (directories_selected && gtk_bitset_iter_next(&iterator, &position));
  }
  gtk_bitset_unref(selection);
  button = trout_tab_make_context_button("Cut", "cut", tab, popover);
  gtk_widget_set_sensitive(button, has_selection);
  gtk_box_append(GTK_BOX(menu_items), button);
  button = trout_tab_make_context_button("Copy", "copy", tab, popover);
  gtk_widget_set_sensitive(button, has_selection);
  gtk_box_append(GTK_BOX(menu_items), button);
  if (tab->context_file_is_directory) gtk_box_append(GTK_BOX(menu_items), trout_tab_make_context_button("Paste", "paste", tab, popover));
  if (has_context_entry) {
    gtk_box_append(GTK_BOX(menu_items), trout_tab_make_context_button("Rename", "rename", tab, popover));
  }
  if (has_context_entry && has_selection) {
    gtk_box_append(GTK_BOX(menu_items), trout_tab_make_context_button("Group", "group", tab, popover));
    if (directories_selected) gtk_box_append(GTK_BOX(menu_items), trout_tab_make_context_button("Splice", "splice", tab, popover));
    button = trout_tab_make_context_button("Move Up", "move_up", tab, popover);
    parent_directory = g_file_get_parent(tab->directory);
    gtk_widget_set_sensitive(button, parent_directory != 0);
    g_clear_object(&parent_directory);
    gtk_box_append(GTK_BOX(menu_items), button);
  } else if (!has_context_entry) {
    button = trout_tab_make_context_button("Splice", "splice_current_directory", tab, popover);
    parent_directory = g_file_get_parent(tab->context_file);
    gtk_widget_set_sensitive(button, parent_directory != 0);
    g_clear_object(&parent_directory);
    gtk_box_append(GTK_BOX(menu_items), button);
  }
  if (has_context_entry) {
    button = trout_tab_make_context_button("Delete", "delete", tab, popover);
    gtk_widget_set_sensitive(button, has_selection);
    gtk_box_append(GTK_BOX(menu_items), button);
  }
  gtk_box_append(GTK_BOX(menu_items), trout_tab_make_context_button("Properties", "properties", tab, popover));
  actions = g_object_get_data(G_OBJECT(tab->window->application), "trout_actions");
  action_index = 0;
  has_custom_actions = FALSE;
  while (action_index < actions->len) {
    action = g_ptr_array_index(actions, action_index);
    if ((action->appearance & trout_action_appearance_context) != 0) {
      action_matches = has_context_entry ? trout_action_matches_selection(action, tab) : trout_action_matches_directory(action, tab->context_file);
      if (action_matches) {
        if (!has_custom_actions) {
          gtk_box_append(GTK_BOX(menu_items), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
          has_custom_actions = TRUE;
        }
        button = trout_action_make_button(action, tab->window, popover);
        g_object_set_data(G_OBJECT(button), "trout_custom_tab", tab);
        if (!has_context_entry) g_object_set_data(G_OBJECT(button), "trout_context_directory", tab->context_file);
        gtk_box_append(GTK_BOX(menu_items), button);
      }
    }
    action_index += 1;
  }
}

void
trout_tab_context_action(GtkButton *button, gpointer user_data)
{
  trout_tab *tab;
  GtkWidget *popover;
  char *action_name;
  tab = user_data;
  action_name = g_object_get_data(G_OBJECT(button), "trout_context_action");
  popover = g_object_get_data(G_OBJECT(button), "trout_context_popover");
  gtk_popover_popdown(GTK_POPOVER(popover));
  if (g_strcmp0(action_name, "copy") == 0) trout_tab_copy_selection(tab, FALSE);
  else if (g_strcmp0(action_name, "cut") == 0) trout_tab_copy_selection(tab, TRUE);
  else if (g_strcmp0(action_name, "paste") == 0) trout_tab_paste(tab, tab->context_file_is_directory ? tab->context_file : tab->directory);
  else if (g_strcmp0(action_name, "rename") == 0) trout_tab_rename_context_file(tab);
  else if (g_strcmp0(action_name, "delete") == 0) trout_tab_delete_selection(tab);
  else if (g_strcmp0(action_name, "properties") == 0) trout_tab_show_properties(tab);
  else if (g_strcmp0(action_name, "group") == 0) trout_tab_group_selection(tab);
  else if (g_strcmp0(action_name, "splice") == 0) trout_tab_splice_selection(tab);
  else if (g_strcmp0(action_name, "move_up") == 0) trout_tab_move_up_selection(tab);
  else if (g_strcmp0(action_name, "splice_current_directory") == 0) trout_tab_splice_current_directory(tab);
}

void
trout_tab_context_closed(GtkPopover *popover, gpointer user_data)
{
  trout_tab *tab;
  tab = user_data;
  if (tab->context_popover == GTK_WIDGET(popover)) tab->context_popover = 0;
  if (gtk_widget_get_parent(GTK_WIDGET(popover)) != 0) gtk_widget_unparent(GTK_WIDGET(popover));
}

void
trout_tab_on_entry_context_pressed(GtkGestureClick *gesture, gint press_count, double x, double y, gpointer user_data)
{
  trout_tab *tab;
  GtkWidget *row;
  guint position;
  GFileInfo *file_info;
  GFile *file;
  GtkWidget *popover;
  GtkWidget *menu_items;
  GFileType file_type;
  GdkRectangle point;
  tab = user_data;
  row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
  position = trout_tab_row_position(tab, row);
  if (position == GTK_INVALID_LIST_POSITION) return;
  if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(tab->selection), position)) {
    trout_packed_view_select(trout_packed_view_for_tab(tab), position, FALSE, FALSE);
  }
  file_info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
  file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
  file_type = g_file_info_get_file_type(file_info);
  if (tab->context_file != 0) g_object_unref(tab->context_file);
  tab->context_file = g_object_ref(file);
  tab->context_file_is_directory = file_type == G_FILE_TYPE_DIRECTORY;
  g_object_unref(file_info);
  if (tab->context_popover != 0) {
    popover = tab->context_popover;
    tab->context_popover = 0;
    if (gtk_widget_get_parent(popover) != 0) gtk_widget_unparent(popover);
  }
  popover = gtk_popover_new();
  tab->context_popover = popover;
  menu_items = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  trout_tab_append_context_menu(tab, popover, menu_items, TRUE);
  gtk_popover_set_child(GTK_POPOVER(popover), menu_items);
  g_signal_connect(popover, "closed", G_CALLBACK(trout_tab_context_closed), tab);
  point.x = x;
  point.y = y;
  point.width = 1;
  point.height = 1;
  gtk_popover_set_pointing_to(GTK_POPOVER(popover), &point);
  gtk_widget_set_parent(popover, row);
  gtk_popover_popup(GTK_POPOVER(popover));
  (void)press_count;
}

void
trout_tab_open_file(GObject *source, GAsyncResult *result, gpointer user_data)
{
  GError *error;
  (void)user_data;
  error = 0;
  g_app_info_launch_default_for_uri_finish(result, &error);
  if (error != 0) {
    g_warning("Could not open file: %s", error->message);
    g_error_free(error);
  }
  (void)source;
}

void
trout_tab_activate_position(trout_tab *tab, guint position)
{
  GFileInfo *file_info;
  GFile *file;
  GFileType file_type;
  char *uri;
  file_info = g_list_model_get_item(G_LIST_MODEL(tab->filtered_list), position);
  if (file_info == 0) return;
  file_type = g_file_info_get_file_type(file_info);
  file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
  if (file_type == G_FILE_TYPE_DIRECTORY) {
    trout_tab_set_directory(tab, file);
  } else {
    uri = g_file_get_uri(file);
    g_app_info_launch_default_for_uri_async(uri, 0, 0, trout_tab_open_file, tab);
    g_free(uri);
  }
  g_object_unref(file_info);
}

