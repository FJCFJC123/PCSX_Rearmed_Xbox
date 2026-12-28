/* Compare the Xbox SSE1 coverage path against the previous scalar,
 * one-byte-per-cell implementation. Build for 32-bit x86. */
#include <stdio.h>
#include <string.h>
#include "xbox_rt_coverage.h"

static unsigned char cells[16][32];
static int original(int x, int y, int w, int h, int mark)
{
	int first = x / 32, top = y / 32, last = (x + w - 1) / 32, bottom = (y + h - 1) / 32;
	if (first < 0) first = 0;
	if (top < 0) top = 0;
	if (last > 31) last = 31;
	if (bottom > 15) bottom = 15;
	for (int row = top; row <= bottom; ++row) {
		for (int col = first; col <= last; ++col) {
			if (mark) cells[row][col] = 1;
			else if (cells[row][col]) return 1;
		}
	}
	return 0;
}

static unsigned random_word()
{
	static unsigned seed = 182;
	seed = 1664525u * seed + 1013904223u;
	return seed;
}

int main()
{
	const int edges[] = {-2048,-33,-32,-31,-1,0,1,31,32,33,511,512,513,991,992,1023,1024,2048};
	for (int i = 0; i < 50000; ++i) {
		if (i % 4 == 0) {
			memset(cells, 0, sizeof(cells));
			memset(g_rt_dirty, 0, sizeof(g_rt_dirty));
		}
		int x = edges[random_word() % 18], y = edges[random_word() % 18];
		int w = (random_word() >> 16) % 1025, h = (random_word() >> 16) % 513;
		if (i & 1) {
			rt_mark_dirty(x, y, x + w, y + h);
			original(x, y, w, h, 1);
		} else {
			float lo[2] = {1e9f,1e9f}, hi[2] = {-1e9f,-1e9f};
			RtBounds bounds;
			int n = (i & 2) ? 3 : 6;
			for (int j = 0; j < n; ++j) {
				float src[3], dst[3] = {0,0,123.0f};
				for (int k = 0; k < 2; ++k) {
					float v = (float)(k ? y : x) + ((int)(random_word() >> 22) - 512) * 0.25f;
					src[k] = v;
					if (v < lo[k]) lo[k] = v;
					if (v > hi[k]) hi[k] = v;
				}
				bounds.copy(dst, src);
				if (memcmp(src, dst, 2 * sizeof(float)) || dst[2] != 123.0f) return 1;
			}
			bounds.mark();
			original((int)lo[0], (int)lo[1], (int)hi[0] + 1 - (int)lo[0],
				(int)hi[1] + 1 - (int)lo[1], 1);
		}
		for (int r = 0; r < 16; ++r)
			for (int c = 0; c < 32; ++c)
				if (((g_rt_dirty[r] >> c) & 1u) != cells[r][c]) return 2;
		x = edges[random_word() % 18];
		y = edges[random_word() % 18];
		if (original(x,y,w,h,0) != rt_intersects(x,y,w,h)) return 3;
	}
	puts("VRAM coverage: 50000 updates and queries matched scalar grid");
	return 0;
}
