#include "shapes.h"
int rect_area(Rect r) { return r.w * r.h; }
Rect rect_union(Rect a, Rect b) {
    int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w, y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (Rect){ x0, y0, x1 - x0, y1 - y0 };
}
void rect_grow(Rect *r, int by) { r->x -= by; r->y -= by; r->w += 2 * by; r->h += 2 * by; }
Sprite sprite_new(int x, int y) { return (Sprite){ { x, y, 16, 16 }, { 1.0f, 0.5f, 0.25f, 255 }, 3 }; }
float color_brightness(Color c) { return (c.r + c.g + c.b) / 3.0f; }
