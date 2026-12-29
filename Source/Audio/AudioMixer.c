// Mixer, runs inside the SDL audio device callback.
// lock free: reads commands from the game thread, writes slot feedback back, never allocates.
// spatializers: steam audio (HRTF binaural or speaker panning + direct effect + reflections) when compiled in,
// otherwise the built-in one (constant power pan, interaural delay, head shadow, air/occlusion filters).
#include "AudioInternal.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_timer.h>

#include "Include/Platform.h"

#define MIX_INV_S16 (1.0f / 32768.0f)
#define MIX_MIN_FADE 0.005f             // seconds, shortest fade, avoids clicks on hard stops
#define MIX_LIMITER_RELEASE 0.9965f     // per block, ~0.3 s back to unity
#define MIX_LIMITER_ATTACK 64           // samples the gain comes down over, a jump would click
#define MIX_REVERB_TAIL ((u32)(AUDIO_REFLECTION_DURATION * AUDIO_SAMPLE_RATE) / AUDIO_FRAME_SIZE + 1u) // blocks
#define MIX_PEAK_RELEASE 0.97f          // per block, of the bus meters
#define MIX_PEAK_SCALE 65536.0f
#define MIX_ITD_MAX 31.7f               // samples, 0.66 ms interaural delay at 48 khz
#define MIX_TWO_PI_OVER_RATE (6.28318530718f / (f32)AUDIO_SAMPLE_RATE)

STATIC_ASSERT((AUDIO_CMD_CAPACITY & (AUDIO_CMD_CAPACITY - 1)) == 0, "command capacity must be pow2");
STATIC_ASSERT((AUDIO_ITD_SAMPLES & (AUDIO_ITD_SAMPLES - 1)) == 0, "delay line must be pow2");
STATIC_ASSERT((AUDIO_FRAME_SIZE & 3) == 0, "frame size must be multiple of 4");
#if AX_STEAM_AUDIO
STATIC_ASSERT(AUDIO_NUM_BANDS == IPL_NUM_BANDS, "band count mismatch with steam audio");
#endif

typedef struct BuiltinSpatial_
{
    f32 delayLine[AUDIO_ITD_SAMPLES];
    u32 writePos;
    f32 itd;          // samples, > 0 delays the left ear
    f32 gainL, gainR;
    f32 lpAir, lpOcc, lpL, lpR;
} BuiltinSpatial;

typedef struct MixVoice_
{
    const AudioClip*   clip;
#if AX_STEAM_AUDIO
    IPLBinauralEffect   binaural;
    IPLPanningEffect    panning;
    IPLDirectEffect     direct;
#endif
    BuiltinSpatial     builtin;
    AudioSpatialParams spatial;
    u32 gen;
    u32 position;      // integer sample index of s0
    f32 frac;
    f32 pitch;
    f32 volume, targetVolume;
    f32 fade, fadeStep; // fadeStep is per block
    f32 s0[2], s1[2];   // interpolation pair
    u32 frameIndex;
    u32 frameLen;
    u32 tail;         // blocks left of the reverb of a clip that ended
    u8  bus;
    bool active;
    bool loop;
    bool spatialized;
    bool reflections;
    bool stopping;
    s16 frame[AUDIO_QOA_FRAME_LEN * 2];
} MixVoice;

typedef struct MixBus_
{
    f32 volume;
    f32 target;
    f32 step;  // per block
    f32 cutoff, cutoffTarget; // hz, AUDIO_LOWPASS_OFF: no filter
    f32 cutoffScale;          // per block, the cutoff moves evenly in octaves
    f32 low[2][2];            // [channel][stage]
} MixBus;

AudioCmdQueue  g_AudioCmds;
AudioSlotState g_AudioSlots[AUDIO_MAX_MIX_VOICES];

static struct
{
    SDL_AudioStream* stream;
    SDL_AtomicInt    loadPermille;    // last block mix time relative to its playback length
    SDL_AtomicInt    reflectionVoices;
    SDL_AtomicInt    busPeak[AudioBus_Count]; // * MIX_PEAK_SCALE
#if AX_STEAM_AUDIO
    IPLContext                context;
    IPLHRTF                   hrtf;
    IPLReflectionMixer        reflectionMixer;
    // one convolution per steam reflection source, used by whichever voice the source is assigned to.
    // owner = slot | gen << 8, a new owner resets the effect so no tail of the previous voice leaks in
    IPLReflectionEffect       reflectionEffects[AUDIO_REFLECTION_SLOTS];
    u64                       reflectionOwner[AUDIO_REFLECTION_SLOTS];
    IPLAmbisonicsDecodeEffect ambisonicsDecode;
    IPLCoordinateSpace3       listener;
#endif
    bool             steam;           // steam audio initialized, effects valid
    bool             reflections;
    AudioSpatialMode spatialMode;
    f32              reverbGain, reverbGainApplied;
    f32              limiterGain;
    MixBus           buses[AudioBus_Count];
    MixVoice         voices[AUDIO_MAX_MIX_VOICES];

    ALIGNAS(16) f32 srcL[AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 srcR[AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 dry[AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 spatL[AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 spatR[AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 ambisonics[AUDIO_REFLECTION_CHANNELS][AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 busL[AudioBus_Count][AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 busR[AudioBus_Count][AUDIO_FRAME_SIZE];
    ALIGNAS(16) f32 interleaved[AUDIO_FRAME_SIZE * 2];
} gMix;

//------------------------------------------------------------------------
// SIMD helpers

// dst = src * lerp(g0, g1) over the block
static void MixScaleRamp(f32* RESTRICT dst, const f32* RESTRICT src, f32 g0, f32 g1)
{
    f32 step = (g1 - g0) * (1.0f / (f32)AUDIO_FRAME_SIZE);
    v128f gain = VecFmadd(VecSet1(step), Vec0123(), VecSet1(g0));
    v128f gstep = VecSet1(step * 4.0f);
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i += 4)
    {
        VecStore(dst + i, VecMul(VecLoad(src + i), gain));
        gain = VecAdd(gain, gstep);
    }
}

// dst += src * lerp(g0, g1) over the block
static void MixAddRamp(f32* RESTRICT dst, const f32* RESTRICT src, f32 g0, f32 g1)
{
    f32 step = (g1 - g0) * (1.0f / (f32)AUDIO_FRAME_SIZE);
    v128f gain = VecFmadd(VecSet1(step), Vec0123(), VecSet1(g0));
    v128f gstep = VecSet1(step * 4.0f);
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i += 4)
    {
        VecStore(dst + i, VecFmadd(VecLoad(src + i), gain, VecLoad(dst + i)));
        gain = VecAdd(gain, gstep);
    }
}

static void MixAdd(f32* RESTRICT dst, const f32* RESTRICT src)
{
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i += 4)
        VecStore(dst + i, VecAdd(VecLoad(dst + i), VecLoad(src + i)));
}

static f32 MixPeak(const f32* RESTRICT l, const f32* RESTRICT r)
{
    v128f peak = VecZero();
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i += 4)
    {
        peak = VecMax(peak, VecFabs(VecLoad(l + i)));
        peak = VecMax(peak, VecFabs(VecLoad(r + i)));
    }
    return VecMaxVal(peak);
}

//------------------------------------------------------------------------
// Voice source

static void FetchSample(MixVoice* v, u32 index, f32 out[2])
{
    const AudioClip* clip = v->clip;
    if (index >= clip->numSamples)
    {
        if (!v->loop) { out[0] = out[1] = 0.0f; return; }
        index %= clip->numSamples;
    }

    u32 frame = index / AUDIO_QOA_FRAME_LEN;
    if (frame != v->frameIndex)
    {
        v->frameLen   = AudioClip_DecodeFrame(clip, frame, v->frame);
        v->frameIndex = frame;
    }

    u32 local = index - frame * AUDIO_QOA_FRAME_LEN;
    if (local >= v->frameLen) { out[0] = out[1] = 0.0f; return; }

    u32 stereo = clip->channels - 1u; // 0 mono, 1 stereo
    out[0] = (f32)v->frame[(local << stereo)] * MIX_INV_S16;
    out[1] = (f32)v->frame[(local << stereo) + stereo] * MIX_INV_S16;
}

static void PrimeVoice(MixVoice* v, u32 startSample)
{
    v->frameIndex = UINT32_MAX;
    v->frameLen   = 0;
    v->position   = startSample % v->clip->numSamples;
    v->frac       = 0.0f;
    FetchSample(v, v->position, v->s0);
    FetchSample(v, v->position + 1u, v->s1);
}

// writes raw resampled source into left/right. out: true when a one shot reached its end
static bool RenderSource(MixVoice* v, f32* RESTRICT left, f32* RESTRICT right)
{
    const u32 numSamples = v->clip->numSamples;
    const f32 step = v->pitch;
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i++)
    {
        f32 t = v->frac;
        left[i]  = v->s0[0] + (v->s1[0] - v->s0[0]) * t;
        right[i] = v->s0[1] + (v->s1[1] - v->s0[1]) * t;
        v->frac += step;
        while (v->frac >= 1.0f)
        {
            v->frac -= 1.0f;
            v->position++;
            if (v->loop && v->position >= numSamples) v->position -= numSamples;
            v->s0[0] = v->s1[0];
            v->s0[1] = v->s1[1];
            FetchSample(v, v->position + 1u, v->s1);
        }
    }
    return !v->loop && v->position >= numSamples;
}

//------------------------------------------------------------------------
// Built-in spatializer, no dependencies

static f32 OnePoleCoefficient(f32 cutoffHz)
{
    return 1.0f - Expf(-MIX_TWO_PI_OVER_RATE * cutoffHz);
}

static f32 ReadDelay(const BuiltinSpatial* s, f32 delay)
{
    f32 pos = (f32)s->writePos - delay + (f32)AUDIO_ITD_SAMPLES;
    u32 i0 = (u32)pos;
    f32 t = pos - (f32)i0;
    f32 a = s->delayLine[i0 & (AUDIO_ITD_SAMPLES - 1u)];
    f32 b = s->delayLine[(i0 + 1u) & (AUDIO_ITD_SAMPLES - 1u)];
    return a + (b - a) * t;
}

static void SpatializeBuiltin(MixVoice* v, const f32* RESTRICT mono)
{
    BuiltinSpatial* s = &v->builtin;
    const AudioSpatialParams* sp = &v->spatial;
    f32 blend  = sp->spatialBlend;
    f32 pan    = Clampf32(sp->direction[0], -1.0f, 1.0f) * blend;
    f32 behind = Saturatef32(sp->direction[2]) * blend;
    f32 absPan = Absf32(pan);

    f32 gainL = Sqrtf(0.5f * (1.0f - pan)) * sp->distanceAttenuation;
    f32 gainR = Sqrtf(0.5f * (1.0f + pan)) * sp->distanceAttenuation;
    f32 itd   = pan * MIX_ITD_MAX;

    f32 rear    = Lerpf32(1.0f, 0.45f, behind);
    f32 kAir    = OnePoleCoefficient(Lerpf32(800.0f, 20000.0f, sp->airAbsorption[2]));
    f32 kOcc    = OnePoleCoefficient(600.0f);
    f32 kNear   = OnePoleCoefficient(20000.0f * rear);
    f32 kFar    = OnePoleCoefficient(Lerpf32(20000.0f, 3500.0f, absPan) * rear);
    f32 kL      = pan > 0.0f ? kFar : kNear; // the ear facing away from the source is shadowed
    f32 kR      = pan > 0.0f ? kNear : kFar;
    f32 occ     = sp->occlusion;
    f32 muffled = (1.0f - occ) * sp->transmission[0];

    f32 itdStep = (itd - s->itd) * (1.0f / (f32)AUDIO_FRAME_SIZE);
    f32 gLStep  = (gainL - s->gainL) * (1.0f / (f32)AUDIO_FRAME_SIZE);
    f32 gRStep  = (gainR - s->gainR) * (1.0f / (f32)AUDIO_FRAME_SIZE);
    f32 curItd = s->itd, curL = s->gainL, curR = s->gainR;

    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i++)
    {
        f32 x = mono[i];
        s->lpAir += kAir * (x - s->lpAir);
        x = s->lpAir;
        s->lpOcc += kOcc * (x - s->lpOcc);
        x = x * occ + s->lpOcc * muffled;

        s->writePos = (s->writePos + 1u) & (AUDIO_ITD_SAMPLES - 1u);
        s->delayLine[s->writePos] = x;
        f32 left  = ReadDelay(s, Maxf32(curItd, 0.0f));
        f32 right = ReadDelay(s, Maxf32(-curItd, 0.0f));

        s->lpL += kL * (left - s->lpL);
        s->lpR += kR * (right - s->lpR);
        gMix.spatL[i] = s->lpL * curL;
        gMix.spatR[i] = s->lpR * curR;
        curItd += itdStep; curL += gLStep; curR += gRStep;
    }
    s->itd = itd;
    s->gainL = gainL;
    s->gainR = gainR;
}

//------------------------------------------------------------------------
// Steam audio spatializer

#if AX_STEAM_AUDIO
static void SpatializeSteam(MixVoice* v, f32* RESTRICT mono)
{
    const AudioSpatialParams* sp = &v->spatial;
    f32* monoChannels[1] = { mono };
    f32* stereoChannels[2] = { gMix.spatL, gMix.spatR };
    IPLAudioBuffer monoBuffer   = { 1, AUDIO_FRAME_SIZE, monoChannels };
    IPLAudioBuffer stereoBuffer = { 2, AUDIO_FRAME_SIZE, stereoChannels };

    IPLDirectEffectParams direct;
    MemsetZero(&direct, sizeof(direct));
    direct.flags = IPL_DIRECTEFFECTFLAGS_APPLYDISTANCEATTENUATION | IPL_DIRECTEFFECTFLAGS_APPLYAIRABSORPTION |
                   IPL_DIRECTEFFECTFLAGS_APPLYOCCLUSION | IPL_DIRECTEFFECTFLAGS_APPLYTRANSMISSION;
    direct.transmissionType    = IPL_TRANSMISSIONTYPE_FREQDEPENDENT;
    direct.distanceAttenuation = sp->distanceAttenuation;
    direct.directivity         = 1.0f;
    direct.occlusion           = sp->occlusion;
    for (u32 b = 0; b < AUDIO_NUM_BANDS; b++)
    {
        direct.airAbsorption[b] = sp->airAbsorption[b];
        direct.transmission[b]  = sp->transmission[b];
    }
    iplDirectEffectApply(v->direct, &direct, &monoBuffer, &monoBuffer); // in place is allowed

    IPLVector3 dir = { sp->direction[0], sp->direction[1], sp->direction[2] };
    if (gMix.spatialMode == AudioSpatialMode_Binaural)
    {
        IPLBinauralEffectParams binaural;
        MemsetZero(&binaural, sizeof(binaural));
        binaural.direction     = dir;
        binaural.interpolation = IPL_HRTFINTERPOLATION_BILINEAR; // nearest crackles as a source or the head turns
        binaural.spatialBlend  = sp->spatialBlend;
        binaural.hrtf          = gMix.hrtf;
        iplBinauralEffectApply(v->binaural, &binaural, &monoBuffer, &stereoBuffer);
        return;
    }

    IPLPanningEffectParams panning = { dir };
    iplPanningEffectApply(v->panning, &panning, &monoBuffer, &stereoBuffer);
    // panning has no blend, mix toward center for sources inside the listener's head
    f32 blend = sp->spatialBlend, center = (1.0f - blend) * 0.70710678f;
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i++)
    {
        gMix.spatL[i] = gMix.spatL[i] * blend + mono[i] * center;
        gMix.spatR[i] = gMix.spatR[i] * blend + mono[i] * center;
    }
}

static IPLReflectionEffectParams ReflectionParams(void)
{
    IPLReflectionEffectParams params;
    MemsetZero(&params, sizeof(params));
    params.type        = IPL_REFLECTIONEFFECTTYPE_CONVOLUTION;
    params.numChannels = AUDIO_REFLECTION_CHANNELS;
    params.irSize      = (s32)(AUDIO_REFLECTION_DURATION * AUDIO_SAMPLE_RATE);
    return params;
}

// dry voice into the shared reflection mixer. out: true when the voice contributed
static bool SendReflections(MixVoice* v, u32 slot, f32* RESTRICT dry)
{
    IPLReflectionEffectParams params;
    u32 source = 0;
    if (!AudioSteam_GetReflections(slot, &source, &params)) return false;
    IPLReflectionEffect effect = gMix.reflectionEffects[source];
    u64 owner = (u64)slot | ((u64)v->gen << 8);
    if (gMix.reflectionOwner[source] != owner)
    {
        iplReflectionEffectReset(effect);
        gMix.reflectionOwner[source] = owner;
    }
    IPLReflectionEffectParams apply = ReflectionParams();
    apply.ir = params.ir;
    if (params.irSize > 0 && params.irSize < apply.irSize) apply.irSize = params.irSize; // shorter reverb setting
    f32* monoChannels[1] = { dry };
    f32* ambiChannels[AUDIO_REFLECTION_CHANNELS] = { gMix.ambisonics[0], gMix.ambisonics[1], gMix.ambisonics[2], gMix.ambisonics[3] };
    IPLAudioBuffer monoBuffer = { 1, AUDIO_FRAME_SIZE, monoChannels };
    IPLAudioBuffer ambiBuffer = { AUDIO_REFLECTION_CHANNELS, AUDIO_FRAME_SIZE, ambiChannels };
    iplReflectionEffectApply(effect, &apply, &monoBuffer, &ambiBuffer, gMix.reflectionMixer);
    return true;
}

// reverb of every voice, decoded once, into the sfx bus
static void MixReflections(void)
{
    f32* ambiChannels[AUDIO_REFLECTION_CHANNELS] = { gMix.ambisonics[0], gMix.ambisonics[1], gMix.ambisonics[2], gMix.ambisonics[3] };
    f32* stereoChannels[2] = { gMix.spatL, gMix.spatR };
    IPLAudioBuffer ambiBuffer   = { AUDIO_REFLECTION_CHANNELS, AUDIO_FRAME_SIZE, ambiChannels };
    IPLAudioBuffer stereoBuffer = { 2, AUDIO_FRAME_SIZE, stereoChannels };
    IPLReflectionEffectParams params = ReflectionParams();
    iplReflectionMixerApply(gMix.reflectionMixer, &params, &ambiBuffer);

    IPLAmbisonicsDecodeEffectParams decode;
    MemsetZero(&decode, sizeof(decode));
    decode.order       = AUDIO_REFLECTION_ORDER;
    decode.hrtf        = gMix.hrtf;
    decode.orientation = gMix.listener;
    decode.binaural    = gMix.spatialMode == AudioSpatialMode_Binaural ? IPL_TRUE : IPL_FALSE;
    iplAmbisonicsDecodeEffectApply(gMix.ambisonicsDecode, &decode, &ambiBuffer, &stereoBuffer);

    f32 g0 = gMix.reverbGainApplied, g1 = gMix.reverbGain;
    gMix.reverbGainApplied = g1;
    MixAddRamp(gMix.busL[AudioBus_SFX], gMix.spatL, g0, g1);
    MixAddRamp(gMix.busR[AudioBus_SFX], gMix.spatR, g0, g1);
}
#endif

//------------------------------------------------------------------------
// Commands

static void ResetVoiceEffects(MixVoice* v)
{
    MemsetZero(&v->builtin, sizeof(BuiltinSpatial));
#if AX_STEAM_AUDIO
    if (!gMix.steam) return;
    iplDirectEffectReset(v->direct);
    iplBinauralEffectReset(v->binaural);
    iplPanningEffectReset(v->panning);
#endif
}

static void ApplyCommand(const AudioCmd* cmd)
{
    MixVoice* v = cmd->slot < AUDIO_MAX_MIX_VOICES ? &gMix.voices[cmd->slot] : NULL;
    switch (cmd->type)
    {
        case AudioCmd_Start:
        {
            // clips are append only and written before the play command is pushed (release barrier)
            if (!v || cmd->clip >= AUDIO_MAX_CLIPS || !g_AudioClips[cmd->clip].loaded) break;
            if (v->active) SDL_SetAtomicInt(&g_AudioSlots[cmd->slot].finishedGen, (int)v->gen);
            v->clip         = &g_AudioClips[cmd->clip];
            v->gen          = cmd->gen;
            v->bus          = cmd->bus;
            v->loop         = (cmd->flags & AudioCmdFlag_Loop) != 0;
            v->spatialized  = (cmd->flags & AudioCmdFlag_Spatial) != 0;
            v->reflections  = (cmd->flags & AudioCmdFlag_Reflections) != 0;
            v->pitch        = Clampf32(cmd->pitch, 0.05f, 4.0f);
            v->volume       = cmd->volume;
            v->targetVolume = cmd->volume;
            v->spatial      = cmd->spatial;
            v->stopping     = false;
            v->tail         = 0;
            v->active       = true;
            bool fadeIn     = cmd->fade > 0.0f;
            v->fade         = fadeIn ? 0.0f : 1.0f;
            v->fadeStep     = fadeIn ? (f32)AUDIO_FRAME_SIZE / (cmd->fade * AUDIO_SAMPLE_RATE) : 0.0f;
            ResetVoiceEffects(v);
            PrimeVoice(v, cmd->startSample);
            SDL_SetAtomicInt(&g_AudioSlots[cmd->slot].position, (int)v->position);
            SDL_SetAtomicInt(&g_AudioSlots[cmd->slot].playingGen, (int)v->gen);
            break;
        }
        case AudioCmd_Update:
        {
            if (!v || !v->active || v->gen != cmd->gen) break;
            v->targetVolume = cmd->volume;
            v->pitch        = Clampf32(cmd->pitch, 0.05f, 4.0f);
            v->spatial      = cmd->spatial;
            v->reflections  = (cmd->flags & AudioCmdFlag_Reflections) != 0;
            break;
        }
        case AudioCmd_Stop:
        {
            if (!v || !v->active || v->gen != cmd->gen) break;
            v->stopping = true;
            v->fadeStep = -(f32)AUDIO_FRAME_SIZE / (Maxf32(cmd->fade, MIX_MIN_FADE) * AUDIO_SAMPLE_RATE);
            break;
        }
        case AudioCmd_BusVolume:
        {
            if (cmd->bus >= AudioBus_Count) break;
            MixBus* bus = &gMix.buses[cmd->bus];
            bus->target = cmd->volume;
            f32 blocks  = Maxf32(cmd->fade * AUDIO_SAMPLE_RATE / (f32)AUDIO_FRAME_SIZE, 1.0f);
            bus->step   = (bus->target - bus->volume) / blocks;
            break;
        }
        case AudioCmd_BusLowpass:
        {
            if (cmd->bus >= AudioBus_Count) break;
            MixBus* bus = &gMix.buses[cmd->bus];
            f32 blocks  = Maxf32(cmd->fade * AUDIO_SAMPLE_RATE / (f32)AUDIO_FRAME_SIZE, 1.0f);
            bus->cutoffTarget = cmd->pitch;
            bus->cutoffScale  = Expf(Logf(bus->cutoffTarget / bus->cutoff) / blocks);
            break;
        }
        case AudioCmd_Settings:
        {
            AudioSpatialMode mode = Minu32(cmd->flags, AudioSpatialMode_Builtin);
            gMix.spatialMode = gMix.steam ? mode : AudioSpatialMode_Builtin;
            gMix.reflections = gMix.steam && cmd->bus != 0;
            gMix.reverbGain  = cmd->volume;
            break;
        }
        case AudioCmd_Listener:
        {
#if AX_STEAM_AUDIO
            const f32* a = cmd->spatial.direction;
            const f32* u = cmd->spatial.transmission;
            gMix.listener.ahead  = (IPLVector3){ a[0], a[1], a[2] };
            gMix.listener.up     = (IPLVector3){ u[0], u[1], u[2] };
            gMix.listener.right  = (IPLVector3){ a[1] * u[2] - a[2] * u[1], a[2] * u[0] - a[0] * u[2], a[0] * u[1] - a[1] * u[0] };
            gMix.listener.origin = (IPLVector3){ 0.0f, 0.0f, 0.0f };
#endif
            break;
        }
    }
}

static void DrainCommands(void)
{
    s32 tail = SDL_GetAtomicInt(&g_AudioCmds.tail);
    s32 head = SDL_GetAtomicInt(&g_AudioCmds.head);
    while (tail != head)
    {
        ApplyCommand(&g_AudioCmds.cmds[(u32)tail & (AUDIO_CMD_CAPACITY - 1)]);
        tail++;
    }
    SDL_SetAtomicInt(&g_AudioCmds.tail, tail);
}

bool AudioMixer_Push(const AudioCmd* cmd)
{
    s32 head = SDL_GetAtomicInt(&g_AudioCmds.head);
    s32 tail = SDL_GetAtomicInt(&g_AudioCmds.tail);
    if ((u32)(head - tail) >= AUDIO_CMD_CAPACITY) return false; // device stalled, caller decides
    g_AudioCmds.cmds[(u32)head & (AUDIO_CMD_CAPACITY - 1)] = *cmd;
    SDL_MemoryBarrierRelease();
    SDL_SetAtomicInt(&g_AudioCmds.head, head + 1);
    return true;
}

//------------------------------------------------------------------------
// Mixing

// out: true when the voice fed the reflection mixer
static bool MixVoiceBlock(u32 slot)
{
    MixVoice* v = &gMix.voices[slot];
    f32 fadeStart = v->fade;
    f32 fadeEnd   = Saturatef32(v->fade + v->fadeStep);
    f32 g0 = v->volume * fadeStart;
    f32 g1 = v->targetVolume * fadeEnd;
    v->fade   = fadeEnd;
    v->volume = v->targetVolume;

    bool ended = RenderSource(v, gMix.srcL, gMix.srcR);
    bool reflected = false;
    f32* busL = gMix.busL[v->bus];
    f32* busR = gMix.busR[v->bus];

    if (v->spatialized)
    {
        // 3D sources are mono, stereo clips get downmixed
        if (v->clip->channels == 2)
            for (u32 i = 0; i < AUDIO_FRAME_SIZE; i++) gMix.srcL[i] = (gMix.srcL[i] + gMix.srcR[i]) * 0.5f;
        MixScaleRamp(gMix.srcL, gMix.srcL, g0, g1);

#if AX_STEAM_AUDIO
        if (gMix.reflections && v->reflections)
        {
            SmallMemCpy(gMix.dry, gMix.srcL, sizeof(gMix.dry));
            reflected = SendReflections(v, slot, gMix.dry);
        }
        if (gMix.spatialMode != AudioSpatialMode_Builtin) SpatializeSteam(v, gMix.srcL);
        else SpatializeBuiltin(v, gMix.srcL);
#else
        SpatializeBuiltin(v, gMix.srcL);
#endif
        MixAdd(busL, gMix.spatL);
        MixAdd(busR, gMix.spatR);
    }
    else
    {
        MixAddRamp(busL, gMix.srcL, g0, g1);
        MixAddRamp(busR, gMix.srcR, g0, g1);
    }

    SDL_SetAtomicInt(&g_AudioSlots[slot].position, (int)v->position);
    // a clip that ended feeds silence until its reverb has rung out, or the room is cut off with it
    if (ended && reflected)
    {
        if (!v->tail) v->tail = MIX_REVERB_TAIL;
        ended = --v->tail == 0;
    }
    if (ended || (v->stopping && fadeEnd <= 0.0f))
    {
        v->active = false;
        SDL_SetAtomicInt(&g_AudioSlots[slot].finishedGen, (int)v->gen);
    }
    return reflected;
}

// two one pole filters in a row, the coefficient is ramped over the block
static void FilterChannel(f32* RESTRICT x, f32 low[2], f32 k0, f32 k1)
{
    f32 a = low[0], b = low[1], k = k0;
    f32 step = (k1 - k0) * (1.0f / (f32)AUDIO_FRAME_SIZE);
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i++)
    {
        a += k * (x[i] - a);
        b += k * (a - b);
        x[i] = b;
        k += step;
    }
    low[0] = a;
    low[1] = b;
}

static void FilterBus(u32 index)
{
    MixBus* bus = &gMix.buses[index];
    f32* channels[2] = { gMix.busL[index], gMix.busR[index] };
    f32 c0 = bus->cutoff, c1 = c0 * bus->cutoffScale;
    bool reached = (bus->cutoffScale >= 1.0f) == (c1 >= bus->cutoffTarget);
    if (reached) { c1 = bus->cutoffTarget; bus->cutoffScale = 1.0f; }
    bus->cutoff = c1;

    bool off = Minf32(c0, c1) >= AUDIO_LOWPASS_OFF;
    f32 k0 = off ? 1.0f : OnePoleCoefficient(c0);
    f32 k1 = off ? 1.0f : OnePoleCoefficient(c1);
    for (u32 c = 0; c < 2; c++)
    {
        // off: follow the signal, so switching on does not click
        if (off) bus->low[c][0] = bus->low[c][1] = channels[c][AUDIO_FRAME_SIZE - 1];
        else FilterChannel(channels[c], bus->low[c], k0, k1);
    }
}

static f32 StepBusVolume(MixBus* bus)
{
    f32 g1 = bus->volume + bus->step;
    bool reached = (bus->step >= 0.0f) == (g1 >= bus->target);
    if (reached) { g1 = bus->target; bus->step = 0.0f; }
    bus->volume = g1;
    return g1;
}

static void MeterBus(u32 index, f32 gain)
{
    f32 held = (f32)SDL_GetAtomicInt(&gMix.busPeak[index]) * (1.0f / MIX_PEAK_SCALE);
    f32 peak = Maxf32(MixPeak(gMix.busL[index], gMix.busR[index]) * gain, held * MIX_PEAK_RELEASE);
    SDL_SetAtomicInt(&gMix.busPeak[index], (int)(Minf32(peak, 1000.0f) * MIX_PEAK_SCALE));
}

static void MixBusInto(u32 index, u32 parent)
{
    MixBus* bus = &gMix.buses[index];
    f32 g0 = bus->volume;
    f32 g1 = StepBusVolume(bus);
    FilterBus(index);
    MeterBus(index, g1);
    MixAddRamp(gMix.busL[parent], gMix.busL[index], g0, g1);
    MixAddRamp(gMix.busR[parent], gMix.busR[index], g0, g1);
}

static void MixBlock(void)
{
    DrainCommands();
    MemsetZero(gMix.busL, sizeof(gMix.busL));
    MemsetZero(gMix.busR, sizeof(gMix.busR));

    u32 reflected = 0;
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
        if (gMix.voices[i].active) reflected += MixVoiceBlock(i);
    SDL_SetAtomicInt(&gMix.reflectionVoices, (int)reflected);

#if AX_STEAM_AUDIO
    if (gMix.reflections) MixReflections();
#endif

    // sub buses into master
    f32* masterL = gMix.busL[AudioBus_Master];
    f32* masterR = gMix.busR[AudioBus_Master];
    MixBusInto(AudioBus_Outdoor, AudioBus_Ambient); // before its parent
    for (u32 b = 0; b < AudioBus_Count; b++)
        if (b != AudioBus_Master && b != AudioBus_Outdoor) MixBusInto(b, AudioBus_Master);

    // master volume and a simple peak limiter, instant attack, slow release
    MixBus* master = &gMix.buses[AudioBus_Master];
    StepBusVolume(master);
    FilterBus(AudioBus_Master);
    MeterBus(AudioBus_Master, master->volume);
    f32 peak = MixPeak(masterL, masterR) * master->volume;
    f32 limitStart = gMix.limiterGain;
    f32 limitEnd = Minf32(1.0f, limitStart / MIX_LIMITER_RELEASE);
    if (peak * limitEnd > 1.0f) limitEnd = 1.0f / peak;
    gMix.limiterGain = limitEnd;
    // down fast, up over the block. what still passes 1 during the attack is clamped below
    u32 ramp = limitEnd < limitStart ? MIX_LIMITER_ATTACK : AUDIO_FRAME_SIZE;
    f32 gain = master->volume * limitStart, target = master->volume * limitEnd;
    f32 gainStep = (target - gain) / (f32)ramp;
    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i++)
    {
        masterL[i] *= gain;
        masterR[i] *= gain;
        gain = i < ramp ? gain + gainStep : target;
    }

    for (u32 i = 0; i < AUDIO_FRAME_SIZE; i++)
    {
        gMix.interleaved[i * 2 + 0] = Clampf32(masterL[i], -1.0f, 1.0f);
        gMix.interleaved[i * 2 + 1] = Clampf32(masterR[i], -1.0f, 1.0f);
    }
}

static void SDLCALL AudioCallback(void* userdata, SDL_AudioStream* stream, int additional, int total)
{
    (void)userdata; (void)total;
    while (additional > 0)
    {
        u64 begin = SDL_GetPerformanceCounter();
        MixBlock();
        f64 seconds = (f64)(SDL_GetPerformanceCounter() - begin) / (f64)SDL_GetPerformanceFrequency();
        SDL_SetAtomicInt(&gMix.loadPermille, (int)(seconds * (1000.0 * AUDIO_SAMPLE_RATE / AUDIO_FRAME_SIZE)));
        SDL_PutAudioStreamData(stream, gMix.interleaved, (int)sizeof(gMix.interleaved));
        additional -= (int)sizeof(gMix.interleaved);
    }
}

//------------------------------------------------------------------------
// Init / Destroy

#if AX_STEAM_AUDIO
static void IPLCALL SteamAudioLog(IPLLogLevel level, const char* message)
{
    if (level == IPL_LOGLEVEL_WARNING || level == IPL_LOGLEVEL_ERROR)
        AX_WARN("steam audio: %s", message);
}

static void DestroySteamAudio(void)
{
    AudioSteam_Destroy();
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
    {
        MixVoice* v = &gMix.voices[i];
        if (v->binaural)   iplBinauralEffectRelease(&v->binaural);
        if (v->panning)    iplPanningEffectRelease(&v->panning);
        if (v->direct)     iplDirectEffectRelease(&v->direct);
    }
    for (u32 i = 0; i < AUDIO_REFLECTION_SLOTS; i++)
        if (gMix.reflectionEffects[i]) iplReflectionEffectRelease(&gMix.reflectionEffects[i]);
    if (gMix.ambisonicsDecode) iplAmbisonicsDecodeEffectRelease(&gMix.ambisonicsDecode);
    if (gMix.reflectionMixer)  iplReflectionMixerRelease(&gMix.reflectionMixer);
    if (gMix.hrtf)             iplHRTFRelease(&gMix.hrtf);
    if (gMix.context)          iplContextRelease(&gMix.context);
    gMix.steam = false;
}

static bool InitSteamAudio(void)
{
    IPLContextSettings contextSettings;
    MemsetZero(&contextSettings, sizeof(contextSettings));
    contextSettings.version     = STEAMAUDIO_VERSION;
    contextSettings.logCallback = SteamAudioLog;
    contextSettings.simdLevel   = IPL_SIMDLEVEL_AVX2;
    if (iplContextCreate(&contextSettings, &gMix.context) != IPL_STATUS_SUCCESS) {
        AX_WARN("steam audio context creation failed");
        return false;
    }

    IPLAudioSettings audioSettings = { AUDIO_SAMPLE_RATE, AUDIO_FRAME_SIZE };
    IPLHRTFSettings hrtfSettings;
    MemsetZero(&hrtfSettings, sizeof(hrtfSettings));
    hrtfSettings.type     = IPL_HRTFTYPE_DEFAULT;
    hrtfSettings.volume   = 1.0f;
    hrtfSettings.normType = IPL_HRTFNORMTYPE_NONE;
    if (iplHRTFCreate(gMix.context, &audioSettings, &hrtfSettings, &gMix.hrtf) != IPL_STATUS_SUCCESS) {
        AX_WARN("steam audio hrtf creation failed");
        return false;
    }

    IPLBinauralEffectSettings   binauralSettings   = { gMix.hrtf };
    IPLPanningEffectSettings    panningSettings    = { { IPL_SPEAKERLAYOUTTYPE_STEREO, 0, NULL } };
    IPLDirectEffectSettings     directSettings     = { 1 };
    IPLReflectionEffectSettings reflectionSettings = { IPL_REFLECTIONEFFECTTYPE_CONVOLUTION,
                                                       (s32)(AUDIO_REFLECTION_DURATION * AUDIO_SAMPLE_RATE), AUDIO_REFLECTION_CHANNELS };
    for (u32 i = 0; i < AUDIO_MAX_MIX_VOICES; i++)
    {
        MixVoice* v = &gMix.voices[i];
        bool ok = iplBinauralEffectCreate(gMix.context, &audioSettings, &binauralSettings, &v->binaural) == IPL_STATUS_SUCCESS &&
                  iplPanningEffectCreate(gMix.context, &audioSettings, &panningSettings, &v->panning) == IPL_STATUS_SUCCESS &&
                  iplDirectEffectCreate(gMix.context, &audioSettings, &directSettings, &v->direct) == IPL_STATUS_SUCCESS;
        if (!ok) { AX_WARN("steam audio effect creation failed"); return false; }
    }
    for (u32 i = 0; i < AUDIO_REFLECTION_SLOTS; i++)
    {
        if (iplReflectionEffectCreate(gMix.context, &audioSettings, &reflectionSettings, &gMix.reflectionEffects[i]) != IPL_STATUS_SUCCESS)
        {
            AX_WARN("steam audio reflection effect creation failed");
            return false;
        }
        gMix.reflectionOwner[i] = UINT64_MAX;
    }

    IPLAmbisonicsDecodeEffectSettings decodeSettings = { { IPL_SPEAKERLAYOUTTYPE_STEREO, 0, NULL }, gMix.hrtf, AUDIO_REFLECTION_ORDER };
    if (iplReflectionMixerCreate(gMix.context, &audioSettings, &reflectionSettings, &gMix.reflectionMixer) != IPL_STATUS_SUCCESS ||
        iplAmbisonicsDecodeEffectCreate(gMix.context, &audioSettings, &decodeSettings, &gMix.ambisonicsDecode) != IPL_STATUS_SUCCESS)
    {
        AX_WARN("steam audio reflection mixer creation failed");
        return false;
    }

    gMix.listener = (IPLCoordinateSpace3){ { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, -1 }, { 0, 0, 0 } };
    if (!AudioSteam_Init(gMix.context)) {
        AX_WARN("steam audio simulation unavailable, occlusion falls back to raycasts");
        AudioSteam_Destroy();
    }
    return true;
}
#endif

bool AudioMixer_Init(void)
{
    MemsetZero(&gMix, sizeof(gMix));
    MemsetZero(&g_AudioCmds, sizeof(g_AudioCmds));
    MemsetZero(g_AudioSlots, sizeof(g_AudioSlots));
    gMix.limiterGain = 1.0f;
    gMix.spatialMode = AudioSpatialMode_Builtin;
    for (u32 b = 0; b < AudioBus_Count; b++)
        gMix.buses[b] = (MixBus){ .volume = 1.0f, .target = 1.0f, .cutoff = AUDIO_LOWPASS_OFF, .cutoffTarget = AUDIO_LOWPASS_OFF, .cutoffScale = 1.0f };

#if AX_STEAM_AUDIO
    gMix.steam = InitSteamAudio();
    if (!gMix.steam) {
        AX_WARN("steam audio failed, using the built-in spatializer");
        DestroySteamAudio();
    }
    gMix.spatialMode = gMix.steam ? AudioSpatialMode_Binaural : AudioSpatialMode_Builtin;
#endif

    bool device = SDL_InitSubSystem(SDL_INIT_AUDIO);
    if (device)
    {
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
        SDL_AudioSpec spec = { SDL_AUDIO_F32, 2, AUDIO_SAMPLE_RATE };
        gMix.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, AudioCallback, NULL);
        if (!gMix.stream) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    if (!gMix.stream) {
        AX_WARN("audio device open failed: %s", SDL_GetError());
#if AX_STEAM_AUDIO
        DestroySteamAudio();
#endif
        return false;
    }
    SDL_ResumeAudioStreamDevice(gMix.stream);
    return true;
}

void AudioMixer_Destroy(void)
{
    if (gMix.stream) SDL_DestroyAudioStream(gMix.stream); // stops the callback
    gMix.stream = NULL;
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
#if AX_STEAM_AUDIO
    DestroySteamAudio();
#endif
}

bool AudioMixer_HasSteamAudio(void)
{
    return gMix.steam;
}

u32 AudioMixer_ReflectionVoices(void)
{
    return (u32)SDL_GetAtomicInt(&gMix.reflectionVoices);
}

f32 AudioMixer_BusPeak(u32 bus)
{
    return (f32)SDL_GetAtomicInt(&gMix.busPeak[bus]) * (1.0f / MIX_PEAK_SCALE);
}

f32 AudioMixerLoad(void)
{
    return (f32)SDL_GetAtomicInt(&gMix.loadPermille) * 0.001f;
}

