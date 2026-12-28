#include <stdio.h>
#include <stdlib.h>
#include <turbojpeg.h>

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/tmp/boxcast_cam.jpg";
	int w = 1280, h = 720;
	unsigned char *rgb = malloc((size_t)w * (size_t)h * 3);
	unsigned char *jpeg = NULL;
	unsigned long jpeg_len = 0;
	tjhandle tj;
	FILE *fp;
	int x, y;
	if (!rgb)
		return 1;
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			unsigned char *p = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3;
			p[0] = 20;
			p[1] = 180;
			p[2] = 40;
		}
	}
	tj = tjInitCompress();
	if (!tj || tjCompress2(tj, rgb, w, 0, h, TJPF_RGB, &jpeg, &jpeg_len, TJSAMP_420, 78, 0) < 0) {
		fprintf(stderr, "jpeg encode failed\n");
		return 1;
	}
	fp = fopen(path, "wb");
	if (!fp || fwrite(jpeg, 1, jpeg_len, fp) != jpeg_len) {
		fprintf(stderr, "write %s failed\n", path);
		return 1;
	}
	fclose(fp);
	tjFree(jpeg);
	tjDestroy(tj);
	free(rgb);
	printf("%lu\n", jpeg_len);
	return 0;
}
