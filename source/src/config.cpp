// SplitSecondVR.ini settings.  Every key has a default; see config.h.
#include "config.h"
#include "core.h"

Config g_cfg;
static std::string IniFilePath()
{
    return std::string(g_modDir) + "SplitSecondVR.ini";
}
static double ReadIniDouble(const char* section, const char* key, double defaultValue)
{
    char buf[64];
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), IniFilePath().c_str());
    return buf[0] ? atof(buf) : defaultValue;
}
static int ReadIniInt(const char* section, const char* key, int defaultValue)
{
    char buf[64];
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), IniFilePath().c_str());
    return buf[0] ? (int)strtol(buf, NULL, 0) : defaultValue;
}
// Api: openvr / openxr.  Anything else is read as the default, openvr.
static int ReadIniApi(const char* section, const char* key, int defaultValue)
{
    char buf[64];
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), IniFilePath().c_str());
    if (!buf[0])
        return defaultValue;
    return _stricmp(buf, "openxr") == 0 ? kVrApiOpenXr : kVrApiOpenVr;
}
// Resolution=WIDTHxHEIGHT (3840x2160; an x, X, * or , between the numbers).  False when the key is missing or is not two sizes of at least 320 x 200.
static bool ReadIniResolution(const char* section, const char* key, int* width, int* height)
{
    char buf[64];
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), IniFilePath().c_str());
    char* end = NULL;
    long w = strtol(buf, &end, 10);
    if (!end || end == buf || (*end != 'x' && *end != 'X' && *end != '*' && *end != ','))
        return false;
    char* second = end + 1;
    long h = strtol(second, &end, 10);
    if (end == second || w < 320 || h < 200 || w > 16384 || h > 16384)
        return false;
    *width = (int)w;
    *height = (int)h;
    return true;
}
// DesktopView: off / left / right / both (the numbers 0 to 3 as well); anything else is read as the default, off.
static int ReadIniDesktopView(const char* section, const char* key, int defaultValue)
{
    char buf[64];
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), IniFilePath().c_str());
    if (!buf[0])
        return defaultValue;
    if (!_stricmp(buf, "off"))
        return 0;
    if (!_stricmp(buf, "left"))
        return 1;
    if (!_stricmp(buf, "right"))
        return 2;
    if (!_stricmp(buf, "both"))
        return 3;
    int number = (int)strtol(buf, NULL, 0);
    return number >= 0 && number <= 3 ? number : defaultValue;
}
// A text value (a path), without the quotes it may be written in.  buf holds the default when the key is missing.
static void ReadIniString(const char* section, const char* key, const char* defaultValue, char* buf, DWORD size)
{
    char text[MAX_PATH];
    GetPrivateProfileStringA(section, key, "", text, sizeof(text), IniFilePath().c_str());
    if (!text[0]) {
        strncpy(buf, defaultValue, size - 1);
        buf[size - 1] = 0;
        return;
    }
    size_t length = strlen(text);
    if (length >= 2 && text[0] == '"' && text[length - 1] == '"') {
        text[length - 1] = 0;
        memmove(text, text + 1, length - 1);
    }
    strncpy(buf, text, size - 1);
    buf[size - 1] = 0;
}
void LoadConfig()
{
    g_cfg.enabled = ReadIniInt("General", "Enabled", 1);
    g_cfg.log = ReadIniInt("General", "Log", 0);

    // Stereo is the one switch for everything VR: 0 = the plain game (no SteamVR session, no shared-texture device, no wider culling); the frame rate option still works.
    g_cfg.stereo = ReadIniInt("VR", "Stereo", 1);
    const int stereo = g_cfg.stereo;
    g_cfg.vrApi = ReadIniApi("VR", "Api", kVrApiOpenVr);
    ReadIniString("VR", "OpenXRRuntime", "", g_cfg.openxrRuntime, sizeof(g_cfg.openxrRuntime));
    g_cfg.desktopView = ReadIniDesktopView("VR", "DesktopView", 0);
    g_cfg.upscale = stereo ? ReadIniInt("VR", "Upscale", 0) : 0;
    g_cfg.upscaleFactor = ReadIniDouble("VR", "UpscaleFactor", 1.5);
    g_cfg.upscaleSharpness = ReadIniDouble("VR", "UpscaleSharpness", 0.75);
    if (g_cfg.upscaleFactor < 1.0)
        g_cfg.upscaleFactor = 1.0;
    if (g_cfg.upscaleFactor > 4.0)
        g_cfg.upscaleFactor = 4.0;
    if (g_cfg.upscaleSharpness < 0.0)
        g_cfg.upscaleSharpness = 0.0;
    if (g_cfg.upscaleSharpness > 1.0)
        g_cfg.upscaleSharpness = 1.0;
    g_cfg.vrHeadless = ReadIniInt("VR", "Headless", 0);
    g_cfg.ipd = ReadIniDouble("VR", "Ipd", 0.064);
    g_cfg.fakeHeadYaw = ReadIniDouble("VR", "FakeHeadYaw", 0.0);
    g_cfg.fakeHeadPitch = ReadIniDouble("VR", "FakeHeadPitch", 0.0);
    g_cfg.fakeHeadSweep = ReadIniDouble("VR", "FakeHeadSweep", 0.0);
    g_cfg.screenWidth = ReadIniDouble("VR", "ScreenWidth", 3.6);
    g_cfg.screenDistance = ReadIniDouble("VR", "ScreenDistance", 3.0);
    g_cfg.screenHeight = ReadIniDouble("VR", "ScreenHeight", 0.0);
    g_cfg.hudOverlay = ReadIniInt("VR", "HudOverlay", 1);
    g_cfg.hudWidth = ReadIniDouble("VR", "HudWidth", 8.64);
    g_cfg.hudDistance = ReadIniDouble("VR", "HudDistance", 6.0);
    g_cfg.hudHeight = ReadIniDouble("VR", "HudHeight", 0.0);
    g_cfg.hudCurve = ReadIniDouble("VR", "HudCurve", 0.0);
    g_cfg.hudLock = ReadIniInt("VR", "HudLock", 2);
    g_cfg.menuPullBack = ReadIniDouble("VR", "MenuPullBack", 3.0);
    g_cfg.menuLift = ReadIniDouble("VR", "MenuLift", 0.4);
    g_cfg.racePullBack = ReadIniDouble("VR", "RacePullBack", 0.0);
    g_cfg.sceneKind = ReadIniInt("VR", "SceneKind", 0);
    g_cfg.cullWiden = stereo ? ReadIniInt("VR", "CullWiden", 2) : 0;
    g_cfg.cullMargin = ReadIniDouble("VR", "CullMargin", 0.3);
    g_cfg.cullToggleKey = ReadIniInt("VR", "CullToggleKey", 0x60);
    g_cfg.cullWidenExtra = ReadIniInt("VR", "CullWidenExtra", 1);
    g_cfg.cullPredict = ReadIniDouble("VR", "CullPredict", 1.0);
    g_cfg.cullTurnNode = ReadIniInt("VR", "CullTurnNode", 2);
    g_cfg.cullTurnExtra = ReadIniInt("VR", "CullTurnExtra", 1);
    g_cfg.cullTurn = ReadIniInt("VR", "CullTurn", 1);
    g_cfg.cullHeadAware = ReadIniInt("VR", "CullHeadAware", 1);
    g_cfg.cullMarginDeg = ReadIniDouble("VR", "CullMarginDeg", 12.0);
    g_cfg.motionBlur = ReadIniInt("VR", "MotionBlur", 1);
    g_cfg.motionBlurStrength = ReadIniDouble("VR", "MotionBlurStrength", 0.5);
    g_cfg.vignette = ReadIniInt("VR", "Vignette", 1);
    g_cfg.lensFlare = ReadIniInt("VR", "LensFlare", 1);
    g_cfg.eyeLights = ReadIniInt("VR", "EyeLights", 1);
    g_cfg.eyeRays = ReadIniInt("VR", "EyeRays", 1);
    g_cfg.eyeCameraPos = ReadIniInt("VR", "EyeCameraPos", 3);
    g_cfg.bumperMeterHeight = ReadIniDouble("VR", "BumperMeterHeight", -17.0);
    g_cfg.bumperMeterScale = ReadIniDouble("VR", "BumperMeterScale", 1.0);
    if (g_cfg.bumperMeterScale < 0.1)
        g_cfg.bumperMeterScale = 0.1;
    if (g_cfg.bumperMeterScale > 5.0)
        g_cfg.bumperMeterScale = 5.0;
    if (g_cfg.bumperMeterHeight < -60.0)
        g_cfg.bumperMeterHeight = -60.0;
    if (g_cfg.bumperMeterHeight > 30.0)
        g_cfg.bumperMeterHeight = 30.0;
    g_cfg.fpsCounter = ReadIniInt("VR", "FpsCounter", 0);
    g_cfg.fpsKey = ReadIniInt("VR", "FpsKey", 0x77);
    g_cfg.recenterKey = ReadIniInt("VR", "RecenterKey", 0x78);
    g_cfg.dumpKey = ReadIniInt("VR", "DumpKey", 0x65);

    // The VR set-up wants the Index-sized extra resolution (1440x1620 per eye) and no V-Sync (the game's own frame limiter and the compositor pace the frames).
    g_cfg.customWidth = stereo ? 2880 : 0; // the extra entry of the game's resolution list, and (when written in the ini) the resolution the game starts with
    g_cfg.customHeight = stereo ? 1620 : 0;
    g_cfg.customExplicit = ReadIniResolution("Render", "Resolution", &g_cfg.customWidth, &g_cfg.customHeight);
    g_cfg.forceNoVsync = ReadIniInt("Render", "ForceNoVSync", stereo ? 1 : 0);
    g_cfg.use60Fps = ReadIniInt("Render", "Use60Fps", 1);
    g_cfg.startAtSavedSize = ReadIniInt("Render", "StartAtSavedSize", 0);
    g_cfg.startWidth = ReadIniInt("Render", "StartWidth", 0);
    g_cfg.startHeight = ReadIniInt("Render", "StartHeight", 0);
    g_cfg.fitDesktopWindow = ReadIniInt("Render", "FitDesktopWindow", 0);
    g_cfg.sharedTransport = stereo; // the game gets a Direct3D 9Ex device so its picture can be shared with the VR runtime: needed exactly when Stereo is on
}
