// example script: edit and save while the engine runs, the clicks stay
#include "Include/Script.h"
#include "Include/UIRenderer.h"
#include "Include/UIWindow.h"

typedef struct ExampleState_
{
    u32  clicks;
    f32  time;
    bool open;
} ExampleState;

static void Start(void* data)
{
    ExampleState* state = data;
    state->open = true;
}

static void Update(void* data, f32 dt)
{
    ExampleState* state = data;
    state->time += dt;
    if (!state->open) return;

    if (UIBeginWindowId(CLAY_ID("ScriptExample"), "Script Example",
                        (float2){ 40.0f, 80.0f }, (float2){ 320.0f, 180.0f }, &state->open, 0u))
    {
        UIText("edit Scripts/Example.c");
        if (UIButton("Click", (Clay_Dimensions){ 120.0f, 28.0f }, false)) state->clicks++;
        UITextU32("Clicks", state->clicks);
        UIReadonlyRow(CLAY_ID("ScriptExampleTime"), "seconds", UIFmtF(state->time, 1));
        UIEndWindow();
    }
}

const ScriptDesc Script_Example = {
    .name      = "Example",
    .stateSize = sizeof(ExampleState),
    .version   = 1,
    .start     = Start,
    .update    = Update
};
