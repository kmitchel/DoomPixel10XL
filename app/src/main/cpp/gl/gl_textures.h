#ifndef DOOM_GL_TEXTURES_H
#define DOOM_GL_TEXTURES_H

#include <GLES3/gl3.h>
#include <cstdint>

struct GLTextureEntry {
    GLuint albedo = 0;
    GLuint normal = 0;
    GLuint orm = 0;
    int width = 0;
    int height = 0;
    int origWidth = 0;
    int origHeight = 0;
    bool hasAlpha = false;
    bool hasNormal = false;
    bool hasOrm = false;
    bool isExternalPack = false;
    bool isSky = false;
};

void GLTextures_SetAssetConfig(void* assetManager, const char* externalTexpackDir);
void GLTextures_OnContextChanged(uint32_t contextGen);
void GLTextures_OnWadReset(); // clears cached defs & GL textures on level/WAD reload
void GLTextures_Shutdown();

const GLTextureEntry* GLTextures_GetWall(int texnum, bool clampV = false);
const GLTextureEntry* GLTextures_GetFlat(int flatnum);
const GLTextureEntry* GLTextures_GetSprite(int spritelump);

#endif // DOOM_GL_TEXTURES_H
