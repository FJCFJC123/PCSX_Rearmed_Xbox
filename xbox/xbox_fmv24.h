/* Convert the PS1 packed display into a pitched A1R5G5B5 target.
 * Source X is in 16-bit words. Packed pixels wrap within each row. */
#ifndef XBOX_FMV24_H
#define XBOX_FMV24_H

static void fmv24_unpack(const unsigned short *vram, int src_x, int src_y,
                         int w, int h, void *pixels, int pitch)
{
	const unsigned char *vram8 = (const unsigned char *)vram;
	int px, py;
	if (!vram8 || !pixels || w <= 0 || h <= 0 || w > 1024 || h > 512 || pitch < w * 2 || (pitch & 1))
		return;
	for (py = 0; py < h; py++) {
		const unsigned char *row = vram8 + ((src_y + py) & 511) * 2048;
		int start = (src_x * 2) & 2047;
		const unsigned char *s = row + start;
		int limit = (2048 - start) / 3;
		if (limit > w) limit = w;
		unsigned short *d = (unsigned short *)((unsigned char *)pixels + py * pitch);
		for (px = 0; px < limit; px++) {
			unsigned R = s[px * 3 + 0], G = s[px * 3 + 1], B = s[px * 3 + 2];   /* PS1 24-bit: R,G,B bytes */
			d[px] = (unsigned short)(0x8000 | ((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3));   /* -> A1R5G5B5 */
		}
		/* The last pixel can straddle a VRAM row boundary. */
		for (; px < w; px++) {
			int off = start + px * 3;
			unsigned R = row[off & 2047], G = row[(off + 1) & 2047], B = row[(off + 2) & 2047];
			d[px] = (unsigned short)(0x8000 | ((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3));
		}
	}
}
#endif
