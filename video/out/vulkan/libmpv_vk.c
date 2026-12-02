/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <libplacebo/vulkan.h>

#include "mpv/render_vk.h"
#include "video/out/gpu/context.h"
#include "video/out/gpu/libmpv_gpu.h"
#include "video/out/placebo/ra_pl.h"
#include "video/out/placebo/utils.h"

struct priv {
    pl_log pllog;
    pl_vulkan vk;
    // A blank ra_ctx over the imported device. It has no swapchain: the client
    // owns presentation. The ra is what the renderers and the hwdec interops
    // work against; for a libplacebo ra they get the pl_gpu back from it.
    struct ra_ctx *ra_ctx;

    pl_tex target;
    VkImage wrapped;        // which VkImage `target` wraps
    struct ra_tex target_ra;
    // Whether the client currently holds `target`, rather than libplacebo.
    // wrap_fbo() runs twice per frame (get_target_size() and render()), and
    // the image must be released to libplacebo exactly once between holds.
    bool held;
    // The FBO of the render call in progress, for done_frame().
    mpv_vulkan_fbo *fbo;
    struct pl_color_space target_csp;
};

static int init(struct libmpv_gpu_context *ctx, mpv_render_param *params)
{
    ctx->priv = talloc_zero(NULL, struct priv);
    struct priv *p = ctx->priv;

    mpv_vulkan_init_params *init_params =
        get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_INIT_PARAMS, NULL);
    if (!init_params)
        return MPV_ERROR_INVALID_PARAMETER;
    if (!init_params->instance || !init_params->phys_device ||
        !init_params->device || !init_params->get_proc_addr)
        return MPV_ERROR_INVALID_PARAMETER;
    // Both or neither: a lock without an unlock would deadlock on first use.
    if (!init_params->lock_queue != !init_params->unlock_queue)
        return MPV_ERROR_INVALID_PARAMETER;

    p->pllog = mppl_log_create(p, ctx->log);
    if (!p->pllog)
        return MPV_ERROR_UNSUPPORTED;

    p->vk = pl_vulkan_import(p->pllog, pl_vulkan_import_params(
        .instance = init_params->instance,
        .get_proc_addr = init_params->get_proc_addr,
        .phys_device = init_params->phys_device,
        .device = init_params->device,
        .extensions = init_params->extensions,
        .num_extensions = init_params->num_extensions,
        .features = init_params->features,
        .queue_graphics = { init_params->queue_graphics.index,
                            init_params->queue_graphics.count },
        .queue_compute  = { init_params->queue_compute.index,
                            init_params->queue_compute.count },
        .queue_transfer = { init_params->queue_transfer.index,
                            init_params->queue_transfer.count },
        .lock_queue = init_params->lock_queue,
        .unlock_queue = init_params->unlock_queue,
        .queue_ctx = init_params->queue_ctx,
    ));
    if (!p->vk) {
        MP_FATAL(ctx, "Failed importing the client's Vulkan device!\n");
        return MPV_ERROR_UNSUPPORTED;
    }

    p->ra_ctx = talloc_zero(p, struct ra_ctx);
    p->ra_ctx->log = ctx->log;
    p->ra_ctx->global = ctx->global;
    p->ra_ctx->opts = (struct ra_ctx_opts) {
        .allow_sw = true,
    };
    p->ra_ctx->ra = ra_create_pl(p->vk->gpu, ctx->log);
    if (!p->ra_ctx->ra)
        return MPV_ERROR_UNSUPPORTED;

    ctx->ra_ctx = p->ra_ctx;
    return 0;
}

static int wrap_fbo(struct libmpv_gpu_context *ctx, mpv_render_param *params,
                    struct ra_tex **out)
{
    struct priv *p = ctx->priv;
    pl_gpu gpu = p->vk->gpu;

    mpv_vulkan_fbo *fbo =
        get_mpv_render_param(params, MPV_RENDER_PARAM_VULKAN_FBO, NULL);
    if (!fbo)
        return MPV_ERROR_INVALID_PARAMETER;
    if (!fbo->image || fbo->w <= 0 || fbo->h <= 0)
        return MPV_ERROR_INVALID_PARAMETER;
    // Rendering is asynchronous, and the semaphore is the only way the client
    // learns when the image may be used again.
    if (!fbo->signal_semaphore) {
        MP_ERR(ctx, "MPV_RENDER_PARAM_VULKAN_FBO requires signal_semaphore.\n");
        return MPV_ERROR_INVALID_PARAMETER;
    }

    // Wrapping is cheap, so rewrap whenever the image or its size changes.
    if (p->target && (p->wrapped != fbo->image ||
                      p->target->params.w != fbo->w ||
                      p->target->params.h != fbo->h))
    {
        pl_tex_destroy(gpu, &p->target);
    }

    if (!p->target) {
        p->target = pl_vulkan_wrap(gpu, pl_vulkan_wrap_params(
            .image = fbo->image,
            .width = fbo->w,
            .height = fbo->h,
            .format = fbo->format,
            .usage = fbo->usage,
        ));
        if (!p->target) {
            MP_ERR(ctx, "Failed wrapping the client's VkImage! Check that its "
                        "format and usage flags are supported.\n");
            return MPV_ERROR_UNSUPPORTED;
        }
        if (!mppl_wrap_tex(p->ra_ctx->ra, p->target, &p->target_ra)) {
            pl_tex_destroy(gpu, &p->target);
            return MPV_ERROR_UNSUPPORTED;
        }
        p->wrapped = fbo->image;
        // A wrapped image starts out held by the client.
        p->held = true;
    }

    // Hand the image to libplacebo in the layout the client left it in, so
    // whatever the client drew underneath is kept.
    if (p->held) {
        pl_vulkan_release_ex(gpu, pl_vulkan_release_params(
            .tex = p->target,
            .layout = fbo->layout,
            .qf = VK_QUEUE_FAMILY_IGNORED,
            .semaphore = { fbo->wait_semaphore, fbo->wait_value },
        ));
        p->held = false;
    }

    p->fbo = fbo;
    p->target_csp = (struct pl_color_space) {0};
    if (fbo->primaries || fbo->transfer) {
        p->target_csp = (struct pl_color_space) {
            .primaries = fbo->primaries,
            .transfer = fbo->transfer,
            .hdr = {
                .min_luma = fbo->min_luma,
                .max_luma = fbo->max_luma,
            },
        };
    }

    *out = &p->target_ra;
    return 0;
}

static void target_csp(struct libmpv_gpu_context *ctx, struct pl_color_space *out)
{
    struct priv *p = ctx->priv;

    *out = p->target_csp;
}

static void done_frame(struct libmpv_gpu_context *ctx, bool ds)
{
    struct priv *p = ctx->priv;
    pl_gpu gpu = p->vk->gpu;
    mpv_vulkan_fbo *fbo = p->fbo;
    p->fbo = NULL;

    // Give the image back in the layout the client asked for, signalling its
    // semaphore once rendering is done. The layout is only settled here,
    // after all rendering commands are recorded.
    if (p->target && fbo && !p->held) {
        VkImageLayout layout = fbo->out_layout;
        p->held = pl_vulkan_hold_ex(gpu, pl_vulkan_hold_params(
            .tex = p->target,
            .layout = layout,
            .out_layout = layout == VK_IMAGE_LAYOUT_UNDEFINED ? &layout : NULL,
            .qf = VK_QUEUE_FAMILY_IGNORED,
            .semaphore = { fbo->signal_semaphore, fbo->signal_value },
        ));
        fbo->out_layout = layout;
    }

    // Submit without waiting: the client synchronizes on the semaphore.
    pl_gpu_flush(gpu);
}

static void destroy(struct libmpv_gpu_context *ctx)
{
    struct priv *p = ctx->priv;
    if (!p)
        return;

    if (p->vk && p->target)
        pl_tex_destroy(p->vk->gpu, &p->target);
    if (p->ra_ctx && p->ra_ctx->ra) {
        p->ra_ctx->ra->fns->destroy(p->ra_ctx->ra);
        p->ra_ctx->ra = NULL;
    }
    pl_vulkan_destroy(&p->vk);
    pl_log_destroy(&p->pllog);
}

const struct libmpv_gpu_context_fns libmpv_gpu_context_vk = {
    .api_name = MPV_RENDER_API_TYPE_VULKAN,
    .init = init,
    .wrap_fbo = wrap_fbo,
    .target_csp = target_csp,
    .done_frame = done_frame,
    .destroy = destroy,
};
