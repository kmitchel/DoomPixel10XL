#include "gl_textures.h"

#include <android/asset_manager.h>
#include <android/log.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#include "third_party/stb_image.h"

extern "C" {
#include "doomtype.h"
#include "i_swap.h"
#include "v_patch.h"
#include "w_wad.h"
#include "z_zone.h"

extern int firstflat;
extern int numflats;
extern int firstspritelump;
extern int numspritelumps;
extern int numtextures;
extern int skytexture;
}

#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif
#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif

namespace {

constexpr const char* kLogTag = "DoomGLTex";
constexpr int kFlatDim = 64;
constexpr int kFlatBytes = kFlatDim * kFlatDim;
constexpr int kMaxPatchDim = 4096;
constexpr int kMaxPostsPerColumn = 4096;
constexpr int kEdgeDilationPasses = 4;

// ---------------------------------------------------------------------------
// Module state
// ---------------------------------------------------------------------------

struct WadPatchRef {
    int16_t originX = 0;
    int16_t originY = 0;
    int lump = -1;
};

struct WadTextureDef {
    std::string name; // sanitized uppercase name (up to 8 chars)
    int width = 0;
    int height = 0;
    std::vector<WadPatchRef> patches;
};

struct ImageBuffer {
    int width = 0;
    int height = 0;
    int channels = 0; // 3 (RGB) or 4 (RGBA)
    std::vector<uint8_t> pixels;
};

enum class AssetSource {
    None,
    External,
    Bundled,
    WadFallback
};

AAssetManager* g_assetManager = nullptr;
std::string g_externalTexpackDir;

uint32_t g_contextGen = 0;
bool g_glCapsProbed = false;
bool g_anisoSupported = false;
float g_maxAniso = 1.0f;

bool g_paletteLoaded = false;
std::array<uint8_t, 768> g_playpal{};

bool g_wadDefsInitialized = false;
std::vector<WadTextureDef> g_wadTextures;

// Key for wall cache: (uint64_t(uint32_t(texnum)) << 1) | (clampV ? 1u : 0u)
std::unordered_map<uint64_t, GLTextureEntry> g_wallCache;
std::unordered_map<int, GLTextureEntry> g_flatCache;
std::unordered_map<int, GLTextureEntry> g_spriteCache;

// ---------------------------------------------------------------------------
// Low-level safe helpers
// ---------------------------------------------------------------------------

inline int16_t ReadLE16(const uint8_t* ptr) {
    int16_t raw = 0;
    std::memcpy(&raw, ptr, sizeof(raw));
    return SHORT(raw);
}

inline int32_t ReadLE32(const uint8_t* ptr) {
    int32_t raw = 0;
    std::memcpy(&raw, ptr, sizeof(raw));
    return LONG(raw);
}

inline uint8_t ClampByte(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return static_cast<uint8_t>(v + 0.5f);
}

inline int WrapIndex(int v, int size) {
    int m = v % size;
    return m < 0 ? m + size : m;
}

inline int ClampIndex(int v, int size) {
    if (v < 0) return 0;
    if (v >= size) return size - 1;
    return v;
}

// RAII guard for pinning a WAD lump with PU_STATIC strictly during decode.
struct WadLumpGuard {
    int lump = -1;
    const uint8_t* data = nullptr;
    int length = 0;

    explicit WadLumpGuard(int lumpNum) : lump(lumpNum) {
        if (lump >= 0 && static_cast<unsigned int>(lump) < numlumps) {
            length = W_LumpLength(static_cast<unsigned int>(lump));
            if (length > 0) {
                data = static_cast<const uint8_t*>(W_CacheLumpNum(lump, PU_STATIC));
            }
        }
    }

    ~WadLumpGuard() {
        if (data != nullptr && lump >= 0) {
            W_ReleaseLumpNum(lump);
        }
    }

    WadLumpGuard(const WadLumpGuard&) = delete;
    WadLumpGuard& operator=(const WadLumpGuard&) = delete;
};

std::string SanitizeDoomName(const char raw[8]) {
    std::string out;
    out.reserve(8);
    for (int i = 0; i < 8; ++i) {
        char c = raw[i];
        if (c == '\0') break;
        unsigned char uc = static_cast<unsigned char>(c);
        char up = static_cast<char>(std::toupper(uc));
        if (up == '/' || up == '\\' || up == ':') {
            up = '_';
        }
        out.push_back(up);
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    if (out == "." || out == "..") {
        out.clear();
    }
    return out;
}

std::string JoinPath(const std::string& base, const std::string& rel) {
    if (base.empty()) return rel;
    if (base.back() == '/' || base.back() == '\\') {
        return base + rel;
    }
    return base + "/" + rel;
}

bool ContainsAny(const std::string& name, std::initializer_list<const char*> tokens) {
    for (const char* tok : tokens) {
        if (name.find(tok) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// GL capability probe & texture deletion
// ---------------------------------------------------------------------------

void ProbeGLCaps() {
    if (g_glCapsProbed) return;
    g_glCapsProbed = true;
    g_anisoSupported = false;
    g_maxAniso = 1.0f;

    GLint numExt = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &numExt);
    for (GLint i = 0; i < numExt; ++i) {
        const GLubyte* extRaw = glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i));
        if (extRaw && std::strcmp(reinterpret_cast<const char*>(extRaw),
                                  "GL_EXT_texture_filter_anisotropic") == 0) {
            g_anisoSupported = true;
            break;
        }
    }
    if (g_anisoSupported) {
        GLfloat maxVal = 1.0f;
        glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &maxVal);
        g_maxAniso = std::min(std::max(static_cast<float>(maxVal), 1.0f), 16.0f);
    }
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "GL caps: aniso=%d maxAniso=%.1f",
                        g_anisoSupported ? 1 : 0, g_maxAniso);
}

void DeleteEntryTextures(const GLTextureEntry& entry) {
    GLuint ids[3];
    GLsizei count = 0;
    if (entry.albedo != 0) ids[count++] = entry.albedo;
    if (entry.normal != 0) ids[count++] = entry.normal;
    if (entry.orm != 0) ids[count++] = entry.orm;
    if (count > 0) {
        glDeleteTextures(count, ids);
    }
}

void ClearAllCaches(bool deleteGLObjects) {
    if (deleteGLObjects) {
        for (const auto& kv : g_wallCache) DeleteEntryTextures(kv.second);
        for (const auto& kv : g_flatCache) DeleteEntryTextures(kv.second);
        for (const auto& kv : g_spriteCache) DeleteEntryTextures(kv.second);
    }
    g_wallCache.clear();
    g_flatCache.clear();
    g_spriteCache.clear();
}

// ---------------------------------------------------------------------------
// WAD palette & TEXTURE1/TEXTURE2/PNAMES parsing (no r_data.c struct coupling)
// ---------------------------------------------------------------------------

void EnsurePaletteLoaded() {
    if (g_paletteLoaded) return;
    g_paletteLoaded = true;

    int lump = W_CheckNumForName(const_cast<char*>("PLAYPAL"));
    if (lump >= 0) {
        WadLumpGuard guard(lump);
        if (guard.data != nullptr && guard.length >= 768) {
            std::memcpy(g_playpal.data(), guard.data, 768);
            return;
        }
    }

    // Fallback grayscale palette if PLAYPAL is unavailable.
    for (int i = 0; i < 256; ++i) {
        g_playpal[static_cast<size_t>(i) * 3 + 0] = static_cast<uint8_t>(i);
        g_playpal[static_cast<size_t>(i) * 3 + 1] = static_cast<uint8_t>(i);
        g_playpal[static_cast<size_t>(i) * 3 + 2] = static_cast<uint8_t>(i);
    }
    __android_log_print(ANDROID_LOG_WARN, kLogTag,
                        "PLAYPAL missing or truncated; using grayscale fallback");
}

void ParseTextureLump(const char* lumpName,
                      const std::vector<int>& patchLookup,
                      std::vector<WadTextureDef>& outDefs) {
    int lump = W_CheckNumForName(const_cast<char*>(lumpName));
    if (lump < 0) return;

    WadLumpGuard guard(lump);
    if (guard.data == nullptr || guard.length < 4) return;

    int32_t count = ReadLE32(guard.data);
    if (count < 0 || static_cast<int64_t>(count) * 4 + 4 > guard.length) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "%s has invalid directory count %d", lumpName, count);
        return;
    }

    outDefs.reserve(outDefs.size() + static_cast<size_t>(count));

    for (int32_t i = 0; i < count; ++i) {
        int32_t offset = ReadLE32(guard.data + 4 + static_cast<size_t>(i) * 4);
        WadTextureDef def;
        if (offset >= 0 && offset + 22 <= guard.length) {
            const uint8_t* mtex = guard.data + offset;
            char rawName[8];
            std::memcpy(rawName, mtex, 8);
            def.name = SanitizeDoomName(rawName);
            def.width = ReadLE16(mtex + 12);
            def.height = ReadLE16(mtex + 14);
            int16_t patchCount = ReadLE16(mtex + 20);
            if (patchCount > 0) {
                int64_t maxPatches = (guard.length - (offset + 22)) / 10;
                int safeCount = static_cast<int>(
                    std::min<int64_t>(patchCount, maxPatches));
                def.patches.reserve(static_cast<size_t>(safeCount));
                for (int j = 0; j < safeCount; ++j) {
                    const uint8_t* mp = mtex + 22 + static_cast<size_t>(j) * 10;
                    WadPatchRef ref;
                    ref.originX = ReadLE16(mp + 0);
                    ref.originY = ReadLE16(mp + 2);
                    int16_t patchIdx = ReadLE16(mp + 4);
                    if (patchIdx >= 0 &&
                        static_cast<size_t>(patchIdx) < patchLookup.size()) {
                        ref.lump = patchLookup[static_cast<size_t>(patchIdx)];
                    }
                    def.patches.push_back(ref);
                }
            }
        }
        outDefs.push_back(std::move(def));
    }
}

void EnsureWadTextureDefs() {
    if (g_wadDefsInitialized) return;
    g_wadDefsInitialized = true;
    g_wadTextures.clear();

    std::vector<int> patchLookup;
    int pnamesLump = W_CheckNumForName(const_cast<char*>("PNAMES"));
    if (pnamesLump >= 0) {
        WadLumpGuard guard(pnamesLump);
        if (guard.data != nullptr && guard.length >= 4) {
            int32_t numMapPatches = ReadLE32(guard.data);
            if (numMapPatches > 0 &&
                static_cast<int64_t>(numMapPatches) * 8 + 4 <= guard.length) {
                patchLookup.resize(static_cast<size_t>(numMapPatches), -1);
                char nameBuf[9];
                nameBuf[8] = '\0';
                for (int32_t i = 0; i < numMapPatches; ++i) {
                    std::memcpy(nameBuf, guard.data + 4 + static_cast<size_t>(i) * 8, 8);
                    patchLookup[static_cast<size_t>(i)] = W_CheckNumForName(nameBuf);
                }
            }
        }
    }

    ParseTextureLump("TEXTURE1", patchLookup, g_wadTextures);
    ParseTextureLump("TEXTURE2", patchLookup, g_wadTextures);

    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "Parsed %zu WAD wall textures (r_data numtextures=%d, pnames=%zu)",
                        g_wadTextures.size(), numtextures, patchLookup.size());
}

// ---------------------------------------------------------------------------
// External / APK asset loading via stb_image
// ---------------------------------------------------------------------------

bool LoadPngFromExternal(const std::string& subdir,
                         const std::string& name,
                         const char* suffix,
                         int desiredChannels,
                         ImageBuffer& out) {
    if (g_externalTexpackDir.empty() || name.empty()) return false;

    std::string rel = subdir + "/" + name + suffix + ".png";
    std::string fullPath = JoinPath(g_externalTexpackDir, rel);

    FILE* fp = std::fopen(fullPath.c_str(), "rb");
    if (!fp) return false;

    int w = 0, h = 0, comp = 0;
    stbi_uc* pixels = stbi_load_from_file(fp, &w, &h, &comp, desiredChannels);
    std::fclose(fp);

    if (!pixels || w <= 0 || h <= 0) {
        if (pixels) stbi_image_free(pixels);
        return false;
    }

    size_t byteCount = static_cast<size_t>(w) * static_cast<size_t>(h) *
                       static_cast<size_t>(desiredChannels);
    out.width = w;
    out.height = h;
    out.channels = desiredChannels;
    out.pixels.assign(pixels, pixels + byteCount);
    stbi_image_free(pixels);
    return true;
}

bool LoadPngFromAssets(const std::string& subdir,
                       const std::string& name,
                       const char* suffix,
                       int desiredChannels,
                       ImageBuffer& out) {
    if (!g_assetManager || name.empty()) return false;

    std::string assetPath = "texpacks/" + subdir + "/" + name + suffix + ".png";
    AAsset* asset = AAssetManager_open(g_assetManager, assetPath.c_str(),
                                       AASSET_MODE_BUFFER);
    if (!asset) return false;

    off_t len = AAsset_getLength(asset);
    const void* buf = AAsset_getBuffer(asset);
    bool loaded = false;

    if (buf != nullptr && len > 0 && len <= INT_MAX) {
        int w = 0, h = 0, comp = 0;
        stbi_uc* pixels = stbi_load_from_memory(
            static_cast<const stbi_uc*>(buf),
            static_cast<int>(len),
            &w, &h, &comp, desiredChannels);
        if (pixels && w > 0 && h > 0) {
            size_t byteCount = static_cast<size_t>(w) * static_cast<size_t>(h) *
                               static_cast<size_t>(desiredChannels);
            out.width = w;
            out.height = h;
            out.channels = desiredChannels;
            out.pixels.assign(pixels, pixels + byteCount);
            loaded = true;
        }
        if (pixels) stbi_image_free(pixels);
    }

    AAsset_close(asset);
    return loaded;
}

bool LoadSidecarPng(AssetSource source,
                    const std::string& subdir,
                    const std::string& name,
                    const char* suffix,
                    int desiredChannels,
                    ImageBuffer& out) {
    if (source == AssetSource::External) {
        return LoadPngFromExternal(subdir, name, suffix, desiredChannels, out);
    }
    if (source == AssetSource::Bundled) {
        return LoadPngFromAssets(subdir, name, suffix, desiredChannels, out);
    }
    return false;
}

// ---------------------------------------------------------------------------
// WAD fallback decoders
// ---------------------------------------------------------------------------

void DrawPatchColumnToRGBA(const uint8_t* lumpData,
                           int lumpLen,
                           int colOffset,
                           int dstX,
                           int originY,
                           int dstW,
                           int dstH,
                           uint8_t* dstRGBA) {
    if (dstX < 0 || dstX >= dstW || colOffset < 0 || colOffset >= lumpLen) {
        return;
    }

    int pos = colOffset;
    int prevDelta = -1;
    int postCount = 0;

    while (pos < lumpLen && postCount++ < kMaxPostsPerColumn) {
        uint8_t topDelta = lumpData[pos];
        if (topDelta == 0xFF) {
            break;
        }
        if (pos + 3 > lumpLen) {
            break;
        }

        int length = lumpData[pos + 1];
        if (pos + 3 + length > lumpLen) {
            break;
        }

        // Tall-patch support (DeePsea convention): if topdelta <= prevDelta,
        // treat it as relative to prevDelta rather than absolute Y.
        int absDelta = (topDelta <= prevDelta) ? (prevDelta + topDelta)
                                               : static_cast<int>(topDelta);
        prevDelta = absDelta;

        const uint8_t* src = lumpData + pos + 3;
        for (int row = 0; row < length; ++row) {
            int dstY = originY + absDelta + row;
            if (dstY < 0 || dstY >= dstH) {
                continue;
            }
            uint8_t palIdx = src[row];
            size_t outIdx = (static_cast<size_t>(dstY) * static_cast<size_t>(dstW) +
                             static_cast<size_t>(dstX)) * 4u;
            dstRGBA[outIdx + 0] = g_playpal[static_cast<size_t>(palIdx) * 3 + 0];
            dstRGBA[outIdx + 1] = g_playpal[static_cast<size_t>(palIdx) * 3 + 1];
            dstRGBA[outIdx + 2] = g_playpal[static_cast<size_t>(palIdx) * 3 + 2];
            dstRGBA[outIdx + 3] = 255;
        }

        pos += length + 4;
    }
}

bool BuildWallRGBAFromWad(const WadTextureDef& def, ImageBuffer& out) {
    if (def.width <= 0 || def.height <= 0 ||
        def.width > kMaxPatchDim || def.height > kMaxPatchDim) {
        return false;
    }

    EnsurePaletteLoaded();

    out.width = def.width;
    out.height = def.height;
    out.channels = 4;
    out.pixels.assign(static_cast<size_t>(def.width) *
                      static_cast<size_t>(def.height) * 4u, 0);

    for (const WadPatchRef& ref : def.patches) {
        if (ref.lump < 0) continue;

        WadLumpGuard guard(ref.lump);
        if (guard.data == nullptr || guard.length < 8) continue;

        int patchW = ReadLE16(guard.data + 0);
        int patchH = ReadLE16(guard.data + 2);
        if (patchW <= 0 || patchH <= 0 || patchW > kMaxPatchDim) continue;
        if (8 + static_cast<int64_t>(patchW) * 4 > guard.length) continue;

        int xStart = std::max(0, static_cast<int>(ref.originX));
        int xEnd = std::min(def.width, static_cast<int>(ref.originX) + patchW);

        for (int x = xStart; x < xEnd; ++x) {
            int patchCol = x - ref.originX;
            int32_t colOfs = ReadLE32(guard.data + 8 + static_cast<size_t>(patchCol) * 4);
            DrawPatchColumnToRGBA(guard.data, guard.length, colOfs,
                                  x, ref.originY, def.width, def.height,
                                  out.pixels.data());
        }
    }

    return true;
}

bool BuildFlatRGBAFromWad(int flatnum, ImageBuffer& out) {
    if (flatnum < 0 || flatnum >= numflats) return false;
    int lump = firstflat + flatnum;

    EnsurePaletteLoaded();

    WadLumpGuard guard(lump);
    if (guard.data == nullptr || guard.length < kFlatBytes) {
        return false;
    }

    out.width = kFlatDim;
    out.height = kFlatDim;
    out.channels = 4;
    out.pixels.resize(static_cast<size_t>(kFlatBytes) * 4u);

    for (int i = 0; i < kFlatBytes; ++i) {
        uint8_t palIdx = guard.data[i];
        size_t outIdx = static_cast<size_t>(i) * 4u;
        out.pixels[outIdx + 0] = g_playpal[static_cast<size_t>(palIdx) * 3 + 0];
        out.pixels[outIdx + 1] = g_playpal[static_cast<size_t>(palIdx) * 3 + 1];
        out.pixels[outIdx + 2] = g_playpal[static_cast<size_t>(palIdx) * 3 + 2];
        out.pixels[outIdx + 3] = 255;
    }
    return true;
}

bool BuildSpriteRGBAFromWad(int spritelump, ImageBuffer& out) {
    if (spritelump < 0 || spritelump >= numspritelumps) return false;
    int lump = firstspritelump + spritelump;

    EnsurePaletteLoaded();

    WadLumpGuard guard(lump);
    if (guard.data == nullptr || guard.length < 8) return false;

    int w = ReadLE16(guard.data + 0);
    int h = ReadLE16(guard.data + 2);
    if (w <= 0 || h <= 0 || w > kMaxPatchDim || h > kMaxPatchDim) {
        return false;
    }
    if (8 + static_cast<int64_t>(w) * 4 > guard.length) {
        return false;
    }

    out.width = w;
    out.height = h;
    out.channels = 4;
    out.pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);

    for (int x = 0; x < w; ++x) {
        int32_t colOfs = ReadLE32(guard.data + 8 + static_cast<size_t>(x) * 4);
        DrawPatchColumnToRGBA(guard.data, guard.length, colOfs,
                              x, 0, w, h, out.pixels.data());
    }
    return true;
}

// ---------------------------------------------------------------------------
// Alpha inspection & RGB edge dilation
// ---------------------------------------------------------------------------

bool HasTransparentPixels(const ImageBuffer& img) {
    if (img.channels != 4) return false;
    const size_t count = static_cast<size_t>(img.width) * static_cast<size_t>(img.height);
    for (size_t i = 0; i < count; ++i) {
        if (img.pixels[i * 4 + 3] < 255) {
            return true;
        }
    }
    return false;
}

void DilateTransparentRGB(ImageBuffer& img, int passes) {
    if (img.channels != 4 || img.width <= 0 || img.height <= 0 || passes <= 0) return;

    const int w = img.width;
    const int h = img.height;
    const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);

    std::vector<uint8_t> valid(count, 0);
    std::vector<uint8_t> nextValid(count, 0);
    std::vector<uint8_t> nextRGB(count * 3u, 0);

    bool hasZeroAlpha = false;
    bool hasOpaque = false;
    for (size_t i = 0; i < count; ++i) {
        if (img.pixels[i * 4 + 3] > 0) {
            valid[i] = 1;
            hasOpaque = true;
        } else {
            hasZeroAlpha = true;
        }
    }
    if (!hasZeroAlpha || !hasOpaque) return;

    for (int pass = 0; pass < passes; ++pass) {
        bool changed = false;
        nextValid = valid;
        for (size_t i = 0; i < count; ++i) {
            nextRGB[i * 3 + 0] = img.pixels[i * 4 + 0];
            nextRGB[i * 3 + 1] = img.pixels[i * 4 + 1];
            nextRGB[i * 3 + 2] = img.pixels[i * 4 + 2];
        }

        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) +
                             static_cast<size_t>(x);
                if (valid[idx]) continue;

                int sumR = 0, sumG = 0, sumB = 0, cnt = 0;
                for (int dy = -1; dy <= 1; ++dy) {
                    int ny = y + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        int nx = x + dx;
                        if (nx < 0 || nx >= w) continue;
                        size_t nIdx = static_cast<size_t>(ny) * static_cast<size_t>(w) +
                                      static_cast<size_t>(nx);
                        if (!valid[nIdx]) continue;
                        sumR += img.pixels[nIdx * 4 + 0];
                        sumG += img.pixels[nIdx * 4 + 1];
                        sumB += img.pixels[nIdx * 4 + 2];
                        ++cnt;
                    }
                }
                if (cnt > 0) {
                    nextRGB[idx * 3 + 0] = static_cast<uint8_t>((sumR + cnt / 2) / cnt);
                    nextRGB[idx * 3 + 1] = static_cast<uint8_t>((sumG + cnt / 2) / cnt);
                    nextRGB[idx * 3 + 2] = static_cast<uint8_t>((sumB + cnt / 2) / cnt);
                    nextValid[idx] = 1;
                    changed = true;
                }
            }
        }

        for (size_t i = 0; i < count; ++i) {
            if (!valid[i] && nextValid[i]) {
                img.pixels[i * 4 + 0] = nextRGB[i * 3 + 0];
                img.pixels[i * 4 + 1] = nextRGB[i * 3 + 1];
                img.pixels[i * 4 + 2] = nextRGB[i * 3 + 2];
            }
        }
        valid.swap(nextValid);
        if (!changed) break;
    }
}

// ---------------------------------------------------------------------------
// Procedural PBR synthesis (Normal RGB8 + ORM RGBA8)
// ---------------------------------------------------------------------------

enum class MaterialClass {
    DefaultMatte,
    Metal,
    Nukage,
    Lava,
    Blood,
    Water,
    EmissiveTech
};

MaterialClass ClassifyMaterial(const std::string& name) {
    if (ContainsAny(name, {"METAL", "STAR", "DOOR", "SHAWN", "SUPPORT",
                           "PLAT", "FLAT20", "FLAT22", "FLAT23"})) {
        return MaterialClass::Metal;
    }
    if (ContainsAny(name, {"NUKAGE", "SLIME"})) {
        return MaterialClass::Nukage;
    }
    if (ContainsAny(name, {"LAVA"})) {
        return MaterialClass::Lava;
    }
    if (ContainsAny(name, {"BLOOD", "SLADRIP"})) {
        return MaterialClass::Blood;
    }
    if (ContainsAny(name, {"FWATER"})) {
        return MaterialClass::Water;
    }
    if (ContainsAny(name, {"TLITE", "LITE", "COMP", "COMPUTE",
                           "EXITSIGN", "SW2", "FIRE"})) {
        return MaterialClass::EmissiveTech;
    }
    return MaterialClass::DefaultMatte;
}

std::vector<float> ComputeHeightfield(const ImageBuffer& albedo) {
    const size_t count = static_cast<size_t>(albedo.width) *
                         static_cast<size_t>(albedo.height);
    std::vector<float> h(count, 0.0f);
    const int stride = albedo.channels;
    for (size_t i = 0; i < count; ++i) {
        const size_t p = i * static_cast<size_t>(stride);
        float r = albedo.pixels[p + 0] / 255.0f;
        float g = albedo.pixels[p + 1] / 255.0f;
        float b = albedo.pixels[p + 2] / 255.0f;
        h[i] = 0.299f * r + 0.587f * g + 0.114f * b;
    }
    return h;
}

void SynthesizeNormalMap(const std::vector<float>& height,
                         int w,
                         int h,
                         bool wrapX,
                         bool wrapY,
                         float strength,
                         ImageBuffer& out) {
    out.width = w;
    out.height = h;
    out.channels = 3;
    out.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u);

    auto sampleH = [&](int x, int y) -> float {
        int sx = wrapX ? WrapIndex(x, w) : ClampIndex(x, w);
        int sy = wrapY ? WrapIndex(y, h) : ClampIndex(y, h);
        return height[static_cast<size_t>(sy) * static_cast<size_t>(w) +
                      static_cast<size_t>(sx)];
    };

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float tl = sampleH(x - 1, y - 1);
            float t  = sampleH(x,     y - 1);
            float tr = sampleH(x + 1, y - 1);
            float l  = sampleH(x - 1, y);
            float r  = sampleH(x + 1, y);
            float bl = sampleH(x - 1, y + 1);
            float b  = sampleH(x,     y + 1);
            float br = sampleH(x + 1, y + 1);

            // Scharr 3x3 gradient (normalized by 32), pointing away from higher height.
            float gx = ((3.0f * tl + 10.0f * l + 3.0f * bl) -
                        (3.0f * tr + 10.0f * r + 3.0f * br)) * (strength / 32.0f);
            float gy = ((3.0f * tl + 10.0f * t + 3.0f * tr) -
                        (3.0f * bl + 10.0f * b + 3.0f * br)) * (strength / 32.0f);
            float gz = 1.0f;

            float invLen = 1.0f / std::sqrt(gx * gx + gy * gy + gz * gz);
            float nx = gx * invLen;
            float ny = gy * invLen;
            float nz = gz * invLen;

            size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) +
                          static_cast<size_t>(x)) * 3u;
            out.pixels[idx + 0] = ClampByte((nx * 0.5f + 0.5f) * 255.0f);
            out.pixels[idx + 1] = ClampByte((ny * 0.5f + 0.5f) * 255.0f);
            out.pixels[idx + 2] = ClampByte((nz * 0.5f + 0.5f) * 255.0f);
        }
    }
}

void SynthesizeOrmMap(const ImageBuffer& albedo,
                      const std::vector<float>& height,
                      MaterialClass mat,
                      bool wrapX,
                      bool wrapY,
                      ImageBuffer& out) {
    const int w = albedo.width;
    const int h = albedo.height;
    const int stride = albedo.channels;

    out.width = w;
    out.height = h;
    out.channels = 4;
    out.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

    float baseRough = 0.78f;
    float baseMetal = 0.0f;
    switch (mat) {
        case MaterialClass::Metal:
            baseRough = 0.35f;
            baseMetal = 0.65f;
            break;
        case MaterialClass::Nukage:
        case MaterialClass::Lava:
        case MaterialClass::Blood:
        case MaterialClass::Water:
            baseRough = 0.18f;
            baseMetal = 0.05f;
            break;
        case MaterialClass::EmissiveTech:
            baseRough = 0.48f;
            baseMetal = 0.15f;
            break;
        case MaterialClass::DefaultMatte:
        default:
            baseRough = 0.78f;
            baseMetal = 0.0f;
            break;
    }

    auto sampleH = [&](int x, int y) -> float {
        int sx = wrapX ? WrapIndex(x, w) : ClampIndex(x, w);
        int sy = wrapY ? WrapIndex(y, h) : ClampIndex(y, h);
        return height[static_cast<size_t>(sy) * static_cast<size_t>(w) +
                      static_cast<size_t>(sx)];
    };

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t i = static_cast<size_t>(y) * static_cast<size_t>(w) +
                       static_cast<size_t>(x);
            float lum = height[i];

            float avgH = (sampleH(x - 1, y - 1) + sampleH(x, y - 1) + sampleH(x + 1, y - 1) +
                          sampleH(x - 1, y)     + lum               + sampleH(x + 1, y) +
                          sampleH(x - 1, y + 1) + sampleH(x, y + 1) + sampleH(x + 1, y + 1)) / 9.0f;

            float ao = 0.88f + (lum - avgH) * 1.25f;
            if (lum < 0.18f) {
                ao -= (0.18f - lum) * 0.6f;
            }
            ao = std::min(std::max(ao, 0.35f), 1.0f);

            float rough = std::min(std::max(baseRough + (0.5f - lum) * 0.12f, 0.06f), 0.98f);
            float metal = baseMetal;
            float emissive = 0.0f;

            const size_t p = i * static_cast<size_t>(stride);
            float r = albedo.pixels[p + 0] / 255.0f;
            float g = albedo.pixels[p + 1] / 255.0f;
            float b = albedo.pixels[p + 2] / 255.0f;
            float maxC = std::max(r, std::max(g, b));
            float minC = std::min(r, std::min(g, b));
            float sat = (maxC > 1e-4f) ? (maxC - minC) / maxC : 0.0f;

            switch (mat) {
                case MaterialClass::Nukage:
                    if (g > 0.32f && g > r * 1.12f && g > b * 1.12f) {
                        emissive = std::min((g - 0.25f) * 1.6f, 1.0f);
                    }
                    break;
                case MaterialClass::Lava:
                    if (r > 0.42f && r > b * 1.35f) {
                        emissive = std::min((r + 0.35f * g - 0.35f) * 1.45f, 1.0f);
                    }
                    break;
                case MaterialClass::Blood:
                    if (r > 0.45f && r > g * 1.5f && r > b * 1.5f) {
                        emissive = std::min((r - 0.40f) * 0.85f, 0.5f);
                    }
                    break;
                case MaterialClass::Water:
                    if (b > 0.72f && lum > 0.68f) {
                        emissive = std::min((lum - 0.65f) * 0.6f, 0.25f);
                    }
                    break;
                case MaterialClass::EmissiveTech:
                    if (lum > 0.55f || (maxC > 0.50f && sat > 0.50f)) {
                        float score = std::max((lum - 0.50f) * 2.0f,
                                               (maxC - 0.42f) * (0.6f + sat) * 1.3f);
                        emissive = std::min(std::max(score, 0.0f), 1.0f);
                    }
                    break;
                default:
                    break;
            }

            if (emissive > 0.1f) {
                ao = std::max(ao, 0.85f);
            }

            size_t outIdx = i * 4u;
            out.pixels[outIdx + 0] = ClampByte(ao * 255.0f);
            out.pixels[outIdx + 1] = ClampByte(rough * 255.0f);
            out.pixels[outIdx + 2] = ClampByte(metal * 255.0f);
            out.pixels[outIdx + 3] = ClampByte(emissive * 255.0f);
        }
    }
}

// ---------------------------------------------------------------------------
// GPU upload helper
// ---------------------------------------------------------------------------

GLuint UploadTexture2D(const ImageBuffer& img,
                       GLint wrapS,
                       GLint wrapT,
                       bool useMipmaps,
                       bool applyAniso) {
    if (img.width <= 0 || img.height <= 0 || img.pixels.empty()) {
        return 0;
    }

    ProbeGLCaps();

    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (tex == 0) return 0;

    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    const GLint internalFormat = (img.channels == 3) ? GL_RGB8 : GL_RGBA8;
    const GLenum format = (img.channels == 3) ? GL_RGB : GL_RGBA;

    glTexImage2D(GL_TEXTURE_2D, 0, internalFormat,
                 img.width, img.height, 0,
                 format, GL_UNSIGNED_BYTE, img.pixels.data());

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapS);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    useMipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);

    if (useMipmaps) {
        glGenerateMipmap(GL_TEXTURE_2D);
    }

    if (applyAniso && g_anisoSupported && g_maxAniso > 1.0f) {
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, g_maxAniso);
    }

    return tex;
}

void AttachPbrTextures(const std::string& subdir,
                       const std::string& name,
                       AssetSource source,
                       const ImageBuffer& albedo,
                       bool wrapX,
                       bool wrapY,
                       GLint wrapS,
                       GLint wrapT,
                       GLTextureEntry& entry) {
    ImageBuffer normalImg;
    ImageBuffer ormImg;

    bool gotNormal = LoadSidecarPng(source, subdir, name, "_n", 3, normalImg);
    bool gotOrm = LoadSidecarPng(source, subdir, name, "_orm", 4, ormImg);

    if (!gotNormal || !gotOrm) {
        std::vector<float> height = ComputeHeightfield(albedo);
        MaterialClass mat = ClassifyMaterial(name);

        if (!gotNormal) {
            float strength = (mat == MaterialClass::Nukage ||
                              mat == MaterialClass::Lava ||
                              mat == MaterialClass::Blood ||
                              mat == MaterialClass::Water) ? 1.2f :
                             (subdir == "flats" ? 2.0f : 2.6f);
            SynthesizeNormalMap(height, albedo.width, albedo.height,
                                wrapX, wrapY, strength, normalImg);
            gotNormal = true;
        }
        if (!gotOrm) {
            SynthesizeOrmMap(albedo, height, mat, wrapX, wrapY, ormImg);
            gotOrm = true;
        }
    }

    if (gotNormal) {
        entry.normal = UploadTexture2D(normalImg, wrapS, wrapT, true, true);
        entry.hasNormal = (entry.normal != 0);
    }
    if (gotOrm) {
        entry.orm = UploadTexture2D(ormImg, wrapS, wrapT, true, true);
        entry.hasOrm = (entry.orm != 0);
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void GLTextures_SetAssetConfig(void* assetManager, const char* externalTexpackDir) {
    g_assetManager = static_cast<AAssetManager*>(assetManager);
    if (externalTexpackDir && externalTexpackDir[0] != '\0') {
        g_externalTexpackDir = externalTexpackDir;
    } else {
        g_externalTexpackDir.clear();
    }
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "Asset config set: assetMgr=%p externalDir='%s'",
                        g_assetManager, g_externalTexpackDir.c_str());
}

void GLTextures_OnContextChanged(uint32_t contextGen) {
    if (contextGen == g_contextGen) return;
    // Context changed or was lost: drop stale GLuint handles without calling
    // glDeleteTextures on the new context (IDs may be reused).
    ClearAllCaches(false);
    g_contextGen = contextGen;
    g_glCapsProbed = false;
    g_anisoSupported = false;
    g_maxAniso = 1.0f;
}

void GLTextures_OnWadReset() {
    ClearAllCaches(true);
    g_wadDefsInitialized = false;
    g_wadTextures.clear();
    g_paletteLoaded = false;
}

void GLTextures_Shutdown() {
    ClearAllCaches(true);
    g_wadDefsInitialized = false;
    g_wadTextures.clear();
    g_paletteLoaded = false;
    g_glCapsProbed = false;
}

const GLTextureEntry* GLTextures_GetWall(int texnum, bool clampV) {
    EnsureWadTextureDefs();
    if (texnum < 0 || static_cast<size_t>(texnum) >= g_wadTextures.size()) {
        return nullptr;
    }

    const WadTextureDef& def = g_wadTextures[static_cast<size_t>(texnum)];
    const bool isSky = (def.name.rfind("SKY", 0) == 0) ||
                       (skytexture > 0 && texnum == skytexture);
    const bool effectiveClampV = isSky || clampV;

    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(texnum)) << 1) |
                         (effectiveClampV ? 1u : 0u);
    auto it = g_wallCache.find(key);
    if (it != g_wallCache.end()) {
        return &it->second;
    }

    ImageBuffer albedo;
    AssetSource source = AssetSource::None;

    if (LoadPngFromExternal("walls", def.name, "", 4, albedo)) {
        source = AssetSource::External;
    } else if (LoadPngFromAssets("walls", def.name, "", 4, albedo)) {
        source = AssetSource::Bundled;
    } else if (BuildWallRGBAFromWad(def, albedo)) {
        source = AssetSource::WadFallback;
    } else {
        return nullptr;
    }

    GLTextureEntry entry;
    entry.width = albedo.width;
    entry.height = albedo.height;
    entry.origWidth = def.width > 0 ? def.width : albedo.width;
    entry.origHeight = def.height > 0 ? def.height : albedo.height;
    entry.hasAlpha = HasTransparentPixels(albedo);
    entry.isExternalPack = (source == AssetSource::External);
    entry.isSky = isSky;

    if (entry.hasAlpha) {
        DilateTransparentRGB(albedo, kEdgeDilationPasses);
    }

    const GLint wrapS = GL_REPEAT;
    const GLint wrapT = effectiveClampV ? GL_CLAMP_TO_EDGE : GL_REPEAT;

    entry.albedo = UploadTexture2D(albedo, wrapS, wrapT, true, true);
    if (entry.albedo == 0) {
        return nullptr;
    }

    AttachPbrTextures("walls", def.name, source, albedo,
                      /*wrapX=*/true, /*wrapY=*/!effectiveClampV,
                      wrapS, wrapT, entry);

    auto inserted = g_wallCache.emplace(key, entry);
    return &inserted.first->second;
}

const GLTextureEntry* GLTextures_GetFlat(int flatnum) {
    if (flatnum < 0 || flatnum >= numflats) {
        return nullptr;
    }

    auto it = g_flatCache.find(flatnum);
    if (it != g_flatCache.end()) {
        return &it->second;
    }

    int lump = firstflat + flatnum;
    if (lump < 0 || static_cast<unsigned int>(lump) >= numlumps) {
        return nullptr;
    }
    const std::string name = SanitizeDoomName(lumpinfo[lump].name);

    ImageBuffer albedo;
    AssetSource source = AssetSource::None;

    if (LoadPngFromExternal("flats", name, "", 4, albedo)) {
        source = AssetSource::External;
    } else if (LoadPngFromAssets("flats", name, "", 4, albedo)) {
        source = AssetSource::Bundled;
    } else if (BuildFlatRGBAFromWad(flatnum, albedo)) {
        source = AssetSource::WadFallback;
    } else {
        return nullptr;
    }

    GLTextureEntry entry;
    entry.width = albedo.width;
    entry.height = albedo.height;
    entry.origWidth = kFlatDim;
    entry.origHeight = kFlatDim;
    entry.hasAlpha = HasTransparentPixels(albedo);
    entry.isExternalPack = (source == AssetSource::External);
    entry.isSky = false;

    if (entry.hasAlpha) {
        DilateTransparentRGB(albedo, kEdgeDilationPasses);
    }

    entry.albedo = UploadTexture2D(albedo, GL_REPEAT, GL_REPEAT, true, true);
    if (entry.albedo == 0) {
        return nullptr;
    }

    AttachPbrTextures("flats", name, source, albedo,
                      /*wrapX=*/true, /*wrapY=*/true,
                      GL_REPEAT, GL_REPEAT, entry);

    auto inserted = g_flatCache.emplace(flatnum, entry);
    return &inserted.first->second;
}

const GLTextureEntry* GLTextures_GetSprite(int spritelump) {
    if (spritelump < 0 || spritelump >= numspritelumps) {
        return nullptr;
    }

    auto it = g_spriteCache.find(spritelump);
    if (it != g_spriteCache.end()) {
        return &it->second;
    }

    int lump = firstspritelump + spritelump;
    if (lump < 0 || static_cast<unsigned int>(lump) >= numlumps) {
        return nullptr;
    }
    const std::string name = SanitizeDoomName(lumpinfo[lump].name);

    // Read original WAD patch_t dimensions for origWidth/origHeight even when
    // replaced by an external/bundled HD PNG so sprites and psprites render at
    // exact vanilla world/screen scale.
    int origW = 0;
    int origH = 0;
    {
        WadLumpGuard guard(lump);
        if (guard.data != nullptr && guard.length >= 8) {
            int pw = ReadLE16(guard.data + 0);
            int ph = ReadLE16(guard.data + 2);
            if (pw > 0 && ph > 0 && pw <= kMaxPatchDim && ph <= kMaxPatchDim &&
                8 + static_cast<int64_t>(pw) * 4 <= guard.length) {
                origW = pw;
                origH = ph;
            }
        }
    }

    ImageBuffer albedo;
    AssetSource source = AssetSource::None;

    if (LoadPngFromExternal("sprites", name, "", 4, albedo)) {
        source = AssetSource::External;
    } else if (LoadPngFromAssets("sprites", name, "", 4, albedo)) {
        source = AssetSource::Bundled;
    } else if (BuildSpriteRGBAFromWad(spritelump, albedo)) {
        source = AssetSource::WadFallback;
    } else {
        return nullptr;
    }

    GLTextureEntry entry;
    entry.width = albedo.width;
    entry.height = albedo.height;
    const bool hasValidOrigDims = (origW > 0 && origH > 0);
    entry.origWidth = hasValidOrigDims ? origW : albedo.width;
    entry.origHeight = hasValidOrigDims ? origH : albedo.height;
    entry.hasAlpha = HasTransparentPixels(albedo);
    entry.isExternalPack = (source == AssetSource::External);
    entry.isSky = false;

    if (entry.hasAlpha) {
        DilateTransparentRGB(albedo, kEdgeDilationPasses);
    }

    // Sprites skip normal/ORM generation and clamp both S and T.
    entry.albedo = UploadTexture2D(albedo, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE,
                                   true, false);
    if (entry.albedo == 0) {
        return nullptr;
    }

    auto inserted = g_spriteCache.emplace(spritelump, entry);
    return &inserted.first->second;
}
