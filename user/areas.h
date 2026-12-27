#pragma once
// Rectangles to draw again, for wm and libvui (M40c), and how a window tells wm about more than one: a WM_REQ_PRESENT's
// text holds up to WM_AREAS of them, in pixels, the first empty one ends them; y0 and y1 are the rows they are in.
// Include wm.h first. Not in it, because every port that opens a window is built again when that changes.

#define WM_AREAS 4
struct area { int x0, y0, x1, y1; };
_Static_assert(sizeof(struct area[WM_AREAS]) == sizeof(((struct wm_request *)0)->text), "the areas fill a request's text");

// Adds a to the list of *n, at most max. It joins one it is near when that costs no more pixels than the two apart, and
// the last one when the list is full.
static inline void area_add(struct area *list, int *n, int max, struct area a)
{
    if (a.x0 >= a.x1 || a.y0 >= a.y1)
        return;
    for (int i = 0; i < *n; i++)
    {
        struct area *d = &list[i], u = { a.x0 < d->x0 ? a.x0 : d->x0, a.y0 < d->y0 ? a.y0 : d->y0, a.x1 > d->x1 ? a.x1 : d->x1, a.y1 > d->y1 ? a.y1 : d->y1 };
        long apart = (long)(a.x1 - a.x0) * (a.y1 - a.y0) + (long)(d->x1 - d->x0) * (d->y1 - d->y0);
        if ((long)(u.x1 - u.x0) * (u.y1 - u.y0) > apart && (i < max - 1 || *n < max))
            continue;
        a = u; // it may now be near another
        *d = list[--*n];
        i = -1;
    }
    list[(*n)++] = a;
}
