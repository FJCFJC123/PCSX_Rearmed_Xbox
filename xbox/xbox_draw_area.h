/* Included by the DX8 and D3D9 renderers after the replay queue. */
#ifndef XBOX_DRAW_AREA_H
#define XBOX_DRAW_AREA_H

static void flush_batch(void);
static dx8_area screen_area = {0, 0, 4096, 4096};
static dx8_area native_area = {0, 0, 1024, 512};

static int area_equal(const dx8_area &a, const dx8_area &b)
{
	return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
static int area_empty(const dx8_area &a)
{
	return a.left >= a.right || a.top >= a.bottom;
}

extern "C" void xbox_dx8_draw_area(const dx8_area *screen, const dx8_area *native)
{
	if (area_equal(*screen, screen_area) && area_equal(*native, native_area)) return;
	flush_batch();
	screen_area = *screen;
	native_area = *native;
}

/* Geometry does not use the four fill fields. Reuse them to retain
 * native clipping through the deferred pass without growing the queue. */
static void remember_area(int k)
{
	g_rtcmd[k].fx = native_area.left;  g_rtcmd[k].fy = native_area.top;
	g_rtcmd[k].fw = native_area.right; g_rtcmd[k].fh = native_area.bottom;
}
static int same_area(int k)
{
	return g_rtcmd[k].fx == native_area.left && g_rtcmd[k].fy == native_area.top &&
	       g_rtcmd[k].fw == native_area.right && g_rtcmd[k].fh == native_area.bottom;
}

static void enable_area(const dx8_area &a)
{
#ifdef PC_DX8
	RECT r = { a.left, a.top, a.right, a.bottom };
	g_dev->SetScissorRect(&r);
	g_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
#else
	D3DRECT r = { a.left, a.top, a.right, a.bottom };
	g_dev->SetScissors(1, FALSE, &r);
#endif
}
static void disable_area(void)
{
#ifdef PC_DX8
	g_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
#else
	g_dev->SetScissors(0, FALSE, NULL);
#endif
}

/* Restrict geometry only. Never leak the scissor to a transfer, UI
 * overlay or present. Reuse equal successive rectangles during replay. */
struct AreaState {
	dx8_area current;
	bool active;
	AreaState() : active(false) {}
	void reset() {
		if (active) disable_area();
		active = false;
	}
	void set(const dx8_area &a, int w, int h) {
		if (a.left <= 0 && a.top <= 0 && a.right >= w && a.bottom >= h) { reset(); return; }
		if (active && area_equal(current, a)) return;
		enable_area(a);
		active = true;
		current = a;
	}
	bool replay(int i) {
		if (g_rtcmd[i].type != 0 && g_rtcmd[i].type != 4) { reset(); return true; }
		dx8_area a = {g_rtcmd[i].fx, g_rtcmd[i].fy, g_rtcmd[i].fw, g_rtcmd[i].fh};
		if (area_empty(a)) return false;
		set(a, 1024, 512);
		return true;
	}
};
#endif
