/* Included by trout.c. A GtkScrollable with one retained rectangle per entry
 * and a pool of ordinary GTK rows for the current viewport. No layout or model
 * reconstruction is performed on scroll. */
#include "packed_layout.h"

typedef struct trout_packed_view TroutPackedView;
typedef struct trout_packed_view_class TroutPackedViewClass;

typedef struct {
  GtkWidget *widget;
  GtkWidget *overlay;
  GtkWidget *image;
  GtkPicture *picture;
  GtkWidget *label;
  guint position;
  guint icon_size;
  guint media_height;
  gboolean selected;
  gboolean press_valid;
} trout_packed_row;

struct trout_packed_view {
  GtkWidget parent_instance;
  trout_tab *tab;
  trout_thumbnailer *thumbnailer;
  GtkSelectionModel *model;
  GtkAdjustment *hadjustment;
  GtkAdjustment *vadjustment;
  GtkScrollablePolicy hpolicy;
  GtkScrollablePolicy vpolicy;
  gulong model_handler;
  gulong selection_handler;
  GPtrArray *files;
  GArray *cells;
  GArray *column_starts;
  GArray *sizes;
  GHashTable *rows;
  GQueue spare_rows;
  guint columns;
  guint label_width;
  guint column_width;
  guint content_height;
  guint pango_serial;
  gboolean watching_layout;
  guint focus_position;
  guint anchor_position;
  guint scroll_position;
  int viewport_width;
  int viewport_height;
  double allocated_x;
  double allocated_y;
  gboolean model_dirty;
  gboolean sizes_dirty;
  gboolean geometry_dirty;
  gboolean allocating;
  gboolean restoring_scroll;
  double restore_x;
  double restore_y;
  GtkBitset *band_initial;
  double band_start_x;
  double band_start_y;
  double band_origin_x;
  double band_origin_y;
  double band_pointer_x;
  double band_pointer_y;
  GdkModifierType band_modifiers;
  guint band_scroll_source;
  gboolean band_active;
};

struct trout_packed_view_class {
  GtkWidgetClass parent_class;
};

enum {
  trout_packed_property_0,
  trout_packed_property_hadjustment,
  trout_packed_property_vadjustment,
  trout_packed_property_hscroll_policy,
  trout_packed_property_vscroll_policy
};

G_DEFINE_TYPE_WITH_CODE(TroutPackedView, trout_packed_view, GTK_TYPE_WIDGET,
    G_IMPLEMENT_INTERFACE(GTK_TYPE_SCROLLABLE, 0))

static void trout_packed_view_stop_band(TroutPackedView *view);
static void trout_packed_view_scroll_to(TroutPackedView *view, guint position);
static void trout_packed_view_select(TroutPackedView *view, guint position, gboolean modify, gboolean extend);

static inline TroutPackedView *
trout_packed_view_for_tab(trout_tab *tab)
{
  return (TroutPackedView *)tab->grid;
}

static inline trout_packed_cell *
trout_packed_view_cell(TroutPackedView *view, guint position)
{
  return &g_array_index(view->cells, trout_packed_cell, position);
}

static inline guint
trout_packed_view_column_start(TroutPackedView *view, guint column)
{
  return g_array_index(view->column_starts, guint, column);
}

static inline double
trout_packed_view_column_x(TroutPackedView *view, guint column)
{
  return (double)column * (view->column_width + 1);
}

static inline double
trout_packed_view_offset(GtkAdjustment *adjustment)
{
  return (double)(gint64)gtk_adjustment_get_value(adjustment);
}

static guint
trout_packed_view_column_at(TroutPackedView *view, double x)
{
  if (view->columns == 0 || x <= 0) return 0;
  return (guint)MIN(x / (view->column_width + 1), view->columns - 1);
}

static void
trout_packed_row_update_selection(TroutPackedView *view, trout_packed_row *row)
{
  gboolean selected = gtk_selection_model_is_selected(view->model, row->position);
  if (selected != row->selected) {
    row->selected = selected;
    if (selected) gtk_widget_set_state_flags(row->widget, GTK_STATE_FLAG_SELECTED, FALSE);
    else gtk_widget_unset_state_flags(row->widget, GTK_STATE_FLAG_SELECTED);
  }
  if (view->focus_position == row->position && gtk_widget_has_focus(GTK_WIDGET(view)))
    gtk_widget_add_css_class(row->widget, "trout_focused");
  else gtk_widget_remove_css_class(row->widget, "trout_focused");
}

static void
trout_packed_view_selection_changed(GtkSelectionModel *model, guint position, guint count, gpointer data)
{
  TroutPackedView *view = data;
  GHashTableIter iter;
  gpointer value;
  if (view->model_dirty) return;
  g_hash_table_iter_init(&iter, view->rows);
  while (g_hash_table_iter_next(&iter, 0, &value)) {
    trout_packed_row *row = value;
    if (row->position >= position && row->position - position < count)
      trout_packed_row_update_selection(view, row);
  }
  (void)model;
}

static void
trout_packed_view_refresh_focus(TroutPackedView *view, guint position)
{
  trout_packed_row *row;
  if (view->model == 0 || view->model_dirty || position == GTK_INVALID_LIST_POSITION) return;
  row = g_hash_table_lookup(view->rows, GUINT_TO_POINTER(position + 1));
  if (row != 0) trout_packed_row_update_selection(view, row);
}

static void
trout_packed_view_set_focus_position(TroutPackedView *view, guint position)
{
  guint previous = view->focus_position;
  if (previous == position) return;
  view->focus_position = position;
  trout_packed_view_refresh_focus(view, previous);
  trout_packed_view_refresh_focus(view, position);
}

static void
trout_packed_view_focus_changed(GtkWidget *widget, GParamSpec *property, gpointer data)
{
  TroutPackedView *view = data;
  trout_packed_view_refresh_focus(view, view->focus_position);
  (void)widget;
  (void)property;
}

static void
trout_packed_row_paintable_changed(GtkPicture *picture, GParamSpec *property, gpointer data)
{
  trout_packed_row *row = data;
  gtk_widget_set_visible(row->image, gtk_picture_get_paintable(picture) == 0);
  (void)property;
}

static trout_packed_row *
trout_packed_row_create(TroutPackedView *view)
{
  trout_packed_row *row = g_new0(trout_packed_row, 1);
  GtkGesture *context_click;
  GtkGesture *primary_click;
  GtkDragSource *drag_source;
  trout_tab *tab = view->tab;
  row->position = GTK_INVALID_LIST_POSITION;
  row->widget = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, trout_icon_label_spacing);
  gtk_widget_add_css_class(row->widget, "trout_entry");
  gtk_widget_set_overflow(row->widget, GTK_OVERFLOW_HIDDEN);
  row->image = gtk_image_new();
  row->overlay = gtk_overlay_new();
  gtk_widget_set_valign(row->overlay, GTK_ALIGN_CENTER);
  gtk_widget_set_halign(row->image, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(row->image, GTK_ALIGN_CENTER);
  gtk_overlay_set_child(GTK_OVERLAY(row->overlay), row->image);
  row->picture = GTK_PICTURE(gtk_picture_new());
  gtk_picture_set_content_fit(row->picture, GTK_CONTENT_FIT_CONTAIN);
  gtk_picture_set_can_shrink(row->picture, TRUE);
  gtk_widget_set_can_target(GTK_WIDGET(row->picture), FALSE);
  gtk_overlay_add_overlay(GTK_OVERLAY(row->overlay), GTK_WIDGET(row->picture));
  gtk_overlay_set_measure_overlay(GTK_OVERLAY(row->overlay), GTK_WIDGET(row->picture), FALSE);
  row->label = gtk_label_new(0);
  gtk_label_set_xalign(GTK_LABEL(row->label), 0.0f);
  gtk_label_set_max_width_chars(GTK_LABEL(row->label), trout_filename_max_width_chars);
  gtk_label_set_single_line_mode(GTK_LABEL(row->label), TRUE);
  gtk_label_set_ellipsize(GTK_LABEL(row->label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_hexpand(row->label, TRUE);
  gtk_widget_set_valign(row->label, GTK_ALIGN_CENTER);
  gtk_box_append(GTK_BOX(row->widget), row->overlay);
  gtk_box_append(GTK_BOX(row->widget), row->label);
  g_object_set_data_full(G_OBJECT(row->widget), "trout_packed_row", row, g_free);
  g_signal_connect(row->picture, "notify::paintable", G_CALLBACK(trout_packed_row_paintable_changed), row);
  context_click = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(context_click), GDK_BUTTON_SECONDARY);
  g_signal_connect(context_click, "pressed", G_CALLBACK(trout_tab_on_entry_context_pressed), tab);
  gtk_widget_add_controller(row->widget, GTK_EVENT_CONTROLLER(context_click));
  drag_source = gtk_drag_source_new();
  gtk_drag_source_set_actions(drag_source, GDK_ACTION_COPY | GDK_ACTION_MOVE);
  g_signal_connect(drag_source, "drag-begin", G_CALLBACK(trout_tab_on_drag_begin), tab);
  g_signal_connect(drag_source, "prepare", G_CALLBACK(trout_tab_on_drag_prepare), tab);
  gtk_widget_add_controller(row->widget, GTK_EVENT_CONTROLLER(drag_source));
  primary_click = gtk_gesture_click_new();
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(primary_click), GTK_PHASE_CAPTURE);
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(primary_click), GDK_BUTTON_PRIMARY);
  g_signal_connect(primary_click, "pressed", G_CALLBACK(trout_tab_on_entry_pressed), tab);
  g_signal_connect(primary_click, "released", G_CALLBACK(trout_tab_on_entry_released), tab);
  gtk_widget_add_controller(row->widget, GTK_EVENT_CONTROLLER(primary_click));
  gtk_widget_set_child_visible(row->widget, FALSE);
  gtk_widget_set_parent(row->widget, GTK_WIDGET(view));
  return row;
}

static void
trout_packed_row_update_size(TroutPackedView *view, trout_packed_row *row)
{
  guint icon_size = view->tab->icon_size;
  guint height = trout_packed_view_cell(view, row->position)->media_height;
  if (row->icon_size == icon_size && row->media_height == height) return;
  row->icon_size = icon_size;
  row->media_height = height;
  gtk_image_set_pixel_size(GTK_IMAGE(row->image), MIN(icon_size, height));
  gtk_widget_set_size_request(row->overlay, icon_size, height);
}

static void
trout_packed_row_bind(TroutPackedView *view, trout_packed_row *row, guint position)
{
  GFileInfo *info = g_ptr_array_index(view->files, position);
  const char *name = g_file_info_get_display_name(info);
  GFileType type = g_file_info_get_file_type(info);
  gboolean thumbnailable = trout_thumbnailer_file_info_is_thumbnailable(view->thumbnailer, info);
  const char *icon;
  row->position = position;
  gtk_label_set_text(GTK_LABEL(row->label), name);
  trout_packed_row_update_size(view, row);
  if (thumbnailable && trout_thumbnailer_bind_picture(view->thumbnailer, info, row->picture) != trout_status_success)
    g_debug("Could not bind thumbnail for %s", name);
  if (gtk_picture_get_paintable(row->picture) == 0) {
    icon = type == G_FILE_TYPE_DIRECTORY ? "folder" :
        thumbnailable ? "image-x-generic" :
        type == G_FILE_TYPE_SYMBOLIC_LINK ? "emblem-symbolic-link" : "text-x-generic";
    gtk_image_set_from_icon_name(GTK_IMAGE(row->image), icon);
    gtk_widget_set_visible(row->image, TRUE);
  } else gtk_widget_set_visible(row->image, FALSE);
  trout_packed_row_update_selection(view, row);
  gtk_widget_set_child_visible(row->widget, TRUE);
}

static void
trout_packed_row_unbind(TroutPackedView *view, trout_packed_row *row)
{
  row->position = GTK_INVALID_LIST_POSITION;
  row->press_valid = FALSE;
  if (g_object_get_data(G_OBJECT(row->picture), "trout_thumbnail_path") != 0)
    trout_thumbnailer_unbind_picture(view->thumbnailer, row->picture);
  if (view->tab != 0 && view->tab->context_popover != 0 &&
      gtk_widget_get_parent(view->tab->context_popover) == row->widget) {
    GtkWidget *popover = view->tab->context_popover;
    view->tab->context_popover = 0;
    gtk_widget_unparent(popover);
  }
  gtk_widget_set_child_visible(row->widget, FALSE);
}

/* The old GtkListItem position was used by click, menu and drag handlers.
 * The row's position is now owned by the virtualized view. */
static guint
trout_tab_row_position(trout_tab *tab, GtkWidget *widget)
{
  trout_packed_row *row = g_object_get_data(G_OBJECT(widget), "trout_packed_row");
  if (row == 0 || trout_packed_view_for_tab(tab)->model_dirty) return GTK_INVALID_LIST_POSITION;
  return row->position;
}

static void
trout_packed_view_recycle_all(TroutPackedView *view)
{
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, view->rows);
  while (g_hash_table_iter_next(&iter, 0, &value)) {
    trout_packed_row *row = value;
    trout_packed_row_unbind(view, row);
    g_queue_push_tail(&view->spare_rows, row);
  }
  g_hash_table_remove_all(view->rows);
}

static void
trout_packed_view_model_changed(GListModel *model, guint position, guint removed, guint added, gpointer data)
{
  TroutPackedView *view = data;
  view->model_dirty = TRUE;
  view->sizes_dirty = TRUE;
  view->geometry_dirty = TRUE;
  view->restoring_scroll = FALSE;
  view->scroll_position = GTK_INVALID_LIST_POSITION;
  if (view->tab != 0 && view->tab->context_popover != 0) {
    GtkWidget *popover = view->tab->context_popover;
    view->tab->context_popover = 0;
    if (gtk_widget_get_parent(popover) != 0) gtk_widget_unparent(popover);
  }
  /* Keep focus on the same entry when the model splices unrelated entries. */
  if (view->focus_position != GTK_INVALID_LIST_POSITION && view->focus_position >= position) {
    if (view->focus_position - position < removed) view->focus_position = GTK_INVALID_LIST_POSITION;
    else view->focus_position = view->focus_position - removed + added;
  }
  if (view->anchor_position != GTK_INVALID_LIST_POSITION && view->anchor_position >= position) {
    if (view->anchor_position - position < removed) view->anchor_position = GTK_INVALID_LIST_POSITION;
    else view->anchor_position = view->anchor_position - removed + added;
  }
  trout_packed_view_stop_band(view);
  gtk_widget_queue_allocate(GTK_WIDGET(view));
  (void)model;
}

static void
trout_packed_view_sizes_changed(GHashTable *directories, gpointer data)
{
  TroutPackedView *view = data;
  const char *path = g_file_peek_path(view->tab->directory);
  if (path == 0 || !g_hash_table_contains(directories, path)) return;
  view->sizes_dirty = TRUE;
  view->geometry_dirty = TRUE;
  if (!view->band_active) gtk_widget_queue_allocate(GTK_WIDGET(view));
}

static void
trout_packed_view_invalidate(trout_tab *tab)
{
  TroutPackedView *view = trout_packed_view_for_tab(tab);
  trout_packed_view_stop_band(view);
  view->geometry_dirty = TRUE;
  gtk_widget_queue_allocate(GTK_WIDGET(view));
}

static void
trout_packed_view_restore_scroll(trout_tab *tab, double x, double y)
{
  TroutPackedView *view = trout_packed_view_for_tab(tab);
  view->restoring_scroll = TRUE;
  view->restore_x = x;
  view->restore_y = y;
  gtk_widget_queue_allocate(GTK_WIDGET(view));
}

/* Shape a filename at most once for this font configuration while its
 * prepared GFileInfo remains cached. The logical size fits in a pointer-sized
 * qdata value, so there is no separate per-file metric allocation. */
static void
trout_packed_view_prepare_files(TroutPackedView *view)
{
  guint count = g_list_model_get_n_items(G_LIST_MODEL(view->model));
  guint i;
  PangoContext *context = gtk_widget_get_pango_context(GTK_WIDGET(view));
  PangoFontMetrics *metrics = pango_context_get_metrics(context, 0, 0);
  int char_width = PANGO_PIXELS_CEIL(pango_font_metrics_get_approximate_char_width(metrics));
  int max_width = MAX(1, char_width) * trout_filename_max_width_chars;
  PangoLayout *layout = 0;
  char *font = pango_font_description_to_string(pango_context_get_font_description(context));
  PangoLanguage *language = pango_context_get_language(context);
  char *key = g_strdup_printf("trout_packed_label:%s:%s:%d:%d:%d", font,
      language != 0 ? pango_language_to_string(language) : "", max_width,
      pango_context_get_base_dir(context), gtk_widget_get_scale_factor(GTK_WIDGET(view)));
  GQuark metric_key = g_quark_from_string(key);
  g_free(font);
  g_free(key);
  pango_font_metrics_unref(metrics);
  view->pango_serial = pango_context_get_serial(context);
  trout_packed_view_recycle_all(view);
  g_ptr_array_set_size(view->files, 0);
  g_array_set_size(view->cells, count);
  g_array_set_size(view->sizes, count);
  g_array_set_size(view->column_starts, (gsize)count + 1);
  view->label_width = 1;
  for (i = 0; i < count; ++i) {
    GFileInfo *info = g_list_model_get_item(G_LIST_MODEL(view->model), i);
    guint packed = GPOINTER_TO_UINT(g_object_get_qdata(G_OBJECT(info), metric_key));
    guint width, height;
    g_ptr_array_add(view->files, info);
    if (packed == 0) {
      const char *name = g_file_info_get_display_name(info);
      int w, h;
      if (layout == 0) {
        layout = gtk_widget_create_pango_layout(GTK_WIDGET(view), 0);
        pango_layout_set_single_paragraph_mode(layout, TRUE);
      }
      pango_layout_set_text(layout, name != 0 ? name : "", -1);
      pango_layout_get_pixel_size(layout, &w, &h);
      width = CLAMP(w, 1, MIN(max_width, 65535));
      height = CLAMP(h, 1, 65535);
      packed = (width << 16) | height;
      g_object_set_qdata(G_OBJECT(info), metric_key, GUINT_TO_POINTER(packed));
    } else {
      width = packed >> 16;
      height = packed & 65535;
    }
    view->label_width = MAX(view->label_width, width);
    trout_packed_view_cell(view, i)->label_height = height;
  }
  g_clear_object(&layout);
  view->model_dirty = FALSE;
  view->sizes_dirty = TRUE;
  view->geometry_dirty = TRUE;
  if (view->focus_position >= count) view->focus_position = GTK_INVALID_LIST_POSITION;
  if (view->anchor_position >= count) view->anchor_position = GTK_INVALID_LIST_POSITION;
}

static void
trout_packed_view_repack(TroutPackedView *view, guint height)
{
  guint i;
  if (view->sizes_dirty) {
    trout_thumbnailer_get_sizes(view->thumbnailer, view->files, (trout_thumbnail_size *)view->sizes->data);
    view->sizes_dirty = FALSE;
  }
  for (i = 0; i < view->cells->len; ++i) {
    trout_thumbnail_size size = g_array_index(view->sizes, trout_thumbnail_size, i);
    trout_packed_view_cell(view, i)->media_height = trout_packed_media_height(size.width, size.height, view->tab->icon_size);
  }
  view->column_width = view->tab->icon_size + trout_icon_label_spacing + view->label_width;
  view->columns = trout_packed_layout_build((trout_packed_cell *)view->cells->data,
      view->cells->len, MAX(height, 1), (guint *)view->column_starts->data, &view->content_height);
  view->geometry_dirty = FALSE;
}

static void
trout_packed_view_adjustment_changed(GtkAdjustment *adjustment, gpointer data)
{
  TroutPackedView *view = data;
  if (!view->allocating) gtk_widget_queue_allocate(GTK_WIDGET(view));
  (void)adjustment;
}

static void
trout_packed_view_set_adjustment(TroutPackedView *view, GtkAdjustment **target, GtkAdjustment *adjustment)
{
  if (adjustment == *target && adjustment != 0) return;
  if (*target != 0) {
    g_signal_handlers_disconnect_by_func(*target, trout_packed_view_adjustment_changed, view);
    g_clear_object(target);
  }
  *target = adjustment != 0 ? g_object_ref_sink(adjustment) :
      g_object_ref_sink(gtk_adjustment_new(0, 0, 0, 0, 0, 0));
  g_signal_connect(*target, "value-changed", G_CALLBACK(trout_packed_view_adjustment_changed), view);
  gtk_widget_queue_allocate(GTK_WIDGET(view));
}

static void
trout_packed_view_set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
  TroutPackedView *view = (TroutPackedView *)object;
  switch (id) {
  case trout_packed_property_hadjustment:
    trout_packed_view_set_adjustment(view, &view->hadjustment, g_value_get_object(value));
    break;
  case trout_packed_property_vadjustment:
    trout_packed_view_set_adjustment(view, &view->vadjustment, g_value_get_object(value));
    break;
  case trout_packed_property_hscroll_policy:
    view->hpolicy = g_value_get_enum(value);
    gtk_widget_queue_resize(GTK_WIDGET(view));
    break;
  case trout_packed_property_vscroll_policy:
    view->vpolicy = g_value_get_enum(value);
    gtk_widget_queue_resize(GTK_WIDGET(view));
    break;
  default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
  }
}

static void
trout_packed_view_get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
  TroutPackedView *view = (TroutPackedView *)object;
  switch (id) {
  case trout_packed_property_hadjustment: g_value_set_object(value, view->hadjustment); break;
  case trout_packed_property_vadjustment: g_value_set_object(value, view->vadjustment); break;
  case trout_packed_property_hscroll_policy: g_value_set_enum(value, view->hpolicy); break;
  case trout_packed_property_vscroll_policy: g_value_set_enum(value, view->vpolicy); break;
  default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
  }
}

static void
trout_packed_view_measure(GtkWidget *widget, GtkOrientation orientation, int for_size,
    int *minimum, int *natural, int *minimum_baseline, int *natural_baseline)
{
  /* The viewport determines the layout; its request must not depend on the
   * current number of columns or on individual offscreen child widgets. */
  *minimum = 1;
  *natural = 1;
  if (minimum_baseline != 0) *minimum_baseline = -1;
  if (natural_baseline != 0) *natural_baseline = -1;
  (void)widget;
  (void)orientation;
  (void)for_size;
}

static gboolean
trout_packed_view_cell_visible(TroutPackedView *view, guint position, guint first, guint end, double y, int height)
{
  trout_packed_cell *cell;
  if (position < first || position >= end) return FALSE;
  cell = trout_packed_view_cell(view, position);
  return cell->y + cell->height > y && cell->y < y + height;
}

static void
trout_packed_view_allocate_rows(TroutPackedView *view, int width, int height)
{
  double x = trout_packed_view_offset(view->hadjustment);
  double y = trout_packed_view_offset(view->vadjustment);
  guint first = 0;
  guint end = 0;
  guint i;
  GHashTableIter iter;
  gpointer value;
  view->allocated_x = x;
  view->allocated_y = y;
  if (view->columns != 0) {
    first = trout_packed_view_column_start(view, trout_packed_view_column_at(view, x));
    end = trout_packed_view_column_start(view, trout_packed_view_column_at(view, x + MAX(width - 1, 0)) + 1);
  }
  g_hash_table_iter_init(&iter, view->rows);
  while (g_hash_table_iter_next(&iter, 0, &value)) {
    trout_packed_row *row = value;
    if (!trout_packed_view_cell_visible(view, row->position, first, end, y, height)) {
      trout_packed_row_unbind(view, row);
      g_queue_push_tail(&view->spare_rows, row);
      g_hash_table_iter_remove(&iter);
    }
  }
  for (i = first; i < end; ++i) {
    trout_packed_row *row;
    trout_packed_cell *cell;
    GtkAllocation allocation;
    gpointer key = GUINT_TO_POINTER(i + 1);
    if (!trout_packed_view_cell_visible(view, i, first, end, y, height)) continue;
    row = g_hash_table_lookup(view->rows, key);
    if (row == 0) {
      row = g_queue_pop_head(&view->spare_rows);
      if (row == 0) row = trout_packed_row_create(view);
      trout_packed_row_bind(view, row, i);
      g_hash_table_insert(view->rows, key, row);
    } else trout_packed_row_update_size(view, row);
    cell = trout_packed_view_cell(view, i);
    allocation.x = (int)(trout_packed_view_column_x(view, cell->column) - x);
    allocation.y = (int)(cell->y - y);
    allocation.width = view->column_width;
    allocation.height = cell->height;
    gtk_widget_size_allocate(row->widget, &allocation, -1);
  }
  /* Retain a small spare pool, not the maximum widget population ever seen. */
  while (view->spare_rows.length > g_hash_table_size(view->rows) / 4 + 8) {
    trout_packed_row *row = g_queue_pop_tail(&view->spare_rows);
    gtk_widget_unparent(row->widget);
  }
}

static void
trout_packed_view_size_allocate(GtkWidget *widget, int width, int height, int baseline)
{
  TroutPackedView *view = (TroutPackedView *)widget;
  guint anchor = GTK_INVALID_LIST_POSITION;
  double offset = 0;
  double x, y, total_width;
  gboolean repack;
  gboolean model_changed;
  if (view->tab == 0 || view->model == 0) return;
  view->allocating = TRUE;
  if (view->band_active && (width != view->viewport_width || height != view->viewport_height))
    trout_packed_view_stop_band(view);
  x = gtk_adjustment_get_value(view->hadjustment);
  y = gtk_adjustment_get_value(view->vadjustment);
  model_changed = view->model_dirty;
  if (model_changed || view->pango_serial != pango_context_get_serial(gtk_widget_get_pango_context(widget)))
    trout_packed_view_prepare_files(view);
  repack = view->geometry_dirty || height != view->viewport_height;
  if (view->band_active && !model_changed && height == view->viewport_height && !view->restoring_scroll) repack = FALSE;
  if (repack) {
    if (!model_changed && view->columns != 0 && !view->restoring_scroll) {
      guint column = trout_packed_view_column_at(view, x);
      anchor = trout_packed_view_column_start(view, column);
      offset = x - trout_packed_view_column_x(view, column);
    }
    trout_packed_view_repack(view, MAX(height, 1));
    if (anchor < view->cells->len)
      x = trout_packed_view_column_x(view, trout_packed_view_cell(view, anchor)->column) +
          MIN(offset, (double)view->column_width);
  }
  if (view->restoring_scroll) {
    x = view->restore_x;
    y = view->restore_y;
    view->restoring_scroll = FALSE;
  }
  if (repack || width != view->viewport_width || height != view->viewport_height) {
    total_width = view->columns != 0 ? trout_packed_view_column_x(view, view->columns) - 1 : 0;
    gtk_adjustment_configure(view->hadjustment, x, 0, MAX(total_width, width),
        MAX(1, view->column_width + 1), MAX(1, width), MAX(0, width));
    gtk_adjustment_configure(view->vadjustment, y, 0, MAX((double)view->content_height, height),
        MAX(1, view->tab->icon_size), MAX(1, height), MAX(0, height));
  } else {
    gtk_adjustment_set_value(view->hadjustment, x);
    gtk_adjustment_set_value(view->vadjustment, y);
  }
  view->viewport_width = width;
  view->viewport_height = height;
  if (view->scroll_position != GTK_INVALID_LIST_POSITION) {
    guint position = view->scroll_position;
    view->scroll_position = GTK_INVALID_LIST_POSITION;
    trout_packed_view_scroll_to(view, position);
  }
  trout_packed_view_allocate_rows(view, width, height);
  if (view->tab->context_popover != 0 && gtk_widget_get_parent(view->tab->context_popover) == widget)
    gtk_popover_present(GTK_POPOVER(view->tab->context_popover));
  view->allocating = FALSE;
  (void)baseline;
}

static void
trout_packed_view_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
  TroutPackedView *view = (TroutPackedView *)widget;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, view->rows);
  while (g_hash_table_iter_next(&iter, 0, &value)) {
    trout_packed_row *row = value;
    gtk_widget_snapshot_child(widget, row->widget, snapshot);
  }
  if (view->band_active) {
    double x = view->band_origin_x - trout_packed_view_offset(view->hadjustment);
    double y = view->band_origin_y - trout_packed_view_offset(view->vadjustment);
    graphene_rect_t band = GRAPHENE_RECT_INIT(MIN(x, view->band_pointer_x), MIN(y, view->band_pointer_y),
        MAX(x, view->band_pointer_x) - MIN(x, view->band_pointer_x),
        MAX(y, view->band_pointer_y) - MIN(y, view->band_pointer_y));
    GdkRGBA color = {0.24, 0.52, 0.89, 0.22};
    gtk_snapshot_append_color(snapshot, &color, &band);
  }
}

/* Hit testing uses the retained geometry rather than walking all model items.
 * Gaps and the unused bottom of a column are background. */
static guint
trout_packed_view_position_at(TroutPackedView *view, double x, double y)
{
  guint column, lo, hi;
  if (view->model_dirty || view->columns == 0 || x < 0 || y < 0 ||
      x >= view->viewport_width || y >= view->viewport_height) return GTK_INVALID_LIST_POSITION;
  x += view->allocated_x;
  y += view->allocated_y;
  column = trout_packed_view_column_at(view, x);
  if (x >= trout_packed_view_column_x(view, column) + view->column_width) return GTK_INVALID_LIST_POSITION;
  lo = trout_packed_view_column_start(view, column);
  hi = trout_packed_view_column_start(view, column + 1);
  while (lo < hi) {
    guint mid = lo + (hi - lo) / 2;
    trout_packed_cell *cell = trout_packed_view_cell(view, mid);
    if (y < cell->y) hi = mid;
    else if (y >= cell->y + cell->height) lo = mid + 1;
    else return mid;
  }
  return GTK_INVALID_LIST_POSITION;
}

static void
trout_packed_view_scroll_to(TroutPackedView *view, guint position)
{
  trout_packed_cell *cell;
  double x, y, left;
  if (view->model_dirty || view->viewport_width <= 0 || view->viewport_height <= 0) {
    view->scroll_position = position;
    gtk_widget_queue_allocate(GTK_WIDGET(view));
    return;
  }
  if (position >= view->cells->len) return;
  cell = trout_packed_view_cell(view, position);
  left = trout_packed_view_column_x(view, cell->column);
  x = gtk_adjustment_get_value(view->hadjustment);
  y = gtk_adjustment_get_value(view->vadjustment);
  if (left < x || view->column_width > (guint)view->viewport_width) x = left;
  else if (left + view->column_width > x + view->viewport_width) x = left + view->column_width - view->viewport_width;
  if (cell->y < y || cell->height > (guint)view->viewport_height) y = cell->y;
  else if (cell->y + cell->height > y + view->viewport_height) y = cell->y + cell->height - view->viewport_height;
  gtk_adjustment_set_value(view->hadjustment, x);
  gtk_adjustment_set_value(view->vadjustment, y);
}

static void
trout_packed_view_select(TroutPackedView *view, guint position, gboolean modify, gboolean extend)
{
  guint start, end;
  if (position >= g_list_model_get_n_items(G_LIST_MODEL(view->model))) return;
  if (extend) {
    if (view->anchor_position == GTK_INVALID_LIST_POSITION)
      view->anchor_position = view->focus_position != GTK_INVALID_LIST_POSITION ? view->focus_position : position;
    start = MIN(position, view->anchor_position);
    end = MAX(position, view->anchor_position);
    gtk_selection_model_select_range(view->model, start, end - start + 1, !modify);
  } else {
    view->anchor_position = position;
    if (modify && gtk_selection_model_is_selected(view->model, position))
      gtk_selection_model_unselect_item(view->model, position);
    else gtk_selection_model_select_item(view->model, position, !modify);
  }
  trout_packed_view_set_focus_position(view, position);
}

static void
trout_packed_view_select_and_scroll(trout_tab *tab, guint position)
{
  TroutPackedView *view = trout_packed_view_for_tab(tab);
  trout_packed_view_select(view, position, FALSE, FALSE);
  trout_packed_view_scroll_to(view, position);
  gtk_widget_grab_focus(GTK_WIDGET(view));
}

static guint
trout_packed_view_nearest_in_column(TroutPackedView *view, guint column, double center)
{
  guint i = trout_packed_view_column_start(view, column);
  guint end = trout_packed_view_column_start(view, column + 1);
  guint nearest = i;
  double best = G_MAXDOUBLE;
  for (; i < end; ++i) {
    trout_packed_cell *cell = trout_packed_view_cell(view, i);
    double distance = cell->y + cell->height / 2.0 - center;
    if (distance < 0) distance = -distance;
    if (distance < best) { best = distance; nearest = i; }
    else break;
  }
  return nearest;
}

static gboolean
trout_packed_view_key(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer data)
{
  TroutPackedView *view = data;
  guint count = g_list_model_get_n_items(G_LIST_MODEL(view->model));
  guint position = view->focus_position;
  guint next, column, target_column;
  gboolean modify = (state & GDK_CONTROL_MASK) != 0;
  gboolean extend = (state & GDK_SHIFT_MASK) != 0;
  if (state & GDK_ALT_MASK) return FALSE;
  if (modify && gdk_keyval_to_lower(keyval) == GDK_KEY_a) {
    if (extend) gtk_selection_model_unselect_all(view->model);
    else gtk_selection_model_select_all(view->model);
    return TRUE;
  }
  if (count == 0 || view->model_dirty || view->columns == 0) return FALSE;
  if (position >= count) {
    GtkBitset *selected = gtk_selection_model_get_selection(view->model);
    position = gtk_bitset_is_empty(selected) ? 0 : gtk_bitset_get_minimum(selected);
    gtk_bitset_unref(selected);
  }
  next = position;
  column = trout_packed_view_cell(view, position)->column;
  switch (keyval) {
  case GDK_KEY_Up: case GDK_KEY_KP_Up:
    if (position > trout_packed_view_column_start(view, column)) --next;
    break;
  case GDK_KEY_Down: case GDK_KEY_KP_Down:
    if (position + 1 < trout_packed_view_column_start(view, column + 1)) ++next;
    break;
  case GDK_KEY_Left: case GDK_KEY_KP_Left:
  case GDK_KEY_Right: case GDK_KEY_KP_Right:
  case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up:
  case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down: {
    guint distance = (keyval == GDK_KEY_Page_Up || keyval == GDK_KEY_Page_Down ||
        keyval == GDK_KEY_KP_Page_Up || keyval == GDK_KEY_KP_Page_Down) ?
        MAX(1u, (guint)MAX(0, view->viewport_width) / (view->column_width + 1)) : 1;
    gboolean previous = keyval == GDK_KEY_Left || keyval == GDK_KEY_KP_Left ||
        keyval == GDK_KEY_Page_Up || keyval == GDK_KEY_KP_Page_Up;
    target_column = previous ? column - MIN(column, distance) : column + MIN(view->columns - 1 - column, distance);
    if (target_column != column) {
      trout_packed_cell *cell = trout_packed_view_cell(view, position);
      next = trout_packed_view_nearest_in_column(view, target_column, cell->y + cell->height / 2.0);
    }
    break;
  }
  case GDK_KEY_Home: case GDK_KEY_KP_Home: next = 0; break;
  case GDK_KEY_End: case GDK_KEY_KP_End: next = count - 1; break;
  case GDK_KEY_Return: case GDK_KEY_KP_Enter:
    trout_tab_activate_position(view->tab, position);
    return TRUE;
  case GDK_KEY_space: case GDK_KEY_KP_Space:
    if (modify) {
      trout_packed_view_select(view, position, TRUE, FALSE);
      return TRUE;
    }
    return FALSE;
  default: return FALSE;
  }
  if (modify && !extend) {
    trout_packed_view_set_focus_position(view, next);
  } else trout_packed_view_select(view, next, modify, extend);
  trout_packed_view_scroll_to(view, next);
  (void)controller;
  (void)keycode;
  return TRUE;
}

static void
trout_packed_view_band_select(TroutPackedView *view)
{
  GtkBitset *selected = gtk_bitset_new_empty();
  GtkBitset *current;
  GtkBitset *mask;
  double x = view->band_pointer_x + trout_packed_view_offset(view->hadjustment);
  double y = view->band_pointer_y + trout_packed_view_offset(view->vadjustment);
  double left = MIN(x, view->band_origin_x), right = MAX(x, view->band_origin_x);
  double top = MIN(y, view->band_origin_y), bottom = MAX(y, view->band_origin_y);
  guint column, last;
  if (view->columns != 0 && right > left && bottom > top) {
    last = trout_packed_view_column_at(view, right);
    for (column = trout_packed_view_column_at(view, left); column <= last; ++column) {
      double column_x = trout_packed_view_column_x(view, column);
      guint lo = trout_packed_view_column_start(view, column);
      guint end = trout_packed_view_column_start(view, column + 1);
      guint hi = end, first;
      if (column_x + view->column_width <= left || column_x >= right) continue;
      while (lo < hi) {
        guint mid = lo + (hi - lo) / 2;
        trout_packed_cell *cell = trout_packed_view_cell(view, mid);
        if (cell->y + cell->height <= top) lo = mid + 1;
        else hi = mid;
      }
      first = lo;
      hi = end;
      while (lo < hi) {
        guint mid = lo + (hi - lo) / 2;
        if (trout_packed_view_cell(view, mid)->y < bottom) lo = mid + 1;
        else hi = mid;
      }
      if (lo > first) gtk_bitset_add_range(selected, first, lo - first);
    }
  }
  if (view->band_modifiers & GDK_CONTROL_MASK) {
    current = gtk_bitset_copy(view->band_initial);
    gtk_bitset_difference(current, selected);
    gtk_bitset_unref(selected);
    selected = current;
  } else if (view->band_modifiers & GDK_SHIFT_MASK) gtk_bitset_union(selected, view->band_initial);
  mask = gtk_bitset_new_range(0, view->cells->len);
  current = gtk_selection_model_get_selection(view->model);
  if (!gtk_bitset_equals(selected, current)) gtk_selection_model_set_selection(view->model, selected, mask);
  gtk_bitset_unref(current);
  gtk_bitset_unref(mask);
  gtk_bitset_unref(selected);
  gtk_widget_queue_draw(GTK_WIDGET(view));
}

static gboolean
trout_packed_view_band_scroll(gpointer data)
{
  TroutPackedView *view = data;
  double dx = 0, dy = 0;
  double old_x = gtk_adjustment_get_value(view->hadjustment);
  double old_y = gtk_adjustment_get_value(view->vadjustment);
  if (!view->band_active) { view->band_scroll_source = 0; return G_SOURCE_REMOVE; }
  if (view->band_pointer_x < 16) dx = -MAX(8.0, 16 - view->band_pointer_x);
  else if (view->band_pointer_x > view->viewport_width - 16) dx = MAX(8.0, view->band_pointer_x - view->viewport_width + 16);
  if (view->band_pointer_y < 16) dy = -MAX(8.0, 16 - view->band_pointer_y);
  else if (view->band_pointer_y > view->viewport_height - 16) dy = MAX(8.0, view->band_pointer_y - view->viewport_height + 16);
  gtk_adjustment_set_value(view->hadjustment, old_x + dx);
  gtk_adjustment_set_value(view->vadjustment, old_y + dy);
  if (old_x != gtk_adjustment_get_value(view->hadjustment) || old_y != gtk_adjustment_get_value(view->vadjustment))
    trout_packed_view_band_select(view);
  return G_SOURCE_CONTINUE;
}

static void
trout_packed_view_stop_band(TroutPackedView *view)
{
  if (view->band_scroll_source != 0) {
    g_source_remove(view->band_scroll_source);
    view->band_scroll_source = 0;
  }
  g_clear_pointer(&view->band_initial, gtk_bitset_unref);
  if (view->band_active) {
    view->band_active = FALSE;
    view->tab->selection_band_active = FALSE;
    if (view->model_handler != 0) {
      trout_tab_update_status(view->tab);
      if (trout_window_get_current_tab(view->tab->window) == view->tab)
        trout_window_update_custom_actions(view->tab->window);
    }
    gtk_widget_queue_draw(GTK_WIDGET(view));
    if (view->geometry_dirty) gtk_widget_queue_allocate(GTK_WIDGET(view));
  }
}

static void
trout_packed_view_band_begin(GtkGestureDrag *gesture, double x, double y, gpointer data)
{
  TroutPackedView *view = data;
  trout_packed_view_stop_band(view);
  if (view->model_dirty || gtk_widget_pick(GTK_WIDGET(view), x, y, GTK_PICK_DEFAULT) != GTK_WIDGET(view) ||
      trout_packed_view_position_at(view, x, y) != GTK_INVALID_LIST_POSITION) {
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }
  view->band_initial = gtk_selection_model_get_selection(view->model);
  view->band_modifiers = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
  view->band_start_x = x;
  view->band_start_y = y;
  view->band_origin_x = x + view->allocated_x;
  view->band_origin_y = y + view->allocated_y;
}

static void
trout_packed_view_band_update(GtkGestureDrag *gesture, double dx, double dy, gpointer data)
{
  TroutPackedView *view = data;
  if (view->band_initial == 0) return;
  if (!view->band_active) {
    if (dx * dx + dy * dy < 16) return;
    view->band_active = TRUE;
    view->tab->selection_band_active = TRUE;
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    view->band_scroll_source = g_timeout_add(50, trout_packed_view_band_scroll, view);
  }
  view->band_pointer_x = view->band_start_x + dx;
  view->band_pointer_y = view->band_start_y + dy;
  trout_packed_view_band_select(view);
}

static void
trout_packed_view_band_end(GtkGestureDrag *gesture, double dx, double dy, gpointer data)
{
  trout_packed_view_stop_band(data);
  (void)gesture;
  (void)dx;
  (void)dy;
}

static void
trout_packed_view_band_cancel(GtkGesture *gesture, GdkEventSequence *sequence, gpointer data)
{
  trout_packed_view_stop_band(data);
  (void)gesture;
  (void)sequence;
}

static void
trout_packed_view_root(GtkWidget *widget)
{
  TroutPackedView *view = (TroutPackedView *)widget;
  GTK_WIDGET_CLASS(trout_packed_view_parent_class)->root(widget);
  if (view->model != 0 && view->model_handler == 0) {
    view->model_handler = g_signal_connect(view->model, "items-changed", G_CALLBACK(trout_packed_view_model_changed), view);
    view->selection_handler = g_signal_connect(view->model, "selection-changed", G_CALLBACK(trout_packed_view_selection_changed), view);
    view->model_dirty = TRUE;
  }
  if (view->thumbnailer != 0 && !view->watching_layout) {
    trout_thumbnailer_watch_layout(view->thumbnailer, trout_packed_view_sizes_changed, view);
    view->watching_layout = TRUE;
    view->sizes_dirty = TRUE;
    view->geometry_dirty = TRUE;
    gtk_widget_queue_allocate(widget);
  }
}

static void
trout_packed_view_unroot(GtkWidget *widget)
{
  TroutPackedView *view = (TroutPackedView *)widget;
  if (view->watching_layout) {
    trout_thumbnailer_unwatch_layout(view->thumbnailer, view);
    view->watching_layout = FALSE;
  }
  if (view->model_handler != 0) {
    g_signal_handler_disconnect(view->model, view->model_handler);
    g_signal_handler_disconnect(view->model, view->selection_handler);
    view->model_handler = view->selection_handler = 0;
  }
  trout_packed_view_stop_band(view);
  trout_packed_view_recycle_all(view);
  if (view->tab != 0 && view->tab->context_popover != 0 &&
      gtk_widget_get_parent(view->tab->context_popover) == widget) {
    GtkWidget *popover = view->tab->context_popover;
    view->tab->context_popover = 0;
    gtk_widget_unparent(popover);
  }
  GTK_WIDGET_CLASS(trout_packed_view_parent_class)->unroot(widget);
}

static void
trout_packed_view_dispose(GObject *object)
{
  TroutPackedView *view = (TroutPackedView *)object;
  GtkWidget *child;
  if (view->model != 0) {
    if (view->watching_layout) {
      trout_thumbnailer_unwatch_layout(view->thumbnailer, view);
      view->watching_layout = FALSE;
    }
    if (view->model_handler != 0) {
      g_signal_handler_disconnect(view->model, view->model_handler);
      g_signal_handler_disconnect(view->model, view->selection_handler);
      view->model_handler = view->selection_handler = 0;
    }
    trout_packed_view_stop_band(view);
    trout_packed_view_recycle_all(view);
    g_clear_object(&view->model);
    view->tab = 0;
  }
  while ((child = gtk_widget_get_first_child(GTK_WIDGET(view))) != 0) gtk_widget_unparent(child);
  g_queue_clear(&view->spare_rows);
  if (view->hadjustment != 0) g_signal_handlers_disconnect_by_func(view->hadjustment, trout_packed_view_adjustment_changed, view);
  if (view->vadjustment != 0) g_signal_handlers_disconnect_by_func(view->vadjustment, trout_packed_view_adjustment_changed, view);
  g_clear_object(&view->hadjustment);
  g_clear_object(&view->vadjustment);
  G_OBJECT_CLASS(trout_packed_view_parent_class)->dispose(object);
}

static void
trout_packed_view_finalize(GObject *object)
{
  TroutPackedView *view = (TroutPackedView *)object;
  g_ptr_array_unref(view->files);
  g_array_unref(view->cells);
  g_array_unref(view->column_starts);
  g_array_unref(view->sizes);
  g_hash_table_unref(view->rows);
  G_OBJECT_CLASS(trout_packed_view_parent_class)->finalize(object);
}

static void
trout_packed_view_class_init(TroutPackedViewClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);
  object_class->get_property = trout_packed_view_get_property;
  object_class->set_property = trout_packed_view_set_property;
  object_class->dispose = trout_packed_view_dispose;
  object_class->finalize = trout_packed_view_finalize;
  g_object_class_override_property(object_class, trout_packed_property_hadjustment, "hadjustment");
  g_object_class_override_property(object_class, trout_packed_property_vadjustment, "vadjustment");
  g_object_class_override_property(object_class, trout_packed_property_hscroll_policy, "hscroll-policy");
  g_object_class_override_property(object_class, trout_packed_property_vscroll_policy, "vscroll-policy");
  widget_class->measure = trout_packed_view_measure;
  widget_class->size_allocate = trout_packed_view_size_allocate;
  widget_class->snapshot = trout_packed_view_snapshot;
  widget_class->root = trout_packed_view_root;
  widget_class->unroot = trout_packed_view_unroot;
  gtk_widget_class_set_css_name(widget_class, "troutview");
  gtk_widget_class_set_accessible_role(widget_class, GTK_ACCESSIBLE_ROLE_LIST_BOX);
}

static void
trout_packed_view_init(TroutPackedView *view)
{
  view->files = g_ptr_array_new_with_free_func(g_object_unref);
  view->cells = g_array_new(FALSE, FALSE, sizeof(trout_packed_cell));
  view->column_starts = g_array_new(FALSE, FALSE, sizeof(guint));
  view->sizes = g_array_new(FALSE, FALSE, sizeof(trout_thumbnail_size));
  view->rows = g_hash_table_new(g_direct_hash, g_direct_equal);
  g_queue_init(&view->spare_rows);
  view->model_dirty = TRUE;
  view->sizes_dirty = TRUE;
  view->geometry_dirty = TRUE;
  view->focus_position = GTK_INVALID_LIST_POSITION;
  view->anchor_position = GTK_INVALID_LIST_POSITION;
  view->scroll_position = GTK_INVALID_LIST_POSITION;
  view->viewport_width = -1;
  view->viewport_height = -1;
  gtk_widget_set_focusable(GTK_WIDGET(view), TRUE);
  gtk_widget_set_overflow(GTK_WIDGET(view), GTK_OVERFLOW_HIDDEN);
  trout_packed_view_set_adjustment(view, &view->hadjustment, 0);
  trout_packed_view_set_adjustment(view, &view->vadjustment, 0);
}

static GtkWidget *
trout_packed_view_new(trout_tab *tab)
{
  TroutPackedView *view = g_object_new(trout_packed_view_get_type(), 0);
  GtkEventController *keys = gtk_event_controller_key_new();
  GtkGesture *band = gtk_gesture_drag_new();
  view->tab = tab;
  view->thumbnailer = tab->window->thumbnailer;
  view->model = GTK_SELECTION_MODEL(g_object_ref(tab->selection));
  g_signal_connect(view, "notify::has-focus", G_CALLBACK(trout_packed_view_focus_changed), view);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(trout_packed_view_key), view);
  gtk_widget_add_controller(GTK_WIDGET(view), keys);
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(band), GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(band), GTK_PHASE_CAPTURE);
  g_signal_connect(band, "drag-begin", G_CALLBACK(trout_packed_view_band_begin), view);
  g_signal_connect(band, "drag-update", G_CALLBACK(trout_packed_view_band_update), view);
  g_signal_connect(band, "drag-end", G_CALLBACK(trout_packed_view_band_end), view);
  g_signal_connect(band, "cancel", G_CALLBACK(trout_packed_view_band_cancel), view);
  gtk_widget_add_controller(GTK_WIDGET(view), GTK_EVENT_CONTROLLER(band));
  return GTK_WIDGET(view);
}
