#include "jpeg_encoder.h"
#include "log.h"

#include <stdlib.h>
#include <turbojpeg.h>

struct bc_jpeg {
	tjhandle tj;
	int quality;
	uint8_t *buf;
	unsigned long cap;
};

bc_jpeg *bc_jpeg_open(int quality)
{
	bc_jpeg *enc = calloc(1, sizeof *enc);
	if (!enc)
		return NULL;
	enc->tj = tjInitCompress();
	if (!enc->tj) {
		bc_log_error("tjInitCompress failed: %s", tjGetErrorStr());
		free(enc);
		return NULL;
	}
	if (quality < 40)
		quality = 40;
	if (quality > 95)
		quality = 95;
	enc->quality = quality;
	bc_log_info("jpeg tiles 4:4:4 quality=%d", quality);
	return enc;
}

void bc_jpeg_close(bc_jpeg *enc)
{
	if (!enc)
		return;
	if (enc->tj)
		tjDestroy(enc->tj);
	free(enc->buf);
	free(enc);
}

int bc_jpeg_encode_bgra(bc_jpeg *enc, const uint8_t *bgra, int width, int height,
			uint8_t **out, int *out_len)
{
	return bc_jpeg_encode_bgra_ex(enc, bgra, width, height, TJSAMP_444,
				      enc ? enc->quality : 0, out, out_len);
}

int bc_jpeg_encode_bgra_ex(bc_jpeg *enc, const uint8_t *bgra, int width, int height,
			   int samp, int quality, uint8_t **out, int *out_len)
{
	unsigned long need;
	unsigned long size;
	unsigned char *dst;
	if (!enc || !bgra || width <= 0 || height <= 0 || !out || !out_len)
		return -1;
	if (samp != TJSAMP_420)
		samp = TJSAMP_444;
	if (quality <= 0)
		quality = enc->quality;
	if (quality < 40)
		quality = 40;
	if (quality > 95)
		quality = 95;
	need = tjBufSize(width, height, TJSAMP_444);
	if (need > enc->cap) {
		uint8_t *nb = realloc(enc->buf, need);
		if (!nb)
			return -1;
		enc->buf = nb;
		enc->cap = need;
	}
	dst = enc->buf;
	size = enc->cap;
	if (tjCompress2(enc->tj, bgra, width, width * 4, height, TJPF_BGRA, &dst, &size,
			samp, quality, TJFLAG_FASTDCT | TJFLAG_NOREALLOC) != 0) {
		bc_log_error("tjCompress2 failed: %s", tjGetErrorStr2(enc->tj));
		return -1;
	}
	*out = enc->buf;
	*out_len = (int)size;
	return 0;
}
