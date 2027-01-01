/* SPDX-License-Identifier: MIT */
#ifndef WSX_LUT_H
#define WSX_LUT_H
#define WSX_LUT_SIZE 256

static inline bool wsx_lut_valid(const struct drm_property_blob *blob)
{
	return !blob || blob->length == WSX_LUT_SIZE * sizeof(struct drm_color_lut);
}

/* The SDR upload uses the top eight bits, including the legacy i << 8 ramp. */
static inline bool wsx_lut_identity(const struct drm_property_blob *blob)
{
	const struct drm_color_lut *lut;
	unsigned int i;

	if (!blob)
		return true;
	if (!wsx_lut_valid(blob))
		return false;
	lut = blob->data;
	for (i = 0; i < WSX_LUT_SIZE; ++i)
		if ((lut[i].red >> 8) != i || (lut[i].green >> 8) != i ||
		    (lut[i].blue >> 8) != i)
			return false;
	return true;
}

static inline void wsx_lut_row(unsigned char *dst, const unsigned char *src,
			       unsigned int width, const struct drm_color_lut *lut,
			       bool indexed)
{
	unsigned int i;

	for (i = 0; i < width; ++i, dst += 4, src += indexed ? 1 : 4) {
		unsigned int b = src[0], g = indexed ? b : src[1], r = indexed ? b : src[2];

		dst[0] = lut ? lut[b].blue >> 8 : b;
		dst[1] = lut ? lut[g].green >> 8 : g;
		dst[2] = lut ? lut[r].red >> 8 : r;
		dst[3] = 0xff;
	}
}
#endif
