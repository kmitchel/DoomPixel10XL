#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "gl_level_geom.h"

namespace {

struct LumpInfo {
    char name[9];
    uint32_t pos;
    uint32_t size;
};

template <typename T>
T ReadLE(const uint8_t* p) {
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return v;
}

bool LoadWad(const char* path, std::vector<uint8_t>& data, std::vector<LumpInfo>& lumps) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto sz = ifs.tellg();
    if (sz < 12) return false;
    data.resize(static_cast<size_t>(sz));
    ifs.seekg(0);
    if (!ifs.read(reinterpret_cast<char*>(data.data()), sz)) return false;

    if (std::memcmp(data.data(), "IWAD", 4) != 0 && std::memcmp(data.data(), "PWAD", 4) != 0) {
        return false;
    }
    uint32_t numLumps = ReadLE<uint32_t>(data.data() + 4);
    uint32_t dirOfs = ReadLE<uint32_t>(data.data() + 8);
    if (dirOfs + static_cast<uint64_t>(numLumps) * 16 > data.size()) return false;

    lumps.resize(numLumps);
    for (uint32_t i = 0; i < numLumps; ++i) {
        const uint8_t* e = data.data() + dirOfs + i * 16;
        lumps[i].pos = ReadLE<uint32_t>(e);
        lumps[i].size = ReadLE<uint32_t>(e + 4);
        std::memcpy(lumps[i].name, e + 8, 8);
        lumps[i].name[8] = '\0';
        for (int k = 0; k < 8; ++k) {
            if (lumps[i].name[k] == ' ') lumps[i].name[k] = '\0';
        }
    }
    return true;
}

int FindLump(const std::vector<LumpInfo>& lumps, const char* name, int start = 0) {
    for (size_t i = static_cast<size_t>(start); i < lumps.size(); ++i) {
        if (std::strcmp(lumps[i].name, name) == 0) return static_cast<int>(i);
    }
    return -1;
}

bool TestMap(const std::vector<uint8_t>& wad,
             const std::vector<LumpInfo>& lumps,
             const char* mapName) {
    int marker = FindLump(lumps, mapName);
    if (marker < 0) {
        std::fprintf(stderr, "Missing map lump %s\n", mapName);
        return false;
    }
    auto lumpAt = [&](const char* name) -> const LumpInfo* {
        for (int i = marker + 1; i < marker + 12 && i < static_cast<int>(lumps.size()); ++i) {
            if (std::strcmp(lumps[i].name, name) == 0) return &lumps[i];
        }
        return nullptr;
    };

    const LumpInfo* lVerts = lumpAt("VERTEXES");
    const LumpInfo* lLines = lumpAt("LINEDEFS");
    const LumpInfo* lSides = lumpAt("SIDEDEFS");
    const LumpInfo* lSectors = lumpAt("SECTORS");
    const LumpInfo* lSegs = lumpAt("SEGS");
    const LumpInfo* lSsec = lumpAt("SSECTORS");
    const LumpInfo* lNodes = lumpAt("NODES");
    if (!lVerts || !lLines || !lSides || !lSectors || !lSegs || !lSsec || !lNodes) {
        std::fprintf(stderr, "Incomplete map %s\n", mapName);
        return false;
    }

    int numVerts = static_cast<int>(lVerts->size / 4);
    std::vector<GeomVec2> verts(numVerts);
    for (int i = 0; i < numVerts; ++i) {
        const uint8_t* p = wad.data() + lVerts->pos + i * 4;
        verts[i].x = static_cast<double>(ReadLE<int16_t>(p));
        verts[i].y = static_cast<double>(ReadLE<int16_t>(p + 2));
    }

    int numSides = static_cast<int>(lSides->size / 30);
    std::vector<int> sideSector(numSides, -1);
    for (int i = 0; i < numSides; ++i) {
        const uint8_t* p = wad.data() + lSides->pos + i * 30;
        sideSector[i] = static_cast<int>(ReadLE<int16_t>(p + 28));
    }

    int numSectors = static_cast<int>(lSectors->size / 26);
    int numLines = static_cast<int>(lLines->size / 14);
    std::vector<GeomLine> lines(numLines);
    for (int i = 0; i < numLines; ++i) {
        const uint8_t* p = wad.data() + lLines->pos + i * 14;
        uint16_t v1 = ReadLE<uint16_t>(p);
        uint16_t v2 = ReadLE<uint16_t>(p + 2);
        int16_t s0 = ReadLE<int16_t>(p + 10);
        int16_t s1 = ReadLE<int16_t>(p + 12);
        lines[i].v1 = static_cast<int>(v1);
        lines[i].v2 = static_cast<int>(v2);
        lines[i].frontSector = (s0 >= 0 && s0 < numSides) ? sideSector[s0] : -1;
        lines[i].backSector = (s1 >= 0 && s1 < numSides) ? sideSector[s1] : -1;
    }

    int numSegs = static_cast<int>(lSegs->size / 12);
    std::vector<GeomSeg> segs(numSegs);
    std::vector<int> segFrontSector(numSegs, -1);
    for (int i = 0; i < numSegs; ++i) {
        const uint8_t* p = wad.data() + lSegs->pos + i * 12;
        uint16_t v1 = ReadLE<uint16_t>(p);
        uint16_t v2 = ReadLE<uint16_t>(p + 2);
        uint16_t ld = ReadLE<uint16_t>(p + 6);
        uint16_t side = ReadLE<uint16_t>(p + 8);
        segs[i].v1 = static_cast<int>(v1);
        segs[i].v2 = static_cast<int>(v2);
        if (ld < static_cast<uint16_t>(numLines)) {
            int fsec = (side == 0) ? lines[ld].frontSector : lines[ld].backSector;
            int bsec = (side == 0) ? lines[ld].backSector : lines[ld].frontSector;
            segFrontSector[i] = fsec;
            segs[i].backSector = bsec;
        } else {
            segs[i].backSector = -1;
        }
    }

    int numSsec = static_cast<int>(lSsec->size / 4);
    std::vector<GeomSubsector> subsectors(numSsec);
    for (int i = 0; i < numSsec; ++i) {
        const uint8_t* p = wad.data() + lSsec->pos + i * 4;
        uint16_t cnt = ReadLE<uint16_t>(p);
        uint16_t first = ReadLE<uint16_t>(p + 2);
        subsectors[i].numSegs = static_cast<int>(cnt);
        subsectors[i].firstSeg = static_cast<int>(first);
        subsectors[i].sector = (first < static_cast<uint16_t>(numSegs)) ? segFrontSector[first] : -1;
    }

    int numNodes = static_cast<int>(lNodes->size / 28);
    std::vector<GeomNode> nodes(numNodes);
    for (int i = 0; i < numNodes; ++i) {
        const uint8_t* p = wad.data() + lNodes->pos + i * 28;
        nodes[i].x = static_cast<double>(ReadLE<int16_t>(p));
        nodes[i].y = static_cast<double>(ReadLE<int16_t>(p + 2));
        nodes[i].dx = static_cast<double>(ReadLE<int16_t>(p + 4));
        nodes[i].dy = static_cast<double>(ReadLE<int16_t>(p + 6));
        nodes[i].children[0] = static_cast<int>(ReadLE<uint16_t>(p + 24));
        nodes[i].children[1] = static_cast<int>(ReadLE<uint16_t>(p + 26));
    }

    LevelFlatGeometry geom = BuildLevelFlatGeometry(verts, lines, numSectors, nodes, subsectors, segs);
    if (static_cast<int>(geom.sectors.size()) != numSectors) {
        std::fprintf(stderr, "%s: sector count mismatch %zu != %d\n", mapName, geom.sectors.size(), numSectors);
        return false;
    }

    for (size_t i = 0; i < geom.vertices.size(); ++i) {
        const auto& v = geom.vertices[i];
        if (!std::isfinite(v.x) || !std::isfinite(v.z) || !std::isfinite(v.u) || !std::isfinite(v.v)) {
            std::fprintf(stderr, "%s: non-finite vertex at %zu\n", mapName, i);
            return false;
        }
    }

    int emptySectors = 0;
    size_t totalTris = 0;
    for (int s = 0; s < numSectors; ++s) {
        const auto& sm = geom.sectors[s];
        if (sm.vertexCount % 3 != 0) {
            std::fprintf(stderr, "%s: sector %d vertexCount %u not multiple of 3\n", mapName, s, sm.vertexCount);
            return false;
        }
        if (sm.vertexCount == 0) {
            emptySectors++;
        }
        totalTris += sm.vertexCount / 3;
    }

    // Check winding consistency (+Y normal in OpenGL (x, z=-y): cross(p1-p0, p2-p0).y < 0?
    // Wait: right-handed OpenGL cross((dx1,0,dz1), (dx2,0,dz2)).y = dz1*dx2 - dx1*dz2.
    // Let's verify non-degenerate area sum > 0.
    int badWinding = 0;
    for (size_t i = 0; i + 2 < geom.vertices.size(); i += 3) {
        const auto& a = geom.vertices[i];
        const auto& b = geom.vertices[i + 1];
        const auto& c = geom.vertices[i + 2];
        double crossY = (b.z - a.z) * (c.x - a.x) - (b.x - a.x) * (c.z - a.z);
        if (crossY < -1e-4) badWinding++;
    }

    std::printf("  %s: sectors=%d tris=%zu fallbacks=%d empty=%d badWinding=%d\n",
                mapName, numSectors, totalTris, geom.fallbackCount, emptySectors, badWinding);

    // Doom E1M1-E1M9 should have zero empty sectors and consistent winding!
    if (emptySectors > 0) {
        std::fprintf(stderr, "%s: found %d empty sectors!\n", mapName, emptySectors);
        return false;
    }
    if (badWinding > 0) {
        std::fprintf(stderr, "%s: found %d reversed-winding triangles!\n", mapName, badWinding);
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <doom1.wad>\n", argv[0]);
        return 2;
    }
    std::vector<uint8_t> wad;
    std::vector<LumpInfo> lumps;
    if (!LoadWad(argv[1], wad, lumps)) {
        std::fprintf(stderr, "Failed to load WAD: %s\n", argv[1]);
        return 1;
    }

    std::printf("Testing gl_level_geom across E1M1-E1M9 (%s)...\n", argv[1]);
    bool ok = true;
    for (int m = 1; m <= 9; ++m) {
        std::string mapName = "E1M" + std::to_string(m);
        if (!TestMap(wad, lumps, mapName.c_str())) {
            ok = false;
        }
    }
    if (!ok) {
        std::fprintf(stderr, "gl_geometry_test FAILED\n");
        return 1;
    }
    std::printf("gl_geometry_test PASSED (all 9 maps clean)\n");
    return 0;
}
