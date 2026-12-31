#ifndef DOOM_GL_LEVEL_GEOM_H
#define DOOM_GL_LEVEL_GEOM_H

#include <cstdint>
#include <vector>

// Matches DOOM's NF_SUBSECTOR leaf flag on BSP node children.
constexpr int GEOM_NF_SUBSECTOR = 0x8000;

struct GeomVec2 {
    double x;
    double y;
};

struct GeomLine {
    int v1;
    int v2;
    int frontSector; // -1 if none
    int backSector;  // -1 if none (caller must guard GetSectorAtNullAddress)
};

struct GeomNode {
    double x;
    double y;
    double dx;
    double dy;
    int children[2]; // bit 15 (GEOM_NF_SUBSECTOR = 0x8000) flags a leaf subsector
};

struct GeomSubsector {
    int sector;
    int firstSeg;
    int numSegs;
};

struct GeomSeg {
    int v1;
    int v2;
    int backSector; // -1 for 1-sided
};

struct GeomVertex {
    float x;
    float z;
    float u;
    float v; // OpenGL world (x, z = -y), UV (x / 64.0f, -y / 64.0f)
};

struct GeomSectorMesh {
    uint32_t firstVertex;
    uint32_t vertexCount; // multiple of 3 (GL_TRIANGLES)
    bool usedBspFallback;
};

struct LevelFlatGeometry {
    std::vector<GeomVertex> vertices;
    std::vector<GeomSectorMesh> sectors;
    int fallbackCount = 0;
};

// Triangulate all sector floors/ceilings in pure C++17.
// Primary path: directed half-edge loop stitching + nesting classification + mapbox::earcut.
// Fallback path: double-precision BSP half-plane clipping (Sutherland-Hodgman) when a sector
// has unconsumed open edges or fails to emit triangles despite having incident edges.
// All emitted triangles use consistent upward-facing (+Y) CCW winding in OpenGL (x, z = -y).
LevelFlatGeometry BuildLevelFlatGeometry(
    const std::vector<GeomVec2>& verts,
    const std::vector<GeomLine>& lines,
    int numSectors,
    const std::vector<GeomNode>& nodes,
    const std::vector<GeomSubsector>& subsectors,
    const std::vector<GeomSeg>& segs);

#endif // DOOM_GL_LEVEL_GEOM_H
