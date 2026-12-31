#ifndef DOOM_GL_LEVEL_H
#define DOOM_GL_LEVEL_H

#include <GLES3/gl3.h>
#include <cstdint>

#include "gl_level_geom.h"

struct GLLevelStats {
    uint32_t sectorCount = 0;
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;
    int fallbackCount = 0;
    bool uploaded = false;
};

// Rebuilds CPU sector floor/ceiling geometry from live DOOM level globals (on C++ heap,
// never Z_Malloc) and uploads immediately if the GLES3 context is ready.
void GLLevel_Rebuild();

// Ensures the retained CPU geometry is uploaded to a static GL_ARRAY_BUFFER for the current
// EGL/GLES3 context generation. Handles context loss transparently by recreating the VBO.
// Returns true if the context is ready and the buffer state is up to date (even if 0 vertices).
bool GLLevel_EnsureUploaded();

// Releases GL buffer (if still owned by the current context generation) and clears retained data.
void GLLevel_Shutdown();

// Static interleaved VBO handle (float4 per vertex: x, z, u, v; 16 bytes stride). Returns 0 if empty/unready.
GLuint GLLevel_GetVBO();

// Returns mesh slice for sectorIdx, or nullptr if out of range.
const GeomSectorMesh* GLLevel_GetSectorMesh(int sectorIdx);

// Populates summary statistics for the currently built level geometry.
void GLLevel_GetStats(GLLevelStats* outStats);

#endif // DOOM_GL_LEVEL_H
