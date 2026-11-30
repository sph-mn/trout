#ifndef trout_packed_layout_h_included
#define trout_packed_layout_h_included

#include <stddef.h>
#include <stdint.h>

typedef struct {
  unsigned int media_height;
  unsigned int label_height;
  unsigned int height;
  unsigned int y;
  unsigned int column;
} trout_packed_cell;

/* The zoom value is the maximum displayed dimension, not the height of
 * a square cell. Unknown dimensions use the ordinary fallback icon size. */
static inline unsigned int
trout_packed_media_height(unsigned int width, unsigned int height, unsigned int zoom)
{
  unsigned int longest;
  uint64_t scaled;
  if (width == 0 || height == 0) return zoom;
  longest = width > height ? width : height;
  scaled = ((uint64_t)height * zoom + longest / 2) / longest;
  return scaled != 0 ? (unsigned int)scaled : 1;
}

/* One pass, preserving the model order. Each column occupies a contiguous
 * range in the model. A row taller than the viewport gets its own column. */
static inline unsigned int
trout_packed_layout_build(trout_packed_cell *cells, unsigned int count,
    unsigned int available_height, unsigned int *starts, unsigned int *content_height)
{
  unsigned int column = 0;
  uint64_t y = 0;
  unsigned int i;
  *content_height = available_height;
  starts[0] = 0;
  for (i = 0; i < count; ++i) {
    trout_packed_cell *cell = &cells[i];
    cell->height = cell->media_height > cell->label_height ? cell->media_height : cell->label_height;
    if (cell->height == 0) cell->height = 1;
    if (y != 0 && y + cell->height > available_height) {
      starts[++column] = i;
      y = 0;
    }
    cell->column = column;
    cell->y = (unsigned int)y;
    y += cell->height;
    if (y > *content_height) *content_height = (unsigned int)y;
    ++y; /* exactly one pixel, only between entries in a column */
  }
  if (count != 0) ++column;
  starts[column] = count;
  return column;
}

#endif
