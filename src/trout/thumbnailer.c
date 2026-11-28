#include "thumbnailer.h"

#include <errno.h>
#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib/gstdio.h>
#include <libopenraw-gnome/gdkpixbuf.h>
#include <libopenraw/rawfile.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <trout/sph/queue.h>
#include <trout/sph/thread-pool.c>

#define trout_thumbnail_kind_image 1
#define trout_thumbnail_kind_raw 2
#define trout_thumbnail_kind_video 3
#define trout_thumbnail_task_scan 4
#define trout_thumbnail_jpeg_quality 12
#define trout_thumbnail_update_batch_size 400
#define trout_thumbnail_update_delay_milliseconds 100

typedef struct trout_thumbnail_task trout_thumbnail_task;
typedef struct trout_thumbnail_update trout_thumbnail_update;
typedef struct trout_thumbnail_directory_scan trout_thumbnail_directory_scan;

struct trout_thumbnail_directory_scan {
  char *cache_directory_path;
  guint64 source_modified;
  guint pending_generations;
  gboolean scan_complete;
  gboolean succeeded;
};

struct trout_thumbnailer {
  sph_thread_pool_t pool;
  GMutex mutex;
  GHashTable *pending_files;
  GHashTable *pending_directories;
  GHashTable *directory_scans;
  GHashTable *pictures;
  GHashTable *cached_files;
  GHashTable *directory_files;
  GQueue updates;
  guint update_source_id;
  char *cache_directory;
  char **raw_extensions;
  gboolean stopping;
  gboolean pool_initialized;
};

struct trout_thumbnail_task {
  sph_thread_pool_task_t pool_task;
  trout_thumbnailer *thumbnailer;
  GFile *file;
  char *path;
  char *cache_path;
  GFileInfo *file_info;
  GPtrArray *file_infos;
  trout_thumbnail_task *followup;
  char *directory_path;
  guint kind;
  gboolean load_only;
  gboolean generation_complete;
  gboolean texture_attempted;
  gboolean texture_published;
  gboolean directory_pending_removed;
};

struct trout_thumbnail_update {
  char *path;
  GdkTexture *texture;
};

char *trout_thumbnailer_video_extensions[] = {
  "mp4", "wmv", "mkv", "avi", "mov", "webm", "m4v", "mpg", "mpeg", "ogv", "flv", "3gp", "ts", "m2ts", 0
};

void trout_thumbnailer_task_run(sph_thread_pool_task_t *pool_task);
void trout_thumbnailer_task_destroy(trout_thumbnail_task *task);
void trout_thumbnailer_scan_directory(trout_thumbnail_task *task);
status_t trout_thumbnailer_process_file(trout_thumbnail_task *task);
status_t trout_thumbnailer_generate_file(trout_thumbnail_task *task, char *path, GFileInfo *file_info, char *cache_path);
status_t trout_thumbnailer_generate_video(char *path, GdkPixbuf **pixbuf_out);
status_t trout_thumbnailer_new_temp_path(trout_thumbnailer *thumbnailer, char **path_out);
status_t trout_thumbnailer_save_pixbuf(trout_thumbnailer *thumbnailer, GdkPixbuf *pixbuf, char *cache_path, char *path, GFileInfo *file_info);
GdkPixbuf *trout_thumbnailer_scale_pixbuf(GdkPixbuf *pixbuf);
gboolean trout_thumbnailer_cache_valid(GFileInfo *cache_info, GFileInfo *source_info);
guint trout_thumbnailer_file_kind(trout_thumbnailer *thumbnailer, char *name);
gboolean trout_thumbnailer_has_pictures(trout_thumbnailer *thumbnailer, char *path);
status_t trout_thumbnailer_schedule_file(trout_thumbnailer *thumbnailer, GFile *file, char *cache_path, GFileInfo *file_info, guint kind);
status_t trout_thumbnailer_schedule_cache_load(trout_thumbnailer *thumbnailer, char *path, char *cache_path, guint kind);
status_t trout_thumbnailer_schedule_file_task(trout_thumbnailer *thumbnailer, trout_thumbnail_task *task, gboolean regenerate);
char *trout_thumbnailer_cache_directory_path(trout_thumbnailer *thumbnailer, char *directory_path);
char *trout_thumbnailer_cache_file_path(char *cache_directory_path, char *file_path);
gboolean trout_thumbnailer_directory_mtime(char *path, guint64 *seconds);
gboolean trout_thumbnailer_set_directory_mtime(char *path, guint64 seconds);
GHashTable *trout_thumbnailer_read_cache_directory(char *path, gboolean read_mtimes, gboolean *read_complete);
void trout_thumbnailer_scan_file(trout_thumbnail_task *task, GFile *directory, GFileInfo *file_info, char *cache_directory_path, GHashTable *cache_entries, GHashTable *expected_entries, GHashTable *valid_files, gboolean directory_changed, gboolean *validation_complete);
void trout_thumbnailer_publish_texture(trout_thumbnailer *thumbnailer, char *path, GdkTexture *texture);
gboolean trout_thumbnailer_deliver_updates(gpointer user_data);
void trout_thumbnailer_update_destroy(trout_thumbnail_update *update);
void trout_thumbnailer_directory_scan_destroy(trout_thumbnail_directory_scan *scan);
void trout_thumbnailer_finish_directory_scan(trout_thumbnailer *thumbnailer, char *directory_path, gboolean generation_finished, gboolean succeeded);

status_t
trout_thumbnailer_create(trout_thumbnailer **thumbnailer_out)
{
  trout_thumbnailer *thumbnailer;
  guint worker_count;
  int error;
  *thumbnailer_out = 0;
  thumbnailer = g_new0(trout_thumbnailer, 1);
  g_mutex_init(&thumbnailer->mutex);
  thumbnailer->pending_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, 0);
  thumbnailer->pending_directories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, 0);
  thumbnailer->directory_scans = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)trout_thumbnailer_directory_scan_destroy);
  thumbnailer->pictures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
  thumbnailer->cached_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  thumbnailer->directory_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
  g_queue_init(&thumbnailer->updates);
  thumbnailer->cache_directory = g_build_filename(g_get_user_cache_dir(), "trout", "thumbnails", (char *)0);
  if (g_mkdir_with_parents(thumbnailer->cache_directory, 0700) != 0) {
    g_warning("Could not create thumbnail cache directory %s: %s", thumbnailer->cache_directory, g_strerror(errno));
    trout_thumbnailer_destroy(thumbnailer);
    return trout_status_error;
  }
  thumbnailer->raw_extensions = g_strdupv((char **)or_get_file_extensions());
  worker_count = g_get_num_processors();
  if (worker_count > 2) worker_count -= 2;
  else worker_count = 1;
  if (worker_count > sph_thread_pool_thread_limit) worker_count = sph_thread_pool_thread_limit;
  error = sph_thread_pool_init(worker_count, &thumbnailer->pool);
  if (error != 0) {
    g_warning("Could not start thumbnail workers: %s", g_strerror(error));
    trout_thumbnailer_destroy(thumbnailer);
    return trout_status_error;
  }
  thumbnailer->pool_initialized = TRUE;
  *thumbnailer_out = thumbnailer;
  return trout_status_success;
}

status_t
trout_thumbnailer_stop(trout_thumbnailer *thumbnailer)
{
  int error;
  g_mutex_lock(&thumbnailer->mutex);
  thumbnailer->stopping = TRUE;
  g_mutex_unlock(&thumbnailer->mutex);
  if (!thumbnailer->pool_initialized) return trout_status_success;
  error = sph_thread_pool_finish(&thumbnailer->pool, 0, 0);
  if (error != 0) {
    g_warning("Could not stop thumbnail workers: %s", g_strerror(error));
    return trout_status_error;
  }
  thumbnailer->pool_initialized = FALSE;
  return trout_status_success;
}

void
trout_thumbnailer_destroy(gpointer data)
{
  trout_thumbnailer *thumbnailer;
  trout_thumbnail_update *update;
  thumbnailer = data;
  if (thumbnailer->pool_initialized) trout_thumbnailer_stop(thumbnailer);
  if (thumbnailer->update_source_id != 0) g_source_remove(thumbnailer->update_source_id);
  while (!g_queue_is_empty(&thumbnailer->updates)) {
    update = g_queue_pop_head(&thumbnailer->updates);
    trout_thumbnailer_update_destroy(update);
  }
  g_hash_table_unref(thumbnailer->pending_files);
  g_hash_table_unref(thumbnailer->pending_directories);
  g_hash_table_unref(thumbnailer->directory_scans);
  g_hash_table_unref(thumbnailer->pictures);
  g_hash_table_unref(thumbnailer->cached_files);
  g_hash_table_unref(thumbnailer->directory_files);
  g_strfreev(thumbnailer->raw_extensions);
  g_free(thumbnailer->cache_directory);
  g_mutex_clear(&thumbnailer->mutex);
  g_free(thumbnailer);
}

status_t
trout_thumbnailer_schedule_file(trout_thumbnailer *thumbnailer, GFile *file, char *cache_path, GFileInfo *file_info, guint kind)
{
  trout_thumbnail_task *task;
  char *path;
  path = g_file_get_path(file);
  if (path == 0) return trout_status_success;
  task = g_new0(trout_thumbnail_task, 1);
  task->thumbnailer = thumbnailer;
  task->file = g_object_ref(file);
  task->path = path;
  task->cache_path = g_strdup(cache_path);
  task->file_info = file_info != 0 ? g_object_ref(file_info) : 0;
  task->kind = kind;
  task->directory_path = g_path_get_dirname(path);
  task->pool_task.f = trout_thumbnailer_task_run;
  return trout_thumbnailer_schedule_file_task(thumbnailer, task, TRUE);
}

status_t
trout_thumbnailer_schedule_cache_load(trout_thumbnailer *thumbnailer, char *path, char *cache_path, guint kind)
{
  trout_thumbnail_task *task;
  task = g_new0(trout_thumbnail_task, 1);
  task->thumbnailer = thumbnailer;
  task->path = g_strdup(path);
  task->cache_path = g_strdup(cache_path);
  task->kind = kind;
  task->load_only = TRUE;
  task->pool_task.f = trout_thumbnailer_task_run;
  return trout_thumbnailer_schedule_file_task(thumbnailer, task, FALSE);
}

status_t
trout_thumbnailer_schedule_file_task(trout_thumbnailer *thumbnailer, trout_thumbnail_task *task, gboolean regenerate)
{
  trout_thumbnail_task *pending_task;
  trout_thumbnail_directory_scan *scan;
  int error;
  g_mutex_lock(&thumbnailer->mutex);
  pending_task = g_hash_table_lookup(thumbnailer->pending_files, task->path);
  if (thumbnailer->stopping) {
    g_mutex_unlock(&thumbnailer->mutex);
    trout_thumbnailer_task_destroy(task);
    return trout_status_error;
  }
  if (pending_task != 0) {
    if (regenerate && pending_task->load_only && pending_task->followup == 0) {
      if (task->directory_path != 0) {
        scan = g_hash_table_lookup(thumbnailer->directory_scans, task->directory_path);
        if (scan != 0) scan->pending_generations += 1;
      }
      pending_task->followup = task;
      g_mutex_unlock(&thumbnailer->mutex);
      return trout_status_success;
    }
    g_mutex_unlock(&thumbnailer->mutex);
    trout_thumbnailer_task_destroy(task);
    return trout_status_success;
  }
  g_hash_table_insert(thumbnailer->pending_files, g_strdup(task->path), task);
  if (regenerate && task->directory_path != 0) {
    scan = g_hash_table_lookup(thumbnailer->directory_scans, task->directory_path);
    if (scan != 0) scan->pending_generations += 1;
  }
  g_mutex_unlock(&thumbnailer->mutex);
  error = sph_thread_pool_enqueue(&thumbnailer->pool, &task->pool_task);
  if (error != 0) {
    g_mutex_lock(&thumbnailer->mutex);
    if (g_hash_table_lookup(thumbnailer->pending_files, task->path) == task) {
      g_hash_table_remove(thumbnailer->pending_files, task->path);
    }
    g_mutex_unlock(&thumbnailer->mutex);
    if (regenerate && task->directory_path != 0) {
      trout_thumbnailer_finish_directory_scan(thumbnailer, task->directory_path, TRUE, FALSE);
    }
    trout_thumbnailer_task_destroy(task);
    return trout_status_error;
  }
  return trout_status_success;
}

static status_t
trout_thumbnailer_schedule_directory_files(trout_thumbnailer *thumbnailer, GFile *directory, GPtrArray *file_infos)
{
  trout_thumbnail_task *task;
  char *path;
  gboolean stopping;
  int error;
  path = g_file_get_path(directory);
  if (path == 0) return trout_status_success;
  task = g_new0(trout_thumbnail_task, 1);
  task->thumbnailer = thumbnailer;
  task->file = g_object_ref(directory);
  task->path = path;
  task->kind = trout_thumbnail_task_scan;
  task->pool_task.f = trout_thumbnailer_task_run;
  if (file_infos != 0) {
    task->file_infos = g_ptr_array_ref(file_infos);
  }
  g_mutex_lock(&thumbnailer->mutex);
  stopping = thumbnailer->stopping;
  if (stopping || g_hash_table_contains(thumbnailer->pending_directories, path)) {
    g_mutex_unlock(&thumbnailer->mutex);
    trout_thumbnailer_task_destroy(task);
    return stopping ? trout_status_error : trout_status_success;
  }
  g_hash_table_add(thumbnailer->pending_directories, g_strdup(path));
  g_mutex_unlock(&thumbnailer->mutex);
  error = sph_thread_pool_enqueue(&thumbnailer->pool, &task->pool_task);
  if (error != 0) {
    g_mutex_lock(&thumbnailer->mutex);
    g_hash_table_remove(thumbnailer->pending_directories, path);
    g_mutex_unlock(&thumbnailer->mutex);
    trout_thumbnailer_task_destroy(task);
    return trout_status_error;
  }
  return trout_status_success;
}

status_t
trout_thumbnailer_schedule_directory(trout_thumbnailer *thumbnailer, GFile *directory)
{
  return trout_thumbnailer_schedule_directory_files(thumbnailer, directory, 0);
}

status_t
trout_thumbnailer_schedule_directory_info(trout_thumbnailer *thumbnailer, GFile *directory, GPtrArray *file_infos)
{
  return trout_thumbnailer_schedule_directory_files(thumbnailer, directory, file_infos);
}

status_t
trout_thumbnailer_bind_picture(trout_thumbnailer *thumbnailer, GFile *file, char *name, GtkPicture *picture)
{
  GPtrArray *pictures;
  char *path;
  char *cache_path;
  char *directory_path;
  guint kind;
  kind = trout_thumbnailer_file_kind(thumbnailer, name);
  if (kind == 0) return trout_status_success;
  path = g_file_get_path(file);
  if (path == 0) return trout_status_success;
  directory_path = g_path_get_dirname(path);
  cache_path = 0;
  g_mutex_lock(&thumbnailer->mutex);
  pictures = g_hash_table_lookup(thumbnailer->pictures, path);
  if (pictures == 0) {
    pictures = g_ptr_array_new();
    g_hash_table_insert(thumbnailer->pictures, g_strdup(path), pictures);
  }
  g_ptr_array_add(pictures, picture);
  if (!g_hash_table_contains(thumbnailer->pending_directories, directory_path)) {
    cache_path = g_strdup(g_hash_table_lookup(thumbnailer->cached_files, path));
  }
  g_mutex_unlock(&thumbnailer->mutex);
  g_object_set_data_full(G_OBJECT(picture), "trout_thumbnail_path", g_strdup(path), g_free);
  if (cache_path != 0) {
    if (trout_thumbnailer_schedule_cache_load(thumbnailer, path, cache_path, kind) != trout_status_success) {
      trout_thumbnailer_unbind_picture(thumbnailer, picture);
      g_free(cache_path);
      g_free(directory_path);
      g_free(path);
      return trout_status_error;
    }
    g_free(cache_path);
  }
  g_free(directory_path);
  g_free(path);
  return trout_status_success;
}

void
trout_thumbnailer_unbind_picture(trout_thumbnailer *thumbnailer, GtkPicture *picture)
{
  GPtrArray *pictures;
  char *path;
  path = g_object_get_data(G_OBJECT(picture), "trout_thumbnail_path");
  g_mutex_lock(&thumbnailer->mutex);
  pictures = g_hash_table_lookup(thumbnailer->pictures, path);
  g_ptr_array_remove_fast(pictures, picture);
  if (pictures->len == 0) g_hash_table_remove(thumbnailer->pictures, path);
  g_mutex_unlock(&thumbnailer->mutex);
  g_object_set_data(G_OBJECT(picture), "trout_thumbnail_path", 0);
  gtk_picture_set_paintable(picture, 0);
}

void
trout_thumbnailer_task_run(sph_thread_pool_task_t *pool_task)
{
  trout_thumbnail_task *task;
  trout_thumbnail_task *followup;
  trout_thumbnail_task *discarded_task;
  gboolean stopping;
  int error;
  task = (trout_thumbnail_task *)pool_task;
  g_mutex_lock(&task->thumbnailer->mutex);
  stopping = task->thumbnailer->stopping;
  g_mutex_unlock(&task->thumbnailer->mutex);
  if (!stopping) {
    if (task->kind == trout_thumbnail_task_scan) trout_thumbnailer_scan_directory(task);
    else trout_thumbnailer_process_file(task);
  }
  if (task->kind != trout_thumbnail_task_scan) {
    g_mutex_lock(&task->thumbnailer->mutex);
    followup = task->followup;
    task->followup = 0;
    stopping = task->thumbnailer->stopping;
    discarded_task = 0;
    if (g_hash_table_lookup(task->thumbnailer->pending_files, task->path) == task) {
      if (followup != 0 && !stopping) {
        g_hash_table_replace(task->thumbnailer->pending_files, g_strdup(task->path), followup);
      } else g_hash_table_remove(task->thumbnailer->pending_files, task->path);
    } else {
      discarded_task = followup;
      followup = 0;
    }
    g_mutex_unlock(&task->thumbnailer->mutex);
    if (discarded_task != 0) trout_thumbnailer_task_destroy(discarded_task);
    if (followup != 0 && stopping) {
      trout_thumbnailer_task_destroy(followup);
      followup = 0;
    }
    if (followup != 0) {
      error = sph_thread_pool_enqueue(&task->thumbnailer->pool, &followup->pool_task);
      if (error != 0) {
        g_mutex_lock(&task->thumbnailer->mutex);
        if (g_hash_table_lookup(task->thumbnailer->pending_files, followup->path) == followup) {
          g_hash_table_remove(task->thumbnailer->pending_files, followup->path);
        }
        g_mutex_unlock(&task->thumbnailer->mutex);
        trout_thumbnailer_task_destroy(followup);
      }
    }
    if (!stopping && !task->load_only && task->generation_complete && !task->texture_attempted &&
        !task->texture_published &&
        trout_thumbnailer_has_pictures(task->thumbnailer, task->path)) {
      trout_thumbnailer_schedule_cache_load(task->thumbnailer, task->path, task->cache_path, task->kind);
    }
    if (task->directory_path != 0) {
      trout_thumbnailer_finish_directory_scan(task->thumbnailer, task->directory_path, TRUE, task->generation_complete);
    }
  } else {
    if (!task->directory_pending_removed) {
      g_mutex_lock(&task->thumbnailer->mutex);
      g_hash_table_remove(task->thumbnailer->pending_directories, task->path);
      g_mutex_unlock(&task->thumbnailer->mutex);
    }
  }
  trout_thumbnailer_task_destroy(task);
}

void
trout_thumbnailer_task_destroy(trout_thumbnail_task *task)
{
  if (task->followup != 0) trout_thumbnailer_task_destroy(task->followup);
  if (task->file != 0) g_object_unref(task->file);
  if (task->file_info != 0) g_object_unref(task->file_info);
  if (task->file_infos != 0) g_ptr_array_unref(task->file_infos);
  g_free(task->path);
  g_free(task->cache_path);
  g_free(task->directory_path);
  g_free(task);
}

char *
trout_thumbnailer_cache_directory_path(trout_thumbnailer *thumbnailer, char *directory_path)
{
  char *checksum;
  char *path;
  checksum = g_compute_checksum_for_string(G_CHECKSUM_MD5, directory_path, -1);
  path = g_build_filename(thumbnailer->cache_directory, checksum, (char *)0);
  g_free(checksum);
  return path;
}

char *
trout_thumbnailer_cache_file_path(char *cache_directory_path, char *file_path)
{
  char *checksum;
  char *name;
  char *path;
  checksum = g_compute_checksum_for_string(G_CHECKSUM_MD5, file_path, -1);
  name = g_strconcat(checksum, ".jpg", (char *)0);
  path = g_build_filename(cache_directory_path, name, (char *)0);
  g_free(checksum);
  g_free(name);
  return path;
}

gboolean
trout_thumbnailer_directory_mtime(char *path, guint64 *seconds)
{
  struct stat info;
  if (g_stat(path, &info) != 0) return FALSE;
  *seconds = (guint64)info.st_mtim.tv_sec;
  return TRUE;
}

gboolean
trout_thumbnailer_set_directory_mtime(char *path, guint64 seconds)
{
  struct timespec times[2] = {0};
  times[0].tv_nsec = UTIME_OMIT;
  times[1].tv_sec = (time_t)seconds;
  return utimensat(AT_FDCWD, path, times, 0) == 0;
}

GHashTable *
trout_thumbnailer_read_cache_directory(char *path, gboolean read_mtimes, gboolean *read_complete)
{
  GFile *directory;
  GFileEnumerator *enumerator;
  GFileInfo *file_info;
  GHashTable *entries;
  GError *error;
  const char *attributes;
  char *name;
  entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  *read_complete = FALSE;
  directory = g_file_new_for_path(path);
  error = 0;
  attributes = read_mtimes ? "standard::name,time::modified" : "standard::name";
  enumerator = g_file_enumerate_children(directory, attributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, 0, &error);
  if (enumerator == 0) {
    if (error != 0) {
      g_debug("Could not enumerate thumbnail cache %s: %s", path, error->message);
      g_error_free(error);
    }
    g_object_unref(directory);
    return entries;
  }
  while ((file_info = g_file_enumerator_next_file(enumerator, 0, &error)) != 0) {
    name = (char *)g_file_info_get_name(file_info);
    g_hash_table_insert(entries, g_strdup(name), file_info);
  }
  if (error != 0) {
    g_debug("Could not finish enumerating thumbnail cache %s: %s", path, error->message);
    g_error_free(error);
  } else *read_complete = TRUE;
  g_file_enumerator_close(enumerator, 0, 0);
  g_object_unref(enumerator);
  g_object_unref(directory);
  return entries;
}

void
trout_thumbnailer_directory_scan_destroy(trout_thumbnail_directory_scan *scan)
{
  g_free(scan->cache_directory_path);
  g_free(scan);
}

void
trout_thumbnailer_finish_directory_scan(trout_thumbnailer *thumbnailer, char *directory_path, gboolean generation_finished, gboolean succeeded)
{
  trout_thumbnail_directory_scan *scan;
  char *cache_directory_path;
  guint64 source_modified;
  cache_directory_path = 0;
  source_modified = 0;
  g_mutex_lock(&thumbnailer->mutex);
  scan = g_hash_table_lookup(thumbnailer->directory_scans, directory_path);
  if (scan != 0) {
    if (generation_finished) {
      scan->pending_generations -= 1;
      if (!succeeded) scan->succeeded = FALSE;
    } else {
      scan->scan_complete = TRUE;
      if (!succeeded) scan->succeeded = FALSE;
    }
    if (scan->scan_complete && scan->pending_generations == 0) {
      if (scan->succeeded) {
        cache_directory_path = g_strdup(scan->cache_directory_path);
        source_modified = scan->source_modified;
      }
      g_hash_table_remove(thumbnailer->pending_directories, directory_path);
      g_hash_table_remove(thumbnailer->directory_scans, directory_path);
    }
  }
  g_mutex_unlock(&thumbnailer->mutex);
  if (cache_directory_path != 0) {
    if (!trout_thumbnailer_set_directory_mtime(cache_directory_path, source_modified)) {
      g_debug("Could not set thumbnail cache directory mtime %s: %s", cache_directory_path, g_strerror(errno));
    }
    g_free(cache_directory_path);
  }
}

static GFileInfo *
trout_thumbnailer_get_source_info(GFile *file, GFileInfo *file_info, GError **error)
{
  if (file_info != 0 && g_file_info_has_attribute(file_info, "time::modified") &&
      g_file_info_get_file_type(file_info) == G_FILE_TYPE_REGULAR) return g_object_ref(file_info);
  return g_file_query_info(file, "standard::type,time::modified", G_FILE_QUERY_INFO_NONE, 0, error);
}

gboolean
trout_thumbnailer_cache_valid(GFileInfo *cache_info, GFileInfo *source_info)
{
  return cache_info != 0 && g_file_info_has_attribute(cache_info, "time::modified") &&
      g_file_info_has_attribute(source_info, "time::modified") &&
      g_file_info_get_attribute_uint64(cache_info, "time::modified") ==
          g_file_info_get_attribute_uint64(source_info, "time::modified");
}

static void
trout_thumbnailer_update_cache_index(trout_thumbnailer *thumbnailer, char *directory_path, GHashTable *valid_files)
{
  GHashTable *old_files;
  GHashTable *new_files;
  GHashTableIter iterator;
  gpointer key;
  gpointer value;
  old_files = g_hash_table_lookup(thumbnailer->directory_files, directory_path);
  if (old_files != 0) {
    g_hash_table_iter_init(&iterator, old_files);
    while (g_hash_table_iter_next(&iterator, &key, 0)) g_hash_table_remove(thumbnailer->cached_files, key);
  }
  new_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, 0);
  g_hash_table_iter_init(&iterator, valid_files);
  while (g_hash_table_iter_next(&iterator, &key, &value)) {
    g_hash_table_add(new_files, g_strdup(key));
    g_hash_table_replace(thumbnailer->cached_files, g_strdup(key), g_strdup(value));
  }
  g_hash_table_replace(thumbnailer->directory_files, g_strdup(directory_path), new_files);
}

void
trout_thumbnailer_scan_file(trout_thumbnail_task *task, GFile *directory, GFileInfo *file_info, char *cache_directory_path, GHashTable *cache_entries, GHashTable *expected_entries, GHashTable *valid_files, gboolean directory_changed, gboolean *validation_complete)
{
  GFile *file;
  GFileInfo *source_info;
  GFileInfo *cache_info;
  GError *error;
  char *name;
  char *path;
  char *cache_path;
  char *cache_name;
  GFile *info_file;
  guint kind;
  gboolean cached;
  name = (char *)g_file_info_get_name(file_info);
  kind = trout_thumbnailer_file_kind(task->thumbnailer, name);
  if (kind == 0) return;
  info_file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
  file = info_file != 0 ? g_object_ref(info_file) : g_file_get_child(directory, name);
  path = g_file_get_path(file);
  if (path == 0) {
    g_object_unref(file);
    return;
  }
  cache_path = trout_thumbnailer_cache_file_path(cache_directory_path, path);
  cache_name = g_path_get_basename(cache_path);
  g_hash_table_add(expected_entries, g_strdup(cache_name));
  cache_info = g_hash_table_lookup(cache_entries, cache_name);
  cached = cache_info != 0;
  source_info = 0;
  if (cached && !directory_changed) {
    g_hash_table_replace(valid_files, g_strdup(path), g_strdup(cache_path));
  } else {
    error = 0;
    source_info = trout_thumbnailer_get_source_info(file, file_info, &error);
    if (source_info == 0) {
      *validation_complete = FALSE;
      if (error != 0) {
        g_debug("Could not inspect thumbnail source %s: %s", path, error->message);
        g_error_free(error);
      }
    } else if (g_file_info_get_file_type(source_info) != G_FILE_TYPE_REGULAR) {
      if (cached) g_unlink(cache_path);
    } else if (cached && trout_thumbnailer_cache_valid(cache_info, source_info)) {
      g_hash_table_replace(valid_files, g_strdup(path), g_strdup(cache_path));
    } else {
      if (cached) g_unlink(cache_path);
      if (trout_thumbnailer_schedule_file(task->thumbnailer, file, cache_path, source_info, kind) != trout_status_success) {
        g_debug("Could not queue thumbnail generation for %s", path);
        *validation_complete = FALSE;
      } else {
        g_hash_table_replace(valid_files, g_strdup(path), g_strdup(cache_path));
      }
    }
    if (source_info != 0) g_object_unref(source_info);
  }
  g_free(cache_name);
  g_free(cache_path);
  g_free(path);
  g_object_unref(file);
}

void
trout_thumbnailer_scan_directory(trout_thumbnail_task *task)
{
  GFileEnumerator *enumerator;
  GFileInfo *file_info;
  GHashTable *cache_entries;
  GHashTable *expected_entries;
  GHashTable *valid_files;
  GHashTableIter iterator;
  GError *error;
  char *cache_directory_path;
  char *attributes;
  char *name;
  guint64 directory_seconds;
  guint64 cached_seconds;
  trout_thumbnail_directory_scan *scan;
  guint index;
  gboolean directory_changed;
  gboolean succeeded;
  gboolean cache_read_complete;
  gpointer key;
  gpointer value;
  valid_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  if (!trout_thumbnailer_directory_mtime(task->path, &directory_seconds)) {
    g_mutex_lock(&task->thumbnailer->mutex);
    trout_thumbnailer_update_cache_index(task->thumbnailer, task->path, valid_files);
    g_mutex_unlock(&task->thumbnailer->mutex);
    g_hash_table_unref(valid_files);
    return;
  }
  cache_directory_path = trout_thumbnailer_cache_directory_path(task->thumbnailer, task->path);
  if (g_mkdir_with_parents(cache_directory_path, 0700) != 0) {
    g_debug("Could not create thumbnail cache directory %s: %s", cache_directory_path, g_strerror(errno));
    g_mutex_lock(&task->thumbnailer->mutex);
    trout_thumbnailer_update_cache_index(task->thumbnailer, task->path, valid_files);
    g_mutex_unlock(&task->thumbnailer->mutex);
    g_free(cache_directory_path);
    g_hash_table_unref(valid_files);
    return;
  }
  directory_changed = !trout_thumbnailer_directory_mtime(cache_directory_path, &cached_seconds) ||
      cached_seconds != directory_seconds;
  scan = g_new0(trout_thumbnail_directory_scan, 1);
  scan->cache_directory_path = g_strdup(cache_directory_path);
  scan->source_modified = directory_seconds;
  scan->succeeded = TRUE;
  g_mutex_lock(&task->thumbnailer->mutex);
  g_hash_table_replace(task->thumbnailer->directory_scans, g_strdup(task->path), scan);
  g_mutex_unlock(&task->thumbnailer->mutex);
  task->directory_pending_removed = TRUE;
  cache_entries = trout_thumbnailer_read_cache_directory(cache_directory_path, directory_changed, &cache_read_complete);
  expected_entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, 0);
  succeeded = cache_read_complete;
  if (task->file_infos != 0) {
    index = 0;
    while (index < task->file_infos->len) {
      file_info = g_ptr_array_index(task->file_infos, index);
      trout_thumbnailer_scan_file(task, task->file, file_info, cache_directory_path,
          cache_entries, expected_entries, valid_files, directory_changed, &succeeded);
      index += 1;
    }
  } else {
    attributes = g_strdup(directory_changed ?
        "standard::name,standard::type,time::modified" : "standard::name,standard::type");
    error = 0;
    enumerator = g_file_enumerate_children(task->file, attributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, 0, &error);
    g_free(attributes);
    if (enumerator == 0) {
      succeeded = FALSE;
      if (error != 0) {
        g_debug("Could not enumerate thumbnail directory %s: %s", task->path, error->message);
        g_error_free(error);
      }
    } else {
      while ((file_info = g_file_enumerator_next_file(enumerator, 0, &error)) != 0) {
        trout_thumbnailer_scan_file(task, task->file, file_info, cache_directory_path,
            cache_entries, expected_entries, valid_files, directory_changed, &succeeded);
        g_object_unref(file_info);
      }
      if (error != 0) {
        succeeded = FALSE;
        g_debug("Could not finish enumerating thumbnail directory %s: %s", task->path, error->message);
        g_error_free(error);
      }
      g_file_enumerator_close(enumerator, 0, 0);
      g_object_unref(enumerator);
    }
  }
  if (succeeded) {
    g_hash_table_iter_init(&iterator, cache_entries);
    while (g_hash_table_iter_next(&iterator, &key, &value)) {
      name = key;
      if (g_str_has_suffix(name, ".jpg") && !g_hash_table_contains(expected_entries, name)) {
        char *stale_path = g_build_filename(cache_directory_path, name, (char *)0);
        g_unlink(stale_path);
        g_free(stale_path);
      }
    }
  }
  g_mutex_lock(&task->thumbnailer->mutex);
  trout_thumbnailer_update_cache_index(task->thumbnailer, task->path, valid_files);
  g_mutex_unlock(&task->thumbnailer->mutex);
  g_hash_table_iter_init(&iterator, valid_files);
  while (g_hash_table_iter_next(&iterator, &key, &value)) {
    name = g_path_get_basename(key);
    if (trout_thumbnailer_has_pictures(task->thumbnailer, key)) {
      guint kind = trout_thumbnailer_file_kind(task->thumbnailer, name);
      if (trout_thumbnailer_schedule_cache_load(task->thumbnailer, key, value, kind) != trout_status_success) {
        g_debug("Could not load thumbnail %s", (char *)key);
      }
    }
    g_free(name);
  }
  trout_thumbnailer_finish_directory_scan(task->thumbnailer, task->path, FALSE, succeeded);
  g_hash_table_unref(valid_files);
  g_hash_table_unref(expected_entries);
  g_hash_table_unref(cache_entries);
  g_free(cache_directory_path);
}

status_t
trout_thumbnailer_process_file(trout_thumbnail_task *task)
{
  GFileInfo *file_info;
  GdkTexture *texture;
  GError *error;
  status_t status;
  error = 0;
  texture = 0;
  status = trout_status_success;
  if (task->load_only) {
    texture = gdk_texture_new_from_filename(task->cache_path, &error);
    g_mutex_lock(&task->thumbnailer->mutex);
    status = task->followup == 0 ? trout_status_success : trout_status_error;
    g_mutex_unlock(&task->thumbnailer->mutex);
    if (status != trout_status_success && texture != 0) {
      g_object_unref(texture);
      texture = 0;
    }
  } else {
    file_info = trout_thumbnailer_get_source_info(task->file, task->file_info, &error);
    if (file_info == 0) {
      if (error != 0) {
        g_debug("Could not inspect thumbnail source %s: %s", task->path, error->message);
        g_error_free(error);
      }
      return trout_status_error;
    }
    if (g_file_info_get_file_type(file_info) != G_FILE_TYPE_REGULAR) {
      g_object_unref(file_info);
      return trout_status_success;
    }
    status = trout_thumbnailer_generate_file(task, task->path, file_info, task->cache_path);
    task->generation_complete = status == trout_status_success;
    if (status == trout_status_success && trout_thumbnailer_has_pictures(task->thumbnailer, task->path)) {
      task->texture_attempted = TRUE;
      texture = gdk_texture_new_from_filename(task->cache_path, &error);
    }
    g_object_unref(file_info);
  }
  if (texture == 0 && error != 0) {
    g_debug("Could not load thumbnail %s: %s", task->path, error->message);
    g_error_free(error);
    status = trout_status_error;
  } else if (texture != 0) {
    trout_thumbnailer_publish_texture(task->thumbnailer, task->path, texture);
    task->texture_published = TRUE;
  }
  return status;
}

status_t
trout_thumbnailer_generate_file(trout_thumbnail_task *task, char *path, GFileInfo *file_info, char *cache_path)
{
  GdkPixbuf *pixbuf;
  GdkPixbuf *oriented;
  GdkPixbuf *scaled;
  GError *error;
  status_t status;
  pixbuf = 0;
  oriented = 0;
  scaled = 0;
  error = 0;
  if (task->kind == trout_thumbnail_kind_raw) {
    pixbuf = or_gdkpixbuf_extract_rotated_thumbnail(path, trout_thumbnail_max_size);
    if (pixbuf == 0) {
      g_debug("Could not extract RAW preview from %s", task->path);
      return trout_status_error;
    }
  } else if (task->kind == trout_thumbnail_kind_video) {
    status = trout_thumbnailer_generate_video(path, &pixbuf);
    if (status != trout_status_success) return status;
  } else {
    pixbuf = gdk_pixbuf_new_from_file(path, &error);
    if (pixbuf == 0) {
      if (error != 0) {
        g_debug("Could not decode image %s: %s", task->path, error->message);
        g_error_free(error);
      }
      return trout_status_error;
    }
    oriented = gdk_pixbuf_apply_embedded_orientation(pixbuf);
    g_object_unref(pixbuf);
    if (oriented == 0) {
      g_debug("Could not apply image orientation for %s", task->path);
      return trout_status_error;
    }
    pixbuf = oriented;
  }
  scaled = trout_thumbnailer_scale_pixbuf(pixbuf);
  if (scaled == 0) {
      g_debug("Could not scale thumbnail for %s", task->path);
    g_object_unref(pixbuf);
    return trout_status_error;
  }
  status = trout_thumbnailer_save_pixbuf(task->thumbnailer, scaled, cache_path, task->path, file_info);
  g_object_unref(scaled);
  g_object_unref(pixbuf);
  return status;
}

status_t
trout_thumbnailer_generate_video(char *path, GdkPixbuf **pixbuf_out)
{
  char *temp_path;
  char *filter;
  char *duration_text;
  char *seek_time;
  char *error_text;
  char seek_buffer[G_ASCII_DTOSTR_BUF_SIZE];
  char *arguments[32];
  char *probe_arguments[10];
  GError *error;
  gint wait_status;
  gboolean spawned;
  gboolean succeeded;
  GdkPixbuf *pixbuf;
  guint argument_count;
  guint probe_argument_count;
  int fd;
  error = 0;
  probe_argument_count = 0;
  probe_arguments[probe_argument_count] = "ffprobe"; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = "-v"; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = "error"; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = "-show_entries"; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = "format=duration"; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = "-of"; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = "default=noprint_wrappers=1:nokey=1"; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = path; probe_argument_count += 1;
  probe_arguments[probe_argument_count] = 0;
  duration_text = 0;
  error_text = 0;
  spawned = g_spawn_sync(0, probe_arguments, 0, G_SPAWN_SEARCH_PATH, 0, 0, &duration_text, &error_text, &wait_status, &error);
  if (spawned) succeeded = g_spawn_check_wait_status(wait_status, &error);
  else succeeded = FALSE;
  g_clear_error(&error);
  g_free(error_text);
  if (!succeeded) {
    g_free(duration_text);
    return trout_status_error;
  }
  g_ascii_dtostr(seek_buffer, sizeof(seek_buffer), g_ascii_strtod(duration_text, 0) * 0.25);
  g_free(duration_text);
  seek_time = g_strdup(seek_buffer);
  temp_path = g_build_filename(g_get_user_cache_dir(), "trout-video-XXXXXX", (char *)0);
  fd = g_mkstemp(temp_path);
  if (fd < 0) {
    g_warning("Could not create temporary video thumbnail: %s", g_strerror(errno));
    g_free(temp_path);
    g_free(seek_time);
    return trout_status_error;
  }
  if (close(fd) != 0) {
    g_unlink(temp_path);
    g_free(temp_path);
    g_free(seek_time);
    return trout_status_error;
  }
  filter = g_strdup_printf("thumbnail=100,scale=w='min(%u,iw)':h='min(%u,ih)':force_original_aspect_ratio=decrease",
      trout_thumbnail_max_size, trout_thumbnail_max_size);
  argument_count = 0;
  arguments[argument_count] = "ffmpeg"; argument_count += 1;
  arguments[argument_count] = "-nostdin"; argument_count += 1;
  arguments[argument_count] = "-hide_banner"; argument_count += 1;
  arguments[argument_count] = "-loglevel"; argument_count += 1;
  arguments[argument_count] = "error"; argument_count += 1;
  arguments[argument_count] = "-filter_threads"; argument_count += 1;
  arguments[argument_count] = "1"; argument_count += 1;
  arguments[argument_count] = "-threads"; argument_count += 1;
  arguments[argument_count] = "1"; argument_count += 1;
  arguments[argument_count] = "-ss"; argument_count += 1;
  arguments[argument_count] = seek_time; argument_count += 1;
  arguments[argument_count] = "-i"; argument_count += 1;
  arguments[argument_count] = path; argument_count += 1;
  arguments[argument_count] = "-map"; argument_count += 1;
  arguments[argument_count] = "0:V:0"; argument_count += 1;
  arguments[argument_count] = "-vf"; argument_count += 1;
  arguments[argument_count] = filter; argument_count += 1;
  arguments[argument_count] = "-frames:v"; argument_count += 1;
  arguments[argument_count] = "1"; argument_count += 1;
  arguments[argument_count] = "-an"; argument_count += 1;
  arguments[argument_count] = "-threads"; argument_count += 1;
  arguments[argument_count] = "1"; argument_count += 1;
  arguments[argument_count] = "-f"; argument_count += 1;
  arguments[argument_count] = "image2"; argument_count += 1;
  arguments[argument_count] = "-vcodec"; argument_count += 1;
  arguments[argument_count] = "png"; argument_count += 1;
  arguments[argument_count] = "-update"; argument_count += 1;
  arguments[argument_count] = "1"; argument_count += 1;
  arguments[argument_count] = "-y"; argument_count += 1;
  arguments[argument_count] = temp_path; argument_count += 1;
  arguments[argument_count] = 0;
  error_text = 0;
  spawned = g_spawn_sync(0, arguments, 0, G_SPAWN_SEARCH_PATH, 0, 0, 0, &error_text, &wait_status, &error);
  g_free(filter);
  g_free(seek_time);
  if (spawned) succeeded = g_spawn_check_wait_status(wait_status, &error);
  else succeeded = FALSE;
  if (!succeeded) {
    if (error != 0) {
      g_debug("FFmpeg could not create a thumbnail for %s: %s", path, error->message);
      g_error_free(error);
    }
    if (error_text != 0 && error_text[0] != '\0') g_debug("FFmpeg output: %s", error_text);
    g_free(error_text);
    g_unlink(temp_path);
    g_free(temp_path);
    return trout_status_error;
  }
  pixbuf = gdk_pixbuf_new_from_file(temp_path, &error);
  g_free(error_text);
  g_unlink(temp_path);
  g_free(temp_path);
  if (pixbuf == 0) {
    if (error != 0) {
      g_debug("Could not read FFmpeg thumbnail: %s", error->message);
      g_error_free(error);
    }
    return trout_status_error;
  }
  *pixbuf_out = pixbuf;
  return trout_status_success;
}

status_t
trout_thumbnailer_new_temp_path(trout_thumbnailer *thumbnailer, char **path_out)
{
  int fd;
  *path_out = g_build_filename(thumbnailer->cache_directory, "trout-XXXXXX", (char *)0);
  fd = g_mkstemp(*path_out);
  if (fd < 0) {
    g_warning("Could not create temporary thumbnail: %s", g_strerror(errno));
    g_free(*path_out);
    *path_out = 0;
    return trout_status_error;
  }
  if (close(fd) != 0) {
    g_unlink(*path_out);
    g_free(*path_out);
    *path_out = 0;
    return trout_status_error;
  }
  return trout_status_success;
}

status_t
trout_thumbnailer_save_pixbuf(trout_thumbnailer *thumbnailer, GdkPixbuf *pixbuf, char *cache_path, char *path, GFileInfo *file_info)
{
  GdkPixbuf *opaque_pixbuf;
  GdkPixbuf *save_pixbuf;
  char *temp_path;
  char *quality;
  char *keys[2];
  char *values[2];
  GError *error;
  guint64 modified;
  struct timespec times[2] = {0};
  int width;
  int height;
  gboolean saved;
  status_t status;
  temp_path = 0;
  opaque_pixbuf = 0;
  save_pixbuf = pixbuf;
  error = 0;
  modified = g_file_info_get_attribute_uint64(file_info, "time::modified");
  quality = g_strdup_printf("%d", trout_thumbnail_jpeg_quality);
  keys[0] = "quality";
  keys[1] = 0;
  values[0] = quality;
  values[1] = 0;
  status = trout_status_success;
  if (gdk_pixbuf_get_has_alpha(pixbuf)) {
    width = gdk_pixbuf_get_width(pixbuf);
    height = gdk_pixbuf_get_height(pixbuf);
    opaque_pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width, height);
    if (opaque_pixbuf == 0) {
      g_debug("Could not prepare opaque thumbnail for %s", path);
      status = trout_status_error;
    } else {
      gdk_pixbuf_fill(opaque_pixbuf, 0x000000ff);
      gdk_pixbuf_composite(pixbuf, opaque_pixbuf, 0, 0, width, height, 0.0, 0.0, 1.0, 1.0,
          GDK_INTERP_BILINEAR, 255);
      save_pixbuf = opaque_pixbuf;
    }
  }
  if (status == trout_status_success) status = trout_thumbnailer_new_temp_path(thumbnailer, &temp_path);
  if (status == trout_status_success) {
    saved = gdk_pixbuf_savev(save_pixbuf, temp_path, "jpeg", keys, values, &error);
    if (!saved) {
      if (error != 0) {
        g_debug("Could not save thumbnail for %s: %s", path, error->message);
        g_error_free(error);
      }
      status = trout_status_error;
    } else if (g_rename(temp_path, cache_path) != 0) {
      g_debug("Could not install thumbnail for %s: %s", path, g_strerror(errno));
      status = trout_status_error;
    }
  }
  if (status == trout_status_success) {
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = (time_t)modified;
    times[1].tv_nsec = 0;
    if (utimensat(AT_FDCWD, cache_path, times, 0) != 0) {
      g_debug("Could not set thumbnail timestamp for %s: %s", path, g_strerror(errno));
      g_unlink(cache_path);
      status = trout_status_error;
    }
  }
  if (temp_path != 0) {
    g_unlink(temp_path);
    g_free(temp_path);
  }
  if (opaque_pixbuf != 0) g_object_unref(opaque_pixbuf);
  g_free(quality);
  return status;
}

GdkPixbuf *
trout_thumbnailer_scale_pixbuf(GdkPixbuf *pixbuf)
{
  int source_width;
  int source_height;
  int width;
  int height;
  double scale;
  source_width = gdk_pixbuf_get_width(pixbuf);
  source_height = gdk_pixbuf_get_height(pixbuf);
  scale = (double)trout_thumbnail_max_size / source_width;
  if ((double)trout_thumbnail_max_size / source_height < scale) {
    scale = (double)trout_thumbnail_max_size / source_height;
  }
  if (scale >= 1.0) return g_object_ref(pixbuf);
  width = (int)(source_width * scale + 0.5);
  height = (int)(source_height * scale + 0.5);
  if (width < 1) width = 1;
  if (height < 1) height = 1;
  return gdk_pixbuf_scale_simple(pixbuf, width, height, GDK_INTERP_BILINEAR);
}

guint
trout_thumbnailer_file_kind(trout_thumbnailer *thumbnailer, char *name)
{
  char *suffix;
  char **extension;
  suffix = strrchr(name, '.');
  if (suffix == 0 || suffix[1] == '\0') return 0;
  suffix += 1;
  if (g_ascii_strcasecmp(suffix, "jpg") == 0 || g_ascii_strcasecmp(suffix, "jpeg") == 0 ||
      g_ascii_strcasecmp(suffix, "png") == 0 || g_ascii_strcasecmp(suffix, "webp") == 0) return trout_thumbnail_kind_image;
  extension = thumbnailer->raw_extensions;
  while (extension != 0 && *extension != 0) {
    if (g_ascii_strcasecmp(suffix, *extension[0] == '.' ? *extension + 1 : *extension) == 0) return trout_thumbnail_kind_raw;
    extension += 1;
  }
  extension = trout_thumbnailer_video_extensions;
  while (*extension != 0) {
    if (g_ascii_strcasecmp(suffix, *extension) == 0) return trout_thumbnail_kind_video;
    extension += 1;
  }
  return 0;
}

gboolean
trout_thumbnailer_has_pictures(trout_thumbnailer *thumbnailer, char *path)
{
  gboolean has_pictures;
  g_mutex_lock(&thumbnailer->mutex);
  has_pictures = g_hash_table_contains(thumbnailer->pictures, path);
  g_mutex_unlock(&thumbnailer->mutex);
  return has_pictures;
}

void
trout_thumbnailer_publish_texture(trout_thumbnailer *thumbnailer, char *path, GdkTexture *texture)
{
  trout_thumbnail_update *update;
  update = g_new0(trout_thumbnail_update, 1);
  update->path = g_strdup(path);
  update->texture = texture;
  g_mutex_lock(&thumbnailer->mutex);
  if (thumbnailer->stopping) {
    g_mutex_unlock(&thumbnailer->mutex);
    trout_thumbnailer_update_destroy(update);
    return;
  }
  g_queue_push_tail(&thumbnailer->updates, update);
  if (thumbnailer->update_source_id == 0) {
    thumbnailer->update_source_id = g_timeout_add_full(G_PRIORITY_DEFAULT_IDLE,
        trout_thumbnail_update_delay_milliseconds, trout_thumbnailer_deliver_updates, thumbnailer, 0);
  }
  g_mutex_unlock(&thumbnailer->mutex);
}

gboolean
trout_thumbnailer_deliver_updates(gpointer user_data)
{
  trout_thumbnailer *thumbnailer;
  trout_thumbnail_update *update;
  GPtrArray *pictures;
  GPtrArray *picture_snapshot;
  GtkPicture *picture;
  GtkWidget *overlay;
  GtkWidget *image;
  guint count;
  guint index;
  gboolean keep_source;
  GQueue batch = {0};
  thumbnailer = user_data;
  count = 0;
  g_mutex_lock(&thumbnailer->mutex);
  while (count < trout_thumbnail_update_batch_size && !g_queue_is_empty(&thumbnailer->updates)) {
    g_queue_push_tail(&batch, g_queue_pop_head(&thumbnailer->updates));
    count += 1;
  }
  g_mutex_unlock(&thumbnailer->mutex);
  while (!g_queue_is_empty(&batch)) {
    update = g_queue_pop_head(&batch);
    pictures = g_hash_table_lookup(thumbnailer->pictures, update->path);
    if (pictures != 0) {
      picture_snapshot = g_ptr_array_new_with_free_func(g_object_unref);
      index = 0;
      while (index < pictures->len) {
        picture = g_object_ref(g_ptr_array_index(pictures, index));
        g_ptr_array_add(picture_snapshot, picture);
        index += 1;
      }
      index = 0;
      while (index < picture_snapshot->len) {
        picture = g_ptr_array_index(picture_snapshot, index);
        gtk_picture_set_paintable(picture, GDK_PAINTABLE(update->texture));
        overlay = gtk_widget_get_parent(GTK_WIDGET(picture));
        image = gtk_overlay_get_child(GTK_OVERLAY(overlay));
        gtk_widget_set_visible(image, FALSE);
        index += 1;
      }
      g_ptr_array_unref(picture_snapshot);
    }
    trout_thumbnailer_update_destroy(update);
  }
  g_mutex_lock(&thumbnailer->mutex);
  keep_source = !g_queue_is_empty(&thumbnailer->updates);
  if (!keep_source) thumbnailer->update_source_id = 0;
  g_mutex_unlock(&thumbnailer->mutex);
  return keep_source ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

void
trout_thumbnailer_update_destroy(trout_thumbnail_update *update)
{
  g_free(update->path);
  if (update->texture != 0) g_object_unref(update->texture);
  g_free(update);
}
