// SPDX-License-Identifier: GPL-2.0+ OR Apache-2.0
/*
 * zxc compressor for erofs-utils
 *
 * Copyright (C) 2026, Bertrand Lebonnois <zxc.codec@gmail.com>
 */
#include "erofs/internal.h"
#include "erofs/print.h"
#include "erofs/config.h"
#include <zxc_buffer.h>
#include <zxc_constants.h>
#include <zxc_error.h>
#include <stdlib.h>
#include "compressor.h"
#include "erofs/atomic.h"

#if ZXC_VERSION_NUMBER < 10000
#error "libzxc >= 1.0.0 is required"
#endif

#if ZXC_BLOCK_SIZE_MIN_LOG2 != Z_EROFS_ZXC_MIN_BLOCKSIZE_BITS || \
    ZXC_BLOCK_SIZE_MAX_LOG2 != Z_EROFS_ZXC_MAX_BLOCKSIZE_BITS
#error "libzxc block size limits don't match the EROFS on-disk format"
#endif

struct erofs_zxc_context {
	zxc_cctx *cctx;
	u8 *fitblk_buffer;
	unsigned int fitblk_bufsiz;
	unsigned int fitblk_margin;
};

/* RAW blocks start with zero bytes, which would be taken as 0padding */
static bool zxc_block_is_raw(const void *blk)
{
	return !*(const u8 *)blk;
}

static int compressor_zxc_compress(const struct erofs_compress *c,
				   const void *src, unsigned int srcsize,
				   void *dst, unsigned int dstcapacity)
{
	struct erofs_zxc_context *ctx = c->private_data;
	int64_t csize;

	if (srcsize > c->dict_size)
		return -EOPNOTSUPP;

	csize = zxc_compress_block(ctx->cctx, src, srcsize, dst, dstcapacity);
	if (csize < 0) {
		if (csize == ZXC_ERROR_DST_TOO_SMALL)
			return -ENOSPC;
		erofs_err("ZXC compress failed: %s", zxc_error_name(csize));
		return -EFAULT;
	}
	if (zxc_block_is_raw(dst))
		return -ENOSPC;
	return csize;
}

static int zxc_compress_destsize(const struct erofs_compress *c,
				 const void *src, unsigned int *srcsize,
				 void *dst, unsigned int dstsize)
{
	struct erofs_zxc_context *ctx = c->private_data;
	unsigned int bufsiz = dstsize + ctx->fitblk_margin;
	size_t l = 0;
	int64_t l_csize = 0;
	size_t r = min_t(size_t, *srcsize, c->dict_size) + 1;
	size_t m;

	if (bufsiz > ctx->fitblk_bufsiz) {
		u8 *buf = realloc(ctx->fitblk_buffer, bufsiz);

		if (!buf)
			return -ENOMEM;
		ctx->fitblk_bufsiz = bufsiz;
		ctx->fitblk_buffer = buf;
	}

	m = dstsize * 4;
	for (;;) {
		int64_t csize;

		m = max(m, l + 1);
		m = min(m, r - 1);

		csize = zxc_compress_block(ctx->cctx, src, m,
					   ctx->fitblk_buffer, bufsiz);
		if (csize < 0) {
			if (csize == ZXC_ERROR_DST_TOO_SMALL)
				goto doesnt_fit;
			erofs_err("ZXC compress failed: %s",
				  zxc_error_name(csize));
			return -EFAULT;
		}

		if ((size_t)csize <= dstsize &&
		    !zxc_block_is_raw(ctx->fitblk_buffer)) {
			memcpy(dst, ctx->fitblk_buffer, csize);
			l = m;
			l_csize = csize;
			if (r <= l + 1 || csize + 1 >= (int64_t)dstsize)
				break;
			m = (dstsize * m) / csize;
		} else {
doesnt_fit:
			r = m;
			if (r <= l + 1)
				break;
			m = (l + r) / 2;
		}
	}
	if (!l)
		return -ENOSPC;
	*srcsize = l;
	return l_csize;
}

static int compressor_zxc_exit(struct erofs_compress *c)
{
	struct erofs_zxc_context *ctx = c->private_data;

	if (!ctx)
		return -EINVAL;

	free(ctx->fitblk_buffer);
	zxc_free_cctx(ctx->cctx);
	free(ctx);
	c->private_data = NULL;
	return 0;
}

static int erofs_compressor_zxc_setlevel(struct erofs_compress *c,
					 int compression_level)
{
	if (compression_level < 0)
		compression_level = erofs_compressor_zxc.default_level;

	if (compression_level < ZXC_LEVEL_FASTEST ||
	    compression_level > erofs_compressor_zxc.best_level) {
		erofs_err("invalid ZXC compression level %d (valid: %d-%d)",
			  compression_level, ZXC_LEVEL_FASTEST,
			  erofs_compressor_zxc.best_level);
		return -EINVAL;
	}
	c->compression_level = compression_level;
	return 0;
}

/* dictsize is the max ZXC block size, stored on disk as blocksizebits */
static int erofs_compressor_zxc_setdictsize(struct erofs_compress *c,
					    u32 dict_size,
					    u32 pclustersize_max)
{
	if (!dict_size) {
		dict_size = min_t(u32, ZXC_BLOCK_SIZE_MAX,
				  pclustersize_max << 3);
		dict_size = max_t(u32, ZXC_BLOCK_SIZE_MIN,
				  1U << ilog2(dict_size));
	}

	if (dict_size != 1U << ilog2(dict_size) ||
	    dict_size < ZXC_BLOCK_SIZE_MIN ||
	    dict_size > erofs_compressor_zxc.max_dictsize) {
		erofs_err("invalid ZXC block size %u (power of two in %u-%u)",
			  dict_size, ZXC_BLOCK_SIZE_MIN,
			  erofs_compressor_zxc.max_dictsize);
		return -EINVAL;
	}
	c->dict_size = dict_size;
	return 0;
}

static int compressor_zxc_init(struct erofs_compress *c)
{
	struct erofs_zxc_context *ctx = c->private_data;
	static erofs_atomic_bool_t __warnonce;
	size_t bound;
	int err;

	if (!ctx) {
		ctx = calloc(1, sizeof(*ctx));
		if (!ctx)
			return -ENOMEM;
		c->private_data = ctx;
	}

	if (!ctx->cctx) {
		ctx->cctx = zxc_create_cctx();
		if (!ctx->cctx) {
			err = -ENOMEM;
			goto err_out;
		}
	}

	err = zxc_cctx_set_param(ctx->cctx, ZXC_C_LEVEL, c->compression_level);
	if (err != ZXC_OK) {
		erofs_err("failed to set ZXC compression level %d: %s",
			  c->compression_level, zxc_error_name(err));
		err = -EINVAL;
		goto err_out;
	}

	err = zxc_cctx_set_param(ctx->cctx, ZXC_C_BLOCK_SIZE, c->dict_size);
	if (err != ZXC_OK) {
		erofs_err("failed to set ZXC block size %u: %s",
			  c->dict_size, zxc_error_name(err));
		err = -EINVAL;
		goto err_out;
	}

	bound = zxc_compress_block_bound(c->dict_size);
	if (bound < c->dict_size) {
		err = -EINVAL;
		goto err_out;
	}
	ctx->fitblk_margin = bound - c->dict_size;

	if (!erofs_atomic_test_and_set(&__warnonce))
		erofs_warn("EXPERIMENTAL ZXC compressor in use. Use at your own risk!");
	return 0;

err_out:
	compressor_zxc_exit(c);
	return err;
}

const struct erofs_compressor erofs_compressor_zxc = {
	.default_level = ZXC_LEVEL_DEFAULT,
	.best_level = ZXC_LEVEL_ULTRA,
	.max_dictsize = ZXC_BLOCK_SIZE_MAX,
	.init = compressor_zxc_init,
	.exit = compressor_zxc_exit,
	.setlevel = erofs_compressor_zxc_setlevel,
	.setdictsize = erofs_compressor_zxc_setdictsize,
	.compress = compressor_zxc_compress,
	.compress_destsize = zxc_compress_destsize,
};
