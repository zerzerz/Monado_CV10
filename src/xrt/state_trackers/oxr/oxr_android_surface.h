// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <jni.h>
#include <stdbool.h>
#include <stdint.h>

// Match xrt_openxr_includes.h without forcing EGL headers into GLAD translation units.
#ifndef EGL_VERSION_1_0
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct oxr_android_surface;

/**
 * The owner serializes access to this swapchain, including destruction. On an already attached
 * thread out_surface is a local JNI reference. On a detached thread it is a borrowed global
 * reference valid until destruction. The producer itself stays alive across frames in both cases.
 */
bool
oxr_android_surface_create(JavaVM *vm,
                           EGLDisplay display,
                           EGLConfig config,
                           EGLContext share_context,
                           uint32_t width,
                           uint32_t height,
                           struct oxr_android_surface **out,
                           jobject *out_surface);

/** Latch the latest producer image once per submitted frame, before selecting a destination. */
bool
oxr_android_surface_update(struct oxr_android_surface *surface, bool *out_new_frame);

/**
 * Draw into a shared GL_TEXTURE_2D RGBA8 image. The initial transparent clear completes synchronously.
 * During xrEndFrame, the session's GLES context can order the draw before its native submission fence.
 */
bool
oxr_android_surface_draw(struct oxr_android_surface *surface, uint32_t color_texture);

#ifndef NDEBUG
/** Whether the latest image used the submission context's GPU-side wait. */
bool
oxr_android_surface_using_gpu_wait(const struct oxr_android_surface *surface);
#endif

void
oxr_android_surface_destroy(struct oxr_android_surface *surface);

#ifdef __cplusplus
}
#endif
