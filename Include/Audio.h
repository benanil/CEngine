#ifndef AUDIO_H
#define AUDIO_H

/********************************************************************************
*    Purpose: game facing audio API                                              *
*    SDL3 device callback mixer, QOA clips, Steam Audio binaural 3D sound,       *
*    box3d raycast occlusion, virtual voices, data driven sound events.          *
********************************************************************************/

#include "Common.h"
#include "Math/Vector.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum AudioBus_
{
    AudioBus_Master,
    AudioBus_SFX,
    AudioBus_Music,
    AudioBus_Ambient,
    AudioBus_Voice,
    AudioBus_UI,
    AudioBus_Outdoor, // nature, mixed into Ambient: its volume applies too. muffled on its own when the listener is inside
    AudioBus_Count
};
typedef u8 AudioBus;

enum AudioSpatialMode_
{
    AudioSpatialMode_Binaural, // steam audio HRTF, headphones
    AudioSpatialMode_Panning,  // steam audio stereo speaker panning
    AudioSpatialMode_Builtin,  // no dependency: constant power pan, interaural delay, head shadow
    AudioSpatialMode_Count
};
typedef u8 AudioSpatialMode;

// presets for the reverb (reflection) settings below. Custom: the values were edited individually
enum AudioReverbQuality_
{
    AudioReverbQuality_Low,     // 512 rays, 2 bounces, 0.5 s, 4 voices, every 0.1 s
    AudioReverbQuality_Medium,  // 1024 rays, 4 bounces, 1.0 s, 8 voices, every 0.05 s (default)
    AudioReverbQuality_High,    // 2048 rays, 8 bounces, 1.0 s, 16 voices, every 0.05 s
    AudioReverbQuality_Custom,
    AudioReverbQuality_Count
};
typedef u8 AudioReverbQuality;

typedef struct AudioSettings_
{
    AudioSpatialMode spatialMode;   // without steam audio every mode renders as Builtin
    bool occlusion;                 // geometry occlusion and transmission
    bool reflections;               // steam audio real time reverb from physics geometry
    bool physicsGeometry;           // mirror static physics meshes into the steam audio scene
    f32  reverbGain;
    f32  reflectionInterval;        // seconds between reflection simulations
    u32  reflectionRays;            // rays per reflection simulation, cost scales linearly (max 4096)
    u32  reflectionBounces;         // max bounces per ray, cost scales linearly (max 16)
    f32  reflectionDuration;        // reverb impulse response seconds (max 1), the main cost
    u32  reflectionSources;         // most audible voices that get reverb per simulation (max 16)
} AudioSettings;

typedef struct AudioStats_
{
    u32  activeVoices;
    u32  mixingVoices;
    u32  reflectionVoices;
    f32  mixerLoad;                 // last mix block cpu time / block duration
    bool steamAudio;                // compiled in and initialized
    bool device;
    u32  geometryMeshes;
    u32  geometryInstances;
    u32  geometryTriangles;
    u32  geometryPending;           // body changes not yet in the acoustic scene
    f32  geometryLatencyMs;         // last batch: from taking the changes to their commit (acoustic thread)
    u32  directSkipped;             // frames occlusion kept old values while the scene was being edited
    u32  geometryCommits;           // batches applied to the acoustic scene
    u32  geometryMovesSkipped;      // moves too small to matter (< 5 cm, ~2 degrees)
    f32  geometryCommitMs;          // last batch slice
    f32  directMs;                  // last occlusion simulation, game thread
    f32  reflectionMs;              // last reflection simulation, worker thread
    u32  reflectionRuns;
    f32  busPeak[AudioBus_Count];   // level after the filter and volume of the bus, falls slowly
} AudioStats;

typedef struct AudioDebugVoice_
{
    float3      position;
    const char* event;
    f32         audibility;
    f32         occlusion;
    f32         minDistance;
    f32         maxDistance;
    s16         slot;               // -1: virtual
    bool        spatial;
    bool        loop;
    bool        reverb;             // got one of the steam reverb sources in the last simulation
} AudioDebugVoice;

// (generation << 16) | voice index, 0 is invalid. stale handles are ignored by every call.
typedef u32 AudioHandle;
#define AUDIO_INVALID_HANDLE 0u

// sound events are referenced by hashed name, AudioEvent("rock_hit")
typedef u32 AudioEventID;

#define AUDIO_EVENT_MAX_CLIPS 8 // random variations per event

// runtime event definition, same fields as Sounds.txt. start from AudioDefaultEventDesc()
typedef struct AudioEventDesc_
{
    const char* clips[AUDIO_EVENT_MAX_CLIPS]; // .wav/.ogg/.mp3 (baked to .qoa) or .qoa paths
    u32      numClips;
    AudioBus bus;
    f32  volume;
    f32  pitchMin, pitchMax;        // random range
    f32  minDistance, maxDistance;  // meters, full volume / silent
    f32  fadeIn;                    // seconds
    f32  cooldown;                  // seconds between two plays
    u8   priority;                  // 0-255, higher keeps its mixer voice longer
    u8   maxInstances;              // oldest instance gets stolen
    bool loop;
    bool spatial;
    bool delayed;                   // speed of sound delay
    bool occlusion;
    bool reflections;
} AudioEventDesc;

// call once after SDL_Init, loads Assets/Audio/Sounds.txt and bakes missing .qoa clips
bool AudioInit(void);
void AudioDestroy(void);

// game thread, once per frame after the camera moved
void AudioSetListener(float3 position, float3 forward, float3 up);
void AudioUpdate(f32 dt);

AudioEventID AudioEvent(const char* name);
bool         AudioHasEvent(AudioEventID id);

// runtime events (mods, items, procedural content). an existing name is redefined in place: its id stays
// valid and playing instances continue with the new settings. clips load (and bake) on the calling thread.
// game thread. returns 0 on failure
AudioEventDesc AudioDefaultEventDesc(void);
AudioEventID   AudioRegisterEvent(const char* name, const AudioEventDesc* desc);
// Sounds.txt syntax, returns the number of events added or redefined
u32            AudioRegisterEventsText(const char* text);

// 2D sound, ignores the listener (UI, music)
AudioHandle AudioPlay(AudioEventID id);
// positional sound, falls back to 2D when the event is not spatial
AudioHandle AudioPlay3D(AudioEventID id, float3 position);

void AudioStop(AudioHandle handle, f32 fadeSeconds);
void AudioStopAll(f32 fadeSeconds);
bool AudioIsPlaying(AudioHandle handle);
void AudioSetPosition(AudioHandle handle, float3 position);
void AudioSetVolume(AudioHandle handle, f32 volume);
void AudioSetPitch(AudioHandle handle, f32 pitch);

void AudioSetBusVolume(AudioBus bus, f32 volume, f32 fadeSeconds);
f32  AudioGetBusVolume(AudioBus bus);
// muffles a bus: 12 dB per octave above cutoffHz. AUDIO_LOWPASS_OFF or more is no filter
#define AUDIO_LOWPASS_OFF 20000.0f
void AudioSetBusLowpass(AudioBus bus, f32 cutoffHz, f32 fadeSeconds);
void AudioSetSpatialMode(AudioSpatialMode mode);

// edit the returned settings then call AudioApplySettings
AudioSettings* AudioGetSettings(void);
void AudioApplySettings(void);
// writes the preset into the settings and applies them. Custom is ignored
void AudioSetReverbQuality(AudioReverbQuality quality);
// preset matching the current settings, Custom when none does
AudioReverbQuality AudioGetReverbQuality(void);
const char* AudioReverbQualityName(AudioReverbQuality quality);
const char* AudioBusName(AudioBus bus);
const char* AudioSpatialModeName(AudioSpatialMode mode);

// re-reads Sounds.txt and redefines its events in place, playing sounds keep going.
// events deleted from the file stay registered until restart
void AudioReloadEvents(void);

// debug info
u32  AudioNumActiveVoices(void);  // virtual + real
u32  AudioNumMixingVoices(void);  // real voices in the mixer
f32  AudioMixerLoad(void);        // last mix block cpu time / block duration, 1.0 = audio thread can't keep up
void AudioGetStats(AudioStats* out);
u32  AudioNumEvents(void);
const char* AudioEventNameAt(u32 index);
u32  AudioDebugVoices(AudioDebugVoice* out, u32 capacity);
// world space bounds of the acoustic geometry instances (steam audio scene)
u32  AudioDebugGeometry(float3* outMin, float3* outMax, u32 capacity);

#if defined(__cplusplus)
}
#endif

#endif // AUDIO_H
