// Shader bytecode inspection: the constant table (CTAB) of every shader.  See ctab.h.
#include "ctab.h"
#include <algorithm>

const char* RegSetName(WORD regSet)
{
    switch (regSet) {
        case 0: return "bool";
        case 1: return "int4";
        case 2: return "float4";
        case 3: return "sampler";
    }
    return "?";
}

bool NameContains(const std::string& name, const char* needle)
{
    size_t n = strlen(needle);
    if (name.size() < n)
        return false;
    for (size_t i = 0; i + n <= name.size(); i++)
        if (_strnicmp(name.c_str() + i, needle, n) == 0)
            return true;
    return false;
}

static void ParseCtab(const DWORD* token, DWORD length, ShaderInfo* out)
{
    // token[0] = comment header, token[1] = 'CTAB', the table starts at token + 2; offsets inside it are relative to token + 2
    const BYTE* base = (const BYTE*)(token + 2);
    const BYTE* end = (const BYTE*)(token + 1 + length);
    if (base + 28 > end)
        return;
    DWORD creator = *(const DWORD*)(base + 4);
    (void)creator;
    DWORD constantCount = *(const DWORD*)(base + 12);
    DWORD infoOffset = *(const DWORD*)(base + 16);
    DWORD targetOffset = *(const DWORD*)(base + 24);
    if (targetOffset && base + targetOffset < end)
        out->target = (const char*)(base + targetOffset);
    for (DWORD i = 0; i < constantCount && i < 512; i++) {
        const BYTE* entry = base + infoOffset + i * 20;
        if (entry + 20 > end)
            break;
        DWORD nameOffset = *(const DWORD*)(entry + 0);
        if (base + nameOffset >= end)
            continue;
        ShaderConstant constant;
        constant.name = (const char*)(base + nameOffset);
        constant.regSet = *(const WORD*)(entry + 4);
        constant.reg = *(const WORD*)(entry + 6);
        constant.count = *(const WORD*)(entry + 8);
        out->constants.push_back(constant);
    }
}

bool ParseShader(const DWORD* fn, bool pixel, ShaderInfo* out)
{
    if (!fn)
        return false;
    DWORD version = fn[0];
    if ((version >> 16) != (pixel ? 0xFFFF : 0xFFFE))
        return false; // not a pixel/vertex shader version token
    out->pixel = pixel;
    out->version = (WORD)(version & 0xFFFF);
    DWORD hash = 2166136261u, codeHash = 2166136261u;
    const DWORD* token = fn;
    DWORD count = 0;
    for (; count < 40000; count++) {
        DWORD word = *token;
        hash = (hash ^ word) * 16777619u;
        bool comment = count > 0 && (word & 0xFFFF) == 0xFFFE;
        if (!comment)
            codeHash = (codeHash ^ word) * 16777619u;
        if (count > 0 && word == 0x0000FFFF) { // END token
            count++;
            break;
        }
        if (count > 0 && (word & 0xFFFF) == 0xFFFE) { // comment block: skip by its length
            DWORD length = (word >> 16) & 0x7FFF;
            if (length >= 2 && token[1] == 0x42415443 /*'CTAB'*/)
                ParseCtab(token, length, out);
            for (DWORD k = 1; k <= length; k++)
                hash = (hash ^ token[k]) * 16777619u;
            token += 1 + length;
            count += length;
            continue;
        }
        if (count == 0)
            token++;
        else
            token += 1 + ((word >> 24) & 0xF);
    }
    out->hash = hash;
    out->codeHash = codeHash;
    out->tokenCount = count;
    std::vector<std::string> names;
    for (const ShaderConstant& c : out->constants)
        names.push_back(c.name);
    std::sort(names.begin(), names.end());
    for (const std::string& n : names) {
        out->signature += n;
        out->signature += ',';
    }
    for (const ShaderConstant& c : out->constants) {
        if (_stricmp(c.name.c_str(), "TransViewProj") == 0 && c.count == 4) {
            out->regViewProj = c.reg;
            out->hasViewProj = true;
        } else if (_stricmp(c.name.c_str(), "WorldCameraPos") == 0)
            out->regCameraPos = c.reg;
        else if (_stricmp(c.name.c_str(), "deferred_lighting_LocalViewProj") == 0 && c.count == 4)
            out->regLocalViewProj = c.reg;
        else if (_stricmp(c.name.c_str(), "StandardParticle_SceneDepthTex") == 0 && c.regSet == 3)
            out->regSoftDepth = c.reg;
        else if (_stricmp(c.name.c_str(), "PodReflection_reflectedCameraPos") == 0)
            out->regReflCam = c.reg;
        else if (_stricmp(c.name.c_str(), "PodReflection_reflectionPlaneNormal") == 0)
            out->regReflPlane = c.reg;
        else if (c.regSet == 3 && (_stricmp(c.name.c_str(), "MB_motionBlurSourceImage") == 0 || _stricmp(c.name.c_str(), "ScrVelBlur_SceneTexture") == 0 ||
                                   _stricmp(c.name.c_str(), "SimpleMotionBlur_SceneTexture") == 0 || _stricmp(c.name.c_str(), "MotionBlurNoisePass_highImage") == 0))
            out->regMbSource = c.reg;
        else if (_stricmp(c.name.c_str(), "MB_matMotion360") == 0 && c.count == 128 && c.regSet == 2)
            out->regMbMatrices = c.reg;
        else if (_stricmp(c.name.c_str(), "MB_motionBlurParams") == 0 && c.regSet == 2)
            out->regMbParams = c.reg;
        else if (_stricmp(c.name.c_str(), "QuadRenderer_FrustumCorners") == 0 && c.count == 4)
            out->regFrustumCorners = c.reg;
        else if (_stricmp(c.name.c_str(), "sslighting_matInvViewProj") == 0 && c.count == 4)
            out->regInvViewProj = c.reg;
        else if (NameContains(c.name, "InvViewProj") || NameContains(c.name, "InvVP"))
            out->hasInvViewProj = true;
    }
    {
        bool flareVs = false;
        WORD flareVp = 0xFFFF;
        for (const ShaderConstant& c : out->constants) {
            if (c.name.compare(0, 24, "LensFlare_Aberration_Pas") == 0 && !pixel)
                flareVs = true;
            else if (_stricmp(c.name.c_str(), "ViewProj") == 0 && c.count == 3 && c.regSet == 2 && !pixel)
                flareVp = c.reg;
            else if (_stricmp(c.name.c_str(), "ss_gradient_and_vignette_vigParams") == 0 && pixel)
                out->regVigParams = c.reg;
            else if (_stricmp(c.name.c_str(), "sspostprocessing_uvOffsetAndScale") == 0 && pixel)
                out->regUvOffsetScale = c.reg;
            else if (_stricmp(c.name.c_str(), "blend_using_ztex_SceneDepth") == 0 && pixel)
                out->isZtexBlend = true;
        }
        if (flareVs)
            out->regFlareVp = flareVp;
        if (out->regVigParams == 0xFFFF)
            out->regUvOffsetScale = 0xFFFF;
    }
    if (pixel)
        for (const ShaderConstant& c : out->constants) {
            if (_strnicmp(c.name.c_str(), "Sky_", 4) == 0)
                out->isSky = true;
            else if (_strnicmp(c.name.c_str(), "LightShaftsBrightPass_", 22) == 0)
                out->isShaftBright = true;
        }
    if (pixel) {
        bool floor = false;
        WORD vp = 0xFFFF;
        for (const ShaderConstant& c : out->constants) {
            if (_stricmp(c.name.c_str(), "PodReflection_reflectionBlurTexture") == 0)
                floor = true;
            else if (_stricmp(c.name.c_str(), "ViewProj") == 0 && c.count == 4 && c.regSet == 2)
                vp = c.reg;
        }
        if (floor)
            out->regViewProjPs = vp;
    }
    return true;
}
