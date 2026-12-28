#ifndef BC_WEB_ASSETS_H
#define BC_WEB_ASSETS_H

#include <stddef.h>

typedef struct bc_asset {
	const char *path;
	const char *mime;
	const unsigned char *data;
	size_t len;
} bc_asset;

const bc_asset *bc_asset_find(const char *path);
const bc_asset *bc_assets(size_t *count);

#endif
