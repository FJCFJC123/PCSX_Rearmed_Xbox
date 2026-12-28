/* Native 1024x512 VRAM, 32x32 pixels per bit. Each row fits in one
 * 32-bit word. Keep the existing signed division at the negative edges. */
#ifndef XBOX_RT_COVERAGE_H
#define XBOX_RT_COVERAGE_H
#include <xmmintrin.h>

static unsigned g_rt_dirty[16];

static __forceinline unsigned rt_columns(int left, int right)
{
	int first = left / 32, last = (right - 1) / 32;
	if (first < 0) first = 0;
	if (last > 31) last = 31;
	if (first > last) return 0;
	return (~0u << first) & (~0u >> (31 - last));
}

static __forceinline void rt_mark_dirty(int x0, int y0, int x1, int y1)
{
	unsigned mask = rt_columns(x0, x1);
	int first = y0 / 32, last = (y1 - 1) / 32;
	if (first < 0) first = 0;
	if (last > 15) last = 15;
	for (int row = first; row <= last; ++row) g_rt_dirty[row] |= mask;
}

static inline int rt_intersects(int x, int y, int w, int h)
{
	unsigned mask = rt_columns(x, x + w);
	int first = y / 32, last = (y + h - 1) / 32;
	if (first < 0) first = 0;
	if (last > 15) last = 15;
	for (int row = first; row <= last; ++row)
		if (g_rt_dirty[row] & mask) return 1;
	return 0;
}

/* The two native floats are adjacent even when the vertex is unaligned.
 * MOVLPS copies only that pair. MINPS/MAXPS track both axes together.
 * CVTTSS2SI preserves the original truncation without changing FP mode. */
struct RtBounds {
	__m128 lo, hi;
	__forceinline RtBounds() : lo(_mm_set1_ps(1e9f)), hi(_mm_set1_ps(-1e9f)) {}
	__forceinline void copy(float *dst, const float *src)
	{
		__m128 xy = _mm_loadl_pi(_mm_setzero_ps(), (const __m64 *)src);
		_mm_storel_pi((__m64 *)dst, xy);
		lo = _mm_min_ps(lo, xy);
		hi = _mm_max_ps(hi, xy);
	}
	__forceinline void mark() const
	{
		int left = _mm_cvtt_ss2si(lo);
		int right = _mm_cvtt_ss2si(hi);
		int top = _mm_cvtt_ss2si(_mm_shuffle_ps(lo, lo, _MM_SHUFFLE(1,1,1,1)));
		int bottom = _mm_cvtt_ss2si(_mm_shuffle_ps(hi, hi, _MM_SHUFFLE(1,1,1,1)));
		rt_mark_dirty(left, top, right + 1, bottom + 1);
	}
};
#endif
