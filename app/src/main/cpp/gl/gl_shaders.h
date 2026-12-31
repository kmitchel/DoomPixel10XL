#ifndef DOOM_GL_SHADERS_H
#define DOOM_GL_SHADERS_H

#include <GLES3/gl3.h>
#include <stdint.h>

// std140 dynamic point-light UBO shared by worldPbr (and optionally sprite).
// Total size: 16 + 24 * 16 + 24 * 16 = 784 bytes (well within 16 KB std140 guarantee).
static constexpr int GL_MAX_DYNAMIC_LIGHTS = 24;
static constexpr GLuint GL_LIGHT_UBO_BINDING = 0;

struct alignas(16) GLLightBlock {
    // x = active light count (stored as float, decoded as int(uLightMeta.x + 0.5))
    // y, z, w = reserved padding
    float uLightMeta[4];
    // xyz = world position, w = light radius
    float uLightPosRad[GL_MAX_DYNAMIC_LIGHTS][4];
    // rgb = linear light color, w = light intensity
    float uLightColInt[GL_MAX_DYNAMIC_LIGHTS][4];
};

static_assert(sizeof(GLLightBlock) == 16 + GL_MAX_DYNAMIC_LIGHTS * 32,
              "GLLightBlock must match std140 layout (784 bytes)");

// 1. Software presenter (modes 0/1 nearest, mode 2 GPU edge-directed 2x + 25% unsharp)
struct GLShaderSwPresent {
    GLuint prog = 0;
    GLint uTex = -1;
    GLint uTexSize = -1;
    GLint uUpscaleMode = -1;
};

// 2. World PBR geometry (walls, floors, ceilings)
// Attributes: loc 0=vec3 aPos, 1=vec2 aUV, 2=vec3 aNormal, 3=vec3 aTangent, 4=vec3 aBitangent
struct GLShaderWorldPbr {
    GLuint prog = 0;
    GLint uViewProj = -1;
    GLint uPlaneHeight = -1;
    GLint uUsePlaneHeight = -1;
    GLint uSectorLight = -1;
    GLint uFakeContrast = -1;
    GLint uExtraLight = -1;
    GLint uCameraPos = -1;
    GLint uFogScale = -1;
    GLint uHasNormalMap = -1;
    GLint uHasOrmMap = -1;
    GLint uTexAlbedo = -1;
    GLint uTexNormal = -1;
    GLint uTexOrm = -1;
    GLint uIsFlat = -1;
    GLint uNormalFlip = -1;
    GLint uAlphaTest = -1;
    GLuint lightBlockIndex = GL_INVALID_INDEX;
};

// 3. Stencil-masked cylindrical sky
struct GLShaderSky {
    GLuint prog = 0;
    GLint uViewAngle = -1;
    GLint uProjX = -1;
    GLint uProjY = -1;
    GLint uCenterYNorm = -1;
    GLint uSkyRepeatX = -1;
    GLint uTexSky = -1;
    GLint uSkyStretch = -1;
};

// 4. Sprites / actors / projectiles / Spectre fuzz
// Attributes: loc 0=vec3 aPos, 1=vec2 aUV
struct GLShaderSprite {
    GLuint prog = 0;
    GLint uViewProj = -1;
    GLint uCameraPos = -1;
    GLint uSectorLight = -1;
    GLint uExtraLight = -1;
    GLint uFullbright = -1;
    GLint uTranslation = -1;
    GLint uFuzzMode = -1;
    GLint uTime = -1;
    GLint uAlphaCutoff = -1;
    GLint uLightScale = -1;
    GLint uTexAlbedo = -1;
    GLint uSceneColor = -1;
    GLint uInvScreenSize = -1;
    GLuint lightBlockIndex = GL_INVALID_INDEX;
};

// 5. 2D RGBA8 overlay compositor (edge-directed EPX/xBR-style upscaling)
struct GLShaderOverlay2d {
    GLuint prog = 0;
    GLint uTexOverlay = -1;
    GLint uTexSize = -1;
    GLint uApplyPaletteEffects = -1;
    GLint uTintColor = -1;
    GLint uInvuln = -1;
    GLint uGamma = -1;
};

// 6. HDR bright-pass extraction for bloom
struct GLShaderBloomExtract {
    GLuint prog = 0;
    GLint uSceneTex = -1;
    GLint uThreshold = -1;
};

// 7. Separable 9-tap Gaussian blur
struct GLShaderBloomBlur {
    GLuint prog = 0;
    GLint uTex = -1;
    GLint uDirection = -1;
};

// 8. Final post-processing (scene + bloom, tone-map, invuln, tint, gamma)
struct GLShaderPostProcess {
    GLuint prog = 0;
    GLint uSceneTex = -1;
    GLint uBloomTex = -1;
    GLint uBloomStrength = -1;
    GLint uTintColor = -1;
    GLint uInvuln = -1;
    GLint uGamma = -1;
};

// 9. GPU column melt wipe
struct GLShaderWipe {
    GLuint prog = 0;
    GLint uTexStart = -1;
    GLint uTexEnd = -1;
    GLint uMeltY = -1; // float[160]
};

struct GLShaders {
    GLShaderSwPresent swPresent;
    GLShaderWorldPbr worldPbr;
    GLShaderSky sky;
    GLShaderSprite sprite;
    GLShaderOverlay2d overlay2d;
    GLShaderBloomExtract bloomExtract;
    GLShaderBloomBlur bloomBlur;
    GLShaderPostProcess postProcess;
    GLShaderWipe wipe;
    bool initialized = false;
};

// Compile & link all GLES3 programs and cache uniform locations.
// Returns true if all required shaders compiled cleanly.
bool GLShaders_Init(GLShaders* outShaders);

// Delete all GL program objects owned by shaders and reset struct.
void GLShaders_Shutdown(GLShaders* shaders);

// Global shader instance owned by gl_context.cpp (valid while context is ready).
const GLShaders* GLShaders_Get();

#endif // DOOM_GL_SHADERS_H
