// Stand-in game for tools/openxr_check.py: links src/openxr_runtime.cpp (with core.cpp and config.cpp) and drives it the way OpenXrLoop in vr_runtime.cpp does.
//
//   openxr_check <SplitSecondVR folder> probe   load openxr_loader.dll from the folder and ask the active 32-bit OpenXR runtime for its extensions
//                                               (no instance is created, so no runtime is started)
//   openxr_check <SplitSecondVR folder> full    XrRuntimeInit with the mod's retry rule (0 = try again, -1 = never), then frames until the runtime delivers a pose,
//                                               then 60 scene frames (projection layer + HUD quad) and 30 flat frames (the virtual screen quad) of test pictures
//
// The folder holds SplitSecondVR.ini and openxr_loader.dll like the mod's own SplitSecondVR\ folder; SplitSecondVR.log is written there.  Exit code 0 = it
// worked, 1 = OpenXR could not be started (the reason is in the log), anything else = a crash or a mistake.
#include "config.h"
#include "core.h"
#include "openxr_runtime.h"
#include "openxr_wrapper.h"

static int Probe()
{
    std::string path = std::string(g_modDir) + "openxr_loader.dll";
    HMODULE loader = LoadLibraryExA(path.c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!loader) {
        printf("could not load %s (error %lu)\n", path.c_str(), GetLastError());
        return 1;
    }
    PFN_xrGetInstanceProcAddr getProc = (PFN_xrGetInstanceProcAddr)(void*)GetProcAddress(loader, "xrGetInstanceProcAddr");
    PFN_xrEnumerateInstanceExtensionProperties enumerate = NULL;
    if (!getProc || XR_FAILED(getProc(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction*)&enumerate)) || !enumerate) {
        printf("the loader has no xrEnumerateInstanceExtensionProperties\n");
        return 1;
    }
    uint32_t count = 0;
    XrResult result = enumerate(NULL, 0, &count, NULL);
    if (XR_FAILED(result)) {
        printf("xrEnumerateInstanceExtensionProperties failed: %d (no OpenXR runtime for 32-bit applications?)\n", (int)result);
        return 1;
    }
    std::vector<XrExtensionProperties> extensions(count, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
    enumerate(NULL, count, &count, extensions.data());
    bool d3d11 = false;
    for (const XrExtensionProperties& extension : extensions)
        if (!strcmp(extension.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME))
            d3d11 = true;
    printf("the 32-bit OpenXR runtime offers %u extensions, %s %s\n", count, XR_KHR_D3D11_ENABLE_EXTENSION_NAME, d3d11 ? "yes" : "NO");
    return d3d11 ? 0 : 1;
}

static ID3D11Texture2D* MakeTexture(ID3D11Device* device, UINT width, UINT height, bool premultipliedHud)
{
    std::vector<unsigned> pixels((size_t)width * height);
    for (UINT y = 0; y < height; y++)
        for (UINT x = 0; x < width; x++) {
            unsigned r = x * 255 / width, g = y * 255 / height, b = x < width / 2 ? 0x40u : 0xC0u, a = 0xFF;
            if (premultipliedHud) { // a translucent frame round the edge, premultiplied (the game's UI pass accumulates like that)
                bool edge = x < 24 || y < 24 || x + 24 >= width || y + 24 >= height;
                a = edge ? 0xC0u : 0;
                r = r * a / 255;
                g = g * a / 255;
                b = b * a / 255;
            }
            pixels[(size_t)y * width + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data = {pixels.data(), width * 4, 0};
    ID3D11Texture2D* texture = NULL;
    if (FAILED(device->CreateTexture2D(&desc, &data, &texture)))
        return NULL;
    return texture;
}

static void Identity(float m[3][4], float x = 0, float y = 0, float z = 0)
{
    memset(m, 0, sizeof(float) * 12);
    m[0][0] = m[1][1] = m[2][2] = 1.0f;
    m[0][3] = x;
    m[1][3] = y;
    m[2][3] = z;
}

static int Full()
{
    float tangents[2][4], eyeToHead[2][3][4];
    ID3D11Device* device = NULL;
    ID3D11DeviceContext* context = NULL;
    // the mod's rule (OpenXrLoop): 1 = running, 0 = not yet (the headset or the runtime is not ready: try again), -1 = never
    int opened = 0, attempts = 0;
    for (; attempts < 3; attempts++) {
        opened = XrRuntimeInit(attempts, tangents, eyeToHead, &device, &context);
        printf("XrRuntimeInit(attempt %d) = %d\n", attempts, opened);
        if (opened != 0)
            break;
        Sleep(2000);
    }
    if (opened != 1) {
        printf("XrRuntimeInit failed (%s)\n", opened == 0 ? "not ready after the attempts" : "never");
        return 1;
    }
    for (int eye = 0; eye < 2; eye++)
        printf("eye %d tangents l=%.3f r=%.3f up=%.3f down=%.3f, eye-to-head offset %.1f %.1f %.1f mm\n", eye, tangents[eye][0], tangents[eye][1], tangents[eye][2],
               tangents[eye][3], eyeToHead[eye][0][3] * 1000, eyeToHead[eye][1][3] * 1000, eyeToHead[eye][2][3] * 1000);
    const UINT sceneW = 2880, sceneH = 1620, hudW = 1920, hudH = 1080;
    ID3D11Texture2D* picture = MakeTexture(device, sceneW, sceneH, false);
    ID3D11Texture2D* hud = MakeTexture(device, hudW, hudH, true);
    if (!picture || !hud) {
        printf("could not create the test pictures\n");
        return 2;
    }
    // The runtime shows a new application only after a while (the session stays "synchronized" until a frame has layers): frames go on, with layers whenever
    // the runtime asks for them, until 60 scene frames and 30 flat frames have been made (at most 25 s).
    int frames = 0, withPose = 0, sceneFrames = 0, flatFrames = 0, copies = 0, reused = 0, hudFrames = 0;
    DWORD start = GetTickCount();
    while (flatFrames < 30 && GetTickCount() - start < 25000) {
        XrPoseResult pose;
        frames++;
        bool have = XrRuntimeNextPose(&pose);
        if (have && ++withPose == 1)
            printf("first head pose %.3f %.3f %.3f after %lu ms, %d frames\n", pose.head[0][3], pose.head[1][3], pose.head[2][3],
                   (unsigned long)(GetTickCount() - start), frames);
        XrLayerDesc layers[2];
        memset(layers, 0, sizeof(layers));
        int count = 0;
        const bool scene = sceneFrames < 60;
        const bool newPicture = (frames % 3) == 1; // the game draws every third compositor frame: the others submit the same swapchain image again
        XrLayerDesc& main = layers[count++];
        main.scene = scene;
        main.channel = kXrChannelPicture;
        main.texture = picture;
        main.copy = newPicture;
        main.width = sceneW;
        main.height = sceneH;
        if (scene)
            memcpy(main.pose, pose.head, sizeof(main.pose)); // (the pose the picture was rendered for)
        else {
            Identity(main.pose, 0, 0, -3.0f); // the virtual screen
            main.widthMetres = 3.6;
        }
        if (scene) { // the HUD panel, on the scene's axis; every 20th frame head-locked
            XrLayerDesc& panel = layers[count++];
            panel.scene = false;
            panel.channel = kXrChannelHud;
            panel.texture = hud;
            panel.copy = newPicture;
            panel.width = hudW;
            panel.height = hudH;
            panel.alpha = true;
            panel.widthMetres = 8.64;
            panel.headLocked = (frames / 20) % 2 == 1;
            Identity(panel.pose, 0, 0, -6.0f);
        }
        unsigned prepared = XrRuntimeEndFrame(layers, count); // (ends the frame also when there was no pose or the runtime wants nothing rendered)
        if (have && prepared & (1u << kXrChannelPicture)) {
            if (scene) {
                sceneFrames++;
                if (prepared & (1u << kXrChannelHud))
                    hudFrames++;
            } else
                flatFrames++;
            (newPicture ? copies : reused)++;
        }
    }
    // an empty frame must be fine too (nothing to show)
    for (int i = 0; i < 3; i++) {
        XrPoseResult pose;
        XrRuntimeNextPose(&pose);
        XrRuntimeEndFrame(NULL, 0);
    }
    printf("frames: %d, with a pose: %d, scene frames submitted: %d (HUD in %d), flat frames submitted: %d, new pictures copied: %d, pictures reused: %d\n", frames,
           withPose, sceneFrames, hudFrames, flatFrames, copies, reused);
    printf("session state at the end: %s\n", XrRuntimeSessionState());
    return sceneFrames == 60 && flatFrames == 30 && hudFrames == 60 ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 3)
        return 2;
    snprintf(g_modDir, MAX_PATH, "%s\\", argv[1]);
    snprintf(g_logPath, MAX_PATH, "%sSplitSecondVR.log", g_modDir);
    FILE* truncate = fopen(g_logPath, "w");
    if (truncate) {
        fclose(truncate);
        g_logEnabled = true;
    }
    LoadConfig();
    int code = !strcmp(argv[2], "probe") ? Probe() : !strcmp(argv[2], "full") ? Full() : 2;
    fflush(stdout);
    return code;
}
