// A C library with its own (32-bit, float) struct types, as real C APIs have.
#include <stdint.h>
typedef struct { int x, y, w, h; } Rect;
typedef struct { float r, g, b; unsigned char a; } Color;
typedef struct { Rect bounds; Color fill; int layer; } Sprite;
int rect_area(Rect r);
Rect rect_union(Rect a, Rect b);
void rect_grow(Rect *r, int by);
Sprite sprite_new(int x, int y);
float color_brightness(Color c);
