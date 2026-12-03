static void
trout_splice_directories(GPtrArray *directories, GString *messages)
{
  GPtrArray *entries;
  GFile *directory;
  GFile *parent;
  GFile *source;
  GFile *target;
  GFileInfo *info;
  GFileEnumerator *enumerator;
  GError *error;
  const char *name;
  const char *extension;
  char *stem;
  char *candidate;
  char *path;
  gsize counter;
  guint index;
  guint entry_index;
  gboolean complete;
  gboolean moved_all;
  for (index = 0; index < directories->len; index += 1) {
    directory = g_ptr_array_index(directories, index);
    error = 0;
    info = g_file_query_info(directory, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, 0, &error);
    if (info != 0 && g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY) {
      g_object_unref(info);
      info = 0;
      g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY, "Source is not a directory");
    }
    if (info == 0) {
      path = g_file_get_parse_name(directory);
      g_string_append_printf(messages, "%s: %s\n", path, error->message);
      g_free(path);
      g_error_free(error);
      continue;
    }
    g_object_unref(info);
    enumerator = g_file_enumerate_children(directory, G_FILE_ATTRIBUTE_STANDARD_NAME, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, 0, &error);
    if (enumerator == 0) {
      path = g_file_get_parse_name(directory);
      g_string_append_printf(messages, "%s: %s\n", path, error->message);
      g_free(path);
      g_error_free(error);
      continue;
    }
    parent = g_file_get_parent(directory);
    complete = TRUE;
    moved_all = TRUE;
    entries = g_ptr_array_new_with_free_func(g_object_unref);
    while ((info = g_file_enumerator_next_file(enumerator, 0, &error)) != 0) {
      g_ptr_array_add(entries, info);
    }
    if (error != 0) {
      path = g_file_get_parse_name(directory);
      g_string_append_printf(messages, "%s: %s\n", path, error->message);
      g_free(path);
      g_clear_error(&error);
      complete = FALSE;
    }
    if (!g_file_enumerator_close(enumerator, 0, &error)) {
      path = g_file_get_parse_name(directory);
      g_string_append_printf(messages, "%s: %s\n", path, error->message);
      g_free(path);
      g_clear_error(&error);
      complete = FALSE;
    }
    g_object_unref(enumerator);
    for (entry_index = 0; complete && entry_index < entries->len; entry_index += 1) {
      info = g_ptr_array_index(entries, entry_index);
      name = g_file_info_get_name(info);
      source = g_file_get_child(directory, name);
      target = g_file_get_child(parent, name);
      extension = strrchr(name, '.');
      if (extension == 0 || extension == name || extension[1] == 0) extension = name + strlen(name);
      stem = g_strndup(name, extension - name);
      counter = 1;
      while (TRUE) {
        if (g_file_query_exists(target, 0)) {
          candidate = g_strdup_printf("%s.%" G_GSIZE_FORMAT "%s", stem, counter, extension);
          counter += 1;
          g_object_unref(target);
          target = g_file_get_child(parent, candidate);
          g_free(candidate);
        } else if (g_file_move(source, target, G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE, 0, 0, 0, &error)) break;
        else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS) ||
            g_error_matches(error, G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY) ||
            g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE)) {
          g_clear_error(&error);
          candidate = g_strdup_printf("%s.%" G_GSIZE_FORMAT "%s", stem, counter, extension);
          counter += 1;
          g_object_unref(target);
          target = g_file_get_child(parent, candidate);
          g_free(candidate);
        } else break;
      }
      if (error != 0) {
        path = g_file_get_parse_name(source);
        g_string_append_printf(messages, "%s: %s\n", path, error->message);
        g_free(path);
        g_clear_error(&error);
        moved_all = FALSE;
      }
      g_free(stem);
      g_object_unref(target);
      g_object_unref(source);
    }
    g_ptr_array_unref(entries);
    if (complete && moved_all && !g_file_delete(directory, 0, &error)) {
      path = g_file_get_parse_name(directory);
      g_string_append_printf(messages, "%s: %s\n", path, error->message);
      g_free(path);
      g_clear_error(&error);
    }
    g_object_unref(parent);
  }
}

static void
trout_tab_splice_directories(trout_tab *tab, GPtrArray *directories)
{
  GString *messages;
  messages = g_string_new(0);
  trout_splice_directories(directories, messages);
  if (messages->len > 0) trout_tab_show_message(tab->root, messages->str);
  g_string_free(messages, TRUE);
}

static void
trout_tab_splice_selection(trout_tab *tab)
{
  GPtrArray *directories;
  directories = trout_tab_selection_files(tab);
  trout_tab_splice_directories(tab, directories);
  g_ptr_array_unref(directories);
}

static void
trout_tab_splice_current_directory(trout_tab *tab)
{
  GPtrArray *directories;
  directories = g_ptr_array_new_with_free_func(g_object_unref);
  g_ptr_array_add(directories, g_object_ref(tab->context_file));
  trout_tab_splice_directories(tab, directories);
  g_ptr_array_unref(directories);
}
