/*
 * wlr_output implementation for the Anland backend.
 *
 * Every frame labwc renders goes into the consumer-selected dmabuf (the
 * external swapchain) and is then handed to the consumer with a render fence.
 * A frame slot stays reserved until the consumer releases it.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "internal.h"

#ifdef HAVE_ANLAND

#ifdef WLR_ANLAND_PRE_018
/* wlroots 0.17 does not expose wlr_swapchain_has_buffer().  Anland only ever
 * puts its imported consumer buffers into the external swapchain, so checking
 * the slots is equivalent for this backend. */
static bool anland_swapchain_has_buffer(struct wlr_swapchain *swapchain,
		struct wlr_buffer *buffer) {
	if (!swapchain || !buffer) {
		return false;
	}
	for (size_t i = 0; i < swapchain->external_buffer_count; i++) {
		if (swapchain->slots[i].buffer == buffer) {
			return true;
		}
	}
	return false;
}
#else
#define anland_swapchain_has_buffer wlr_swapchain_has_buffer
#endif

static int export_fence(struct anland_buffer *buffer) {
	struct dma_buf_export_sync_file sync = {
		.flags = DMA_BUF_SYNC_WRITE,
		.fd = -1,
	};
	if (ioctl(buffer->attrs.fd[0], DMA_BUF_IOCTL_EXPORT_SYNC_FILE,
			&sync) < 0) {
		if (errno == ENOTTY || errno == EINVAL || errno == ENOSYS ||
				errno == EOPNOTSUPP) {
			return -1;
		}
		return -2;
	}
	return sync.fd;
}

static bool output_test(struct wlr_output *base,
		const struct wlr_output_state *state) {
	struct anland_output *output = wl_container_of(base, output, base);
	/* State flags other than the buffer are handled generically by wlroots
	 * (damage, scale, transform, adaptive sync, ...); this backend only has
	 * to validate the buffer it will present. */
	if ((state->committed & WLR_OUTPUT_STATE_MODE) &&
			(state->mode_type != WLR_OUTPUT_STATE_MODE_CUSTOM ||
			state->custom_mode.width != (int32_t)output->mode.width ||
			state->custom_mode.height != (int32_t)output->mode.height)) {
		return false;
	}
	if (state->committed & WLR_OUTPUT_STATE_BUFFER) {
		if (!state->buffer) {
			return false;
		}
		/* A modeset attaches an empty buffer from the output's internal
		 * swapchain; it is never presented. */
		if (!output->swapchain ||
				!anland_swapchain_has_buffer(output->swapchain,
				state->buffer)) {
			return true;
		}
		if (output->session_lost || output->active_commit) {
			return false;
		}
		anland_de_target_t target;
		if (anland_de_backend_get_writable_target(output->de, &target) !=
				0 || target.generation != output->generation ||
				target.count != output->buffer_count ||
				target.index >= output->buffer_count) {
			return false;
		}
		struct anland_buffer *buffer = output->buffers[target.index];
		if (!buffer || buffer->submitted ||
				state->buffer != &buffer->base) {
			wlr_log(WLR_DEBUG,
				"anland: test buffer mismatch (expected %p got %p)",
				buffer ? (void *)&buffer->base : NULL,
				(void *)state->buffer);
			return false;
		}
	}
	return true;
}

static bool output_commit(struct wlr_output *base,
		const struct wlr_output_state *state) {
	struct anland_output *output = wl_container_of(base, output, base);
	wlr_log(WLR_DEBUG, "anland: output_commit flags=0x%08x buffer=%p sw=%p",
		state->committed, (void *)state->buffer,
		(void *)output->swapchain);
	if (!output_test(base, state)) {
		return false;
	}
	if (!(state->committed & WLR_OUTPUT_STATE_BUFFER)) {
		return true;
	}
	if (output->session_lost) {
		return false;
	}
	if (!output->swapchain ||
			!anland_swapchain_has_buffer(output->swapchain,
			state->buffer)) {
		/* Internal empty buffer attached for a modeset/enable: accept it,
		 * there is nothing to present. */
		wlr_log(WLR_DEBUG, "anland: modeset commit accepted");
		return true;
	}
	anland_de_target_t target;
	if (anland_de_backend_get_writable_target(output->de, &target) != 0 ||
			target.generation != output->generation ||
			target.count != output->buffer_count ||
			target.index >= output->buffer_count ||
			output->active_commit) {
		/* The consumer moved on while labwc was rendering. Ask for another
		 * frame once the new target is writable. */
		wlr_log(WLR_DEBUG,
			"anland: commit rejected (target g%llu idx%u cnt%u active%llu)",
			(unsigned long long)target.generation, target.index,
			target.count, (unsigned long long)output->active_commit);
		labwc_anland_arm_frame(output);
		return false;
	}
	struct anland_buffer *buffer = output->buffers[target.index];
	if (!buffer || buffer->submitted || state->buffer != &buffer->base) {
		wlr_log(WLR_DEBUG,
			"anland: commit rejected (buffer mismatch idx=%u)",
			target.index);
		labwc_anland_arm_frame(output);
		return false;
	}
	int fence = export_fence(buffer);
	if (fence == -2) {
		wlr_log_errno(WLR_ERROR,
			"anland: failed to export render fence");
		labwc_anland_drop_session(output);
		return false;
	}
	anland_layer_state_t layer = {
		.layer_id = output->layer,
		.buffer_id = (uint64_t)target.index + 1,
		.destination = {0, 0, output->mode.width, output->mode.height},
		.opacity = 1.0f,
		.visible = true,
		.acquire_fence_fd = fence,
	};
	uint64_t commit = 0;
	int rc = anland_de_backend_commit(output->de, &layer, 1, &commit);
	if (fence >= 0) {
		close(fence); /* the transport duplicates it */
	}
	if (rc != 0) {
		labwc_anland_arm_frame(output);
		return false;
	}
	output->active_commit = commit;
	output->active_seq = base->commit_seq + 1;
	buffer->submitted = true;
	wlr_buffer_lock(&buffer->base);
	wlr_log(WLR_DEBUG, "anland: presented commit %" PRIu64
		" buffer %u", commit, target.index);
	if (anland_de_backend_present(output->de) != 0) {
		/* A transient present failure cannot leave an accepted frame
		 * stranded; retire the session through the public scene. */
		output->active_commit = 0;
		buffer->submitted = false;
		wlr_buffer_unlock(&buffer->base);
		labwc_anland_arm_frame(output);
		return false;
	}
	return true;
}

static void output_destroy(struct wlr_output *base) {
	struct anland_output *output = wl_container_of(base, output, base);
	labwc_anland_cleanup_output(output);
	/* The wlr_output is embedded in the backend and is not freed here:
	 * wlr_output_destroy() has already released the wlroots-owned fields. */
}

const struct wlr_output_impl labwc_private_output_impl = {
	.destroy = output_destroy,
	.test = output_test,
	.commit = output_commit,
};

#endif /* HAVE_ANLAND */
