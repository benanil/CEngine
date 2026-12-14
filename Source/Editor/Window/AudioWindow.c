//------------------------------------------------------------------------
// Audio Window: stats, spatializer settings, bus volumes and audible test scenarios.
// gizmos: emitters as spheres colored by occlusion (green clear, red blocked, gray virtual), optional
// min/max distance rings, acoustic geometry bounds mirrored from physics.
// placed emitters: P in fly camera (or "Place at camera") drops the selected event at the camera position,
// shown as a cyan sphere. one shots repeat so occlusion can be checked while flying around them.
#include "../EditorInternal.h"
#include "Include/Audio.h"
#include "Include/Camera.h"
#include "Include/Editor.h"
#include "Include/Random.h"
#include "Include/Algorithm.h"
#include "Include/Scene.h"

#define AUDIO_UI_MAX_VOICES   64
#define AUDIO_UI_MAX_GEOMETRY 160  // gizmo vertex budget, an aabb costs 72 vertices
#define AUDIO_UI_MAX_PLACED   32
#define AUDIO_UI_MAX_EVENTS   512

extern Camera g_Camera;

typedef struct PlacedSound_
{
    float3       position;
    AudioEventID event;
    AudioHandle  handle;
    f32          timer;   // seconds until a finished one shot plays again
} PlacedSound;

static struct
{
    bool        gizmos;
    bool        ranges;
    bool        statDetails;
    bool        reverbAdvanced;
    u32         reverbQuality;
    bool        geometry;
    bool        statsOpen, settingsOpen, busesOpen, testsOpen, voicesOpen;
    // orbit: a looping emitter circles the listener
    bool        orbit;
    AudioHandle orbitHandle;
    f32         orbitAngle, orbitRadius, orbitSpeed;
    // sweep: a looping emitter moves away along the view direction and back
    bool        sweep;
    AudioHandle sweepHandle;
    f32         sweepTime, sweepDistance;
    float3      sweepOrigin, sweepDir;
    // ring: one shots at random directions around the listener
    bool        ring;
    f32         ringTimer, ringInterval;
    u32         rng;
    AudioHandle music, ambience;
    PlacedSound placed[AUDIO_UI_MAX_PLACED];
    u32         numPlaced;
    bool        placedRepeat;
    f32         placedInterval;
    bool        scenesOpen;
    char        scenePath[512];   // active scene the placed sounds belong to
    u32         selectedEvent;
    u32         spatialMode;
    const char* eventNames[AUDIO_UI_MAX_EVENTS];
    AudioDebugVoice voices[AUDIO_UI_MAX_VOICES];
    float3      geoMin[AUDIO_UI_MAX_GEOMETRY], geoMax[AUDIO_UI_MAX_GEOMETRY];
    bool        initialized;
} gAudioUI;

static void AudioUIInit(void)
{
    if (gAudioUI.initialized) return;
    gAudioUI.initialized  = true;
    gAudioUI.gizmos       = false;
    gAudioUI.statsOpen    = true;
    gAudioUI.settingsOpen = true;
    gAudioUI.testsOpen    = true;
    gAudioUI.orbitRadius  = 6.0f;
    gAudioUI.orbitSpeed   = 0.6f;
    gAudioUI.sweepDistance = 60.0f;
    gAudioUI.ringInterval = 0.7f;
    gAudioUI.placedRepeat   = true;
    gAudioUI.placedInterval = 1.5f;
    gAudioUI.rng          = Seed32();
}

static float3 ListenerAhead(f32 distance)
{
    return F3Add(g_Camera.position, F3MulF(g_Camera.front, distance));
}

static AudioHandle Toggle2D(AudioHandle handle, const char* event)
{
    if (AudioIsPlaying(handle)) { AudioStop(handle, 1.5f); return AUDIO_INVALID_HANDLE; }
    return AudioPlay(AudioEvent(event));
}

//------------------------------------------------------------------------
// Test scenarios, run every frame even while the window is closed

static void UpdateOrbit(f32 dt)
{
    if (!gAudioUI.orbit)
    {
        if (AudioIsPlaying(gAudioUI.orbitHandle)) AudioStop(gAudioUI.orbitHandle, 0.3f);
        gAudioUI.orbitHandle = AUDIO_INVALID_HANDLE;
        return;
    }
    gAudioUI.orbitAngle += gAudioUI.orbitSpeed * dt;
    float3 offset = { Cos(gAudioUI.orbitAngle) * gAudioUI.orbitRadius, 0.0f, Sin(gAudioUI.orbitAngle) * gAudioUI.orbitRadius };
    float3 position = F3Add(g_Camera.position, offset);
    if (!AudioIsPlaying(gAudioUI.orbitHandle)) gAudioUI.orbitHandle = AudioPlay3D(AudioEvent("campfire"), position);
    AudioSetPosition(gAudioUI.orbitHandle, position);
}

static void UpdateSweep(f32 dt)
{
    if (!gAudioUI.sweep)
    {
        if (AudioIsPlaying(gAudioUI.sweepHandle)) AudioStop(gAudioUI.sweepHandle, 0.3f);
        gAudioUI.sweepHandle = AUDIO_INVALID_HANDLE;
        return;
    }
    if (!AudioIsPlaying(gAudioUI.sweepHandle))
    {
        gAudioUI.sweepOrigin = g_Camera.position;
        gAudioUI.sweepDir    = F3NormSafe((float3){ g_Camera.front.x, 0.0f, g_Camera.front.z });
        gAudioUI.sweepTime   = 0.0f;
        gAudioUI.sweepHandle = AudioPlay3D(AudioEvent("campfire"), gAudioUI.sweepOrigin);
    }
    gAudioUI.sweepTime += dt;
    // 0 -> distance -> 0 over 12 seconds
    f32 phase = Fractf32(gAudioUI.sweepTime / 12.0f);
    f32 t = 1.0f - Absf32(phase * 2.0f - 1.0f);
    f32 distance = 1.0f + t * gAudioUI.sweepDistance;
    AudioSetPosition(gAudioUI.sweepHandle, F3Add(gAudioUI.sweepOrigin, F3MulF(gAudioUI.sweepDir, distance)));
}

static void UpdateRing(f32 dt)
{
    if (!gAudioUI.ring) return;
    gAudioUI.ringTimer -= dt;
    if (gAudioUI.ringTimer > 0.0f) return;
    gAudioUI.ringTimer = gAudioUI.ringInterval;
    f32 angle    = NextFloat01(PCG2Next(&gAudioUI.rng)) * MATH_PI * 2.0f;
    f32 distance = 3.0f + NextFloat01(PCG2Next(&gAudioUI.rng)) * 25.0f;
    float3 position = F3Add(g_Camera.position, (float3){ Cos(angle) * distance, 0.0f, Sin(angle) * distance });
    AudioPlay3D(AudioEvent("rock_hit"), position);
}

// selected event of the Tests dropdown, valid even while the window is closed
static const char* SelectedEventName(void)
{
    u32 numEvents = AudioNumEvents();
    if (numEvents == 0) return NULL;
    if (gAudioUI.selectedEvent >= numEvents) gAudioUI.selectedEvent = 0;
    return AudioEventNameAt(gAudioUI.selectedEvent);
}

static void PlaceNamedSound(const char* name, float3 position)
{
    if (gAudioUI.numPlaced >= AUDIO_UI_MAX_PLACED) { AX_WARN("audio: placed sound limit %u reached", AUDIO_UI_MAX_PLACED); return; }
    if (!AudioHasEvent(AudioEvent(name))) { AX_WARN("audio: unknown sound event %s", name); return; }
    PlacedSound* p = &gAudioUI.placed[gAudioUI.numPlaced++];
    p->position = position;
    p->event    = AudioEvent(name);
    p->handle   = AudioPlay3D(p->event, position);
    p->timer    = gAudioUI.placedInterval;
}

static void PlaceSound(float3 position)
{
    const char* name = SelectedEventName();
    if (!name) { AX_WARN("audio: no sound events to place"); return; }
    PlaceNamedSound(name, position);
}

static void StopPlaced(void)
{
    for (u32 i = 0; i < gAudioUI.numPlaced; i++) AudioStop(gAudioUI.placed[i].handle, 0.3f);
    gAudioUI.numPlaced = 0;
}

//------------------------------------------------------------------------
// Placed sounds belong to the active scene, nothing is saved

static void SetCamera(float3 position, f32 yaw, f32 pitch)
{
    g_Camera.position = position;
    g_Camera.yaw      = yaw;
    g_Camera.pitch    = pitch;
    Camera_CalculateLook(&g_Camera);
}

void AudioSceneSounds_Set(const AudioSceneSound* sounds, u32 count, const float3* listener, f32 yaw, f32 pitch)
{
    // belongs to the scene active now, the scene change check must not clear it
    StringCopy(Scene_GetActivePath(), gAudioUI.scenePath, sizeof(gAudioUI.scenePath));
    StopPlaced();
    for (u32 i = 0; i < count; i++) PlaceNamedSound(sounds[i].event, sounds[i].position);
    if (listener) SetCamera(*listener, yaw, pitch);
}

// another scene was opened: the sounds placed in the previous one go away
static void UpdateSceneSounds(void)
{
    const char* path = Scene_GetActivePath();
    if (SDL_strcmp(path, gAudioUI.scenePath) == 0) return;
    StringCopy(path, gAudioUI.scenePath, sizeof(gAudioUI.scenePath));
    StopPlaced();
}

static void UpdatePlaced(f32 dt)
{
    if (!gAudioUI.placedRepeat) return;
    for (u32 i = 0; i < gAudioUI.numPlaced; i++)
    {
        PlacedSound* p = &gAudioUI.placed[i];
        if (AudioIsPlaying(p->handle)) continue; // loops never get here
        p->timer -= dt;
        if (p->timer > 0.0f) continue;
        p->handle = AudioPlay3D(p->event, p->position);
        p->timer  = gAudioUI.placedInterval;
    }
}

//------------------------------------------------------------------------
// Gizmos

static u32 OcclusionColor(const AudioDebugVoice* v)
{
    if (v->slot < 0) return 0xFF808080u;
    u32 red   = (u32)((1.0f - v->occlusion) * 255.0f);
    u32 green = (u32)(v->occlusion * 255.0f);
    return 0xFF000000u | (green << 8) | red; // abgr
}

static void DrawAudioGizmos(void)
{
    if (gAudioUI.geometry)
    {
        u32 count = AudioDebugGeometry(gAudioUI.geoMin, gAudioUI.geoMax, AUDIO_UI_MAX_GEOMETRY);
        for (u32 i = 0; i < count; i++)
            GizmoAABB(F3toV128(gAudioUI.geoMin[i]), F3toV128(gAudioUI.geoMax[i]), 0x90FFC000u);
    }
    if (!gAudioUI.gizmos) return;

    for (u32 i = 0; i < gAudioUI.numPlaced; i++)
        GizmoSphere(F3toV128(gAudioUI.placed[i].position), 0.5f, 0xFFFFFF00u); // cyan, abgr

    u32 count = AudioDebugVoices(gAudioUI.voices, AUDIO_UI_MAX_VOICES);
    v128f up = VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
    v128f ear = F3toV128(ListenerAhead(0.6f));
    for (u32 i = 0; i < count; i++)
    {
        const AudioDebugVoice* v = &gAudioUI.voices[i];
        if (!v->spatial) continue;
        u32 color = OcclusionColor(v);
        v128f p = F3toV128(v->position);
        GizmoSphere(p, 0.25f, color);
        if (v->slot >= 0) GizmoLine(p, ear, color & 0x80FFFFFFu);
        if (!gAudioUI.ranges) continue;
        GizmoRing(p, up, v->minDistance, 0xC000FFFFu);
        GizmoRing(p, up, v->maxDistance, 0x6000A0FFu);
    }
}

//------------------------------------------------------------------------
// UI

static void StatsUI(void)
{
    AudioStats s;
    AudioGetStats(&s);
    UIReadonlyRow(CLAY_ID("AudioBackend"), "Backend", s.steamAudio ? "Steam Audio" : "Built-in");
    UIReadonlyRow(CLAY_ID("AudioDevice"), "Device", s.device ? "open" : "none");
    UITextU32("Active voices", s.activeVoices);
    UITextU32("Mixing voices", s.mixingVoices);
    UITextU32("Reflection voices", s.reflectionVoices);
    UIReadonlyRow(CLAY_ID("AudioLoad"), "Mixer load %", UIFmtF(s.mixerLoad * 100.0f, 1));
    if (!s.steamAudio) return;
    UITextU32("Acoustic objects", s.geometryInstances);
    UITextU32("Geometry triangles", s.geometryTriangles);
    UIReadonlyRow(CLAY_ID("AudioDirectMs"), "Occlusion sim ms", UIFmtF(s.directMs, 3));
    UIReadonlyRow(CLAY_ID("AudioReflectMs"), "Reflection sim ms", UIFmtF(s.reflectionMs, 2));
    UICheckbox("Details", &gAudioUI.statDetails);
    if (!gAudioUI.statDetails) return;
    UIReadonlyRow(CLAY_ID("AudioRayTracer"), "Ray tracer", s.embree ? "Embree" : "Steam (slow with many objects)");
    UITextU32("Unique meshes", s.geometryMeshes);
    UITextU32("Primitive proxies", s.geometryProxies);
    UITextU32("Pending geometry changes", s.geometryPending);
    UIReadonlyRow(CLAY_ID("AudioGeoLatency"), "Last geometry batch ms", UIFmtF(s.geometryLatencyMs, 1));
    UITextU32("Occlusion frames skipped", s.directSkipped);
    UITextU32("Scene commits", s.geometryCommits);
    UIReadonlyRow(CLAY_ID("AudioCommitMs"), "Last commit ms", UIFmtF(s.geometryCommitMs, 2));
    UITextU32("Small moves skipped", s.geometryMovesSkipped);
    UITextU32("Scene rebuilds", s.geometryRebuilds);
    UITextU32("Reflection runs", s.reflectionRuns);
}

static void SettingsUI(void)
{
    AudioSettings* s = AudioGetSettings();
    bool changed = false;
    static const char* modes[AudioSpatialMode_Count];
    for (u32 i = 0; i < AudioSpatialMode_Count; i++) modes[i] = AudioSpatialModeName((AudioSpatialMode)i);
    gAudioUI.spatialMode = s->spatialMode;
    if (UIDropdown("Spatializer", modes, AudioSpatialMode_Count, &gAudioUI.spatialMode))
    {
        s->spatialMode = (AudioSpatialMode)gAudioUI.spatialMode;
        changed = true;
    }
    changed |= UICheckbox("Occlusion", &s->occlusion);
    changed |= UICheckbox("Reflections (reverb)", &s->reflections);
    changed |= UICheckbox("Physics geometry", &s->physicsGeometry);
    changed |= UISliderFloatValue("Reverb gain", &s->reverbGain, 0.0f, 3.0f, 2);
    if (changed) AudioApplySettings();
    changed = false;

    static const char* qualities[AudioReverbQuality_Count];
    for (u32 i = 0; i < AudioReverbQuality_Count; i++) qualities[i] = AudioReverbQualityName((AudioReverbQuality)i);
    gAudioUI.reverbQuality = AudioGetReverbQuality();
    if (UIDropdown("Reverb quality", qualities, AudioReverbQuality_Count, &gAudioUI.reverbQuality))
    {
        if (gAudioUI.reverbQuality < AudioReverbQuality_Custom) AudioSetReverbQuality((AudioReverbQuality)gAudioUI.reverbQuality);
        else gAudioUI.reverbAdvanced = true; // custom: edit the values below
    }
    UICheckbox("Advanced reverb", &gAudioUI.reverbAdvanced);
    if (gAudioUI.reverbAdvanced)
    {
        changed |= UISliderFloatValue("Reflection interval", &s->reflectionInterval, 0.02f, 1.0f, 2);
        f32 rays = (f32)s->reflectionRays, bounces = (f32)s->reflectionBounces, sources = (f32)s->reflectionSources;
        if (UISliderFloatValue("Reflection rays", &rays, 64.0f, 4096.0f, 0))  { s->reflectionRays = (u32)rays; changed = true; }
        if (UISliderFloatValue("Reflection bounces", &bounces, 1.0f, 16.0f, 0)) { s->reflectionBounces = (u32)bounces; changed = true; }
        changed |= UISliderFloatValue("Reverb length (s)", &s->reflectionDuration, 0.1f, 1.0f, 2);
        if (UISliderFloatValue("Reverb voices", &sources, 1.0f, 16.0f, 0)) { s->reflectionSources = (u32)sources; changed = true; }
        if (changed) AudioApplySettings();
    }
    if (UIButton("Reload Sounds.txt", (Clay_Dimensions){ 180.0f, 26.0f }, false)) AudioReloadEvents();
}

static void BusesUI(void)
{
    for (u32 b = 0; b < AudioBus_Count; b++)
    {
        f32 volume = AudioGetBusVolume((AudioBus)b);
        if (UISliderFloatValueId(AudioBusName((AudioBus)b), (s32)b, &volume, 0.0f, 1.5f, 2))
            AudioSetBusVolume((AudioBus)b, volume, 0.05f);
    }
}

static void TestsUI(void)
{
    Clay_Dimensions wide = { 220.0f, 26.0f };
    UIText("Headphones recommended. Fly around, hide behind rocks/terrain.");
    if (UIButton(AudioIsPlaying(gAudioUI.music) ? "Stop music" : "Play music", wide, AudioIsPlaying(gAudioUI.music)))
        gAudioUI.music = Toggle2D(gAudioUI.music, "music_forest");
    if (UIButton(AudioIsPlaying(gAudioUI.ambience) ? "Stop forest ambience" : "Play forest ambience", wide, AudioIsPlaying(gAudioUI.ambience)))
        gAudioUI.ambience = Toggle2D(gAudioUI.ambience, "amb_forest");

    UICheckbox("Orbiting campfire", &gAudioUI.orbit);
    UISliderFloatValue("Orbit radius", &gAudioUI.orbitRadius, 1.0f, 40.0f, 1);
    UISliderFloatValue("Orbit speed", &gAudioUI.orbitSpeed, -3.0f, 3.0f, 2);
    UICheckbox("Distance sweep (campfire)", &gAudioUI.sweep);
    UISliderFloatValue("Sweep distance", &gAudioUI.sweepDistance, 5.0f, 120.0f, 0);
    UICheckbox("Rock hits around you", &gAudioUI.ring);
    UISliderFloatValue("Hit interval", &gAudioUI.ringInterval, 0.1f, 3.0f, 2);

    u32 numEvents = Minu32(AudioNumEvents(), AUDIO_UI_MAX_EVENTS);
    if (numEvents == 0) { UIText("No events, check Assets/Audio/Sounds.txt"); return; }
    for (u32 i = 0; i < numEvents; i++) gAudioUI.eventNames[i] = AudioEventNameAt(i);
    if (gAudioUI.selectedEvent >= numEvents) gAudioUI.selectedEvent = 0;
    UIDropdown("Event", gAudioUI.eventNames, numEvents, &gAudioUI.selectedEvent);

    const char* name = gAudioUI.eventNames[gAudioUI.selectedEvent];
    CLAY(CLAY_ID("AudioEventButtons"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) }, .childGap = 8, .layoutDirection = CLAY_LEFT_TO_RIGHT }
    }) {
        Clay_Dimensions small = { 110.0f, 26.0f };
        if (UIButton("Play 2D", small, false)) AudioPlay(AudioEvent(name));
        if (UIButton("Play 8m ahead", small, false)) AudioPlay3D(AudioEvent(name), ListenerAhead(8.0f));
        if (UIButton("Place at camera", small, false)) PlaceSound(g_Camera.position);
    }
    UICheckbox("Repeat placed one shots", &gAudioUI.placedRepeat);
    UISliderFloatValue("Repeat interval", &gAudioUI.placedInterval, 0.2f, 5.0f, 1);
    UITextU32("Placed sounds", gAudioUI.numPlaced);
    CLAY(CLAY_ID("AudioPlacedButtons"), {
        .layout = { .sizing = { CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(30.0f) }, .childGap = 8, .layoutDirection = CLAY_LEFT_TO_RIGHT }
    }) {
        Clay_Dimensions small = { 170.0f, 26.0f };
        if (UIButton("Remove last placed", small, false) && gAudioUI.numPlaced > 0)
            AudioStop(gAudioUI.placed[--gAudioUI.numPlaced].handle, 0.3f);
        if (UIButton("Clear placed", small, false)) StopPlaced();
    }
    if (UIButton("Stop everything", wide, false))
    {
        AudioStopAll(0.3f);
        gAudioUI.orbit = gAudioUI.sweep = gAudioUI.ring = false;
        gAudioUI.numPlaced = 0;
    }
}

static void VoicesUI(void)
{
    u32 count = AudioDebugVoices(gAudioUI.voices, AUDIO_UI_MAX_VOICES);
    for (u32 i = 0; i < count; i++)
    {
        const AudioDebugVoice* v = &gAudioUI.voices[i];
        char* line = UIFrameStringAlloc(128);
        if (!line) return;
        char* p = WStr(line, v->event);
        p = WStr(p, v->slot >= 0 ? "  mix " : "  virtual ");
        p = WStr(p, "aud ");
        p += FloatToString(p, v->audibility, 3);
        p = WStr(p, " occ ");
        p += FloatToString(p, v->occlusion, 2);
        if (v->reverb) p = WStr(p, " reverb");
        *p = '\0';
        UIText(line);
    }
}

static bool SectionHeader(Clay_ElementId id, const char* label, bool* open)
{
    *open ^= UICollapsingHeader(id, UIStr(label), *open);
    return *open;
}

void DrawAudioWindow(bool* open)
{
    AudioUIInit();
    f32 dt = PlatformCtx.DeltaTime;
    UpdateOrbit(dt);
    UpdateSweep(dt);
    UpdateRing(dt);
    UpdateSceneSounds();
    UpdatePlaced(dt);
    DrawAudioGizmos();

    Clay_ElementId windowID = (Clay_ElementId){ .id = StringToHash("AudioWindow", 5381u) };
    if (!UIBeginWindowId(windowID, "Audio", (float2){ 560.0f, 18.0f }, (float2){ 460.0f, 780.0f }, open, 0u)) return;

    CLAY(CLAY_ID("AudioWindowScroll"), UIScrollPanelDeclaration(UIWindowRemainingHeight(windowID, CLAY_ID("AudioWindowScroll"), 12.0f), 8u)) {
        if (SectionHeader(CLAY_ID("AudioStatsHeader"), "Stats", &gAudioUI.statsOpen)) StatsUI();
        if (SectionHeader(CLAY_ID("AudioSettingsHeader"), "Settings", &gAudioUI.settingsOpen)) SettingsUI();
        if (SectionHeader(CLAY_ID("AudioBusesHeader"), "Buses", &gAudioUI.busesOpen)) BusesUI();
        if (SectionHeader(CLAY_ID("AudioTestsHeader"), "Tests", &gAudioUI.testsOpen)) TestsUI();
        if (SectionHeader(CLAY_ID("AudioScenesHeader"), "Test scenes", &gAudioUI.scenesOpen)) AudioTestScenesUI();
        UIDivider(CLAY_ID("AudioGizmoDivider"));
        UICheckbox("Emitter gizmos", &gAudioUI.gizmos);
        UICheckbox("Distance rings", &gAudioUI.ranges);
        UICheckbox("Acoustic geometry bounds", &gAudioUI.geometry);
        if (SectionHeader(CLAY_ID("AudioVoicesHeader"), "Voices", &gAudioUI.voicesOpen)) VoicesUI();
    }
    UIEndWindow();
}
