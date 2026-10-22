// Shader bytecode inspection: the constant table (CTAB) the HLSL compiler leaves in every shader the game creates.
//
// Split/Second's shaders are compiled with D3DX (HLSL 9.26.952.2844) and keep their constant tables, so every constant has a name:
// that is how shaders are identified (never by creation order, which differs from run to run).
#pragma once
#include "common.h"

struct ShaderConstant {
    std::string name;
    WORD regSet = 0; // D3DXREGISTER_SET: 0 bool, 1 int4, 2 float4, 3 sampler
    WORD reg = 0, count = 0;
};

struct ShaderInfo {
    int id = 0;
    bool pixel = false;
    DWORD hash = 0;        // FNV-1a of the bytecode: the same shader has the same hash in every run
    DWORD codeHash = 0;    // the same over the instructions only (no comment blocks: constant table, compiler name): the same shader compiled by another build of the game's tools keeps it
    DWORD tokenCount = 0;  // length of the bytecode in DWORDs (version token to end token)
    WORD version = 0;      // 0x0300 = 3.0
    std::string target;    // "vs_3_0" ...
    std::vector<ShaderConstant> constants;
    std::string signature; // the sorted constant names (no registers): the shaders of one material family share it
    // constants every part of the mod asks about, resolved once at creation (0xFFFF = not present)
    WORD regViewProj = 0xFFFF;   // "TransViewProj" (VS c33, 4 registers)
    WORD regCameraPos = 0xFFFF;  // "WorldCameraPos"
    WORD regLocalViewProj = 0xFFFF; // "deferred_lighting_LocalViewProj" (VS): the light volume's own view-projection (row-vector layout)
    WORD regInvViewProj = 0xFFFF;   // "sslighting_matInvViewProj" (PS): clip -> world for the position lookup from depth (row-vector layout)
    WORD regSoftDepth = 0xFFFF;     // sampler "StandardParticle_SceneDepthTex" (PS): the depth the soft particles fade against
    WORD regFrustumCorners = 0xFFFF; // "QuadRenderer_FrustumCorners" (VS of the full-screen passes): world-space rays through the 4 corners of the picture, used to find positions from depth
    WORD regViewProjPs = 0xFFFF;    // PS "ViewProj" (4 registers) of the floor material (PodReflection): projects the reflected point to look up the reflection image
    WORD regReflCam = 0xFFFF;       // PS "PodReflection_reflectedCameraPos": the camera position reflected in the floor plane
    WORD regReflPlane = 0xFFFF;     // PS "PodReflection_reflectionPlaneNormal" (xyz = normal)
    WORD regMbMatrices = 0xFFFF;    // PS "MB_matMotion360": 32 motion matrices (128 registers, rows), chosen per pixel by the motion id in the source picture's alpha
    WORD regMbParams = 0xFFFF;      // PS "MB_motionBlurParams": x = 1/64 (sample spacing), y = strength
    WORD regMbSource = 0xFFFF;      // PS sampler of the picture a motion blur pass blurs (MB_motionBlurSourceImage, ScrVelBlur_SceneTexture, ...)
    WORD regVigParams = 0xFFFF;     // PS "ss_gradient_and_vignette_vigParams" (the colour grading pass with the vignette)
    WORD regUvOffsetScale = 0xFFFF; // PS "sspostprocessing_uvOffsetAndScale" of that pass
    WORD regFlareVp = 0xFFFF;       // VS "ViewProj" (3 registers: x, y, w rows) of the lens flare ghost passes
    bool isZtexBlend = false;       // PS "blend_using_ztex_SceneDepth": sprites blended against the scene depth (the lens flare sources)
    bool isShaftBright = false;     // PS: the light shafts' bright pass (constants LightShaftsBrightPass_*): the first pass of the shafts effect (research: the draw that starts a capture)
    bool isSky = false;             // PS: the sky dome (constants Sky_0_*): a camera-centred mesh that has to look infinitely far in both eyes
    bool hasViewProj = false, hasInvViewProj = false;
};

// Walk the token stream of a shader and fill in everything above.  False when it does not look like a shader.
bool ParseShader(const DWORD* fn, bool pixel, ShaderInfo* out);
// "float4", "sampler", ... for a D3DXREGISTER_SET value.
const char* RegSetName(WORD regSet);
// Case-insensitive substring test used for the "interesting" constants of the capture log.
bool NameContains(const std::string& name, const char* needle);
