// SPDX-License-Identifier: BSL-1.0
#include "oxr_android_surface.h"

#define EGL_EGLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/log.h>
#include <cstring>
#include <new>

struct oxr_android_surface
{
	JavaVM *vm;
	EGLDisplay display;
	EGLContext share_context;
	EGLContext context = EGL_NO_CONTEXT;
	bool gpu_wait_supported = false;
	bool async_draw = false;
	GLsizei width;
	GLsizei height;
	GLuint external = 0;
	GLuint framebuffer = 0;
	GLuint program = 0;
	GLint transform_location = -1;

	jobject texture = nullptr;
	jobject producer = nullptr;
	jfloatArray matrix = nullptr;
	jmethodID update = nullptr;
	jmethodID get_timestamp = nullptr;
	jmethodID get_transform = nullptr;
	jmethodID release_texture = nullptr;
	jmethodID release_producer = nullptr;
	jlong timestamp = 0;
	GLfloat transform[16]{};
	bool has_image = false;
	bool pending = false;
};

namespace {
#define SURFACE_ERROR(...) __android_log_print(ANDROID_LOG_ERROR, "MonadoSurface", __VA_ARGS__)

struct ThreadEnv
{
	JavaVM *vm;
	JNIEnv *env = nullptr;
	bool attached_here = false;

	explicit ThreadEnv(JavaVM *vm) : vm(vm)
	{
		jint status = vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
		if (status == JNI_EDETACHED) {
			status = vm->AttachCurrentThread(&env, nullptr);
			attached_here = status == JNI_OK;
		}
		if (status != JNI_OK || !env) {
			env = nullptr;
			SURFACE_ERROR("Cannot attach to Java VM");
		}
	}

	~ThreadEnv()
	{
		if (attached_here) {
			vm->DetachCurrentThread();
		}
	}
};

bool
jni_ok(JNIEnv *env, const char *operation)
{
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		SURFACE_ERROR("Java exception in %s", operation);
		return false;
	}
	return true;
}

bool
on_submission_context(const oxr_android_surface &s)
{
	return eglGetCurrentContext() == s.share_context && eglGetCurrentDisplay() == s.display;
}

// The client compositor inserts its native fence into the current GLES command stream at commit.
// EGL's server wait reports failure without consuming the application's GL error state.
bool
wait_for_draw(oxr_android_surface &s, EGLSyncKHR fence)
{
	if (on_submission_context(s)) {
		if (eglWaitSyncKHR(s.display, fence, 0) == EGL_TRUE) {
			s.async_draw = true;
			return true;
		}
		SURFACE_ERROR("GPU wait failed: %#x, falling back to CPU synchronization", eglGetError());
		s.gpu_wait_supported = false;
	}
	// The video context has already flushed. This also works if restoring the caller failed.
	if (eglClientWaitSyncKHR(s.display, fence, 0, EGL_FOREVER_KHR) != EGL_CONDITION_SATISFIED_KHR) {
		SURFACE_ERROR("Video fence wait failed: %#x", eglGetError());
		return false;
	}
	return true;
}

// The runtime already requires surfaceless EGL for its shared GLES compositor context.
// Never assume xrEndFrame runs on the same thread or with the same context as creation.
template <typename Operation>
bool
with_context(oxr_android_surface &s, Operation operation)
{
	const EGLDisplay display = eglGetCurrentDisplay();
	const EGLContext context = eglGetCurrentContext();
	const EGLSurface draw = eglGetCurrentSurface(EGL_DRAW);
	const EGLSurface read = eglGetCurrentSurface(EGL_READ);
	if (!eglMakeCurrent(s.display, EGL_NO_SURFACE, EGL_NO_SURFACE, s.context)) {
		SURFACE_ERROR("Cannot bind video context: %#x", eglGetError());
		return false;
	}
	bool success = operation();
	const GLenum error = glGetError();
	if (error != GL_NO_ERROR) {
		SURFACE_ERROR("Video GL operation failed: %#x", error);
		success = false;
	}
	if (!eglMakeCurrent(display == EGL_NO_DISPLAY ? s.display : display, draw, read, context)) {
		SURFACE_ERROR("Cannot restore caller's EGL context: %#x", eglGetError());
		eglMakeCurrent(s.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		return false;
	}
	return success;
}

bool
attach_shader(GLuint program, GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	if (!shader) {
		return false;
	}
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);
	GLint compiled = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
	if (compiled) {
		glAttachShader(program, shader);
	} else {
		char message[512]{};
		glGetShaderInfoLog(shader, sizeof(message), nullptr, message);
		SURFACE_ERROR("Video shader compile: %s", message);
	}
	glDeleteShader(shader);
	return compiled == GL_TRUE;
}

bool
init_gl(oxr_android_surface &s)
{
	// SurfaceTexture maps bottom-left GL coordinates into the producer's crop and orientation.
	// Store row zero at the top for Android Surface layers. Monado applies the layer's FB flip.
	const char *vertex = R"glsl(#version 300 es
uniform mat4 transform;
out highp vec2 uv;
void main() {
    const vec2 corners[3] = vec2[3](vec2(0.0), vec2(2.0, 0.0), vec2(0.0, 2.0));
    vec2 p = corners[gl_VertexID];
    gl_Position = vec4(2.0 * p - 1.0, 0.0, 1.0);
    uv = (transform * vec4(p.x, 1.0 - p.y, 0.0, 1.0)).xy;
})glsl";
	const char *fragment = R"glsl(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform highp samplerExternalOES video;
in highp vec2 uv;
out vec4 color;
void main() {
    color = texture(video, uv);
})glsl";
	s.program = glCreateProgram();
	if (!s.program || !attach_shader(s.program, GL_VERTEX_SHADER, vertex) ||
	    !attach_shader(s.program, GL_FRAGMENT_SHADER, fragment)) {
		return false;
	}
	glLinkProgram(s.program);
	GLint linked = GL_FALSE;
	glGetProgramiv(s.program, GL_LINK_STATUS, &linked);
	if (!linked) {
		char message[512]{};
		glGetProgramInfoLog(s.program, sizeof(message), nullptr, message);
		SURFACE_ERROR("Video shader link: %s", message);
		return false;
	}
	s.transform_location = glGetUniformLocation(s.program, "transform");
	glGenFramebuffers(1, &s.framebuffer);
	glGenTextures(1, &s.external);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, s.external);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return s.transform_location >= 0 && s.framebuffer && s.external;
}

bool
read_transform(oxr_android_surface &s, JNIEnv *env, GLfloat *out)
{
	env->CallVoidMethod(s.texture, s.get_transform, s.matrix);
	if (!jni_ok(env, "SurfaceTexture.getTransformMatrix")) {
		return false;
	}
	env->GetFloatArrayRegion(s.matrix, 0, 16, out);
	return jni_ok(env, "GetFloatArrayRegion");
}

bool
init_producer(oxr_android_surface &s, JNIEnv *env)
{
	jclass texture = env->FindClass("android/graphics/SurfaceTexture");
	if (!jni_ok(env, "SurfaceTexture") || !texture) {
		return false;
	}
	jclass surface = env->FindClass("android/view/Surface");
	if (!jni_ok(env, "Surface") || !surface) {
		return false;
	}
	auto method = [env](jclass cls, const char *name, const char *signature) {
		jmethodID id = env->GetMethodID(cls, name, signature);
		return jni_ok(env, name) ? id : nullptr;
	};
	const jmethodID new_texture = method(texture, "<init>", "(I)V");
	const jmethodID set_size = method(texture, "setDefaultBufferSize", "(II)V");
	const jmethodID new_surface = method(surface, "<init>", "(Landroid/graphics/SurfaceTexture;)V");
	s.update = method(texture, "updateTexImage", "()V");
	s.get_timestamp = method(texture, "getTimestamp", "()J");
	s.get_transform = method(texture, "getTransformMatrix", "([F)V");
	s.release_texture = method(texture, "release", "()V");
	s.release_producer = method(surface, "release", "()V");
	if (!new_texture || !set_size || !new_surface || !s.update || !s.get_timestamp || !s.get_transform ||
	    !s.release_texture || !s.release_producer) {
		return false;
	}

	auto retain = [env](jobject local) -> jobject {
		if (!jni_ok(env, "create video object") || !local) {
			return nullptr;
		}
		jobject global = env->NewGlobalRef(local);
		return jni_ok(env, "NewGlobalRef") ? global : nullptr;
	};
	s.matrix = static_cast<jfloatArray>(retain(env->NewFloatArray(16)));
	s.texture = retain(env->NewObject(texture, new_texture, static_cast<jint>(s.external)));
	if (!s.matrix || !s.texture) {
		return false;
	}
	env->CallVoidMethod(s.texture, set_size, s.width, s.height);
	if (!jni_ok(env, "SurfaceTexture.setDefaultBufferSize") || !read_transform(s, env, s.transform)) {
		return false;
	}
	s.timestamp = env->CallLongMethod(s.texture, s.get_timestamp);
	if (!jni_ok(env, "SurfaceTexture.getTimestamp")) {
		return false;
	}
	s.producer = retain(env->NewObject(surface, new_surface, s.texture));
	return s.producer != nullptr;
}

bool
latch(oxr_android_surface &s, JNIEnv *env)
{
	env->CallVoidMethod(s.texture, s.update);
	if (!jni_ok(env, "SurfaceTexture.updateTexImage")) {
		return false;
	}
	const jlong timestamp = env->CallLongMethod(s.texture, s.get_timestamp);
	if (!jni_ok(env, "SurfaceTexture.getTimestamp")) {
		return false;
	}
	// Seeks can move timestamps backwards and a changed crop can reuse a timestamp.
	GLfloat transform[16];
	if (!read_transform(s, env, transform)) {
		return false;
	}
	if (timestamp != s.timestamp || std::memcmp(transform, s.transform, sizeof(transform)) != 0) {
		std::memcpy(s.transform, transform, sizeof(transform));
		s.timestamp = timestamp;
		s.has_image = true;
		s.pending = true;
	}
	return true;
}
} // namespace

bool
oxr_android_surface_create(JavaVM *vm,
                           EGLDisplay display,
                           EGLConfig config,
                           EGLContext share_context,
                           uint32_t width,
                           uint32_t height,
                           struct oxr_android_surface **out,
                           jobject *out_surface)
{
	if (!out || !out_surface) {
		return false;
	}
	*out = nullptr;
	*out_surface = nullptr;
	if (!vm || display == EGL_NO_DISPLAY || share_context == EGL_NO_CONTEXT || !width || !height ||
	    width > INT32_MAX || height > INT32_MAX || eglQueryAPI() != EGL_OPENGL_ES_API) {
		return false;
	}
	ThreadEnv thread(vm);
	JNIEnv *env = thread.env;
	if (!env || env->ExceptionCheck()) {
		return false;
	}
	auto *s = new (std::nothrow) oxr_android_surface{};
	if (!s) {
		return false;
	}
	s->vm = vm;
	s->display = display;
	s->share_context = share_context;
	const char *extensions = eglQueryString(display, EGL_EXTENSIONS);
	s->gpu_wait_supported =
	    extensions && std::strstr(extensions, "EGL_KHR_fence_sync") && std::strstr(extensions, "EGL_KHR_wait_sync");
	s->width = static_cast<GLsizei>(width);
	s->height = static_cast<GLsizei>(height);
	const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	s->context = eglCreateContext(display, config, share_context, attributes);
	if (s->context == EGL_NO_CONTEXT) {
		SURFACE_ERROR("Cannot create shared video context: %#x", eglGetError());
		delete s;
		return false;
	}
	if (env->PushLocalFrame(8) < 0) {
		jni_ok(env, "PushLocalFrame");
		oxr_android_surface_destroy(s);
		return false;
	}
	const bool ready = with_context(*s, [&] { return init_gl(*s) && init_producer(*s, env); });
	env->PopLocalFrame(nullptr);
	if (!ready) {
		oxr_android_surface_destroy(s);
		return false;
	}
	jobject result = thread.attached_here ? s->producer : env->NewLocalRef(s->producer);
	if (!jni_ok(env, "NewLocalRef") || !result) {
		oxr_android_surface_destroy(s);
		return false;
	}
	*out_surface = result;
	*out = s;
	return true;
}

bool
oxr_android_surface_update(struct oxr_android_surface *s, bool *out_new_frame)
{
	if (!s || !out_new_frame) {
		return false;
	}
	*out_new_frame = false;
	ThreadEnv thread(s->vm);
	if (!thread.env || thread.env->ExceptionCheck()) {
		return false;
	}
	// A resubmission may use the previous image from a different thread/context, even when
	// no producer frame changed. The old context's queued wait does not cover that submission.
	const bool drain = s->async_draw && !on_submission_context(*s);
	if (!with_context(*s, [&] {
		    if (drain) {
			    glFinish();
			    s->async_draw = false;
		    }
		    return latch(*s, thread.env);
	    })) {
		return false;
	}
	*out_new_frame = s->pending;
	return true;
}

bool
oxr_android_surface_draw(struct oxr_android_surface *s, uint32_t color_texture)
{
	if (!s || !color_texture) {
		return false;
	}
	// Creation clears the image outside xrEndFrame, with no following submission fence.
	const bool defer = s->has_image && s->gpu_wait_supported && on_submission_context(*s);
	EGLSyncKHR fence = EGL_NO_SYNC_KHR;
	bool drawn = with_context(*s, [&] {
		glBindFramebuffer(GL_FRAMEBUFFER, s->framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_texture, 0);
		const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		if (status != GL_FRAMEBUFFER_COMPLETE || glGetError() != GL_NO_ERROR) {
			SURFACE_ERROR("Invalid video framebuffer: %#x", status);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
			return false;
		}
		if (!s->has_image) {
			glClearColor(0, 0, 0, 0);
			glClear(GL_COLOR_BUFFER_BIT);
		} else {
			// The triangle replaces the entire target. Its old tile contents are unnecessary.
			const GLenum attachment = GL_COLOR_ATTACHMENT0;
			glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &attachment);
			glViewport(0, 0, s->width, s->height);
			glUseProgram(s->program);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_EXTERNAL_OES, s->external);
			glUniformMatrix4fv(s->transform_location, 1, GL_FALSE, s->transform);
			glDrawArrays(GL_TRIANGLES, 0, 3);
		}
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
		s->async_draw = false;
		if (defer) {
			fence = eglCreateSyncKHR(s->display, EGL_SYNC_FENCE_KHR, nullptr);
			if (fence != EGL_NO_SYNC_KHR) {
				glFlush();
				return true;
			}
			SURFACE_ERROR("Video fence creation failed: %#x, falling back to glFinish", eglGetError());
			s->gpu_wait_supported = false;
		}
		glFinish();
		return true;
	});
	if (fence != EGL_NO_SYNC_KHR) {
		const bool synchronized = wait_for_draw(*s, fence);
		if (!eglDestroySyncKHR(s->display, fence)) {
			SURFACE_ERROR("Cannot destroy video fence: %#x", eglGetError());
			s->gpu_wait_supported = false;
		}
		drawn = drawn && synchronized;
	}
	if (drawn) {
		s->pending = false;
	}
	return drawn;
}

#ifndef NDEBUG
bool
oxr_android_surface_using_gpu_wait(const struct oxr_android_surface *s)
{
	return s->async_draw;
}
#endif

void
oxr_android_surface_destroy(struct oxr_android_surface *s)
{
	if (!s) {
		return;
	}
	// Complete sampling of the last producer buffer before SurfaceTexture abandons its queue.
	with_context(*s, [&] {
		if (s->async_draw) {
			glFinish();
		}
		glDeleteFramebuffers(1, &s->framebuffer);
		glDeleteTextures(1, &s->external);
		glDeleteProgram(s->program);
		return true;
	});
	ThreadEnv thread(s->vm);
	JNIEnv *env = thread.env;
	if (env) {
		// Destruction can run during exception unwinding. Preserve any caller exception while
		// still releasing the producer and clearing exceptions from the release methods.
		jthrowable pending = env->ExceptionOccurred();
		if (pending) {
			env->ExceptionClear();
		}
		if (s->producer) {
			env->CallVoidMethod(s->producer, s->release_producer);
			jni_ok(env, "Surface.release");
			env->DeleteGlobalRef(s->producer);
		}
		if (s->texture) {
			env->CallVoidMethod(s->texture, s->release_texture);
			jni_ok(env, "SurfaceTexture.release");
			env->DeleteGlobalRef(s->texture);
		}
		if (s->matrix) {
			env->DeleteGlobalRef(s->matrix);
		}
		if (pending) {
			env->Throw(pending);
			env->DeleteLocalRef(pending);
		}
	}
	if (!eglDestroyContext(s->display, s->context)) {
		SURFACE_ERROR("Cannot destroy video context: %#x", eglGetError());
	}
	delete s;
}
