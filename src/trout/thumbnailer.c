#include "thumbnailer.h"

#include <errno.h>
#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib/gstdio.h>
#include <libopenraw-gnome/gdkpixbuf.h>
#include <libopenraw/rawfile.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <trout/sph/queue.h>
#include <trout/sph/thread-pool.c>

#define trout_thumbnail_kind_image 1
#define trout_thumbnail_kind_raw 2
#define trout_thumbnail_kind_video 3
#define trout_thumbnail_task_scan 4
#define trout_thumbnail_jpeg_quality "15"
#define trout_thumbnail_texture_budget G_GUINT64_CONSTANT(1900000000)
#define trout_directory_metadata_budget G_GUINT64_CONSTANT(100000000)
#define trout_thumbnail_preload_limit (trout_thumbnail_texture_budget / (4 * trout_thumbnail_max_size * trout_thumbnail_max_size))
#define trout_thumbnail_update_batch_size 400
#define trout_thumbnail_update_delay_milliseconds 400

typedef struct trout_thumbnail_task trout_thumbnail_task;
typedef struct trout_thumbnail_update trout_thumbnail_update;
typedef struct trout_thumbnail_directory_scan trout_thumbnail_directory_scan;
typedef struct trout_thumbnail_entry trout_thumbnail_entry;
typedef struct trout_directory_cache_entry trout_directory_cache_entry;

struct trout_thumbnail_entry {
  gint references;
  trout_thumbnail_task *pending;
  trout_thumbnail_update *update;
  guint64 revision;
  char *path;
  char *cache_path;
  char *directory_path;
  trout_thumbnail_size size;
  GdkTexture *texture;
  guint64 bytes;
  GList lru_link;
};

struct trout_directory_cache_entry {
  char *path;
  trout_directory_snapshot *snapshot;
  GList lru_link;
};

struct trout_thumbnail_directory_scan {
  char *cache_directory_path;
  GPtrArray *preload_files;
  guint64 source_modified;
  guint pending_generations;
  guint sort_order;
  gboolean scan_complete;
  gboolean index_ready;
  gboolean succeeded;
  gboolean rescan_requested;
};

typedef struct {
  trout_thumbnail_layout_changed callback;
  gpointer data;
} trout_thumbnail_layout_watch;

struct trout_thumbnailer {
  sph_thread_pool_t pool;
  GMutex mutex;
  GHashTable *directory_scans;
  GHashTable *pictures;
  GHashTable *cached_files;
  GHashTable *directory_files;
  GHashTable *directory_snapshots;
  GQueue texture_lru;
  GQueue directory_lru;
  guint64 texture_bytes;
  guint64 directory_bytes;
  GQueue updates;
  GHashTable *layout_dirty_directories;
  GPtrArray *layout_watchers;
  gint64 last_layout_publication;
  guint update_source_id;
  char *cache_directory;
  char **raw_extensions;
  gboolean stopping;
  gboolean pool_initialized;
};

struct trout_thumbnail_task {
  sph_thread_pool_task_t pool_task;
  trout_thumbnailer *thumbnailer;
  trout_thumbnail_entry *entry;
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
  gboolean retain_texture;
  gboolean texture_published;
  gboolean size_only_complete;
  guint sort_order;
};

struct trout_thumbnail_update {
  trout_thumbnail_entry *entry;
  GdkTexture *texture;
  guint64 revision;
};

char *trout_thumbnailer_video_extensions[] = {
  "mp4", "wmv", "mkv", "avi", "mov", "webm", "m4v", "mpg", "mpeg", "ogv", "flv", "3gp", "ts", "m2ts", 0
};

void trout_thumbnailer_task_run(sph_thread_pool_task_t *pool_task);
void trout_thumbnailer_task_destroy(trout_thumbnail_task *task);
void trout_thumbnailer_scan_directory(trout_thumbnail_task *task);
status_t trout_thumbnailer_process_file(trout_thumbnail_task *task);
status_t trout_thumbnailer_generate_file(trout_thumbnail_task *task, GFileInfo *file_info, GBytes **encoded_out);
status_t trout_thumbnailer_generate_video(char *path, GdkPixbuf **pixbuf_out);
status_t trout_thumbnailer_save_pixbuf(GdkPixbuf *pixbuf, char *cache_path, char *path, GFileInfo *file_info, GBytes **encoded_out);
GdkPixbuf *trout_thumbnailer_scale_pixbuf(GdkPixbuf *pixbuf);
guint trout_thumbnailer_file_kind(trout_thumbnailer *thumbnailer, char *name);
gboolean trout_thumbnailer_has_pictures(trout_thumbnailer *thumbnailer, char *path);
static status_t trout_thumbnailer_schedule_cache_load(trout_thumbnailer *thumbnailer, trout_thumbnail_entry *entry);
char *trout_thumbnailer_cache_directory_path(trout_thumbnailer *thumbnailer, char *directory_path);
char *trout_thumbnailer_cache_file_path(char *cache_directory_path, char *name);
gboolean trout_thumbnailer_directory_mtime(char *path, guint64 *seconds);
gboolean trout_thumbnailer_set_directory_mtime(char *path, guint64 seconds);
void trout_thumbnailer_scan_file(trout_thumbnail_task *task, GFile *directory, GFileInfo *file_info, int *cache_directory_fd, char *cache_directory_path, GHashTable *valid_files, gboolean directory_changed, gboolean *validation_complete, guint *preload_remaining);
void trout_thumbnailer_publish_texture(trout_thumbnail_task *task, GdkTexture *texture);
gboolean trout_thumbnailer_deliver_updates(gpointer user_data);
void trout_thumbnailer_update_destroy(trout_thumbnail_update *update);
void trout_thumbnailer_directory_scan_destroy(trout_thumbnail_directory_scan *scan);
void trout_thumbnailer_finish_directory_scan(trout_thumbnailer *thumbnailer, char *directory_path, gboolean generation_finished, gboolean succeeded);

static trout_thumbnail_entry *
trout_thumbnail_entry_ref(trout_thumbnail_entry *entry)
{
  g_atomic_int_inc(&entry->references);
  return entry;
}

static void
trout_thumbnail_entry_unref(gpointer data)
{
  trout_thumbnail_entry *entry = data;
  if (g_atomic_int_dec_and_test(&entry->references)) {
    g_clear_object(&entry->texture);
    g_free(entry->path);
    g_free(entry->cache_path);
    g_ref_string_release(entry->directory_path);
    g_free(entry);
  }
}

/* Called under the thumbnailer mutex. Keys are owned by their entries. */
static trout_thumbnail_entry *
trout_thumbnail_entry_get(trout_thumbnailer *thumbnailer, const char *path, const char *cache_path, const char *directory_path)
{
  trout_thumbnail_entry *entry = g_hash_table_lookup(thumbnailer->cached_files, path);
  if (entry == 0) {
    entry = g_new0(trout_thumbnail_entry, 1);
    entry->references = 1;
    entry->path = g_strdup(path);
    entry->cache_path = g_strdup(cache_path);
    entry->directory_path = g_ref_string_new_intern(directory_path);
    entry->lru_link.data = entry;
    g_hash_table_insert(thumbnailer->cached_files, entry->path, entry);
  }
  return entry;
}

static void
trout_thumbnail_entry_touch(trout_thumbnailer *thumbnailer, trout_thumbnail_entry *entry)
{
  if (entry->texture != 0 && thumbnailer->texture_lru.head != &entry->lru_link) {
    g_queue_unlink(&thumbnailer->texture_lru, &entry->lru_link);
    g_queue_push_head_link(&thumbnailer->texture_lru, &entry->lru_link);
  }
}

static void
trout_thumbnail_entry_drop_texture(trout_thumbnailer *thumbnailer, trout_thumbnail_entry *entry)
{
  if (entry->texture != 0) {
    g_queue_unlink(&thumbnailer->texture_lru, &entry->lru_link);
    thumbnailer->texture_bytes -= entry->bytes;
    entry->bytes = 0;
    g_clear_object(&entry->texture);
  }
}

/* Called with the mutex held. Coalesce by directory rather than queueing an
 * individual layout notification for every completed thumbnail. */
static void
trout_thumbnailer_mark_layout_dirty(trout_thumbnailer *thumbnailer, const char *directory_path)
{
  if (thumbnailer->stopping) return;
  if (!g_hash_table_contains(thumbnailer->layout_dirty_directories, directory_path))
    g_hash_table_add(thumbnailer->layout_dirty_directories, g_strdup(directory_path));
  if (thumbnailer->update_source_id == 0)
    thumbnailer->update_source_id = g_timeout_add_full(G_PRIORITY_DEFAULT_IDLE,
        trout_thumbnail_update_delay_milliseconds, trout_thumbnailer_deliver_updates, thumbnailer, 0);
}

static void
trout_thumbnailer_set_size(trout_thumbnail_task *task, guint width, guint height)
{
  trout_thumbnailer *thumbnailer = task->thumbnailer;
  trout_thumbnail_entry *entry = task->entry;
  g_mutex_lock(&thumbnailer->mutex);
  if (!thumbnailer->stopping && task->followup == 0 &&
      g_hash_table_lookup(thumbnailer->cached_files, entry->path) == entry &&
      (entry->size.width != width || entry->size.height != height)) {
    entry->size.width = width;
    entry->size.height = height;
    trout_thumbnailer_mark_layout_dirty(thumbnailer, entry->directory_path);
  }
  g_mutex_unlock(&thumbnailer->mutex);
}

void
trout_thumbnailer_get_sizes(trout_thumbnailer *thumbnailer, GPtrArray *files, trout_thumbnail_size *sizes)
{
  guint i;
  g_mutex_lock(&thumbnailer->mutex);
  for (i = 0; i < files->len; ++i) {
    GFileInfo *info = g_ptr_array_index(files, i);
    GFile *file = G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
    const char *path = file != 0 ? g_file_peek_path(file) : 0;
    trout_thumbnail_entry *entry = path != 0 ? g_hash_table_lookup(thumbnailer->cached_files, path) : 0;
    sizes[i] = entry != 0 && trout_thumbnailer_file_info_is_thumbnailable(thumbnailer, info) ?
        entry->size : (trout_thumbnail_size){0, 0};
  }
  g_mutex_unlock(&thumbnailer->mutex);
}

/* Watch registration, removal and dispatch are main-thread-only. */
void
trout_thumbnailer_watch_layout(trout_thumbnailer *thumbnailer, trout_thumbnail_layout_changed callback, gpointer data)
{
  trout_thumbnail_layout_watch *watch = g_new(trout_thumbnail_layout_watch, 1);
  watch->callback = callback;
  watch->data = data;
  g_ptr_array_add(thumbnailer->layout_watchers, watch);
}

void
trout_thumbnailer_unwatch_layout(trout_thumbnailer *thumbnailer, gpointer data)
{
  guint i;
  for (i = 0; i < thumbnailer->layout_watchers->len; ++i) {
    trout_thumbnail_layout_watch *watch = g_ptr_array_index(thumbnailer->layout_watchers, i);
    if (watch->data == data) {
      g_ptr_array_remove_index_fast(thumbnailer->layout_watchers, i);
      return;
    }
  }
}

static void
trout_thumbnail_entry_remove(trout_thumbnailer *thumbnailer, const char *path)
{
  trout_thumbnail_entry *entry = g_hash_table_lookup(thumbnailer->cached_files, path);
  if (entry != 0) {
    trout_thumbnail_entry_drop_texture(thumbnailer, entry);
    if (entry->size.width != 0) trout_thumbnailer_mark_layout_dirty(thumbnailer, entry->directory_path);
    g_hash_table_remove(thumbnailer->cached_files, path);
  }
}

static void
trout_thumbnail_entry_store_texture(trout_thumbnailer *thumbnailer, trout_thumbnail_entry *entry, GdkTexture *texture)
{
  guint64 bytes = (guint64)gdk_texture_get_width(texture) * gdk_texture_get_height(texture) * 4;
  GList *candidate;
  trout_thumbnail_entry *victim;
  trout_thumbnail_entry_drop_texture(thumbnailer, entry);
  if (bytes > trout_thumbnail_texture_budget) return;
  while (thumbnailer->texture_bytes + bytes > trout_thumbnail_texture_budget) {
    candidate = thumbnailer->texture_lru.tail;
    /* Keep bound entries preferentially. GTK itself retains displayed textures. */
    while (candidate != 0 && g_hash_table_contains(thumbnailer->pictures, ((trout_thumbnail_entry *)candidate->data)->path))
      candidate = candidate->prev;
    if (candidate == 0) candidate = thumbnailer->texture_lru.tail;
    victim = candidate->data;
    trout_thumbnail_entry_drop_texture(thumbnailer, victim);
  }
  entry->texture = g_object_ref(texture);
  entry->bytes = bytes;
  thumbnailer->texture_bytes += bytes;
  g_queue_push_head_link(&thumbnailer->texture_lru, &entry->lru_link);
}

static guint
trout_thumbnailer_info_kind(trout_thumbnailer *thumbnailer, GFileInfo *info)
{
  gpointer cached = g_object_get_data(G_OBJECT(info), "trout_thumbnail_kind");
  guint kind;
  if (cached != 0) return GPOINTER_TO_UINT(cached) - 1;
  kind = trout_thumbnailer_file_kind(thumbnailer, (char *)g_file_info_get_name(info));
  g_object_set_data(G_OBJECT(info), "trout_thumbnail_kind", GUINT_TO_POINTER(kind + 1));
  return kind;
}

static gint
trout_directory_compare(gconstpointer a, gconstpointer b, gpointer user_data)
{
  GFileInfo *left = *(GFileInfo *const *)a;
  GFileInfo *right = *(GFileInfo *const *)b;
  guint order = GPOINTER_TO_UINT(user_data);
  gboolean left_dir = g_file_info_get_file_type(left) == G_FILE_TYPE_DIRECTORY;
  gboolean right_dir = g_file_info_get_file_type(right) == G_FILE_TYPE_DIRECTORY;
  gint comparison = 0;
  if (left_dir != right_dir) return left_dir ? -1 : 1;
  if (order == trout_sort_modified_descending || order == trout_sort_modified_ascending) {
    guint64 x = g_file_info_get_attribute_uint64(left, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    guint64 y = g_file_info_get_attribute_uint64(right, G_FILE_ATTRIBUTE_TIME_MODIFIED);
    comparison = (x > y) - (x < y);
    if (order == trout_sort_modified_descending) comparison = -comparison;
  } else if (order == trout_sort_size_descending || order == trout_sort_size_ascending) {
    goffset x = g_file_info_get_size(left);
    goffset y = g_file_info_get_size(right);
    comparison = (x > y) - (x < y);
    if (order == trout_sort_size_descending) comparison = -comparison;
  }
  if (comparison == 0) {
    comparison = strcmp(g_object_get_data(G_OBJECT(left), "trout_collation_key"),
        g_object_get_data(G_OBJECT(right), "trout_collation_key"));
    comparison = (comparison > 0) - (comparison < 0);
    if (order == trout_sort_name_descending) comparison = -comparison;
  }
  return comparison;
}

/* Consumes the array. Published snapshots and their GFileInfo objects are immutable. */
trout_directory_snapshot *
trout_directory_snapshot_new(trout_thumbnailer *thumbnailer, GPtrArray *files, guint sort_order)
{
  trout_directory_snapshot *snapshot = g_new0(trout_directory_snapshot, 1);
  GFileInfo *info;
  GFile *file;
  guint index;
  guint visible = 0;
  const char *name;
  const char *collation;
  snapshot->references = 1;
  snapshot->files = files;
  snapshot->sort_order = sort_order;
  snapshot->positions = g_hash_table_new(g_file_hash, (GEqualFunc)g_file_equal);
  snapshot->visible_positions = g_new(guint, files->len);
  snapshot->bytes = sizeof(*snapshot);
  for (index = 0; index < files->len; index += 1) {
    info = g_ptr_array_index(files, index);
    collation = g_object_get_data(G_OBJECT(info), "trout_collation_key");
    if (collation == 0) {
      collation = g_utf8_collate_key_for_filename(g_file_info_get_display_name(info), -1);
      g_object_set_data_full(G_OBJECT(info), "trout_collation_key", (gpointer)collation, g_free);
    }
    trout_thumbnailer_info_kind(thumbnailer, info);
    name = g_file_info_get_name(info);
    /* GFileInfo/GFile allocation sizes are opaque. Charge an estimate including keys and indexes. */
    snapshot->bytes += 1024 + strlen(name) + strlen(g_file_info_get_display_name(info)) + strlen(collation);
  }
  g_ptr_array_sort_with_data(files, trout_directory_compare, GUINT_TO_POINTER(sort_order));
  for (index = 0; index < files->len; index += 1) {
    info = g_ptr_array_index(files, index);
    file = G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
    g_hash_table_insert(snapshot->positions, file, GUINT_TO_POINTER(index + 1));
    snapshot->visible_positions[index] = g_file_info_get_is_hidden(info) ? G_MAXUINT : visible++;
  }
  return snapshot;
}

trout_directory_snapshot *
trout_directory_snapshot_ref(trout_directory_snapshot *snapshot)
{
  g_atomic_int_inc(&snapshot->references);
  return snapshot;
}

void
trout_directory_snapshot_unref(gpointer data)
{
  trout_directory_snapshot *snapshot = data;
  if (snapshot != 0 && g_atomic_int_dec_and_test(&snapshot->references)) {
    g_hash_table_unref(snapshot->positions);
    g_free(snapshot->visible_positions);
    g_ptr_array_unref(snapshot->files);
    g_free(snapshot);
  }
}

static void
trout_directory_cache_entry_destroy(gpointer data)
{
  trout_directory_cache_entry *entry = data;
  trout_directory_snapshot_unref(entry->snapshot);
  g_free(entry->path);
  g_free(entry);
}

trout_directory_snapshot *
trout_thumbnailer_get_directory_snapshot(trout_thumbnailer *thumbnailer, GFile *directory)
{
  char *path = g_file_get_path(directory);
  trout_directory_cache_entry *entry;
  trout_directory_snapshot *snapshot = 0;
  if (path == 0) return 0;
  g_mutex_lock(&thumbnailer->mutex);
  entry = g_hash_table_lookup(thumbnailer->directory_snapshots, path);
  if (entry != 0) {
    g_queue_unlink(&thumbnailer->directory_lru, &entry->lru_link);
    g_queue_push_head_link(&thumbnailer->directory_lru, &entry->lru_link);
    snapshot = trout_directory_snapshot_ref(entry->snapshot);
  }
  g_mutex_unlock(&thumbnailer->mutex);
  g_free(path);
  return snapshot;
}

void
trout_thumbnailer_cache_directory_snapshot(trout_thumbnailer *thumbnailer, GFile *directory,
    trout_directory_snapshot *snapshot, gboolean speculative)
{
  char *path = g_file_get_path(directory);
  trout_directory_cache_entry *entry;
  GPtrArray *discarded;
  if (path == 0) return;
  if (snapshot->bytes > trout_directory_metadata_budget) { g_free(path); return; }
  discarded = g_ptr_array_new_with_free_func(trout_directory_cache_entry_destroy);
  g_mutex_lock(&thumbnailer->mutex);
  entry = g_hash_table_lookup(thumbnailer->directory_snapshots, path);
  /* Do not replace a more recent, live directory snapshot with speculative data. */
  if (entry != 0 && (speculative || entry->snapshot == snapshot)) {
    g_queue_unlink(&thumbnailer->directory_lru, &entry->lru_link);
    g_queue_push_head_link(&thumbnailer->directory_lru, &entry->lru_link);
    g_mutex_unlock(&thumbnailer->mutex);
    g_ptr_array_unref(discarded);
    g_free(path);
    return;
  }
  if (entry != 0) {
    g_queue_unlink(&thumbnailer->directory_lru, &entry->lru_link);
    thumbnailer->directory_bytes -= entry->snapshot->bytes;
    g_hash_table_steal(thumbnailer->directory_snapshots, entry->path);
    g_ptr_array_add(discarded, entry);
  }
  while (thumbnailer->directory_bytes + snapshot->bytes > trout_directory_metadata_budget) {
    entry = g_queue_peek_tail(&thumbnailer->directory_lru);
    g_queue_unlink(&thumbnailer->directory_lru, &entry->lru_link);
    thumbnailer->directory_bytes -= entry->snapshot->bytes;
    g_hash_table_steal(thumbnailer->directory_snapshots, entry->path);
    g_ptr_array_add(discarded, entry);
  }
  entry = g_new0(trout_directory_cache_entry, 1);
  entry->path = path;
  entry->snapshot = trout_directory_snapshot_ref(snapshot);
  entry->lru_link.data = entry;
  g_hash_table_insert(thumbnailer->directory_snapshots, entry->path, entry);
  g_queue_push_head_link(&thumbnailer->directory_lru, &entry->lru_link);
  thumbnailer->directory_bytes += snapshot->bytes;
  g_mutex_unlock(&thumbnailer->mutex);
  g_ptr_array_unref(discarded);
}

status_t
trout_thumbnailer_create(trout_thumbnailer **thumbnailer_out)
{
  trout_thumbnailer *thumbnailer;
  guint worker_count;
  int error;
  *thumbnailer_out = 0;
  thumbnailer = g_new0(trout_thumbnailer, 1);
  g_mutex_init(&thumbnailer->mutex);
  thumbnailer->directory_scans = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)trout_thumbnailer_directory_scan_destroy);
  thumbnailer->pictures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
  thumbnailer->cached_files = g_hash_table_new_full(g_str_hash, g_str_equal, 0, trout_thumbnail_entry_unref);
  thumbnailer->directory_snapshots = g_hash_table_new_full(g_str_hash, g_str_equal, 0, trout_directory_cache_entry_destroy);
  g_queue_init(&thumbnailer->texture_lru);
  g_queue_init(&thumbnailer->directory_lru);
  thumbnailer->directory_files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
  g_queue_init(&thumbnailer->updates);
  thumbnailer->layout_dirty_directories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, 0);
  thumbnailer->layout_watchers = g_ptr_array_new_with_free_func(g_free);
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
  g_hash_table_unref(thumbnailer->layout_dirty_directories);
  g_ptr_array_unref(thumbnailer->layout_watchers);
  g_hash_table_unref(thumbnailer->directory_scans);
  g_hash_table_unref(thumbnailer->pictures);
  g_hash_table_unref(thumbnailer->cached_files);
  g_hash_table_unref(thumbnailer->directory_files);
  g_hash_table_unref(thumbnailer->directory_snapshots);
  g_strfreev(thumbnailer->raw_extensions);
  g_free(thumbnailer->cache_directory);
  g_mutex_clear(&thumbnailer->mutex);
  g_free(thumbnailer);
}

static status_t
trout_thumbnailer_schedule_work(trout_thumbnailer *thumbnailer, trout_thumbnail_entry *entry, GFile *file,
    GFileInfo *file_info, guint kind, gboolean regenerate, gboolean retain_texture)
{
  trout_thumbnail_task *task;
  trout_thumbnail_task *pending;
  trout_thumbnail_directory_scan *scan;
  int error;
  g_mutex_lock(&thumbnailer->mutex);
  if (thumbnailer->stopping || g_hash_table_lookup(thumbnailer->cached_files, entry->path) != entry) {
    g_mutex_unlock(&thumbnailer->mutex);
    return trout_status_error;
  }
  pending = entry->pending;
  retain_texture = retain_texture || g_hash_table_contains(thumbnailer->pictures, entry->path);
  if (!regenerate && !retain_texture && entry->size.width != 0) {
    g_mutex_unlock(&thumbnailer->mutex);
    return trout_status_success;
  }
  if (!regenerate && entry->texture != 0) {
    trout_thumbnail_entry_touch(thumbnailer, entry);
    g_mutex_unlock(&thumbnailer->mutex);
    return trout_status_success;
  }
  if (pending != 0 && (!regenerate || !pending->load_only || pending->followup != 0)) {
    if (retain_texture) {
      if (pending->followup != 0) pending->followup->retain_texture = TRUE;
      else pending->retain_texture = TRUE;
    }
    g_mutex_unlock(&thumbnailer->mutex);
    return trout_status_success;
  }
  task = g_new0(trout_thumbnail_task, 1);
  task->thumbnailer = thumbnailer;
  task->entry = trout_thumbnail_entry_ref(entry);
  task->path = entry->path;
  task->cache_path = entry->cache_path;
  task->file = file != 0 ? g_object_ref(file) : 0;
  task->file_info = file_info != 0 ? g_object_ref(file_info) : 0;
  task->kind = kind;
  task->load_only = !regenerate;
  task->retain_texture = retain_texture;
  task->pool_task.f = trout_thumbnailer_task_run;
  if (regenerate) {
    entry->revision += 1;
    trout_thumbnail_entry_drop_texture(thumbnailer, entry);
    task->directory_path = g_path_get_dirname(entry->path);
    scan = g_hash_table_lookup(thumbnailer->directory_scans, task->directory_path);
    if (scan != 0) scan->pending_generations += 1;
  }
  if (pending != 0) {
    pending->followup = task;
    g_mutex_unlock(&thumbnailer->mutex);
    return trout_status_success;
  }
  entry->pending = task;
  g_mutex_unlock(&thumbnailer->mutex);
  error = sph_thread_pool_enqueue(&thumbnailer->pool, &task->pool_task);
  if (error != 0) {
    g_mutex_lock(&thumbnailer->mutex);
    if (entry->pending == task) entry->pending = 0;
    g_mutex_unlock(&thumbnailer->mutex);
    if (regenerate) trout_thumbnailer_finish_directory_scan(thumbnailer, task->directory_path, TRUE, FALSE);
    if (task->followup != 0) trout_thumbnailer_finish_directory_scan(thumbnailer, task->followup->directory_path, TRUE, FALSE);
    trout_thumbnailer_task_destroy(task);
    return trout_status_error;
  }
  return trout_status_success;
}

static status_t
trout_thumbnailer_schedule_cache_load(trout_thumbnailer *thumbnailer, trout_thumbnail_entry *entry)
{
  return trout_thumbnailer_schedule_work(thumbnailer, entry, 0, 0, trout_thumbnail_kind_image, FALSE, TRUE);
}

/* A directory becoming visible during a speculative scan must receive the
 * same preload treatment as one opened before its scan starts. */
static void
trout_thumbnailer_preload_files(trout_thumbnailer *thumbnailer, GPtrArray *files, GHashTable *index)
{
  guint remaining = trout_thumbnail_preload_limit;
  guint i;
  GFileInfo *info;
  GFile *file;
  char *path;
  trout_thumbnail_entry *entry;
  for (i = 0; i < files->len && remaining != 0; i += 1) {
    info = g_ptr_array_index(files, i);
    if (!trout_thumbnailer_file_info_is_thumbnailable(thumbnailer, info)) continue;
    file = G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
    path = g_file_get_path(file);
    if (path == 0) continue;
    entry = g_hash_table_lookup(index, path);
    if (entry != 0) {
      remaining -= 1;
      trout_thumbnailer_schedule_cache_load(thumbnailer, entry);
    }
    g_free(path);
  }
}

static status_t
trout_thumbnailer_schedule_directory_files(trout_thumbnailer *thumbnailer, GFile *directory, GPtrArray *file_infos, guint sort_order, gboolean refresh)
{
  trout_thumbnail_task *task;
  trout_thumbnail_directory_scan *scan;
  GHashTable *index = 0;
  char *path = g_file_get_path(directory);
  int error;
  if (path == 0) return trout_status_success;
  g_mutex_lock(&thumbnailer->mutex);
  if (thumbnailer->stopping) {
    g_mutex_unlock(&thumbnailer->mutex);
    g_free(path);
    return trout_status_error;
  }
  scan = g_hash_table_lookup(thumbnailer->directory_scans, path);
  if (scan != 0) {
    if (refresh) scan->rescan_requested = TRUE;
    if (file_infos != 0) {
      if (scan->index_ready) {
        index = g_hash_table_lookup(thumbnailer->directory_files, path);
        if (index != 0) g_hash_table_ref(index);
      } else if (scan->preload_files == 0) scan->preload_files = g_ptr_array_ref(file_infos);
    }
    g_mutex_unlock(&thumbnailer->mutex);
    if (index != 0) {
      trout_thumbnailer_preload_files(thumbnailer, file_infos, index);
      g_hash_table_unref(index);
    }
    g_free(path);
    return trout_status_success;
  }
  scan = g_new0(trout_thumbnail_directory_scan, 1);
  scan->succeeded = TRUE;
  scan->sort_order = sort_order;
  g_hash_table_insert(thumbnailer->directory_scans, g_strdup(path), scan);
  task = g_new0(trout_thumbnail_task, 1);
  task->thumbnailer = thumbnailer;
  task->file = g_object_ref(directory);
  task->path = path;
  task->kind = trout_thumbnail_task_scan;
  task->sort_order = sort_order;
  task->pool_task.f = trout_thumbnailer_task_run;
  task->file_infos = file_infos != 0 ? g_ptr_array_ref(file_infos) : 0;
  g_mutex_unlock(&thumbnailer->mutex);
  error = sph_thread_pool_enqueue(&thumbnailer->pool, &task->pool_task);
  if (error != 0) {
    trout_thumbnailer_finish_directory_scan(thumbnailer, path, FALSE, FALSE);
    trout_thumbnailer_task_destroy(task);
    return trout_status_error;
  }
  return trout_status_success;
}

status_t
trout_thumbnailer_schedule_directory(trout_thumbnailer *thumbnailer, GFile *directory, guint sort_order)
{
  return trout_thumbnailer_schedule_directory_files(thumbnailer, directory, 0, sort_order, FALSE);
}

status_t
trout_thumbnailer_schedule_directory_info(trout_thumbnailer *thumbnailer, GFile *directory, trout_directory_snapshot *snapshot)
{
  return trout_thumbnailer_schedule_directory_files(thumbnailer, directory, snapshot->files, snapshot->sort_order, FALSE);
}

status_t
trout_thumbnailer_refresh_directory(trout_thumbnailer *thumbnailer, GFile *directory)
{
  return trout_thumbnailer_schedule_directory_files(thumbnailer, directory, 0, trout_sort_name_descending, TRUE);
}

status_t
trout_thumbnailer_bind_picture(trout_thumbnailer *thumbnailer, GFileInfo *info, GtkPicture *picture)
{
  GFile *file;
  GPtrArray *pictures;
  trout_thumbnail_entry *entry;
  GdkTexture *texture = 0;
  char *path;
  trout_thumbnail_entry *load = 0;
  if (!trout_thumbnailer_file_info_is_thumbnailable(thumbnailer, info)) return trout_status_success;
  file = G_FILE(g_file_info_get_attribute_object(info, "standard::file"));
  path = g_file_get_path(file);
  if (path == 0) return trout_status_success;
  g_mutex_lock(&thumbnailer->mutex);
  pictures = g_hash_table_lookup(thumbnailer->pictures, path);
  if (pictures == 0) {
    pictures = g_ptr_array_new();
    g_hash_table_insert(thumbnailer->pictures, g_strdup(path), pictures);
  }
  g_ptr_array_add(pictures, picture);
  entry = g_hash_table_lookup(thumbnailer->cached_files, path);
  if (entry != 0) {
    if (entry->texture != 0) {
      trout_thumbnail_entry_touch(thumbnailer, entry);
      texture = g_object_ref(entry->texture);
    } else load = trout_thumbnail_entry_ref(entry);
  }
  g_mutex_unlock(&thumbnailer->mutex);
  g_object_set_data_full(G_OBJECT(picture), "trout_thumbnail_path", path, g_free);
  if (texture != 0) {
    gtk_picture_set_paintable(picture, GDK_PAINTABLE(texture));
    g_object_unref(texture);
  } else if (load != 0) {
    status_t status = trout_thumbnailer_schedule_cache_load(thumbnailer, load);
    trout_thumbnail_entry_unref(load);
    if (status != trout_status_success) {
      trout_thumbnailer_unbind_picture(thumbnailer, picture);
      return status;
    }
  }
  return trout_status_success;
}

void
trout_thumbnailer_unbind_picture(trout_thumbnailer *thumbnailer, GtkPicture *picture)
{
  GPtrArray *pictures;
  char *path;
  path = g_object_get_data(G_OBJECT(picture), "trout_thumbnail_path");
  g_mutex_lock(&thumbnailer->mutex);
  pictures = path != 0 ? g_hash_table_lookup(thumbnailer->pictures, path) : 0;
  if (pictures != 0) {
    g_ptr_array_remove_fast(pictures, picture);
    if (pictures->len == 0) g_hash_table_remove(thumbnailer->pictures, path);
  }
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
  gboolean retain_at_finish;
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
    retain_at_finish = task->retain_texture || g_hash_table_contains(task->thumbnailer->pictures, task->path);
    discarded_task = 0;
    if (task->entry->pending == task) {
      task->entry->pending = !stopping ? followup : 0;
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
        if (followup->entry->pending == followup) followup->entry->pending = 0;
        g_mutex_unlock(&task->thumbnailer->mutex);
        trout_thumbnailer_finish_directory_scan(task->thumbnailer, followup->directory_path, TRUE, FALSE);
        trout_thumbnailer_task_destroy(followup);
      }
    }
    if (!stopping && (task->generation_complete || task->size_only_complete) && !task->texture_published &&
        retain_at_finish)
      trout_thumbnailer_schedule_cache_load(task->thumbnailer, task->entry);
    if (task->directory_path != 0) {
      trout_thumbnailer_finish_directory_scan(task->thumbnailer, task->directory_path, TRUE, task->generation_complete);
    }
  } else if (stopping) {
    trout_thumbnailer_finish_directory_scan(task->thumbnailer, task->path, FALSE, FALSE);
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
  if (task->entry != 0) trout_thumbnail_entry_unref(task->entry);
  else g_free(task->path);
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
trout_thumbnailer_cache_file_path(char *cache_directory_path, char *name)
{
  return g_build_filename(cache_directory_path, name, (char *)0);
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

void
trout_thumbnailer_directory_scan_destroy(trout_thumbnail_directory_scan *scan)
{
  g_free(scan->cache_directory_path);
  if (scan->preload_files != 0) g_ptr_array_unref(scan->preload_files);
  g_free(scan);
}

void
trout_thumbnailer_finish_directory_scan(trout_thumbnailer *thumbnailer, char *directory_path, gboolean generation_finished, gboolean succeeded)
{
  trout_thumbnail_directory_scan *scan;
  trout_thumbnail_task *task;
  char *cache_directory_path;
  guint64 source_modified;
  int error;
  cache_directory_path = 0;
  source_modified = 0;
  task = 0;
  g_mutex_lock(&thumbnailer->mutex);
  scan = g_hash_table_lookup(thumbnailer->directory_scans, directory_path);
  if (scan != 0) {
    if (generation_finished) {
      if (scan->pending_generations != 0) scan->pending_generations -= 1;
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
      if (scan->rescan_requested && !thumbnailer->stopping) {
        g_clear_pointer(&scan->cache_directory_path, g_free);
        scan->source_modified = 0;
        scan->scan_complete = FALSE;
        scan->index_ready = FALSE;
        scan->succeeded = TRUE;
        scan->rescan_requested = FALSE;
        task = g_new0(trout_thumbnail_task, 1);
        task->thumbnailer = thumbnailer;
        task->file = g_file_new_for_path(directory_path);
        task->path = g_strdup(directory_path);
        task->kind = trout_thumbnail_task_scan;
        task->sort_order = scan->sort_order;
        task->pool_task.f = trout_thumbnailer_task_run;
      } else g_hash_table_remove(thumbnailer->directory_scans, directory_path);
    }
  }
  g_mutex_unlock(&thumbnailer->mutex);
  if (cache_directory_path != 0) {
    if (!trout_thumbnailer_set_directory_mtime(cache_directory_path, source_modified)) {
      g_debug("Could not set thumbnail cache directory mtime %s: %s", cache_directory_path, g_strerror(errno));
    }
    g_free(cache_directory_path);
  }
  if (task != 0) {
    error = sph_thread_pool_enqueue(&thumbnailer->pool, &task->pool_task);
    if (error != 0) {
      trout_thumbnailer_finish_directory_scan(thumbnailer, directory_path, FALSE, FALSE);
      trout_thumbnailer_task_destroy(task);
    }
  }
}

static GFileInfo *
trout_thumbnailer_get_source_info(GFile *file, GFileInfo *file_info, GError **error)
{
  if (file_info != 0 && g_file_info_has_attribute(file_info, "time::modified") &&
      g_file_info_get_file_type(file_info) == G_FILE_TYPE_REGULAR) return g_object_ref(file_info);
  return g_file_query_info(file, "standard::type,time::modified", G_FILE_QUERY_INFO_NONE, 0, error);
}

static void
trout_thumbnailer_update_cache_index(trout_thumbnailer *thumbnailer, char *directory_path, GHashTable *valid_files)
{
  GHashTable *old_files = g_hash_table_lookup(thumbnailer->directory_files, directory_path);
  GHashTableIter iterator;
  gpointer key;
  gpointer value;
  if (old_files != 0) {
    g_hash_table_iter_init(&iterator, old_files);
    while (g_hash_table_iter_next(&iterator, &key, &value)) {
      if (!g_hash_table_contains(valid_files, key) && g_hash_table_lookup(thumbnailer->cached_files, key) == value)
        trout_thumbnail_entry_remove(thumbnailer, key);
    }
  }
  g_hash_table_replace(thumbnailer->directory_files, g_strdup(directory_path), g_hash_table_ref(valid_files));
}

void
trout_thumbnailer_scan_file(trout_thumbnail_task *task, GFile *directory, GFileInfo *file_info, int *cache_directory_fd, char *cache_directory_path, GHashTable *valid_files, gboolean directory_changed, gboolean *validation_complete, guint *preload_remaining)
{
  GFile *file;
  GFileInfo *source_info;
  GError *error;
  char *name;
  char *path;
  char *cache_path;
  GFile *info_file;
  struct stat cache_info;
  guint kind;
  gboolean cached;
  gboolean retain_texture;
  gboolean regenerate = FALSE;
  gboolean valid = FALSE;
  trout_thumbnail_entry *entry;
  name = (char *)g_file_info_get_name(file_info);
  if (!trout_thumbnailer_file_info_is_thumbnailable(task->thumbnailer, file_info)) return;
  kind = trout_thumbnailer_info_kind(task->thumbnailer, file_info);
  if (*cache_directory_fd == -2) {
    *validation_complete = FALSE;
    return;
  }
  info_file = G_FILE(g_file_info_get_attribute_object(file_info, "standard::file"));
  file = info_file != 0 ? g_object_ref(info_file) : g_file_get_child(directory, name);
  path = g_file_get_path(file);
  if (path == 0) {
    g_object_unref(file);
    return;
  }
  source_info = 0;
  if (*cache_directory_fd == -1) {
    error = 0;
    source_info = trout_thumbnailer_get_source_info(file, file_info, &error);
    if (source_info == 0) {
      *validation_complete = FALSE;
      if (error != 0) {
        g_debug("Could not inspect thumbnail source %s: %s", path, error->message);
        g_error_free(error);
      }
      g_free(path);
      g_object_unref(file);
      return;
    }
    if (g_file_info_get_file_type(source_info) != G_FILE_TYPE_REGULAR) {
      g_object_unref(source_info);
      g_free(path);
      g_object_unref(file);
      return;
    }
    if (g_mkdir_with_parents(cache_directory_path, 0700) != 0) {
      g_debug("Could not create thumbnail cache directory %s: %s", cache_directory_path, g_strerror(errno));
      *cache_directory_fd = -2;
      *validation_complete = FALSE;
      g_object_unref(source_info);
      g_free(path);
      g_object_unref(file);
      return;
    }
    *cache_directory_fd = open(cache_directory_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (*cache_directory_fd < 0) {
      g_debug("Could not open thumbnail cache directory %s: %s", cache_directory_path, g_strerror(errno));
      *cache_directory_fd = -2;
      *validation_complete = FALSE;
      g_object_unref(source_info);
      g_free(path);
      g_object_unref(file);
      return;
    }
  }
  cache_path = trout_thumbnailer_cache_file_path(cache_directory_path, name);
  retain_texture = *preload_remaining != 0;
  if (retain_texture) *preload_remaining -= 1;
  cached = fstatat(*cache_directory_fd, name, &cache_info, AT_SYMLINK_NOFOLLOW) == 0;
  if (!cached && errno != ENOENT) {
    *validation_complete = FALSE;
    g_debug("Could not inspect cached thumbnail %s: %s", cache_path, g_strerror(errno));
    if (source_info != 0) g_object_unref(source_info);
    g_free(cache_path);
    g_free(path);
    g_object_unref(file);
    return;
  }
  if (cached && !directory_changed) valid = TRUE;
  else {
    if (source_info == 0) {
      error = 0;
      source_info = trout_thumbnailer_get_source_info(file, file_info, &error);
    }
    if (source_info == 0) {
      *validation_complete = FALSE;
      if (error != 0) {
        g_debug("Could not inspect thumbnail source %s: %s", path, error->message);
        g_error_free(error);
      }
    } else if (g_file_info_get_file_type(source_info) == G_FILE_TYPE_REGULAR) {
      valid = TRUE;
      regenerate = !cached || (guint64)cache_info.st_mtim.tv_sec !=
          g_file_info_get_attribute_uint64(source_info, "time::modified");
    }
  }
  if (valid) {
    g_mutex_lock(&task->thumbnailer->mutex);
    entry = trout_thumbnail_entry_ref(trout_thumbnail_entry_get(task->thumbnailer, path, cache_path, task->path));
    g_mutex_unlock(&task->thumbnailer->mutex);
    if (regenerate) {
      if (trout_thumbnailer_schedule_work(task->thumbnailer, entry, file, source_info, kind, TRUE, retain_texture) != trout_status_success) {
        *validation_complete = FALSE;
        g_debug("Could not queue thumbnail generation for %s", path);
        g_mutex_lock(&task->thumbnailer->mutex);
        if (g_hash_table_lookup(task->thumbnailer->cached_files, path) == entry)
          trout_thumbnail_entry_remove(task->thumbnailer, path);
        g_mutex_unlock(&task->thumbnailer->mutex);
        trout_thumbnail_entry_unref(entry);
        entry = 0;
      }
    } else {
      /* Every cached thumbnail needs geometry, even outside the decoded
       * texture budget. The same worker task reads only its JPEG header
       * when the pixels are not required. */
      if (trout_thumbnailer_schedule_work(task->thumbnailer, entry, 0, 0, kind, FALSE, retain_texture) != trout_status_success)
        g_debug("Could not queue thumbnail load for %s", path);
    }
    if (entry != 0) g_hash_table_insert(valid_files, entry->path, entry);
  }
  g_clear_object(&source_info);
  g_free(cache_path);
  g_free(path);
  g_object_unref(file);
}

void
trout_thumbnailer_scan_directory(trout_thumbnail_task *task)
{
  GFileEnumerator *enumerator;
  GFileInfo *file_info;
  GHashTable *valid_files;
  GHashTableIter iterator;
  GError *error;
  GPtrArray *bound_paths;
  GPtrArray *preload_files;
  GPtrArray *enumerated;
  trout_directory_snapshot *snapshot;
  char *cache_directory_path;
  guint64 directory_seconds;
  guint64 cached_seconds;
  trout_thumbnail_directory_scan *scan;
  guint index;
  gboolean directory_changed;
  gboolean enumeration_succeeded;
  gboolean cache_directory_exists;
  gboolean succeeded;
  int cache_directory_fd;
  gpointer key;
  trout_thumbnail_entry *entry;
  guint preload_remaining = task->file_infos != 0 ? trout_thumbnail_preload_limit : 0;
  valid_files = g_hash_table_new_full(g_str_hash, g_str_equal, 0, trout_thumbnail_entry_unref);
  if (!trout_thumbnailer_directory_mtime(task->path, &directory_seconds)) {
    g_mutex_lock(&task->thumbnailer->mutex);
    trout_thumbnailer_update_cache_index(task->thumbnailer, task->path, valid_files);
    g_mutex_unlock(&task->thumbnailer->mutex);
    g_hash_table_unref(valid_files);
    trout_thumbnailer_finish_directory_scan(task->thumbnailer, task->path, FALSE, FALSE);
    return;
  }
  cache_directory_path = trout_thumbnailer_cache_directory_path(task->thumbnailer, task->path);
  cache_directory_exists = trout_thumbnailer_directory_mtime(cache_directory_path, &cached_seconds);
  directory_changed = !cache_directory_exists || cached_seconds != directory_seconds;
  cache_directory_fd = -1;
  if (cache_directory_exists) {
    cache_directory_fd = open(cache_directory_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cache_directory_fd < 0) {
      g_debug("Could not open thumbnail cache directory %s: %s", cache_directory_path, g_strerror(errno));
      cache_directory_fd = -2;
    }
  }
  g_mutex_lock(&task->thumbnailer->mutex);
  scan = g_hash_table_lookup(task->thumbnailer->directory_scans, task->path);
  scan->cache_directory_path = g_strdup(cache_directory_path);
  scan->source_modified = directory_seconds;
  g_mutex_unlock(&task->thumbnailer->mutex);
  succeeded = TRUE;
  if (task->file_infos != 0) {
    index = 0;
    while (index < task->file_infos->len) {
      file_info = g_ptr_array_index(task->file_infos, index);
      trout_thumbnailer_scan_file(task, task->file, file_info, &cache_directory_fd,
          cache_directory_path, valid_files, directory_changed, &succeeded, &preload_remaining);
      index += 1;
    }
  } else {
    enumerated = g_ptr_array_new_with_free_func(g_object_unref);
    enumeration_succeeded = TRUE;
    error = 0;
    enumerator = g_file_enumerate_children(task->file, trout_directory_attributes, G_FILE_QUERY_INFO_NONE, 0, &error);
    if (enumerator == 0) {
      succeeded = FALSE;
      if (error != 0) {
        g_debug("Could not enumerate thumbnail directory %s: %s", task->path, error->message);
        g_error_free(error);
      }
    } else {
      while ((file_info = g_file_enumerator_next_file(enumerator, 0, &error)) != 0) {
        GFile *child = g_file_enumerator_get_child(enumerator, file_info);
        g_file_info_set_attribute_object(file_info, "standard::file", G_OBJECT(child));
        g_object_unref(child);
        trout_thumbnailer_scan_file(task, task->file, file_info, &cache_directory_fd,
            cache_directory_path, valid_files, directory_changed, &succeeded, &preload_remaining);
        g_ptr_array_add(enumerated, file_info);
      }
      if (error != 0) {
        succeeded = FALSE;
        enumeration_succeeded = FALSE;
        g_debug("Could not finish enumerating thumbnail directory %s: %s", task->path, error->message);
        g_error_free(error);
      }
      if (!g_file_enumerator_close(enumerator, 0, 0)) succeeded = enumeration_succeeded = FALSE;
      g_object_unref(enumerator);
      if (enumeration_succeeded) {
        snapshot = trout_directory_snapshot_new(task->thumbnailer, enumerated, task->sort_order);
        trout_thumbnailer_cache_directory_snapshot(task->thumbnailer, task->file, snapshot, TRUE);
        trout_directory_snapshot_unref(snapshot);
        enumerated = 0;
      }
    }
    if (enumerated != 0) g_ptr_array_unref(enumerated);
  }
  bound_paths = g_ptr_array_new_with_free_func(trout_thumbnail_entry_unref);
  g_mutex_lock(&task->thumbnailer->mutex);
  trout_thumbnailer_update_cache_index(task->thumbnailer, task->path, valid_files);
  scan->index_ready = TRUE;
  preload_files = scan->preload_files;
  scan->preload_files = 0;
  g_hash_table_iter_init(&iterator, task->thumbnailer->pictures);
  while (g_hash_table_iter_next(&iterator, &key, 0)) {
    entry = g_hash_table_lookup(valid_files, key);
    if (entry != 0) g_ptr_array_add(bound_paths, trout_thumbnail_entry_ref(entry));
  }
  g_mutex_unlock(&task->thumbnailer->mutex);
  for (index = 0; index < bound_paths->len; index += 1) {
    entry = g_ptr_array_index(bound_paths, index);
    trout_thumbnailer_schedule_cache_load(task->thumbnailer, entry);
  }
  g_ptr_array_unref(bound_paths);
  if (preload_files != 0) {
    trout_thumbnailer_preload_files(task->thumbnailer, preload_files, valid_files);
    g_ptr_array_unref(preload_files);
  }
  if (cache_directory_fd >= 0) {
    if (close(cache_directory_fd) != 0) {
      g_debug("Could not close thumbnail cache directory %s: %s", cache_directory_path, g_strerror(errno));
      succeeded = FALSE;
    }
  } else if (cache_directory_fd == -2) {
    succeeded = FALSE;
  } else if (!cache_directory_exists) {
    succeeded = FALSE;
  }
  trout_thumbnailer_finish_directory_scan(task->thumbnailer, task->path, FALSE, succeeded);
  g_hash_table_unref(valid_files);
  g_free(cache_directory_path);
}

static void
trout_thumbnailer_decoder_size(GdkPixbufLoader *loader, int width, int height, gpointer data)
{
  if (width <= 0 || height <= 0) return;
  double scale = MIN((double)trout_thumbnail_max_size / width, (double)trout_thumbnail_max_size / height);
  if (scale < 1.0) gdk_pixbuf_loader_set_size(loader, MAX(1, (int)(width * scale + 0.5)), MAX(1, (int)(height * scale + 0.5)));
  (void)data;
}

static GdkPixbuf *
trout_thumbnailer_decode_jpeg(GBytes *bytes, GError **error)
{
  GdkPixbufLoader *loader = gdk_pixbuf_loader_new_with_type("jpeg", error);
  GdkPixbuf *pixbuf = 0;
  gsize size;
  const guchar *data;
  gboolean written;
  gboolean closed;
  if (loader == 0) return 0;
  data = g_bytes_get_data(bytes, &size);
  written = gdk_pixbuf_loader_write(loader, data, size, error);
  closed = gdk_pixbuf_loader_close(loader, written ? error : 0);
  if (written && closed && gdk_pixbuf_loader_get_pixbuf(loader) != 0)
    pixbuf = g_object_ref(gdk_pixbuf_loader_get_pixbuf(loader));
  g_object_unref(loader);
  return pixbuf;
}

static GBytes *
trout_thumbnailer_read_bytes(const char *path, GError **error)
{
  char *data;
  gsize size;
  if (!g_file_get_contents(path, &data, &size, error)) return 0;
  return g_bytes_new_take(data, size);
}

static GdkPixbuf *
trout_thumbnailer_decode_source(const char *type, const char *path, GError **error)
{
  GdkPixbufLoader *loader;
  GdkPixbuf *pixbuf = 0;
  guchar buffer[65536];
  ssize_t count;
  gboolean succeeded = TRUE;
  int fd = g_open(path, O_RDONLY | O_CLOEXEC, 0);
  if (fd < 0) {
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Could not open source: %s", g_strerror(errno));
    return 0;
  }
  loader = gdk_pixbuf_loader_new_with_type(type, error);
  if (loader == 0) { close(fd); return 0; }
  g_signal_connect(loader, "size-prepared", G_CALLBACK(trout_thumbnailer_decoder_size), 0);
  while (succeeded) {
    count = read(fd, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) {
      g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Could not read source: %s", g_strerror(errno));
      succeeded = FALSE;
      break;
    }
    if (count == 0) break;
    succeeded = gdk_pixbuf_loader_write(loader, buffer, count, error);
  }
  close(fd);
  if (gdk_pixbuf_loader_close(loader, succeeded ? error : 0) && succeeded && gdk_pixbuf_loader_get_pixbuf(loader) != 0)
    pixbuf = g_object_ref(gdk_pixbuf_loader_get_pixbuf(loader));
  g_object_unref(loader);
  return pixbuf;
}

/* Read the SOF dimensions of Trout's persistent JPEG without decoding the
 * image. Segment payloads are skipped; stdio buffers the small header reads. */
static gboolean
trout_thumbnailer_jpeg_size(const char *path, guint *width, guint *height)
{
  FILE *file = g_fopen(path, "rb");
  int marker, hi, lo, length, h1, h2, w1, w2;
  gboolean ok = FALSE;
  if (file == 0) return FALSE;
  if (fgetc(file) != 0xff || fgetc(file) != 0xd8) goto done;
  while (fgetc(file) == 0xff) {
    do { marker = fgetc(file); } while (marker == 0xff);
    if (marker == EOF || marker == 0 || marker == 0xd9 || marker == 0xda) break;
    if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) continue;
    hi = fgetc(file); lo = fgetc(file);
    if (hi == EOF || lo == EOF) break;
    length = (hi << 8) | lo;
    if (length < 2) break;
    if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
      if (length < 8 || fgetc(file) == EOF) break;
      h1 = fgetc(file); h2 = fgetc(file); w1 = fgetc(file); w2 = fgetc(file);
      if (h1 == EOF || h2 == EOF || w1 == EOF || w2 == EOF) break;
      *height = (h1 << 8) | h2;
      *width = (w1 << 8) | w2;
      ok = *width != 0 && *height != 0;
      break;
    }
    if (fseek(file, length - 2, SEEK_CUR) != 0) break;
  }
 done:
  fclose(file);
  return ok;
}

status_t
trout_thumbnailer_process_file(trout_thumbnail_task *task)
{
  GFileInfo *file_info;
  GBytes *encoded = 0;
  GdkPixbuf *pixels;
  GdkTexture *texture;
  GError *error = 0;
  status_t status = trout_status_success;
  gboolean retain;
  if (task->load_only) {
    guint width, height;
    g_mutex_lock(&task->thumbnailer->mutex);
    retain = (task->retain_texture || g_hash_table_contains(task->thumbnailer->pictures, task->path)) && task->followup == 0;
    g_mutex_unlock(&task->thumbnailer->mutex);
    if (!retain) {
      if (!trout_thumbnailer_jpeg_size(task->cache_path, &width, &height)) return trout_status_error;
      trout_thumbnailer_set_size(task, width, height);
      task->size_only_complete = TRUE;
      return trout_status_success;
    }
    encoded = trout_thumbnailer_read_bytes(task->cache_path, &error);
  } else {
    file_info = trout_thumbnailer_get_source_info(task->file, task->file_info, &error);
    if (file_info != 0) {
      if (g_file_info_get_file_type(file_info) == G_FILE_TYPE_REGULAR) {
        status = trout_thumbnailer_generate_file(task, file_info, &encoded);
        task->generation_complete = status == trout_status_success;
      } else status = trout_status_error;
      g_object_unref(file_info);
    } else status = trout_status_error;
  }
  g_mutex_lock(&task->thumbnailer->mutex);
  retain = (task->retain_texture || g_hash_table_contains(task->thumbnailer->pictures, task->path)) && task->followup == 0;
  g_mutex_unlock(&task->thumbnailer->mutex);
  if (encoded != 0) {
    if (retain) {
      pixels = trout_thumbnailer_decode_jpeg(encoded, &error);
      if (pixels != 0) {
        if (task->load_only) trout_thumbnailer_set_size(task, gdk_pixbuf_get_width(pixels), gdk_pixbuf_get_height(pixels));
        GBytes *pixel_bytes = g_bytes_new_with_free_func(gdk_pixbuf_read_pixels(pixels),
            gdk_pixbuf_get_byte_length(pixels), g_object_unref, pixels);
        texture = gdk_memory_texture_new(gdk_pixbuf_get_width(pixels), gdk_pixbuf_get_height(pixels),
            GDK_MEMORY_R8G8B8, pixel_bytes, gdk_pixbuf_get_rowstride(pixels));
        g_bytes_unref(pixel_bytes);
        if (texture != 0) {
          trout_thumbnailer_publish_texture(task, texture);
          task->texture_published = TRUE;
        } else status = trout_status_error;
      } else status = trout_status_error;
    }
    g_bytes_unref(encoded);
  } else status = trout_status_error;
  if (error != 0) {
    g_debug("Could not process thumbnail %s: %s", task->path, error->message);
    g_error_free(error);
  }
  return status;
}

status_t
trout_thumbnailer_generate_file(trout_thumbnail_task *task, GFileInfo *file_info, GBytes **encoded_out)
{
  GdkPixbuf *pixbuf = 0;
  GdkPixbuf *scaled;
  GdkPixbuf *oriented;
  GError *error = 0;
  const char *extension;
  const char *type;
  status_t status;
  if (task->kind == trout_thumbnail_kind_raw) {
    pixbuf = or_gdkpixbuf_extract_rotated_thumbnail(task->path, trout_thumbnail_max_size);
  } else if (task->kind == trout_thumbnail_kind_video) {
    status = trout_thumbnailer_generate_video(task->path, &pixbuf);
    if (status != trout_status_success) return status;
  } else {
    extension = strrchr(task->path, '.') + 1;
    type = strcmp(extension, "jpg") == 0 ? "jpeg" : extension;
    pixbuf = trout_thumbnailer_decode_source(type, task->path, &error);
  }
  if (pixbuf == 0) {
    g_debug("Could not decode thumbnail source %s: %s", task->path, error != 0 ? error->message : "Decoder failed");
    g_clear_error(&error);
    return trout_status_error;
  }
  scaled = trout_thumbnailer_scale_pixbuf(pixbuf);
  g_object_unref(pixbuf);
  if (scaled == 0) return trout_status_error;
  if (task->kind == trout_thumbnail_kind_image) {
    oriented = gdk_pixbuf_apply_embedded_orientation(scaled);
    g_object_unref(scaled);
    scaled = oriented;
    if (scaled == 0) return trout_status_error;
  }
  status = trout_thumbnailer_save_pixbuf(scaled, task->cache_path, task->path, file_info, encoded_out);
  if (status == trout_status_success)
    trout_thumbnailer_set_size(task, gdk_pixbuf_get_width(scaled), gdk_pixbuf_get_height(scaled));
  g_object_unref(scaled);
  return status;
}

status_t
trout_thumbnailer_generate_video(char *path, GdkPixbuf **pixbuf_out)
{
  const char *probe_arguments[] = {"ffprobe", "-v", "error", "-show_entries", "format=duration", "-of",
      "default=noprint_wrappers=1:nokey=1", path, 0};
  GSubprocess *process;
  char *duration = 0;
  char seek[G_ASCII_DTOSTR_BUF_SIZE];
  char *filter;
  GBytes *output = 0;
  GBytes *diagnostic = 0;
  GBytes *pixels;
  const char *data;
  const char *end;
  char *header;
  gsize size;
  gsize offset;
  int width, height, depth, maximum;
  gboolean succeeded;
  GError *error = 0;
  process = g_subprocess_newv(probe_arguments, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
  if (process == 0) goto failed;
  succeeded = g_subprocess_communicate_utf8(process, 0, 0, &duration, 0, &error) && g_subprocess_get_successful(process);
  g_object_unref(process);
  if (!succeeded) goto failed;
  g_ascii_dtostr(seek, sizeof(seek), g_ascii_strtod(duration, 0) * 0.25);
  g_clear_pointer(&duration, g_free);
  filter = g_strdup_printf("thumbnail=100,scale=w='min(%u,iw)':h='min(%u,ih)':force_original_aspect_ratio=decrease",
      trout_thumbnail_max_size, trout_thumbnail_max_size);
  const char *arguments[] = {"ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-filter_threads", "1",
      "-threads", "1", "-ss", seek, "-i", path, "-map", "0:V:0", "-vf", filter, "-frames:v", "1", "-an",
      "-threads", "1", "-c:v", "pam", "-pix_fmt", "rgba", "-f", "image2pipe", "pipe:1", 0};
  process = g_subprocess_newv(arguments, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
  g_free(filter);
  if (process == 0) goto failed;
  succeeded = g_subprocess_communicate(process, 0, 0, &output, &diagnostic, &error) && g_subprocess_get_successful(process);
  g_object_unref(process);
  if (!succeeded) goto failed;
  data = g_bytes_get_data(output, &size);
  if (size == 0) goto failed;
  end = g_strstr_len(data, MIN(size, (gsize)256), "ENDHDR\n");
  if (end == 0) goto failed;
  offset = end + strlen("ENDHDR\n") - data;
  header = g_strndup(data, offset);
  succeeded = sscanf(header, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH %d\nMAXVAL %d", &width, &height, &depth, &maximum) == 4;
  g_free(header);
  if (!succeeded || width < 1 || height < 1 || width > trout_thumbnail_max_size || height > trout_thumbnail_max_size ||
      depth != 4 || maximum != 255 || size - offset != (gsize)width * height * 4) goto failed;
  pixels = g_bytes_new_from_bytes(output, offset, size - offset);
  *pixbuf_out = gdk_pixbuf_new_from_bytes(pixels, GDK_COLORSPACE_RGB, TRUE, 8, width, height, width * 4);
  g_bytes_unref(pixels);
  g_bytes_unref(output);
  g_clear_pointer(&diagnostic, g_bytes_unref);
  return *pixbuf_out != 0 ? trout_status_success : trout_status_error;
failed:
  g_debug("Could not generate video thumbnail %s: %s", path, error != 0 ? error->message : "FFmpeg did not return a complete RGBA frame");
  g_clear_error(&error);
  g_free(duration);
  if (diagnostic != 0) {
    gsize length;
    const char *message = g_bytes_get_data(diagnostic, &length);
    if (length != 0) g_debug("FFmpeg output: %.*s", (int)MIN(length, (gsize)4096), message);
    g_bytes_unref(diagnostic);
  }
  if (output != 0) g_bytes_unref(output);
  return trout_status_error;
}

status_t
trout_thumbnailer_save_pixbuf(GdkPixbuf *pixbuf, char *cache_path, char *path, GFileInfo *file_info, GBytes **encoded_out)
{
  GdkPixbuf *opaque = 0;
  char *keys[] = {"quality", 0};
  char *values[] = {trout_thumbnail_jpeg_quality, 0};
  char *encoded = 0;
  gsize size = 0;
  gsize offset = 0;
  ssize_t written;
  int fd;
  GError *error = 0;
  struct timespec times[2] = {0};
  gboolean succeeded;
  int width = gdk_pixbuf_get_width(pixbuf);
  int height = gdk_pixbuf_get_height(pixbuf);
  if (gdk_pixbuf_get_has_alpha(pixbuf)) {
    opaque = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, width, height);
    if (opaque == 0) return trout_status_error;
    gdk_pixbuf_fill(opaque, 0x000000ff);
    gdk_pixbuf_composite(pixbuf, opaque, 0, 0, width, height, 0.0, 0.0, 1.0, 1.0, GDK_INTERP_BILINEAR, 255);
  }
  succeeded = gdk_pixbuf_save_to_bufferv(opaque != 0 ? opaque : pixbuf, &encoded, &size, "jpeg", keys, values, &error);
  g_clear_object(&opaque);
  if (!succeeded) {
    g_debug("Could not encode thumbnail %s: %s", path, error != 0 ? error->message : "JPEG encoder failed");
    g_clear_error(&error);
    g_free(encoded);
    return trout_status_error;
  }
  fd = g_open(cache_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) { g_free(encoded); return trout_status_error; }
  while (offset < size) {
    written = write(fd, encoded + offset, size - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) { succeeded = FALSE; break; }
    offset += written;
  }
  if (succeeded) {
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = (time_t)g_file_info_get_attribute_uint64(file_info, "time::modified");
    succeeded = futimens(fd, times) == 0;
  }
  if (close(fd) != 0) succeeded = FALSE;
  if (!succeeded) {
    g_debug("Could not write thumbnail %s", cache_path);
    g_unlink(cache_path);
    g_free(encoded);
    return trout_status_error;
  }
  *encoded_out = g_bytes_new_take(encoded, size);
  return trout_status_success;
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
  if (strcmp(suffix, "jpg") == 0 || strcmp(suffix, "jpeg") == 0 ||
      strcmp(suffix, "png") == 0 || strcmp(suffix, "webp") == 0) return trout_thumbnail_kind_image;
  extension = thumbnailer->raw_extensions;
  while (extension != 0 && *extension != 0) {
    if (strcmp(suffix, *extension[0] == '.' ? *extension + 1 : *extension) == 0) return trout_thumbnail_kind_raw;
    extension += 1;
  }
  extension = trout_thumbnailer_video_extensions;
  while (*extension != 0) {
    if (strcmp(suffix, *extension) == 0) return trout_thumbnail_kind_video;
    extension += 1;
  }
  return 0;
}

gboolean
trout_thumbnailer_file_info_is_thumbnailable(trout_thumbnailer *thumbnailer, GFileInfo *file_info)
{
  GFileType file_type;
  file_type = g_file_info_get_file_type(file_info);
  return (file_type == G_FILE_TYPE_REGULAR || file_type == G_FILE_TYPE_SYMBOLIC_LINK) &&
      trout_thumbnailer_info_kind(thumbnailer, file_info) != 0;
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
trout_thumbnailer_publish_texture(trout_thumbnail_task *task, GdkTexture *texture)
{
  trout_thumbnailer *thumbnailer = task->thumbnailer;
  trout_thumbnail_entry *entry;
  trout_thumbnail_update *update;
  g_mutex_lock(&thumbnailer->mutex);
  entry = task->entry;
  if (!thumbnailer->stopping && task->followup == 0 &&
      g_hash_table_lookup(thumbnailer->cached_files, entry->path) == entry) {
    trout_thumbnail_entry_store_texture(thumbnailer, entry, texture);
    if (g_hash_table_contains(thumbnailer->pictures, task->path)) {
      update = entry->update;
      if (update == 0) {
        update = g_new0(trout_thumbnail_update, 1);
        update->entry = trout_thumbnail_entry_ref(entry);
        entry->update = update;
        g_queue_push_tail(&thumbnailer->updates, update);
      }
      g_set_object(&update->texture, texture);
      update->revision = entry->revision;
      if (thumbnailer->update_source_id == 0) {
        thumbnailer->update_source_id = g_idle_add_full(G_PRIORITY_DEFAULT, trout_thumbnailer_deliver_updates, thumbnailer, 0);
      }
    }
  }
  g_mutex_unlock(&thumbnailer->mutex);
  g_object_unref(texture);
}

gboolean
trout_thumbnailer_deliver_updates(gpointer user_data)
{
  trout_thumbnailer *thumbnailer;
  trout_thumbnail_update *update;
  GPtrArray *pictures;
  GPtrArray *picture_snapshot;
  GtkPicture *picture;
  guint count;
  guint index;
  gboolean keep_source;
  GQueue batch = {0};
  GHashTable *layout_batch = 0;
  gint64 now;
  trout_thumbnail_entry *entry;
  GList *link;
  thumbnailer = user_data;
  picture_snapshot = g_ptr_array_new_with_free_func(g_object_unref);
  count = 0;
  g_mutex_lock(&thumbnailer->mutex);
  while (count < trout_thumbnail_update_batch_size && !g_queue_is_empty(&thumbnailer->updates)) {
    link = g_queue_pop_head_link(&thumbnailer->updates);
    update = link->data;
    entry = update->entry;
    entry->update = 0;
    if (g_hash_table_lookup(thumbnailer->cached_files, entry->path) == entry && update->revision == entry->revision)
      g_queue_push_tail_link(&batch, link);
    else {
      trout_thumbnailer_update_destroy(update);
      g_list_free_1(link);
    }
    count += 1;
  }
  now = g_get_monotonic_time();
  if (g_hash_table_size(thumbnailer->layout_dirty_directories) != 0 &&
      now - thumbnailer->last_layout_publication >= trout_thumbnail_update_delay_milliseconds * G_TIME_SPAN_MILLISECOND) {
    layout_batch = thumbnailer->layout_dirty_directories;
    thumbnailer->layout_dirty_directories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, 0);
    thumbnailer->last_layout_publication = now;
  }
  g_mutex_unlock(&thumbnailer->mutex);
  while (!g_queue_is_empty(&batch)) {
    update = g_queue_pop_head(&batch);
    pictures = g_hash_table_lookup(thumbnailer->pictures, update->entry->path);
    if (pictures != 0) {
      index = 0;
      while (index < pictures->len) {
        picture = g_object_ref(g_ptr_array_index(pictures, index));
        g_ptr_array_add(picture_snapshot, picture);
        index += 1;
      }
      index = 0;
      while (index < picture_snapshot->len) {
        picture = g_ptr_array_index(picture_snapshot, index);
        if (gtk_picture_get_paintable(picture) != GDK_PAINTABLE(update->texture) &&
            g_strcmp0(g_object_get_data(G_OBJECT(picture), "trout_thumbnail_path"), update->entry->path) == 0)
          gtk_picture_set_paintable(picture, GDK_PAINTABLE(update->texture));
        index += 1;
      }
      g_ptr_array_set_size(picture_snapshot, 0);
    }
    trout_thumbnailer_update_destroy(update);
  }
  g_ptr_array_unref(picture_snapshot);
  if (layout_batch != 0) {
    for (index = 0; index < thumbnailer->layout_watchers->len; ++index) {
      trout_thumbnail_layout_watch *watch = g_ptr_array_index(thumbnailer->layout_watchers, index);
      watch->callback(layout_batch, watch->data);
    }
    g_hash_table_unref(layout_batch);
  }
  g_mutex_lock(&thumbnailer->mutex);
  keep_source = !g_queue_is_empty(&thumbnailer->updates) || g_hash_table_size(thumbnailer->layout_dirty_directories) != 0;
  if (keep_source) {
    thumbnailer->update_source_id = g_timeout_add_full(G_PRIORITY_DEFAULT_IDLE,
        trout_thumbnail_update_delay_milliseconds, trout_thumbnailer_deliver_updates, thumbnailer, 0);
  } else thumbnailer->update_source_id = 0;
  g_mutex_unlock(&thumbnailer->mutex);
  return G_SOURCE_REMOVE;
}

void
trout_thumbnailer_update_destroy(trout_thumbnail_update *update)
{
  trout_thumbnail_entry_unref(update->entry);
  if (update->texture != 0) g_object_unref(update->texture);
  g_free(update);
}
