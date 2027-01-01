/* SPDX-License-Identifier: MIT */
#ifndef WSX_PACKED_H
#define WSX_PACKED_H

/* Little-endian DRM storage. Work bytewise for unaligned pitches and offsets. */
static inline unsigned int wsx_packed_cpp(unsigned int format)
{
	switch (format) {
	case DRM_FORMAT_C8:
	case DRM_FORMAT_RGB332:
	case DRM_FORMAT_BGR233:
		return 1;
	case DRM_FORMAT_XRGB4444:
	case DRM_FORMAT_XBGR4444:
	case DRM_FORMAT_ARGB4444:
	case DRM_FORMAT_ABGR4444:
	case DRM_FORMAT_RGBX4444:
	case DRM_FORMAT_RGBA4444:
	case DRM_FORMAT_BGRX4444:
	case DRM_FORMAT_BGRA4444:
	case DRM_FORMAT_RGBX5551:
	case DRM_FORMAT_RGBA5551:
	case DRM_FORMAT_BGRX5551:
	case DRM_FORMAT_BGRA5551:
	case DRM_FORMAT_XBGR1555:
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_XRGB1555:
	case DRM_FORMAT_RGB565:
		return 2;
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888:
		return 3;
	case DRM_FORMAT_RGBX8888:
	case DRM_FORMAT_RGBA8888:
	case DRM_FORMAT_BGRX8888:
	case DRM_FORMAT_BGRA8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_ABGR2101010:
		return 4;
	case DRM_FORMAT_XRGB16161616:
	case DRM_FORMAT_ARGB16161616:
	case DRM_FORMAT_XBGR16161616:
	case DRM_FORMAT_ABGR16161616:
		return 8;
	default:
		return 0;
	}
}

static inline unsigned int wsx_expand5(unsigned int v)
{
	return (v << 3) | (v >> 2);
}

static inline unsigned char wsx_unorm10(unsigned int v)
{
	return ((v & 1023) * 255 + 511) / 1023;
}

/* Round a little-endian UNORM16 component to the SDR upload range. */
static inline unsigned char wsx_unorm16(const unsigned char *p)
{
	return (p[0] + ((unsigned int)p[1] << 8) + 128) / 257;
}

/* The upload worker consumes packed B8G8R8X8, independent of the source pitch. */
static inline void wsx_expand_row(unsigned char *dst, const unsigned char *src,
				  unsigned int width, unsigned int format)
{
	unsigned int x;

	if (format == DRM_FORMAT_RGB332 || format == DRM_FORMAT_BGR233) {
		for (x = 0; x < width; x++, dst += 4) {
			unsigned int p = *src++;
			unsigned int r = format == DRM_FORMAT_RGB332 ? p >> 5 : p & 7;
			unsigned int g = (p >> (format == DRM_FORMAT_RGB332 ? 2 : 3)) & 7;
			unsigned int b = format == DRM_FORMAT_RGB332 ? p & 3 : p >> 6;

			dst[0] = b * 85;
			dst[1] = (g * 255 + 3) / 7;
			dst[2] = (r * 255 + 3) / 7;
			dst[3] = 0xff;
		}
		return;
	}

	/* X or alpha occupies the first byte in little-endian storage. */
	if (format == DRM_FORMAT_RGBX8888 || format == DRM_FORMAT_RGBA8888 ||
	    format == DRM_FORMAT_BGRX8888 || format == DRM_FORMAT_BGRA8888) {
		unsigned int low = (format == DRM_FORMAT_BGRX8888 ||
				    format == DRM_FORMAT_BGRA8888) ? 2 : 0;

		for (x = 0; x < width; x++, src += 4, dst += 4) {
			dst[low] = src[1];
			dst[1] = src[2];
			dst[2 - low] = src[3];
			dst[3] = 0xff;
		}
		return;
	}

	if (wsx_packed_cpp(format) == 8) {
		unsigned int low = (format == DRM_FORMAT_XBGR16161616 ||
				    format == DRM_FORMAT_ABGR16161616) ? 2 : 0;

		for (x = 0; x < width; x++, src += 8, dst += 4) {
			dst[low] = wsx_unorm16(src);
			dst[1] = wsx_unorm16(src + 2);
			dst[2 - low] = wsx_unorm16(src + 4);
			dst[3] = 0xff;
		}
		return;
	}

	if (wsx_packed_cpp(format) == 2) {
		unsigned int low = (format == DRM_FORMAT_BGR565 || format == DRM_FORMAT_XBGR1555 ||
				    format == DRM_FORMAT_ABGR1555 || format == DRM_FORMAT_XBGR4444 ||
				    format == DRM_FORMAT_ABGR4444 ||
				    format == DRM_FORMAT_BGRX4444 || format == DRM_FORMAT_BGRA4444 ||
				    format == DRM_FORMAT_BGRX5551 || format == DRM_FORMAT_BGRA5551) ? 2 : 0;
		/* Discard low padding or alpha before decoding the RGB fields. */
		unsigned int shift = (format == DRM_FORMAT_RGBX4444 || format == DRM_FORMAT_RGBA4444 ||
				      format == DRM_FORMAT_BGRX4444 || format == DRM_FORMAT_BGRA4444) ? 4 :
				     (format == DRM_FORMAT_RGBX5551 || format == DRM_FORMAT_RGBA5551 ||
				      format == DRM_FORMAT_BGRX5551 || format == DRM_FORMAT_BGRA5551) ? 1 : 0;
		unsigned int four = shift == 4 || format == DRM_FORMAT_XRGB4444 || format == DRM_FORMAT_XBGR4444 ||
				    format == DRM_FORMAT_ARGB4444 || format == DRM_FORMAT_ABGR4444;
		unsigned int six = format == DRM_FORMAT_RGB565 || format == DRM_FORMAT_BGR565;

		for (x = 0; x < width; x++, src += 2, dst += 4) {
			unsigned int p = (src[0] | (src[1] << 8)) >> shift;
			unsigned int g = (p >> 5) & 63;

			if (four) {
				dst[low] = (p & 15) * 17;
				dst[1] = ((p >> 4) & 15) * 17;
				dst[2 - low] = ((p >> 8) & 15) * 17;
			} else {
				dst[low] = wsx_expand5(p & 31);
				dst[1] = six ? (g << 2) | (g >> 4) : wsx_expand5(g & 31);
				dst[2 - low] = wsx_expand5((p >> (six ? 11 : 10)) & 31);
			}
			dst[3] = 0xff;
		}
		return;
	}

	if (format == DRM_FORMAT_XRGB2101010 || format == DRM_FORMAT_ARGB2101010 ||
	    format == DRM_FORMAT_XBGR2101010 || format == DRM_FORMAT_ABGR2101010) {
		unsigned int low = (format == DRM_FORMAT_XBGR2101010 ||
				    format == DRM_FORMAT_ABGR2101010) ? 2 : 0;

		/* The primary upload is opaque SDR. Ignore the two high bits. */
		for (x = 0; x < width; x++, src += 4, dst += 4) {
			unsigned int p = src[0] | (src[1] << 8) | (src[2] << 16) |
					 ((unsigned int)src[3] << 24);

			dst[low] = wsx_unorm10(p);
			dst[1] = wsx_unorm10(p >> 10);
			dst[2 - low] = wsx_unorm10(p >> 20);
			dst[3] = 0xff;
		}
		return;
	}

	for (x = 0; x < width; x++, dst += 4) {
		if (format == DRM_FORMAT_BGR888 || format == DRM_FORMAT_XBGR8888 ||
		    format == DRM_FORMAT_ABGR8888) {
			dst[0] = src[2];
			dst[1] = src[1];
			dst[2] = src[0];
			src += format == DRM_FORMAT_BGR888 ? 3 : 4;
		} else if (format == DRM_FORMAT_RGB888) {
			dst[0] = src[0];
			dst[1] = src[1];
			dst[2] = src[2];
			src += 3;
		} else {
			return;
		}
		dst[3] = 0xff;
	}
}
#endif
