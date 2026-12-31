#include "gl_renderer.h"

#include "gl_context.h"
#include "gl_level.h"
#include "gl_level_geom.h"
#include "gl_shaders.h"
#include "gl_textures.h"

#include <android/log.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" {
#include "doomdata.h"
#include "doomdef.h"
#include "doomstat.h"
#include "d_player.h"
#include "d_think.h"
#include "i_video.h"
#include "info.h"
#include "m_bbox.h"
#include "m_fixed.h"
#include "p_local.h"
#include "p_mobj.h"
#include "r_defs.h"
#include "r_main.h"
#include "r_sky.h"
#include "r_state.h"
#include "tables.h"

extern int g_upscaleMode;
extern int firstflat;
extern int numflats;
extern int firstspritelump;
extern int numspritelumps;
extern int numtextures;
extern byte I_OverlayMask[];
extern thinker_t thinkercap;

sector_t* GetSectorAtNullAddress(void);
void R_SetupFrame(player_t* player);
}

#define LOG_TAG "DoomGLRenderer"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 6.28318530717958647692;
constexpr double kInvFrac = 1.0 / 65536.0;
constexpr double kBamToRad = kTwoPi / 4294967296.0;
constexpr float kBaseYCenter = 100.0f;
constexpr float kNearPlane = 2.0f;
constexpr float kFarPlane = 16384.0f;
constexpr float kFogScale = 0.00085f;
constexpr float kBloomThreshold = 0.90f;
constexpr float kBloomStrength = 0.35f;
constexpr int kOverlayW = 320;
constexpr int kOverlayH = 200;

static constexpr float kGammaTable[5] = { 1.0f, 1.15f, 1.30f, 1.45f, 1.65f };

inline float FixedToFloat(fixed_t v) noexcept {
    return static_cast<float>(static_cast<double>(v) * kInvFrac);
}

inline float ClampFloat(float v, float lo, float hi) noexcept {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline float NormalizeAngleRad(double a) noexcept {
    double r = std::fmod(a, kTwoPi);
    if (r < 0.0) r += kTwoPi;
    return static_cast<float>(r);
}

// ---------------------------------------------------------------------------
// Vertex formats
// ---------------------------------------------------------------------------

struct WorldVertex {
    float x, y, z;
    float u, v;
    float nx, ny, nz;
    float tx, ty, tz;
    float bx, by, bz;
};
static_assert(sizeof(WorldVertex) == 14 * sizeof(float), "WorldVertex layout mismatch");

struct SpriteVertex {
    float x, y, z;
    float u, v;
};
static_assert(sizeof(SpriteVertex) == 5 * sizeof(float), "SpriteVertex layout mismatch");

// ---------------------------------------------------------------------------
// Per-frame draw batch items
// ---------------------------------------------------------------------------

struct WallBatch {
    uint32_t firstVertex = 0;
    const GLTextureEntry* tex = nullptr;
    float sectorLight = 1.0f;
    float fakeContrast = 0.0f;
};

struct FlatBatch {
    int sectorIdx = -1;
    const GLTextureEntry* tex = nullptr;
    float planeHeight = 0.0f;
    float sectorLight = 1.0f;
    float normalFlip = 1.0f;
};

struct SkyWallBatch {
    uint32_t firstVertex = 0;
};

struct TransparentItem {
    bool isWall = false;
    float distSq = 0.0f;
    // Common
    const GLTextureEntry* tex = nullptr;
    float sectorLight = 1.0f;
    // Wall-only (masked 2-sided midtexture)
    uint32_t wallFirstVertex = 0;
    float fakeContrast = 0.0f;
    // Sprite-only
    uint32_t spriteFirstVertex = 0;
    int fullbright = 0;
    int translation = 0;
    int fuzzMode = 0;
};

struct LightCandidate {
    float x, y, z;
    float radius;
    float r, g, b;
    float intensity;
    float score;
};

struct LevelCacheKey {
    int numtextures = -1;
    int firstflat = -1;
    int numflats = -1;
    int firstspritelump = -1;
    int numspritelumps = -1;

    bool operator==(const LevelCacheKey& o) const noexcept {
        return numtextures == o.numtextures &&
               firstflat == o.firstflat &&
               numflats == o.numflats &&
               firstspritelump == o.firstspritelump &&
               numspritelumps == o.numspritelumps;
    }
};

// ---------------------------------------------------------------------------
// Persistent renderer state
// ---------------------------------------------------------------------------

uint32_t s_contextGen = 0;
int s_fboW = 0;
int s_fboH = 0;
int s_bloomW = 0;
int s_bloomH = 0;
int s_msaaSamples = 0;
bool s_useMsaa = false;

// FBOs & attachments
GLuint s_fboMsaa = 0;
GLuint s_rboMsaaColor = 0;
GLuint s_rboMsaaDepthStencil = 0;

GLuint s_fboResolve = 0;
GLuint s_texResolve = 0;
GLuint s_rboResolveDepthStencil = 0;

GLuint s_fboBloomA = 0;
GLuint s_texBloomA = 0;
GLuint s_fboBloomB = 0;
GLuint s_texBloomB = 0;

GLuint s_fboLastFrame = 0;
GLuint s_texLastFrame = 0;

GLuint s_fboWipeEnd = 0;
GLuint s_texWipeStart = 0;
GLuint s_texWipeEnd = 0;
int s_wipeW = 0;
int s_wipeH = 0;

// Static flat PBR VBO/VAO (expanded from GLLevel_GetVBO() once per level load)
GLuint s_flatVao = 0;
GLuint s_flatVbo = 0;
GLuint s_flatVboSourceId = 0;
uint32_t s_flatVboLevelGen = 0;
uint32_t s_flatVboContextGen = 0;
uint32_t s_levelGen = 0;

// Dynamic VBOs/VAOs
GLuint s_wallVao = 0;
GLuint s_wallVbo = 0;
size_t s_wallVboCapBytes = 0;

GLuint s_spriteVao = 0;
GLuint s_spriteVbo = 0;
size_t s_spriteVboCapBytes = 0;

GLuint s_lightUbo = 0;

// 320x200 RGBA8 overlay texture
GLuint s_texOverlay = 0;
std::vector<uint32_t> s_overlayRgba;

// Palette & frame flags
uint32_t s_rgbaPalette[256] = {};
bool s_hasPalette = false;
int s_paletteIdx = 0;
int s_gamma = 0;

bool s_sceneRenderedThisFrame = false;
bool s_lastFrameValid = false;
bool s_lastFrameInvuln = false;
bool s_wipeStartValid = false;
bool s_wipeEndValid = false;
bool s_wipeActiveThisFrame = false;

LevelCacheKey s_wadKey{};
bool s_hasWadKey = false;

// Reusable CPU scratch buffers (avoid per-frame heap churn)
uint32_t s_frameGen = 0;
std::vector<uint32_t> s_sectorVisFrame;
std::vector<uint32_t> s_segVisFrame;
std::vector<int> s_visibleSectors;
std::vector<WorldVertex> s_wallVerts;
std::vector<WallBatch> s_opaqueWalls;
std::vector<WorldVertex> s_skyWallVerts;
std::vector<SkyWallBatch> s_skyWallBatches;
std::vector<int> s_skyFloorSectors;
std::vector<int> s_skyCeilSectors;
std::vector<FlatBatch> s_flatBatches;
std::vector<SpriteVertex> s_spriteVerts;
std::vector<TransparentItem> s_transparentItems;
std::vector<LightCandidate> s_lightCandidates;
GLLightBlock s_lightBlock{};

// Camera state for current frame
double s_camX = 0.0;
double s_camY = 0.0;
double s_camZ = 0.0; // DOOM Z (GL Y)
double s_camGlZ = 0.0; // -DOOM Y (GL Z)
double s_camAngleRad = 0.0;
double s_camCos = 1.0;
double s_camSin = 0.0;
float s_rightGlX = 0.0f;
float s_rightGlZ = 1.0f;
float s_fwdGlX = 1.0f;
float s_fwdGlZ = 0.0f;
float s_viewProj[16] = {};
const sector_t* s_nullSec = nullptr;

// ---------------------------------------------------------------------------
// Palette / gamma helpers
// ---------------------------------------------------------------------------

void GetTintParams(int paletteIdx, float outTint[4]) noexcept {
    if (paletteIdx >= 1 && paletteIdx <= 8) {
        // Pain red (PLAYPAL 1..8)
        outTint[0] = 1.0f;
        outTint[1] = 0.0f;
        outTint[2] = 0.0f;
        outTint[3] = ClampFloat(static_cast<float>(paletteIdx) * (0.72f / 8.0f), 0.0f, 0.85f);
    } else if (paletteIdx >= 9 && paletteIdx <= 12) {
        // Pickup gold (PLAYPAL 9..12)
        outTint[0] = 0.84f;
        outTint[1] = 0.84f;
        outTint[2] = 0.25f;
        outTint[3] = ClampFloat(static_cast<float>(paletteIdx - 8) * 0.125f, 0.0f, 0.50f);
    } else if (paletteIdx == 13) {
        // Radsuit green (PLAYPAL 13)
        outTint[0] = 0.0f;
        outTint[1] = 1.0f;
        outTint[2] = 0.0f;
        outTint[3] = 0.125f;
    } else {
        outTint[0] = 0.0f;
        outTint[1] = 0.0f;
        outTint[2] = 0.0f;
        outTint[3] = 0.0f;
    }
}

float GetGammaValue() noexcept {
    int g = s_gamma;
    if (g < 0 || g > 4) {
        g = usegamma;
    }
    if (g < 0) g = 0;
    if (g > 4) g = 4;
    return kGammaTable[g];
}

// ---------------------------------------------------------------------------
// GL resource management
// ---------------------------------------------------------------------------

void DeleteGLHandleTex(GLuint& t) {
    if (t != 0) { glDeleteTextures(1, &t); t = 0; }
}
void DeleteGLHandleBuf(GLuint& b) {
    if (b != 0) { glDeleteBuffers(1, &b); b = 0; }
}
void DeleteGLHandleVao(GLuint& v) {
    if (v != 0) { glDeleteVertexArrays(1, &v); v = 0; }
}
void DeleteGLHandleFbo(GLuint& f) {
    if (f != 0) { glDeleteFramebuffers(1, &f); f = 0; }
}
void DeleteGLHandleRbo(GLuint& r) {
    if (r != 0) { glDeleteRenderbuffers(1, &r); r = 0; }
}

void ResetGLHandlesNoDelete() {
    s_fboMsaa = 0;
    s_rboMsaaColor = 0;
    s_rboMsaaDepthStencil = 0;
    s_fboResolve = 0;
    s_texResolve = 0;
    s_rboResolveDepthStencil = 0;
    s_fboBloomA = 0;
    s_texBloomA = 0;
    s_fboBloomB = 0;
    s_texBloomB = 0;
    s_fboLastFrame = 0;
    s_texLastFrame = 0;
    s_fboWipeEnd = 0;
    s_texWipeStart = 0;
    s_texWipeEnd = 0;
    s_wipeW = 0;
    s_wipeH = 0;
    s_flatVao = 0;
    s_flatVbo = 0;
    s_flatVboSourceId = 0;
    s_flatVboLevelGen = 0;
    s_flatVboContextGen = 0;
    s_wallVao = 0;
    s_wallVbo = 0;
    s_wallVboCapBytes = 0;
    s_spriteVao = 0;
    s_spriteVbo = 0;
    s_spriteVboCapBytes = 0;
    s_lightUbo = 0;
    s_texOverlay = 0;
    s_fboW = 0;
    s_fboH = 0;
    s_bloomW = 0;
    s_bloomH = 0;
    s_useMsaa = false;
    s_msaaSamples = 0;
    s_lastFrameValid = false;
    s_wipeStartValid = false;
    s_wipeEndValid = false;
    s_wipeActiveThisFrame = false;
}

void DestroySizedFBOs() {
    DeleteGLHandleFbo(s_fboMsaa);
    DeleteGLHandleRbo(s_rboMsaaColor);
    DeleteGLHandleRbo(s_rboMsaaDepthStencil);

    DeleteGLHandleFbo(s_fboResolve);
    DeleteGLHandleTex(s_texResolve);
    DeleteGLHandleRbo(s_rboResolveDepthStencil);

    DeleteGLHandleFbo(s_fboBloomA);
    DeleteGLHandleTex(s_texBloomA);
    DeleteGLHandleFbo(s_fboBloomB);
    DeleteGLHandleTex(s_texBloomB);

    DeleteGLHandleFbo(s_fboLastFrame);
    DeleteGLHandleTex(s_texLastFrame);

    DeleteGLHandleFbo(s_fboWipeEnd);
    DeleteGLHandleTex(s_texWipeStart);
    DeleteGLHandleTex(s_texWipeEnd);
    s_wipeW = 0;
    s_wipeH = 0;
    s_wipeStartValid = false;
    s_wipeEndValid = false;
    s_wipeActiveThisFrame = false;
    s_lastFrameValid = false;

    s_fboW = 0;
    s_fboH = 0;
    s_bloomW = 0;
    s_bloomH = 0;
    s_useMsaa = false;
    s_msaaSamples = 0;
}

GLuint CreateRGBA8Texture(int w, int h) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (tex == 0) return 0;
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

bool CreateColorFBO(int w, int h, GLuint& outFbo, GLuint& outTex, bool withDepthStencil, GLuint* outRbo) {
    outTex = CreateRGBA8Texture(w, h);
    if (outTex == 0) return false;

    glGenFramebuffers(1, &outFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, outFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outTex, 0);

    if (withDepthStencil && outRbo) {
        glGenRenderbuffers(1, outRbo);
        glBindRenderbuffer(GL_RENDERBUFFER, *outRbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, *outRbo);
    }

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        LOGE("Color FBO (%dx%d, ds=%d) incomplete: 0x%x", w, h, withDepthStencil ? 1 : 0, status);
        return false;
    }
    return true;
}

void CreatePersistentGLObjects() {
    // Wall PBR VAO/VBO (loc 0=vec3 aPos, 1=vec2 aUV, 2=vec3 aNormal, 3=vec3 aTangent, 4=vec3 aBitangent)
    glGenVertexArrays(1, &s_wallVao);
    glGenBuffers(1, &s_wallVbo);
    glBindVertexArray(s_wallVao);
    glBindBuffer(GL_ARRAY_BUFFER, s_wallVbo);
    const GLsizei wallStride = static_cast<GLsizei>(sizeof(WorldVertex));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, wallStride, reinterpret_cast<const void*>(offsetof(WorldVertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, wallStride, reinterpret_cast<const void*>(offsetof(WorldVertex, u)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, wallStride, reinterpret_cast<const void*>(offsetof(WorldVertex, nx)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, wallStride, reinterpret_cast<const void*>(offsetof(WorldVertex, tx)));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, wallStride, reinterpret_cast<const void*>(offsetof(WorldVertex, bx)));

    // Sprite VAO/VBO (loc 0=vec3 aPos, 1=vec2 aUV)
    glGenVertexArrays(1, &s_spriteVao);
    glGenBuffers(1, &s_spriteVbo);
    glBindVertexArray(s_spriteVao);
    glBindBuffer(GL_ARRAY_BUFFER, s_spriteVbo);
    const GLsizei sprStride = static_cast<GLsizei>(sizeof(SpriteVertex));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sprStride, reinterpret_cast<const void*>(offsetof(SpriteVertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sprStride, reinterpret_cast<const void*>(offsetof(SpriteVertex, u)));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    // Dynamic point-light UBO (std140)
    glGenBuffers(1, &s_lightUbo);
    glBindBuffer(GL_UNIFORM_BUFFER, s_lightUbo);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(GLLightBlock), nullptr, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, GL_LIGHT_UBO_BINDING, s_lightUbo);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    // 320x200 RGBA8 overlay texture
    glGenTextures(1, &s_texOverlay);
    glBindTexture(GL_TEXTURE_2D, s_texOverlay);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kOverlayW, kOverlayH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    s_overlayRgba.assign(static_cast<size_t>(kOverlayW * kOverlayH), 0u);
}

bool EnsureSizedFBOs(int surfW, int surfH) {
    if (surfW <= 0 || surfH <= 0) return false;
    if (s_fboW == surfW && s_fboH == surfH && s_fboResolve != 0 && s_fboLastFrame != 0) {
        return true;
    }

    DestroySizedFBOs();

    // Portable GL_RGBA8 everywhere (avoids EXT_color_buffer_float dependency on GLES 3.0).
    if (!CreateColorFBO(surfW, surfH, s_fboResolve, s_texResolve, true, &s_rboResolveDepthStencil)) {
        DestroySizedFBOs();
        return false;
    }

    // Attempt 4x MSAA scene FBO (cleanly fall back to non-MSAA s_fboResolve if unavailable).
    GLint maxSamples = 0;
    glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
    if (maxSamples >= 2) {
        int samples = std::min(4, static_cast<int>(maxSamples));
        glGenFramebuffers(1, &s_fboMsaa);
        glGenRenderbuffers(1, &s_rboMsaaColor);
        glGenRenderbuffers(1, &s_rboMsaaDepthStencil);

        glBindRenderbuffer(GL_RENDERBUFFER, s_rboMsaaColor);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, surfW, surfH);

        glBindRenderbuffer(GL_RENDERBUFFER, s_rboMsaaDepthStencil);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, surfW, surfH);

        glBindFramebuffer(GL_FRAMEBUFFER, s_fboMsaa);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s_rboMsaaColor);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s_rboMsaaDepthStencil);

        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status == GL_FRAMEBUFFER_COMPLETE) {
            s_useMsaa = true;
            s_msaaSamples = samples;
        } else {
            LOGW("MSAA FBO (%dx, %dx%d) incomplete (0x%x); falling back to non-MSAA", samples, surfW, surfH, status);
            DeleteGLHandleFbo(s_fboMsaa);
            DeleteGLHandleRbo(s_rboMsaaColor);
            DeleteGLHandleRbo(s_rboMsaaDepthStencil);
            s_useMsaa = false;
            s_msaaSamples = 0;
        }
    }

    const int bw = std::max(1, surfW / 2);
    const int bh = std::max(1, surfH / 2);
    if (!CreateColorFBO(bw, bh, s_fboBloomA, s_texBloomA, false, nullptr) ||
        !CreateColorFBO(bw, bh, s_fboBloomB, s_texBloomB, false, nullptr) ||
        !CreateColorFBO(surfW, surfH, s_fboLastFrame, s_texLastFrame, false, nullptr)) {
        DestroySizedFBOs();
        return false;
    }

    s_fboW = surfW;
    s_fboH = surfH;
    s_bloomW = bw;
    s_bloomH = bh;

    LOGI("Initialized FBOs: %dx%d (MSAA=%s %dx), bloom %dx%d",
         surfW, surfH, s_useMsaa ? "on" : "off", s_msaaSamples, bw, bh);
    return true;
}

bool EnsureWipeTextures() {
    if (s_fboW <= 0 || s_fboH <= 0) return false;
    if (s_wipeW == s_fboW && s_wipeH == s_fboH &&
        s_texWipeStart != 0 && s_texWipeEnd != 0 && s_fboWipeEnd != 0) {
        return true;
    }

    DeleteGLHandleFbo(s_fboWipeEnd);
    DeleteGLHandleTex(s_texWipeStart);
    DeleteGLHandleTex(s_texWipeEnd);

    s_texWipeStart = CreateRGBA8Texture(s_fboW, s_fboH);
    if (!s_texWipeStart || !CreateColorFBO(s_fboW, s_fboH, s_fboWipeEnd, s_texWipeEnd, false, nullptr)) {
        DeleteGLHandleFbo(s_fboWipeEnd);
        DeleteGLHandleTex(s_texWipeStart);
        DeleteGLHandleTex(s_texWipeEnd);
        s_wipeW = 0;
        s_wipeH = 0;
        return false;
    }

    s_wipeW = s_fboW;
    s_wipeH = s_fboH;
    return true;
}

bool CheckContextAndFBOs(int surfW, int surfH) {
    if (!GL_IsContextReady()) return false;

    const uint32_t gen = GL_GetContextGeneration();
    if (gen != s_contextGen) {
        // Previous GL objects belong to a dead context; drop handles without deleting them.
        ResetGLHandlesNoDelete();
        s_contextGen = gen;
        GLTextures_OnContextChanged(gen);
        CreatePersistentGLObjects();
    }

    if (s_wallVao == 0 || s_spriteVao == 0 || s_lightUbo == 0 || s_texOverlay == 0) {
        CreatePersistentGLObjects();
    }

    return EnsureSizedFBOs(surfW, surfH);
}

// ---------------------------------------------------------------------------
// Expand GLLevel_GetVBO() (x, z, u, v) into WorldVertex VBO for PBR flats
// ---------------------------------------------------------------------------

void ExpandFlatGeomVertices(const GeomVertex* src, uint32_t count, std::vector<WorldVertex>& dst) {
    dst.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        const GeomVertex& g = src[i];
        WorldVertex& w = dst[i];
        w.x = g.x;
        w.y = 0.0f;
        w.z = g.z;
        w.u = g.u;
        w.v = g.v;
        // Flat +Y upward normal (flipped to -Y for ceilings via uNormalFlip = -1.0f).
        // Tangent = +X (+U), Bitangent = -Z (-V, matching GLTextures OpenGL normal map Y-up).
        w.nx = 0.0f;  w.ny = 1.0f;  w.nz = 0.0f;
        w.tx = 1.0f;  w.ty = 0.0f;  w.tz = 0.0f;
        w.bx = 0.0f;  w.by = 0.0f;  w.bz = -1.0f;
    }
}

bool RebuildFlatPbrVboFromLiveLevel(std::vector<WorldVertex>& outVerts) {
    if (!sectors || numsectors <= 0 || !vertexes || numvertexes <= 0 || !lines || numlines <= 0) {
        return false;
    }
    const sector_t* nullSec = GetSectorAtNullAddress();
    auto resolveSec = [&](const sector_t* sec) -> int {
        if (!sec || sec == nullSec || sec < sectors || sec >= sectors + numsectors) return -1;
        return static_cast<int>(sec - sectors);
    };
    auto resolveVert = [&](const vertex_t* v) -> int {
        if (!v || v < vertexes || v >= vertexes + numvertexes) return -1;
        return static_cast<int>(v - vertexes);
    };

    std::vector<GeomVec2> gVerts;
    gVerts.reserve(static_cast<size_t>(numvertexes));
    for (int i = 0; i < numvertexes; ++i) {
        gVerts.push_back(GeomVec2{ static_cast<double>(vertexes[i].x) * kInvFrac,
                                   static_cast<double>(vertexes[i].y) * kInvFrac });
    }

    std::vector<GeomLine> gLines;
    gLines.reserve(static_cast<size_t>(numlines));
    for (int i = 0; i < numlines; ++i) {
        int v1 = resolveVert(lines[i].v1);
        int v2 = resolveVert(lines[i].v2);
        if (v1 < 0 || v2 < 0) continue;
        gLines.push_back(GeomLine{ v1, v2, resolveSec(lines[i].frontsector), resolveSec(lines[i].backsector) });
    }

    std::vector<GeomNode> gNodes;
    if (nodes && numnodes > 0) {
        gNodes.reserve(static_cast<size_t>(numnodes));
        for (int i = 0; i < numnodes; ++i) {
            gNodes.push_back(GeomNode{
                static_cast<double>(nodes[i].x) * kInvFrac,
                static_cast<double>(nodes[i].y) * kInvFrac,
                static_cast<double>(nodes[i].dx) * kInvFrac,
                static_cast<double>(nodes[i].dy) * kInvFrac,
                { static_cast<int>(nodes[i].children[0]), static_cast<int>(nodes[i].children[1]) }
            });
        }
    }

    std::vector<GeomSubsector> gSubsectors;
    if (subsectors && numsubsectors > 0) {
        gSubsectors.reserve(static_cast<size_t>(numsubsectors));
        for (int i = 0; i < numsubsectors; ++i) {
            gSubsectors.push_back(GeomSubsector{
                resolveSec(subsectors[i].sector),
                static_cast<int>(subsectors[i].firstline),
                static_cast<int>(subsectors[i].numlines)
            });
        }
    }

    std::vector<GeomSeg> gSegs;
    if (segs && numsegs > 0) {
        gSegs.reserve(static_cast<size_t>(numsegs));
        for (int i = 0; i < numsegs; ++i) {
            gSegs.push_back(GeomSeg{
                resolveVert(segs[i].v1),
                resolveVert(segs[i].v2),
                resolveSec(segs[i].backsector)
            });
        }
    }

    LevelFlatGeometry geom = BuildLevelFlatGeometry(gVerts, gLines, numsectors, gNodes, gSubsectors, gSegs);
    if (geom.vertices.empty()) return false;
    ExpandFlatGeomVertices(geom.vertices.data(), static_cast<uint32_t>(geom.vertices.size()), outVerts);
    return true;
}

void EnsureFlatPbrVbo() {
    if (!GLLevel_EnsureUploaded()) return;

    GLLevelStats stats{};
    GLLevel_GetStats(&stats);
    const GLuint srcVbo = GLLevel_GetVBO();

    if (s_flatVbo != 0 && s_flatVao != 0 &&
        s_flatVboSourceId == srcVbo &&
        s_flatVboLevelGen == s_levelGen &&
        s_flatVboContextGen == s_contextGen) {
        return;
    }

    if (srcVbo == 0 || stats.vertexCount == 0) {
        DeleteGLHandleVao(s_flatVao);
        DeleteGLHandleBuf(s_flatVbo);
        s_flatVboSourceId = srcVbo;
        s_flatVboLevelGen = s_levelGen;
        s_flatVboContextGen = s_contextGen;
        return;
    }

    std::vector<WorldVertex> expanded;
    bool gotData = false;

    const GLsizeiptr srcBytes = static_cast<GLsizeiptr>(stats.vertexCount * sizeof(GeomVertex));
    glBindBuffer(GL_ARRAY_BUFFER, srcVbo);
    const void* mapped = glMapBufferRange(GL_ARRAY_BUFFER, 0, srcBytes, GL_MAP_READ_BIT);
    if (mapped != nullptr) {
        ExpandFlatGeomVertices(static_cast<const GeomVertex*>(mapped), stats.vertexCount, expanded);
        glUnmapBuffer(GL_ARRAY_BUFFER);
        gotData = true;
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    if (!gotData) {
        LOGW("glMapBufferRange failed for flat VBO; using BuildLevelFlatGeometry fallback");
        gotData = RebuildFlatPbrVboFromLiveLevel(expanded);
    }

    if (!gotData || expanded.empty()) return;

    if (s_flatVao == 0) glGenVertexArrays(1, &s_flatVao);
    if (s_flatVbo == 0) glGenBuffers(1, &s_flatVbo);

    glBindVertexArray(s_flatVao);
    glBindBuffer(GL_ARRAY_BUFFER, s_flatVbo);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(expanded.size() * sizeof(WorldVertex)),
                 expanded.data(),
                 GL_STATIC_DRAW);

    const GLsizei stride = static_cast<GLsizei>(sizeof(WorldVertex));
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(WorldVertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(WorldVertex, u)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(WorldVertex, nx)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(WorldVertex, tx)));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(WorldVertex, bx)));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    s_flatVboSourceId = srcVbo;
    s_flatVboLevelGen = s_levelGen;
    s_flatVboContextGen = s_contextGen;
}

// ---------------------------------------------------------------------------
// Geometry & matrix helpers
// ---------------------------------------------------------------------------

void BuildViewProj(float projX, float projY, float outVP[16]) noexcept {
    // DOOM (wx, wy, wz) -> GL (wx, wz, -wy)
    // forward_gl = (cos t, 0, -sin t)
    // right_gl   = (sin t, 0,  cos t)
    // up_gl      = (0, 1, 0)
    const float c = static_cast<float>(s_camCos);
    const float s = static_cast<float>(s_camSin);
    const float camX = static_cast<float>(s_camX);
    const float camY = static_cast<float>(s_camZ);
    const float camZ = static_cast<float>(s_camGlZ);

    const float dotR = camX * s + camZ * c;
    const float dotF = camX * c - camZ * s;

    // Column-major view matrix V
    const float V[16] = {
         s,  0.0f, -c, 0.0f,
         0.0f, 1.0f, 0.0f, 0.0f,
         c,  0.0f,  s, 0.0f,
        -dotR, -camY, dotF, 1.0f
    };

    const float n = kNearPlane;
    const float f = kFarPlane;
    const float p22 = -(f + n) / (f - n);
    const float p32 = -(2.0f * f * n) / (f - n);

    // Column-major projection matrix P
    const float P[16] = {
        projX, 0.0f,  0.0f,  0.0f,
        0.0f,  projY, 0.0f,  0.0f,
        0.0f,  0.0f,  p22,  -1.0f,
        0.0f,  0.0f,  p32,   0.0f
    };

    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            outVP[col * 4 + row] =
                P[0 * 4 + row] * V[col * 4 + 0] +
                P[1 * 4 + row] * V[col * 4 + 1] +
                P[2 * 4 + row] * V[col * 4 + 2] +
                P[3 * 4 + row] * V[col * 4 + 3];
        }
    }
}

void PushQuad(std::vector<WorldVertex>& buf,
              float x1, float z1, float x2, float z2,
              float yBot, float yTop,
              float u1, float u2, float vBot, float vTop,
              float nx, float ny, float nz,
              float tx, float ty, float tz,
              float bx, float by, float bz) {
    WorldVertex bl{ x1, yBot, z1, u1, vBot, nx, ny, nz, tx, ty, tz, bx, by, bz };
    WorldVertex br{ x2, yBot, z2, u2, vBot, nx, ny, nz, tx, ty, tz, bx, by, bz };
    WorldVertex tr{ x2, yTop, z2, u2, vTop, nx, ny, nz, tx, ty, tz, bx, by, bz };
    WorldVertex tl{ x1, yTop, z1, u1, vTop, nx, ny, nz, tx, ty, tz, bx, by, bz };
    buf.push_back(bl);
    buf.push_back(br);
    buf.push_back(tr);
    buf.push_back(bl);
    buf.push_back(tr);
    buf.push_back(tl);
}

void PushSpriteQuad(std::vector<SpriteVertex>& buf,
                    float x1, float y1, float z1,
                    float x2, float y2, float z2,
                    float u1, float u2, float vBot, float vTop) {
    SpriteVertex bl{ x1, y1, z1, u1, vBot };
    SpriteVertex br{ x2, y1, z2, u2, vBot };
    SpriteVertex tr{ x2, y2, z2, u2, vTop };
    SpriteVertex tl{ x1, y2, z1, u1, vTop };
    buf.push_back(bl);
    buf.push_back(br);
    buf.push_back(tr);
    buf.push_back(bl);
    buf.push_back(tr);
    buf.push_back(tl);
}

bool BBoxMayBeVisible(const fixed_t bbox[4]) noexcept {
    const double minX = static_cast<double>(bbox[BOXLEFT]) * kInvFrac;
    const double maxX = static_cast<double>(bbox[BOXRIGHT]) * kInvFrac;
    const double minY = static_cast<double>(bbox[BOXBOTTOM]) * kInvFrac;
    const double maxY = static_cast<double>(bbox[BOXTOP]) * kInvFrac;

    // Never cull if camera is inside or within 64 units of bbox.
    if (s_camX >= minX - 64.0 && s_camX <= maxX + 64.0 &&
        s_camY >= minY - 64.0 && s_camY <= maxY + 64.0) {
        return true;
    }

    const double cxArr[4] = { minX, maxX, maxX, minX };
    const double cyArr[4] = { minY, minY, maxY, maxY };

    bool allBehind = true;
    bool allLeft = true;
    bool allRight = true;

    for (int i = 0; i < 4; ++i) {
        const double dx = cxArr[i] - s_camX;
        const double dy = cyArr[i] - s_camY;
        const double vx = dx * s_camSin - dy * s_camCos;
        const double depth = dx * s_camCos + dy * s_camSin;

        if (depth >= -16.0) allBehind = false;
        const double lim = 1.65 * std::max(depth, 1.0) + 32.0;
        if (vx >= -lim) allLeft = false;
        if (vx <= lim) allRight = false;
    }

    return !(allBehind || allLeft || allRight);
}

void EmitWallQuadsForSeg(const seg_t* seg) {
    if (!seg || !seg->v1 || !seg->v2 || !seg->sidedef || !seg->linedef || !seg->frontsector) {
        return;
    }

    const side_t* sd = seg->sidedef;
    line_t* ld = seg->linedef;
    const sector_t* fs = seg->frontsector;
    const sector_t* bs = (seg->backsector && seg->backsector != s_nullSec) ? seg->backsector : nullptr;

    // Mark visible for DOOM automap.
    ld->flags |= ML_MAPPED;

    const float dx = FixedToFloat(seg->v2->x - seg->v1->x);
    const float dy = FixedToFloat(seg->v2->y - seg->v1->y);
    const float segLen = std::hypot(dx, dy);
    if (segLen < 1e-4f) return;

    const float x1 = FixedToFloat(seg->v1->x);
    const float z1 = -FixedToFloat(seg->v1->y);
    const float x2 = FixedToFloat(seg->v2->x);
    const float z2 = -FixedToFloat(seg->v2->y);

    // GL TBN: T along seg (+U), B pointing UP (-V, matching GLTextures normal map), N toward front side.
    const float invLen = 1.0f / segLen;
    const float tx = dx * invLen;
    const float tz = -dy * invLen;
    const float nx = dy * invLen;
    const float nz = dx * invLen;
    constexpr float bx = 0.0f, by = 1.0f, bz = 0.0f;

    float fakeContrast = 0.0f;
    if (seg->v1->y == seg->v2->y) fakeContrast = -16.0f / 255.0f;
    else if (seg->v1->x == seg->v2->x) fakeContrast = 16.0f / 255.0f;

    const float sectorLight = ClampFloat(static_cast<float>(fs->lightlevel) / 255.0f, 0.0f, 1.0f);
    const float uOff = FixedToFloat(sd->textureoffset + seg->offset);
    const float rowOff = FixedToFloat(sd->rowoffset);
    const float fFloor = FixedToFloat(fs->floorheight);
    const float fCeil = FixedToFloat(fs->ceilingheight);

    auto emitOpaque = [&](short rawTex, float yBot, float yTop, float vTopAnchor) {
        if (rawTex <= 0 || rawTex >= numtextures || yTop <= yBot) return;
        const int texNum = texturetranslation ? texturetranslation[rawTex] : rawTex;
        const GLTextureEntry* tex = GLTextures_GetWall(texNum, false);
        if (!tex || tex->albedo == 0) return;
        const float origW = (tex->origWidth > 0) ? static_cast<float>(tex->origWidth) : 64.0f;
        const float origH = (tex->origHeight > 0) ? static_cast<float>(tex->origHeight) : 128.0f;
        const float u1 = uOff / origW;
        const float u2 = (uOff + segLen) / origW;
        const float vTop = (vTopAnchor - yTop) / origH;
        const float vBot = (vTopAnchor - yBot) / origH;

        const uint32_t first = static_cast<uint32_t>(s_wallVerts.size());
        PushQuad(s_wallVerts, x1, z1, x2, z2, yBot, yTop, u1, u2, vBot, vTop, nx, 0.0f, nz, tx, 0.0f, tz, bx, by, bz);
        s_opaqueWalls.push_back(WallBatch{ first, tex, sectorLight, fakeContrast });
    };

    if (!bs) {
        // One-sided solid wall.
        if (sd->midtexture > 0 && sd->midtexture < numtextures) {
            float vAnchor = (ld->flags & ML_DONTPEGBOTTOM)
                ? (fFloor + FixedToFloat(textureheight[sd->midtexture]) + rowOff)
                : (fCeil + rowOff);
            emitOpaque(sd->midtexture, fFloor, fCeil, vAnchor);
        }
        return;
    }

    const float bFloor = FixedToFloat(bs->floorheight);
    const float bCeil = FixedToFloat(bs->ceilingheight);

    // Upper wall (or sky portal between two sky sectors).
    if (fCeil > bCeil) {
        if (fs->ceilingpic == skyflatnum && bs->ceilingpic == skyflatnum) {
            const uint32_t first = static_cast<uint32_t>(s_skyWallVerts.size());
            PushQuad(s_skyWallVerts, x1, z1, x2, z2, bCeil, fCeil, 0.0f, 1.0f, 1.0f, 0.0f,
                     nx, 0.0f, nz, tx, 0.0f, tz, bx, by, bz);
            s_skyWallBatches.push_back(SkyWallBatch{ first });
        } else if (sd->toptexture > 0 && sd->toptexture < numtextures) {
            float vAnchor = (ld->flags & ML_DONTPEGTOP)
                ? (fCeil + rowOff)
                : (bCeil + FixedToFloat(textureheight[sd->toptexture]) + rowOff);
            emitOpaque(sd->toptexture, bCeil, fCeil, vAnchor);
        }
    }

    // Lower wall.
    if (bFloor > fFloor && sd->bottomtexture > 0 && sd->bottomtexture < numtextures) {
        float vAnchor = (ld->flags & ML_DONTPEGBOTTOM)
            ? (fCeil + rowOff)
            : (bFloor + rowOff);
        emitOpaque(sd->bottomtexture, fFloor, bFloor, vAnchor);
    }

    // Two-sided masked midtexture (non-tiling vertically, clamped & alpha-tested).
    if (sd->midtexture > 0 && sd->midtexture < numtextures) {
        const float openTop = std::min(fCeil, bCeil);
        const float openBot = std::max(fFloor, bFloor);
        if (openTop > openBot) {
            const int texNum = texturetranslation ? texturetranslation[sd->midtexture] : sd->midtexture;
            const GLTextureEntry* tex = GLTextures_GetWall(texNum, true);
            if (tex && tex->albedo != 0) {
                const float origW = (tex->origWidth > 0) ? static_cast<float>(tex->origWidth) : 64.0f;
                const float origH = (tex->origHeight > 0) ? static_cast<float>(tex->origHeight) : 128.0f;

                float quadBot = 0.0f;
                float quadTop = 0.0f;
                if (ld->flags & ML_DONTPEGBOTTOM) {
                    quadBot = openBot + rowOff;
                    quadTop = quadBot + origH;
                } else {
                    quadTop = openTop + rowOff;
                    quadBot = quadTop - origH;
                }

                const float visBot = std::max(quadBot, openBot);
                const float visTop = std::min(quadTop, openTop);
                if (visTop > visBot) {
                    const float u1 = uOff / origW;
                    const float u2 = (uOff + segLen) / origW;
                    const float vTop = (quadTop - visTop) / origH;
                    const float vBot = (quadTop - visBot) / origH;

                    const uint32_t first = static_cast<uint32_t>(s_wallVerts.size());
                    PushQuad(s_wallVerts, x1, z1, x2, z2, visBot, visTop, u1, u2, vBot, vTop,
                             nx, 0.0f, nz, tx, 0.0f, tz, bx, by, bz);

                    const float midX = 0.5f * (x1 + x2) - static_cast<float>(s_camX);
                    const float midZ = 0.5f * (z1 + z2) - static_cast<float>(s_camGlZ);
                    TransparentItem item;
                    item.isWall = true;
                    item.distSq = midX * midX + midZ * midZ;
                    item.tex = tex;
                    item.sectorLight = sectorLight;
                    item.wallFirstVertex = first;
                    item.fakeContrast = fakeContrast;
                    s_transparentItems.push_back(item);
                }
            }
        }
    }
}

void VisitSubsector(int ssIdx) {
    if (ssIdx < 0 || ssIdx >= numsubsectors || !subsectors) return;
    const subsector_t& ss = subsectors[ssIdx];
    if (!ss.sector || ss.sector == s_nullSec || ss.sector < sectors || ss.sector >= sectors + numsectors) {
        return;
    }

    const int secIdx = static_cast<int>(ss.sector - sectors);
    if (s_sectorVisFrame[static_cast<size_t>(secIdx)] != s_frameGen) {
        s_sectorVisFrame[static_cast<size_t>(secIdx)] = s_frameGen;
        s_visibleSectors.push_back(secIdx);
    }

    const int startSeg = ss.firstline;
    const int endSeg = startSeg + ss.numlines;
    for (int i = startSeg; i < endSeg; ++i) {
        if (i < 0 || i >= numsegs) continue;
        if (s_segVisFrame[static_cast<size_t>(i)] != s_frameGen) {
            s_segVisFrame[static_cast<size_t>(i)] = s_frameGen;
            EmitWallQuadsForSeg(&segs[i]);
        }
    }
}

void TraverseBSP(int nodenum) {
    if (nodenum & NF_SUBSECTOR) {
        VisitSubsector(nodenum & ~NF_SUBSECTOR);
        return;
    }
    if (nodenum < 0 || nodenum >= numnodes || !nodes) return;

    node_t* node = &nodes[nodenum];
    const int side = R_PointOnSide(viewx, viewy, node);

    // Front-to-back traversal.
    TraverseBSP(node->children[side]);
    if (BBoxMayBeVisible(node->bbox[side ^ 1])) {
        TraverseBSP(node->children[side ^ 1]);
    }
}

bool GetDynamicLightForMobj(const mobj_t* mo, float outColor[3], float& outRadius, float& outIntensity) {
    // Check projectiles & explicit types first.
    switch (mo->type) {
        case MT_TROOPSHOT:
            outColor[0] = 1.0f; outColor[1] = 0.45f; outColor[2] = 0.10f;
            outRadius = 190.0f; outIntensity = 1.4f;
            return true;
        case MT_HEADSHOT:
            outColor[0] = 1.0f; outColor[1] = 0.25f; outColor[2] = 0.45f;
            outRadius = 200.0f; outIntensity = 1.5f;
            return true;
        case MT_BRUISERSHOT:
            outColor[0] = 0.25f; outColor[1] = 1.0f; outColor[2] = 0.30f;
            outRadius = 210.0f; outIntensity = 1.6f;
            return true;
        case MT_FATSHOT:
            outColor[0] = 1.0f; outColor[1] = 0.50f; outColor[2] = 0.12f;
            outRadius = 210.0f; outIntensity = 1.6f;
            return true;
        case MT_ARACHPLAZ:
            outColor[0] = 0.65f; outColor[1] = 1.0f; outColor[2] = 0.25f;
            outRadius = 190.0f; outIntensity = 1.4f;
            return true;
        case MT_ROCKET:
            if (mo->flags & MF_MISSILE) {
                outColor[0] = 1.0f; outColor[1] = 0.55f; outColor[2] = 0.15f;
                outRadius = 250.0f; outIntensity = 1.9f;
            } else {
                // Rocket explosion
                outColor[0] = 1.0f; outColor[1] = 0.52f; outColor[2] = 0.12f;
                outRadius = 300.0f; outIntensity = 2.6f;
            }
            return true;
        case MT_PLASMA:
            outColor[0] = 0.25f; outColor[1] = 0.65f; outColor[2] = 1.0f;
            outRadius = 210.0f; outIntensity = 1.7f;
            return true;
        case MT_BFG:
            outColor[0] = 0.20f; outColor[1] = 1.0f; outColor[2] = 0.35f;
            outRadius = 320.0f; outIntensity = 2.4f;
            return true;
        case MT_EXTRABFG:
            outColor[0] = 0.20f; outColor[1] = 1.0f; outColor[2] = 0.35f;
            outRadius = 340.0f; outIntensity = 2.2f;
            return true;
        case MT_FIRE:
        case MT_SPAWNFIRE:
            outColor[0] = 1.0f; outColor[1] = 0.48f; outColor[2] = 0.12f;
            outRadius = 220.0f; outIntensity = 1.6f;
            return true;
        case MT_TFOG:
            outColor[0] = 0.30f; outColor[1] = 1.0f; outColor[2] = 0.40f;
            outRadius = 240.0f; outIntensity = 1.8f;
            return true;
        case MT_IFOG:
            outColor[0] = 0.35f; outColor[1] = 1.0f; outColor[2] = 0.65f;
            outRadius = 160.0f; outIntensity = 1.1f;
            return true;
        case MT_BARREL:
            if (mo->sprite == SPR_BEXP) {
                outColor[0] = 1.0f; outColor[1] = 0.55f; outColor[2] = 0.15f;
                outRadius = 290.0f; outIntensity = 2.5f;
            } else {
                outColor[0] = 0.25f; outColor[1] = 0.95f; outColor[2] = 0.25f;
                outRadius = 120.0f; outIntensity = 0.65f;
            }
            return true;
        default:
            break;
    }

    // Decorations, lamps, torches, candles, and glowing pickups by sprite enum.
    switch (mo->sprite) {
        case SPR_TLMP:
        case SPR_TLP2:
        case SPR_COLU:
            outColor[0] = 0.95f; outColor[1] = 0.92f; outColor[2] = 0.80f;
            outRadius = 240.0f; outIntensity = 1.15f;
            return true;
        case SPR_TRED:
        case SPR_SMRT:
            outColor[0] = 1.0f; outColor[1] = 0.30f; outColor[2] = 0.15f;
            outRadius = 220.0f; outIntensity = 1.35f;
            return true;
        case SPR_TGRN:
        case SPR_SMGT:
            outColor[0] = 0.25f; outColor[1] = 1.0f; outColor[2] = 0.30f;
            outRadius = 220.0f; outIntensity = 1.35f;
            return true;
        case SPR_TBLU:
        case SPR_SMBT:
            outColor[0] = 0.25f; outColor[1] = 0.55f; outColor[2] = 1.0f;
            outRadius = 220.0f; outIntensity = 1.35f;
            return true;
        case SPR_CAND:
        case SPR_CBRA:
            outColor[0] = 1.0f; outColor[1] = 0.68f; outColor[2] = 0.28f;
            outRadius = 150.0f; outIntensity = 0.85f;
            return true;
        case SPR_FCAN:
            outColor[0] = 1.0f; outColor[1] = 0.48f; outColor[2] = 0.12f;
            outRadius = 200.0f; outIntensity = 1.25f;
            return true;
        case SPR_CEYE:
            outColor[0] = 0.30f; outColor[1] = 1.0f; outColor[2] = 0.40f;
            outRadius = 140.0f; outIntensity = 0.75f;
            return true;
        case SPR_FSKU:
            outColor[0] = 1.0f; outColor[1] = 0.50f; outColor[2] = 0.18f;
            outRadius = 180.0f; outIntensity = 1.0f;
            return true;
        case SPR_BEXP:
            outColor[0] = 1.0f; outColor[1] = 0.55f; outColor[2] = 0.15f;
            outRadius = 290.0f; outIntensity = 2.5f;
            return true;
        case SPR_BON1:
        case SPR_BKEY:
        case SPR_BSKU:
        case SPR_ARM2:
            outColor[0] = 0.25f; outColor[1] = 0.55f; outColor[2] = 1.0f;
            outRadius = 120.0f; outIntensity = 0.60f;
            return true;
        case SPR_BON2:
        case SPR_ARM1:
            outColor[0] = 0.25f; outColor[1] = 0.95f; outColor[2] = 0.40f;
            outRadius = 120.0f; outIntensity = 0.55f;
            return true;
        case SPR_SOUL:
            outColor[0] = 0.25f; outColor[1] = 0.60f; outColor[2] = 1.0f;
            outRadius = 170.0f; outIntensity = 0.95f;
            return true;
        case SPR_MEGA:
            outColor[0] = 1.0f; outColor[1] = 0.85f; outColor[2] = 0.45f;
            outRadius = 170.0f; outIntensity = 0.95f;
            return true;
        case SPR_PINV:
            outColor[0] = 0.30f; outColor[1] = 1.0f; outColor[2] = 0.45f;
            outRadius = 160.0f; outIntensity = 0.85f;
            return true;
        case SPR_PSTR:
        case SPR_RKEY:
        case SPR_RSKU:
            outColor[0] = 1.0f; outColor[1] = 0.24f; outColor[2] = 0.20f;
            outRadius = 125.0f; outIntensity = 0.65f;
            return true;
        case SPR_YKEY:
        case SPR_YSKU:
            outColor[0] = 1.0f; outColor[1] = 0.90f; outColor[2] = 0.25f;
            outRadius = 120.0f; outIntensity = 0.65f;
            return true;
        default:
            return false;
    }
}

void CollectSpritesAndLights(const player_t* player) {
    // Player muzzle flash light.
    if (player && player->extralight > 0) {
        LightCandidate lc;
        lc.x = static_cast<float>(s_camX) + s_fwdGlX * 18.0f;
        lc.y = static_cast<float>(s_camZ) - 6.0f;
        lc.z = static_cast<float>(s_camGlZ) + s_fwdGlZ * 18.0f;
        lc.radius = 260.0f;
        lc.r = 1.0f;
        lc.g = 0.78f;
        lc.b = 0.42f;
        lc.intensity = 0.9f * static_cast<float>(player->extralight);
        lc.score = lc.intensity / 64.0f + 10.0f; // Keep muzzle flash high priority
        s_lightCandidates.push_back(lc);
    }

    for (thinker_t* th = thinkercap.next; th && th != &thinkercap; th = th->next) {
        if (th->function.acp1 != reinterpret_cast<actionf_p1>(P_MobjThinker)) {
            continue;
        }
        const mobj_t* mo = reinterpret_cast<const mobj_t*>(th);
        if (!mo->subsector || !mo->subsector->sector || mo->subsector->sector == s_nullSec) {
            continue;
        }

        const double mx = static_cast<double>(mo->x) * kInvFrac;
        const double my = static_cast<double>(mo->y) * kInvFrac;
        const double mz = static_cast<double>(mo->z) * kInvFrac;
        const double dx = mx - s_camX;
        const double dy = my - s_camY;
        const double distSq = dx * dx + dy * dy;

        // Dynamic point light check within 900 map units.
        if (distSq < 900.0 * 900.0) {
            float col[3];
            float rad = 0.0f;
            float inten = 0.0f;
            if (GetDynamicLightForMobj(mo, col, rad, inten)) {
                const float dist = static_cast<float>(std::sqrt(distSq));
                const float lightY = static_cast<float>(mz) + std::max(8.0f, FixedToFloat(mo->height) * 0.5f);
                LightCandidate lc;
                lc.x = static_cast<float>(mx);
                lc.y = lightY;
                lc.z = static_cast<float>(-my);
                lc.radius = rad;
                lc.r = col[0];
                lc.g = col[1];
                lc.b = col[2];
                lc.intensity = inten;
                lc.score = inten / (dist + 64.0f);
                s_lightCandidates.push_back(lc);
            }
        }

        // Sprite emission (skip invisible / local player).
        if (mo->flags & MF_NOSECTOR) continue;
        if (player && mo == player->mo) continue;

        const sector_t* sec = mo->subsector->sector;
        if (sec < sectors || sec >= sectors + numsectors) continue;
        const int secIdx = static_cast<int>(sec - sectors);
        if (s_sectorVisFrame[static_cast<size_t>(secIdx)] != s_frameGen) {
            continue;
        }

        if (static_cast<unsigned int>(mo->sprite) >= static_cast<unsigned int>(numsprites)) continue;
        const spritedef_t* sprdef = &sprites[mo->sprite];
        const int frameIdx = mo->frame & FF_FRAMEMASK;
        if (frameIdx < 0 || frameIdx >= sprdef->numframes || !sprdef->spriteframes) continue;
        const spriteframe_t* sprframe = &sprdef->spriteframes[frameIdx];

        int lump = 0;
        bool flip = false;
        if (sprframe->rotate) {
            const angle_t ang = R_PointToAngle(mo->x, mo->y);
            const unsigned int rot = (ang - mo->angle + static_cast<unsigned int>(ANG45 / 2) * 9u) >> 29;
            lump = sprframe->lump[rot & 7u];
            flip = (sprframe->flip[rot & 7u] != 0);
        } else {
            lump = sprframe->lump[0];
            flip = (sprframe->flip[0] != 0);
        }

        if (lump < 0 || lump >= numspritelumps) continue;
        const GLTextureEntry* tex = GLTextures_GetSprite(lump);
        if (!tex || tex->albedo == 0) continue;

        const float w = (spritewidth && spritewidth[lump] > 0)
            ? FixedToFloat(spritewidth[lump])
            : static_cast<float>(tex->origWidth);
        const float h = static_cast<float>(tex->origHeight);
        const float leftOff = spriteoffset ? FixedToFloat(spriteoffset[lump]) : (0.5f * w);
        const float topOff = spritetopoffset ? FixedToFloat(spritetopoffset[lump]) : h;

        float yTop = static_cast<float>(mz) + topOff;
        float yBot = yTop - h;

        // Smart floor-clip lift: prevent grounded sprite feet from slicing into the floor.
        if (!(mo->flags & MF_SPAWNCEILING)) {
            const float floorZ = FixedToFloat(mo->floorz);
            if (yBot < floorZ && (floorZ - yBot) <= 12.0f) {
                const float lift = floorZ - yBot;
                yBot += lift;
                yTop += lift;
            }
        }

        const float centerX = static_cast<float>(mx);
        const float centerGlZ = static_cast<float>(-my);
        const float x1 = centerX - s_rightGlX * leftOff;
        const float z1 = centerGlZ - s_rightGlZ * leftOff;
        const float x2 = centerX + s_rightGlX * (w - leftOff);
        const float z2 = centerGlZ + s_rightGlZ * (w - leftOff);

        const float u1 = flip ? 1.0f : 0.0f;
        const float u2 = flip ? 0.0f : 1.0f;

        const uint32_t first = static_cast<uint32_t>(s_spriteVerts.size());
        PushSpriteQuad(s_spriteVerts, x1, yBot, z1, x2, yTop, z2, u1, u2, 1.0f, 0.0f);

        TransparentItem item;
        item.isWall = false;
        item.distSq = static_cast<float>(distSq);
        item.tex = tex;
        item.sectorLight = ClampFloat(static_cast<float>(sec->lightlevel) / 255.0f, 0.0f, 1.0f);
        item.spriteFirstVertex = first;
        item.fullbright = (fixedcolormap != nullptr || (mo->frame & FF_FULLBRIGHT) != 0) ? 1 : 0;
        item.translation = (mo->flags & MF_TRANSLATION) >> MF_TRANSSHIFT;
        item.fuzzMode = (mo->flags & MF_SHADOW) ? 1 : 0;
        s_transparentItems.push_back(item);
    }

    // Sort dynamic lights by perceptual priority and pack into UBO.
    if (s_lightCandidates.size() > static_cast<size_t>(GL_MAX_DYNAMIC_LIGHTS)) {
        std::partial_sort(s_lightCandidates.begin(),
                          s_lightCandidates.begin() + GL_MAX_DYNAMIC_LIGHTS,
                          s_lightCandidates.end(),
                          [](const LightCandidate& a, const LightCandidate& b) {
                              return a.score > b.score;
                          });
    }
    const int count = std::min(static_cast<int>(s_lightCandidates.size()), GL_MAX_DYNAMIC_LIGHTS);
    std::memset(&s_lightBlock, 0, sizeof(s_lightBlock));
    s_lightBlock.uLightMeta[0] = static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        const LightCandidate& lc = s_lightCandidates[static_cast<size_t>(i)];
        s_lightBlock.uLightPosRad[i][0] = lc.x;
        s_lightBlock.uLightPosRad[i][1] = lc.y;
        s_lightBlock.uLightPosRad[i][2] = lc.z;
        s_lightBlock.uLightPosRad[i][3] = lc.radius;
        s_lightBlock.uLightColInt[i][0] = lc.r;
        s_lightBlock.uLightColInt[i][1] = lc.g;
        s_lightBlock.uLightColInt[i][2] = lc.b;
        s_lightBlock.uLightColInt[i][3] = lc.intensity;
    }
}

void UploadDynamicBuffer(GLuint vbo, size_t& capBytes, const void* data, size_t bytes) {
    if (bytes == 0) return;
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    if (bytes > capBytes) {
        capBytes = std::max(bytes, capBytes * 2 + 4096);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(capBytes), nullptr, GL_DYNAMIC_DRAW);
    }
    glBufferSubData(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(bytes), data);
}

void BindPbrTextures(const GLTextureEntry* tex, const GLShaderWorldPbr& sh) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex->albedo);

    if (tex->hasNormal && tex->normal != 0) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex->normal);
        glUniform1i(sh.uHasNormalMap, 1);
    } else {
        glUniform1i(sh.uHasNormalMap, 0);
    }

    if (tex->hasOrm && tex->orm != 0) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, tex->orm);
        glUniform1i(sh.uHasOrmMap, 1);
    } else {
        glUniform1i(sh.uHasOrmMap, 0);
    }
}

void ResolveMsaaToResolveFbo() {
    if (!s_useMsaa || s_fboMsaa == 0 || s_fboResolve == 0) return;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fboMsaa);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_fboResolve);
    glBlitFramebuffer(0, 0, s_fboW, s_fboH, 0, 0, s_fboW, s_fboH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, s_fboMsaa);
}

void DrawPlayerPSprites(const player_t* player, const GLShaders* shaders, bool& resolvedForFuzz, float timeSec) {
    if (!player || !player->mo || !player->mo->subsector || !player->mo->subsector->sector) return;

    const float secLight = ClampFloat(static_cast<float>(player->mo->subsector->sector->lightlevel) / 255.0f, 0.0f, 1.0f);
    const float extraLight = static_cast<float>(player->extralight) * 0.12f;
    const bool invisFuzz = (player->powers[pw_invisibility] > 4 * 32) || ((player->powers[pw_invisibility] & 8) != 0);

    const float psprScale = static_cast<float>(scaledviewwidth) / 320.0f;
    const float vw = static_cast<float>(scaledviewwidth);
    const float vh = static_cast<float>(viewheight);
    if (vw <= 0.0f || vh <= 0.0f) return;

    static const float kIdentity[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1
    };

    const GLShaderSprite& sh = shaders->sprite;
    std::vector<SpriteVertex> psVerts;
    psVerts.reserve(12);

    struct PsDraw {
        uint32_t first;
        const GLTextureEntry* tex;
        int fullbright;
        int fuzz;
    };
    PsDraw draws[NUMPSPRITES];
    int drawCount = 0;

    for (int i = 0; i < NUMPSPRITES; ++i) {
        const pspdef_t* psp = &player->psprites[i];
        if (!psp->state) continue;
        if (static_cast<unsigned int>(psp->state->sprite) >= static_cast<unsigned int>(numsprites)) continue;
        const spritedef_t* sprdef = &sprites[psp->state->sprite];
        const int frameIdx = psp->state->frame & FF_FRAMEMASK;
        if (frameIdx < 0 || frameIdx >= sprdef->numframes || !sprdef->spriteframes) continue;

        const spriteframe_t* sprframe = &sprdef->spriteframes[frameIdx];
        const int lump = sprframe->lump[0];
        const bool flip = (sprframe->flip[0] != 0);
        if (lump < 0 || lump >= numspritelumps) continue;

        const GLTextureEntry* tex = GLTextures_GetSprite(lump);
        if (!tex || tex->albedo == 0) continue;

        const float w = (spritewidth && spritewidth[lump] > 0)
            ? FixedToFloat(spritewidth[lump])
            : static_cast<float>(tex->origWidth);
        const float h = static_cast<float>(tex->origHeight);
        const float leftOff = spriteoffset ? FixedToFloat(spriteoffset[lump]) : (0.5f * w);
        const float topOff = spritetopoffset ? FixedToFloat(spritetopoffset[lump]) : 0.0f;

        // Match R_DrawPSprite positioning exactly for every screenblocks size.
        const float sx1 = (vw * 0.5f) + (FixedToFloat(psp->sx) - 160.0f - leftOff) * psprScale;
        const float sx2 = sx1 + w * psprScale;
        const float syTop = (vh * 0.5f) - (kBaseYCenter - (FixedToFloat(psp->sy) - topOff)) * psprScale;
        const float syBot = syTop + h * psprScale;

        const float ndcX1 = (sx1 / vw) * 2.0f - 1.0f;
        const float ndcX2 = (sx2 / vw) * 2.0f - 1.0f;
        const float ndcYTop = 1.0f - (syTop / vh) * 2.0f;
        const float ndcYBot = 1.0f - (syBot / vh) * 2.0f;

        const float u1 = flip ? 1.0f : 0.0f;
        const float u2 = flip ? 0.0f : 1.0f;

        const uint32_t first = static_cast<uint32_t>(psVerts.size());
        PushSpriteQuad(psVerts, ndcX1, ndcYBot, 0.0f, ndcX2, ndcYTop, 0.0f, u1, u2, 1.0f, 0.0f);

        draws[drawCount++] = PsDraw{
            first,
            tex,
            (fixedcolormap != nullptr || (psp->state->frame & FF_FULLBRIGHT) != 0) ? 1 : 0,
            invisFuzz ? 1 : 0
        };
    }

    if (drawCount == 0) return;

    if (invisFuzz && s_useMsaa && !resolvedForFuzz) {
        ResolveMsaaToResolveFbo();
        resolvedForFuzz = true;
    }

    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glUseProgram(sh.prog);
    glUniformMatrix4fv(sh.uViewProj, 1, GL_FALSE, kIdentity);
    glUniform3f(sh.uCameraPos, 0.0f, 0.0f, 0.0f);
    glUniform1f(sh.uSectorLight, secLight);
    glUniform1f(sh.uExtraLight, extraLight);
    glUniform1i(sh.uTranslation, 0);
    glUniform1f(sh.uTime, timeSec);
    glUniform1f(sh.uAlphaCutoff, 0.05f);
    glUniform1f(sh.uLightScale, 0.0f);
    glUniform2f(sh.uInvScreenSize, 1.0f / static_cast<float>(s_fboW), 1.0f / static_cast<float>(s_fboH));

    glBindVertexArray(s_spriteVao);
    UploadDynamicBuffer(s_spriteVbo, s_spriteVboCapBytes, psVerts.data(), psVerts.size() * sizeof(SpriteVertex));

    for (int i = 0; i < drawCount; ++i) {
        const PsDraw& d = draws[i];
        glUniform1i(sh.uFullbright, d.fullbright);
        glUniform1i(sh.uFuzzMode, d.fuzz);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, d.tex->albedo);
        if (d.fuzz) {
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, s_texResolve);
        }
        glDrawArrays(GL_TRIANGLES, static_cast<GLint>(d.first), 6);
    }

    glBindVertexArray(0);
}

// ---------------------------------------------------------------------------
// Overlay upload & final compositing helper
// ---------------------------------------------------------------------------

void UploadOverlayTexture(bool forceOpaque) {
    if (s_overlayRgba.size() != static_cast<size_t>(kOverlayW * kOverlayH)) {
        s_overlayRgba.assign(static_cast<size_t>(kOverlayW * kOverlayH), 0u);
    }

    const int count = kOverlayW * kOverlayH;
    const byte* vid = I_VideoBuffer;
    const byte* mask = I_OverlayMask;

    if (!vid || !s_hasPalette) {
        std::fill(s_overlayRgba.begin(), s_overlayRgba.end(), 0u);
    } else if (forceOpaque || !mask) {
        const uint32_t alpha = forceOpaque ? 0xFF000000u : 0x00000000u;
        for (int i = 0; i < count; ++i) {
            s_overlayRgba[static_cast<size_t>(i)] = (s_rgbaPalette[vid[i]] & 0x00FFFFFFu) | alpha;
        }
    } else {
        for (int i = 0; i < count; ++i) {
            const uint8_t m = mask[i];
            if (m == 0) {
                s_overlayRgba[static_cast<size_t>(i)] = 0u;
            } else {
                // Support both 0/1 boolean masks and 0..255 alpha masks cleanly.
                const uint32_t a = (m == 1) ? 0xFFu : static_cast<uint32_t>(m);
                s_overlayRgba[static_cast<size_t>(i)] = (s_rgbaPalette[vid[i]] & 0x00FFFFFFu) | (a << 24);
            }
        }
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_texOverlay);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kOverlayW, kOverlayH, GL_RGBA, GL_UNSIGNED_BYTE, s_overlayRgba.data());
}

void DrawOverlayQuad(const GLShaders* shaders, bool applyPaletteEffects) {
    const GLShaderOverlay2d& sh = shaders->overlay2d;
    float tint[4];
    GetTintParams(s_paletteIdx, tint);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(sh.prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_texOverlay);
    glUniform2f(sh.uTexSize, static_cast<float>(kOverlayW), static_cast<float>(kOverlayH));
    glUniform1i(sh.uApplyPaletteEffects, applyPaletteEffects ? 1 : 0);
    glUniform4fv(sh.uTintColor, 1, tint);
    glUniform1i(sh.uInvuln, (applyPaletteEffects && s_lastFrameInvuln) ? 1 : 0);
    glUniform1f(sh.uGamma, GetGammaValue());
    GLContext_DrawFullscreenQuad();
    glDisable(GL_BLEND);
}

void CompositeCurrentFrameTo(GLuint targetFbo, const GLShaders* shaders) {
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);

    if (s_sceneRenderedThisFrame) {
        // 1. Bright-pass bloom extraction (full-res s_texResolve -> half-res s_fboBloomA)
        glDisable(GL_BLEND);
        glBindFramebuffer(GL_FRAMEBUFFER, s_fboBloomA);
        glViewport(0, 0, s_bloomW, s_bloomH);
        glUseProgram(shaders->bloomExtract.prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_texResolve);
        glUniform1f(shaders->bloomExtract.uThreshold, kBloomThreshold);
        GLContext_DrawFullscreenQuad();

        // 2. Separable 9-tap Gaussian blur (H: A -> B, V: B -> A)
        const float invBw = 1.0f / static_cast<float>(s_bloomW);
        const float invBh = 1.0f / static_cast<float>(s_bloomH);
        glUseProgram(shaders->bloomBlur.prog);

        glBindFramebuffer(GL_FRAMEBUFFER, s_fboBloomB);
        glBindTexture(GL_TEXTURE_2D, s_texBloomA);
        glUniform2f(shaders->bloomBlur.uDirection, invBw, 0.0f);
        GLContext_DrawFullscreenQuad();

        glBindFramebuffer(GL_FRAMEBUFFER, s_fboBloomA);
        glBindTexture(GL_TEXTURE_2D, s_texBloomB);
        glUniform2f(shaders->bloomBlur.uDirection, 0.0f, invBh);
        GLContext_DrawFullscreenQuad();

        // 3. Post-process scene + bloom into targetFbo
        float tint[4];
        GetTintParams(s_paletteIdx, tint);

        glBindFramebuffer(GL_FRAMEBUFFER, targetFbo);
        glViewport(0, 0, s_fboW, s_fboH);
        glUseProgram(shaders->postProcess.prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_texResolve);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, s_texBloomA);
        glUniform1f(shaders->postProcess.uBloomStrength, kBloomStrength);
        glUniform4fv(shaders->postProcess.uTintColor, 1, tint);
        glUniform1i(shaders->postProcess.uInvuln, s_lastFrameInvuln ? 1 : 0);
        glUniform1f(shaders->postProcess.uGamma, GetGammaValue());
        GLContext_DrawFullscreenQuad();

        // 4. Composite masked 2D HUD/menu overlay over post-processed 3D scene
        UploadOverlayTexture(false);
        DrawOverlayQuad(shaders, false);
    } else {
        // Pure 2D screen (title, menu, intermission, finale, fullscreen automap)
        glBindFramebuffer(GL_FRAMEBUFFER, targetFbo);
        glViewport(0, 0, s_fboW, s_fboH);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        UploadOverlayTexture(true);
        DrawOverlayQuad(shaders, true);
    }
}

void BlitFboToDefault(GLuint srcFbo) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, srcFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(0, 0, s_fboW, s_fboH, 0, 0, s_fboW, s_fboH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

} // namespace

// ============================================================================
// Public gl_bridge.h implementation
// ============================================================================

extern "C" bool GL_IsActive(void) {
    return (g_upscaleMode == 3) && GL_IsContextReady();
}

extern "C" void GL_SetAssetConfig(void* assetManager, const char* externalTexpackDir) {
    GLTextures_SetAssetConfig(assetManager, externalTexpackDir);
}

extern "C" void GL_OnLevelLoaded(void) {
    const LevelCacheKey cur{ numtextures, firstflat, numflats, firstspritelump, numspritelumps };
    if (!s_hasWadKey || !(cur == s_wadKey)) {
        GLTextures_OnWadReset();
        s_wadKey = cur;
        s_hasWadKey = true;
    }

    s_levelGen++;
    s_sceneRenderedThisFrame = false;
    s_lastFrameInvuln = false;
    s_flatVboSourceId = 0;

    s_sectorVisFrame.clear();
    s_segVisFrame.clear();
    s_frameGen = 0;

    GLLevel_Rebuild();
}

extern "C" void GL_UpdatePalette(const uint32_t* rgba256, int paletteIdx, int gamma) {
    if (rgba256) {
        std::memcpy(s_rgbaPalette, rgba256, sizeof(s_rgbaPalette));
        s_hasPalette = true;
    }
    if (paletteIdx >= 0) {
        s_paletteIdx = paletteIdx;
    }
    s_gamma = gamma;
}

extern "C" void GL_SetPaletteIndex(int paletteIdx) {
    s_paletteIdx = paletteIdx;
}

extern "C" void GL_RenderPlayerView(void* player_ptr) {
    if (!GL_IsActive() || !player_ptr) return;

    int surfW = 0, surfH = 0;
    GLContext_GetSurfaceSize(&surfW, &surfH);
    if (surfW <= 0 || surfH <= 0) return;

    const GLShaders* shaders = GLShaders_Get();
    if (!shaders || !shaders->initialized) return;

    if (!CheckContextAndFBOs(surfW, surfH)) return;

    player_t* player = static_cast<player_t*>(player_ptr);
    if (!player->mo) return;

    R_SetupFrame(player);
    s_lastFrameInvuln = (player->fixedcolormap == 32);

    EnsureFlatPbrVbo();

    // Compute exact viewport mapping inside surfW x surfH.
    const int vpX = static_cast<int>(std::lround(static_cast<double>(viewwindowx) / 320.0 * surfW));
    const int vpW = static_cast<int>(std::lround(static_cast<double>(scaledviewwidth) / 320.0 * surfW));
    const int vpH = static_cast<int>(std::lround(static_cast<double>(viewheight) / 200.0 * surfH));
    const int vpY = surfH - static_cast<int>(std::lround(static_cast<double>(viewwindowy + viewheight) / 200.0 * surfH));
    if (vpW <= 0 || vpH <= 0) return;

    // Preserve aspect ratio with 90° horizontal FOV (projX = 1.0f).
    const float projX = 1.0f;
    const float projY = static_cast<float>(vpW) / static_cast<float>(vpH);

    // Camera state.
    s_camX = static_cast<double>(viewx) * kInvFrac;
    s_camY = static_cast<double>(viewy) * kInvFrac;
    s_camZ = static_cast<double>(viewz) * kInvFrac;
    s_camGlZ = -s_camY;
    s_camAngleRad = static_cast<double>(viewangle) * kBamToRad;
    s_camCos = std::cos(s_camAngleRad);
    s_camSin = std::sin(s_camAngleRad);
    s_fwdGlX = static_cast<float>(s_camCos);
    s_fwdGlZ = static_cast<float>(-s_camSin);
    s_rightGlX = static_cast<float>(s_camSin);
    s_rightGlZ = static_cast<float>(s_camCos);
    s_nullSec = GetSectorAtNullAddress();

    BuildViewProj(projX, projY, s_viewProj);

    // Advance visibility generation counters.
    s_frameGen++;
    if (s_frameGen == 0) {
        s_frameGen = 1;
        std::fill(s_sectorVisFrame.begin(), s_sectorVisFrame.end(), 0u);
        std::fill(s_segVisFrame.begin(), s_segVisFrame.end(), 0u);
    }
    if (static_cast<int>(s_sectorVisFrame.size()) < numsectors) {
        s_sectorVisFrame.assign(static_cast<size_t>(std::max(0, numsectors)), 0u);
    }
    if (static_cast<int>(s_segVisFrame.size()) < numsegs) {
        s_segVisFrame.assign(static_cast<size_t>(std::max(0, numsegs)), 0u);
    }

    s_visibleSectors.clear();
    s_wallVerts.clear();
    s_opaqueWalls.clear();
    s_skyWallVerts.clear();
    s_skyWallBatches.clear();
    s_skyFloorSectors.clear();
    s_skyCeilSectors.clear();
    s_flatBatches.clear();
    s_spriteVerts.clear();
    s_transparentItems.clear();
    s_lightCandidates.clear();

    // BSP visibility traversal.
    if (numnodes > 0) {
        TraverseBSP(numnodes - 1);
    } else if (numsubsectors > 0) {
        VisitSubsector(0);
    }

    // Classify visible sector floors and ceilings.
    for (int secIdx : s_visibleSectors) {
        const sector_t& sec = sectors[secIdx];
        const float secLight = ClampFloat(static_cast<float>(sec.lightlevel) / 255.0f, 0.0f, 1.0f);

        if (sec.floorheight < viewz) {
            if (sec.floorpic == skyflatnum) {
                s_skyFloorSectors.push_back(secIdx);
            } else if (sec.floorpic >= 0 && sec.floorpic < numflats) {
                const int flatNum = flattranslation ? flattranslation[sec.floorpic] : sec.floorpic;
                const GLTextureEntry* tex = GLTextures_GetFlat(flatNum);
                if (tex && tex->albedo != 0) {
                    s_flatBatches.push_back(FlatBatch{ secIdx, tex, FixedToFloat(sec.floorheight), secLight, 1.0f });
                }
            }
        }

        if (sec.ceilingpic == skyflatnum) {
            s_skyCeilSectors.push_back(secIdx);
        } else if (sec.ceilingheight > viewz && sec.ceilingpic >= 0 && sec.ceilingpic < numflats) {
            const int flatNum = flattranslation ? flattranslation[sec.ceilingpic] : sec.ceilingpic;
            const GLTextureEntry* tex = GLTextures_GetFlat(flatNum);
            if (tex && tex->albedo != 0) {
                s_flatBatches.push_back(FlatBatch{ secIdx, tex, FixedToFloat(sec.ceilingheight), secLight, -1.0f });
            }
        }
    }

    // Collect world sprites & dynamic point lights.
    CollectSpritesAndLights(player);

    // Sort opaque walls & flats by texture albedo to reduce GL texture binds.
    std::sort(s_opaqueWalls.begin(), s_opaqueWalls.end(),
              [](const WallBatch& a, const WallBatch& b) { return a.tex->albedo < b.tex->albedo; });
    std::sort(s_flatBatches.begin(), s_flatBatches.end(),
              [](const FlatBatch& a, const FlatBatch& b) { return a.tex->albedo < b.tex->albedo; });

    // Upload dynamic point-light UBO.
    glBindBuffer(GL_UNIFORM_BUFFER, s_lightUbo);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(GLLightBlock), &s_lightBlock);
    glBindBufferBase(GL_UNIFORM_BUFFER, GL_LIGHT_UBO_BINDING, s_lightUbo);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    // Bind scene target FBO (MSAA if available, otherwise resolve FBO directly).
    const GLuint sceneFbo = s_useMsaa ? s_fboMsaa : s_fboResolve;
    glBindFramebuffer(GL_FRAMEBUFFER, sceneFbo);
    glViewport(vpX, vpY, vpW, vpH);
    glEnable(GL_SCISSOR_TEST);
    glScissor(vpX, vpY, vpW, vpH);
    glDisable(GL_CULL_FACE);

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClearDepthf(1.0f);
    glClearStencil(0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    const float extraLight = (player->fixedcolormap != 0)
        ? 0.85f
        : (static_cast<float>(player->extralight) * 0.12f);
    const GLShaderWorldPbr& wp = shaders->worldPbr;

    // -----------------------------------------------------------------------
    // Pass 1: Opaque walls + sector flats
    // -----------------------------------------------------------------------
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);

    glUseProgram(wp.prog);
    glUniformMatrix4fv(wp.uViewProj, 1, GL_FALSE, s_viewProj);
    glUniform3f(wp.uCameraPos, static_cast<float>(s_camX), static_cast<float>(s_camZ), static_cast<float>(s_camGlZ));
    glUniform1f(wp.uExtraLight, extraLight);
    glUniform1f(wp.uFogScale, kFogScale);
    glUniform1i(wp.uAlphaTest, 0);

    // Opaque walls
    if (!s_opaqueWalls.empty()) {
        glBindVertexArray(s_wallVao);
        UploadDynamicBuffer(s_wallVbo, s_wallVboCapBytes, s_wallVerts.data(), s_wallVerts.size() * sizeof(WorldVertex));
        glUniform1i(wp.uUsePlaneHeight, 0);
        glUniform1f(wp.uPlaneHeight, 0.0f);
        glUniform1i(wp.uIsFlat, 0);
        glUniform1f(wp.uNormalFlip, 1.0f);

        const GLTextureEntry* lastTex = nullptr;
        for (const WallBatch& wb : s_opaqueWalls) {
            if (wb.tex != lastTex) {
                BindPbrTextures(wb.tex, wp);
                lastTex = wb.tex;
            }
            glUniform1f(wp.uSectorLight, wb.sectorLight);
            glUniform1f(wp.uFakeContrast, wb.fakeContrast);
            glDrawArrays(GL_TRIANGLES, static_cast<GLint>(wb.firstVertex), 6);
        }
    }

    // Sector flats (floors + ceilings)
    if (!s_flatBatches.empty() && s_flatVao != 0) {
        glBindVertexArray(s_flatVao);
        glUniform1i(wp.uUsePlaneHeight, 1);
        glUniform1i(wp.uIsFlat, 1);
        glUniform1f(wp.uFakeContrast, 0.0f);

        const GLTextureEntry* lastTex = nullptr;
        for (const FlatBatch& fb : s_flatBatches) {
            const GeomSectorMesh* mesh = GLLevel_GetSectorMesh(fb.sectorIdx);
            if (!mesh || mesh->vertexCount == 0) continue;
            if (fb.tex != lastTex) {
                BindPbrTextures(fb.tex, wp);
                lastTex = fb.tex;
            }
            glUniform1f(wp.uPlaneHeight, fb.planeHeight);
            glUniform1f(wp.uNormalFlip, fb.normalFlip);
            glUniform1f(wp.uSectorLight, fb.sectorLight);
            glDrawArrays(GL_TRIANGLES, static_cast<GLint>(mesh->firstVertex), static_cast<GLsizei>(mesh->vertexCount));
        }
    }

    // -----------------------------------------------------------------------
    // Pass 2: Stencil sky mask + panoramic cylindrical sky
    // -----------------------------------------------------------------------
    const bool hasSky = (!s_skyWallBatches.empty() || !s_skyFloorSectors.empty() || !s_skyCeilSectors.empty());
    if (hasSky && skytexture >= 0 && skytexture < numtextures) {
        const GLTextureEntry* skyTex = GLTextures_GetWall(skytexture, true);
        if (skyTex && skyTex->albedo != 0) {
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            glDepthMask(GL_TRUE);
            glEnable(GL_STENCIL_TEST);
            glStencilMask(0xFF);
            glStencilFunc(GL_ALWAYS, 1, 0xFF);
            glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);

            glUniform1i(wp.uIsFlat, 1);
            glUniform1f(wp.uNormalFlip, 1.0f);
            glUniform1i(wp.uHasNormalMap, 0);
            glUniform1i(wp.uHasOrmMap, 0);
            glUniform1i(wp.uAlphaTest, 0);

            // Sky ceilings & floors
            if (s_flatVao != 0 && (!s_skyCeilSectors.empty() || !s_skyFloorSectors.empty())) {
                glBindVertexArray(s_flatVao);
                glUniform1i(wp.uUsePlaneHeight, 1);
                for (int secIdx : s_skyCeilSectors) {
                    const GeomSectorMesh* mesh = GLLevel_GetSectorMesh(secIdx);
                    if (!mesh || mesh->vertexCount == 0) continue;
                    glUniform1f(wp.uPlaneHeight, FixedToFloat(sectors[secIdx].ceilingheight));
                    glDrawArrays(GL_TRIANGLES, static_cast<GLint>(mesh->firstVertex), static_cast<GLsizei>(mesh->vertexCount));
                }
                for (int secIdx : s_skyFloorSectors) {
                    const GeomSectorMesh* mesh = GLLevel_GetSectorMesh(secIdx);
                    if (!mesh || mesh->vertexCount == 0) continue;
                    glUniform1f(wp.uPlaneHeight, FixedToFloat(sectors[secIdx].floorheight));
                    glDrawArrays(GL_TRIANGLES, static_cast<GLint>(mesh->firstVertex), static_cast<GLsizei>(mesh->vertexCount));
                }
            }

            // Sky-portal upper quads
            if (!s_skyWallBatches.empty()) {
                glBindVertexArray(s_wallVao);
                UploadDynamicBuffer(s_wallVbo, s_wallVboCapBytes,
                                    s_skyWallVerts.data(), s_skyWallVerts.size() * sizeof(WorldVertex));
                glUniform1i(wp.uUsePlaneHeight, 0);
                glUniform1f(wp.uPlaneHeight, 0.0f);
                for (const SkyWallBatch& sb : s_skyWallBatches) {
                    glDrawArrays(GL_TRIANGLES, static_cast<GLint>(sb.firstVertex), 6);
                }
            }

            // Render panoramic sky only where stencil == 1.
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glStencilFunc(GL_EQUAL, 1, 0xFF);
            glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);

            const GLShaderSky& skySh = shaders->sky;
            glUseProgram(skySh.prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, skyTex->albedo);
            glUniform1f(skySh.uViewAngle, NormalizeAngleRad(s_camAngleRad));
            glUniform1f(skySh.uProjX, projX);
            glUniform1f(skySh.uProjY, projY);
            glUniform1f(skySh.uCenterYNorm, 0.0f);
            const float repeatX = (skyTex->width >= 1000)
                ? 1.0f
                : (1024.0f / static_cast<float>(skyTex->origWidth > 0 ? skyTex->origWidth : 256));
            glUniform1f(skySh.uSkyRepeatX, repeatX);
            glUniform1f(skySh.uSkyStretch, 0.72f);
            GLContext_DrawFullscreenQuad();

            glDisable(GL_STENCIL_TEST);
            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
        }
    }

    // -----------------------------------------------------------------------
    // Pass 3: Sorted masked midtextures & world sprites (back-to-front)
    // -----------------------------------------------------------------------
    bool resolvedForFuzz = false;
    const float timeSec = static_cast<float>(gametic) / 35.0f;

    if (!s_transparentItems.empty()) {
        std::sort(s_transparentItems.begin(), s_transparentItems.end(),
                  [](const TransparentItem& a, const TransparentItem& b) {
                      return a.distSq > b.distSq;
                  });

        bool anyFuzz = false;
        for (const TransparentItem& item : s_transparentItems) {
            if (!item.isWall && item.fuzzMode != 0) {
                anyFuzz = true;
                break;
            }
        }
        if (anyFuzz && s_useMsaa) {
            ResolveMsaaToResolveFbo();
            resolvedForFuzz = true;
        }

        // Re-upload wall vertices if not uploaded in Pass 1 or overwritten by sky portals.
        bool hasMaskedWall = false;
        for (const TransparentItem& item : s_transparentItems) {
            if (item.isWall) {
                hasMaskedWall = true;
                break;
            }
        }
        if (hasMaskedWall && !s_wallVerts.empty() &&
            (s_opaqueWalls.empty() || !s_skyWallBatches.empty())) {
            glBindVertexArray(s_wallVao);
            UploadDynamicBuffer(s_wallVbo, s_wallVboCapBytes,
                                s_wallVerts.data(), s_wallVerts.size() * sizeof(WorldVertex));
        }

        bool spriteVboUploaded = false;
        if (!s_spriteVerts.empty()) {
            glBindVertexArray(s_spriteVao);
            UploadDynamicBuffer(s_spriteVbo, s_spriteVboCapBytes,
                                s_spriteVerts.data(), s_spriteVerts.size() * sizeof(SpriteVertex));
            spriteVboUploaded = true;
        }

        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        int activePipe = -1; // 0 = wall, 1 = sprite
        for (const TransparentItem& item : s_transparentItems) {
            if (item.isWall) {
                if (activePipe != 0) {
                    glUseProgram(wp.prog);
                    glUniformMatrix4fv(wp.uViewProj, 1, GL_FALSE, s_viewProj);
                    glUniform3f(wp.uCameraPos, static_cast<float>(s_camX), static_cast<float>(s_camZ), static_cast<float>(s_camGlZ));
                    glUniform1f(wp.uExtraLight, extraLight);
                    glUniform1f(wp.uFogScale, kFogScale);
                    glUniform1i(wp.uUsePlaneHeight, 0);
                    glUniform1f(wp.uPlaneHeight, 0.0f);
                    glUniform1i(wp.uIsFlat, 0);
                    glUniform1f(wp.uNormalFlip, 1.0f);
                    glUniform1i(wp.uAlphaTest, 1);
                    glBindVertexArray(s_wallVao);
                    glDepthMask(GL_TRUE);
                    activePipe = 0;
                }
                BindPbrTextures(item.tex, wp);
                glUniform1f(wp.uSectorLight, item.sectorLight);
                glUniform1f(wp.uFakeContrast, item.fakeContrast);
                glDrawArrays(GL_TRIANGLES, static_cast<GLint>(item.wallFirstVertex), 6);
            } else if (spriteVboUploaded) {
                const GLShaderSprite& sp = shaders->sprite;
                if (activePipe != 1) {
                    glUseProgram(sp.prog);
                    glUniformMatrix4fv(sp.uViewProj, 1, GL_FALSE, s_viewProj);
                    glUniform3f(sp.uCameraPos, static_cast<float>(s_camX), static_cast<float>(s_camZ), static_cast<float>(s_camGlZ));
                    glUniform1f(sp.uExtraLight, extraLight);
                    glUniform1f(sp.uTime, timeSec);
                    glUniform1f(sp.uAlphaCutoff, 0.05f);
                    glUniform1f(sp.uLightScale, 1.0f);
                    glUniform2f(sp.uInvScreenSize, 1.0f / static_cast<float>(s_fboW), 1.0f / static_cast<float>(s_fboH));
                    glBindVertexArray(s_spriteVao);
                    glDepthMask(GL_FALSE);
                    activePipe = 1;
                }
                glUniform1f(sp.uSectorLight, item.sectorLight);
                glUniform1i(sp.uFullbright, item.fullbright);
                glUniform1i(sp.uTranslation, item.translation);
                glUniform1i(sp.uFuzzMode, item.fuzzMode);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, item.tex->albedo);
                if (item.fuzzMode != 0) {
                    glActiveTexture(GL_TEXTURE1);
                    glBindTexture(GL_TEXTURE_2D, s_texResolve);
                }
                glDrawArrays(GL_TRIANGLES, static_cast<GLint>(item.spriteFirstVertex), 6);
            }
        }
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // -----------------------------------------------------------------------
    // Pass 4: 2D player weapons (psprites) clipped to 3D viewport
    // -----------------------------------------------------------------------
    DrawPlayerPSprites(player, shaders, resolvedForFuzz, timeSec);

    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glBindVertexArray(0);

    // Final resolve MSAA -> s_fboResolve.
    ResolveMsaaToResolveFbo();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    s_sceneRenderedThisFrame = true;
}

extern "C" void GL_PresentFrame(void) {
    if (!GL_HasWindow()) {
        s_sceneRenderedThisFrame = false;
        s_wipeActiveThisFrame = false;
        return;
    }

    int surfW = 0, surfH = 0;
    GLContext_GetSurfaceSize(&surfW, &surfH);
    if (surfW <= 0 || surfH <= 0) {
        s_sceneRenderedThisFrame = false;
        s_wipeActiveThisFrame = false;
        return;
    }

    const GLShaders* shaders = GLShaders_Get();
    if (!shaders || !shaders->initialized || !CheckContextAndFBOs(surfW, surfH)) {
        s_sceneRenderedThisFrame = false;
        s_wipeActiveThisFrame = false;
        return;
    }

    if (s_wipeActiveThisFrame) {
        // Composite M_Drawer overlay drawn on top of the active wipe frame in s_fboLastFrame.
        if (menuactive) {
            glBindFramebuffer(GL_FRAMEBUFFER, s_fboLastFrame);
            glViewport(0, 0, s_fboW, s_fboH);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_STENCIL_TEST);
            glDisable(GL_SCISSOR_TEST);
            UploadOverlayTexture(false);
            DrawOverlayQuad(shaders, false);
        }
        s_wipeActiveThisFrame = false;
    } else {
        const bool wasScene = s_sceneRenderedThisFrame;
        CompositeCurrentFrameTo(s_fboLastFrame, shaders);
        s_sceneRenderedThisFrame = false;
        if (!wasScene) {
            s_lastFrameInvuln = false;
        }
        s_lastFrameValid = true;
    }

    BlitFboToDefault(s_fboLastFrame);
    GL_SwapBuffers();
}

// ---------------------------------------------------------------------------
// Native-HD GPU column melt wipe
// ---------------------------------------------------------------------------

extern "C" bool GL_WipeStartScreen(void) {
    if (!GL_IsActive()) return false;

    int surfW = 0, surfH = 0;
    GLContext_GetSurfaceSize(&surfW, &surfH);
    if (surfW <= 0 || surfH <= 0) return false;
    if (!CheckContextAndFBOs(surfW, surfH) || !EnsureWipeTextures()) return false;

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_texWipeStart);
    if (s_lastFrameValid && s_fboLastFrame != 0) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fboLastFrame);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, s_fboW, s_fboH);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    } else {
        std::vector<uint32_t> black(static_cast<size_t>(s_fboW * s_fboH), 0xFF000000u);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, s_fboW, s_fboH, GL_RGBA, GL_UNSIGNED_BYTE, black.data());
    }

    s_wipeStartValid = true;
    s_wipeEndValid = false;
    s_wipeActiveThisFrame = false;
    return true;
}

extern "C" bool GL_WipeEndScreen(void) {
    if (!GL_IsActive() || !s_wipeStartValid) return false;

    const GLShaders* shaders = GLShaders_Get();
    if (!shaders || !shaders->initialized) return false;

    int surfW = 0, surfH = 0;
    GLContext_GetSurfaceSize(&surfW, &surfH);
    if (surfW <= 0 || surfH <= 0) return false;
    if (!CheckContextAndFBOs(surfW, surfH) || !EnsureWipeTextures()) return false;

    CompositeCurrentFrameTo(s_fboWipeEnd, shaders);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_sceneRenderedThisFrame = false;
    s_wipeEndValid = true;
    return true;
}

extern "C" bool GL_WipeRender(const int* yOffsets160, int numCols) {
    if (!GL_IsActive() || !s_wipeStartValid || !s_wipeEndValid || !yOffsets160) return false;

    const GLShaders* shaders = GLShaders_Get();
    if (!shaders || !shaders->initialized) return false;
    if (s_fboLastFrame == 0 || s_texWipeStart == 0 || s_texWipeEnd == 0) return false;

    float meltY[160];
    const int srcCols = (numCols > 0) ? numCols : 160;
    for (int i = 0; i < 160; ++i) {
        const int srcIdx = (srcCols == 160) ? i : (i * srcCols / 160);
        const int y = yOffsets160[std::min(srcIdx, srcCols - 1)];
        meltY[i] = ClampFloat(static_cast<float>(y) / 200.0f, 0.0f, 1.0f);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, s_fboLastFrame);
    glViewport(0, 0, s_fboW, s_fboH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);

    const GLShaderWipe& sh = shaders->wipe;
    glUseProgram(sh.prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_texWipeStart);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, s_texWipeEnd);
    glUniform1fv(sh.uMeltY, 160, meltY);
    GLContext_DrawFullscreenQuad();

    s_wipeActiveThisFrame = true;
    return true;
}

extern "C" void GL_WipeCancel(void) {
    s_wipeStartValid = false;
    s_wipeEndValid = false;
    s_wipeActiveThisFrame = false;
}
