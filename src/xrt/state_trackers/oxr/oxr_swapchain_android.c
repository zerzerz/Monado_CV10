// SPDX-License-Identifier: BSL-1.0
// Android Surface producers feed ordinary GLES color images to the existing compositor.

#include "oxr_objects.h"
#include "oxr_api_funcs.h"
#include "oxr_api_verify.h"
#include "oxr_logger.h"
#include "oxr_android_surface.h"
#include "android/android_globals.h"
#include "util/u_trace_marker.h"
#include <GLES3/gl3.h>

#include "os/os_time.h"
#include "util/u_time.h"

#ifndef NDEBUG
#include <android/log.h>
#endif

#ifdef CV10_THRU3D_FAST_VIDEO
#include <stdio.h>
#include <string.h>

static bool
is_thru3d(void)
{
	// The GLES client runs in the app process. Include the terminating NUL to match exactly.
	static const char package[] = "com.wapok.thru3d";
	char name[sizeof(package)];
	FILE *file = fopen("/proc/self/cmdline", "r");
	if (!file) {
		return false;
	}
	size_t count = fread(name, 1, sizeof(name), file);
	fclose(file);
	return count == sizeof(name) && memcmp(name, package, sizeof(name)) == 0;
}
#endif

// A Surface image is latched once per frame, even if both eyes use it. Keep the last
// released image on screen when the producer is slower than the display.
static XrResult
publish_image(struct oxr_logger *log, struct oxr_swapchain *sc)
{
	// A timeout leaves the image at the front of the acquired FIFO. Retry that wait before
	// acquiring again, and always draw to the index actually returned by the wait.
	if (sc->acquired.num == 0) {
		uint32_t index;
		XrResult ret = sc->acquire_image(log, sc, NULL, &index);
		if (XR_FAILED(ret)) {
			return ret;
		}
	}

	const XrSwapchainImageWaitInfo wait = {
	    .type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO,
	    .timeout = XR_INFINITE_DURATION,
	};
	XrResult ret = sc->wait_image(log, sc, &wait);
	if (XR_FAILED(ret)) {
		return ret;
	}
	if (ret == XR_TIMEOUT_EXPIRED) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Android Surface image wait timed out");
	}
	if (!sc->inflight.yes || (uint32_t)sc->inflight.index >= sc->swapchain->image_count) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Invalid Android Surface image after wait");
	}

	struct xrt_swapchain_gl *gl = (struct xrt_swapchain_gl *)sc->swapchain;
	bool drawn = oxr_android_surface_draw(sc->android_surface, gl->images[sc->inflight.index]);
	// Balance every successful wait, including when the renderer failed.
	ret = sc->release_image(log, sc, NULL);
	if (XR_FAILED(ret)) {
		return ret;
	}
	if (!drawn) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Could not render the Android Surface image");
	}
	return XR_SUCCESS;
}

#ifndef NDEBUG
static void
record_surface_timing(struct oxr_swapchain *sc, int64_t start, int64_t updated, bool changed)
{
	if (!sc->surface_sample_start) {
		sc->surface_sample_start = start;
	}
	const int64_t end = os_monotonic_get_ns();
	sc->surface_checks++;
	sc->surface_published += changed;
	sc->surface_update_ns += updated - start;
	sc->surface_draw_ns += end - updated;
	const double elapsed = (end - sc->surface_sample_start) / 1e9;
	if (elapsed < 1.0) {
		return;
	}

	// Both times are amortized over XR frames, including those that reused a producer image.
	const double latch_ms = sc->surface_update_ns / (1e6 * sc->surface_checks);
	const double draw_ms = sc->surface_draw_ns / (1e6 * sc->surface_checks);
	const char *sync = oxr_android_surface_using_gpu_wait(sc->android_surface) ? "gpu" : "cpu";
	__android_log_print(ANDROID_LOG_DEBUG, "MonadoSurface",
	                    "%ux%u checked=%.2f published=%.2f latch=%.3fms draw=%.3fms sync=%s", sc->width, sc->height,
	                    sc->surface_checks / elapsed, sc->surface_published / elapsed, latch_ms, draw_ms, sync);
	sc->surface_checks = sc->surface_published = 0;
	sc->surface_update_ns = sc->surface_draw_ns = 0;
	sc->surface_sample_start = end;
}
#endif

XrResult
oxr_swapchain_refresh_android_surface(struct oxr_logger *log, struct oxr_swapchain *sc)
{
	// A failed native wait/release can leave ownership unresolved after popping the FIFO.
	// Never submit or overwrite that image. The application must recreate this swapchain.
	if (sc->acquired.num != 0 && u_index_fifo_is_empty(&sc->acquired.fifo)) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Android Surface lost image ownership");
	}
	if (sc->last_surface_frame == sc->sess->frame_id.begun) {
		return XR_SUCCESS;
	}
#ifndef NDEBUG
	const int64_t start = os_monotonic_get_ns();
#endif
	bool changed = false;
	if (!oxr_android_surface_update(sc->android_surface, &changed)) {
		return oxr_error(log, XR_ERROR_RUNTIME_FAILURE, "Could not latch the Android Surface image");
	}
#ifndef NDEBUG
	const int64_t updated = os_monotonic_get_ns();
#endif
	if (changed) {
		XrResult ret = publish_image(log, sc);
		if (XR_FAILED(ret)) {
			return ret;
		}
#ifdef CV10_THRU3D_FAST_VIDEO
		// Keep pacing between consecutive video frames, then expire it on pause or exit.
		if (sc->fast_video) {
			sc->sess->video_pacing_until_ns = os_monotonic_get_ns() + 250 * U_TIME_1MS_IN_NS;
		}
#endif
	}
	sc->last_surface_frame = sc->sess->frame_id.begun;
#ifndef NDEBUG
	record_surface_timing(sc, start, updated, changed);
#endif
	return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL
oxr_xrCreateSwapchainAndroidSurfaceKHR(XrSession session,
                                       const XrSwapchainCreateInfo *info,
                                       XrSwapchain *swapchain,
                                       jobject *surface)
{
	OXR_TRACE_MARKER();
	struct oxr_session *sess;
	struct oxr_logger log;
	OXR_VERIFY_SESSION_AND_INIT_LOG(&log, session, sess, "xrCreateSwapchainAndroidSurfaceKHR");
	OXR_VERIFY_SESSION_NOT_LOST(&log, sess);
	OXR_VERIFY_EXTENSION(&log, sess->sys->inst, KHR_android_surface_swapchain);
	OXR_VERIFY_ARG_TYPE_AND_NOT_NULL(&log, info, XR_TYPE_SWAPCHAIN_CREATE_INFO);
	OXR_VERIFY_ARG_NOT_NULL(&log, swapchain);
	OXR_VERIFY_ARG_NOT_NULL(&log, surface);
	*swapchain = XR_NULL_HANDLE;
	*surface = NULL;
	if (sess->gfx_ext != OXR_SESSION_GRAPHICS_EXT_ANDROID_GLES || sess->compositor == NULL) {
		return XR_ERROR_FUNCTION_UNSUPPORTED;
	}
	if (info->format || info->sampleCount || info->faceCount || info->arraySize || info->mipCount) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE,
		                 "Android Surface producers define the image layout");
	}
	const XrSwapchainCreateFlags known =
	    XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT | XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
	if (info->createFlags & ~known) {
		return oxr_error(&log, XR_ERROR_VALIDATION_FAILURE, "Unknown Android Surface create flag");
	}
	if (info->createFlags != 0 || (info->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		return XR_ERROR_FEATURE_UNSUPPORTED;
	}

	// The producer can resize or switch formats mid-stream. Its texture transform maps
	// the latest buffer into the stable sub-image coordinate system requested by the app.
	XrSwapchainCreateInfo backing = *info;
	backing.format = GL_RGBA8;
	backing.sampleCount = backing.faceCount = backing.arraySize = backing.mipCount = 1;
	backing.usageFlags |= XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	XrSwapchain handle = XR_NULL_HANDLE;
	XrResult ret = oxr_xrCreateSwapchain(session, &backing, &handle);
	if (XR_FAILED(ret)) {
		return ret;
	}

	struct oxr_swapchain *sc = XRT_CAST_OXR_HANDLE_TO_PTR(struct oxr_swapchain *, handle);
#ifdef CV10_THRU3D_FAST_VIDEO
	sc->fast_video = info->width == 4096 && info->height == 4096 && is_thru3d();
#endif
	sc->last_surface_frame = -1;
	JavaVM *vm = (JavaVM *)android_globals_get_vm();
	if (!oxr_android_surface_create(vm, sess->gles.display, sess->gles.config, sess->gles.context, sc->width,
	                                sc->height, &sc->android_surface, surface)) {
		oxr_handle_destroy(&log, &sc->handle);
		return oxr_error(&log, XR_ERROR_RUNTIME_FAILURE, "Could not create the Android Surface producer");
	}

	// A layer can be submitted before MediaCodec has queued the first video buffer.
	ret = publish_image(&log, sc);
	if (XR_FAILED(ret)) {
		JNIEnv *env = NULL;
		if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK && !(*env)->ExceptionCheck(env) &&
		    (*env)->GetObjectRefType(env, *surface) == JNILocalRefType) {
			(*env)->DeleteLocalRef(env, *surface);
		}
		*surface = NULL;
		oxr_handle_destroy(&log, &sc->handle);
		return ret;
	}
	*swapchain = handle;
	return oxr_session_success_result(sess);
}
