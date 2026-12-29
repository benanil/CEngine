#ifndef AUDIO_INTERNAL_H
#define AUDIO_INTERNAL_H

#include "Include/Audio.h"
#include <SDL3/SDL_atomic.h>

#if AX_STEAM_AUDIO
    #include "Extern/steamaudio/include/phonon.h"
#endif

#define AUDIO_SAMPLE_RATE         48000
#define AUDIO_FRAME_SIZE          512   // mixer block, also Steam Audio frame size
#define AUDIO_MAX_CLIPS           1024
#define AUDIO_MAX_EVENTS          512
#define AUDIO_MAX_EVENT_CLIPS     AUDIO_EVENT_MAX_CLIPS
#define AUDIO_MAX_VOICES          512   // virtual voices, logically playing sounds
#define AUDIO_MAX_MIX_VOICES      64    // real voices, mixed with spatial effects
#define AUDIO_REFLECTION_SLOTS    16    // voices with reverb at once: steam reflection sources, given to the loudest voices
#define AUDIO_REFLECTION_ORDER    1     // ambisonic order of reflection impulse responses
#define AUDIO_REFLECTION_CHANNELS 4     // (order + 1)^2
#define AUDIO_REFLECTION_DURATION 1.0f  // seconds of impulse response
#define AUDIO_REFLECTION_MAX_RAYS    4096u
#define AUDIO_REFLECTION_MAX_BOUNCES 16u
#define AUDIO_CMD_CAPACITY        2048  // power of two
#define AUDIO_QOA_FRAME_LEN       5120  // QOA_FRAME_LEN
#define AUDIO_SPEED_OF_SOUND      343.0f
#define AUDIO_NUM_BANDS           3     // IPL_NUM_BANDS
#define AUDIO_ITD_SAMPLES         64    // interaural delay line, max ~0.7 ms at 48 khz

// clip data is a complete .qoa file kept compressed in memory, voices decode one qoa frame at a time
typedef struct AudioClip_
{
    u8* data;
    u32 size;
    u32 numSamples;  // per channel
    u32 frameBytes;  // size of a full qoa frame, frame i starts at 8 + i * frameBytes
    u32 pathHash;
    u16 channels;
    u16 loaded;
} AudioClip;

typedef struct AudioSpatialParams_
{
    f32 direction[3];               // listener space, steam audio convention (+x right, +y up, -z ahead)
    f32 distanceAttenuation;
    f32 airAbsorption[AUDIO_NUM_BANDS];
    f32 occlusion;                  // 1 = clear path, 0 = fully blocked
    f32 transmission[AUDIO_NUM_BANDS];
    f32 spatialBlend;               // 0 = plain stereo, 1 = fully spatialized
} AudioSpatialParams;

enum AudioCmdType_
{
    AudioCmd_Start,
    AudioCmd_Update,
    AudioCmd_Stop,
    AudioCmd_BusVolume,
    AudioCmd_BusLowpass,
    AudioCmd_Settings,
    AudioCmd_Listener
};

enum AudioCmdFlag_
{
    AudioCmdFlag_Loop        = 1 << 0,
    AudioCmdFlag_Spatial     = 1 << 1,
    AudioCmdFlag_Reflections = 1 << 2
};

typedef struct AudioCmd_
{
    u8  type;
    u8  slot;
    u8  bus;
    u8  flags;
    u32 gen;
    u32 clip;
    u32 startSample;
    f32 volume;     // voice volume, bus volume, settings: reverb gain
    f32 pitch;      // voice pitch, bus low pass: cutoff in hz
    f32 fade;       // seconds, start fade in / stop fade out / bus fade
    AudioSpatialParams spatial; // listener command: direction = ahead, transmission = up
} AudioCmd;

// game -> mixer, single producer single consumer
typedef struct AudioCmdQueue_
{
    AudioCmd      cmds[AUDIO_CMD_CAPACITY];
    SDL_AtomicInt head; // written by game thread
    SDL_AtomicInt tail; // written by audio thread
} AudioCmdQueue;

// mixer -> game feedback per mixer slot
typedef struct AudioSlotState_
{
    SDL_AtomicInt finishedGen; // gen of the voice that ended in this slot
    SDL_AtomicInt playingGen;  // gen of the voice the mixer currently plays, position belongs to it
    SDL_AtomicInt position;    // sample position of the playing voice
} AudioSlotState;

extern AudioClip      g_AudioClips[AUDIO_MAX_CLIPS];
extern u32            g_AudioNumClips;
extern AudioCmdQueue  g_AudioCmds;
extern AudioSlotState g_AudioSlots[AUDIO_MAX_MIX_VOICES];

// AudioClip.c
u32  AudioClip_Load(const char* path); // out: clip index, UINT32_MAX on failure
void AudioClip_DestroyAll(void);
// decodes qoa frame frameIndex into out (AUDIO_QOA_FRAME_LEN * channels). out: decoded samples per channel
u32  AudioClip_DecodeFrame(const AudioClip* clip, u32 frameIndex, s16* out);

// AudioMixer.c
bool AudioMixer_Init(void);
void AudioMixer_Destroy(void);
bool AudioMixer_Push(const AudioCmd* cmd);
bool AudioMixer_HasSteamAudio(void);
u32  AudioMixer_ReflectionVoices(void);
f32  AudioMixer_BusPeak(u32 bus);

// AudioSteam.c, game thread unless noted
#if AX_STEAM_AUDIO
typedef struct AudioSteamSlot_
{
    float3 position;
    u32    gen;          // of the voice, a new one is simulated right away
    f32    audibility;   // ranks the slots competing for reflection simulation
    bool   active;
    bool   reflections;
} AudioSteamSlot;

typedef struct AudioSteamFrame_
{
    float3 listenerPos, listenerForward, listenerUp, listenerRight;
    AudioSteamSlot slots[AUDIO_MAX_MIX_VOICES];
    f32  dt;
    f32  reflectionInterval;
    u32  reflectionRays;
    u32  reflectionBounces;
    f32  reflectionDuration;
    u32  reflectionSources;
    bool occlusion;
    bool reflections;
    bool geometry;
} AudioSteamFrame;

bool AudioSteam_Init(IPLContext context);
void AudioSteam_Destroy(void);
void AudioSteam_Update(const AudioSteamFrame* frame);
// latest occlusion simulation of a mixer slot. out: false while there is no acoustic geometry
bool AudioSteam_GetDirect(u32 slot, f32* occlusion, f32 transmission[AUDIO_NUM_BANDS]);
// audio thread. out: false when the slot has no reverb source or no impulse response yet, outSource is the
// reflection source (0..AUDIO_REFLECTION_SLOTS) the mixer keeps one convolution effect for
bool AudioSteam_GetReflections(u32 slot, u32* outSource, IPLReflectionEffectParams* out);
// reverb source of a mixer slot in the last reflection run, -1 none. any thread
s32  AudioSteam_ReverbSource(u32 slot);
void AudioSteam_Stats(AudioStats* stats);
u32  AudioSteam_DebugGeometry(float3* outMin, float3* outMax, u32 capacity);
#endif

#endif // AUDIO_INTERNAL_H
