#include "gl_level.h"

#include <android/log.h>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "gl_bridge.h"

extern "C" {
#include "r_state.h"
sector_t* GetSectorAtNullAddress(void);
}

#define LOG_TAG "DoomGLLevel"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace {

static_assert(sizeof(GeomVertex) == 16, "GeomVertex must be tightly packed float4 (16 bytes)");

LevelFlatGeometry g_cpuGeom;
GLuint g_vbo = 0;
uint32_t g_contextGen = 0;
bool g_dirty = false;

inline int resolveSectorIndex(const sector_t* sec, const sector_t* nullSec) noexcept {
    if (sec == nullptr || sec == nullSec || sectors == nullptr || numsectors <= 0) {
        return -1;
    }
    const sector_t* begin = sectors;
    const sector_t* end = sectors + numsectors;
    if (sec < begin || sec >= end) {
        return -1;
    }
    return static_cast<int>(sec - begin);
}

inline int resolveVertexIndex(const vertex_t* v) noexcept {
    if (v == nullptr || vertexes == nullptr || numvertexes <= 0) {
        return -1;
    }
    const vertex_t* begin = vertexes;
    const vertex_t* end = vertexes + numvertexes;
    if (v < begin || v >= end) {
        return -1;
    }
    return static_cast<int>(v - begin);
}

} // namespace

void GLLevel_Rebuild() {
    g_cpuGeom = LevelFlatGeometry{};
    g_dirty = true;

    if (sectors == nullptr || numsectors <= 0 ||
        vertexes == nullptr || numvertexes <= 0 ||
        lines == nullptr || numlines <= 0) {
        LOGW("GLLevel_Rebuild skipped: level arrays not initialized");
        if (GL_IsContextReady()) {
            GLLevel_EnsureUploaded();
        }
        return;
    }

    const sector_t* nullSec = GetSectorAtNullAddress();
    constexpr double kInvFracUnit = 1.0 / static_cast<double>(FRACUNIT);

    std::vector<GeomVec2> gVerts;
    gVerts.reserve(static_cast<std::size_t>(numvertexes));
    for (int i = 0; i < numvertexes; ++i) {
        gVerts.push_back(GeomVec2{
            static_cast<double>(vertexes[i].x) * kInvFracUnit,
            static_cast<double>(vertexes[i].y) * kInvFracUnit,
        });
    }

    std::vector<GeomLine> gLines;
    gLines.reserve(static_cast<std::size_t>(numlines));
    for (int i = 0; i < numlines; ++i) {
        const line_t& li = lines[i];
        const int v1 = resolveVertexIndex(li.v1);
        const int v2 = resolveVertexIndex(li.v2);
        if (v1 < 0 || v2 < 0) {
            continue;
        }
        gLines.push_back(GeomLine{
            v1,
            v2,
            resolveSectorIndex(li.frontsector, nullSec),
            resolveSectorIndex(li.backsector, nullSec),
        });
    }

    std::vector<GeomNode> gNodes;
    if (nodes != nullptr && numnodes > 0) {
        gNodes.reserve(static_cast<std::size_t>(numnodes));
        for (int i = 0; i < numnodes; ++i) {
            const node_t& n = nodes[i];
            gNodes.push_back(GeomNode{
                static_cast<double>(n.x) * kInvFracUnit,
                static_cast<double>(n.y) * kInvFracUnit,
                static_cast<double>(n.dx) * kInvFracUnit,
                static_cast<double>(n.dy) * kInvFracUnit,
                {static_cast<int>(n.children[0]), static_cast<int>(n.children[1])},
            });
        }
    }

    std::vector<GeomSubsector> gSubsectors;
    if (subsectors != nullptr && numsubsectors > 0) {
        gSubsectors.reserve(static_cast<std::size_t>(numsubsectors));
        for (int i = 0; i < numsubsectors; ++i) {
            const subsector_t& ss = subsectors[i];
            gSubsectors.push_back(GeomSubsector{
                resolveSectorIndex(ss.sector, nullSec),
                static_cast<int>(ss.firstline),
                static_cast<int>(ss.numlines),
            });
        }
    }

    std::vector<GeomSeg> gSegs;
    if (segs != nullptr && numsegs > 0) {
        gSegs.reserve(static_cast<std::size_t>(numsegs));
        for (int i = 0; i < numsegs; ++i) {
            const seg_t& sg = segs[i];
            gSegs.push_back(GeomSeg{
                resolveVertexIndex(sg.v1),
                resolveVertexIndex(sg.v2),
                resolveSectorIndex(sg.backsector, nullSec),
            });
        }
    }

    g_cpuGeom = BuildLevelFlatGeometry(gVerts, gLines, numsectors, gNodes, gSubsectors, gSegs);
    g_dirty = true;

    LOGI("Built flat geometry: %zu sectors, %zu vertices (%zu tris), %d BSP fallbacks",
         g_cpuGeom.sectors.size(),
         g_cpuGeom.vertices.size(),
         g_cpuGeom.vertices.size() / 3,
         g_cpuGeom.fallbackCount);

    if (GL_IsContextReady()) {
        GLLevel_EnsureUploaded();
    }
}

bool GLLevel_EnsureUploaded() {
    if (!GL_IsContextReady()) {
        return false;
    }

    const uint32_t currentGen = GL_GetContextGeneration();
    if (g_contextGen != currentGen) {
        // Previous context is gone; never glDeleteBuffers a handle from a dead context.
        g_vbo = 0;
        g_contextGen = currentGen;
        g_dirty = true;
    }

    if (!g_dirty) {
        return true;
    }

    if (g_cpuGeom.vertices.empty()) {
        if (g_vbo != 0) {
            glDeleteBuffers(1, &g_vbo);
            g_vbo = 0;
        }
        g_dirty = false;
        return true;
    }

    if (g_vbo == 0) {
        glGenBuffers(1, &g_vbo);
        if (g_vbo == 0) {
            LOGW("glGenBuffers failed for level flat VBO");
            return false;
        }
    }

    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glBufferData(
        GL_ARRAY_BUFFER,
        static_cast<GLsizeiptr>(g_cpuGeom.vertices.size() * sizeof(GeomVertex)),
        g_cpuGeom.vertices.data(),
        GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    g_dirty = false;
    return true;
}

void GLLevel_Shutdown() {
    if (g_vbo != 0 && GL_IsContextReady() && g_contextGen == GL_GetContextGeneration()) {
        glDeleteBuffers(1, &g_vbo);
    }
    g_vbo = 0;
    g_contextGen = 0;
    g_dirty = false;
    g_cpuGeom = LevelFlatGeometry{};
}

GLuint GLLevel_GetVBO() {
    return g_vbo;
}

const GeomSectorMesh* GLLevel_GetSectorMesh(int sectorIdx) {
    if (sectorIdx < 0 || static_cast<std::size_t>(sectorIdx) >= g_cpuGeom.sectors.size()) {
        return nullptr;
    }
    return &g_cpuGeom.sectors[static_cast<std::size_t>(sectorIdx)];
}

void GLLevel_GetStats(GLLevelStats* outStats) {
    if (outStats == nullptr) {
        return;
    }
    outStats->sectorCount = static_cast<uint32_t>(g_cpuGeom.sectors.size());
    outStats->vertexCount = static_cast<uint32_t>(g_cpuGeom.vertices.size());
    outStats->triangleCount = static_cast<uint32_t>(g_cpuGeom.vertices.size() / 3);
    outStats->fallbackCount = g_cpuGeom.fallbackCount;
    outStats->uploaded = (g_vbo != 0 && !g_dirty &&
                          GL_IsContextReady() &&
                          g_contextGen == GL_GetContextGeneration());
}
