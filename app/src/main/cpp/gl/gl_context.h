#ifndef DOOM_GL_CONTEXT_H
#define DOOM_GL_CONTEXT_H

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdint.h>

#include "gl_bridge.h"

// Internal helpers for gl_renderer.cpp (must be called strictly on the game thread).
void GLContext_DrawFullscreenQuad();
EGLSurface GLContext_GetPbuffer();
EGLDisplay GLContext_GetDisplay();
EGLContext GLContext_GetContext();
void GLContext_GetSurfaceSize(int* outW, int* outH);

#endif // DOOM_GL_CONTEXT_H
