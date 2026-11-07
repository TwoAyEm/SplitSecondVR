// Frame rate gauge in the headset ([VR] FpsCounter, F8 in game; ported from BlurVR's fps_counter): how many frames the game presents a second, painted into both eyes of every stereo
// frame as a small panel that stays where you look (locked to the head), with a graph of the last seconds under the figure.  Called from the Present hook (stereo.cpp).
#pragma once
#include "common.h"

// Once per Present: counts the frame, polls the toggle key and, twice a second, takes the figure the panel shows (four times a second a sample for the graph).
void FpsCounterFrame();
// Stereo frames, after the cinematic bars and before the picture goes to the headset: paints the panel into both eyes of the back buffer.  Does nothing while the gauge is off or has
// no figure yet.
void FpsCounterDraw(IDirect3DDevice9* device);
// The state block belongs to the device: released before every Reset.
void ReleaseFpsCounter();

// The colour of the digits: green at the rate the game aims for (60, or 30 without Use60Fps), yellow below it, red far below.
D3DCOLOR FpsCounterColor(int fps);

// The layout, in font pixels (5 x 7, the digits right-aligned and the label "FPS"; the graph has a plate of the same size under the figure's):
const int kFpsGlyphWidth = 5, kFpsGlyphHeight = 7;
const int kFpsMargin = 2;     // the plate reaches this far round the text
const int kFpsAdvance = 6;    // from one character to the next
const int kFpsDigits = 3;     // room for 999
const int kFpsLabelGap = 2;   // after the last digit's slot
const int kFpsPlateWidth = 2 * kFpsMargin + kFpsDigits * kFpsAdvance + kFpsLabelGap + 3 * kFpsAdvance - 1;
const int kFpsPlateHeight = 2 * kFpsMargin + kFpsGlyphHeight;
// The graph is drawn in cells of half a font pixel, one column of cells for each sample, the newest at the right: the line is kFpsGraphThickness cells thick and can be at
// kFpsGraphLevels heights, the lowest sample of those in the graph at the bottom and the highest at the top.  A rate that hardly changes would look like a storm, so the scale
// spans at least kFpsGraphMinSpan of the highest sample.  The colour of the line is the colour of the figure for the rate at that point (the lower of two samples joined by a step).
const int kFpsGraphCell = 2;                                                              // cells to a font pixel
const int kFpsGraphMarginX = kFpsMargin, kFpsGraphMarginY = 1;                            // font pixels from the plate's edge to the plot
const int kFpsGraphColumns = (kFpsPlateWidth - 2 * kFpsGraphMarginX) * kFpsGraphCell;    // 74 samples, a little over 18 seconds
const int kFpsGraphRows = (kFpsPlateHeight - 2 * kFpsGraphMarginY) * kFpsGraphCell;      // 18 cells
const int kFpsGraphThickness = 2;
const int kFpsGraphLevels = kFpsGraphRows - kFpsGraphThickness + 1;                       // 17
const double kFpsGraphSampleSeconds = 0.25, kFpsGraphMinSpan = 0.1;
// Where the panel is: its centre as tangents of the angle from straight ahead (+x right, +y up), how far away it seems to be (metres) and how big a font pixel is (a tangent).
const double kFpsCentreX = -0.34, kFpsCentreY = -0.30, kFpsDistance = 1.5, kFpsPixelTan = 0.005;
