// PS Vita hardware input (sceCtrl) and front capacitive touch (sceTouch) translation.
#ifdef __vita__
#include "vita_platform.h"

#include <algorithm>
#include <psp2/ctrl.h>
#include <psp2/touch.h>

namespace
{
bool g_inputInitialized = false;
uint32_t g_prevButtons = 0;
} // namespace

namespace VitaPlatform
{
void InitInput()
{
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_STOP);
    sceTouchEnableTouchForce(SCE_TOUCH_PORT_FRONT);
    g_inputInitialized = true;
}

bool PollFrontTouch(int& x960, int& y544)
{
    if (!g_inputInitialized) InitInput();
    SceTouchData touch = {};
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) < 0 || touch.reportNum <= 0)
        return false;

    // Front panel reports 0..1919 x 0..1087; divide by 2 for 960x544 display coordinates.
    x960 = std::clamp(static_cast<int>(touch.report[0].x) / 2, 0, kScreenWidth - 1);
    y544 = std::clamp(static_cast<int>(touch.report[0].y) / 2, 0, kScreenHeight - 1);
    return true;
}

bool MapHudTouchToDS(int x960, int y544, int boxX, int boxY, int boxW, int boxH, int& dsX, int& dsY)
{
    if (boxW <= 0 || boxH <= 0) return false;
    if (x960 < boxX || x960 >= boxX + boxW || y544 < boxY || y544 >= boxY + boxH)
        return false;

    dsX = std::clamp(((x960 - boxX) * 256) / boxW, 0, 255);
    dsY = std::clamp(((y544 - boxY) * 192) / boxH, 0, 191);
    return true;
}

void PollTriggers(bool& toggleDrawerEdge, bool& holdTouchView)
{
    if (!g_inputInitialized) InitInput();
    SceCtrlData pad = {};
    toggleDrawerEdge = false;
    holdTouchView = false;
    if (sceCtrlPeekBufferPositive(0, &pad, 1) < 0) return;

    const uint32_t pressed = pad.buttons & ~g_prevButtons;
    // L1 or SELECT toggles collapsible bottom-screen drawer; R1 holds bottom-screen touch view.
    toggleDrawerEdge = (pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_SELECT)) != 0;
    holdTouchView = (pad.buttons & SCE_CTRL_RTRIGGER) != 0;
    g_prevButtons = pad.buttons;
}
} // namespace VitaPlatform
#endif
