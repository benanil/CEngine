// bus routing and the low pass filter, read back through the bus peak meters
#include "Include/Audio.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Physics.h"
#include <SDL3/SDL.h>
#include <box3d/box3d.h>

b3WorldId Physics_GetWorld(void) { return b3_nullWorldId; }
void Physics_SetGeometryListener(PhysicsGeometryFn fn, void* user) { (void)fn; (void)user; }

#define RATE    48000
#define TONE_HZ 6000.0f
#define TONE    "Tests/Audio/bin/tone.wav"

static int gFail;
#define CHECK(c, ...) do { if (!(c)) { gFail++; SDL_LogError(0, "FAIL " __VA_ARGS__); } } while (0)

static bool WriteTone(void)
{
    static s16 pcm[RATE];
    for (int i = 0; i < RATE; i++) pcm[i] = (s16)(SDL_sinf((f32)i * TONE_HZ * 6.2831853f / RATE) * 16000.0f);
    SDL_IOStream* io = SDL_IOFromFile(TONE, "wb");
    if (!io) return false;
    SDL_WriteIO(io, "RIFF", 4); SDL_WriteU32LE(io, 36 + sizeof(pcm)); SDL_WriteIO(io, "WAVEfmt ", 8);
    SDL_WriteU32LE(io, 16); SDL_WriteU16LE(io, 1); SDL_WriteU16LE(io, 1); SDL_WriteU32LE(io, RATE);
    SDL_WriteU32LE(io, RATE * 2); SDL_WriteU16LE(io, 2); SDL_WriteU16LE(io, 16);
    SDL_WriteIO(io, "data", 4); SDL_WriteU32LE(io, sizeof(pcm)); SDL_WriteIO(io, pcm, sizeof(pcm));
    return SDL_CloseIO(io);
}

// long enough for the meters to fall
static AudioStats Run(void)
{
    for (int i = 0; i < 100; i++) { AudioUpdate(0.02f); SDL_Delay(20); }
    AudioStats s; AudioGetStats(&s);
    return s;
}

static AudioEventID Tone(const char* name, AudioBus bus)
{
    AudioEventDesc d = AudioDefaultEventDesc();
    d.clips[0] = TONE; d.numClips = 1; d.bus = bus; d.loop = true; d.spatial = false;
    return AudioRegisterEvent(name, &d);
}

int main(int argc, char** argv)
{
    (void)argc; (void)argv;
    InitGlobalArena();
    if (!SDL_Init(0) || !WriteTone() || !AudioInit()) return 1;
    AudioSetBusVolume(AudioBus_Master, 0.02f, 0.0f);

    AudioHandle outside = AudioPlay(Tone("test_outdoor", AudioBus_Outdoor));
    AudioStats s = Run();
    f32 open = s.busPeak[AudioBus_Outdoor];
    CHECK(open > 0.4f && open < 0.55f, "open level %.3f", open);
    CHECK(SDL_fabsf(s.busPeak[AudioBus_Ambient] - open) < 0.03f, "outdoor feeds ambient %.3f", s.busPeak[AudioBus_Ambient]);
    CHECK(SDL_fabsf(s.busPeak[AudioBus_Master] - open * 0.02f) < 0.002f, "counted once in master %.4f", s.busPeak[AudioBus_Master]);

    AudioSetBusLowpass(AudioBus_Outdoor, 1200.0f, 0.3f);
    s = Run();
    CHECK(s.busPeak[AudioBus_Outdoor] < open * 0.12f, "low pass %.3f", s.busPeak[AudioBus_Outdoor]);

    AudioHandle fire = AudioPlay(Tone("test_ambient", AudioBus_Ambient));
    s = Run();
    CHECK(s.busPeak[AudioBus_Ambient] > open * 0.85f, "ambient is not filtered %.3f", s.busPeak[AudioBus_Ambient]);
    AudioStop(fire, 0.05f);

    AudioSetBusLowpass(AudioBus_Outdoor, AUDIO_LOWPASS_OFF, 0.3f);
    s = Run();
    CHECK(SDL_fabsf(s.busPeak[AudioBus_Outdoor] - open) < 0.03f, "filter off %.3f", s.busPeak[AudioBus_Outdoor]);

    AudioSetBusVolume(AudioBus_Ambient, 0.5f, 0.1f);
    s = Run();
    CHECK(SDL_fabsf(s.busPeak[AudioBus_Ambient] - open * 0.5f) < 0.03f, "ambient volume %.3f", s.busPeak[AudioBus_Ambient]);
    AudioSetBusVolume(AudioBus_Ambient, 0.0f, 0.1f);
    s = Run();
    CHECK(s.busPeak[AudioBus_Master] < 0.0005f, "ambient at 0 silences outdoor %.4f", s.busPeak[AudioBus_Master]);

    AudioStop(outside, 0.0f);
    AudioDestroy();
    SDL_Log(gFail ? "FAILED %d" : "ALL PASSED", gFail);
    SDL_Quit();
    return gFail;
}
