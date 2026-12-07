#ifndef trout_thumbnailer_h_included
#define trout_thumbnailer_h_included

#include <gtk/gtk.h>

#define trout_status_group 1
#define trout_status_success 0
#define trout_status_error 1
#define trout_thumbnail_max_size 512
#define trout_directory_attributes "standard::name,standard::display-name,standard::type,standard::is-hidden,standard::is-symlink,standard::size,time::modified"
#define trout_sort_name_descending 0
#define trout_sort_name_ascending 1
#define trout_sort_modified_descending 2
#define trout_sort_modified_ascending 3
#define trout_sort_size_descending 4
#define trout_sort_size_ascending 5
#define trout_sort_order_count 6

typedef int status_t;
typedef struct trout_thumbnailer trout_thumbnailer;
typedef struct trout_directory_snapshot trout_directory_snapshot;

typedef struct {
  guint width;
  guint height;
} trout_thumbnail_size;

/* Size metadata is retained independently of decoded textures. The callback
 * runs on the main thread once per consolidated size-publication batch. */
typedef void (*trout_thumbnail_layout_changed)(GHashTable *directories, gpointer data);
void trout_thumbnailer_get_sizes(trout_thumbnailer *thumbnailer, GPtrArray *files, trout_thumbnail_size *sizes);
void trout_thumbnailer_watch_layout(trout_thumbnailer *thumbnailer, trout_thumbnail_layout_changed callback, gpointer data);
void trout_thumbnailer_unwatch_layout(trout_thumbnailer *thumbnailer, gpointer data);

struct trout_directory_snapshot {
  gint references;
  GPtrArray *files;
  GHashTable *positions;
  guint *visible_positions;
  guint sort_order;
  guint64 bytes;
};

trout_directory_snapshot *trout_directory_snapshot_new(trout_thumbnailer *thumbnailer, GPtrArray *files, guint sort_order);
trout_directory_snapshot *trout_directory_snapshot_ref(trout_directory_snapshot *snapshot);
void trout_directory_snapshot_unref(gpointer snapshot);
trout_directory_snapshot *trout_thumbnailer_get_directory_snapshot(trout_thumbnailer *thumbnailer, GFile *directory);
void trout_thumbnailer_cache_directory_snapshot(trout_thumbnailer *thumbnailer, GFile *directory, trout_directory_snapshot *snapshot, gboolean speculative);

status_t trout_thumbnailer_create(trout_thumbnailer **thumbnailer_out);
status_t trout_thumbnailer_stop(trout_thumbnailer *thumbnailer);
void trout_thumbnailer_destroy(gpointer data);
status_t trout_thumbnailer_schedule_directory(trout_thumbnailer *thumbnailer, GFile *directory, guint sort_order);
status_t trout_thumbnailer_schedule_directory_info(trout_thumbnailer *thumbnailer, GFile *directory, trout_directory_snapshot *snapshot);
status_t trout_thumbnailer_refresh_directory(trout_thumbnailer *thumbnailer, GFile *directory);
gboolean trout_thumbnailer_file_info_is_thumbnailable(trout_thumbnailer *thumbnailer, GFileInfo *file_info);
status_t trout_thumbnailer_bind_picture(trout_thumbnailer *thumbnailer, GFileInfo *info, GtkPicture *picture);
void trout_thumbnailer_unbind_picture(trout_thumbnailer *thumbnailer, GtkPicture *picture);

#endif
