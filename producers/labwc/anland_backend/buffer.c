/*
 * dmabuf import and external swapchain for the Anland backend.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "internal.h"

#ifdef HAVE_ANLAND

static void buffer_destroy(struct wlr_buffer *base) {
	struct anland_buffer *buffer = wl_container_of(base, buffer, base);
	if (buffer->map) {
		munmap(buffer->map, buffer->map_size);
	}
	if (buffer->attrs.fd[0] >= 0) {
		close(buffer->attrs.fd[0]);
	}
	free(buffer);
}

static bool buffer_get_dmabuf(struct wlr_buffer *base,
		struct wlr_dmabuf_attributes *attrs) {
	struct anland_buffer *buffer = wl_container_of(base, buffer, base);
	*attrs = buffer->attrs;
	return true;
}

static void buffer_dma_sync(struct anland_buffer *buffer, uint32_t flags) {
	struct dma_buf_sync sync = { .flags = flags };
	ioctl(buffer->attrs.fd[0], DMA_BUF_IOCTL_SYNC, &sync);
}

/*
 * CPU access for the pixman renderer (used by the fully static build, and as
 * a WLR_RENDERER=pixman fallback in the regular package).  The consumer's
 * dmabuf must be mmap-able; linear GBM/gralloc buffers are.  A failed mmap
 * simply reports "not CPU accessible" so the GPU path can still be used.
 */
static bool buffer_begin_data_ptr_access(struct wlr_buffer *base,
		uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct anland_buffer *buffer = wl_container_of(base, buffer, base);
	if (buffer->map || buffer->attrs.n_planes != 1 ||
			buffer->attrs.stride[0] == 0) {
		return false;
	}
	size_t offset = buffer->attrs.offset[0];
	size_t size = offset + (size_t)buffer->attrs.stride[0] * buffer->attrs.height;
	if (size == 0) {
		return false;
	}
	void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
		buffer->attrs.fd[0], 0);
	if (map == MAP_FAILED) {
		return false;
	}
	uint32_t sync = DMA_BUF_SYNC_START |
		(flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE ?
			DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ);
	buffer_dma_sync(buffer, sync);
	buffer->map = map;
	buffer->map_size = size;
	buffer->sync_flags = sync;
	*data = (char *)map + offset;
	*format = buffer->attrs.format;
	*stride = buffer->attrs.stride[0];
	return true;
}

static void buffer_end_data_ptr_access(struct wlr_buffer *base) {
	struct anland_buffer *buffer = wl_container_of(base, buffer, base);
	if (!buffer->map) {
		return;
	}
	buffer_dma_sync(buffer, DMA_BUF_SYNC_END |
		(buffer->sync_flags & DMA_BUF_SYNC_WRITE));
	munmap(buffer->map, buffer->map_size);
	buffer->map = NULL;
	buffer->map_size = 0;
	buffer->sync_flags = 0;
}

static const struct wlr_buffer_impl buffer_impl = {
	.destroy = buffer_destroy,
	.get_dmabuf = buffer_get_dmabuf,
	.begin_data_ptr_access = buffer_begin_data_ptr_access,
	.end_data_ptr_access = buffer_end_data_ptr_access,
};

static size_t select_slot(void *data) {
	struct anland_output *output = data;
	anland_de_target_t target;
	if (anland_de_backend_get_writable_target(output->de, &target) != 0 ||
			target.generation != output->generation ||
			target.count != output->buffer_count ||
			target.index >= output->buffer_count) {
		return SIZE_MAX;
	}
	struct anland_buffer *buffer = output->buffers[target.index];
	return !buffer || buffer->submitted ? SIZE_MAX : target.index;
}

void labwc_anland_drop_buffers(struct anland_output *output) {
	for (uint32_t i = 0; i < output->buffer_count; ++i) {
		struct anland_buffer *buffer = output->buffers[i];
		if (buffer && buffer->submitted) {
			buffer->submitted = false;
			wlr_buffer_unlock(&buffer->base);
		}
	}
	wlr_swapchain_destroy(output->swapchain);
	output->swapchain = NULL;
	memset(output->buffers, 0, sizeof(output->buffers));
	output->buffer_count = 0;
	output->generation = 0;
}

static bool supported_format(uint32_t format) {
	switch (format) {
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
		return true;
	default:
		return false;
	}
}

bool labwc_anland_import_buffers(struct anland_output *output) {
	anland_de_target_t target;
	if (anland_de_backend_get_writable_target(output->de, &target) != 0) {
		target = (anland_de_target_t){0};
		if (anland_de_backend_get_target(output->de, &target) != 0) {
			return false;
		}
	}
	if (target.count == 0 || target.count > ANLAND_DEVICE_MAX_BUFS ||
			target.count > WLR_SWAPCHAIN_CAP) {
		return false;
	}
	const uint32_t count = target.count;
	struct wlr_buffer *buffers[ANLAND_DEVICE_MAX_BUFS] = {0};
	struct wlr_drm_format_set formats = {0};
	uint32_t format_code = 0;
	for (uint32_t i = 0; i < count; ++i) {
		anland_device_fb_t fb = {.fd = -1};
		if (anland_device_get_drm_fb(output->device, (int)i, &fb) < 0) {
			goto fail;
		}
		if (!supported_format(fb.format)) {
			wlr_log(WLR_ERROR, "anland: consumer buffer format 0x%" PRIX32
				" is not an 8-bit SDR format; select an 8-bit SDR mode "
				"in the Anland app", fb.format);
			close(fb.fd);
			goto fail;
		}
		if (fb.width != output->mode.width ||
				fb.height != output->mode.height || !fb.stride ||
				(i && fb.format != format_code)) {
			close(fb.fd);
			goto fail;
		}
		format_code = fb.format;
		struct anland_buffer *buffer = calloc(1, sizeof(*buffer));
		if (!buffer) {
			close(fb.fd);
			goto fail;
		}
		buffer->attrs = (struct wlr_dmabuf_attributes){
			.width = fb.width,
			.height = fb.height,
			.format = fb.format,
			.modifier = fb.modifier,
			.n_planes = 1,
			.offset = {fb.offset},
			.stride = {fb.stride},
			.fd = {fb.fd},
		};
		wlr_buffer_init(&buffer->base, &buffer_impl, fb.width, fb.height);
		output->buffers[i] = buffer;
		buffers[i] = &buffer->base;
		if (!wlr_drm_format_set_add(&formats, fb.format, fb.modifier)) {
			goto fail;
		}
	}
	const struct wlr_drm_format *format =
		wlr_drm_format_set_get(&formats, format_code);
	if (!format) {
		goto fail;
	}
	output->swapchain = wlr_swapchain_create_external(output->mode.width,
		output->mode.height, format, buffers, count, select_slot, output);
	if (!output->swapchain) {
		goto fail;
	}
	output->buffer_count = count;
	output->generation = target.generation;
	wlr_drm_format_set_finish(&formats);
	return true;
fail:
	wlr_drm_format_set_finish(&formats);
	for (uint32_t i = 0; i < count; ++i) {
		if (buffers[i]) {
			wlr_buffer_drop(buffers[i]);
		}
	}
	memset(output->buffers, 0, sizeof(output->buffers));
	return false;
}

bool labwc_anland_release_buffer(struct anland_output *output, uint64_t id,
		int fence) {
	struct anland_buffer *buffer =
		id && id <= output->buffer_count ? output->buffers[id - 1] : NULL;
	bool ok = true;
	if (fence >= 0) {
		if (buffer && buffer->submitted && !output->session_lost) {
			/* Import the release sync_file into the dmabuf reservation so
			 * the renderer's implicit synchronization orders reuse
			 * GPU-side without blocking the compositor main loop. */
			struct dma_buf_import_sync_file sync = {
				.flags = DMA_BUF_SYNC_WRITE,
				.fd = fence,
			};
			if (ioctl(buffer->attrs.fd[0],
					DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &sync) < 0 &&
					errno != ENOTTY && errno != EINVAL &&
					errno != ENOSYS && errno != EOPNOTSUPP) {
				ok = false;
			}
		}
		close(fence); /* event receiver owns the fd on every branch */
	}
	if (ok && buffer && buffer->submitted) {
		buffer->submitted = false;
		wlr_buffer_unlock(&buffer->base);
	}
	return ok;
}

#endif /* HAVE_ANLAND */
