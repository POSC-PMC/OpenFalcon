// SPDX-License-Identifier: MIT
// Lightweight Skyline Bottom-Left rectangle packer (stb_rect_pack-compatible API).
#pragma once

#include <limits.h>
#include <stddef.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int stbrp_coord;

typedef struct stbrp_rect {
    int id;
    stbrp_coord w, h;
    stbrp_coord x, y;
    int was_packed;
} stbrp_rect;

typedef struct stbrp_node {
    stbrp_coord x, y;
    struct stbrp_node *next;
} stbrp_node;

typedef struct stbrp_context {
    int width;
    int height;
    int align;
    int init_mode;
    int heuristic;
    int num_nodes;
    stbrp_node *active_head;
    stbrp_node *free_head;
    stbrp_node extra[2];
} stbrp_context;

#define STBRP_HEURISTIC_Skyline_default 0
#define STBRP_HEURISTIC_Skyline_BL_sortHeight 0
#define STBRP_HEURISTIC_Skyline_BF_sortHeight 1

void stbrp_init_target(stbrp_context *context, int width, int height, stbrp_node *nodes, int num_nodes);
int stbrp_pack_rects(stbrp_context *context, stbrp_rect *rects, int num_rects);

#ifdef STB_RECT_PACK_IMPLEMENTATION

static int stbrp__skyline_find_min_y(stbrp_context *c, stbrp_node *first, int x0, int width, int *pwaste) {
    (void)c;
    stbrp_node *node = first;
    int x1 = x0 + width;
    int min_y = 0;
    int visited_width = 0;
    int waste_area = 0;

    while (node->x < x1) {
        if (node->y > min_y) {
            waste_area += visited_width * (node->y - min_y);
            min_y = node->y;
            if (node->x < x0) {
                visited_width += node->next->x - x0;
            } else {
                visited_width += node->next->x - node->x;
            }
        } else {
            int under_width = node->next->x - node->x;
            if (under_width + visited_width > width) {
                under_width = width - visited_width;
            }
            waste_area += under_width * (min_y - node->y);
            visited_width += under_width;
        }
        node = node->next;
    }

    *pwaste = waste_area;
    return min_y;
}

typedef struct stbrp__findresult {
    int x, y;
    stbrp_node **prev_link;
} stbrp__findresult;

static stbrp__findresult stbrp__skyline_find_best_pos(stbrp_context *c, int width, int height) {
    int best_waste = (1 << 30);
    int best_x = 0;
    int best_y = (1 << 30);
    stbrp__findresult fr;
    stbrp_node **prev = &c->active_head;
    stbrp_node *node = c->active_head;
    stbrp_node **best = NULL;

    width = (width + c->align - 1);
    width -= width % c->align;

    if (width > c->width || height > c->height) {
        fr.prev_link = NULL;
        fr.x = fr.y = 0;
        return fr;
    }

    while (node->x + width <= c->width) {
        int waste = 0;
        int y = stbrp__skyline_find_min_y(c, node, node->x, width, &waste);
        if (c->heuristic == STBRP_HEURISTIC_Skyline_BL_sortHeight) {
            if (y < best_y) {
                best_y = y;
                best = prev;
            }
        } else {
            if (y + height <= c->height) {
                if (y < best_y || (y == best_y && waste < best_waste)) {
                    best_y = y;
                    best_waste = waste;
                    best = prev;
                }
            }
        }
        prev = &node->next;
        node = node->next;
    }

    best_x = (best == NULL) ? 0 : (*best)->x;
    if (best == NULL || best_y + height > c->height) {
        fr.prev_link = NULL;
        fr.x = fr.y = 0;
        return fr;
    }

    fr.prev_link = best;
    fr.x = best_x;
    fr.y = best_y;
    return fr;
}

static stbrp__findresult stbrp__skyline_pack_rectangle(stbrp_context *context, int width, int height) {
    stbrp__findresult res = stbrp__skyline_find_best_pos(context, width, height);
    stbrp_node *node;
    stbrp_node *cur;

    if (res.prev_link == NULL || res.y + height > context->height || context->free_head == NULL) {
        res.prev_link = NULL;
        return res;
    }

    node = context->free_head;
    node->x = (stbrp_coord)res.x;
    node->y = (stbrp_coord)(res.y + height);

    context->free_head = node->next;

    cur = *res.prev_link;
    if (cur->x < res.x) {
        stbrp_node *next = cur->next;
        cur->next = node;
        cur = next;
    } else {
        *res.prev_link = node;
    }

    while (cur->next && cur->next->x <= res.x + width) {
        stbrp_node *next = cur->next;
        cur->next = context->free_head;
        context->free_head = cur;
        cur = next;
    }

    node->next = cur;
    if (cur->x < res.x + width) {
        cur->x = (stbrp_coord)(res.x + width);
    }

    return res;
}

static int stbrp__rect_height_compare(const void *a, const void *b) {
    const stbrp_rect *p = (const stbrp_rect *)a;
    const stbrp_rect *q = (const stbrp_rect *)b;
    if (p->h > q->h) return -1;
    if (p->h < q->h) return 1;
    return (p->w > q->w) ? -1 : (p->w < q->w);
}

static int stbrp__rect_original_order(const void *a, const void *b) {
    const stbrp_rect *p = (const stbrp_rect *)a;
    const stbrp_rect *q = (const stbrp_rect *)b;
    return (p->was_packed < q->was_packed) ? -1 : (p->was_packed > q->was_packed);
}

void stbrp_init_target(stbrp_context *context, int width, int height, stbrp_node *nodes, int num_nodes) {
    int i;
    for (i = 0; i < num_nodes - 1; ++i) {
        nodes[i].next = &nodes[i + 1];
    }
    nodes[num_nodes - 1].next = NULL;

    context->init_mode = 1;
    context->heuristic = STBRP_HEURISTIC_Skyline_default;
    context->free_head = &nodes[0];
    context->active_head = &context->extra[0];
    context->width = width;
    context->height = height;
    context->num_nodes = num_nodes;
    context->align = 1;

    context->extra[0].x = 0;
    context->extra[0].y = 0;
    context->extra[0].next = &context->extra[1];
    context->extra[1].x = (stbrp_coord)width;
    context->extra[1].y = (1 << 30);
    context->extra[1].next = NULL;
}

int stbrp_pack_rects(stbrp_context *context, stbrp_rect *rects, int num_rects) {
    int i;
    int all_rects_packed = 1;

    for (i = 0; i < num_rects; ++i) {
        rects[i].was_packed = i;
    }

    if (num_rects > 1) {
        qsort(rects, (size_t)num_rects, sizeof(rects[0]), stbrp__rect_height_compare);
    }

    for (i = 0; i < num_rects; ++i) {
        if (rects[i].w == 0 || rects[i].h == 0) {
            rects[i].x = rects[i].y = 0;
        } else {
            stbrp__findresult fr = stbrp__skyline_pack_rectangle(context, rects[i].w, rects[i].h);
            if (fr.prev_link) {
                rects[i].x = (stbrp_coord)fr.x;
                rects[i].y = (stbrp_coord)fr.y;
            } else {
                rects[i].x = rects[i].y = (stbrp_coord)INT_MAX;
            }
        }
    }

    if (num_rects > 1) {
        qsort(rects, (size_t)num_rects, sizeof(rects[0]), stbrp__rect_original_order);
    }

    for (i = 0; i < num_rects; ++i) {
        rects[i].was_packed = !(rects[i].x == (stbrp_coord)INT_MAX && rects[i].y == (stbrp_coord)INT_MAX);
        if (!rects[i].was_packed) {
            all_rects_packed = 0;
        }
    }

    return all_rects_packed;
}

#endif /* STB_RECT_PACK_IMPLEMENTATION */

#ifdef __cplusplus
}
#endif
