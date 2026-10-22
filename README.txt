SplitSecondVR - a seated SteamVR mod for Split/Second (Steam, build 385319)
============================================================================
Unofficial fan project.  A d3d9.dll proxy next to SplitSecond.exe: menus and races are rendered in true stereo (side by side, each eye
with its own matrices), intros / movies / loading screens appear on a virtual screen, and the game's 2D layer (menu text, HUD) goes to a sharp panel of its own.
Target: Valve Index (90 Hz), seated.  The game runs at 60 fps ([Render] Use60Fps); SteamVR reprojects that to the headset's rate.

Installed state
  SplitSecond\d3d9.dll                          the proxy (put there by install.bat or source\build.bat; uninstall.bat removes it)
  SplitSecond\SplitSecondVR\SplitSecondVR.ini   settings (read at start-up; edit with the game closed)
  SplitSecond\SplitSecondVR\SplitSecondVR.log   only written with Log=1 under [General]
  SplitSecond\SplitSecondVR\source\             the source, build.bat and NOTES.md (design notes and findings), when built from the repository

The ini that ships has four settings, everything else has a built-in default:
  [General] Enabled=1     0 = the proxy does nothing: no VR, no stereo, no 60 fps patch, no hooks (the game runs as it is; one small workaround keeps its level loading as fast as without the DLL,
                          see NOTES.md 7s).  The DLL stays loaded, so uninstall.bat is still the way to get the game exactly as it was
  [VR]      Stereo=1      the VR mod: stereo scenes, the SteamVR session, the wider culling.  0 = the plain game, no VR (only Use60Fps still does something)
  [VR]      MotionBlur=0  the game's camera motion blur (it is only drawn at High quality and up): 1 = drawn per eye with head turns left out (costs 2-3 ms a frame), 0 = off.
                          The built-in default is 1 (on); the shipped ini shows 0 so the option is visible - edit the value or delete the line to turn the blur on
  [Render]  Use60Fps=1    the game runs at 60 fps instead of its own 30 (done while the game runs: no file is changed); 0 = the game's own 30 fps.
                          The game's engine keeps its original 60 simulation steps a second (one step per frame at the original step length), so physics, timers, animations and scripted events
                          behave as at 30 fps (the community 60 fps patch runs 120 steps a second, which made step-counted things like gates run twice as fast).  Needs GPU headroom: lower the
                          in-game quality if it stays under 60.  It checks the game's bytes first and does nothing on another build.

Starting
  1. Start SteamVR with the headset on, then launch Split Second from Steam (SteamVR is also started for you; the mod keeps trying for 10 minutes).
     If the headset is not connected when the game starts, the game runs flat and VR starts by itself once SteamVR sees the headset.
  2. In Options > Graphics pick the extra resolution entry (see "Resolution") and keep QUALITY on Low, Medium or High (Very High renders at 2x2 supersampling: about 2.5x the GPU work of High, see "Performance").
  3. Intro movies, loading screens and anything else that is not a 3D scene appear on a virtual screen in front of you.  F9 recentres (SteamVR's seated zero pose) and puts the
     screen in front of you again.
  4. The 3D scenes (title, main menu, season / free race screens, races) are rendered in stereo.  Head rotation moves the view; in menus it is rotation only (the view stays where
     the game's camera is), in races you also lean.
  5. The game's own 2D layer (menu text, "press Enter", the race HUD) is not drawn into the stereo picture: it is a panel in front of you ([VR] HudWidth / HudDistance /
     HudHeight / HudCurve, metres; Num+ / Num- make it 5 % bigger / smaller while playing and the log tells the HudWidth to keep; HudOverlay=0 draws it into the picture).
  6. Menus and races are told apart automatically.  In menus the viewer is moved back along the game camera's view axis by MenuPullBack (3 m) and up by MenuLift (0.4 m), so the
     scene is not in your face; races use RacePullBack (0).  SceneKind=1 / 2 forces menu / race.
  7. The game's cinematic black bars and fades (race intro, pause menu, tutorials) are bars and dimming locked to your head, sliding in and out as the game's do; the HUD panel
     follows your head while they are up.
  To go back to the plain game at any time: run SplitSecondVR\uninstall.bat.

Resolution
  The back buffer is split in two (1920x1080 = 960x1080 per eye), which is soft in an Index.  With Stereo on, [Render] CustomWidth / CustomHeight default to 2880x1620 (1440x1620
  per eye, about the Index panel) and add one more entry to Options > Graphics > Resolution: pick it there once, the game remembers it.  Going higher costs address space (the game
  is 32-bit): with Log=1 the "free VA" figure in the once-a-second "stats:" lines of the log shows how much is left in a race - keep it above ~300 MB.  3840x2160 (a built-in
  entry) with QUALITY High is a good setting for an RTX 3060 (see "Performance"); use 2880x1620 or 2304x1296 if "free VA" gets low.

Performance (measured on an RTX 3060 with a Valve Index, Num7 timing probe, race start, 3840x2160 back buffer = 1920x2160 per eye)
  QUALITY High        the GPU is busy about 10 ms a frame (geometry 2.4, lights 1.5, main passes 3.4 including per-eye motion blur 1.5, shadows / cube maps 1.3, the mod's own Present work 0.8).  The
                      race runs at 47-52 fps: the rest of the 20 ms frame is the game's own CPU work (simulation, draw submission, frame limiter), not the GPU, which is about half idle.
  QUALITY Very High   renders 7680x4320 (2x2 supersampling): about 22-30 ms of GPU work a frame (motion blur alone 5.8 ms), 29 fps in the same race and SteamVR reprojecting.  Free address space
                      was still ~600 MB, so it runs, but it did not look any better in the headset than High.
  Stereo itself is cheap: the proxy takes under 1 ms of CPU a frame, the second eye costs the extra geometry / lights above.  Faster cards can use Very High, higher resolutions or the
  per-eye motion blur at full size; slower ones should lower the resolution before the quality.  Details: source\NOTES.md, sections 7t and 7w.

Keys (virtual-key codes in the ini)
  F9 recentre      Num+ / Num- HUD panel size      Num0 wider culling off / on (needs CullWiden)
  Num5 saves the picture given to SteamVR as SplitSecondVR_frame_NN.bmp (+ SplitSecondVR_hud_NN.bmp), Num6 the G-buffer / HDR / floor-reflection targets (for bug reports)
  Num8 / Num9 probe captures (pass list and draw commands of two frames; shader summary)
  Num7 timing probe (needs Log=1): once a second in a race the log gets the GPU time per rendering phase and per shader, and the CPU time of the proxy and of the real draw calls; Num7 again switches it off

Other settings (add them to SplitSecondVR.ini to change them; every key has a default)
  [General] Log           0.  1 = write SplitSecondVR.log (start-up facts, one stats line a second, VR / stereo events, WATCHDOG: lines if the game freezes)
  [VR]
  ScreenWidth, ScreenDistance, ScreenHeight   the virtual screen for flat pictures (metres; 3.6, 3.0, 0.0)
  HudOverlay, HudWidth, HudDistance, HudHeight, HudCurve   the HUD panel (1; 8.64, 6.0, 0.0 metres; curvature 0)
  HudLock                 2 = the HUD panel follows your head while the game's bars are up (cinematics, pause menu, tutorials) or the race camera follows your head, 1 = always, 0 = never
  MenuPullBack, MenuLift, RacePullBack   how far the viewer is moved back / up in menus (3, 0.4) and back in races (0), metres
  SceneKind               0 = menus and races are told apart automatically, 1 = always a menu, 2 = always a race
  EyeLights, EyeRays      deferred lights and screen-space passes are rebuilt per eye (1 = on)
  EyeCameraPos            3 = each eye's own camera position for specular / the floor reflection (keep at 3)
  Vignette, LensFlare     1 = per eye (default); 0 turns one off; Vignette=2 / LensFlare=0 give the game's mono version
  MotionBlur              1 = the game's camera motion blur (drawn at High quality and up) is drawn per eye with MotionBlurStrength (0.5), head turns excluded (costs 2-3 ms a frame; the built-in
                          default); 0 = replaced by a plain copy.  With Stereo=0 the game draws its own blur
  CullWiden               2 = in races the game's culling frustum is widened to where your headset looks (so turning your head does not show missing objects; the default), 1 = everywhere (shows
                          more of the menu stage and its debris), 0 = off.  Forced off when Stereo=0
  CullTurn, CullTurnNode  1 = in races the game's own camera state is turned to where your head looks, as if you had moved it with the right stick (so the track, cars and the world behind you are drawn);
                          CullTurnNode 2 (default) turns the state the game's systems read, 1 turns the camera object made from it
  CullTurnExtra  fallback for the first frame: also turns the copies the draws read (found by a short scan, a hitch at the start; skipped when CullTurnNode works)
  CullWidenExtra, CullPredict   the widening also reaches the camera objects the draws use (1); the camera turn looks this many frames ahead along your head's last turn (1.0)
  CullHeadAware, CullMarginDeg, CullMargin   with CullTurn=0: the widened frustum follows your head; degrees added on every side (12); the older margin as a tangent (0.3)
  CullToggleKey, RecenterKey, DumpKey   the keys above as virtual-key codes (0x60, 0x78, 0x65)
  Headless                0.  1 = test mode without a headset (shared texture and frame dump only; used by the test scripts); Ipd (0.064) is then the eye separation, FakeHeadYaw /
                          FakeHeadPitch / FakeHeadSweep turn a fake head by degrees / degrees per second
  [Render]
  CustomWidth, CustomHeight   the extra resolution entry (2880 x 1620 with Stereo on, 0 = none)
  ForceNoVSync            present without V-Sync (on with Stereo)
  StartAtSavedSize, StartWidth, StartHeight, FitDesktopWindow   window size handling (all 0)

Known gaps
  The vignette and lens flare are drawn per eye; light shafts are untouched; the race's cascaded shadows and reflections are mono; rolled cinematic cameras can be uncomfortable;
  cascaded shadows and objects far outside the view still follow the game's own camera.

If something goes wrong
  The game freezing or crashing: set Log=1, play again and send SplitSecondVR.log (look for "WATCHDOG:" lines).  If the game does not start at all, set Enabled=0 (or run
  uninstall.bat).  Note: SecuROM crashes the game if CreateFile is patched in SplitSecond.exe itself; the proxy leaves the executable's imports alone.

Build: source\build.bat deploy (needs Python 3; installs the Zig compiler with pip the first time; close the game first).  build.bat nodeploy only builds.
GitHub Actions (.github\workflows\build.yml) builds the same d3d9.dll and the release zip on Windows; a pushed tag v<version> publishes the zip.
Source: source\src.  Design notes and findings: source\NOTES.md.
