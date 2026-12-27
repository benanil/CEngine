// Game side of the audio system: sound events, virtual voices, listener, 3D parameters, occlusion.
// Every logically playing sound is a virtual voice, the most audible ones get one of the mixer slots.
#include "AudioInternal.h"

#include <SDL3/SDL_stdinc.h>
#include <box3d/box3d.h>

#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "Include/FileSystem.h"
#include "Include/CTex.h"
#include "Include/Random.h"
#include "Include/Physics.h"
#include "Include/DataStructures/HashMap.h"

#define AUDIO_EVENTS_PATH        "Assets/Audio/Sounds.txt"
#define AUDIO_EVENTS_VERSION     1
#define AUDIO_MAX_EVENT_NAME     32
#define AUDIO_OCCLUSION_RAYS     8      // raycasts per frame, round robin over spatial voices
#define AUDIO_OCCLUSION_SPEED    6.0f   // occlusion smoothing per second
#define AUDIO_OCCLUSION_SKIP     0.5f   // meters near the source the ray ignores (source sits on a surface)
#define AUDIO_VIRTUALIZE_FADE    0.06f
#define AUDIO_STEAL_FADE         0.03f
#define AUDIO_MIN_AUDIBILITY     0.0005f
#define AUDIO_PLAYING_BONUS      1.25f  // hysteresis, playing voices keep their slot over equal newcomers
#define AUDIO_HEAD_RADIUS        0.5f   // spatial blend ramps in over this distance

enum AudioVoiceFlag_
{
    AudioVoiceFlag_Active   = 1 << 0,
    AudioVoiceFlag_Spatial  = 1 << 1,
    AudioVoiceFlag_Loop     = 1 << 2,
    AudioVoiceFlag_Started  = 1 << 3, // got a mixer slot at least once, re-entering uses a short fade
    AudioVoiceFlag_Stopping = 1 << 4,
    AudioVoiceFlag_Occlude  = 1 << 5,
    AudioVoiceFlag_Reflect  = 1 << 6
};

typedef struct AudioEventDef_
{
    char name[AUDIO_MAX_EVENT_NAME];
    u32  hash;
    u32  clips[AUDIO_MAX_EVENT_CLIPS];
    f32  volume;
    f32  pitchMin, pitchMax;
    f32  minDistance, maxDistance;
    f32  fadeIn;
    f32  cooldown;
    f32  lastPlayTime;
    u8   numClips;
    u8   lastClip;
    u8   bus;
    u8   priority;
    u8   maxInstances;
    bool loop;
    bool spatial;
    bool delayed;   // speed of sound delay, distant gunshots and thunder
    bool occlusion;
    bool reflections;
} AudioEventDef;

typedef struct AudioVoice_
{
    float3 position;
    f64 cursor;          // samples, estimated while virtual
    f32 volume;
    f32 pitch;
    f32 occlusion;       // smoothed, 1 = clear
    f32 occlusionTarget;
    f32 transmission[AUDIO_NUM_BANDS];
    f32 audibility;
    f32 delay;           // seconds until the sound reaches the listener
    f32 startTime;
    u32 clip;
    u32 mixGen;          // generation of the mixer voice that plays this
    u16 event;
    u16 gen;
    s16 slot;
    u8  bus;
    u8  flags;
} AudioVoice;

typedef struct AudioCandidate_
{
    f32 score;
    u32 voice;
} AudioCandidate;

static struct
{
    AudioEventDef  events[AUDIO_MAX_EVENTS];   // append only, voices keep the index
    HashMap        eventMap;                   // name hash -> u16 event index, reserved to AUDIO_MAX_EVENTS
    AudioVoice     voices[AUDIO_MAX_VOICES];
    u16            freeVoices[AUDIO_MAX_VOICES];
    AudioCandidate candidates[AUDIO_MAX_VOICES];
    s16            slotVoice[AUDIO_MAX_MIX_VOICES]; // virtual voice using the slot, -1 none
    u32            slotGen[AUDIO_MAX_MIX_VOICES];   // mixer gen last started in the slot
    f32            busVolume[AudioBus_Count];
    float3 listenerPos, listenerForward, listenerUp, listenerRight;
    AudioSettings settings;
#if AX_STEAM_AUDIO
    AudioSteamFrame steamFrame;
#endif
    f32  time;
    u32  numEvents;
    u32  numFree;
    u32  numActive;
    u32  numMixing;
    u32  nextMixGen;
    u32  occlusionCursor;
    u32  rng;
    bool enabled;
} gAudio;

static const f32 kAirAbsorption[AUDIO_NUM_BANDS] = { 0.0002f, 0.0017f, 0.0182f }; // per meter, low mid high
static const f32 kTransmission[AUDIO_NUM_BANDS]  = { 0.35f, 0.12f, 0.04f };      // through solid geometry

static const char* const kBusNames[AudioBus_Count] = { "master", "sfx", "music", "ambient", "voice", "ui", "outdoor" };
static const char* const kSpatialModeNames[AudioSpatialMode_Count] = { "Binaural (Steam Audio)", "Panning (Steam Audio)", "Built-in" };

//------------------------------------------------------------------------
// Events: Sounds.txt, runtime text blocks and AudioRegisterEvent all go through BeginEvent

static void AddClip(AudioEventDef* e, const char* path)
{
    if (e->numClips >= AUDIO_MAX_EVENT_CLIPS) { AX_WARN("audio event %s has too many clips", e->name); return; }
    u32 clip = AudioClip_Load(path);
    if (clip != UINT32_MAX) e->clips[e->numClips++] = clip;
}

static void ApplyDesc(AudioEventDef* e, const AudioEventDesc* d)
{
    e->bus          = d->bus;
    e->volume       = d->volume;
    e->pitchMin     = d->pitchMin;
    e->pitchMax     = d->pitchMax;
    e->minDistance  = d->minDistance;
    e->maxDistance  = d->maxDistance;
    e->fadeIn       = d->fadeIn;
    e->cooldown     = d->cooldown;
    e->priority     = d->priority;
    e->maxInstances = d->maxInstances;
    e->loop         = d->loop;
    e->spatial      = d->spatial;
    e->delayed      = d->delayed;
    e->occlusion    = d->occlusion;
    e->reflections  = d->reflections;
}

static void FinalizeEvent(AudioEventDef* e)
{
    if (!e) return;
    if (e->bus >= AudioBus_Count) { AX_WARN("audio event %s invalid bus %u", e->name, e->bus); e->bus = AudioBus_SFX; }
    e->volume       = Maxf32(e->volume, 0.0f);
    e->pitchMin     = Clampf32(e->pitchMin, 0.05f, 4.0f);
    e->pitchMax     = Clampf32(Maxf32(e->pitchMax, e->pitchMin), 0.05f, 4.0f);
    e->minDistance  = Maxf32(e->minDistance, 0.01f);
    e->maxDistance  = Maxf32(e->maxDistance, e->minDistance + 0.01f);
    e->maxInstances = (u8)Maxu32(e->maxInstances, 1u);
    if (e->numClips == 0) AX_WARN("audio event %s has no clips", e->name);
}

// adds an event or redefines the one with the same name in place: the index stays, so playing
// instances and stored AudioEventIDs keep working and pick up the new settings
static AudioEventDef* BeginEvent(const char* name)
{
    if (!name || !*name) { AX_WARN("audio event without a name"); return NULL; }
    u32 hash = StringToHash(name, 0u);
    AudioEventDef* e = NULL;
    const u16* found = (const u16*)HMFind(&gAudio.eventMap, hash);
    if (found)
    {
        e = &gAudio.events[*found];
        if (SDL_strncmp(e->name, name, AUDIO_MAX_EVENT_NAME - 1) != 0)
        {
            AX_WARN("audio event name hash collision %s %s", name, e->name);
            return NULL;
        }
    }
    else
    {
        if (gAudio.numEvents >= AUDIO_MAX_EVENTS) { AX_WARN("audio event limit reached %s", name); return NULL; }
        u16 index = (u16)gAudio.numEvents++;
        HMInsert(&gAudio.eventMap, hash, &index);
        e = &gAudio.events[index];
    }
    MemsetZero(e, sizeof(AudioEventDef));
    StringCopy(name, e->name, AUDIO_MAX_EVENT_NAME);
    e->hash         = hash;
    e->lastPlayTime = -1000.0f;
    AudioEventDesc defaults = AudioDefaultEventDesc();
    ApplyDesc(e, &defaults);
    return e;
}

static u8 ParseBus(const char* name)
{
    for (u8 b = 0; b < AudioBus_Count; b++)
        if (SDL_strcmp(name, kBusNames[b]) == 0) return b;
    AX_WARN("audio unknown bus %s", name);
    return AudioBus_SFX;
}

// CTex records, one key per line, 'event' starts a new definition:
// event rock_hit / bus sfx / clip path / volume 0.9 / pitch 0.9 1.1 / distance 1 40
// priority 0-255 / maxInstances 4 / loop 0 / spatial 1 / delay 0 / occlusion 1 / fadeIn 0 / cooldown 0.05
static void ParseEventLine(CTexReader* r, AudioEventDef** current, u32* count)
{
    char word[256];
    if (CTexKeyIs(r, "event"))
    {
        FinalizeEvent(*current);
        CTexReadStr(r, word, AUDIO_MAX_EVENT_NAME);
        *current = r->failed ? NULL : BeginEvent(word);
        *count += *current != NULL;
        return;
    }

    AudioEventDef* e = *current;
    if (!e) return;

         if (CTexKeyIs(r, "clip"))         { if (CTexReadStr(r, word, sizeof(word)) > 0) AddClip(e, word); }
    else if (CTexKeyIs(r, "bus"))          { CTexReadStr(r, word, sizeof(word)); e->bus = ParseBus(word); }
    else if (CTexKeyIs(r, "volume"))       e->volume = CTexReadF32(r);
    else if (CTexKeyIs(r, "pitch"))        { e->pitchMin = CTexReadF32(r); if (CTexHasValue(r)) e->pitchMax = CTexReadF32(r); }
    else if (CTexKeyIs(r, "distance"))     { e->minDistance = CTexReadF32(r); if (CTexHasValue(r)) e->maxDistance = CTexReadF32(r); }
    else if (CTexKeyIs(r, "fadeIn"))       e->fadeIn       = CTexReadF32(r);
    else if (CTexKeyIs(r, "cooldown"))     e->cooldown     = CTexReadF32(r);
    else if (CTexKeyIs(r, "priority"))     e->priority     = (u8)Clamps32((s32)CTexReadInt(r), 0, 255);
    else if (CTexKeyIs(r, "maxInstances")) e->maxInstances = (u8)Clamps32((s32)CTexReadInt(r), 1, 255);
    else if (CTexKeyIs(r, "loop"))         e->loop         = CTexReadInt(r) != 0;
    else if (CTexKeyIs(r, "spatial"))      e->spatial      = CTexReadInt(r) != 0;
    else if (CTexKeyIs(r, "delay"))        e->delayed      = CTexReadInt(r) != 0;
    else if (CTexKeyIs(r, "occlusion"))    e->occlusion    = CTexReadInt(r) != 0;
    else if (CTexKeyIs(r, "reflections"))  e->reflections  = CTexReadInt(r) != 0;
    else AX_WARN("audio event %s unknown key '%s'", e->name, r->key);
}

static u32 ParseEvents(CTexReader* r)
{
    u32 count = 0;
    AudioEventDef* current = NULL;
    while (CTexNextLine(r)) ParseEventLine(r, &current, &count);
    FinalizeEvent(current);
    if (r->failed) AX_WARN("audio events parse stopped at line %u", r->line);
    return count;
}

static void LoadEvents(void)
{
    CTexReader r;
    if (CTexReaderOpen(&r, AUDIO_EVENTS_PATH, "sounds", AUDIO_EVENTS_VERSION)) ParseEvents(&r);
    else AX_WARN("audio events file missing or invalid %s", AUDIO_EVENTS_PATH);
    CTexReaderClose(&r);
}

//------------------------------------------------------------------------
// Voices

static AudioVoice* GetVoice(AudioHandle handle)
{
    u32 index = handle & 0xFFFFu;
    if (handle == AUDIO_INVALID_HANDLE || index >= AUDIO_MAX_VOICES) return NULL;
    AudioVoice* v = &gAudio.voices[index];
    if (!(v->flags & AudioVoiceFlag_Active) || v->gen != (u16)(handle >> 16)) return NULL;
    return v;
}

// fits SDL_AtomicInt, never 0 so a fresh slot (finishedGen 0) is free
static u32 NextMixGen(void)
{
    gAudio.nextMixGen = (gAudio.nextMixGen + 1u) & 0x7FFFFFFFu;
    gAudio.nextMixGen += gAudio.nextMixGen == 0u;
    return gAudio.nextMixGen;
}

static void SendStop(AudioVoice* v, f32 fade)
{
    if (v->slot < 0) return;
    AudioCmd cmd = { .type = AudioCmd_Stop, .slot = (u8)v->slot, .gen = v->mixGen, .fade = fade };
    AudioMixer_Push(&cmd);
    gAudio.slotVoice[v->slot] = -1;
    v->slot = -1;
}

static void FreeVoice(u32 index)
{
    AudioVoice* v = &gAudio.voices[index];
    if (v->slot >= 0 && gAudio.slotVoice[v->slot] == (s16)index) gAudio.slotVoice[v->slot] = -1;
    v->flags = 0;
    v->slot  = -1;
    gAudio.freeVoices[gAudio.numFree++] = (u16)index;
    gAudio.numActive--;
}

static bool SlotIsFree(u32 slot)
{
    return gAudio.slotVoice[slot] < 0 &&
           (u32)SDL_GetAtomicInt(&g_AudioSlots[slot].finishedGen) == gAudio.slotGen[slot];
}

static f32 DistanceAttenuation(const AudioEventDef* e, f32 distance)
{
    f32 inverse = e->minDistance / Maxf32(distance, e->minDistance);
    f32 edge    = 1.0f - SmoothStep(e->maxDistance * 0.75f, e->maxDistance, distance);
    return inverse * edge;
}

static void ComputeSpatial(const AudioVoice* v, const AudioEventDef* e, AudioSpatialParams* sp, f32* outAttenuation)
{
    float3 toSource = F3Sub(v->position, gAudio.listenerPos);
    f32 distance = F3Len(toSource);
    float3 dir = distance > 1e-4f ? F3DivF(toSource, distance) : gAudio.listenerForward;

    // steam audio listener space: +x right, +y up, -z ahead
    sp->direction[0] =  F3Dot(dir, gAudio.listenerRight);
    sp->direction[1] =  F3Dot(dir, gAudio.listenerUp);
    sp->direction[2] = -F3Dot(dir, gAudio.listenerForward);
    sp->distanceAttenuation = DistanceAttenuation(e, distance);
    for (u32 b = 0; b < AUDIO_NUM_BANDS; b++)
    {
        sp->airAbsorption[b] = Expf(-kAirAbsorption[b] * distance);
        sp->transmission[b]  = v->transmission[b];
    }
    sp->occlusion    = v->occlusion;
    sp->spatialBlend = Saturatef32(distance / AUDIO_HEAD_RADIUS);
    *outAttenuation  = sp->distanceAttenuation;
}

// volume of a bus with the buses it is mixed into
static f32 BusGain(u32 bus)
{
    f32 gain = gAudio.busVolume[bus] * gAudio.busVolume[AudioBus_Master];
    return bus == AudioBus_Outdoor ? gain * gAudio.busVolume[AudioBus_Ambient] : gain;
}

static u8 VoiceCmdFlags(const AudioVoice* v)
{
    u8 flags = 0;
    if (v->flags & AudioVoiceFlag_Loop)    flags |= AudioCmdFlag_Loop;
    if (v->flags & AudioVoiceFlag_Spatial) flags |= AudioCmdFlag_Spatial;
    if ((v->flags & AudioVoiceFlag_Reflect) && gAudio.settings.reflections) flags |= AudioCmdFlag_Reflections;
    return flags;
}

static void SendStart(u32 index, u32 slot)
{
    AudioVoice* v = &gAudio.voices[index];
    const AudioEventDef* e = &gAudio.events[v->event];
    const AudioClip* clip = &g_AudioClips[v->clip];

    AudioCmd cmd = { 0 };
    cmd.type        = AudioCmd_Start;
    cmd.slot        = (u8)slot;
    cmd.bus         = v->bus;
    cmd.gen         = NextMixGen();
    cmd.clip        = v->clip;
    cmd.startSample = (u32)(v->cursor) % clip->numSamples;
    cmd.volume      = v->volume;
    cmd.pitch       = v->pitch;
    cmd.flags       = VoiceCmdFlags(v);
    cmd.fade = (v->flags & AudioVoiceFlag_Started) ? AUDIO_VIRTUALIZE_FADE : e->fadeIn;
    if (v->flags & AudioVoiceFlag_Spatial)
    {
        f32 attenuation;
        ComputeSpatial(v, e, &cmd.spatial, &attenuation);
    }
    if (!AudioMixer_Push(&cmd)) return;

    v->slot   = (s16)slot;
    v->mixGen = cmd.gen;
    v->flags |= AudioVoiceFlag_Started;
    gAudio.slotVoice[slot] = (s16)index;
    gAudio.slotGen[slot]   = cmd.gen;
}

//------------------------------------------------------------------------
// Occlusion

static void SetTransmission(AudioVoice* v, const f32 transmission[AUDIO_NUM_BANDS])
{
    for (u32 b = 0; b < AUDIO_NUM_BANDS; b++) v->transmission[b] = transmission[b];
}

// steam audio volumetric occlusion when acoustic geometry exists, otherwise round robin box3d raycasts
static void UpdateOcclusion(f32 dt)
{
    b3WorldId world = Physics_GetWorld();
    bool physics = b3World_IsValid(world);

    b3QueryFilter filter = b3DefaultQueryFilter();
    filter.maskBits = PhysBit_Surface | PhysBit_Terrain;

    u8 need = AudioVoiceFlag_Active | AudioVoiceFlag_Spatial | AudioVoiceFlag_Occlude;
    bool steamDirect = false;
    for (u32 i = 0; i < AUDIO_MAX_VOICES; i++)
    {
        AudioVoice* v = &gAudio.voices[i];
        if ((v->flags & need) != need || !gAudio.settings.occlusion)
        {
            v->occlusionTarget = 1.0f;
            continue;
        }
#if AX_STEAM_AUDIO
        f32 occlusion, transmission[AUDIO_NUM_BANDS];
        if (v->slot >= 0 && gAudio.settings.physicsGeometry && AudioSteam_GetDirect((u32)v->slot, &occlusion, transmission))
        {
            v->occlusionTarget = occlusion;
            SetTransmission(v, transmission);
            steamDirect = true;
        }
#endif
    }

    u32 rays = 0;
    for (u32 n = 0; n < AUDIO_MAX_VOICES && rays < AUDIO_OCCLUSION_RAYS && physics && !steamDirect && gAudio.settings.occlusion; n++)
    {
        u32 i = (gAudio.occlusionCursor + n) % AUDIO_MAX_VOICES;
        AudioVoice* v = &gAudio.voices[i];
        if ((v->flags & need) != need || v->slot < 0) continue;

        SetTransmission(v, kTransmission);
        float3 toSource = F3Sub(v->position, gAudio.listenerPos);
        f32 distance = F3Len(toSource);
        f32 length = distance - AUDIO_OCCLUSION_SKIP;
        rays++;
        if (length <= 0.05f) { v->occlusionTarget = 1.0f; continue; }

        float3 translation = F3MulF(toSource, length / distance);
        b3RayResult hit = b3World_CastRayClosest(world, Float3ToB3Vec3(gAudio.listenerPos), Float3ToB3Vec3(translation), filter);
        v->occlusionTarget = hit.hit ? 0.0f : 1.0f;
        gAudio.occlusionCursor = i + 1u;
    }

    f32 step = AUDIO_OCCLUSION_SPEED * dt;
    for (u32 i = 0; i < AUDIO_MAX_VOICES; i++)
    {
        AudioVoice* v = &gAudio.voices[i];
        if (v->flags & AudioVoiceFlag_Active) v->occlusion = MoveTowards(v->occlusion, v->occlusionTarget, step);
    }
}

//------------------------------------------------------------------------
// Public API

bool AudioInit(void)
{
    MemsetZero(&gAudio, sizeof(gAudio));
    for (u32 i = 0; i < AUDIO_MAX_VOICES; i++)
    {
        gAudio.voices[i].slot = -1;
        gAudio.freeVoices[i]  = (u16)(AUDIO_MAX_VOICES - 1u - i);
    }
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++) gAudio.slotVoice[i] = -1;
    for (u32 b = 0; b < AudioBus_Count; b++) gAudio.busVolume[b] = 1.0f;
    gAudio.numFree         = AUDIO_MAX_VOICES;
    gAudio.rng             = Seed32();
    gAudio.listenerForward = (float3){ 0.0f, 0.0f, 1.0f };
    gAudio.listenerUp      = (float3){ 0.0f, 1.0f, 0.0f };
    gAudio.listenerRight   = (float3){ -1.0f, 0.0f, 0.0f };
    gAudio.settings = (AudioSettings){
        .spatialMode        = AudioSpatialMode_Binaural,
        .occlusion          = true,
        .reflections        = true,
        .physicsGeometry    = true,
        .reverbGain         = 0.7f,
        .reflectionInterval = 0.05f,
        .reflectionRays     = 1024,
        .reflectionBounces  = 4,
        .reflectionDuration = 1.0f,
        .reflectionSources  = 8
    };

    if (!AudioMixer_Init()) {
        AX_WARN("audio disabled, mixer init failed");
        return false;
    }
    if (!AudioMixer_HasSteamAudio()) gAudio.settings.spatialMode = AudioSpatialMode_Builtin;
    gAudio.enabled  = true;
    gAudio.eventMap = HMCreate(AUDIO_MAX_EVENTS, sizeof(u16)); // never grows, BeginEvent caps the count
    AudioApplySettings();
    LoadEvents();
    return true;
}

AudioSettings* AudioGetSettings(void)
{
    return &gAudio.settings;
}

void AudioApplySettings(void)
{
    AudioSettings* s = &gAudio.settings;
    if (!AudioMixer_HasSteamAudio()) s->spatialMode = AudioSpatialMode_Builtin;
    s->spatialMode        = Minu32(s->spatialMode, AudioSpatialMode_Builtin);
    s->reverbGain         = Clampf32(s->reverbGain, 0.0f, 4.0f);
    s->reflectionInterval = Clampf32(s->reflectionInterval, 0.02f, 2.0f);
    s->reflectionRays     = Clampu32(s->reflectionRays, 64u, AUDIO_REFLECTION_MAX_RAYS);
    s->reflectionBounces  = Clampu32(s->reflectionBounces, 1u, AUDIO_REFLECTION_MAX_BOUNCES);
    s->reflectionDuration = Clampf32(s->reflectionDuration, 0.1f, AUDIO_REFLECTION_DURATION);
    s->reflectionSources  = Clampu32(s->reflectionSources, 1u, AUDIO_REFLECTION_SLOTS);
    AudioCmd cmd = { .type = AudioCmd_Settings, .flags = s->spatialMode, .bus = (u8)s->reflections, .volume = s->reverbGain };
    AudioMixer_Push(&cmd);
}

typedef struct ReverbPreset_
{
    u32 rays, bounces, sources;
    f32 duration, interval;
} ReverbPreset;

// Medium matches the AudioInit defaults
static const ReverbPreset kReverbPresets[AudioReverbQuality_Custom] = {
    {  512, 2,  4, 0.5f, 0.1f  },
    { 1024, 4,  8, 1.0f, 0.05f },
    { 2048, 8, 16, 1.0f, 0.05f },
};
static const char* const kReverbQualityNames[AudioReverbQuality_Count] = { "Low", "Medium", "High", "Custom" };

void AudioSetReverbQuality(AudioReverbQuality quality)
{
    if (quality >= AudioReverbQuality_Custom) { AX_WARN("audio reverb quality %u has no preset", quality); return; }
    const ReverbPreset* p = &kReverbPresets[quality];
    AudioSettings* s = &gAudio.settings;
    s->reflectionRays     = p->rays;
    s->reflectionBounces  = p->bounces;
    s->reflectionSources  = p->sources;
    s->reflectionDuration = p->duration;
    s->reflectionInterval = p->interval;
    AudioApplySettings();
}

AudioReverbQuality AudioGetReverbQuality(void)
{
    const AudioSettings* s = &gAudio.settings;
    for (u32 q = 0; q < AudioReverbQuality_Custom; q++)
    {
        const ReverbPreset* p = &kReverbPresets[q];
        bool match = s->reflectionRays == p->rays && s->reflectionBounces == p->bounces && s->reflectionSources == p->sources &&
                     Absf32(s->reflectionDuration - p->duration) < 0.005f && Absf32(s->reflectionInterval - p->interval) < 0.005f;
        if (match) return (AudioReverbQuality)q;
    }
    return AudioReverbQuality_Custom;
}

const char* AudioReverbQualityName(AudioReverbQuality quality)
{
    return quality < AudioReverbQuality_Count ? kReverbQualityNames[quality] : "invalid";
}

const char* AudioBusName(AudioBus bus)
{
    return bus < AudioBus_Count ? kBusNames[bus] : "invalid";
}

const char* AudioSpatialModeName(AudioSpatialMode mode)
{
    return mode < AudioSpatialMode_Count ? kSpatialModeNames[mode] : "invalid";
}

void AudioDestroy(void)
{
    if (!gAudio.enabled) return;
    AudioMixer_Destroy();
    AudioClip_DestroyAll();
    HMDestroy(&gAudio.eventMap);
    gAudio.numEvents = 0;
    gAudio.enabled   = false;
}

void AudioSetListener(float3 position, float3 forward, float3 up)
{
    gAudio.listenerPos     = position;
    gAudio.listenerForward = F3NormSafe(forward);
    gAudio.listenerRight   = F3NormSafe(F3Cross(gAudio.listenerForward, up));
    gAudio.listenerUp      = F3Cross(gAudio.listenerRight, gAudio.listenerForward);
}

AudioEventID AudioEvent(const char* name)
{
    return StringToHash(name, 0u);
}

static AudioEventDef* FindEvent(AudioEventID id, u32* outIndex)
{
    const u16* index = (const u16*)HMFind(&gAudio.eventMap, id);
    if (!index) return NULL;
    *outIndex = *index;
    return &gAudio.events[*index];
}

AudioEventDesc AudioDefaultEventDesc(void)
{
    AudioEventDesc d;
    MemsetZero(&d, sizeof(d));
    d.bus          = AudioBus_SFX;
    d.volume       = 1.0f;
    d.pitchMin     = 1.0f;
    d.pitchMax     = 1.0f;
    d.minDistance  = 1.0f;
    d.maxDistance  = 50.0f;
    d.priority     = 128;
    d.maxInstances = 8;
    d.spatial      = true;
    d.occlusion    = true;
    d.reflections  = true;
    return d;
}

AudioEventID AudioRegisterEvent(const char* name, const AudioEventDesc* desc)
{
    if (!gAudio.enabled) { AX_WARN("audio disabled, event %s not registered", name); return 0u; }
    AudioEventDef* e = BeginEvent(name);
    if (!e) return 0u;
    ApplyDesc(e, desc);
    u32 numClips = Minu32(desc->numClips, AUDIO_EVENT_MAX_CLIPS);
    for (u32 i = 0; i < numClips; i++) AddClip(e, desc->clips[i]);
    FinalizeEvent(e);
    return e->hash;
}

u32 AudioRegisterEventsText(const char* text)
{
    if (!gAudio.enabled || !text) { AX_WARN("audio disabled or no text, events not registered"); return 0u; }
    CTexReader r;
    CTexReaderFromText(&r, text); // no header, same records as Sounds.txt
    return ParseEvents(&r);
}

bool AudioHasEvent(AudioEventID id)
{
    return gAudio.enabled && HMContains(&gAudio.eventMap, id);
}

// keeps maxInstances, the oldest instance of the event gets stolen
static void LimitInstances(u32 eventIndex, u32 maxInstances)
{
    u32 count = 0, oldest = UINT32_MAX;
    f32 oldestTime = FLT_MAX;
    for (u32 i = 0; i < AUDIO_MAX_VOICES; i++)
    {
        AudioVoice* v = &gAudio.voices[i];
        if (!(v->flags & AudioVoiceFlag_Active) || v->event != eventIndex || (v->flags & AudioVoiceFlag_Stopping)) continue;
        count++;
        if (v->startTime < oldestTime) { oldestTime = v->startTime; oldest = i; }
    }
    if (count < maxInstances || oldest == UINT32_MAX) return;
    AudioVoice* v = &gAudio.voices[oldest];
    v->flags |= AudioVoiceFlag_Stopping;
    SendStop(v, AUDIO_STEAL_FADE);
}

static AudioHandle PlayInternal(AudioEventID id, float3 position, bool positional)
{
    if (!gAudio.enabled) return AUDIO_INVALID_HANDLE;

    u32 eventIndex = 0;
    AudioEventDef* e = FindEvent(id, &eventIndex);
    if (!e) { AX_WARN("audio event not found %u", id); return AUDIO_INVALID_HANDLE; }
    if (e->numClips == 0) return AUDIO_INVALID_HANDLE;
    if (gAudio.time - e->lastPlayTime < e->cooldown) return AUDIO_INVALID_HANDLE;

    LimitInstances(eventIndex, e->maxInstances);
    if (gAudio.numFree == 0) { AX_WARN("audio voice limit reached"); return AUDIO_INVALID_HANDLE; }

    // random variation, never the same clip twice in a row
    u32 pick = 0;
    if (e->numClips > 1)
    {
        pick = PCG2Next(&gAudio.rng) % (e->numClips - 1u);
        pick += pick >= e->lastClip;
    }
    e->lastClip     = (u8)pick;
    e->lastPlayTime = gAudio.time;

    u32 index = gAudio.freeVoices[--gAudio.numFree];
    gAudio.numActive++;
    AudioVoice* v = &gAudio.voices[index];
    u16 gen = (u16)(v->gen + 1u);
    MemsetZero(v, sizeof(AudioVoice));
    v->gen             = gen ? gen : 1u;
    v->slot            = -1;
    v->event           = (u16)eventIndex;
    v->clip            = e->clips[pick];
    v->bus             = e->bus;
    v->volume          = e->volume;
    v->pitch           = e->pitchMin + (e->pitchMax - e->pitchMin) * NextFloat01(PCG2Next(&gAudio.rng));
    v->position        = position;
    v->occlusion       = 1.0f;
    v->occlusionTarget = 1.0f;
    v->startTime       = gAudio.time;
    v->flags           = AudioVoiceFlag_Active;
    SetTransmission(v, kTransmission);
    if (e->loop) v->flags |= AudioVoiceFlag_Loop;

    bool spatial = positional && e->spatial;
    if (spatial)
    {
        v->flags |= AudioVoiceFlag_Spatial;
        if (e->occlusion)   v->flags |= AudioVoiceFlag_Occlude;
        if (e->reflections) v->flags |= AudioVoiceFlag_Reflect;
        if (e->delayed)   v->delay = F3Len(F3Sub(position, gAudio.listenerPos)) / AUDIO_SPEED_OF_SOUND;
    }
    return ((u32)v->gen << 16) | index;
}

AudioHandle AudioPlay(AudioEventID id)
{
    return PlayInternal(id, gAudio.listenerPos, false);
}

AudioHandle AudioPlay3D(AudioEventID id, float3 position)
{
    return PlayInternal(id, position, true);
}

void AudioStop(AudioHandle handle, f32 fadeSeconds)
{
    AudioVoice* v = GetVoice(handle);
    if (!v) return;
    v->flags |= AudioVoiceFlag_Stopping;
    SendStop(v, fadeSeconds);
}

void AudioStopAll(f32 fadeSeconds)
{
    for (u32 i = 0; i < AUDIO_MAX_VOICES; i++)
    {
        AudioVoice* v = &gAudio.voices[i];
        if (!(v->flags & AudioVoiceFlag_Active)) continue;
        v->flags |= AudioVoiceFlag_Stopping;
        SendStop(v, fadeSeconds);
    }
}

bool AudioIsPlaying(AudioHandle handle)
{
    return GetVoice(handle) != NULL;
}

void AudioSetPosition(AudioHandle handle, float3 position)
{
    AudioVoice* v = GetVoice(handle);
    if (v) v->position = position;
}

void AudioSetVolume(AudioHandle handle, f32 volume)
{
    AudioVoice* v = GetVoice(handle);
    if (v) v->volume = gAudio.events[v->event].volume * Maxf32(volume, 0.0f);
}

void AudioSetPitch(AudioHandle handle, f32 pitch)
{
    AudioVoice* v = GetVoice(handle);
    if (v) v->pitch = Clampf32(pitch, 0.05f, 4.0f);
}

void AudioSetBusVolume(AudioBus bus, f32 volume, f32 fadeSeconds)
{
    if (bus >= AudioBus_Count) { AX_WARN("audio invalid bus %u", bus); return; }
    gAudio.busVolume[bus] = Maxf32(volume, 0.0f);
    AudioCmd cmd = { .type = AudioCmd_BusVolume, .bus = bus, .volume = gAudio.busVolume[bus], .fade = fadeSeconds };
    AudioMixer_Push(&cmd);
}

f32 AudioGetBusVolume(AudioBus bus)
{
    return bus < AudioBus_Count ? gAudio.busVolume[bus] : 0.0f;
}

void AudioSetBusLowpass(AudioBus bus, f32 cutoffHz, f32 fadeSeconds)
{
    if (bus >= AudioBus_Count) { AX_WARN("audio invalid bus %u", bus); return; }
    AudioCmd cmd = { .type = AudioCmd_BusLowpass, .bus = bus, .pitch = Clampf32(cutoffHz, 20.0f, AUDIO_LOWPASS_OFF), .fade = fadeSeconds };
    AudioMixer_Push(&cmd);
}

void AudioSetSpatialMode(AudioSpatialMode mode)
{
    gAudio.settings.spatialMode = mode;
    AudioApplySettings();
}

void AudioReloadEvents(void)
{
    if (!gAudio.enabled) return;
    LoadEvents(); // redefines in place, playing sounds continue with the new settings
}

u32 AudioNumActiveVoices(void) { return gAudio.numActive; }
u32 AudioNumMixingVoices(void) { return gAudio.numMixing; }

static int CompareCandidates(const void* a, const void* b)
{
    f32 sa = ((const AudioCandidate*)a)->score, sb = ((const AudioCandidate*)b)->score;
    return (sa < sb) - (sa > sb); // descending
}

void AudioUpdate(f32 dt)
{
    if (!gAudio.enabled) return;
    gAudio.time += dt;

    // 1. retire finished voices, advance virtual ones, score the rest
    u32 numCandidates = 0;
    for (u32 i = 0; i < AUDIO_MAX_VOICES; i++)
    {
        AudioVoice* v = &gAudio.voices[i];
        if (!(v->flags & AudioVoiceFlag_Active)) continue;
        const AudioEventDef* e = &gAudio.events[v->event];
        const AudioClip* clip = &g_AudioClips[v->clip];

        bool finished = v->slot >= 0 && (u32)SDL_GetAtomicInt(&g_AudioSlots[v->slot].finishedGen) == v->mixGen;
        if (finished || ((v->flags & AudioVoiceFlag_Stopping) && v->slot < 0)) { FreeVoice(i); continue; }

        if (v->delay > 0.0f) { v->delay -= dt; continue; }

        if (v->slot >= 0)
        {
            // position is only valid once the mixer applied our start command
            if ((u32)SDL_GetAtomicInt(&g_AudioSlots[v->slot].playingGen) == v->mixGen)
                v->cursor = (f64)(u32)SDL_GetAtomicInt(&g_AudioSlots[v->slot].position);
        }
        else
        {
            v->cursor += (f64)dt * v->pitch * AUDIO_SAMPLE_RATE;
            if (v->cursor >= clip->numSamples)
            {
                if (!(v->flags & AudioVoiceFlag_Loop)) { FreeVoice(i); continue; }
                v->cursor -= (f64)clip->numSamples * (f64)(u64)(v->cursor / clip->numSamples);
            }
        }

        f32 attenuation = 1.0f;
        if (v->flags & AudioVoiceFlag_Spatial)
            attenuation = DistanceAttenuation(e, F3Len(F3Sub(v->position, gAudio.listenerPos)));

        // occlusion stays out of the ranking: it is only simulated for mixing voices, a blocked voice that
        // went virtual would never learn the wall is gone
        v->audibility = v->volume * BusGain(v->bus) * attenuation;
        if (v->flags & AudioVoiceFlag_Stopping) continue; // fading out in its slot
        if (v->audibility < AUDIO_MIN_AUDIBILITY) continue;

        f32 score = v->audibility * (0.25f + (f32)e->priority * (1.0f / 255.0f));
        if (v->slot >= 0) score *= AUDIO_PLAYING_BONUS;
        gAudio.candidates[numCandidates++] = (AudioCandidate){ score, i };
    }

    if (numCandidates > 1)
        QuickSort(gAudio.candidates, 0, (int)numCandidates - 1, sizeof(AudioCandidate), CompareCandidates);

    // 2. voices that lost their place go virtual, the mixer reports their position back above
    u32 numWinners = Minu32(numCandidates, AUDIO_MAX_MIX_VOICES);
    for (u32 c = numWinners; c < numCandidates; c++)
        SendStop(&gAudio.voices[gAudio.candidates[c].voice], AUDIO_VIRTUALIZE_FADE);
    for (u32 i = 0; i < AUDIO_MAX_VOICES; i++)
    {
        AudioVoice* v = &gAudio.voices[i];
        bool inaudible = (v->flags & AudioVoiceFlag_Active) && !(v->flags & AudioVoiceFlag_Stopping) &&
                         v->slot >= 0 && v->audibility < AUDIO_MIN_AUDIBILITY;
        if (inaudible) SendStop(v, AUDIO_VIRTUALIZE_FADE);
    }

    // 3. winners without a slot take a free one
    u32 freeSlot = 0;
    for (u32 c = 0; c < numWinners; c++)
    {
        u32 index = gAudio.candidates[c].voice;
        if (gAudio.voices[index].slot >= 0) continue;
        while (freeSlot < AUDIO_MAX_MIX_VOICES && !SlotIsFree(freeSlot)) freeSlot++;
        if (freeSlot >= AUDIO_MAX_MIX_VOICES) break; // remaining slots still fading, next frame
        SendStart(index, freeSlot);
    }

    // 4. acoustic simulation, occlusion, then push the latest parameters of every mixing voice
#if AX_STEAM_AUDIO
    AudioSteamFrame* frame = &gAudio.steamFrame;
    frame->listenerPos        = gAudio.listenerPos;
    frame->listenerForward    = gAudio.listenerForward;
    frame->listenerUp         = gAudio.listenerUp;
    frame->listenerRight      = gAudio.listenerRight;
    frame->dt                 = dt;
    frame->reflectionInterval = gAudio.settings.reflectionInterval;
    frame->reflectionRays     = gAudio.settings.reflectionRays;
    frame->reflectionBounces  = gAudio.settings.reflectionBounces;
    frame->reflectionDuration = gAudio.settings.reflectionDuration;
    frame->reflectionSources  = gAudio.settings.reflectionSources;
    frame->occlusion          = gAudio.settings.occlusion;
    frame->reflections        = gAudio.settings.reflections && gAudio.settings.spatialMode != AudioSpatialMode_Builtin;
    frame->geometry           = gAudio.settings.physicsGeometry;
    for (u32 slot = 0; slot < AUDIO_MAX_MIX_VOICES; slot++)
    {
        s16 index = gAudio.slotVoice[slot];
        const AudioVoice* v = index >= 0 ? &gAudio.voices[index] : NULL;
        bool spatial = v && (v->flags & AudioVoiceFlag_Spatial);
        frame->slots[slot].active      = spatial;
        frame->slots[slot].reflections = spatial && (v->flags & AudioVoiceFlag_Reflect);
        frame->slots[slot].gen         = v ? v->mixGen : 0u;
        frame->slots[slot].audibility  = spatial ? v->audibility : 0.0f;
        if (spatial) frame->slots[slot].position = v->position;
    }
    AudioSteam_Update(frame);
#endif
    UpdateOcclusion(dt);

    AudioCmd listener = { .type = AudioCmd_Listener };
    listener.spatial.direction[0] = gAudio.listenerForward.x; listener.spatial.transmission[0] = gAudio.listenerUp.x;
    listener.spatial.direction[1] = gAudio.listenerForward.y; listener.spatial.transmission[1] = gAudio.listenerUp.y;
    listener.spatial.direction[2] = gAudio.listenerForward.z; listener.spatial.transmission[2] = gAudio.listenerUp.z;
    AudioMixer_Push(&listener);

    gAudio.numMixing = 0;
    for (u32 slot = 0; slot < AUDIO_MAX_MIX_VOICES; slot++)
    {
        s16 index = gAudio.slotVoice[slot];
        if (index < 0) continue;
        AudioVoice* v = &gAudio.voices[index];
        gAudio.numMixing++;
        if (v->flags & AudioVoiceFlag_Stopping) continue;

        AudioCmd cmd = { 0 };
        cmd.type   = AudioCmd_Update;
        cmd.slot   = (u8)slot;
        cmd.gen    = v->mixGen;
        cmd.volume = v->volume;
        cmd.pitch  = v->pitch;
        cmd.flags  = VoiceCmdFlags(v);
        if (v->flags & AudioVoiceFlag_Spatial)
        {
            f32 attenuation;
            ComputeSpatial(v, &gAudio.events[v->event], &cmd.spatial, &attenuation);
        }
        if (!AudioMixer_Push(&cmd)) break; // device stalled, try again next frame
    }
}

//------------------------------------------------------------------------
// Debug

void AudioGetStats(AudioStats* out)
{
    MemsetZero(out, sizeof(AudioStats));
    out->device           = gAudio.enabled;
    out->activeVoices     = gAudio.numActive;
    out->mixingVoices     = gAudio.numMixing;
    if (!gAudio.enabled) return;
    out->mixerLoad        = AudioMixerLoad();
    out->reflectionVoices = AudioMixer_ReflectionVoices();
    out->steamAudio       = AudioMixer_HasSteamAudio();
    for (u32 b = 0; b < AudioBus_Count; b++) out->busPeak[b] = AudioMixer_BusPeak(b);
#if AX_STEAM_AUDIO
    if (out->steamAudio) AudioSteam_Stats(out);
#endif
}

u32 AudioNumEvents(void)
{
    return gAudio.numEvents;
}

const char* AudioEventNameAt(u32 index)
{
    return index < gAudio.numEvents ? gAudio.events[index].name : "";
}

u32 AudioDebugVoices(AudioDebugVoice* out, u32 capacity)
{
    u32 count = 0;
    for (u32 i = 0; i < AUDIO_MAX_VOICES && count < capacity; i++)
    {
        const AudioVoice* v = &gAudio.voices[i];
        if (!(v->flags & AudioVoiceFlag_Active)) continue;
        const AudioEventDef* e = &gAudio.events[v->event];
        bool reverb = false;
#if AX_STEAM_AUDIO
        reverb = v->slot >= 0 && AudioSteam_ReverbSource((u32)v->slot) >= 0;
#endif
        out[count++] = (AudioDebugVoice){
            .reverb      = reverb,
            .position    = v->position,
            .event       = e->name,
            .audibility  = v->audibility,
            .occlusion   = v->occlusion,
            .minDistance = e->minDistance,
            .maxDistance = e->maxDistance,
            .slot        = v->slot,
            .spatial     = (v->flags & AudioVoiceFlag_Spatial) != 0,
            .loop        = (v->flags & AudioVoiceFlag_Loop) != 0
        };
    }
    return count;
}

u32 AudioDebugGeometry(float3* outMin, float3* outMax, u32 capacity)
{
#if AX_STEAM_AUDIO
    if (gAudio.enabled && AudioMixer_HasSteamAudio()) return AudioSteam_DebugGeometry(outMin, outMax, capacity);
#endif
    (void)outMin; (void)outMax; (void)capacity;
    return 0;
}
