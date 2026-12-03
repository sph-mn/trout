static void
trout_tab_move_up_selection(trout_tab *tab)
{
  GPtrArray *files;
  GFile *parent_directory;
  GFile *file;
  GFile *target;
  GString *messages;
  GError *error;
  char *name;
  char *path;
  guint index;
  files = trout_tab_selection_files(tab);
  parent_directory = g_file_get_parent(tab->directory);
  messages = g_string_new(0);
  for (index = 0; parent_directory != 0 && index < files->len; index += 1) {
    file = g_ptr_array_index(files, index);
    name = g_file_get_basename(file);
    target = g_file_get_child(parent_directory, name);
    if (!g_file_query_exists(target, 0)) {
      error = 0;
      if (!g_file_move(file, target, G_FILE_COPY_NOFOLLOW_SYMLINKS, 0, 0, 0, &error) &&
          !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
        path = g_file_get_parse_name(file);
        g_string_append_printf(messages, "%s: %s\n", path, error->message);
        g_free(path);
        g_error_free(error);
      } else g_clear_error(&error);
    }
    g_object_unref(target);
    g_free(name);
  }
  if (messages->len > 0) trout_tab_show_message(tab->root, messages->str);
  g_string_free(messages, TRUE);
  g_clear_object(&parent_directory);
  g_ptr_array_unref(files);
}
