#ifndef DOOM_GL_BRIDGE_H
#define DOOM_GL_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Returns true iff EGL/GLES3 context is initialized and usable for presentation.
bool GL_IsContextReady(void);

// Returns true iff active upscale mode is 3 (GLES3 HD PBR) and context is ready.
bool GL_IsActive(void);

// Lifecycle (must be called strictly on the native game thread).
bool GL_InitContext(void);
void GL_ShutdownContext(void);

// Returns monotonically increasing context generation (bumped on context creation/loss).
uint32_t GL_GetContextGeneration(void);

// Synchronize EGL window surface with UI-thread ANativeWindow state.
// Called on the game thread while NOT holding g_windowMutex? Caller passes state snapshot;
// returns true if the window surface is ready to draw, and sets outW/outH to surface size.
// Note: pass pendingWindow != NULL with surfaceGen != currentGen to attach/replace window.
// When destroyReq is true, detaches to 1x1 pbuffer so caller may safely ANativeWindow_release.
bool GL_AttachWindow(void* nativeWindow, uint32_t generation, int* outW, int* outH);
void GL_DetachWindow(void);
bool GL_HasWindow(void);
void GL_GetSurfaceSize(int* outW, int* outH);
bool GL_SwapBuffers(void);

// Configure texture pack discovery (AAssetManager* and external dir path).
void GL_SetAssetConfig(void* assetManager, const char* externalTexpackDir);

// Called from P_SetupLevel after P_GroupLines to rebuild static sector geometry & clear caches.
void GL_OnLevelLoaded(void);

// Update active palette LUT and DOOM palette/gamma indices.
// rgba256: 256 little-endian RGBA8888 colors (R byte 0, G byte 1, B byte 2, A byte 3).
void GL_UpdatePalette(const uint32_t* rgba256, int paletteIdx, int gamma);

// Track base PLAYPAL index / pain / pickup / radsuit tint (0..13).
void GL_SetPaletteIndex(int paletteIdx);

// Render the 3D scene for player_ptr (player_t*) into the internal MSAA/scene FBO.
// Called from R_RenderPlayerView when GL_IsActive().
void GL_RenderPlayerView(void* player_ptr);

// Present software framebuffer (640x400 RGBA8888) via EGL fullscreen quad (modes 0/1/2).
// Returns false if EGL swap failed or no window attached.
bool GL_PresentSoftwareFrame(const uint32_t* rgba, int width, int height, int upscaleMode);

// Composite 2D overlay (I_VideoBuffer + I_OverlayMask) over 3D scene (if rendered this frame)
// and swap buffers. Called from I_FinishUpdate when GL_IsActive().
void GL_PresentFrame(void);

// Native-HD GPU screen wipe hooks (called from d_main.c when GL_IsActive()).
bool GL_WipeStartScreen(void);
bool GL_WipeEndScreen(void);
bool GL_WipeRender(const int* yOffsets160, int numCols);
void GL_WipeCancel(void);

// Overlay mask helpers defined in v_video.c
void V_ClearOverlayMaskRect(int x, int y, int w, int h);
void V_FillOverlayMask(uint8_t value);

#ifdef __cplusplus
}
#endif

#endif // DOOM_GL_BRIDGE_H
