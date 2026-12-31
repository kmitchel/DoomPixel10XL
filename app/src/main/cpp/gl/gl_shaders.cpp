#include "gl_shaders.h"

#include <android/log.h>
#include <vector>

#define LOG_TAG "DoomGLShaders"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static GLShaders* s_activeShaders = nullptr;

// Helper for gl_context.cpp to expose the active shader table to gl_renderer.cpp.
void GLShaders_SetActive(GLShaders* shaders)
{
    s_activeShaders = shaders;
}

const GLShaders* GLShaders_Get()
{
    return s_activeShaders;
}

static GLuint CompileShader(GLenum type, const char* source, const char* label)
{
    GLuint shader = glCreateShader(type);
    if (!shader) {
        LOGE("glCreateShader failed for %s", label);
        return 0;
    }

    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        GLint logLen = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLen);
        std::vector<char> logBuf(logLen > 1 ? static_cast<size_t>(logLen) : 2, '\0');
        if (logLen > 1) {
            glGetShaderInfoLog(shader, logLen, nullptr, logBuf.data());
        }
        LOGE("Shader compile failed [%s] (%s):\n%s",
             label,
             (type == GL_VERTEX_SHADER) ? "VS" : "FS",
             logBuf.data());
        glDeleteShader(shader);
        return 0;
    }

    return shader;
}

static GLuint LinkProgram(const char* vsSrc, const char* fsSrc, const char* label)
{
    GLuint vs = CompileShader(GL_VERTEX_SHADER, vsSrc, label);
    if (!vs) return 0;

    GLuint fs = CompileShader(GL_FRAGMENT_SHADER, fsSrc, label);
    if (!fs) {
        glDeleteShader(vs);
        return 0;
    }

    GLuint prog = glCreateProgram();
    if (!prog) {
        LOGE("glCreateProgram failed for %s", label);
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0;
    }

    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);

    // Detach and delete shader stages immediately after linking.
    glDetachShader(prog, vs);
    glDetachShader(prog, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        GLint logLen = 0;
        glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &logLen);
        std::vector<char> logBuf(logLen > 1 ? static_cast<size_t>(logLen) : 2, '\0');
        if (logLen > 1) {
            glGetProgramInfoLog(prog, logLen, nullptr, logBuf.data());
        }
        LOGE("Program link failed [%s]:\n%s", label, logBuf.data());
        glDeleteProgram(prog);
        return 0;
    }

    return prog;
}

// ============================================================================
// Shared fullscreen quad vertex shader
// VBO layout: loc 0 = vec2 aPos (NDC -1..1), loc 1 = vec2 aUV (0..1 bottom-left origin)
// ============================================================================
static const char* kFullscreenVS = R"GLSL(#version 300 es
precision highp float;

layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;

out vec2 vUV;

void main() {
    vUV = aUV;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)GLSL";

// ============================================================================
// 1. Software presenter (modes 0/1 nearest, mode 2 edge-directed EPX + 25% unsharp)
//    Note: CPU framebuffer is top-down (row 0 = top), so we flip vUV.y.
// ============================================================================
static const char* kSwPresentFS = R"GLSL(#version 300 es
precision highp float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uTex;
uniform vec2 uTexSize;
uniform int uUpscaleMode;

float colorDist(vec3 c1, vec3 c2) {
    vec3 d = (c1 - c2) * 255.0;
    return dot(d * d, vec3(3.0, 4.0, 2.0));
}

vec3 blend50(vec3 a, vec3 b) {
    return 0.5 * (a + b);
}

vec3 blend75(vec3 a, vec3 b) {
    return 0.75 * a + 0.25 * b;
}

vec3 fetchPx(ivec2 coord, ivec2 maxCoord) {
    return texelFetch(uTex, clamp(coord, ivec2(0), maxCoord), 0).rgb;
}

vec3 sharpenPixel(vec3 E, vec3 B, vec3 D, vec3 F, vec3 H) {
    vec3 avg = 0.25 * (B + H + D + F);
    return clamp(E + 0.25 * (E - avg), 0.0, 1.0);
}

void main() {
    // Flip Y for top-down CPU RGBA buffer
    vec2 topDownUV = vec2(vUV.x, 1.0 - vUV.y);
    ivec2 maxCoord = max(ivec2(uTexSize) - ivec2(1), ivec2(0));
    vec2 srcPos = topDownUV * uTexSize;
    ivec2 ec = clamp(ivec2(floor(srcPos)), ivec2(0), maxCoord);

    if (uUpscaleMode != 2) {
        fragColor = vec4(texelFetch(uTex, ec, 0).rgb, 1.0);
        return;
    }

    vec3 E = fetchPx(ec, maxCoord);
    vec3 B = fetchPx(ec + ivec2(0, -1), maxCoord);
    vec3 H = fetchPx(ec + ivec2(0,  1), maxCoord);
    vec3 D = fetchPx(ec + ivec2(-1, 0), maxCoord);
    vec3 F = fetchPx(ec + ivec2( 1, 0), maxCoord);

    // Uniform 5-tap cross fast-path
    if (colorDist(E, B) < 0.5 && colorDist(E, H) < 0.5 &&
        colorDist(E, D) < 0.5 && colorDist(E, F) < 0.5) {
        fragColor = vec4(E, 1.0);
        return;
    }

    vec3 A = fetchPx(ec + ivec2(-1, -1), maxCoord);
    vec3 C = fetchPx(ec + ivec2( 1, -1), maxCoord);
    vec3 G = fetchPx(ec + ivec2(-1,  1), maxCoord);
    vec3 I = fetchPx(ec + ivec2( 1,  1), maxCoord);

    vec3 Es = sharpenPixel(E, B, D, F, H);
    vec3 outColor = Es;

    vec2 sub = fract(srcPos);
    bool left = (sub.x < 0.5);
    bool top  = (sub.y < 0.5);

    if (left && top) {
        // Top-Left (E0)
        float d_DB = colorDist(D, B);
        float d_EA = colorDist(E, A);
        if (d_DB < d_EA && d_DB < 9500.0 && colorDist(E, D) > d_DB && colorDist(E, B) > d_DB) {
            vec3 diag = blend50(D, B);
            outColor = (colorDist(D, G) < 4000.0 || colorDist(B, C) < 4000.0)
                ? blend75(diag, Es)
                : blend50(diag, Es);
        }
    } else if (!left && top) {
        // Top-Right (E1)
        float d_FB = colorDist(F, B);
        float d_EC = colorDist(E, C);
        if (d_FB < d_EC && d_FB < 9500.0 && colorDist(E, F) > d_FB && colorDist(E, B) > d_FB) {
            vec3 diag = blend50(F, B);
            outColor = (colorDist(F, I) < 4000.0 || colorDist(B, A) < 4000.0)
                ? blend75(diag, Es)
                : blend50(diag, Es);
        }
    } else if (left && !top) {
        // Bottom-Left (E2)
        float d_DH = colorDist(D, H);
        float d_EG = colorDist(E, G);
        if (d_DH < d_EG && d_DH < 9500.0 && colorDist(E, D) > d_DH && colorDist(E, H) > d_DH) {
            vec3 diag = blend50(D, H);
            outColor = (colorDist(D, A) < 4000.0 || colorDist(H, I) < 4000.0)
                ? blend75(diag, Es)
                : blend50(diag, Es);
        }
    } else {
        // Bottom-Right (E3)
        float d_FH = colorDist(F, H);
        float d_EI = colorDist(E, I);
        if (d_FH < d_EI && d_FH < 9500.0 && colorDist(E, F) > d_FH && colorDist(E, H) > d_FH) {
            vec3 diag = blend50(F, H);
            outColor = (colorDist(F, C) < 4000.0 || colorDist(H, G) < 4000.0)
                ? blend75(diag, Es)
                : blend50(diag, Es);
        }
    }

    fragColor = vec4(outColor, 1.0);
}
)GLSL";

// ============================================================================
// 2. World PBR shader
//    Attributes: loc 0=aPos, 1=aUV, 2=aNormal, 3=aTangent, 4=aBitangent
// ============================================================================
static const char* kWorldPbrVS = R"GLSL(#version 300 es
precision highp float;

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in vec3 aNormal;
layout(location = 3) in vec3 aTangent;
layout(location = 4) in vec3 aBitangent;

uniform mat4 uViewProj;
uniform float uPlaneHeight;
uniform int uUsePlaneHeight;
uniform float uNormalFlip;

out vec3 vWorldPos;
out vec2 vUV;
out vec3 vNormal;
out vec3 vTangent;
out vec3 vBitangent;

void main() {
    vec3 worldPos = aPos;
    if (uUsePlaneHeight != 0) {
        worldPos.y += uPlaneHeight;
    }

    vWorldPos = worldPos;
    vUV = aUV;

    float nSign = (uNormalFlip == 0.0) ? 1.0 : uNormalFlip;
    float nLenSq = dot(aNormal, aNormal);
    vNormal = (nLenSq > 1e-6) ? (normalize(aNormal) * nSign) : vec3(0.0, nSign, 0.0);
    vTangent = aTangent;
    vBitangent = aBitangent;

    gl_Position = uViewProj * vec4(worldPos, 1.0);
}
)GLSL";

static const char* kWorldPbrFS = R"GLSL(#version 300 es
precision highp float;

const float PI = 3.14159265359;
const int MAX_LIGHTS = 24;

in vec3 vWorldPos;
in vec2 vUV;
in vec3 vNormal;
in vec3 vTangent;
in vec3 vBitangent;

out vec4 fragColor;

layout(std140) uniform LightBlock {
    vec4 uLightMeta; // x = numLights (as float)
    vec4 uLightPosRad[MAX_LIGHTS];
    vec4 uLightColInt[MAX_LIGHTS];
};

uniform sampler2D uTexAlbedo;
uniform sampler2D uTexNormal;
uniform sampler2D uTexOrm;

uniform float uSectorLight;
uniform float uFakeContrast;
uniform float uExtraLight;
uniform vec3 uCameraPos;
uniform float uFogScale;
uniform int uHasNormalMap;
uniform int uHasOrmMap;
uniform int uIsFlat;
uniform int uAlphaTest;

float distributionGGX(float NdotH, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float denom = NdotH * NdotH * (a2 - 1.0) + 1.0;
    return a2 / max(PI * denom * denom, 1e-5);
}

float geometrySchlickGGX(float NdotV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) * 0.125;
    return NdotV / max(NdotV * (1.0 - k) + k, 1e-5);
}

float geometrySmith(float NdotV, float NdotL, float roughness) {
    return geometrySchlickGGX(NdotV, roughness) * geometrySchlickGGX(NdotL, roughness);
}

vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    float m = clamp(1.0 - cosTheta, 0.0, 1.0);
    float m2 = m * m;
    return F0 + (1.0 - F0) * (m2 * m2 * m);
}

void main() {
    vec3 toCam = uCameraPos - vWorldPos;
    float dist = length(toCam);
    vec3 V = (dist > 1e-5) ? (toCam / dist) : vec3(0.0, 0.0, 1.0);

    // Build orthonormal tangent basis (T, B, N) once for both parallax offset and normal mapping
    vec3 baseN = normalize(vNormal);
    vec3 T = vec3(1.0, 0.0, 0.0);
    vec3 B = vec3(0.0, 1.0, 0.0);
    bool hasTBN = false;
    if (dot(vTangent, vTangent) > 1e-6) {
        vec3 tOrtho = vTangent - baseN * dot(vTangent, baseN);
        if (dot(tOrtho, tOrtho) > 1e-6) {
            T = normalize(tOrtho);
            if (dot(vBitangent, vBitangent) > 1e-6) {
                vec3 bOrtho = vBitangent - baseN * dot(vBitangent, baseN) - T * dot(vBitangent, T);
                B = (dot(bOrtho, bOrtho) > 1e-6) ? normalize(bOrtho) : cross(baseN, T);
            } else {
                B = cross(baseN, T);
            }
            hasTBN = true;
        }
    }

    // Subtle 1-tap tangent-space parallax bump offset on opaque PBR surfaces (keep cutouts at vUV)
    vec2 sampleUV = vUV;
    if (uHasOrmMap != 0 && uHasNormalMap != 0 && uAlphaTest == 0 && hasTBN) {
        vec2 viewTangent = vec2(dot(V, T), dot(V, B)) / max(abs(dot(V, baseN)), 0.35);
        viewTangent = clamp(viewTangent, vec2(-1.6), vec2(1.6));
        float h = texture(uTexOrm, vUV).r;
        sampleUV = vUV + viewTangent * ((h - 0.5) * 0.012);
    }

    vec4 albedoSample = texture(uTexAlbedo, sampleUV);
    if (uAlphaTest > 0 && albedoSample.a < 0.05) {
        discard;
    }

    vec3 albedo = albedoSample.rgb;

    vec3 N = baseN;
    if (uHasNormalMap != 0 && hasTBN) {
        vec3 nMap = texture(uTexNormal, sampleUV).xyz * 2.0 - 1.0;
        N = normalize(T * nMap.x + B * nMap.y + baseN * nMap.z);
    }

    float ao = 1.0;
    float roughness = 0.72;
    float metallic = 0.0;
    float emissive = 0.0;
    if (uHasOrmMap != 0) {
        vec4 orm = texture(uTexOrm, sampleUV);
        ao = clamp(orm.r, 0.05, 1.0);
        roughness = clamp(orm.g, 0.06, 1.0);
        metallic = clamp(orm.b, 0.0, 1.0);
        emissive = orm.a;
    }

    float NdotV = max(dot(N, V), 0.001);

    // Authentic DOOM sector light with smooth distance diminishing
    float baseLight = clamp(uSectorLight + uFakeContrast + uExtraLight, 0.0, 1.0);
    float fogFactor = exp(-dist * max(uFogScale, 0.0) * (1.0 - baseLight * 0.72));
    float doomLight = clamp(mix(baseLight * 0.42, baseLight * 1.15, fogFactor) + uExtraLight * 0.30, 0.03, 1.25);

    // Half-Lambert overhead + headlamp directional ambient relief so normal maps pop in every room
    vec3 L_overhead = (uIsFlat != 0)
        ? normalize(vec3(0.32, 0.85, 0.42))
        : normalize(vec3(0.24, 0.88, 0.40));
    vec3 L_amb = normalize(mix(L_overhead, V, 0.55));
    float halfLambert = 0.5 + 0.5 * dot(N, L_amb);
    float relief = mix(0.65, 1.22, halfLambert);

    vec3 F0 = mix(vec3(0.04), albedo, metallic);

    // Subtle dielectric/metal headlamp specular highlight
    vec3 H_amb = normalize(V + L_amb);
    float NdotH_amb = max(dot(N, H_amb), 0.0);
    float specExp = mix(96.0, 10.0, roughness * roughness);
    float specGain = mix(0.32, 0.05, roughness);
    vec3 ambSpec = fresnelSchlick(NdotV, F0) * (pow(NdotH_amb, specExp) * specGain) *
                   (0.45 + 0.55 * metallic) * doomLight;

    vec3 diffuseBase = albedo * (1.0 - metallic * 0.85);
    vec3 color = (diffuseBase * doomLight * relief + ambSpec) * ao;

    // Cook-Torrance GGX dynamic point lights
    int numLights = clamp(int(uLightMeta.x + 0.5), 0, MAX_LIGHTS);
    vec3 Lo = vec3(0.0);
    for (int i = 0; i < MAX_LIGHTS; ++i) {
        if (i >= numLights) break;

        vec3 Lvec = uLightPosRad[i].xyz - vWorldPos;
        float radius = max(uLightPosRad[i].w, 1.0);
        float lDist = length(Lvec);
        if (lDist >= radius) continue;

        vec3 L = Lvec / max(lDist, 1e-4);
        float NdotL = max(dot(N, L), 0.0);
        if (NdotL <= 0.0) continue;

        float normD = lDist / radius;
        float window = max(1.0 - normD * normD, 0.0);
        float atten = window * window;
        vec3 radiance = uLightColInt[i].rgb * uLightColInt[i].w * atten;

        vec3 H = normalize(V + L);
        float NdotH = max(dot(N, H), 0.0);
        float HdotV = max(dot(H, V), 0.0);

        float NDF = distributionGGX(NdotH, roughness);
        float G = geometrySmith(NdotV, NdotL, roughness);
        vec3 F = fresnelSchlick(HdotV, F0);

        vec3 numerator = NDF * G * F;
        float denom = max(4.0 * NdotV * NdotL, 0.001);
        vec3 specular = min(numerator / denom, vec3(6.0));

        vec3 kD = (vec3(1.0) - F) * (1.0 - metallic);
        Lo += (kD * albedo * (1.0 / PI) + specular) * radiance * NdotL;
    }

    color += Lo;

    // HDR emissive glow
    color += albedo * emissive * 1.85;

    fragColor = vec4(max(color, vec3(0.0)), 1.0);
}
)GLSL";

// ============================================================================
// 3. Stencil-masked panoramic cylindrical sky (fullbright)
// ============================================================================
static const char* kSkyFS = R"GLSL(#version 300 es
precision highp float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uTexSky;
uniform float uViewAngle;
uniform float uProjX;
uniform float uProjY;
uniform float uCenterYNorm;
uniform float uSkyRepeatX;
uniform float uSkyStretch;

void main() {
    const float TWO_PI = 6.28318530718;
    vec2 ndc = vUV * 2.0 - 1.0;

    float rayAngle = uViewAngle - atan(ndc.x / max(uProjX, 1e-4));
    float u = fract((rayAngle / TWO_PI) * uSkyRepeatX);

    float relY = (ndc.y - uCenterYNorm) / max(uProjY, 1e-4);
    float v = clamp(0.5 - relY * uSkyStretch, 0.002, 0.998);

    vec3 skyCol = texture(uTexSky, vec2(u, v)).rgb;
    fragColor = vec4(skyCol, 1.0);
}
)GLSL";

// ============================================================================
// 4. Sprite shader (billboards, armor green-ramp translation, Spectre fuzz)
// ============================================================================
static const char* kSpriteVS = R"GLSL(#version 300 es
precision highp float;

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUV;

uniform mat4 uViewProj;

out vec3 vWorldPos;
out vec2 vUV;

void main() {
    vWorldPos = aPos;
    vUV = aUV;
    gl_Position = uViewProj * vec4(aPos, 1.0);
}
)GLSL";

static const char* kSpriteFS = R"GLSL(#version 300 es
precision highp float;

const int MAX_LIGHTS = 24;

in vec3 vWorldPos;
in vec2 vUV;

out vec4 fragColor;

layout(std140) uniform LightBlock {
    vec4 uLightMeta;
    vec4 uLightPosRad[MAX_LIGHTS];
    vec4 uLightColInt[MAX_LIGHTS];
};

uniform sampler2D uTexAlbedo;
uniform sampler2D uSceneColor;

uniform vec3 uCameraPos;
uniform float uSectorLight;
uniform float uExtraLight;
uniform int uFullbright;
uniform int uTranslation;
uniform int uFuzzMode;
uniform float uTime;
uniform float uAlphaCutoff;
uniform float uLightScale;
uniform vec2 uInvScreenSize;

vec3 applyTranslation(vec3 col, int mode) {
    if (mode <= 0) return col;
    float maxRB = max(col.r, col.b);
    float greenDelta = col.g - maxRB;
    if (greenDelta <= 0.02 || col.g <= 0.08) return col;

    // Match DOOM 0x70..0x7F green-ramp player armor remapping
    float mask = smoothstep(0.02, 0.14, greenDelta);
    float luma = dot(col, vec3(0.299, 0.587, 0.114));
    vec3 remapped = col;
    if (mode == 1) {
        // Gray / Indigo (0x60..0x6F)
        remapped = vec3(0.92, 0.94, 1.00) * (luma * 1.25);
    } else if (mode == 2) {
        // Brown (0x40..0x4F)
        remapped = vec3(1.15, 0.78, 0.45) * (luma * 1.15);
    } else {
        // Red (0x20..0x2F)
        remapped = vec3(1.38, 0.30, 0.24) * (luma * 1.25);
    }
    return mix(col, clamp(remapped, 0.0, 1.0), mask);
}

void main() {
    vec4 texSample = texture(uTexAlbedo, vUV);
    float alphaCutoff = (uAlphaCutoff > 0.0) ? max(uAlphaCutoff, 0.08) : 0.0;
    if (texSample.a < alphaCutoff) {
        discard;
    }

    if (uFuzzMode != 0) {
        vec2 screenUV = gl_FragCoord.xy * uInvScreenSize;
        float rowSeed = floor(gl_FragCoord.y * 0.5);
        float colSeed = floor(gl_FragCoord.x * 0.5);
        float tick = floor(uTime * 18.0);
        float n = sin(dot(vec2(colSeed, rowSeed), vec2(12.9898, 78.233)) + tick * 4.17);
        float fuzzStep = fract(n * 43758.5453) * 2.0 - 1.0;
        float fuzzOffset = fuzzStep * (uInvScreenSize.y * 3.5);
        vec2 refractedUV = clamp(screenUV + vec2(0.0, fuzzOffset), vec2(0.001), vec2(0.999));
        vec3 sceneCol = texture(uSceneColor, refractedUV).rgb * 0.62;
        fragColor = vec4(sceneCol, 1.0);
        return;
    }

    vec3 albedo = applyTranslation(texSample.rgb, uTranslation);
    if (uFullbright != 0) {
        fragColor = vec4(albedo, texSample.a);
        return;
    }

    float dist = length(uCameraPos - vWorldPos);
    float baseLight = clamp(uSectorLight + uExtraLight, 0.0, 1.0);
    float distAtten = exp(-dist * 0.00085 * (1.0 - baseLight * 0.72));
    float light = clamp(mix(baseLight * 0.45, baseLight * 1.12, distAtten) + uExtraLight * 0.30, 0.05, 1.25);

    vec3 lightAccum = vec3(light);
    if (uLightScale > 0.0) {
        int numLights = clamp(int(uLightMeta.x + 0.5), 0, MAX_LIGHTS);
        for (int i = 0; i < MAX_LIGHTS; ++i) {
            if (i >= numLights) break;
            float radius = max(uLightPosRad[i].w, 1.0);
            float lDist = length(uLightPosRad[i].xyz - vWorldPos);
            if (lDist >= radius) continue;
            float normD = lDist / radius;
            float w = max(1.0 - normD * normD, 0.0);
            lightAccum += uLightColInt[i].rgb * (uLightColInt[i].w * w * w * uLightScale * 0.35);
        }
    }

    fragColor = vec4(albedo * lightAccum, texSample.a);
}
)GLSL";

// ============================================================================
// 5. 2D RGBA8 overlay compositor (edge-directed EPX/xBR-style upscaling)
//    Preserves crisp pixel borders & smooth diagonals without blurring shadow alpha.
// ============================================================================
static const char* kOverlay2dFS = R"GLSL(#version 300 es
precision highp float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uTexOverlay;
uniform vec2 uTexSize;
uniform int uApplyPaletteEffects;
uniform vec4 uTintColor;
uniform int uInvuln;
uniform float uGamma;

float overlayDist(vec4 c1, vec4 c2) {
    vec3 d = (c1.rgb - c2.rgb) * 255.0;
    float da = (c1.a - c2.a) * 255.0;
    return dot(d * d, vec3(3.0, 4.0, 2.0)) + da * da * 6.0;
}

vec4 fetchRgba(ivec2 coord, ivec2 maxCoord) {
    return texelFetch(uTexOverlay, clamp(coord, ivec2(0), maxCoord), 0);
}

void main() {
    // Flip Y for top-down CPU RGBA overlay buffer
    vec2 topDownUV = vec2(vUV.x, 1.0 - vUV.y);
    ivec2 maxCoord = max(ivec2(uTexSize) - ivec2(1), ivec2(0));
    vec2 srcPos = topDownUV * uTexSize;
    ivec2 ec = clamp(ivec2(floor(srcPos)), ivec2(0), maxCoord);

    vec4 E = fetchRgba(ec, maxCoord);

    // Keep translucent shadow/UI alpha completely crisp without neighbor bleed.
    bool preserveAlpha = (E.a > 0.01 && E.a < 0.99);
    vec3 outRgb = E.rgb;
    float outAlpha = E.a;

    if (!preserveAlpha) {
        vec4 B = fetchRgba(ec + ivec2( 0, -1), maxCoord);
        vec4 H = fetchRgba(ec + ivec2( 0,  1), maxCoord);
        vec4 D = fetchRgba(ec + ivec2(-1,  0), maxCoord);
        vec4 F = fetchRgba(ec + ivec2( 1,  0), maxCoord);

        bool uniformCross = (overlayDist(E, B) < 0.5 && overlayDist(E, H) < 0.5 &&
                             overlayDist(E, D) < 0.5 && overlayDist(E, F) < 0.5);

        if (!uniformCross) {
            vec4 A = fetchRgba(ec + ivec2(-1, -1), maxCoord);
            vec4 C = fetchRgba(ec + ivec2( 1, -1), maxCoord);
            vec4 G = fetchRgba(ec + ivec2(-1,  1), maxCoord);
            vec4 I = fetchRgba(ec + ivec2( 1,  1), maxCoord);

            vec2 sub = fract(srcPos);
            bool left = (sub.x < 0.5);
            bool top  = (sub.y < 0.5);

            vec4 n1, n2, corner, s1, s2;
            if (left && top) {
                n1 = D; n2 = B; corner = A; s1 = G; s2 = C;
            } else if (!left && top) {
                n1 = F; n2 = B; corner = C; s1 = I; s2 = A;
            } else if (left && !top) {
                n1 = D; n2 = H; corner = G; s1 = A; s2 = I;
            } else {
                n1 = F; n2 = H; corner = I; s1 = C; s2 = G;
            }

            // Smooth opaque diagonals while keeping transparent corners un-blurred
            if (n1.a > 0.95 && n2.a > 0.95) {
                float d_12 = overlayDist(n1, n2);
                float d_ec = overlayDist(E, corner);
                float d_e1 = overlayDist(E, n1);
                float d_e2 = overlayDist(E, n2);
                if (d_12 < d_ec && d_12 < 9500.0 && d_e1 > d_12 && d_e2 > d_12) {
                    vec3 diag = 0.5 * (n1.rgb + n2.rgb);
                    bool strong = (overlayDist(n1, s1) < 4000.0 || overlayDist(n2, s2) < 4000.0);
                    if (E.a > 0.95) {
                        outRgb = strong ? (0.75 * diag + 0.25 * E.rgb) : (0.5 * diag + 0.5 * E.rgb);
                    } else if (strong) {
                        // Fill sharp stepped diagonal silhouette pixel on transparent edge
                        outRgb = diag;
                        outAlpha = 1.0;
                    }
                }
            }
        }
    }

    if (outAlpha <= 0.004) {
        discard;
    }

    if (uApplyPaletteEffects != 0) {
        if (uInvuln != 0) {
            float luma = dot(outRgb, vec3(0.299, 0.587, 0.114));
            outRgb = vec3(1.0 - luma);
        }
        outRgb = mix(outRgb, uTintColor.rgb, clamp(uTintColor.a, 0.0, 1.0));
        outRgb = pow(max(outRgb, vec3(0.0)), vec3(1.0 / max(uGamma, 0.1)));
    }

    fragColor = vec4(outRgb, outAlpha);
}
)GLSL";

// ============================================================================
// 6. HDR bloom bright-pass extraction (luminance > 0.90)
// ============================================================================
static const char* kBloomExtractFS = R"GLSL(#version 300 es
precision highp float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uSceneTex;
uniform float uThreshold;

void main() {
    vec3 col = texture(uSceneTex, vUV).rgb;
    float lum = dot(col, vec3(0.2126, 0.7152, 0.0722));
    float knee = 0.15;
    float soft = clamp((lum - uThreshold + knee) / (2.0 * knee), 0.0, 1.0);
    float contrib = max(lum - uThreshold, 0.0) + soft * soft * knee * 0.25;
    vec3 bright = (lum > 1e-4) ? (col * (contrib / lum)) : vec3(0.0);
    fragColor = vec4(min(bright, vec3(4.0)), 1.0);
}
)GLSL";

// ============================================================================
// 7. Separable 9-tap Gaussian blur
// ============================================================================
static const char* kBloomBlurFS = R"GLSL(#version 300 es
precision highp float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uTex;
uniform vec2 uDirection;

void main() {
    const float w0 = 0.2270270270;
    const float w1 = 0.1945945946;
    const float w2 = 0.1216216216;
    const float w3 = 0.0540540541;
    const float w4 = 0.0162162162;

    vec3 sum = texture(uTex, vUV).rgb * w0;
    sum += texture(uTex, vUV + uDirection * 1.0).rgb * w1;
    sum += texture(uTex, vUV - uDirection * 1.0).rgb * w1;
    sum += texture(uTex, vUV + uDirection * 2.0).rgb * w2;
    sum += texture(uTex, vUV - uDirection * 2.0).rgb * w2;
    sum += texture(uTex, vUV + uDirection * 3.0).rgb * w3;
    sum += texture(uTex, vUV - uDirection * 3.0).rgb * w3;
    sum += texture(uTex, vUV + uDirection * 4.0).rgb * w4;
    sum += texture(uTex, vUV - uDirection * 4.0).rgb * w4;

    fragColor = vec4(sum, 1.0);
}
)GLSL";

// ============================================================================
// 8. Final post-process (scene + bloom, shoulder tone-map, invuln, tint, gamma)
// ============================================================================
static const char* kPostProcessFS = R"GLSL(#version 300 es
precision highp float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uSceneTex;
uniform sampler2D uBloomTex;
uniform float uBloomStrength;
uniform vec4 uTintColor;
uniform int uInvuln;
uniform float uGamma;

void main() {
    vec3 scene = texture(uSceneTex, vUV).rgb;
    vec3 bloom = texture(uBloomTex, vUV).rgb;
    vec3 color = max(scene + bloom * uBloomStrength, vec3(0.0));

    // C1-continuous Reinhard shoulder tone-map: preserves DOOM midtones <= 0.75
    // while rolling off HDR emissives smoothly toward 1.0.
    vec3 shoulder = max(color - vec3(0.75), vec3(0.0));
    color = min(color, vec3(0.75)) + 0.25 * (shoulder / (shoulder + vec3(0.25)));

    // Invulnerability (fixedcolormap == 32): inverted grayscale
    if (uInvuln != 0) {
        float luma = dot(color, vec3(0.299, 0.587, 0.114));
        color = vec3(1.0 - luma);
    }

    // DOOM st_palette tint (pain / pickup / radsuit)
    color = mix(color, uTintColor.rgb, clamp(uTintColor.a, 0.0, 1.0));

    // Gamma adjustment
    float invGamma = 1.0 / max(uGamma, 0.1);
    color = pow(max(color, vec3(0.0)), vec3(invGamma));

    fragColor = vec4(color, 1.0);
}
)GLSL";

// ============================================================================
// 9. GPU column melt wipe (160 normalized column offsets matching f_wipe.c)
// ============================================================================
static const char* kWipeFS = R"GLSL(#version 300 es
precision highp float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uTexStart;
uniform sampler2D uTexEnd;
uniform float uMeltY[160];

void main() {
    int col = clamp(int(floor(vUV.x * 160.0)), 0, 159);
    float offset = clamp(uMeltY[col], 0.0, 1.0);
    // In GL bottom-up UVs, top of screen is vUV.y = 1.0.
    float distFromTop = 1.0 - vUV.y;
    if (distFromTop < offset) {
        fragColor = texture(uTexEnd, vUV);
    } else {
        vec2 startUV = vec2(vUV.x, clamp(vUV.y + offset, 0.0, 1.0));
        fragColor = texture(uTexStart, startUV);
    }
}
)GLSL";

// ============================================================================
// Init / Shutdown
// ============================================================================
bool GLShaders_Init(GLShaders* out)
{
    if (!out) return false;
    GLShaders_Shutdown(out);

    // 1. swPresent
    out->swPresent.prog = LinkProgram(kFullscreenVS, kSwPresentFS, "swPresent");
    if (!out->swPresent.prog) goto fail;
    out->swPresent.uTex = glGetUniformLocation(out->swPresent.prog, "uTex");
    out->swPresent.uTexSize = glGetUniformLocation(out->swPresent.prog, "uTexSize");
    out->swPresent.uUpscaleMode = glGetUniformLocation(out->swPresent.prog, "uUpscaleMode");
    glUseProgram(out->swPresent.prog);
    if (out->swPresent.uTex >= 0) glUniform1i(out->swPresent.uTex, 0);

    // 2. worldPbr
    out->worldPbr.prog = LinkProgram(kWorldPbrVS, kWorldPbrFS, "worldPbr");
    if (!out->worldPbr.prog) goto fail;
    out->worldPbr.uViewProj = glGetUniformLocation(out->worldPbr.prog, "uViewProj");
    out->worldPbr.uPlaneHeight = glGetUniformLocation(out->worldPbr.prog, "uPlaneHeight");
    out->worldPbr.uUsePlaneHeight = glGetUniformLocation(out->worldPbr.prog, "uUsePlaneHeight");
    out->worldPbr.uSectorLight = glGetUniformLocation(out->worldPbr.prog, "uSectorLight");
    out->worldPbr.uFakeContrast = glGetUniformLocation(out->worldPbr.prog, "uFakeContrast");
    out->worldPbr.uExtraLight = glGetUniformLocation(out->worldPbr.prog, "uExtraLight");
    out->worldPbr.uCameraPos = glGetUniformLocation(out->worldPbr.prog, "uCameraPos");
    out->worldPbr.uFogScale = glGetUniformLocation(out->worldPbr.prog, "uFogScale");
    out->worldPbr.uHasNormalMap = glGetUniformLocation(out->worldPbr.prog, "uHasNormalMap");
    out->worldPbr.uHasOrmMap = glGetUniformLocation(out->worldPbr.prog, "uHasOrmMap");
    out->worldPbr.uTexAlbedo = glGetUniformLocation(out->worldPbr.prog, "uTexAlbedo");
    out->worldPbr.uTexNormal = glGetUniformLocation(out->worldPbr.prog, "uTexNormal");
    out->worldPbr.uTexOrm = glGetUniformLocation(out->worldPbr.prog, "uTexOrm");
    out->worldPbr.uIsFlat = glGetUniformLocation(out->worldPbr.prog, "uIsFlat");
    out->worldPbr.uNormalFlip = glGetUniformLocation(out->worldPbr.prog, "uNormalFlip");
    out->worldPbr.uAlphaTest = glGetUniformLocation(out->worldPbr.prog, "uAlphaTest");
    out->worldPbr.lightBlockIndex = glGetUniformBlockIndex(out->worldPbr.prog, "LightBlock");
    if (out->worldPbr.lightBlockIndex != GL_INVALID_INDEX) {
        glUniformBlockBinding(out->worldPbr.prog, out->worldPbr.lightBlockIndex, GL_LIGHT_UBO_BINDING);
    }
    glUseProgram(out->worldPbr.prog);
    if (out->worldPbr.uTexAlbedo >= 0) glUniform1i(out->worldPbr.uTexAlbedo, 0);
    if (out->worldPbr.uTexNormal >= 0) glUniform1i(out->worldPbr.uTexNormal, 1);
    if (out->worldPbr.uTexOrm >= 0) glUniform1i(out->worldPbr.uTexOrm, 2);
    if (out->worldPbr.uNormalFlip >= 0) glUniform1f(out->worldPbr.uNormalFlip, 1.0f);

    // 3. sky
    out->sky.prog = LinkProgram(kFullscreenVS, kSkyFS, "sky");
    if (!out->sky.prog) goto fail;
    out->sky.uViewAngle = glGetUniformLocation(out->sky.prog, "uViewAngle");
    out->sky.uProjX = glGetUniformLocation(out->sky.prog, "uProjX");
    out->sky.uProjY = glGetUniformLocation(out->sky.prog, "uProjY");
    out->sky.uCenterYNorm = glGetUniformLocation(out->sky.prog, "uCenterYNorm");
    out->sky.uSkyRepeatX = glGetUniformLocation(out->sky.prog, "uSkyRepeatX");
    out->sky.uTexSky = glGetUniformLocation(out->sky.prog, "uTexSky");
    out->sky.uSkyStretch = glGetUniformLocation(out->sky.prog, "uSkyStretch");
    glUseProgram(out->sky.prog);
    if (out->sky.uTexSky >= 0) glUniform1i(out->sky.uTexSky, 0);

    // 4. sprite
    out->sprite.prog = LinkProgram(kSpriteVS, kSpriteFS, "sprite");
    if (!out->sprite.prog) goto fail;
    out->sprite.uViewProj = glGetUniformLocation(out->sprite.prog, "uViewProj");
    out->sprite.uCameraPos = glGetUniformLocation(out->sprite.prog, "uCameraPos");
    out->sprite.uSectorLight = glGetUniformLocation(out->sprite.prog, "uSectorLight");
    out->sprite.uExtraLight = glGetUniformLocation(out->sprite.prog, "uExtraLight");
    out->sprite.uFullbright = glGetUniformLocation(out->sprite.prog, "uFullbright");
    out->sprite.uTranslation = glGetUniformLocation(out->sprite.prog, "uTranslation");
    out->sprite.uFuzzMode = glGetUniformLocation(out->sprite.prog, "uFuzzMode");
    out->sprite.uTime = glGetUniformLocation(out->sprite.prog, "uTime");
    out->sprite.uAlphaCutoff = glGetUniformLocation(out->sprite.prog, "uAlphaCutoff");
    out->sprite.uLightScale = glGetUniformLocation(out->sprite.prog, "uLightScale");
    out->sprite.uTexAlbedo = glGetUniformLocation(out->sprite.prog, "uTexAlbedo");
    out->sprite.uSceneColor = glGetUniformLocation(out->sprite.prog, "uSceneColor");
    out->sprite.uInvScreenSize = glGetUniformLocation(out->sprite.prog, "uInvScreenSize");
    out->sprite.lightBlockIndex = glGetUniformBlockIndex(out->sprite.prog, "LightBlock");
    if (out->sprite.lightBlockIndex != GL_INVALID_INDEX) {
        glUniformBlockBinding(out->sprite.prog, out->sprite.lightBlockIndex, GL_LIGHT_UBO_BINDING);
    }
    glUseProgram(out->sprite.prog);
    if (out->sprite.uTexAlbedo >= 0) glUniform1i(out->sprite.uTexAlbedo, 0);
    if (out->sprite.uSceneColor >= 0) glUniform1i(out->sprite.uSceneColor, 1);

    // 5. overlay2d
    out->overlay2d.prog = LinkProgram(kFullscreenVS, kOverlay2dFS, "overlay2d");
    if (!out->overlay2d.prog) goto fail;
    out->overlay2d.uTexOverlay = glGetUniformLocation(out->overlay2d.prog, "uTexOverlay");
    out->overlay2d.uTexSize = glGetUniformLocation(out->overlay2d.prog, "uTexSize");
    out->overlay2d.uApplyPaletteEffects = glGetUniformLocation(out->overlay2d.prog, "uApplyPaletteEffects");
    out->overlay2d.uTintColor = glGetUniformLocation(out->overlay2d.prog, "uTintColor");
    out->overlay2d.uInvuln = glGetUniformLocation(out->overlay2d.prog, "uInvuln");
    out->overlay2d.uGamma = glGetUniformLocation(out->overlay2d.prog, "uGamma");
    glUseProgram(out->overlay2d.prog);
    if (out->overlay2d.uTexOverlay >= 0) glUniform1i(out->overlay2d.uTexOverlay, 0);
    if (out->overlay2d.uTexSize >= 0) glUniform2f(out->overlay2d.uTexSize, 320.0f, 200.0f);
    if (out->overlay2d.uGamma >= 0) glUniform1f(out->overlay2d.uGamma, 1.0f);

    // 6. bloomExtract
    out->bloomExtract.prog = LinkProgram(kFullscreenVS, kBloomExtractFS, "bloomExtract");
    if (!out->bloomExtract.prog) goto fail;
    out->bloomExtract.uSceneTex = glGetUniformLocation(out->bloomExtract.prog, "uSceneTex");
    out->bloomExtract.uThreshold = glGetUniformLocation(out->bloomExtract.prog, "uThreshold");
    glUseProgram(out->bloomExtract.prog);
    if (out->bloomExtract.uSceneTex >= 0) glUniform1i(out->bloomExtract.uSceneTex, 0);
    if (out->bloomExtract.uThreshold >= 0) glUniform1f(out->bloomExtract.uThreshold, 0.90f);

    // 7. bloomBlur
    out->bloomBlur.prog = LinkProgram(kFullscreenVS, kBloomBlurFS, "bloomBlur");
    if (!out->bloomBlur.prog) goto fail;
    out->bloomBlur.uTex = glGetUniformLocation(out->bloomBlur.prog, "uTex");
    out->bloomBlur.uDirection = glGetUniformLocation(out->bloomBlur.prog, "uDirection");
    glUseProgram(out->bloomBlur.prog);
    if (out->bloomBlur.uTex >= 0) glUniform1i(out->bloomBlur.uTex, 0);

    // 8. postProcess
    out->postProcess.prog = LinkProgram(kFullscreenVS, kPostProcessFS, "postProcess");
    if (!out->postProcess.prog) goto fail;
    out->postProcess.uSceneTex = glGetUniformLocation(out->postProcess.prog, "uSceneTex");
    out->postProcess.uBloomTex = glGetUniformLocation(out->postProcess.prog, "uBloomTex");
    out->postProcess.uBloomStrength = glGetUniformLocation(out->postProcess.prog, "uBloomStrength");
    out->postProcess.uTintColor = glGetUniformLocation(out->postProcess.prog, "uTintColor");
    out->postProcess.uInvuln = glGetUniformLocation(out->postProcess.prog, "uInvuln");
    out->postProcess.uGamma = glGetUniformLocation(out->postProcess.prog, "uGamma");
    glUseProgram(out->postProcess.prog);
    if (out->postProcess.uSceneTex >= 0) glUniform1i(out->postProcess.uSceneTex, 0);
    if (out->postProcess.uBloomTex >= 0) glUniform1i(out->postProcess.uBloomTex, 1);
    if (out->postProcess.uBloomStrength >= 0) glUniform1f(out->postProcess.uBloomStrength, 0.35f);
    if (out->postProcess.uGamma >= 0) glUniform1f(out->postProcess.uGamma, 1.0f);

    // 9. wipe
    out->wipe.prog = LinkProgram(kFullscreenVS, kWipeFS, "wipe");
    if (!out->wipe.prog) goto fail;
    out->wipe.uTexStart = glGetUniformLocation(out->wipe.prog, "uTexStart");
    out->wipe.uTexEnd = glGetUniformLocation(out->wipe.prog, "uTexEnd");
    out->wipe.uMeltY = glGetUniformLocation(out->wipe.prog, "uMeltY");
    if (out->wipe.uMeltY < 0) {
        out->wipe.uMeltY = glGetUniformLocation(out->wipe.prog, "uMeltY[0]");
    }
    glUseProgram(out->wipe.prog);
    if (out->wipe.uTexStart >= 0) glUniform1i(out->wipe.uTexStart, 0);
    if (out->wipe.uTexEnd >= 0) glUniform1i(out->wipe.uTexEnd, 1);

    glUseProgram(0);
    out->initialized = true;
    LOGI("All 9 GLES3 shaders compiled and linked successfully");
    return true;

fail:
    glUseProgram(0);
    GLShaders_Shutdown(out);
    return false;
}

static void DeleteProg(GLuint& prog)
{
    if (prog != 0) {
        glDeleteProgram(prog);
        prog = 0;
    }
}

void GLShaders_Shutdown(GLShaders* shaders)
{
    if (!shaders) return;

    DeleteProg(shaders->swPresent.prog);
    DeleteProg(shaders->worldPbr.prog);
    DeleteProg(shaders->sky.prog);
    DeleteProg(shaders->sprite.prog);
    DeleteProg(shaders->overlay2d.prog);
    DeleteProg(shaders->bloomExtract.prog);
    DeleteProg(shaders->bloomBlur.prog);
    DeleteProg(shaders->postProcess.prog);
    DeleteProg(shaders->wipe.prog);

    if (s_activeShaders == shaders) {
        s_activeShaders = nullptr;
    }

    *shaders = GLShaders{};
}
