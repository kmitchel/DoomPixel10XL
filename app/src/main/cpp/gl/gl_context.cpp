#include "gl_context.h"
#include "gl_shaders.h"

#include <android/log.h>
#include <android/native_window.h>

#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT 0x00000040
#endif

#define LOG_TAG "DoomGLContext"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

// Defined in gl_shaders.cpp
extern void GLShaders_SetActive(GLShaders* shaders);

namespace {

EGLDisplay s_display = EGL_NO_DISPLAY;
EGLConfig s_config = nullptr;
EGLContext s_context = EGL_NO_CONTEXT;
EGLSurface s_pbuffer = EGL_NO_SURFACE;
EGLSurface s_windowSurface = EGL_NO_SURFACE;

bool s_contextReady = false;
uint32_t s_contextGeneration = 0;
uint32_t s_attachedWindowGen = 0;
int s_surfW = 0;
int s_surfH = 0;

GLShaders s_shaders;

GLuint s_quadVAO = 0;
GLuint s_quadVBO = 0;

GLuint s_swTex = 0;
int s_swTexW = 0;
int s_swTexH = 0;

bool ChooseES3Config(EGLDisplay dpy, EGLConfig* outConfig)
{
    const EGLint attribsDepth24[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RED_SIZE,        8,
        EGL_GREEN_SIZE,      8,
        EGL_BLUE_SIZE,       8,
        EGL_ALPHA_SIZE,      8,
        EGL_DEPTH_SIZE,      24,
        EGL_STENCIL_SIZE,    8,
        EGL_NONE
    };

    EGLint numConfigs = 0;
    if (eglChooseConfig(dpy, attribsDepth24, outConfig, 1, &numConfigs) == EGL_TRUE && numConfigs > 0) {
        return true;
    }

    LOGW("DEPTH24/STENCIL8 EGLConfig unavailable, falling back to DEPTH16/STENCIL8");
    const EGLint attribsDepth16[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RED_SIZE,        8,
        EGL_GREEN_SIZE,      8,
        EGL_BLUE_SIZE,       8,
        EGL_ALPHA_SIZE,      8,
        EGL_DEPTH_SIZE,      16,
        EGL_STENCIL_SIZE,    8,
        EGL_NONE
    };

    numConfigs = 0;
    if (eglChooseConfig(dpy, attribsDepth16, outConfig, 1, &numConfigs) == EGL_TRUE && numConfigs > 0) {
        return true;
    }

    LOGE("eglChooseConfig failed to find a compatible ES 3.0 config (err=0x%x)", eglGetError());
    return false;
}

void CreateFullscreenQuad()
{
    // Standard OpenGL bottom-left UV origin: (0,0) = (-1,-1), (1,1) = (+1,+1).
    // Shaders sampling top-down CPU buffers (swPresent, overlay2d) flip vUV.y explicitly.
    static const float kQuadVerts[] = {
        // pos.x, pos.y,  uv.x, uv.y
        -1.0f, -1.0f,     0.0f, 0.0f,
         1.0f, -1.0f,     1.0f, 0.0f,
        -1.0f,  1.0f,     0.0f, 1.0f,
         1.0f,  1.0f,     1.0f, 1.0f,
    };

    glGenVertexArrays(1, &s_quadVAO);
    glGenBuffers(1, &s_quadVBO);

    glBindVertexArray(s_quadVAO);
    glBindBuffer(GL_ARRAY_BUFFER, s_quadVBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadVerts), kQuadVerts, GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<void*>(2 * sizeof(float)));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void CreateSoftwareTexture(int width, int height)
{
    if (s_swTex == 0) {
        glGenTextures(1, &s_swTex);
    }
    glBindTexture(GL_TEXTURE_2D, s_swTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);

    s_swTexW = width;
    s_swTexH = height;
}

void DeleteGLResources()
{
    if (s_swTex != 0) {
        glDeleteTextures(1, &s_swTex);
        s_swTex = 0;
    }
    s_swTexW = 0;
    s_swTexH = 0;

    if (s_quadVBO != 0) {
        glDeleteBuffers(1, &s_quadVBO);
        s_quadVBO = 0;
    }
    if (s_quadVAO != 0) {
        glDeleteVertexArrays(1, &s_quadVAO);
        s_quadVAO = 0;
    }

    GLShaders_Shutdown(&s_shaders);
}

void UpdateWindowSurfaceDims()
{
    if (s_display == EGL_NO_DISPLAY || s_windowSurface == EGL_NO_SURFACE) {
        s_surfW = 0;
        s_surfH = 0;
        return;
    }

    EGLint w = 0;
    EGLint h = 0;
    if (eglQuerySurface(s_display, s_windowSurface, EGL_WIDTH, &w) == EGL_TRUE &&
        eglQuerySurface(s_display, s_windowSurface, EGL_HEIGHT, &h) == EGL_TRUE) {
        s_surfW = (w > 0) ? w : 0;
        s_surfH = (h > 0) ? h : 0;
    }
}

} // namespace

// ============================================================================
// Internal helpers exported by gl_context.h
// ============================================================================

void GLContext_DrawFullscreenQuad()
{
    if (s_quadVAO == 0) return;
    glBindVertexArray(s_quadVAO);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
}

EGLSurface GLContext_GetPbuffer()
{
    return s_pbuffer;
}

EGLDisplay GLContext_GetDisplay()
{
    return s_display;
}

EGLContext GLContext_GetContext()
{
    return s_context;
}

void GLContext_GetSurfaceSize(int* outW, int* outH)
{
    if (outW) *outW = s_surfW;
    if (outH) *outH = s_surfH;
}

// ============================================================================
// gl_bridge.h EGL / context lifecycle implementation
// ============================================================================

extern "C" {

bool GL_IsContextReady(void)
{
    return s_contextReady;
}

uint32_t GL_GetContextGeneration(void)
{
    return s_contextGeneration;
}

bool GL_InitContext(void)
{
    if (s_contextReady) {
        return true;
    }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) {
        LOGE("eglGetDisplay failed (err=0x%x)", eglGetError());
        return false;
    }

    EGLint major = 0;
    EGLint minor = 0;
    if (eglInitialize(dpy, &major, &minor) != EGL_TRUE) {
        LOGE("eglInitialize failed (err=0x%x)", eglGetError());
        return false;
    }
    LOGI("EGL %d.%d initialized", major, minor);

    EGLConfig config = nullptr;
    if (!ChooseES3Config(dpy, &config)) {
        eglTerminate(dpy);
        return false;
    }

    const EGLint ctxAttribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE
    };
    EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, ctxAttribs);
    if (ctx == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext (ES 3.0) failed (err=0x%x)", eglGetError());
        eglTerminate(dpy);
        return false;
    }

    const EGLint pbufAttribs[] = {
        EGL_WIDTH,  1,
        EGL_HEIGHT, 1,
        EGL_NONE
    };
    EGLSurface pbuf = eglCreatePbufferSurface(dpy, config, pbufAttribs);
    if (pbuf == EGL_NO_SURFACE) {
        LOGE("eglCreatePbufferSurface (1x1) failed (err=0x%x)", eglGetError());
        eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        return false;
    }

    if (eglMakeCurrent(dpy, pbuf, pbuf, ctx) != EGL_TRUE) {
        LOGE("eglMakeCurrent (pbuffer) failed (err=0x%x)", eglGetError());
        eglDestroySurface(dpy, pbuf);
        eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        return false;
    }

    s_display = dpy;
    s_config = config;
    s_context = ctx;
    s_pbuffer = pbuf;
    s_windowSurface = EGL_NO_SURFACE;
    s_surfW = 0;
    s_surfH = 0;
    s_attachedWindowGen = 0;

    if (!GLShaders_Init(&s_shaders)) {
        LOGE("GLShaders_Init failed during GL_InitContext");
        GL_ShutdownContext();
        return false;
    }
    GLShaders_SetActive(&s_shaders);

    CreateFullscreenQuad();
    CreateSoftwareTexture(640, 400);

    s_contextReady = true;
    ++s_contextGeneration;

    const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const char* glRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    LOGI("GLES3 context ready (gen=%u): %s | %s",
         s_contextGeneration,
         glRenderer ? glRenderer : "unknown",
         glVersion ? glVersion : "unknown");
    return true;
}

void GL_ShutdownContext(void)
{
    if (s_display != EGL_NO_DISPLAY && s_context != EGL_NO_CONTEXT && s_pbuffer != EGL_NO_SURFACE) {
        if (eglGetCurrentContext() != s_context) {
            eglMakeCurrent(s_display, s_pbuffer, s_pbuffer, s_context);
        }
        DeleteGLResources();
    } else {
        GLShaders_Shutdown(&s_shaders);
        s_quadVAO = 0;
        s_quadVBO = 0;
        s_swTex = 0;
        s_swTexW = 0;
        s_swTexH = 0;
    }

    if (s_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(s_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (s_windowSurface != EGL_NO_SURFACE) {
            eglDestroySurface(s_display, s_windowSurface);
        }
        if (s_pbuffer != EGL_NO_SURFACE) {
            eglDestroySurface(s_display, s_pbuffer);
        }
        if (s_context != EGL_NO_CONTEXT) {
            eglDestroyContext(s_display, s_context);
        }
        eglTerminate(s_display);
    }

    s_display = EGL_NO_DISPLAY;
    s_config = nullptr;
    s_context = EGL_NO_CONTEXT;
    s_pbuffer = EGL_NO_SURFACE;
    s_windowSurface = EGL_NO_SURFACE;
    s_contextReady = false;
    s_attachedWindowGen = 0;
    s_surfW = 0;
    s_surfH = 0;
}

bool GL_AttachWindow(void* nativeWindow, uint32_t generation, int* outW, int* outH)
{
    if (outW) *outW = 0;
    if (outH) *outH = 0;

    if (!s_contextReady || !nativeWindow) {
        return false;
    }

    // Detach any existing window surface before creating a replacement.
    GL_DetachWindow();

    auto* win = reinterpret_cast<ANativeWindow*>(nativeWindow);
    EGLSurface newSurf = eglCreateWindowSurface(
        s_display,
        s_config,
        reinterpret_cast<EGLNativeWindowType>(win),
        nullptr
    );
    if (newSurf == EGL_NO_SURFACE) {
        LOGE("eglCreateWindowSurface failed (err=0x%x)", eglGetError());
        return false;
    }

    if (eglMakeCurrent(s_display, newSurf, newSurf, s_context) != EGL_TRUE) {
        LOGE("eglMakeCurrent (window) failed (err=0x%x)", eglGetError());
        eglDestroySurface(s_display, newSurf);
        eglMakeCurrent(s_display, s_pbuffer, s_pbuffer, s_context);
        return false;
    }

    s_windowSurface = newSurf;
    s_attachedWindowGen = generation;
    UpdateWindowSurfaceDims();

    if (eglSwapInterval(s_display, 1) != EGL_TRUE) {
        LOGW("eglSwapInterval(1) failed (err=0x%x)", eglGetError());
    }

    if (outW) *outW = s_surfW;
    if (outH) *outH = s_surfH;

    LOGI("Attached EGL window surface (%dx%d, winGen=%u, ctxGen=%u)",
         s_surfW, s_surfH, generation, s_contextGeneration);
    return true;
}

void GL_DetachWindow(void)
{
    if (s_display == EGL_NO_DISPLAY) {
        s_windowSurface = EGL_NO_SURFACE;
        s_attachedWindowGen = 0;
        s_surfW = 0;
        s_surfH = 0;
        return;
    }

    if (s_context != EGL_NO_CONTEXT && s_pbuffer != EGL_NO_SURFACE) {
        eglMakeCurrent(s_display, s_pbuffer, s_pbuffer, s_context);
    }

    if (s_windowSurface != EGL_NO_SURFACE) {
        eglDestroySurface(s_display, s_windowSurface);
        s_windowSurface = EGL_NO_SURFACE;
    }

    s_attachedWindowGen = 0;
    s_surfW = 0;
    s_surfH = 0;
}

bool GL_HasWindow(void)
{
    return s_contextReady && (s_windowSurface != EGL_NO_SURFACE);
}

void GL_GetSurfaceSize(int* outW, int* outH)
{
    GLContext_GetSurfaceSize(outW, outH);
}

bool GL_SwapBuffers(void)
{
    if (!s_contextReady || s_windowSurface == EGL_NO_SURFACE) {
        return false;
    }

    if (eglSwapBuffers(s_display, s_windowSurface) == EGL_TRUE) {
        return true;
    }

    EGLint err = eglGetError();
    if (err == EGL_CONTEXT_LOST) {
        LOGW("EGL_CONTEXT_LOST detected during eglSwapBuffers; recreating context");
        GL_ShutdownContext();
        if (!GL_InitContext()) {
            LOGE("Context recovery after EGL_CONTEXT_LOST failed");
        }
        return false;
    }

    if (err == EGL_BAD_SURFACE || err == EGL_BAD_NATIVE_WINDOW) {
        LOGW("Window surface invalidated during swap (err=0x%x); detaching", err);
        GL_DetachWindow();
        return false;
    }

    LOGE("eglSwapBuffers failed (err=0x%x)", err);
    return false;
}

bool GL_PresentSoftwareFrame(const uint32_t* rgba, int width, int height, int upscaleMode)
{
    if (!s_contextReady || s_windowSurface == EGL_NO_SURFACE || !rgba || width <= 0 || height <= 0) {
        return false;
    }

    UpdateWindowSurfaceDims();
    if (s_surfW <= 0 || s_surfH <= 0) {
        return false;
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_swTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    if (width != s_swTexW || height != s_swTexH) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        s_swTexW = width;
        s_swTexH = height;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                        GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, s_surfW, s_surfH);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    const GLShaderSwPresent& sh = s_shaders.swPresent;
    glUseProgram(sh.prog);
    if (sh.uTex >= 0) glUniform1i(sh.uTex, 0);
    if (sh.uTexSize >= 0) glUniform2f(sh.uTexSize, static_cast<float>(width), static_cast<float>(height));
    if (sh.uUpscaleMode >= 0) glUniform1i(sh.uUpscaleMode, upscaleMode);

    GLContext_DrawFullscreenQuad();

    glUseProgram(0);
    glBindTexture(GL_TEXTURE_2D, 0);

    return GL_SwapBuffers();
}

} // extern "C"
